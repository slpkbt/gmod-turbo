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

    # Web integration against the actual ZIP, without network or Steam.
    $webTag = 'v6.3.0'
    $webSum = $checksum
    function Invoke-RestMethod($Uri, $Headers) {
        if ($Uri -eq 'checksum') { return "$webSum  GModTurbo-x64.zip" }
        return @{tag_name=$webTag;assets=@(
            @{name='GModTurbo-x64.zip';browser_download_url='zip'},
            @{name='GModTurbo-x64.zip.sha256';browser_download_url='checksum'}
        )}
    }
    function Invoke-WebRequest($Uri,$OutFile,[switch]$UseBasicParsing) {
        [IO.File]::Copy($archive,$OutFile)
    }
    Assert-Rejected { & $web -GModPath $game } 'compatible v7'
    $webTag = 'v7.0.0'
    $webSum = '0' * 64
    Assert-Rejected { & $web -GModPath $game } 'SHA256 verification'
    $webSum = $checksum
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
    Write-Host 'PASS ZIP, payload, update, locks, backups, presets, rollback, uninstall, simulated web download'
} finally {
    if ([IO.Path]::GetDirectoryName($work) -eq $root) { Remove-Item -LiteralPath $work -Recurse -Force }
}
