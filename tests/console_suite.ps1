# Compile and run the native UI tests on private desktops. No game is launched.
# Run from a PowerShell 7 terminal. -Compare needs local history through 907f4c0.
param([switch]$Compare)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    $out = 'dist/console/replay-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff')
    New-Item -ItemType Directory -Path $out | Out-Null
    $flags = @('-target','x86_64-windows-gnu','-O3','-UNDEBUG','-std=c++20','-Isrc')
    $libs = @('-lcomctl32','-ldwmapi','-luser32','-lgdi32')
    if ($Compare) {
        $source = git show 907f4c0:src/console.cpp
        if ($LASTEXITCODE -or !$source) { throw 'Baseline source unavailable' }
        Set-Content -Encoding utf8 -Path "$out/original.cpp" -Value $source
    }
    $runs = @()
    foreach ($test in 'console','console_capture','console_bench','console_delta','console_queue','console_pressure','console_stress') {
        $extra = @()
        $inputFile = "tests/$test.cpp"
        if ($test -eq 'console_capture') { $extra = @('-lole32','-luuid','-lwindowscodecs') }
        if ($Compare -and $test -in 'console_bench','console_delta','console_queue','console_pressure') {
            $copy = (Get-Content -Raw -Encoding utf8 $inputFile).Replace('../src/console.cpp','original.cpp')
            if (!$copy.Contains('"original.cpp"')) { throw 'Unexpected benchmark source' }
            Set-Content -Encoding utf8 -Path "$out/$test-old.cpp" -Value $copy
            & zig c++ @flags "$out/$test-old.cpp" -o "$out/$test-old.exe" @libs
            if ($LASTEXITCODE) { throw "Baseline compilation failed for $test" }
            $runs += "$test-old"
        }
        & zig c++ @flags $inputFile -o "$out/$test.exe" @libs @extra
        if ($LASTEXITCODE) { throw "Compilation failed for $test" }
        $runs += $test
    }
    & zig c++ -target x86_64-windows-gnu -std=c++20 -O3 -DNDEBUG -DTURBO_RUNTIME -Wall -Wextra -Werror -c src/console.cpp -o "$out/console.o"
    if ($LASTEXITCODE) { throw 'Runtime object compilation failed' }
    foreach ($test in $runs) {
        $params = @()
        if ($test -eq 'console_capture') { $params = @($out) }
        $ext = if ($test -in 'console','console_capture') { 'txt' } else { 'csv' }
        Write-Host $test
        & "$out/$test.exe" @params | Tee-Object -FilePath "$out/$test.$ext"
        if ($LASTEXITCODE) { throw "Test failed for $test" }
    }
    & lua tests/console_args.lua | Tee-Object -FilePath "$out/lua.txt"
    if ($LASTEXITCODE) { throw 'Lua completion test failed' }
    Write-Host "Passed. Results in $out"
} finally {
    Pop-Location
}
