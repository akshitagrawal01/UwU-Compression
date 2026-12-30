# Release build: profile-guided optimisation + link-time optimisation. Output files are the same as with build.ps1.
# -Native: tune for this PC only (may use AVX-512). Never publish a -Native build.
param([switch]$Native)
$ErrorActionPreference = "Stop"
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
. "$PSScriptRoot\build_common.ps1"
Push-Location $PSScriptRoot
try {
    Remove-Item "*.gcda", "*.o" -ErrorAction SilentlyContinue
    $gen = @("-O3", "-fprofile-generate", "-fprofile-update=atomic")
    $use = @("-O3", "-fprofile-use", "-fprofile-partial-training", "-fprofile-correction", "-Wno-missing-profile", "-flto=auto")

    Write-Host "[1/3] Instrumented build"
    Build-Objects $sources "" $gen
    $objs = $sources | ForEach-Object { "$_.o" }
    Invoke-Gxx @cxx @gen -shared @objs -o "codec_native_pgogen.dll" @link -lgcov

    Write-Host "[2/3] Training"
    & py -3.12 "pgo_train.py" "codec_native_pgogen.dll"
    if ($LASTEXITCODE -ne 0) { throw "training failed" }
    foreach ($n in $sources) { if (-not (Test-Path "$n.gcda")) { throw "no profile for $n" } }

    Write-Host "[3/3] Optimised build"
    Build-Objects $sources "" $use
    Build-Programs $use
    Remove-Item "*.gcda", "*.o", "codec_native_pgogen.dll"
    Write-Host "PGO+LTO build succeeded."
} finally { Pop-Location }
