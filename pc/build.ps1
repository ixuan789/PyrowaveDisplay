# Builds pc/build/pyrowave_core.dll and thin CLI pc/build/usb-display-pc.exe using Visual Studio MSVC + CMake + Ninja.
$ErrorActionPreference = 'Stop'

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw 'Visual Studio Installer (vswhere.exe) not found.' }

$vsPath = (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1)
if (-not $vsPath) {
    $vsPath = (& $vswhere -all -products * -property installationPath | Select-Object -First 1)
}
if (-not $vsPath) { throw 'No Visual Studio installation with C++ tools found.' }

$vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found at $vcvars" }

$pcDir = $PSScriptRoot
$buildDir = Join-Path $pcDir 'build'

$cmd = "`"$vcvars`" >nul && cmake -S `"$pcDir`" -B `"$buildDir`" -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build `"$buildDir`" --parallel"
Write-Host "Using VS at: $vsPath"
cmd.exe /c $cmd
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }

$dll = Join-Path $buildDir 'pyrowave_core.dll'
$exe = Join-Path $buildDir 'usb-display-pc.exe'
if (-not (Test-Path $dll)) { throw "Expected output DLL not found: $dll" }
Write-Host "Built: $dll ($((Get-Item $dll).Length) bytes)"
if (Test-Path $exe) {
    Write-Host "Built: $exe ($((Get-Item $exe).Length) bytes)"
}
