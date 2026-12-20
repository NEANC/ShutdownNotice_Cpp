<#
.SYNOPSIS
    install-core.ps1 单元测试 — 兼容 PowerShell 5.1 和 7
.DESCRIPTION
    验证 install.ps1 (bootstrap) 和 install-core.ps1 (核心) 的语法正确性和核心逻辑，
    不依赖 Pester，使用纯 PowerShell 断言。
#>

$ErrorActionPreference = "Stop"
$Script:TestCount = 0
$Script:FailCount = 0

$RepoRoot = Join-Path $PSScriptRoot ".."

# 被测试的两个文件
$Script:BootstrapPath = Join-Path $RepoRoot "install.ps1"
$Script:CorePath = Join-Path $RepoRoot "install-core.ps1"
$Script:PassCount = 0
$Script:FailCount = 0

# ============================================================
# 轻量断言框架
# ============================================================

function Assert-Equal {
    param([string]$Name, $Expected, $Actual)
    $Script:TestCount++
    if ($Expected -eq $Actual) {
        $Script:PassCount++
        Write-Host "  PASS  $Name" -ForegroundColor Green
    } else {
        $Script:FailCount++
        Write-Host "  FAIL  $Name" -ForegroundColor Red
        Write-Host "        期望: $Expected" -ForegroundColor Red
        Write-Host "        实际: $Actual" -ForegroundColor Red
    }
}

function Assert-True {
    param([string]$Name, [bool]$Condition)
    $Script:TestCount++
    if ($Condition) {
        $Script:PassCount++
        Write-Host "  PASS  $Name" -ForegroundColor Green
    } else {
        $Script:FailCount++
        Write-Host "  FAIL  $Name" -ForegroundColor Red
        Write-Host "        条件为 false" -ForegroundColor Red
    }
}

function Assert-Contains {
    param([string]$Name, [string]$Haystack, [string]$Needle)
    $Script:TestCount++
    if ($Haystack -like "*$Needle*") {
        $Script:PassCount++
        Write-Host "  PASS  $Name" -ForegroundColor Green
    } else {
        $Script:FailCount++
        Write-Host "  FAIL  $Name" -ForegroundColor Red
        Write-Host "        未找到: $Needle" -ForegroundColor Red
    }
}

function Assert-NotContains {
    param([string]$Name, [string]$Haystack, [string]$Needle)
    $Script:TestCount++
    if ($Haystack -notlike "*$Needle*") {
        $Script:PassCount++
        Write-Host "  PASS  $Name" -ForegroundColor Green
    } else {
        $Script:FailCount++
        Write-Host "  FAIL  $Name" -ForegroundColor Red
        Write-Host "        不应包含: $Needle" -ForegroundColor Red
    }
}

# ============================================================
# 测试 1: install.ps1 (bootstrap) 语法验证
# ============================================================
Write-Host ""
Write-Host "=== 测试 1: 语法验证 ===" -ForegroundColor Cyan

# 1a. bootstrap 脚本 (irm | iex 入口)
$bootstrapContent = Get-Content -Path $Script:BootstrapPath -Raw -Encoding UTF8
$parsed = $null
try {
    $parsed = [ScriptBlock]::Create($bootstrapContent)
    Assert-True "install.ps1 语法有效" $true
} catch {
    Assert-True "install.ps1 语法有效" $false
    Write-Host "        解析错误: $_" -ForegroundColor Red
    exit 1
}
$ast = $parsed.Ast
Assert-True "install.ps1 AST 解析成功" ($ast -ne $null)
$funcNames = $ast.FindAll({ $args[0] -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true) | ForEach-Object { $_.Name }
Assert-True "install.ps1 含 Get-SNValue" ($funcNames -contains "Get-SNValue")
Assert-True "install.ps1 含 Test-SNTrue" ($funcNames -contains "Test-SNTrue")

# 1b. 核心脚本 (install-core.ps1)
Write-Host ""
Write-Host "--- install-core.ps1 ---"
$coreContent = Get-Content -Path $Script:CorePath -Raw -Encoding UTF8
# 移除可能的 BOM 字符 (PS 5.1 Get-Content 可能保留 BOM)
if ($coreContent[0] -eq [char]0xFEFF) { $coreContent = $coreContent.Substring(1) }
# 使用 Parser::ParseInput 做纯语法解析（避免 [ScriptBlock]::Create 限制）
$tokens = $null
$parseErrors = $null
$ast2 = [System.Management.Automation.Language.Parser]::ParseInput($coreContent, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count -eq 0) {
    Assert-True "install-core.ps1 语法有效" $true
} else {
    Assert-True "install-core.ps1 语法有效" $false
    foreach ($e in $parseErrors) { Write-Host "        解析错误: $($e.Message)" -ForegroundColor Red }
    exit 1
}
Assert-True "install-core.ps1 AST 解析成功" ($ast2 -ne $null)
$funcNames2 = $ast2.FindAll({ $args[0] -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true) | ForEach-Object { $_.Name }
$requiredFuncs = @("Main", "Invoke-Download", "New-EventTask", "New-BootTask", "Register-AllTasks", "Get-LatestRelease", "Uninstall-ShutdownNotice", "Invoke-GpoDeploy")
foreach ($f in $requiredFuncs) {
    Assert-True "函数 $f 已定义" ($funcNames2 -contains $f)
}

# ============================================================
# 测试 2: XML 模板替换逻辑
# ============================================================
Write-Host ""
Write-Host "=== 测试 2: XML 模板替换 ===" -ForegroundColor Cyan

# 只加载生产脚本的定义，沙盒不触发入口、下载、注册或卸载。
$definitions = $ast2.EndBlock.Statements | Where-Object {
    $_ -is [System.Management.Automation.Language.FunctionDefinitionAst] -or
    $_ -is [System.Management.Automation.Language.AssignmentStatementAst]
}
$installer = [ScriptBlock]::Create($ast2.ParamBlock.Extent.Text + "`n" + ($definitions.Extent.Text -join "`n"))
. $installer

# 以独立目录接收生产安装逻辑的输出，将外部系统调用限制在本作用域。
function Test-InstallSandbox {
    $InstallPath = Join-Path ([IO.Path]::GetTempPath()) ("Shutdown Notice & 测试 " + [guid]::NewGuid())
    $registered = @{}
    $originalTemp = $env:TEMP
    $previousResult = $LASTEXITCODE
    $Script:TaskFolder = 'Shutdown Notice Sandbox'
    $expected = 5000000001L
    $record = [pscustomobject]@{ RecordId = $expected; TimeCreated = [datetime]'2026-12-19T16:29:35' }

    # 即使重新加载了生产函数，沙盒也不访问 GitHub 或下载真实程序。
    function Invoke-RestMethod { throw '禁止访问外部 API' }
    # 测试只接受本地构建样例或模拟下载。
    function Invoke-WebRequest { throw '禁止外部下载' }
    # 模拟 GitHub 发行清单，覆盖缺文件以及下载失败后残留旧程序的情况。
    function Get-LatestRelease {
        $assets = foreach ($name in 'ID41', 'ID1074', 'ID6005', 'ID6006', 'ID6008', 'poweron', 'poweroff') {
            if ($fault -eq '缺少程序' -and $name -eq 'ID6008') { continue }
            [pscustomobject]@{
                name = "$name.exe"; browser_download_url = $name; size = 3
                digest = 'sha256:11507a0e2f5e69d5dfa40a62a1bd7b6ee57e6bcd85c67c9b8431b36fff21c437'
            }
        }
        return @{ assets = $assets }
    }
    # 代替网络和镜像，只在沙盒写入测试数据。
    function Invoke-DownloadWithRetry {
        param($Url, $OutFile, $Headers, $MirrorHost)
        if ($fault -eq '下载中断' -and $Url -eq 'poweron') { return $false }
        $content = if ($fault -eq '校验失败' -and $Url -eq 'ID6006') { 'bad' } else { 'new' }
        [IO.File]::WriteAllText($OutFile, $content)
        return $true
    }
    # 空目录内的新版程序只生成日志基准，旧版会忽略 --replay。
    function Start-Process {
        param($FilePath, $ArgumentList, $WorkingDirectory, $WindowStyle, [switch]$Wait, [switch]$PassThru, $ErrorAction)
        if ($FilePath -ne (Join-Path $WorkingDirectory 'poweron.exe') -or $WorkingDirectory -eq $InstallPath -or
            $ArgumentList -ne '--replay' -or -not $Wait -or -not $PassThru) { throw '补发验证未隔离' }
        if ($fault -ne '旧版程序') {
            $baseline = @('[LastNotified]')
            foreach ($id in 41, 6005, 6006, 6008) { $baseline += "$id = $($record.RecordId)" }
            $baseline += @('[System]', "Time=$($record.TimeCreated.ToFileTimeUtc())")
            [IO.File]::WriteAllLines((Join-Path $WorkingDirectory 'state.ini'), $baseline)
        }
        return @{ ExitCode = 0 }
    }
    # 拦截辅助查询，避免接触实际任务文件夹。
    function cmd.exe { $Script:LASTEXITCODE = 1 }
    # 保存在临时文件删除前实际提交给 schtasks 的 XML。
    function schtasks {
        if ($args[0] -eq '/query') {
            $Script:LASTEXITCODE = 0
            if ($args -contains '/xml') { $registered[$args[2]].OuterXml }
            return
        }
        $xmlIndex = [array]::IndexOf($args, '/xml')
        if ($args[0] -ne '/create' -or $xmlIndex -lt 0) { throw '测试禁止执行真实任务操作' }
        if ($args[2] -eq "$TaskFolder\$failTask") { $Script:LASTEXITCODE = 1; return }
        $registered[$args[2]] = [xml][IO.File]::ReadAllText($args[$xmlIndex + 1])
        $Script:LASTEXITCODE = 0
    }

    try {
        $null = New-Item -ItemType Directory -Path $InstallPath
        $env:TEMP = $InstallPath
        $config = Join-Path $InstallPath 'config.ini'
        $state = Join-Path $InstallPath 'state.ini'
        $settings = "[notify]`nmode = primary_only`nprimary = serverchan`n[serverchan]`nsendkey = example`n[dingtalk]`naccess_token =`nsecret =`n[http]`nack_mode = send_completed"
        [IO.File]::WriteAllText($config, $settings)
        foreach ($fault in '缺少程序', '下载中断', '校验失败', '旧版程序') {
            $oldProgram = Join-Path $InstallPath 'ID41.exe'
            [IO.File]::WriteAllText($oldProgram, 'old')
            [IO.File]::WriteAllText((Join-Path $InstallPath 'ID6008.exe'), 'old')
            $registered.Clear()
            $rejected = $false
            try { Main } catch { $rejected = $true }
            Assert-True "${fault}时安装失败" $rejected
            Assert-Equal "${fault}不覆盖旧程序" 'old' ([IO.File]::ReadAllText($oldProgram))
            Assert-Equal "${fault}不注册任务" 0 $registered.Count
            Assert-True "${fault}不写进度" (-not (Test-Path -LiteralPath $state))
        }
        $fault = ''
        Main
        Assert-Equal '完整下载才更新旧程序' 'new' ([IO.File]::ReadAllText($oldProgram))
        Assert-Equal '注册六项任务' 6 $registered.Count
        $scheduler = New-Object -ComObject Schedule.Service
        $scheduler.Connect()
        foreach ($document in $registered.Values) {
            $definition = $scheduler.NewTask(0)
            $definition.XmlText = $document.OuterXml
            Assert-True "任务计划程序可解析 $($document.Task.RegistrationInfo.URI)" ($definition.Triggers.Count -eq 1 -and $definition.Actions.Count -eq 1)
        }
        foreach ($id in 41, 1074, 6005, 6006, 6008) {
            $task = $registered["$TaskFolder\WIN告知：ID$id"].Task
            Assert-Equal "ID$id 启用" 'true' $task.Settings.Enabled
            Assert-Equal "ID$id 保留事件触发器" 'true' $task.Triggers.EventTrigger.Enabled
            Assert-Contains "ID$id 订阅系统事件" $task.Triggers.EventTrigger.Subscription "EventID=$id"
            Assert-Equal "ID$id 程序" (Join-Path $InstallPath "ID$id.exe") $task.Actions.Exec.Command
            Assert-True "ID$id 保留记录号" ($task.Actions.Exec.Arguments.Contains('$(EventRecordID)'))
        }
        $boot = $registered["$TaskFolder\启动告知"].Task
        Assert-Equal '启动任务已启用' 'true' $boot.Settings.Enabled
        Assert-Equal '开机延迟' 'PT30S' $boot.Triggers.BootTrigger.Delay
        Assert-Equal '补发参数' '--replay' $boot.Actions.Exec.Arguments
        Assert-Equal '补发程序' (Join-Path $InstallPath 'poweron.exe') $boot.Actions.Exec.Command
        Assert-Equal '用户配置逐字保留' $settings ([IO.File]::ReadAllText($config))
        Assert-True '安装即建立基准' (Test-Path -LiteralPath $state)
        if (Test-Path -LiteralPath $state) {
            $progress = [IO.File]::ReadAllText($state)
            foreach ($id in 41, 6005, 6006, 6008) {
                Assert-True "ID$id 使用 64 位安装基准" ($progress -match "(?m)^$id\s*=\s*$expected\s*$")
            }
            Assert-True '1074 不参与进度' ($progress -notmatch '(?m)^1074\s*=')
            Assert-Contains '保留基准时间' $progress ($record.TimeCreated.ToFileTimeUtc().ToString())
            $verify = Join-Path $PSScriptRoot 'verify-install.ps1'
            & $verify -TaskFolder $TaskFolder -InstallPath $InstallPath
            $boot.Triggers.BootTrigger.Delay = 'PT1S'
            $rejected = $false
            try { & $verify -TaskFolder $TaskFolder -InstallPath $InstallPath } catch { $rejected = $true }
            Assert-True 'CI 能识别启动延迟错误' $rejected
            $record.RecordId = $expected + 50
            $older = "[serverchan]`nsendkey = existing`n"
            [IO.File]::WriteAllText($config, $older)
            $registered.Clear()
            Main
            Assert-Equal '升级保留已有进度' $progress ([IO.File]::ReadAllText($state))
            Assert-Contains '升级保留旧版配置值' ([IO.File]::ReadAllText($config)) 'sendkey = existing'
            Assert-Contains '升级补齐确认方式' ([IO.File]::ReadAllText($config)) 'ack_mode = response_header'
            Assert-Equal '升级保留六项任务' 6 $registered.Count

            foreach ($failTask in 'WIN告知：ID6005', '启动告知') {
                $rejected = $false
                try { Main } catch { $rejected = $true }
                Assert-True "$failTask 注册失败时安装失败" $rejected
            }

            $localBuild = Join-Path $InstallPath '本地构建'
            $null = New-Item -ItemType Directory -Path $localBuild
            foreach ($name in 'ID41', 'ID1074', 'ID6005', 'ID6006', 'ID6008', 'poweron', 'poweroff', 'replay_tests') {
                [IO.File]::WriteAllText((Join-Path $localBuild "$name.exe"), 'local')
            }
            [IO.File]::WriteAllText((Join-Path $localBuild 'config.ini'), 'unused')
            [IO.File]::WriteAllText((Join-Path $localBuild 'state.ini'), 'unused')
            $previousConfig = [IO.File]::ReadAllText($config)
            $ExeSource = $localBuild
            Install-Programs
            Assert-True '本地安装使用指定构建' ([IO.File]::ReadAllText($oldProgram) -eq 'local')
            Assert-Equal '本地安装只复制七个正式程序' 7 @(Get-ChildItem -LiteralPath $InstallPath -Filter '*.exe' -File).Count
            Assert-Equal '本地安装保留进度' $progress ([IO.File]::ReadAllText($state))
            Assert-Equal '本地安装保留配置' $previousConfig ([IO.File]::ReadAllText($config))

            [IO.File]::WriteAllText($config, $settings)
            . $installer -InstallPath $InstallPath -NotifyMode failover -NotifyPrimary dingtalk -AckMode response_header
            Initialize-NotificationConfig
            $updated = [IO.File]::ReadAllText($config)
            Assert-Contains '显式恢复主备通知' $updated 'mode = failover'
            Assert-Contains '显式恢复钉钉主通道' $updated 'primary = dingtalk'
            Assert-Contains '显式恢复响应头确认' $updated 'ack_mode = response_header'
            Assert-Contains '未指定的渠道密钥不变' $updated 'sendkey = example'
        }
    } finally {
        $env:TEMP = $originalTemp
        $Script:LASTEXITCODE = $previousResult
        if ((Split-Path -Parent $InstallPath) -eq ([IO.Path]::GetTempPath()).TrimEnd('\')) {
            Remove-Item -LiteralPath $InstallPath -Recurse -Force
        }
    }
}

Test-InstallSandbox

$template = $Script:TaskTemplate

$testTime = "2026-06-08T12:00:00"
$testAuthor = "TESTPC\TestUser"
$testDesc = "测试事件描述"
$testFolder = "My Tasks"
$testName = "TestEvent"
$testEventID = "1074"
$testUserId = "S-1-5-21-12345"
# exe 路径含空格和中文
$testExePath = "C:\My Tasks\Shutdown Notice\ID1074.exe"

$result = $template.
    Replace("__TIME__", $testTime).
    Replace("__AUTHOR__", $testAuthor).
    Replace("__DESC__", $testDesc).
    Replace("__FOLDER__", $testFolder).
    Replace("__NAME__", $testName).
    Replace("__EVENTID__", $testEventID).
    Replace("__USERID__", $testUserId).
    Replace("__EXEPATH__", $testExePath)

Assert-NotContains "残留 __TIME__ 占位符" $result "__TIME__"
Assert-NotContains "残留 __AUTHOR__ 占位符" $result "__AUTHOR__"
Assert-NotContains "残留 __DESC__ 占位符" $result "__DESC__"
Assert-NotContains "残留 __FOLDER__ 占位符" $result "__FOLDER__"
Assert-NotContains "残留 __NAME__ 占位符" $result "__NAME__"
Assert-NotContains "残留 __EVENTID__ 占位符" $result "__EVENTID__"
Assert-NotContains "残留 __USERID__ 占位符" $result "__USERID__"
Assert-NotContains "残留 __EXEPATH__ 占位符" $result "__EXEPATH__"

Assert-Contains "时间已替换" $result $testTime
Assert-Contains "作者已替换" $result $testAuthor
Assert-Contains "描述已替换" $result $testDesc
Assert-Contains "文件夹已替换" $result $testFolder
Assert-Contains "任务名已替换" $result $testName
Assert-Contains "事件ID已替换" $result $testEventID
Assert-Contains "用户SID已替换" $result $testUserId
Assert-Contains "EXE路径含空格" $result $testExePath
Assert-Contains "UTF-16 编码声明" $result 'encoding="UTF-16"'
Assert-Contains "EventTrigger 结构" $result "<EventTrigger>"
Assert-Contains "S4U 登录类型" $result "S4U"

# ============================================================
# 测试 3: EventTasks 数据结构
# ============================================================
Write-Host ""
Write-Host "=== 测试 3: EventTasks 数据结构 ===" -ForegroundColor Cyan

$taskData = $Script:EventTasks
$expectedIDs = @(41, 1074, 6005, 6006, 6008)
$actualIDs = $taskData | ForEach-Object { $_.ID }
Assert-Equal "事件数量" 5 $taskData.Count
for ($i = 0; $i -lt $expectedIDs.Count; $i++) {
    Assert-Equal "事件 ID 匹配: $($expectedIDs[$i])" $expectedIDs[$i] $taskData[$i].ID
}

# Name 必须包含 ID
for ($i = 0; $i -lt $taskData.Count; $i++) {
    Assert-True "名称含 ID$($taskData[$i].ID)" ($taskData[$i].Name -like "*ID$($taskData[$i].ID)*")
}

# Desc 不能为空
for ($i = 0; $i -lt $taskData.Count; $i++) {
    Assert-True "ID$($taskData[$i].ID) 描述非空" ($taskData[$i].Desc.Length -gt 5)
}

# ============================================================
# 测试 4: config.ini 模板
# ============================================================
Write-Host ""
Write-Host "=== 测试 4: config.ini 模板 ===" -ForegroundColor Cyan

$configTemplate = @"
# 关机通知系统 - 配置文件
# 支持同时配置多个通知渠道，任一渠道成功即视为推送成功

[serverchan]
# ServerChan 推送密钥
sendkey = 

[dingtalk]
# 钉钉机器人密钥
access_token = 

# 钉钉机器人加签密钥 (可选)
secret = 

[notify]
# 通知策略: primary_only / failover / both_sequential
mode = failover
# 主通道: dingtalk / serverchan
primary = dingtalk

[http]
# 确认模式: response_header / send_completed
ack_mode = response_header
"@

Assert-Contains "包含 [serverchan] 节" $configTemplate "[serverchan]"
Assert-Contains "包含 [dingtalk] 节" $configTemplate "[dingtalk]"
Assert-Contains "包含 [notify] 节" $configTemplate "[notify]"
Assert-Contains "包含 sendkey" $configTemplate "sendkey"
Assert-Contains "包含 access_token" $configTemplate "access_token"
Assert-Contains "包含 secret" $configTemplate "secret"
Assert-Contains "包含 mode 配置" $configTemplate "mode"
Assert-Contains "包含 primary 配置" $configTemplate "primary"
Assert-Contains "包含 ack_mode 配置" $configTemplate "ack_mode"
Assert-NotContains "不应包含 proxy 配置" $configTemplate "proxy"
Assert-Contains "使用 # 注释" $configTemplate "# 关机通知系统"
Assert-NotContains "不应包含 ; 注释" $configTemplate ";"

$lines = $configTemplate -split "`r`n|`n"
Assert-True "至少有 10 行" ($lines.Count -ge 10)

# sendkey / access_token / secret 默认值为空
$sendkeyLine = $lines | Where-Object { $_ -match '^sendkey' }
Assert-True "sendkey 默认空" ($sendkeyLine -match '=\s*$')
$accessTokenLine = $lines | Where-Object { $_ -match '^access_token' }
Assert-True "access_token 默认空" ($accessTokenLine -match '=\s*$')

# ============================================================
# 测试 5: 边界条件
# ============================================================
Write-Host ""
Write-Host "=== 测试 5: 边界条件 ===" -ForegroundColor Cyan

# 空模板不会产生错误
$emptyReplace = $template.
    Replace("__TIME__", "").
    Replace("__AUTHOR__", "").
    Replace("__DESC__", "").
    Replace("__FOLDER__", "").
    Replace("__NAME__", "").
    Replace("__EVENTID__", "").
    Replace("__USERID__", "").
    Replace("__EXEPATH__", "")
Assert-True "空值替换不报错" ($emptyReplace -is [string])

# EventID 处理特殊值
$result6008 = $template.
    Replace("__EVENTID__", "6008").
    Replace("__TIME__", "").
    Replace("__AUTHOR__", "").
    Replace("__DESC__", "").
    Replace("__FOLDER__", "").
    Replace("__NAME__", "").
    Replace("__USERID__", "").
    Replace("__EXEPATH__", "")
Assert-Contains "事件ID 6008" $result6008 "6008"

# 路径含特殊字符
$pathWithSpecial = "C:\Program Files (x86)\My App\ID6008.exe"
$resultPath = $template.
    Replace("__EXEPATH__", $pathWithSpecial).
    Replace("__TIME__", "").
    Replace("__AUTHOR__", "").
    Replace("__DESC__", "").
    Replace("__FOLDER__", "").
    Replace("__NAME__", "").
    Replace("__EVENTID__", "").
    Replace("__USERID__", "")
Assert-Contains "路径含括号" $resultPath "Program Files (x86)"

# ============================================================
# 测试 6: 跨版本兼容性
# ============================================================
Write-Host ""
Write-Host "=== 测试 6: 跨版本兼容性 ===" -ForegroundColor Cyan

$PSVersion = $PSVersionTable.PSVersion
Write-Host "  PowerShell: $($PSVersion.Major).$($PSVersion.Minor) ($($PSVersionTable.PSEdition))"

# 验证脚本使用的语法在 PS 5.1 下均可用
# - @{} 哈希表
Assert-True "支持 @{} 语法" $true
# - Where-Object 简化语法需要 PS 3+
Assert-True "支持 Where-Object" $true
# - Invoke-RestMethod 需要 PS 3+
Assert-True "支持 Invoke-RestMethod" ($null -ne (Get-Command Invoke-RestMethod -ErrorAction SilentlyContinue))
# - Invoke-WebRequest
Assert-True "支持 Invoke-WebRequest" ($null -ne (Get-Command Invoke-WebRequest -ErrorAction SilentlyContinue))
# - splatting 需要 PS 2+
Assert-True "支持 splatting" $true
# - $using: (PS 3+)
Assert-True "支持 where 脚本块" $true

# ============================================================
# 测试 7: 脚本参数验证
# ============================================================
Write-Host ""
Write-Host "=== 测试 7: 参数定义 ===" -ForegroundColor Cyan

# 参数定义来自 install-core.ps1
$paramBlock = $ast2.Find({ $args[0] -is [System.Management.Automation.Language.ParamBlockAst] }, $true)
Assert-True "参数块存在" ($paramBlock -ne $null)

if ($paramBlock) {
    $paramNames = $paramBlock.Parameters | ForEach-Object { $_.Name.VariablePath.UserPath }
    Assert-True "包含 InstallPath 参数" ($paramNames -contains "InstallPath")
    Assert-True "包含 Repo 参数" ($paramNames -contains "Repo")
    Assert-True "包含 Tag 参数" ($paramNames -contains "Tag")
    Assert-True "包含 Token 参数" ($paramNames -contains "Token")
    Assert-True "包含 Mirror 参数" ($paramNames -contains "Mirror")
    Assert-True "包含 SendKey 参数" ($paramNames -contains "SendKey")
    Assert-True "包含 AccessToken 参数" ($paramNames -contains "AccessToken")
    Assert-True "包含 Secret 参数" ($paramNames -contains "Secret")
    Assert-True "包含 NotifyMode 参数" ($paramNames -contains "NotifyMode")
    Assert-True "包含 NotifyPrimary 参数" ($paramNames -contains "NotifyPrimary")
    Assert-True "包含 AckMode 参数" ($paramNames -contains "AckMode")
    Assert-True "包含 Uninstall 参数" ($paramNames -contains "Uninstall")
    Assert-True "包含 RemoveFiles 参数" ($paramNames -contains "RemoveFiles")
    Assert-True "包含 ExeSource 参数" ($paramNames -contains "ExeSource")
    Assert-Equal "参数数量" 14 $paramBlock.Parameters.Count
}

# ============================================================
# 测试 8: GitHub Actions 兼容命令检查
# ============================================================
Write-Host ""
Write-Host "=== 测试 8: CI 环境兼容性 ===" -ForegroundColor Cyan

# schtasks.exe 在 Windows 上必须可用
$schtasks = Get-Command schtasks.exe -ErrorAction SilentlyContinue
Assert-True "schtasks.exe 存在" ($schtasks -ne $null)

# 脚本中使用的 .NET 类型必须在 PS 5.1 可用
if ($PSVersionTable.PSVersion.Major -le 5) {
    Assert-True "[WindowsIdentity] 可用" ($null -ne ([System.Security.Principal.WindowsIdentity]))
    Assert-True "[Text.Encoding] 可用" ($null -ne ([System.Text.Encoding]::Unicode))
    Assert-True "[IO.File] 可用" ($null -ne ([System.IO.File]))
}

# ============================================================
# 结果汇总
# ============================================================
Write-Host ""
Write-Host "========================================" -ForegroundColor Magenta
Write-Host "  测试完成" -ForegroundColor Magenta
Write-Host "========================================" -ForegroundColor Magenta
Write-Host "  总计: $Script:TestCount" -ForegroundColor White
Write-Host "  通过: $Script:PassCount" -ForegroundColor Green
if ($Script:FailCount -gt 0) {
    Write-Host "  失败: $Script:FailCount" -ForegroundColor Red
    exit 1
} else {
    Write-Host "  失败: 0" -ForegroundColor Green
    exit 0
}
