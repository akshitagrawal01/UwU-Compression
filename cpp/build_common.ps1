# Shared by build.ps1 and build_pgo.ps1. Every codec*.cpp file in this folder is compiled, so new files need no edits here.
$arch = if ($Native) { "-march=native" } else { "-march=x86-64-v3" }
$cxx = @("-std=c++20", $arch, "-ffp-contract=off", "-fno-math-errno", "-pthread", "-Wall", "-Wextra")
$link = @("-static", "-static-libgcc", "-static-libstdc++", "-pthread")
$sources = Get-ChildItem "$PSScriptRoot\codec*.cpp" | ForEach-Object { $_.BaseName }

function Invoke-Gxx {
    & g++ @args
    if ($LASTEXITCODE -ne 0) { throw "g++ failed" }
}

# Compiles each source to <name><suffix>.o
function Build-Objects($names, $suffix, $flags) {
    foreach ($n in $names) {
        Write-Host "  $n"
        Invoke-Gxx @cxx @flags -c "$n.cpp" -o "$n$suffix.o"
    }
}

# Links the DLL and the command-line program. The CPU check is built for old CPUs so that it can report a clear error there.
function Build-Programs($flags) {
    $chk = @("-std=c++20", "-O2", "-march=x86-64", "-Wall", "-Wextra")
    if ($Native -and (("" | & g++ -march=native -dM -E -x c++ -) -match "__AVX512F__")) { $chk += "-DCODEC_NEEDS_AVX512" }
    Invoke-Gxx @chk -DCODEC_CPU_CHECK_DLL -c "cpu_check.cpp" -o "cpu_check_dll.o"
    Invoke-Gxx @chk -c "cpu_check.cpp" -o "cpu_check_cli.o"
    $objs = $sources | ForEach-Object { "$_.o" }
    $cli = $objs | Where-Object { $_ -ne "codec_capi.o" }
    Write-Host "Linking codec_native.dll and codec_cli.exe..."
    Invoke-Gxx @cxx @flags -shared @objs "cpu_check_dll.o" -o "codec_native.dll" @link
    Invoke-Gxx @cxx @flags @cli "main_cli.cpp" "cpu_check_cli.o" -o "codec_cli.exe" @link -lshell32
}
