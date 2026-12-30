# Quick build of codec_native.dll and codec_cli.exe. For releases use build_pgo.ps1 (faster programs, same output files).
# Default: AVX2 (x86-64-v3), runs on most PCs since about 2013.
# -Native: tune for this PC only (may use AVX-512). Never publish a -Native build.
param([switch]$Native)
$ErrorActionPreference = "Stop"
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
. "$PSScriptRoot\build_common.ps1"
Push-Location $PSScriptRoot
try {
    Build-Objects $sources "" @("-O3")
    Build-Programs @("-O3")
    Remove-Item "*.o"
    Write-Host "Build succeeded."
} finally { Pop-Location }
