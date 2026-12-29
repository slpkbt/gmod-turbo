$ErrorActionPreference = "Stop"

$Root = $PSScriptRoot
$ZigExe = (Get-Command zig -ErrorAction SilentlyContinue).Source
if (-not $ZigExe) {
    $ZigExe = (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter "zig.exe" -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
}
if (-not $ZigExe) {
    throw "zig.exe not found! Install Zig (e.g. 'winget install zig.zig') and retry."
}

# Auto-download official DXVK 3.2 if not cached locally
$DxvkVersion = "3.2"
$DxvkDir = Join-Path $Root "third_party\dxvk"
$DxvkSrc = Join-Path $DxvkDir "dxvk-$DxvkVersion\x64\d3d9.dll"
if (-not (Test-Path $DxvkSrc)) {
    Write-Host "[build] Downloading official DXVK $DxvkVersion..."
    New-Item -ItemType Directory -Force $DxvkDir | Out-Null
    $tarPath = Join-Path $Root "third_party\dxvk-$DxvkVersion.tar.gz"
    curl.exe -sL "https://github.com/doitsujin/dxvk/releases/download/v$DxvkVersion/dxvk-$DxvkVersion.tar.gz" -o $tarPath
    tar.exe -xzf $tarPath -C $DxvkDir
    if (-not (Test-Path $DxvkSrc)) {
        throw "Failed to extract DXVK $DxvkVersion to $DxvkSrc"
    }
}

Write-Host "[build] Using Zig: $ZigExe"
$DistDir = Join-Path $Root "dist\GModTurbo-x64"
$BinDir  = Join-Path $DistDir "bin\win64"
New-Item -ItemType Directory -Force $BinDir | Out-Null

$OutDll = Join-Path $BinDir "d3d9.dll"
$Src1   = Join-Path $Root "src\d3d9_proxy.cpp"
$Src2   = Join-Path $Root "src\engine_patch.cpp"
$Src3   = Join-Path $Root "src\workshop_turbo.cpp"
$Src4   = Join-Path $Root "src\loading_hud.cpp"
$Src5   = Join-Path $Root "src\mem_turbo.cpp"
$Src6   = Join-Path $Root "src\render_turbo.cpp"
$Src7   = Join-Path $Root "src\turbo_menu.cpp"
$Src8   = Join-Path $Root "src\server_browser_turbo.cpp"
$Src9   = Join-Path $Root "src\surface_turbo.cpp"
$Src10  = Join-Path $Root "src\filesystem_turbo.cpp"
$Src11  = Join-Path $Root "src\fastdl_turbo.cpp"
$Settings = Join-Path $Root "src\config.cpp"
$Console = Join-Path $Root "src\console.cpp"
$LzmaC  = Join-Path $Root "third_party\lzma\LzmaDec.c"
$LzmaO  = Join-Path $Root "third_party\lzma\LzmaDec.o"
$Def    = Join-Path $Root "src\d3d9.def"

Write-Host "[build] Compiling 7-Zip LZMA decoder (C)..."
& $ZigExe cc -target x86_64-windows-gnu -O3 -DNDEBUG -c $LzmaC -o $LzmaO
if ($LASTEXITCODE -ne 0) {
    throw "LZMA C compilation failed with exit code $LASTEXITCODE"
}

Write-Host "[build] Compiling native x64 d3d9.dll..."
& $ZigExe c++ `
    -target x86_64-windows-gnu `
    -O3 -std=c++20 -DNDEBUG -DTURBO_RUNTIME `
    -shared `
    $Src1 $Src2 $Src3 $Src4 $Src5 $Src6 $Src7 $Src8 $Src9 $Src10 $Src11 $Console $Settings $LzmaO $Def `
    -lcomctl32 -lshlwapi -ldwmapi -lwinmm -lkernel32 -luser32 -ladvapi32 -lgdi32 -liphlpapi -lws2_32 `
    -o $OutDll

if ($LASTEXITCODE -ne 0) {
    throw "Compilation failed with exit code $LASTEXITCODE"
}

$ProbeSrc = Join-Path $Root "src\probe_helper.cpp"
$OutProbe = Join-Path $BinDir "gmodturbo_probe.exe"
Write-Host "[build] Compiling VPN split-tunnel probe helper gmodturbo_probe.exe..."
& $ZigExe c++ `
    -target x86_64-windows-gnu `
    -O3 -std=c++20 -DNDEBUG `
    "-Wl,--subsystem,windows" `
    $ProbeSrc `
    -lws2_32 -lkernel32 `
    -o $OutProbe

if ($LASTEXITCODE -ne 0) {
    throw "gmodturbo_probe.exe compilation failed with exit code $LASTEXITCODE"
}

Copy-Item $DxvkSrc                                     (Join-Path $BinDir "d3d9_dxvk.dll") -Force
Copy-Item (Join-Path $Root "config\dxvk.conf")         (Join-Path $BinDir "dxvk.conf") -Force
Copy-Item (Join-Path $Root "config\gmod_turbo.ini")    (Join-Path $BinDir "gmod_turbo.ini") -Force
Copy-Item (Join-Path $Root "scripts\install.ps1")      (Join-Path $DistDir "install.ps1") -Force
Copy-Item (Join-Path $Root "scripts\uninstall.ps1")    (Join-Path $DistDir "uninstall.ps1") -Force
Copy-Item (Join-Path $Root "README.md")                (Join-Path $DistDir "README.md") -Force
Copy-Item (Join-Path $Root "LICENSE")                  (Join-Path $DistDir "LICENSE") -Force
New-Item -ItemType Directory -Force (Join-Path $DistDir "assets") | Out-Null
Copy-Item (Join-Path $Root "assets\benchmark.png")     (Join-Path $DistDir "assets\benchmark.png") -Force
Copy-Item (Join-Path $Root "assets\architecture.png")  (Join-Path $DistDir "assets\architecture.png") -Force

Remove-Item (Join-Path $BinDir "d3d9.pdb")            -ErrorAction SilentlyContinue
Remove-Item (Join-Path $BinDir "gmodturbo_probe.pdb") -ErrorAction SilentlyContinue
Remove-Item (Join-Path $BinDir "d3d9_proxy.lib")      -ErrorAction SilentlyContinue
Remove-Item (Join-Path $BinDir "gmod_turbo.log") -ErrorAction SilentlyContinue

Push-Location (Join-Path $Root "dist")
tar.exe -a -cf "GModTurbo-x64.zip" "GModTurbo-x64"
Pop-Location

Write-Host "[build] Build OK! Release archive: dist\GModTurbo-x64.zip"
Get-ChildItem $DistDir -Recurse -File | Select-Object FullName, Length | Format-Table -AutoSize
