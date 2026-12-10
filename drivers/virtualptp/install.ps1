# PyrowaveDisplay VirtualPTP (UMDF 2.0) Driver Installer
# Installs the MIT-licensed Virtual Precision Touchpad driver without touching bcdedit / testsigning.
# Run as Administrator.

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
Set-Location $scriptDir

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host "[VirtualPTP] 需要管理员权限，正在请求提权..." -ForegroundColor Yellow
    $proc = Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`"" -Verb RunAs -Wait -PassThru
    exit $proc.ExitCode
}

Write-Host "[1/3] 导入 UMDF 驱动证书到 LocalMachine\Root 与 TrustedPublisher..." -ForegroundColor Cyan
$certFile = Join-Path $scriptDir "T650TestCert.cer"
certutil.exe -addstore "Root" $certFile | Out-Null
certutil.exe -addstore "TrustedPublisher" $certFile | Out-Null

Write-Host "[2/3] 通过 pnputil 注册 VirtualPtpDriver.inf..." -ForegroundColor Cyan
$infFile = Join-Path $scriptDir "VirtualPtpDriver.inf"
pnputil.exe /add-driver $infFile /install

Write-Host "[3/3] 创建虚拟精密触控板设备节点 (Root\T650VirtualPtp)..." -ForegroundColor Cyan
$devcon = Join-Path $scriptDir "devcon.exe"
& $devcon remove "Root\T650VirtualPtp" 2>&1 | Out-Null
& $devcon install $infFile "Root\T650VirtualPtp"
if ($LASTEXITCODE -ne 0) {
    throw "devcon install 失败 (exit=$LASTEXITCODE)"
}

Write-Host "`n[VirtualPTP] 安装完成！请在「设置 -> 蓝牙和其他设备 -> 触摸板」中查看原生精密触控板。" -ForegroundColor Green
