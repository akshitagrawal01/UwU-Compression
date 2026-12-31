# Builds everything for Windows, including UwU-Setup.exe.
# The codec must be built first (cpp\build_pgo.ps1 or cpp\build.ps1). -CodecDir: folder with codec_native.dll,
# codec_cli.exe, uwu_any.h, uwu_version.h and stb_image.h, normally ..\..\cpp.
# UwU-Setup.exe goes to this folder, the programs packed inside it to build.
param([string]$CodecDir = "", [string]$OutDir = "")

$ErrorActionPreference = "Stop"
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $CodecDir) { $CodecDir = Join-Path $here "..\..\cpp" }
if (-not $OutDir) { $OutDir = Join-Path $here "build"; New-Item -ItemType Directory -Force $OutDir | Out-Null }
$codec = (Resolve-Path $CodecDir).Path
$out = (Resolve-Path $OutDir).Path
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("uwu_build_" + $PID)
New-Item -ItemType Directory $tmp | Out-Null

$cxx = @("-std=c++20", "-O2", "-s", "-Wall", "-Wextra", "-static", "-I", $codec)
$libs = @("-lole32", "-lwindowscodecs", "-lshlwapi", "-luuid", "-ladvapi32", "-lshell32", "-lgdi32", "-lcomctl32", "-loleaut32")

function Invoke-Tool([string]$exe, [string[]]$arguments) {
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "$exe failed with exit code $LASTEXITCODE" }
}

# Icon, manifest and version information.
function New-Resource([string]$file, [string]$title, [string[]]$defines = @()) {
    $rc = Join-Path $tmp "$file.rc"
    $lines = @("#define APP_NAME `"$title`"", "#define APP_FILE `"$file`"") + $defines + '#include "uwu.rc"'
    [IO.File]::WriteAllLines($rc, $lines)
    Push-Location $here  # uwu.rc names its files relative to this folder
    try { Invoke-Tool "windres" @("-I", ".", "-I", $codec, $rc, "-O", "coff", "-o", "$rc.o") } finally { Pop-Location }
    "$rc.o"
}

function New-Program([string]$source, [string]$file, [string]$title, [string[]]$flags = @(), [string[]]$defines = @()) {
    Write-Host "Building $file..."
    $res = New-Resource $file $title $defines
    Invoke-Tool "g++" ($cxx + $flags + @("-mwindows", "-municode", "$here\$source", $res, "-o", "$out\$file") + $libs)
}

try {
    foreach ($f in "codec_native.dll", "codec_cli.exe") {
        if ((Join-Path $codec $f) -ne (Join-Path $out $f)) { Copy-Item (Join-Path $codec $f) $out -Force }
    }

    Write-Host "Building uwu_wic.dll..."
    $res = New-Resource "uwu_wic.dll" "UwU image decoder and thumbnails" @("#define IS_DLL")
    Invoke-Tool "g++" ($cxx + @("-shared", "$here\uwu_wic.cpp", "$here\uwu_wic.def", $res, "-o", "$out\uwu_wic.dll") + $libs)
    New-Program "uwu_view.cpp" "uwu_view.exe" "UwU Viewer"
    New-Program "uwu_converter.cpp" "uwu_converter.exe" "UwU Converter"
    New-Program "uwu_setup.cpp" "uninstall.exe" "Remove UwU-Compression" @("-DUWU_UNINSTALLER")
    Write-Host "Building wic_selftest.exe..."
    Invoke-Tool "g++" ($cxx + @("-municode", "$here\wic_selftest.cpp", "-o", "$out\wic_selftest.exe") + $libs)

    Invoke-Tool "g++" ($cxx + @("-municode", "$here\pack_payload.cpp", "-o", "$tmp\pack_payload.exe") + $libs)
    $files = "uwu_view.exe", "uwu_converter.exe", "uwu_wic.dll", "codec_native.dll", "codec_cli.exe", "uninstall.exe" | ForEach-Object { Join-Path $out $_ }
    Invoke-Tool "$tmp\pack_payload.exe" (@("$tmp\payload.bin") + $files + (Join-Path $here "..\..\LICENSE"))
    $payload = "$tmp\payload.bin".Replace("\", "/")
    New-Program "uwu_setup.cpp" "UwU-Setup.exe" "UwU-Compression Setup" @() @("#define PAYLOAD `"$payload`"")
    Move-Item "$out\UwU-Setup.exe" "$here\UwU-Setup.exe" -Force
    Write-Host "Done: $here\UwU-Setup.exe"
} finally {
    Remove-Item -Recurse -Force $tmp
}
