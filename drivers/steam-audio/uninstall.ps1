# PyrowaveDisplay Steam Streaming Speakers Driver Uninstaller
$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
Set-Location $scriptDir

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    $proc = Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`"" -Verb RunAs -Wait -PassThru
    exit $proc.ExitCode
}

$devcon = Join-Path $scriptDir "devcon.exe"
if (Test-Path $devcon) {
    & $devcon remove "ROOT\SteamStreamingSpeakers" 2>&1 | Out-Null
}
Write-Host "[SteamAudio] 已移除 Steam Streaming Speakers 虚拟音频设备节点。" -ForegroundColor Green
