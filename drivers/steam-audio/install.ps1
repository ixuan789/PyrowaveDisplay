# PyrowaveDisplay Steam Streaming Speakers Driver Installer
# Installs Valve's WHQL-signed Steam Streaming Speakers virtual audio driver (x64).
# Run as Administrator.

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
Set-Location $scriptDir

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host "[SteamAudio] 需要管理员权限，正在请求提权..." -ForegroundColor Yellow
    $proc = Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`"" -Verb RunAs -Wait -PassThru
    exit $proc.ExitCode
}

$infFile = Join-Path $scriptDir "SteamStreamingSpeakers.inf"
$devcon = Join-Path $scriptDir "devcon.exe"
$hwid = "ROOT\SteamStreamingSpeakers"

if (-not (Test-Path $infFile)) { throw "未找到驱动文件: $infFile" }
if (-not (Test-Path $devcon)) { throw "未找到 devcon.exe: $devcon" }

Write-Host "[1/2] 通过 pnputil 注册 SteamStreamingSpeakers.inf..." -ForegroundColor Cyan
& pnputil.exe /add-driver $infFile /install
$pnpCode = $LASTEXITCODE
if ($pnpCode -ne 0 -and $pnpCode -ne 259 -and $pnpCode -ne 3010) {
    throw "pnputil /add-driver 失败 (exit=$pnpCode)"
}

Write-Host "[2/2] 创建或更新虚拟音频设备节点 ($hwid)..." -ForegroundColor Cyan
$existing = @(Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object {
    $_.HardwareID -contains $hwid -or $_.InstanceId -like "ROOT\STEAMSTREAMINGSPEAKERS*"
})

if ($existing.Count -eq 0) {
    & $devcon install $infFile $hwid
    if ($LASTEXITCODE -ne 0) {
        throw "devcon install 失败 (exit=$LASTEXITCODE)"
    }
} else {
    foreach ($dev in $existing) {
        if ($dev.Status -ne "OK") {
            Write-Host "[SteamAudio] 正在启用已有设备: $($dev.InstanceId)" -ForegroundColor Cyan
            & pnputil.exe /enable-device $dev.InstanceId 2>&1 | Out-Null
        }
    }
    & $devcon update $infFile $hwid 2>&1 | Out-Null
}

Write-Host "`n[SteamAudio] 安装完成！请在声音设置中查看 Steam Streaming Speakers。" -ForegroundColor Green
