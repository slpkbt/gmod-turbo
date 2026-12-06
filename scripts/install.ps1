param(
    [string]$GModPath = "",
    [ValidateSet("Quality", "Balanced", "MaxFPS", "Extreme")]
    [string]$Preset = "Quality",
    [switch]$AddDefenderExclusion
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
if (-not $GModPath -or -not (Test-Path (Join-Path $GModPath "bin\win64\launcher.dll"))) {
    throw "Garry's Mod x86-64 installation not found! Switch to the 'x86-64' beta branch in Steam (Properties -> Betas -> x86-64) or pass -GModPath '<path>'."
}

$TargetWin64 = Join-Path $GModPath "bin\win64"
$SourceWin64 = Join-Path $PSScriptRoot "bin\win64"

if (-not (Test-Path $SourceWin64)) {
    throw "Source files not found at $SourceWin64. Run install.ps1 from the extracted release folder."
}

# Auto-check Vulkan runtime presence
$hasVulkan = Test-Path (Join-Path $env:SystemRoot "System32\vulkan-1.dll")
if (-not $hasVulkan) {
    Write-Warning "vulkan-1.dll not found in System32. GModTurbo will automatically disable DXVK and use native D3D9 + CPU/LuaJIT/Workshop patches."
}

$files = @("d3d9.dll", "d3d9_dxvk.dll", "dxvk.conf", "gmod_turbo.ini")
$backupDir = Join-Path $TargetWin64 "_gmod_turbo_backup"
$needsRestart = $false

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

# Apply selected preset & Vulkan fallback automatically in gmod_turbo.ini
$iniDst = Join-Path $TargetWin64 "gmod_turbo.ini"
if (Test-Path $iniDst) {
    $iniText = Get-Content $iniDst -Raw
    $iniText = $iniText -replace '(?m)^Preset=.*$', "Preset=$Preset"
    if (-not $hasVulkan) {
        $iniText = $iniText -replace '(?m)^UseDXVK=.*$', "UseDXVK=0"
    }
    Set-Content $iniDst $iniText -NoNewline -Encoding ASCII
    Write-Host "[install] Configured Preset=$Preset, UseDXVK=$(if ($hasVulkan) {'1 (Vulkan detected)'} else {'0 (Fallback DX9)'})"
}

# Optional Windows Defender exclusion for garrysmod/cache/lua & workshop (speeds up 1500+ Lua file joins)
if ($AddDefenderExclusion) {
    $isAdmin = ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    if ($isAdmin) {
        $luaCache = Join-Path $GModPath "garrysmod\cache\lua"
        $wsCache  = Join-Path $GModPath "garrysmod\cache\workshop"
        New-Item -ItemType Directory -Force $luaCache, $wsCache | Out-Null
        Add-MpPreference -ExclusionPath $luaCache, $wsCache -ErrorAction SilentlyContinue
        Write-Host "[install] Added Windows Defender exclusions for cache\lua and cache\workshop."
    } else {
        Write-Warning "Skipping -AddDefenderExclusion (re-run PowerShell as Administrator to enable it)."
    }
}

Write-Host ""
if ($needsRestart) {
    Write-Host "GModTurbo v4.0 installed (hot-replaced) — RESTART Garry's Mod to activate."
} else {
    Write-Host "GModTurbo v4.0 installed successfully to: $TargetWin64"
}
Write-Host "In-game hotkeys: F11 = Control Menu | Alt+F11 = 10s Combat Profiler | Shift+F11 = Hot-Reload INI | Ctrl+F11 = Pin Loading HUD"
Write-Host "FastBoot v2 auto-injects -novid -nohltv -nopreload -nojoy -nosteamcontroller at runtime (zero Steam launch options needed!)"
Write-Host "Telemetry log:   $TargetWin64\gmod_turbo.log"
