param(
    [ValidateSet("Debug", "Release")]
    [string]$Config = "Release",
    [switch]$RunTests = $true
)

$ErrorActionPreference = "Stop"

New-Item -ItemType Directory -Force -Path "build" | Out-Null

$cxxFlags = @("-std=c++20", "-Wall", "-Wextra", "-Wpedantic", "-Iinclude")
if ($Config -eq "Release") {
    $cxxFlags += @("-O3", "-march=native", "-DNDEBUG")
} else {
    $cxxFlags += @("-O0", "-g")
}

Write-Host "[build] Compiling test_v1_oracle ($Config)..."
& g++ @cxxFlags tests/test_v1_oracle.cpp -o build/test_v1_oracle.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[build] Compiling test_v2_engine ($Config)..."
& g++ @cxxFlags tests/test_v2_and_map.cpp -o build/test_v2_engine.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[build] Compiling test_v3_engine ($Config)..."
& g++ @cxxFlags tests/test_v3_and_bitmap.cpp -o build/test_v3_engine.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[build] Compiling test_phase4_pipeline ($Config)..."
& g++ @cxxFlags -pthread tests/test_phase4_pipeline.cpp -o build/test_phase4_pipeline.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[build] Compiling test_nse_tbt ($Config)..."
& g++ @cxxFlags -pthread tests/test_nse_tbt.cpp -o build/test_nse_tbt.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[build] Compiling fuzz_diff ($Config)..."
& g++ @cxxFlags tests/fuzz_diff.cpp -o build/fuzz_diff.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[build] Compiling lob_benchmark ($Config)..."
& g++ @cxxFlags -pthread benchmarks/lob_benchmark.cpp -o build/lob_benchmark.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[build] Compiling lob_cli ($Config)..."
& g++ @cxxFlags -pthread src/lob_cli.cpp -o build/lob_cli.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$msysPy = "C:\msys64\ucrt64\bin\python.exe"
if (Test-Path $msysPy) {
    Write-Host "[build] Compiling Python C++ extension build/lob_py.pyd..."
    & g++ @cxxFlags -shared -Wno-missing-field-initializers "-IC:/msys64/ucrt64/include/python3.14" python/lob_py.cpp "C:/msys64/ucrt64/lib/libpython3.14.dll.a" -o build/lob_py.pyd
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

if ($RunTests) {
    Write-Host "[test] Running build/test_v1_oracle.exe..."
    & .\build\test_v1_oracle.exe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[test] Running build/test_v2_engine.exe..."
    & .\build\test_v2_engine.exe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[test] Running build/test_v3_engine.exe..."
    & .\build\test_v3_engine.exe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[test] Running build/test_phase4_pipeline.exe..."
    & .\build\test_phase4_pipeline.exe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[test] Running build/test_nse_tbt.exe..."
    & .\build\test_nse_tbt.exe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[test] Running build/fuzz_diff.exe --ops=250000..."
    & .\build\fuzz_diff.exe --ops=250000
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

