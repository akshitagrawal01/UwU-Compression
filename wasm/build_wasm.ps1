# Builds the WebAssembly decoder and encoder into npm\dist and copies the decoder into the browser extension.
# Single-threaded, so web pages need no COOP/COEP headers. Works in Windows PowerShell 5.1 and in pwsh on
# Linux and macOS. Needs Emscripten (em++) in PATH.
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
$cpp  = Join-Path (Join-Path $here "..") "cpp"
$dist = Join-Path (Join-Path $here "npm") "dist"
$obj  = Join-Path $dist "obj"
$ext  = Join-Path (Join-Path (Join-Path $here "..") "integrations") "browser_ext"

$empp = Get-Command em++ -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $empp) { throw "Emscripten (em++) not found in PATH. Install emsdk and run its emsdk_env script first." }
New-Item -ItemType Directory -Force -Path $obj | Out-Null

$cflags = @("-std=c++20", "-O3", "-msimd128", "-ffp-contract=off", "-fno-math-errno", "-Wall", "-Wextra",
            "-DCODEC_NO_THREADS", "-fwasm-exceptions", "-I$cpp")
# Linking with -O1: more would inline the large loops of the lossless decoder into one function, which browsers
# compile slowly and badly.
$lflags = @("-O1", "-msimd128", "-fwasm-exceptions", "-sALLOW_MEMORY_GROWTH=1", "-sINITIAL_MEMORY=32MB",
            "-sMAXIMUM_MEMORY=2GB", "-sSTACK_SIZE=8MB", "-sMODULARIZE=1", "-sEXPORT_ES6=1",
            "-sENVIRONMENT=web,worker,node", "-sEXPORTED_RUNTIME_METHODS=HEAPU8,HEAPU32,UTF8ToString")

# Same rule as cpp/CMakeLists.txt: every codec*.cpp belongs to the codec.
$core = @(Get-ChildItem -Path $cpp -Filter "codec*.cpp")

$units = @()
foreach ($f in $core) { $units += ,@($f.FullName, ($f.BaseName + ".o"), @()) }
$units += ,@((Join-Path $here "codec_wasm.cpp"), "wasm_dec.o", @())
$units += ,@((Join-Path $here "codec_wasm.cpp"), "wasm_enc.o", @("-DCODEC_WASM_ENCODER"))

$coreObjs = @()
foreach ($u in $units) {
    $o = Join-Path $obj $u[1]
    Write-Host "  $($u[1])"
    $extra = $u[2]
    & $empp.Source @cflags @extra -c $u[0] -o $o
    if ($LASTEXITCODE -ne 0) { throw "em++ failed on $($u[0])" }
    if ($u[1] -notlike "wasm_*") { $coreObjs += $o }
}

function Invoke-Link([string]$Name, [string]$Entry, [string]$Exports) {
    Write-Host "Linking $Name.js + $Name.wasm..."
    $entryObj = Join-Path $obj $Entry
    $out = Join-Path $dist "$Name.js"
    & $empp.Source @lflags $entryObj @coreObjs "-sEXPORTED_FUNCTIONS=$Exports" -o $out
    if ($LASTEXITCODE -ne 0) { throw "Linking $Name failed" }
}
Invoke-Link "uwu_decoder" "wasm_dec.o" "_wasm_alloc,_wasm_free,_wasm_last_error,_wasm_decode,_wasm_parts,_wasm_decode_part,_wasm_chunk,_wasm_anim_open,_wasm_anim_next,_wasm_anim_close"
Invoke-Link "uwu_encoder" "wasm_enc.o" "_wasm_alloc,_wasm_free,_wasm_last_error,_wasm_encode"

# The extension runs the same files as the npm package.
$extUwu = Join-Path $ext "uwu"
New-Item -ItemType Directory -Force -Path (Join-Path $extUwu "dist") | Out-Null
Copy-Item -Force (Join-Path $dist "uwu_decoder.js"), (Join-Path $dist "uwu_decoder.wasm") (Join-Path $extUwu "dist")
Copy-Item -Force (Join-Path $here "npm/index.js"), (Join-Path $here "npm/parts.js"), (Join-Path $here "npm/png.js") $extUwu
Copy-Item -Force (Join-Path (Join-Path $here "..") "LICENSE") (Join-Path $here "npm")
Write-Host "Done: wasm/npm/dist, and the decoder copied to integrations/browser_ext/uwu."
