# Standalone transaction test. Every updater invocation runs in a separate CLR.
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\dist\transaction")
$work = "$root\$([guid]::NewGuid().ToString('N').Substring(0,10))"
$game = "$work\Mock GMod [64]"
$bin = "$game\bin\win64"
$vault = "$bin\_gmod_turbo_v7"
$stage = "$vault\updates\fixture"
$state = "$vault\state.json"
$tool = "$work\test.exe"
$bins = @('d3d9_dxvk.dll', 'gmodturbo_probe.exe', 'GModTurbo.Update.exe', 'd3d9.dll')
$configs = @('dxvk.conf','gmod_turbo.ini')

function Assert-Check($Ok, $Message) {
    if (-not $Ok) { throw "FAIL $Message" }
}
function Get-TxState { ConvertFrom-Json -InputObject ([IO.File]::ReadAllText($state)) }
function Invoke-Tx($Mode, $Expected = 0, $Match = '', $Version = '7.1.0') {
    $out = & $tool $Mode $bin $Version
    if ($LASTEXITCODE -ne $Expected -or ($out -join ' ') -notmatch $Match) {
        throw "$Mode returned $LASTEXITCODE, expected $Expected /$Match/ -- $out"
    }
}
function Assert-Version($Version) {
    foreach ($name in $bins) {
        Assert-Check ([IO.File]::ReadAllText("$bin\$name") -ceq "$Version/$name") $name
        $hash = (Get-FileHash -LiteralPath "$bin\$name").Hash
        Assert-Check ((Get-TxState).Installed.$name -eq $hash) "journal mismatch $name"
    }
    foreach ($name in 'other.dll','launcher.dll','profile.json','locale.ini') {
        Assert-Check ([IO.File]::ReadAllText("$bin\$name") -ceq 'original') $name
    }
}

[IO.Directory]::CreateDirectory($stage) | Out-Null
try {
    & "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /warnaserror /platform:x64 /r:System.Web.Extensions.dll "/out:$tool" "$PSScriptRoot\..\updater\Transaction.cs" "$PSScriptRoot\transaction.cs"
    if ($LASTEXITCODE) { throw 'csc failed' }
    foreach ($name in 'other.dll','launcher.dll','profile.json','locale.ini') {
        [IO.File]::WriteAllText("$bin\$name",'original')
    }
    $bundle = "$work\bundle"
    [IO.Directory]::CreateDirectory("$bundle\bin\win64") | Out-Null
    foreach ($script in 'install.ps1','uninstall.ps1','setup.ps1') {
        [IO.File]::Copy("$PSScriptRoot\..\scripts\$script","$bundle\$script")
    }
    $payload = @()
    foreach ($name in ($bins + $configs)) {
        [IO.File]::WriteAllText("$bundle\bin\win64\$name","old/$name")
        [IO.File]::WriteAllText("$stage\$name","new/$name")
        $digest = (Get-FileHash -LiteralPath "$bundle\bin\win64\$name").Hash
        $payload += "$digest  bin/win64/$name"
    }
    [IO.File]::WriteAllLines("$bundle\payload.sha256",[string[]]$payload)
    [IO.File]::WriteAllText("$bin\d3d9.dll",'original proxy')
    & "$bundle\install.ps1" -GModPath $game
    Assert-Version old
    Invoke-Tx status 0 'pending=False interrupted=False'
    [IO.File]::WriteAllText("$bin\d3d9.dll",'foreign proxy')
    Invoke-Tx prepare 1 'InvalidDataException'
    Assert-Check ([IO.File]::ReadAllText("$bin\d3d9.dll") -ceq 'foreign proxy') 'foreign proxy changed'
    [IO.File]::WriteAllText("$bin\d3d9.dll",'old/d3d9.dll')
    $lock = [IO.File]::Open("$vault\setup.lock",'OpenOrCreate','ReadWrite','None')
    try { Invoke-Tx prepare 1 'IOException' } finally { $lock.Dispose() }
    Invoke-Tx prepare
    Invoke-Tx status 0 'pending=False interrupted=False'
    $dir = "$vault\$((Get-TxState).Prepared.Id)"
    [IO.File]::WriteAllText("$dir\swap.tmp",'partial file')
    [IO.File]::WriteAllText("$vault\state.update.tmp",'partial state')
    Invoke-Tx cancel
    Assert-Check (-not [IO.File]::Exists("$vault\state.update.tmp")) 'temporary state retained'
    Assert-Check (-not [IO.Directory]::Exists($dir)) 'cancel cleanup'
    Assert-Version old

    Invoke-Tx prepare
    Invoke-Tx full 1 'Insufficient free space'
    [IO.File]::WriteAllText("$bin\gmodturbo_probe.exe",'foreign helper')
    Invoke-Tx apply 1 'InvalidDataException'
    Assert-Check ([IO.File]::ReadAllText("$bin\gmodturbo_probe.exe") -ceq 'foreign helper') 'late change lost'
    [IO.File]::WriteAllText("$bin\gmodturbo_probe.exe",'old/gmodturbo_probe.exe')
    [IO.File]::WriteAllText("$stage\GModTurbo.Update.exe",'corrupt')
    Invoke-Tx apply 1 'InvalidDataException'
    [IO.File]::WriteAllText("$stage\GModTurbo.Update.exe",'new/GModTurbo.Update.exe')
    $proxy = "$bin\d3d9.dll"
    $lock = [IO.File]::Open($proxy,'Open','Read','Read')
    try { Invoke-Tx apply 1 'IOException' } finally { $lock.Dispose() }
    [IO.File]::SetAttributes($proxy,'ReadOnly')
    try { Invoke-Tx apply 1 'UnauthorizedAccessException' } finally { [IO.File]::SetAttributes($proxy,'Normal') }
    $restricted = Get-Acl -LiteralPath $proxy
    $who = [Security.Principal.WindowsIdentity]::GetCurrent().User
    $deny = [Security.AccessControl.FileSystemAccessRule]::new($who, 'WriteData', 'Deny')
    $restricted.AddAccessRule($deny)
    Set-Acl -LiteralPath $proxy -AclObject $restricted
    try { Invoke-Tx apply 1 'UnauthorizedAccessException' } finally {
        $restricted.RemoveAccessRuleSpecific($deny)
        Set-Acl -LiteralPath $proxy -AclObject $restricted
    }
    Assert-Version old
    Invoke-Tx fail 1 'Simulated I/O failure'
    Assert-Version old
    Invoke-Tx status 0 'pending=False interrupted=False'
    Write-Host 'PASS ownership, setup lock, cancel, simulated full disk, altered staging, lock, read-only, ACL denial, I/O rollback'

    Invoke-Tx prepare
    Invoke-Tx interrupt 13
    Assert-Check ([IO.File]::ReadAllText("$bin\d3d9_dxvk.dll") -ceq 'new/d3d9_dxvk.dll') 'no interruption'
    Assert-Check ([IO.File]::ReadAllText($proxy) -ceq 'old/d3d9.dll') 'proxy replaced too early'
    Invoke-Tx status 0 'pending=True interrupted=True'
    Invoke-Tx health 1 'InvalidOperationException'
    $dir = "$vault\$((Get-TxState).Pending.Id)"
    [IO.File]::WriteAllText("$dir\d3d9.dll",'broken')
    Invoke-Tx rollback 1 'InvalidDataException'
    Invoke-Tx status 0 'pending=True interrupted=True'
    [IO.File]::WriteAllText("$dir\d3d9.dll",'old/d3d9.dll')
    [IO.File]::WriteAllText($proxy,'foreign proxy')
    Invoke-Tx rollback 1 'InvalidDataException'
    Assert-Check ([IO.File]::ReadAllText($proxy) -ceq 'foreign proxy') 'rollback touched foreign DLL'
    [IO.File]::WriteAllText($proxy,'old/d3d9.dll')
    Invoke-Tx rollback 0 'rollback=7\.1\.0'
    Assert-Version old
    Invoke-Tx rollback 0 'rollback=$'
    Write-Host 'PASS interrupted process, corrupt snapshot refusal, recovery, idempotence'

    Invoke-Tx prepare
    [IO.File]::WriteAllBytes("$bin\gmod_turbo.ini",[byte[]](0xff,0x84,0x0a))
    Invoke-Tx apply
    Assert-Version new
    Invoke-Tx status 0 'pending=True interrupted=False'
    $dir = "$vault\$((Get-TxState).AwaitingHealth.Id)"
    $settings = (Get-FileHash -LiteralPath "$bin\gmod_turbo.ini").Hash
    Assert-Check ((Get-FileHash -LiteralPath "$dir\gmod_turbo.ini").Hash -eq $settings) 'stale config backup'
    [IO.File]::WriteAllText("$bin\dxvk.conf",'new user changes')
    Invoke-Tx health 1 'InvalidOperationException' '7.0.0'
    Invoke-Tx interrupt-rollback 13
    Invoke-Tx status 0 'pending=True interrupted=True'
    Assert-Check ([IO.File]::ReadAllText($proxy) -ceq 'new/d3d9.dll') 'rollback not interrupted'
    Invoke-Tx rollback 0 'rollback=7\.1\.0'
    Assert-Version old
    Assert-Check ([IO.File]::ReadAllText("$bin\dxvk.conf") -ceq 'new user changes') 'rollback clobbered config'
    Invoke-Tx prepare
    Invoke-Tx apply
    $lock = [IO.File]::Open($proxy,'Open','Read','Read')
    try { Invoke-Tx health } finally { $lock.Dispose() }
    Invoke-Tx status 0 'pending=False interrupted=False'
    Invoke-Tx rollback 0 'rollback=$'
    Assert-Version new
    Assert-Check ((Get-TxState).History.Count -eq 2) 'history'
    Assert-Check ((Get-FileHash -LiteralPath "$bin\gmod_turbo.ini").Hash -eq $settings) 'lost settings'
    Write-Host 'PASS health mismatch, interrupted first-launch rollback, confirmed launch, config preservation, history'

    foreach ($phase in 'confirmed','unconfirmed','interrupted') {
        if ($phase -ne 'confirmed') {
            Invoke-Tx prepare
            if ($phase -eq 'interrupted') { Invoke-Tx interrupt 13 } else { Invoke-Tx apply }
        }
        foreach ($name in $configs) { [IO.File]::WriteAllText("$bin\$name","$phase edits") }
        & "$bundle\uninstall.ps1" -GModPath $game -Rollback
        Assert-Version old
        Invoke-Tx status 0 'pending=False interrupted=False'
        foreach ($name in $configs) {
            Assert-Check ([IO.File]::ReadAllText("$bin\$name") -ceq "$phase edits") "setup rollback $phase $name"
        }
    }
    & "$bundle\uninstall.ps1" -GModPath $game
    Assert-Check ([IO.File]::ReadAllText($proxy) -ceq 'original proxy') 'original user DLL lost'
    Assert-Check (-not [IO.File]::Exists("$bin\GModTurbo.Update.exe")) 'updater retained after uninstall'
    Write-Host 'PASS PowerShell rollback before and after confirmation, interrupted recovery and full uninstall'
} finally {
    if ([IO.Path]::GetDirectoryName($work) -eq $root) { Remove-Item -LiteralPath $work -Force -Recurse }
}
