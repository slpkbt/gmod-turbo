param(
    [string]$OutRoot = "$PSScriptRoot\dist",
    [string]$DxvkCache = "$PSScriptRoot\third_party\dxvk",
    [switch]$Offline,
    [string]$SignKey,
    [string]$LabVersion,
    [string]$LabPublicKey,
    [int]$LabPort,
    [switch]$LabProbe
)
$ErrorActionPreference = "Stop"
$Root = $PSScriptRoot
$Version = [IO.File]::ReadAllText("$Root\VERSION").Trim()
$PublicPath = "$Root\updater\public.xml"
if ($LabPort -or $LabVersion -or $LabPublicKey -or $LabProbe) {
    if (!$LabPort -or !$LabPublicKey -or !$LabVersion) { throw 'Isolated lab builds require all three overrides' }
    $Version = $LabVersion
    $PublicPath = (Resolve-Path -LiteralPath $LabPublicKey).Path
    if ((Get-FileHash -LiteralPath $PublicPath).Hash -eq (Get-FileHash -LiteralPath "$Root\updater\public.xml").Hash) {
        throw 'Use a separate test key for the loopback lab.'
    }
}
if ($Version -cnotmatch '^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(-[A-Za-z0-9.-]+)?$') { throw 'Invalid VERSION' }
$OutRoot = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutRoot)
$DxvkCache = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($DxvkCache)
$ZigExe = (Get-Command zig -ErrorAction SilentlyContinue).Source
if (-not $ZigExe) {
    $ZigExe = (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter zig.exe -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
}
if (-not $ZigExe) { throw "Install Zig 0.17.1 for Windows x64." }
$ZigVersion = & $ZigExe version
if ($ZigVersion -ne '0.17.1') { throw "Release builds require Zig 0.17.1 (found $ZigVersion)." }
$ZigDir = Split-Path $ZigExe
if (-not (Test-Path -LiteralPath "$ZigDir\lib\libcxx\LICENSE.TXT")) {
    $ZigDir = Split-Path @((Get-Item -LiteralPath $ZigExe).Target)[0]
}

function Assert-Hash($Path, $Expected) {
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Expected) {
        throw "SHA256 mismatch: $Path"
    }
}

$Dxvk = "$DxvkCache\dxvk-3.2\x64\d3d9.dll"
$DxvkHash = 'D96BBB820D63B6A6EDA58631136F16165776B2D2D6271DA3F519825B27130B9D'
if (-not [IO.File]::Exists($Dxvk)) {
    if ($Offline -and -not [IO.File]::Exists("$DxvkCache\dxvk-3.2.tar.gz")) { throw "Offline build needs the DXVK 3.2 cache at $Dxvk" }
    [IO.Directory]::CreateDirectory($DxvkCache) | Out-Null
    $TarHash = '17449ED21602377971289EB2984750699825AC1BAC3BBFA2426B2BBA0F355692'
    $Tar = "$DxvkCache\dxvk-3.2.tar.gz"
    if (-not [IO.File]::Exists($Tar)) {
        $Download = "$Tar.$([guid]::NewGuid().ToString('N')).part"
        curl.exe -fsSL --retry 2 https://github.com/doitsujin/dxvk/releases/download/v3.2/dxvk-3.2.tar.gz -o $Download
        if ($LASTEXITCODE) { throw "DXVK download failed ($LASTEXITCODE)." }
        Assert-Hash $Download $TarHash
        [IO.File]::Move($Download, $Tar)
    }
    Assert-Hash $Tar $TarHash
    tar.exe -xzf $Tar -C $DxvkCache dxvk-3.2/x64/d3d9.dll
    if ($LASTEXITCODE) { throw "DXVK extraction failed ($LASTEXITCODE)." }
}
Assert-Hash $Dxvk $DxvkHash

function Invoke-ReleaseBuild($Stage) {
    & "$Root\scripts\build-updater.ps1" -Stage $Stage -Version $Version -PublicPath $PublicPath -LabPort $LabPort
    $worker = (Get-FileHash -LiteralPath "$Stage\GModTurbo.Update.exe").Hash.ToLowerInvariant()
    $defines = @('-DTURBO_UPDATES', ('-DTURBO_VERSION="' + $Version + '"'), ('-DTURBO_WORKER_HASH="' + $worker + '"'))
    $flags = @('-target','x86_64-windows-gnu','-O3','-DNDEBUG','-g0')
    $lzma = "$Stage\LzmaDec.o"
    & $ZigExe cc @flags -c "$Root\third_party\lzma\LzmaDec.c" -o $lzma
    if ($LASTEXITCODE) { throw "LZMA compilation failed ($LASTEXITCODE)." }
    $sources = @(
        'd3d9_proxy','engine_patch','workshop_turbo','loading_hud','mem_turbo',
        'render_turbo','turbo_menu','server_browser_turbo','surface_turbo',
        'filesystem_turbo','fastdl_turbo','console','config','updates'
    ) | ForEach-Object { "$Root\src\$_.cpp" }
    $libs = @('-lcomctl32','-lshlwapi','-ldwmapi','-lwinmm','-lkernel32','-luser32','-ladvapi32','-lgdi32','-liphlpapi','-lws2_32')
    if ($LabProbe) {
        $defines += @('-DTURBO_UPDATE_PROBE',"-I$Root\tests")
        $libs += @('-lwindowscodecs','-lole32','-luuid')
    }
    & $ZigExe c++ @flags -std=c++20 -s -DTURBO_RUNTIME @defines -shared @sources $lzma "$Root\src\d3d9.def" @libs -o "$Stage\d3d9.dll"
    if ($LASTEXITCODE) { throw "Proxy compilation failed ($LASTEXITCODE)." }
    & $ZigExe c++ @flags -std=c++20 -s '-Wl,--subsystem,windows' "$Root\src\probe_helper.cpp" -lws2_32 -lkernel32 -o "$Stage\gmodturbo_probe.exe"
    if ($LASTEXITCODE) { throw "Probe compilation failed ($LASTEXITCODE)." }
}

# Never glob dist. Include only the files copied from this build's inputs.
function Write-Release($Stage) {
    $items = [ordered]@{
        'bin/win64/GModTurbo.Update.exe' = "$Stage\GModTurbo.Update.exe"
        'bin/win64/d3d9.dll'             = "$Stage\d3d9.dll"
        'bin/win64/d3d9_dxvk.dll'       = $Dxvk
        'bin/win64/gmodturbo_probe.exe' = "$Stage\gmodturbo_probe.exe"
        'bin/win64/gmod_turbo.ini'      = "$Root\config\gmod_turbo.ini"
        'bin/win64/dxvk.conf'           = "$Root\config\dxvk.conf"
        'install.ps1'                   = "$Root\scripts\install.ps1"
        'uninstall.ps1'                 = "$Root\scripts\uninstall.ps1"
        'setup.ps1'                     = "$Root\scripts\setup.ps1"
        'INSTALL.md'                    = "$Root\release7\INSTALL.md"
        'LICENSE'                       = "$Root\LICENSE"
        'licenses/DXVK.txt'             = "$Root\release7\licenses\DXVK.txt"
        'licenses/LZMA.txt'             = "$Root\release7\licenses\LZMA.txt"
        'licenses/Zig.txt'              = "$ZigDir\LICENSE"
        'licenses/MinGW.txt'            = "$ZigDir\lib\libc\mingw\COPYING"
        'licenses/libcxx.txt'           = "$ZigDir\lib\libcxx\LICENSE.TXT"
        'licenses/libcxxabi.txt'        = "$ZigDir\lib\libcxxabi\LICENSE.TXT"
        'licenses/libunwind.txt'        = "$ZigDir\lib\libunwind\LICENSE.TXT"
    }
    if ([IO.File]::Exists("$Root\release7\CHANGELOG.md")) { $items['CHANGELOG.md'] = "$Root\release7\CHANGELOG.md" }
    # Normalize repository text after checkout (autocrlf true/false).
    foreach ($key in @($items.Keys)) {
        if ($key -match '\.(dll|exe)$' -or $items[$key].StartsWith("$ZigDir\")) { continue }
        $text = [IO.File]::ReadAllText($items[$key]).Replace("`r`n","`n")
        $items[$key] = Join-Path $Stage ([IO.Path]::GetFileName($key))
        [IO.File]::WriteAllText($items[$key], $text.Replace("`n","`r`n"), [Text.UTF8Encoding]::new($false))
    }
    $checksums = foreach ($key in $items.Keys) {
        if ($key.StartsWith('bin/')) {
            $hash = (Get-FileHash -LiteralPath $items[$key] -Algorithm SHA256).Hash.ToLowerInvariant()
            "$hash  $key"
        }
    }
    $items['payload.sha256'] = "$Stage\payload.sha256"
    [IO.File]::WriteAllLines($items['payload.sha256'], [string[]]$checksums, [Text.Encoding]::ASCII)

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::Open("$Stage\GModTurbo-x64.zip", 'Create')
    try {
        foreach ($key in $items.Keys) {
            $entry = $zip.CreateEntry("GModTurbo-x64/$key")
            $entry.LastWriteTime = [DateTimeOffset]::FromUnixTimeSeconds([long]$env:SOURCE_DATE_EPOCH)
            $entry.ExternalAttributes = 0
            $src = [IO.File]::OpenRead($items[$key])
            try {
                $dst = $entry.Open()
                try { $src.CopyTo($dst) } finally { $dst.Dispose() }
            } finally { $src.Dispose() }
        }
    } finally { $zip.Dispose() }
    $hash = (Get-FileHash -LiteralPath "$Stage\GModTurbo-x64.zip").Hash.ToLowerInvariant()
    [IO.File]::WriteAllText("$Stage\GModTurbo-x64.zip.sha256", "$hash  GModTurbo-x64.zip" + [Environment]::NewLine, [Text.Encoding]::ASCII)
    foreach ($key in $items.Keys) {
        $dest = "$OutRoot\GModTurbo-x64\$key"
        [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dest)) | Out-Null
        [IO.File]::Copy($items[$key], $dest, $true)
    }
    foreach ($name in 'GModTurbo-x64.zip','GModTurbo-x64.zip.sha256') {
        [IO.File]::Copy("$Stage\$name", "$OutRoot\$name", $true)
    }
    Write-Host "[build] $hash  $OutRoot\GModTurbo-x64.zip"
}

$PreviousEpoch = $env:SOURCE_DATE_EPOCH
$Stage = Join-Path $OutRoot ([guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $Stage | Out-Null
try {
    $env:SOURCE_DATE_EPOCH = '1767225600'
    Write-Host "[build] Zig $ZigVersion | Release x64 | DXVK 3.2"
    Invoke-ReleaseBuild $Stage
    Write-Release $Stage
    & "$Root\scripts\update-manifest.ps1" -OutRoot $OutRoot -Version $Version -PublicPath $PublicPath -SignKey $SignKey
} finally {
    $env:SOURCE_DATE_EPOCH = $PreviousEpoch
    Remove-Item -LiteralPath $Stage -Recurse -Force
}
