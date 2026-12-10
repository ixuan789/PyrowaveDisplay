# PyrowaveDisplay VirtualPTP (UMDF 2.0) Driver Uninstaller
$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
Set-Location $scriptDir

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    $proc = Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`"" -Verb RunAs -Wait -PassThru
    exit $proc.ExitCode
}

$devcon = Join-Path $scriptDir "devcon.exe"
Write-Host "[VirtualPTP] 移除虚拟触控板设备节点..." -ForegroundColor Cyan
& $devcon remove "Root\T650VirtualPtp"
Write-Host "[VirtualPTP] 卸载完成。" -ForegroundColor Green
