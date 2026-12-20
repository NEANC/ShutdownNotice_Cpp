#Requires -Version 5.1

# 仅替换下载步骤，使用正式安装脚本的模板、初始化和注册流程。
param(
    [Parameter(Mandatory = $true)][string]$InstallPath,
    [string]$ExeSource = "",
    [switch]$Uninstall,
    [switch]$RemoveFiles
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot '..\install-core.ps1') -InstallPath $InstallPath -Uninstall:$Uninstall -RemoveFiles:$RemoveFiles
$Script:TaskFolder = "Shutdown Notice CI"

# 只安装正式程序，避免将诊断和测试程序注册为计划任务。
function Invoke-Download {
    $null = New-Item -ItemType Directory -Path $InstallPath -Force
    $Script:VerifiedExes = @()
    foreach ($name in 'ID41', 'ID1074', 'ID6005', 'ID6006', 'ID6008', 'poweron', 'poweroff') {
        $path = Join-Path $InstallPath "$name.exe"
        Copy-Item -LiteralPath (Join-Path $ExeSource "$name.exe") -Destination $path -Force
        $Script:VerifiedExes += $path
    }
}

Main
exit 0
