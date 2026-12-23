$ErrorActionPreference = "Stop"
Set-Location "S:\Gemini\apex_lob"
New-Item -ItemType Directory -Force -Path "build" | Out-Null

Write-Host "Building C++20 shared library (build/lob_engine.dll)..."
g++ -std=c++20 -O3 -shared -Icpp/include cpp/src/c_api.cpp -o build/lob_engine.dll -static -static-libgcc -static-libstdc++
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Building C++20 unit tests (build/lob_tests.exe)..."
g++ -std=c++20 -O2 -Wall -Wextra -Icpp/include cpp/tests/test_lob.cpp -o build/lob_tests.exe -static-libgcc -static-libstdc++
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Building C++20 benchmark (build/lob_bench.exe)..."
g++ -std=c++20 -O3 -Wall -Wextra -Icpp/include cpp/bench/bench_lob.cpp -o build/lob_bench.exe -static-libgcc -static-libstdc++
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Building C++20 L2 latency-race replay engine (build/lob_replay.exe)..."
g++ -std=c++20 -O3 -Wall -Wextra -Icpp/include cpp/bench/replay_latency.cpp -o build/lob_replay.exe -static-libgcc -static-libstdc++
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Build succeeded!"
