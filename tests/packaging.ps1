param([string]$OutRoot = "$PSScriptRoot\..\dist")
$ErrorActionPreference = 'Stop'

function Assert-True($Ok, $What) {
    if (-not $Ok) { throw "FAIL: $What" }
}
function Assert-Rejected([scriptblock]$Run, $Pattern) {
    try { & $Run } catch {
        if ($_.Exception.Message -notmatch $Pattern) { throw }
        return
    }
    throw "Expected refusal matching $Pattern"
}
function Get-Sum($Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash }

function Assert-FreshPreset($Path, $Preset, $Scene, $Throttle) {
    # Effective F11 settings after loading Quality and selecting this preset.
    $values = @{}
    foreach ($line in [IO.File]::ReadAllLines($Path)) {
        if ($line -match '^\[(.+)\]$') { $section = $Matches[1] }
        elseif ($line -match '^(\w+)=(.+)$') { $values.Add("$section.$($Matches[1])", $Matches[2]) }
    }
    Assert-True ($values['General.Preset'] -ceq $Preset) "$Preset name"
    foreach ($key in 'NativePropCommands','ParallelScene','EnableHiZOcclusion','EnableStaticPropCull') {
        Assert-True ($values["DeepTurbo.$key"] -eq "$Scene") "$Preset $key"
    }
    foreach ($key in 'EnableBoneCache','EnableParticleCull','EnableInterpThrottle') {
        Assert-True ($values["DeepTurbo.$key"] -eq "$Throttle") "$Preset $key"
    }
    foreach ($key in 'DeepTurbo.EnableSmartShadows','DeepTurbo.EnableHudRtCache','DeepTurbo.SkipSkyboxLuaPass',
                     'Engine.Disable3DSky','FastBoot.SkipStartupWorkshop','FastJoin.SkipRemoteLoadingURL','FastJoin.SkipFastDLSounds') {
        Assert-True ($values[$key] -eq '0') "$Preset $key"
    }
}

$archive = (Get-Item -LiteralPath "$OutRoot\GModTurbo-x64.zip").FullName
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\dist\packaging")
$work = "$root\$([guid]::NewGuid().ToString('N').Substring(0,10))"
$bundle = "$work\GModTurbo-x64"
$game = "$work\Mock GMod [64]"
$bin = "$game\bin\win64"
$vault = "$bin\_gmod_turbo_v7"
$state = "$vault\state.json"
$ini = "$bin\gmod_turbo.ini"
$install = "$bundle\install.ps1"
$remove = "$bundle\uninstall.ps1"
$web = "$PSScriptRoot\..\scripts\web_install.ps1"
$checksum = (Get-Sum $archive)
Assert-True ([IO.File]::ReadAllText("$archive.sha256").Trim() -eq "$checksum  GModTurbo-x64.zip") 'archive digest'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::OpenRead($archive)
try {
    $names = @()
    foreach ($entry in $zip.Entries) {
        $name = $entry.FullName
        Assert-True ($name.StartsWith('GModTurbo-x64/') -and $name -notmatch '\\|\.\.|\.pdb$|\.lib$|\.log$|\.o$') $name
        Assert-True ($entry.LastWriteTime.ToString('yyyyMMddHHmmss') -eq '20260101000000') "ZIP time $name"
        Assert-True ($entry.Length -gt 0 -and $name -notin $names) "unique nonempty $name"
        $names += $name
    }
    foreach ($name in 'INSTALL.md','LICENSE','licenses/DXVK.txt','licenses/LZMA.txt','licenses/MinGW.txt','licenses/libcxx.txt','payload.sha256') {
        Assert-True ($names -contains "GModTurbo-x64/$name") "missing $name"
    }
} finally { $zip.Dispose() }
New-Item -ItemType Directory -Path $work | Out-Null
try {
    [IO.Compression.ZipFile]::ExtractToDirectory($archive, $work)
    [IO.Directory]::CreateDirectory($bin) | Out-Null
    Assert-Rejected { & $install -GModPath $game } 'launcher.dll'
    [IO.File]::WriteAllText("$bin\launcher.dll",'fixture')
    [IO.File]::WriteAllText("$bin\d3d9.dll",'original')
    [IO.File]::WriteAllText("$bin\other.dxvk-cache",'cache')
    [IO.File]::WriteAllText("$bin\other.turbo_old",'user')
    [IO.File]::WriteAllText("$bin\gmod_turbo.log",'log')
    [IO.Directory]::CreateDirectory("$bin\_gmod_turbo_backup") | Out-Null
    [IO.File]::WriteAllText("$bin\_gmod_turbo_backup\d3d9.dll",'legacy')
    $original = Get-Sum "$bin\d3d9.dll"
    $custom = @"
[General]
Preset=MaxFPS ; keep this
Unknown=42
[DeepTurbo]
EnableBoneCache=0
EnableSmartShadows=1
ParallelScene=0
[ThirdParty]
Preset=Original
"@
    $custom += [Environment]::NewLine + 'Other=' + [char]0x0430 + [char]0x044F
    [IO.File]::WriteAllText($ini, $custom, [Text.Encoding]::UTF8)
    [IO.File]::WriteAllText("$bin\dxvk.conf",'custom graphics')
    $settings = Get-Sum $ini
    Assert-Rejected { & $remove -GModPath $game } 'No managed'
    $probe = "$bundle\bin\win64\gmodturbo_probe.exe"
    [IO.File]::Move($probe,"$probe.save")
    Assert-Rejected { & $install -GModPath $game } 'payload'
    [IO.File]::WriteAllText($probe,'broken')
    Assert-Rejected { & $install -GModPath $game } 'payload'
    [IO.File]::Delete($probe)
    [IO.File]::Move("$probe.save",$probe)
    Assert-True ((Get-Sum "$bin\d3d9.dll") -eq $original -and -not [IO.Directory]::Exists($vault)) 'preflight'
    & $install -GModPath $game
    Assert-True ((Get-Sum $ini) -eq $settings) 'byte-for-byte v6 settings'
    Assert-True ([IO.File]::ReadAllText("$bin\dxvk.conf") -eq 'custom graphics') 'custom dxvk'
    $dll = Get-Sum "$bin\d3d9.dll"
    Assert-True ($dll -eq (Get-Sum "$bundle\bin\win64\d3d9.dll")) 'proxy installed'
    $locked = [IO.File]::Open("$bin\d3d9.dll",'Open','Read','None')
    try { Assert-Rejected { & $install -GModPath $game -Preset Custom } 'Open|d3d9.dll' }
    finally { $locked.Dispose() }
    Assert-True ((Get-Sum $ini) -eq $settings) 'lock prevents partial upgrade'
    & $install -GModPath $game -Preset Performance
    Assert-True ([IO.File]::ReadAllText($ini) -ceq $custom.Replace('MaxFPS','Performance')) 'targeted preset'
    # Simulate a terminated upgrade after the INI changed, before the journal commit.
    $journal = ConvertFrom-Json -InputObject ([IO.File]::ReadAllText($state))
    $snapshot = $journal.History[-1]
    $journal.Pending = @{Id=$snapshot.Id; Files=$snapshot.Files; Planned=$journal.Installed}
    $journal.History = @($journal.History[0])
    $journal.Installed = $snapshot.Files
    [IO.File]::WriteAllText($state,(ConvertTo-Json -InputObject $journal -Depth 8))
    Assert-Rejected { & $install -GModPath $game } 'Interrupted operation'
    & $remove -GModPath $game -Rollback
    Assert-True ((Get-Sum $ini) -eq $settings) 'journal recovery'
    & $install -GModPath $game -Preset Balanced
    Assert-True ([IO.File]::ReadAllText($ini) -ceq $custom.Replace('MaxFPS','Balanced')) 'update keeps all tuning'
    & $remove -GModPath $game -Rollback
    Assert-True ((Get-Sum $ini) -eq $settings -and (Get-Sum "$bin\d3d9.dll") -eq $dll) 'one-step rollback'
    # A manual rollback of a confirmed auto-update must survive an interruption
    # after Pending is durable, even if the user has since edited the INI.
    & $install -GModPath $game
    $journal = ConvertFrom-Json -InputObject ([IO.File]::ReadAllText($state))
    $journal.History[-1] | Add-Member NoteProperty UpdateVersion '7.0.0'
    [IO.File]::WriteAllText($state,(ConvertTo-Json -InputObject $journal -Depth 8))
    [IO.File]::AppendAllText($ini, "`r`n; after update")
    $edited = Get-Sum $ini
    Assert-Rejected {
        . "$bundle\setup.ps1"
        $saveState = ${function:Write-TurboState}
        function Write-TurboState($Path, $State) {
            & $saveState $Path $State
            throw 'Simulated interruption after journal write'
        }
        Invoke-TurboSetup -Game $game -Action Rollback
    } 'Simulated interruption after journal write'
    & $remove -GModPath $game -Rollback
    & $remove -GModPath $game -Rollback
    Assert-True ((Get-Sum $ini) -eq $edited) 'retry preserves current settings'
    [IO.File]::WriteAllText($ini, $custom, [Text.Encoding]::UTF8)
    [IO.File]::WriteAllText("$bin\d3d9.dll",'external mod')
    Assert-Rejected { & $remove -GModPath $game } 'binary changed'
    Assert-True ([IO.File]::ReadAllText("$bin\d3d9.dll") -eq 'external mod') 'external mod survives'
    [IO.File]::Copy("$bundle\bin\win64\d3d9.dll","$bin\d3d9.dll",$true)
    $metadata = ConvertFrom-Json -InputObject ([IO.File]::ReadAllText($state))
    $backup = "$vault\$($metadata.History[0].Id)\d3d9.dll"
    [IO.File]::WriteAllText($backup,'broken')
    Assert-Rejected { & $remove -GModPath $game } 'Damaged snapshot'
    Assert-True ((Get-Sum "$bin\d3d9.dll") -eq $dll) 'no partial restore'
    [IO.File]::WriteAllText($backup,'original')
    & $install -GModPath $game -Preset Quality
    & $remove -GModPath $game
    Assert-True ((Get-Sum "$bin\d3d9.dll") -eq $original -and (Get-Sum $ini) -eq $settings) 'full rollback'
    foreach ($file in 'other.dxvk-cache','other.turbo_old','gmod_turbo.log','_gmod_turbo_backup\d3d9.dll') {
        Assert-True ([IO.File]::Exists("$bin\$file")) "unrelated file $file"
    }
    foreach ($file in 'gmodturbo_probe.exe','d3d9_dxvk.dll','GModTurbo.Update.exe') {
        Assert-True (-not [IO.File]::Exists("$bin\$file")) "absent at baseline $file"
    }

    # Simulate GitHub only at the HTTP response boundary. No test override in the installer.
    $fixture = @{
        Tag = 'v7.0.0'; Preview = $false; Redirect = 'https://release-assets.githubusercontent.com/mock'
        Files = @{}; Downloads = 0; LengthDelta = 0; MissingSignature = $false
    }
    function Get-FixtureResponse($Request) {
        $url = $Request.RequestUri.AbsoluteUri
        $baseUrl = "https://github.com/slpkbt/gmod-turbo/releases/download/$($fixture.Tag)/"
        $reply = [pscustomobject]@{StatusCode=200; Headers=@{}; ContentLength=-1; Stream=$null}
        $reply | Add-Member ScriptMethod GetResponseStream { return $this.Stream }
        $reply | Add-Member ScriptMethod Dispose { if ($this.Stream) { $this.Stream.Dispose() } }
        if ($url -ceq 'https://api.github.com/repos/slpkbt/gmod-turbo/releases/latest') {
            $assets = foreach ($key in $fixture.Files.Keys) {
                if ($fixture.MissingSignature -and $key -eq 'turbo-update.sig') { continue }
                @{name=$key; size=$fixture.Files[$key].Length; state='uploaded'; browser_download_url='https://invalid.example/'}
            }
            $api = @{tag_name=$fixture.Tag; draft=$false; prerelease=$fixture.Preview; assets=$assets}
            $bytes = [Text.Encoding]::UTF8.GetBytes((ConvertTo-Json -InputObject $api -Depth 4))
        } elseif ($url -ceq ($baseUrl + 'GModTurbo-x64.zip')) {
            $fixture.Downloads++
            $reply.StatusCode = 302
            $reply.Headers.Location = $fixture.Redirect
            return $reply
        } elseif ($url -ceq 'https://release-assets.githubusercontent.com/mock') {
            $bytes = $fixture.Files['GModTurbo-x64.zip']
            if ($fixture.LengthDelta) {
                $cut = [byte[]]::new($bytes.Length + $fixture.LengthDelta)
                [Array]::Copy($bytes, $cut, [Math]::Min($bytes.Length, $cut.Length))
                $bytes = $cut
            }
        } elseif ($url -ceq ($baseUrl + 'turbo-update.json')) {
            $bytes = $fixture.Files['turbo-update.json']
        } elseif ($url -ceq ($baseUrl + 'turbo-update.sig')) {
            $bytes = $fixture.Files['turbo-update.sig']
        } else { throw "Unexpected HTTP request: $url" }
        $reply.Stream = [IO.MemoryStream]::new($bytes)
        return $reply
    }

    function Set-FixtureManifest($Changes = @{}) {
        $content = $fixture.Files['GModTurbo-x64.zip']
        $stream = [IO.MemoryStream]::new($content)
        try { $digest = (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash.ToLowerInvariant() }
        finally { $stream.Dispose() }
        $fields = [ordered]@{schema=1; version='7.0.0'; target='win64'; size=$content.Length; sha256=$digest}
        foreach ($key in $Changes.Keys) { $fields[$key] = $Changes[$key] }
        $bytes = [Text.Encoding]::UTF8.GetBytes((ConvertTo-Json -InputObject $fields -Compress))
        $fixture.Files['turbo-update.json'] = $bytes
        $fixture.Files['turbo-update.sig'] = $signer.SignData($bytes,
            [Security.Cryptography.HashAlgorithmName]::SHA256, [Security.Cryptography.RSASignaturePadding]::Pkcs1)
    }
    $pin = [IO.File]::ReadAllText("$PSScriptRoot\..\updater\public.xml").Trim()
    $scriptText = [IO.File]::ReadAllText($web)
    Assert-True ($scriptText.Contains($pin) -and $scriptText.Contains('$request.GetResponse()')) 'web pin and HTTP fixture'
    $offline = $scriptText.Replace('$request.GetResponse()', '(Get-FixtureResponse $request)')
    $web = "$work\offline.ps1"
    $signer = [Security.Cryptography.RSACryptoServiceProvider]::new(3072,[Security.Cryptography.CspParameters]::new(24))
    try {
        $signer.PersistKeyInCsp = $false
        $fixture.Files['GModTurbo-x64.zip'] = [IO.File]::ReadAllBytes($archive)
        Set-FixtureManifest
        [IO.File]::WriteAllText($web, $offline)
        Assert-Rejected { & $web -GModPath $game } 'manifest signature'
        [IO.File]::WriteAllText($web, $offline.Replace($pin, $signer.ToXmlString($false)))
        foreach ($badTag in 'v6.3.0','v7.00.1','v7.0.1-rc.1','v7.0.0/other') {
            $fixture.Tag = $badTag
            Assert-Rejected { & $web -GModPath $game } 'compatible v7'
        }
        $fixture.Tag = 'v7.0.0'
        $fixture.Preview = $true
        Assert-Rejected { & $web -GModPath $game } 'compatible v7'
        $fixture.Preview = $false
        $fixture.MissingSignature = $true
        Assert-Rejected { & $web -GModPath $game } 'invalid asset turbo-update.sig'
        $fixture.MissingSignature = $false
        $fixture.Files['turbo-update.json'][0] = 0
        Assert-Rejected { & $web -GModPath $game } 'manifest signature'
        foreach ($bad in @{schema=2}, @{target='win32'}, @{version='7.0.1'}, @{size=1}, @{sha256='bad'}, @{extra=1}) {
            Set-FixtureManifest $bad
            Assert-Rejected { & $web -GModPath $game } 'Incompatible release manifest|Invalid manifest fields'
        }
        Assert-True ($fixture.Downloads -eq 0) 'manifest required before package request'
        Set-FixtureManifest
        $fixture.LengthDelta = -1
        Assert-Rejected { & $web -GModPath $game } 'Incomplete download'
        $fixture.LengthDelta = 1
        Assert-Rejected { & $web -GModPath $game } 'Exceeded declared size'
        $fixture.LengthDelta = 0
        Set-FixtureManifest @{sha256=('0' * 64)}
        Assert-Rejected { & $web -GModPath $game } 'SHA256 verification'
        $fixture.Redirect = 'https://invalid.example/'
        Assert-Rejected { & $web -GModPath $game } 'Unexpected release host'
        $fixture.Redirect = 'https://release-assets.githubusercontent.com/mock'

        foreach ($invalidEntry in 'GModTurbo-x64/../outside.txt', 'GModTurbo-x64/setup.ps1') {
            $badZip = "$work\$([guid]::NewGuid()).zip"
            [IO.File]::Copy($archive,$badZip)
            $invalid = [IO.Compression.ZipFile]::Open($badZip, 'Update')
            try {
                $stream = $invalid.CreateEntry($invalidEntry).Open()
                try { $stream.WriteByte(1) } finally { $stream.Dispose() }
            } finally { $invalid.Dispose() }
            $fixture.Files['GModTurbo-x64.zip'] = [IO.File]::ReadAllBytes($badZip)
            Set-FixtureManifest
            Assert-Rejected { & $web -GModPath $game } 'Unexpected or duplicate archive entry'
        }
        Assert-True ((Get-Sum $ini) -eq $settings -and (Get-Sum "$bin\d3d9.dll") -eq $original) 'web errors leave game intact'
        $fixture.Files['GModTurbo-x64.zip'] = [IO.File]::ReadAllBytes($archive)
        Set-FixtureManifest
    } finally { $signer.Dispose() }
    & $web -GModPath $game -Preset Balanced
    Assert-True ([IO.File]::ReadAllText($ini) -ceq $custom.Replace('MaxFPS','Balanced')) 'web preset and existing settings'
    [IO.File]::WriteAllText("$bin\d3d9.dll",'external mod')
    Assert-Rejected { & $web -GModPath $game } 'binary changed'
    Assert-True ([IO.File]::ReadAllText("$bin\d3d9.dll") -eq 'external mod') 'web preserves external mod'
    [IO.File]::Copy("$bundle\bin\win64\d3d9.dll","$bin\d3d9.dll",$true)
    & $remove -GModPath $game
    Assert-True ((Get-Sum $ini) -eq $settings -and (Get-Sum "$bin\d3d9.dll") -eq $original) 'web backup and restore'
    [IO.File]::Delete($ini)
    [IO.File]::Delete("$bin\d3d9.dll")
    [IO.File]::Delete("$bin\dxvk.conf")
    & $web -GModPath $game
    Assert-True ([IO.File]::ReadAllText($ini) -match 'Preset=Quality') 'clean defaults'
    & $remove -GModPath $game
    Assert-True (-not [IO.File]::Exists($ini) -and -not [IO.File]::Exists("$bin\d3d9.dll")) 'remove new install'
    foreach ($case in @('Balanced',1,0), @('Performance',1,1), @('Quality',0,0), @('Custom',0,0), @('MaxFPS',1,1), @('Extreme',1,1)) {
        & $install -GModPath $game -Preset $case[0]
        Assert-FreshPreset $ini $case[0] $case[1] $case[2]
        & $remove -GModPath $game
        Assert-True (-not [IO.File]::Exists($ini)) "remove $($case[0])"
    }
    Assert-Rejected { & $remove -GModPath $game } 'No managed'
    Write-Host 'PASS ZIP, payload, update, locks, backups, presets, rollback, uninstall, signed offline web install'
} finally {
    if ([IO.Path]::GetDirectoryName($work) -eq $root) { Remove-Item -LiteralPath $work -Recurse -Force }
}
