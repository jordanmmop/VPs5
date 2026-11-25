# Regenere les en-tetes SPIR-V embarques a partir des sources GLSL.
# Necessite glslangValidator (Vulkan SDK : %VULKAN_SDK%\Bin).
$ErrorActionPreference = 'Stop'
$dir = Join-Path (Split-Path $PSScriptRoot -Parent) 'src\graphics\shaders'
$glslang = Get-Command glslangValidator -ErrorAction SilentlyContinue
if (-not $glslang -and $env:VULKAN_SDK) { $glslang = Join-Path $env:VULKAN_SDK 'Bin\glslangValidator.exe' }
if (-not $glslang) { throw 'glslangValidator introuvable (installez le Vulkan SDK).' }
New-Item -ItemType Directory -Force -Path (Join-Path $dir 'generated') | Out-Null
& $glslang -V --target-env vulkan1.0 --vn kFrameVertSpv -o (Join-Path $dir 'generated\frame.vert.h') (Join-Path $dir 'frame.vert')
& $glslang -V --target-env vulkan1.0 --vn kFrameFragSpv -o (Join-Path $dir 'generated\frame.frag.h') (Join-Path $dir 'frame.frag')
Write-Host 'SPIR-V regenere dans src\graphics\shaders\generated\'
