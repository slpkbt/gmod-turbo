param([switch]$Bench)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    $zig = (Get-Command zig -ErrorAction Stop).Source
    $flags = @('c++', '-target', 'x86_64-windows-gnu', '-O3', '-std=c++20', '-DNDEBUG')
    $out = "dist/ui/run-$PID-$(Get-Date -Format yyyyMMddHHmmss)"
    New-Item -ItemType Directory -Path "$out/shots","$out/legacy" | Out-Null
    $libs = @('-lgdi32','-luser32','-lwinmm')
    & $zig @flags '-DTURBO_RUNTIME' '-DTURBO_UPDATES' tests/ui.cpp src/config.cpp @libs -lwindowscodecs -lole32 -ld3d9 -luuid -o "$out/test.exe"
    if ($LASTEXITCODE) {throw 'UI test build failed'}
    & "$out/test.exe" "$out/shots" | Tee-Object -FilePath "$out/test.txt"
    if ($LASTEXITCODE) {throw 'UI smoke failed'}
    Write-Host "[ui] $out"
    if (!$Bench) {return}
    $legacy = '70c21a32dd7ca7ab706c27cef5d8ed54b5402b01'
    git archive --format=tar "--output=$out/legacy.tar" $legacy src/config.h src/turbo_menu.cpp
    if ($LASTEXITCODE) {throw 'Cannot read the 6.3.0 source revision'}
    tar.exe -xf "$out/legacy.tar" -C "$out/legacy"
    if ($LASTEXITCODE) {throw 'Cannot extract the archived UI'}
    & $zig @flags '-DTURBO_UI_LEGACY' "-I$out/legacy/src" tests/ui_bench.cpp @libs -o "$out/bench63.exe"
    if ($LASTEXITCODE) {throw 'Legacy UI benchmark build failed'}
    & $zig @flags '-DTURBO_RUNTIME' tests/ui_bench.cpp src/config.cpp @libs -o "$out/bench7.exe"
    if ($LASTEXITCODE) {throw 'UI benchmark build failed'}
    $rows = @('round,case,n,mean_us,median_us,p95_us')
    foreach($round in 1..4) {
        $order = if ($round -in 1,4) {63,7} else {7,63}
        foreach($version in $order) {
            $result = & "$out/bench$version.exe"
            if ($LASTEXITCODE -or !$result) {throw "Benchmark $version failed"}
            foreach ($line in $result) { $rows += "$round,$line" }
        }
    }
    $rows | Set-Content "$out/cpu.csv" -Encoding ascii
    $rows
} finally {
    Pop-Location
}
