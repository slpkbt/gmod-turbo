param(
    [string]$GModPath = ""
)

$ErrorActionPreference = "Stop"

function Find-GModPath {
    $candidates = New-Object System.Collections.Generic.List[string]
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
if (-not $GModPath) {
    throw "Garry's Mod folder not found. Pass -GModPath '<path-to-GarrysMod>'."
}

$TargetWin64 = Join-Path $GModPath "bin\win64"
$backupDir   = Join-Path $TargetWin64 "_gmod_turbo_backup"
$files       = @("d3d9.dll", "d3d9_dxvk.dll", "dxvk.conf", "gmod_turbo.ini", "gmod_turbo.log", "gmodturbo_probe.exe")

foreach ($f in $files) {
    $dst = Join-Path $TargetWin64 $f
    if (Test-Path $dst) {
        Remove-Item $dst -Force
        Write-Host "[uninstall] Removed $dst"
    }
    $bak = Join-Path $backupDir $f
    if (Test-Path $bak) {
        Move-Item $bak $dst -Force
        Write-Host "[uninstall] Restored original $f from backup"
    }
}

Get-ChildItem $TargetWin64 -Filter "*.dxvk-cache" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
Get-ChildItem $TargetWin64 -Filter "*.turbo_old"  -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue

if ((Test-Path $backupDir) -and ((Get-ChildItem $backupDir | Measure-Object).Count -eq 0)) {
    Remove-Item $backupDir -Force
}

Write-Host "GModTurbo completely uninstalled."
