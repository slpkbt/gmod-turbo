param([Parameter(Mandatory)][string]$BasePackage, [Parameter(Mandatory)][string]$Stage)
$ErrorActionPreference='Stop'
$root=Split-Path -Parent $PSScriptRoot
if(Test-Path -LiteralPath $Stage){throw 'Choose a fresh lab output'}
$bin=New-Item -ItemType Directory -Path "$Stage/bin/win64"
foreach($f in 'd3d9_dxvk.dll','dxvk.conf','gmod_turbo.ini'){
    Copy-Item -LiteralPath "$BasePackage/bin/win64/$f" -Destination $bin.FullName
}
$proxy=Get-Content -LiteralPath "$root/src/d3d9_proxy.cpp" -Raw -Encoding utf8
$marker='    TurboMenu_Render(dev, wnd ? wnd : focus);'
if ($proxy.Split([string[]]@($marker),[StringSplitOptions]::None).Length -ne 2){ throw 'Unexpected Present code' }
$proxy=$proxy.Replace('#include <d3d9.h>',('#include <d3d9.h>'+[Environment]::NewLine+'#include "overlay_probe.h"')).Replace($marker,($marker+' lab::test(dev,focus);'))
[IO.File]::WriteAllText("$($bin.FullName)\lab.cpp",$proxy)
$flags=@('-target','x86_64-windows-gnu','-O3','-DNDEBUG','-g0')
& zig cc @flags -c "$root/third_party/lzma/LzmaDec.c" -o "$Stage/lzma.o"
if ($LASTEXITCODE) { throw 'LZMA compilation failed' }
$src=@('engine_patch','workshop_turbo','loading_hud','mem_turbo','render_turbo','turbo_menu','server_browser_turbo','surface_turbo','filesystem_turbo','fastdl_turbo','console','config') | ForEach-Object { "$root/src/$_.cpp" }
& zig c++ @flags -std=c++20 -s -DTURBO_RUNTIME -shared "-I$root/src" "-I$PSScriptRoot" "$Stage/bin/win64/lab.cpp" @src "$Stage/lzma.o" "$root/src/d3d9.def" -lcomctl32 -lshlwapi -ldwmapi -lwinmm -lkernel32 -luser32 -ladvapi32 -lgdi32 -liphlpapi -lws2_32 -lwindowscodecs -lole32 -luuid -o "$Stage/bin/win64/d3d9.dll"
if ($LASTEXITCODE) { throw 'Visual lab compilation failed' }
