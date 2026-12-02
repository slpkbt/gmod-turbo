param(
    [string]$GModPath = ""
)

$ErrorActionPreference = "Stop"

function Find-GModPath {
    $candidates = New-Object System.Collections.Generic.List[string]

    # 1. Auto-detect via Steam registry + libraryfolders.vdf
    try {
        $steamPath = (Get-ItemProperty -Path "HKCU:\Software\Valve\Steam" -Name "SteamPath" -ErrorAction SilentlyContinue).SteamPath
        if ($steamPath) {
            $steamPath = $steamPath -replace '/', '\'
            $candidates.Add((Join-Path $steamPath "steamapps\common\GarrysMod"))
            $vdf = Join-Path $steamPath "steamapps\libraryfolders.vdf"
            if (Test-Path $vdf) {
                $content = Get-Content $vdf -Raw
                foreach ($m in [regex]::Matches($content, '"path"\s+"([^"]+)"')) {
                    $lib = $m.Groups[1].Value -replace '\\\\', '\'
                    $candidates.Add((Join-Path $lib "steamapps\common\GarrysMod"))
                }
            }
        }
    } catch {}

    # 2. Fallback common paths
    foreach ($drive in @("C", "D", "E", "F", "G")) {
        $candidates.Add("${drive}:\SteamLibrary\steamapps\common\GarrysMod")
        $candidates.Add("${drive}:\Program Files (x86)\Steam\steamapps\common\GarrysMod")
    }

    foreach ($c in ($candidates | Select-Object -Unique)) {
        if (Test-Path (Join-Path $c "bin\win64\launcher.dll")) { return $c }
    }
    return $null
}

if (-not $GModPath) {
    $GModPath = Find-GModPath
}
if (-not $GModPath -or -not (Test-Path (Join-Path $GModPath "bin\win64\launcher.dll"))) {
    throw "Garry's Mod x86-64 installation not found! Make sure you opted into the 'x86-64' beta in Steam, or pass -GModPath '<path-to-GarrysMod>'."
}

$TargetWin64 = Join-Path $GModPath "bin\win64"
$SourceWin64 = Join-Path $PSScriptRoot "bin\win64"

if (-not (Test-Path $SourceWin64)) {
    throw "Source files not found at $SourceWin64. Run install.ps1 from the extracted release folder."
}

$files = @("d3d9.dll", "d3d9_dxvk.dll", "dxvk.conf", "gmod_turbo.ini")
$backupDir = Join-Path $TargetWin64 "_gmod_turbo_backup"
$needsRestart = $false

# Clean up any leftover .turbo_old files from previous hot-install
Get-ChildItem $TargetWin64 -Filter "*.turbo_old" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue

foreach ($f in $files) {
    $dst = Join-Path $TargetWin64 $f
    $src = Join-Path $SourceWin64 $f
    if ((Test-Path $dst) -and -not (Test-Path (Join-Path $backupDir $f))) {
        New-Item -ItemType Directory -Force $backupDir | Out-Null
        Copy-Item $dst (Join-Path $backupDir $f) -Force -ErrorAction SilentlyContinue
    }
    try {
        Copy-Item $src $dst -Force -ErrorAction Stop
        Write-Host "[install] Installed $f -> $dst"
    } catch {
        $old = "$dst.$(Get-Random).turbo_old"
        Rename-Item $dst $old -Force
        Copy-Item $src $dst -Force
        $needsRestart = $true
        Write-Host "[install] Hot-replaced locked $f -> $dst (restart Garry's Mod to activate)"
    }
}

Write-Host ""
if ($needsRestart) {
    Write-Host "GModTurbo installed (hot-replaced while game was running) — RESTART Garry's Mod to activate."
} else {
    Write-Host "GModTurbo installed successfully to: $TargetWin64"
}
Write-Host "Launch Garry's Mod (64-bit). Live telemetry log: $TargetWin64\gmod_turbo.log"
