$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$out = "$root/dist/dual/$PID"
New-Item -ItemType Directory -Path $out -Force | Out-Null
$src = Get-Content "$root/src/d3d9_proxy.cpp" -Raw -Encoding utf8
function Get-Section([string]$first,[string]$end) {
    $a=$src.IndexOf($first)
    $b=$src.IndexOf($end,$a)
    if($a -lt 0 -or $b -le $a){ throw "Missing section $first" }
    $src.Substring($a,$b-$a)
}
$gate=Get-Section 'static std::atomic<HWND> g_deviceFocusHwnd' '// ----'
$hooks=Get-Section 'static HRESULT STDMETHODCALLTYPE Hook_Reset(' 'static HRESULT STDMETHODCALLTYPE Hook_SetRenderTarget('
[IO.File]::WriteAllText("$out/gate.inc",$gate+$hooks)
& zig c++ -target x86_64-windows-gnu -O1 -std=c++20 -DTURBO_RUNTIME "-I$out" "$PSScriptRoot/dual_device.cpp" "$root/src/config.cpp" -lgdi32 -luser32 -lwinmm -liphlpapi -lws2_32 -ld3d9 -o "$out/test.exe"
if ($LASTEXITCODE) {throw 'Build failed'}
& "$out/test.exe"
if ($LASTEXITCODE) {throw 'Dual device smoke failed'}
