<#
.SYNOPSIS
  Analyse l'environnement Windows avant de compiler PS5 Virtual (etape 1 de la methode).
.DESCRIPTION
  Verifie : version de Windows, compilateur MSVC (via vswhere), CMake, Ninja, Git,
  Qt 6 (QT_ROOT_DIR ou C:\Qt), chargeur Vulkan / SDK, GPU, processeur, memoire.
  N'installe rien et ne modifie rien. Code de sortie 1 si un prerequis obligatoire manque.
.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\check-env.ps1
#>
$ErrorActionPreference = 'Continue'
$missing = @()

function Show([string]$label, [string]$value, [string]$state = 'info') {
    $color = switch ($state) { 'ok' { 'Green' } 'warn' { 'Yellow' } 'fail' { 'Red' } default { 'Gray' } }
    Write-Host ("{0,-22}" -f $label) -NoNewline
    Write-Host $value -ForegroundColor $color
}

function FirstLine([string]$exe, [string[]]$argv) {
    try { return (& $exe @argv 2>&1 | Select-Object -First 1) -as [string] } catch { return $null }
}

Write-Host "=== PS5 Virtual - analyse de l'environnement ===`n"

# --- Systeme ------------------------------------------------------------------------
$os = Get-CimInstance Win32_OperatingSystem
$build = [int]$os.BuildNumber
$name = if ($build -ge 22000) { 'Windows 11' } elseif ($build -ge 10240) { 'Windows 10' } else { 'Windows (ancien)' }
Show 'Systeme' "$name - $($os.Caption) $($os.Version) (build $build), $($os.OSArchitecture)" $(if ($build -ge 17763) { 'ok' } else { 'warn' })
if ($build -lt 17763) { Write-Host '  -> Windows 10 1809 ou plus recent est recommande.' -ForegroundColor Yellow }

$cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
Show 'Processeur' "$($cpu.Name.Trim()) - $($cpu.NumberOfCores) coeurs / $($cpu.NumberOfLogicalProcessors) threads"
$ramGb = [math]::Round($os.TotalVisibleMemorySize / 1MB, 1)
$freeGb = [math]::Round($os.FreePhysicalMemory / 1MB, 1)
Show 'Memoire' "$ramGb Go au total, $freeGb Go libres" $(if ($ramGb -ge 8) { 'ok' } else { 'warn' })
foreach ($gpu in Get-CimInstance Win32_VideoController) {
    Show 'GPU' "$($gpu.Name) (pilote $($gpu.DriverVersion))"
}

# --- Outils de compilation ------------------------------------------------------------------
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = $null
if (Test-Path $vswhere) {
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    $vsVer = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property catalog_productDisplayVersion
}
if ($vsPath) { Show 'MSVC (Visual Studio)' "$vsVer - $vsPath" 'ok' }
else { Show 'MSVC (Visual Studio)' "introuvable (installer Visual Studio 2022 ou Build Tools, charge 'Developpement Desktop C++')" 'fail'; $missing += 'MSVC' }

$cmake = Get-Command cmake -ErrorAction SilentlyContinue
if ($cmake) {
    $v = FirstLine 'cmake' @('--version')
    $ok = $v -match '(\d+)\.(\d+)' -and ([int]$Matches[1] -gt 3 -or ([int]$Matches[1] -eq 3 -and [int]$Matches[2] -ge 21))
    Show 'CMake' $v $(if ($ok) { 'ok' } else { 'fail' })
    if (-not $ok) { $missing += 'CMake>=3.21' }
} else { Show 'CMake' 'introuvable (https://cmake.org ou inclus dans Visual Studio)' 'fail'; $missing += 'CMake' }

$ninja = Get-Command ninja -ErrorAction SilentlyContinue
Show 'Ninja' $(if ($ninja) { FirstLine 'ninja' @('--version') } else { 'absent (optionnel : preset windows-vs2022 sans Ninja)' }) $(if ($ninja) { 'ok' } else { 'warn' })
$git = Get-Command git -ErrorAction SilentlyContinue
Show 'Git' $(if ($git) { FirstLine 'git' @('--version') } else { 'absent (requis pour telecharger GoogleTest / Vulkan-Headers)' }) $(if ($git) { 'ok' } else { 'fail' })
if (-not $git) { $missing += 'Git' }

# --- Qt 6 ------------------------------------------------------------------------------------
$qtRoot = $env:QT_ROOT_DIR
if (-not $qtRoot -and (Test-Path 'C:\Qt')) {
    $cand = Get-ChildItem 'C:\Qt' -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^6\.' } |
        Sort-Object { [version]($_.Name -replace '[^\d\.]', '') } -Descending |
        ForEach-Object { Get-ChildItem $_.FullName -Directory | Where-Object { $_.Name -like 'msvc*_64' } } | Select-Object -First 1
    if ($cand) { $qtRoot = $cand.FullName }
}
if ($qtRoot -and (Test-Path (Join-Path $qtRoot 'lib\cmake\Qt6\Qt6Config.cmake'))) {
    $qtVer = (Split-Path (Split-Path $qtRoot -Parent) -Leaf)
    Show 'Qt 6' "$qtVer - $qtRoot" 'ok'
    if (-not $env:QT_ROOT_DIR) { Write-Host "  -> Definissez QT_ROOT_DIR=$qtRoot pour les presets CMake." -ForegroundColor Yellow }
} else {
    Show 'Qt 6' 'introuvable : installez Qt 6.8 LTS MSVC 2022 64 bits (installateur Qt ou aqtinstall) et definissez QT_ROOT_DIR' 'fail'
    $missing += 'Qt6'
}

# --- Vulkan ----------------------------------------------------------------------------------
$loader = Join-Path $env:WINDIR 'System32\vulkan-1.dll'
Show 'Chargeur Vulkan' $(if (Test-Path $loader) { "present ($((Get-Item $loader).VersionInfo.FileVersion))" } else { 'absent : le rendu utilisera le moteur logiciel' }) $(if (Test-Path $loader) { 'ok' } else { 'warn' })
Show 'Vulkan SDK' $(if ($env:VULKAN_SDK) { $env:VULKAN_SDK } else { 'absent (optionnel : en-tetes telecharges automatiquement ; requis pour les couches de validation)' }) $(if ($env:VULKAN_SDK) { 'ok' } else { 'info' })
$vkinfo = Get-Command vulkaninfo -ErrorAction SilentlyContinue
if ($vkinfo) {
    $summary = & vulkaninfo --summary 2>$null | Select-String -Pattern 'deviceName|apiVersion|deviceType' | Select-Object -First 6
    foreach ($l in $summary) { Show '  vulkaninfo' ($l.Line.Trim()) }
}

Write-Host ''
if ($missing.Count -gt 0) {
    Write-Host "Prerequis manquants : $($missing -join ', ')" -ForegroundColor Red
    Write-Host 'Voir README.md, section "Installation sous Windows".'
    exit 1
}
Write-Host 'Tous les prerequis obligatoires sont presents.' -ForegroundColor Green
exit 0
