# 查询已注册的任务，核对五个实时事件任务和独立的开机补发任务。
param(
    [string]$TaskFolder = "Shutdown Notice",
    [string]$InstallPath = ""
)

$ErrorActionPreference = "Stop"

# 从系统实际保存的 XML 验证启用状态、运行身份和目标程序。
function Get-CheckedTask {
    param([string]$Name, [string]$Executable)

    $xml = schtasks /query /tn "$TaskFolder\$Name" /xml
    if ($LASTEXITCODE -ne 0) { throw "找不到任务 $Name" }
    $task = ([xml]($xml -join [Environment]::NewLine)).Task
    $action = $task.Actions.Exec
    if ($task.Settings.Enabled -eq 'false' -or $task.Principals.Principal.LogonType -ne 'S4U') {
        throw "$Name 启用状态或登录类型错误"
    }
    if ((Split-Path -Leaf $action.Command) -ne $Executable) { throw "$Name 程序错误" }
    if ($InstallPath -and ($action.Command -ne (Join-Path $InstallPath $Executable) -or
                          $action.WorkingDirectory -ne $InstallPath)) {
        throw "$Name 执行路径错误"
    }
    return $task
}

foreach ($id in 41, 1074, 6005, 6006, 6008) {
    $task = Get-CheckedTask "WIN告知：ID$id" "ID$id.exe"
    $trigger = $task.Triggers.EventTrigger
    if (-not $trigger -or $trigger.Enabled -eq 'false' -or
        $trigger.Subscription -notmatch "EventID=$id\b" -or
        $task.Settings.MultipleInstancesPolicy -ne 'Queue') {
        throw "ID$id 事件触发器或队列策略错误"
    }
    $arguments = $task.Actions.Exec.Arguments
    if ($arguments -notmatch "--event-id\s+$id\b") { throw "ID$id 事件参数错误" }
    foreach ($var in 'EventRecordID', 'SystemTime', 'Computer', 'Provider') {
        if ($trigger.ValueQueries.Value.name -notcontains $var -or
            -not $arguments.Contains('$(' + $var + ')')) {
            throw "ID$id 缺少事件变量 $var"
        }
    }
}

$boot = Get-CheckedTask '启动告知' 'poweron.exe'
$trigger = $boot.Triggers.BootTrigger
if (-not $trigger -or $trigger.Enabled -eq 'false' -or $trigger.Delay -ne 'PT30S' -or
    $boot.Actions.Exec.Arguments -ne '--replay') {
    throw '启动告知必须在开机 30 秒后执行 poweron.exe --replay'
}
if ($InstallPath -and -not (Test-Path -LiteralPath (Join-Path $InstallPath 'state.ini'))) {
    throw '未初始化 state.ini'
}
Write-Host '[OK] 五个事件任务和启动补发任务配置正确' -ForegroundColor Green
