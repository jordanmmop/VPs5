<#
.SYNOPSIS
  Configure, compile et teste PS5 Virtual sous Windows (preset Visual Studio 2022).
.PARAMETER QtDir
  Dossier Qt MSVC 64 bits (ex. C:\Qt\6.8.3\msvc2022_64). Par defaut : $env:QT_ROOT_DIR.
.PARAMETER Config
  Release (defaut) ou Debug.
.PARAMETER SkipTests
  Ne lance pas ctest.
.EXAMPLE
  .\scripts\build-windows.ps1 -QtDir C:\Qt\6.8.3\msvc2022_64
#>
param(
    [string]$QtDir = $env:QT_ROOT_DIR,
    [ValidateSet('Release', 'Debug')][string]$Config = 'Release',
    [switch]$SkipTests
)
$ErrorActionPreference = 'Stop'
Set-Location (Split-Path $PSScriptRoot -Parent)

if (-not $QtDir -or -not (Test-Path (Join-Path $QtDir 'lib\cmake\Qt6\Qt6Config.cmake'))) {
    throw "Qt 6 introuvable. Passez -QtDir C:\Qt\6.8.3\msvc2022_64 ou definissez QT_ROOT_DIR."
}
$env:QT_ROOT_DIR = $QtDir
$preset = 'windows-vs2022'

cmake --preset $preset
if ($LASTEXITCODE) { throw "Configuration CMake echouee ($LASTEXITCODE)" }
cmake --build --preset "$preset-$($Config.ToLower())" --parallel
if ($LASTEXITCODE) { throw "Compilation echouee ($LASTEXITCODE)" }
if (-not $SkipTests) {
    ctest --test-dir "build\$preset" -C $Config --output-on-failure
    if ($LASTEXITCODE) { throw "Des tests ont echoue ($LASTEXITCODE)" }
}
Write-Host "`nExecutables : build\$preset\bin\$Config\PS5Virtual.exe et ps5v-cli.exe" -ForegroundColor Green
