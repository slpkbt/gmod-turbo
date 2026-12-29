function Find-GModPath {
    $candidates = New-Object System.Collections.Generic.List[string]
    try {
        $steamPath = (Get-ItemProperty -Path "HKCU:\Software\Valve\Steam" -Name "SteamPath" -ErrorAction SilentlyContinue).SteamPath
        if ($steamPath) {
            $steamPath = $steamPath -replace '/', '\'
            $candidates.Add((Join-Path $steamPath "steamapps\common\GarrysMod"))
            $vdf = Join-Path $steamPath "steamapps\libraryfolders.vdf"
            if (Test-Path $vdf) {
                $content = Get-Content -LiteralPath $vdf -Raw -Encoding UTF8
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

    $found = @($candidates | Select-Object -Unique | Where-Object {
        [IO.File]::Exists("$_\bin\win64\launcher.dll")
    })
    if ($found.Count -ne 1) { throw "Specify the Garry's Mod x64 directory with -GModPath." }
    return $found[0]
}

$payload = @('GModTurbo.Update.exe', 'd3d9_dxvk.dll', 'gmodturbo_probe.exe', 'dxvk.conf', 'gmod_turbo.ini', 'd3d9.dll')
$configs = @('gmod_turbo.ini', 'dxvk.conf')

function Get-TurboHash($Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return '-' }
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Expected a regular file: $Path"
    }
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

function Get-TurboFiles($Dir) {
    $result = [ordered]@{}
    foreach ($name in $payload) { $result[$name] = Get-TurboHash "$Dir\$name" }
    return [pscustomobject]$result
}

function Assert-TurboPayload($Dir) {
    $lines = [IO.File]::ReadAllLines("$PSScriptRoot\payload.sha256")
    foreach ($name in $payload) {
        $hash = Get-TurboHash "$Dir\$name"
        if ($hash -eq '-' -or $lines -notcontains "$hash  bin/win64/$name") {
            throw "Missing or damaged payload: $name. Extract the complete release again."
        }
    }
}

function Initialize-TurboPreset($Path, $Preset) {
    # Only for the verified package template. Mirror normalize(Quality) then
    # TurboSelectPreset in src/config.cpp, including the legacy preset names.
    $fast = [int]($Preset -in 'Performance','MaxFPS','Extreme')
    $scene = [int]($fast -or $Preset -eq 'Balanced')
    $values = @{
        'General.Preset' = $Preset
        'DeepTurbo.NativePropCommands' = $scene
        'DeepTurbo.ParallelScene' = $scene
        'DeepTurbo.EnableHiZOcclusion' = $scene
        'DeepTurbo.EnableStaticPropCull' = $scene
        'DeepTurbo.EnableBoneCache' = $fast
        'DeepTurbo.EnableParticleCull' = $fast
        'DeepTurbo.EnableInterpThrottle' = $fast
        'DeepTurbo.EnableSmartShadows' = 0
        'DeepTurbo.EnableHudRtCache' = 0
        'DeepTurbo.SkipSkyboxLuaPass' = 0
        'Engine.Disable3DSky' = 0
        'FastBoot.SkipStartupWorkshop' = 0
        'FastJoin.SkipRemoteLoadingURL' = 0
        'FastJoin.SkipFastDLSounds' = 0
    }
    $lines = [IO.File]::ReadAllLines($Path)
    for ($i = 0; $i -lt $lines.Length; $i++) {
        if ($lines[$i] -match '^\[(.+)\]$') { $section = $Matches[1] }
        elseif ($lines[$i] -match '^(\w+)=') {
            $key = "$section.$($Matches[1])"
            if ($values.ContainsKey($key)) { $lines[$i] = $Matches[1] + '=' + $values[$key] }
        }
    }
    [IO.File]::WriteAllLines($Path, $lines)
}

function Set-TurboPreset($Path, $Preset) {
    # Round-trip every byte, including the BOM and comments in older code pages.
    $encoding = [Text.Encoding]::GetEncoding(28591)
    $text = $encoding.GetString([IO.File]::ReadAllBytes($Path))
    if ($text.Contains([char]0)) { throw 'Cannot edit binary or UTF-16 settings.' }
    $general = $false
    $value = $null
    foreach ($line in [regex]::Matches($text,'[^\r\n]+')) {
        $s = $line.Value.TrimStart([char[]]@(239,187,191))
        if ($s -match '^\s*\[\s*(.*?)\s*\]\s*$') { $general = $Matches[1] -eq 'General' }
        if ($general -and $s -match '^\s*Preset\s*=') {
            $value = [regex]::Match($line.Value, '(?i)^\s*Preset\s*=\s*([^;#\s]*)').Groups[1]
            $offset = $line.Index + $value.Index
        }
    }
    if ($null -eq $value) {
        $nl = [Environment]::NewLine
        $text += "$nl[General]$nl" + "Preset=$Preset$nl"
    } else {
        $text = $text.Remove($offset,$value.Length).Insert($offset,$Preset)
    }
    [IO.File]::WriteAllBytes($Path, $encoding.GetBytes($text))
}

# Windows can briefly hold a just-written file. Retry only sharing/lock errors
# and ERROR_UNABLE_TO_REMOVE_REPLACED, which leaves both files intact.
function Set-TurboFile($Temp, $Destination) {
    for ($i=0; ; $i++) {
        try {
            [IO.File]::Replace($Temp, $Destination, [NullString]::Value)
            return
        } catch [IO.IOException] {
            $code = $_.Exception.GetBaseException().HResult -band 0xffff
            if ($i -ge 5 -or $code -notin 32,33,1175) { throw }
            Start-Sleep -Milliseconds (50 * ($i+1))
        }
    }
}

function Write-TurboState($Path, $State) {
    $temp = "$Path.$([guid]::NewGuid().ToString('N'))"
    [IO.File]::WriteAllText($temp, (ConvertTo-Json -InputObject $State -Depth 8), [Text.Encoding]::ASCII)
    if ([IO.File]::Exists($Path)) { Set-TurboFile $temp $Path }
    else { [IO.File]::Move($temp, $Path) }
}

function Assert-TurboSnapshot($Vault, $Snapshot) {
    if ($Snapshot.Id -notmatch '^[a-f0-9]{16}$') { throw 'Invalid snapshot identifier.' }
    $dir = "$Vault\$($Snapshot.Id)"
    if ((Get-Item -LiteralPath $dir).Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Unexpected directory link: $dir"
    }
    foreach ($name in $payload) {
        if ((Get-TurboHash "$dir\$name") -ne $Snapshot.Files.$name) {
            throw "Damaged snapshot: $dir\$name"
        }
    }
}

# Only replace a file if it still has the expected content. A restore may be
# restarted halfway through, so an already-restored file is a no-op.
function Restore-TurboFiles($Target, $Source, $Before, $After) {
    foreach ($name in $payload) {
        $dest = "$Target\$name"
        $hash = Get-TurboHash $dest
        if ($hash -eq $After.$name) { continue }
        if ($hash -ne $Before.$name) { throw "File changed during setup: $dest" }
        if ($After.$name -eq '-') {
            [IO.File]::Delete($dest)
        } else {
            $tmp = "$Target\$([guid]::NewGuid().ToString('N')).tmp"
            [IO.File]::Copy("$Source\$name", $tmp)
            try {
                if ((Get-TurboHash $tmp) -ne $After.$name) { throw "Bad staged copy: $name" }
                if ($hash -eq '-') { [IO.File]::Move($tmp, $dest) }
                else { Set-TurboFile $tmp $dest }
            } finally {
                if ([IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) }
            }
        }
    }
    foreach ($name in $payload) {
        if ((Get-TurboHash "$Target\$name") -ne $After.$name) { throw "Verification failed: $name" }
    }
}

function Undo-TurboTransaction($Vault, $Target, $State) {
    $backup = $State.Pending
    Assert-TurboSnapshot $Vault $backup
    if ($backup.UpdateVersion) {
        # Runtime updates never own the user's live settings.
        foreach ($name in $configs) {
            $backup.Files.$name = Get-TurboHash "$Target\$name"
            $backup.Planned.$name = $backup.Files.$name
        }
    }
    Restore-TurboFiles $Target "$Vault\$($backup.Id)" $backup.Planned $backup.Files
    $State.Pending = $null
    Write-TurboState "$Vault\state.json" $State
}

function Invoke-TurboSetup($Game, $Action, $Preset) {
    if (-not $Game) { $Game = Find-GModPath }
    $target = (Get-Item -LiteralPath "$Game\bin\win64").FullName
    if (-not [IO.File]::Exists("$target\launcher.dll")) { throw 'Garry''s Mod x64 launcher.dll not found.' }
    $bundle = "$PSScriptRoot\bin\win64"
    if ($target -eq $bundle) { throw 'Extract the release outside the game directory.' }
    if ($Action -eq 'Install') { Assert-TurboPayload $bundle }

    $vault = "$target\_gmod_turbo_v7"
    $statePath = "$vault\state.json"
    if ($Action -ne 'Install' -and -not [IO.File]::Exists($statePath)) {
        throw 'No managed GMod Turbo 7 installation found. No files changed.'
    }
    $folder = [IO.Directory]::CreateDirectory($vault)
    if ($folder.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Unexpected directory link: $vault" }
    $stageCreated = $false
    $lock = [IO.File]::Open("$vault\setup.lock", 'OpenOrCreate', 'ReadWrite', 'None')
    try {
        $state = [pscustomobject]@{Schema=7; History=@(); Installed=$null; Pending=$null}
        if ((Get-TurboHash $statePath) -ne '-') {
            $state = ConvertFrom-Json -InputObject ([IO.File]::ReadAllText($statePath))
            if ($state.Schema -ne 7 -or $state.History -isnot [array]) { throw "Invalid state: $statePath" }
        }
        foreach ($name in $payload) {
            if ([IO.File]::Exists("$target\$name")) {
                $handle = [IO.File]::Open("$target\$name",'Open','ReadWrite','None')
                $handle.Dispose()
            }
        }
        if ($state.Pending) {
            if ($Action -ne 'Rollback') { throw 'Interrupted operation. Run uninstall.ps1 -Rollback first.' }
            Undo-TurboTransaction $vault $target $state
            Write-Host 'Recovered files from the interrupted operation.'
            return
        }
        if ($state.AwaitingHealth -and $Action -eq 'Install') {
            throw 'Launch the game to confirm the automatic update or use uninstall.ps1 -Rollback.'
        }
        $history = @($state.History)
        $before = Get-TurboFiles $target
        if ($history.Count) {
            foreach ($name in $payload) {
                if ($name -notin $configs -and $before.$name -ne $state.Installed.$name) {
                    throw "Installed binary changed: $name. Restore the installed version first."
                }
            }
        } elseif ($Action -ne 'Install') {
            throw 'No managed GMod Turbo 7 installation found. No files changed.'
        }

        $id = [guid]::NewGuid().ToString('N').Substring(0,16)
        $snapshot = [pscustomobject]@{Id=$id; Files=$before}
        $dir = "$vault\$id"
        if ($Action -eq 'Install') {
            $source = "$dir\stage"
            New-Item -ItemType Directory -Path $source | Out-Null
            $stageCreated = $true
            foreach ($name in $payload) {
                $from = $bundle
                if ($name -in $configs -and $before.$name -ne '-') { $from = $target }
                [IO.File]::Copy("$from\$name","$source\$name")
            }
            if ($Preset) {
                if ($before.'gmod_turbo.ini' -eq '-') { Initialize-TurboPreset "$source\gmod_turbo.ini" $Preset }
                else { Set-TurboPreset "$source\gmod_turbo.ini" $Preset }
            }
            $after = Get-TurboFiles $source
            $history += $snapshot
        } else {
            $index = if ($Action -eq 'Rollback') { $history.Count - 1 } else { 0 }
            $restore = $history[$index]
            Assert-TurboSnapshot $vault $restore
            $source = "$vault\$($restore.Id)"
            # Pending is saved with the original history. Keep its snapshot
            # hashes intact if rollback is interrupted before the final commit.
            $after = $restore.Files.PSObject.Copy()
            if ($Action -eq 'Rollback' -and ($restore.UpdateVersion -or $state.AwaitingHealth)) {
                foreach ($name in $configs) { $after.$name = $before.$name }
            }
            $history = @($history | Select-Object -First $index)
            New-Item -ItemType Directory -Path $dir | Out-Null
        }
        foreach ($name in $payload) {
            if ($before.$name -ne '-') { [IO.File]::Copy("$target\$name","$dir\$name") }
        }
        Assert-TurboSnapshot $vault $snapshot
        Write-Host "[setup] Snapshot: $dir"
        $state.Pending = @{Id=$id; Files=$before; Planned=$after}
        Write-TurboState $statePath $state
        try {
            Restore-TurboFiles $target $source $before $after
            $next = @{Schema=7; History=$history; Installed=$after; Pending=$null}
            Write-TurboState $statePath $next
        } catch {
            Undo-TurboTransaction $vault $target $state
            throw
        }
        Write-Host "[setup] GMod Turbo 7.0.0 | $Action completed | $target"
    } finally {
        $lock.Dispose()
        if ($stageCreated) {
            Remove-Item -LiteralPath $source -Recurse -Force
        }
    }
}
