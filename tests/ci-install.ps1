#Requires -Version 5.1

# 使用正式脚本的本地安装入口，仅将计划任务放在 CI 专用文件夹。
param(
    [Parameter(Mandatory = $true)][string]$InstallPath,
    [string]$ExeSource = "",
    [switch]$Uninstall,
    [switch]$RemoveFiles
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot '..\install-core.ps1') -InstallPath $InstallPath -ExeSource $ExeSource `
    -Uninstall:$Uninstall -RemoveFiles:$RemoveFiles
$Script:TaskFolder = "Shutdown Notice CI"

Main
exit 0
