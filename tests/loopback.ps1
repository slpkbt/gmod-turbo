param([Parameter(Mandatory)] [string]$ServerRoot,[string]$HostIP='127.0.0.1')
$ErrorActionPreference='Stop'
$root=(Resolve-Path -LiteralPath $ServerRoot).Path
if((Get-Content -LiteralPath "$root\.turbo-lab" -Raw).Trim() -ne 'standalone-test-server'){throw 'Test copy only'}
if(Get-NetUDPEndpoint -LocalPort 27170 -ErrorAction SilentlyContinue){throw 'Lab port occupied'}
if(Get-Process -Name srcds_win64 -ErrorAction SilentlyContinue | Where-Object Path -EQ "$root\srcds_win64.exe"){throw 'Lab already running'}
$cl=(Get-Content -LiteralPath "$PSScriptRoot\lab_client.lua" -Raw).Replace('__WARM__','3').Replace('__DURATION__','4').Replace('__CAPTURE__','false')
$sv=(Get-Content -LiteralPath "$PSScriptRoot\lab_server.lua" -Raw).Replace('__SCENE__','empty')
[IO.File]::WriteAllText("$root\garrysmod\lua\autorun\client\t7_lab.lua",$cl)
[IO.File]::WriteAllText("$root\garrysmod\lua\autorun\server\t7_lab.lua",$sv)
if ($HostIP -ne '127.0.0.1') {
    $address=Get-NetIPAddress -IPAddress $HostIP -AddressFamily IPv4
    if ($address.InterfaceAlias -notlike 'vEthernet (WSL*'){throw 'Use loopback or a local WSL virtual adapter only'}
}
$HostIP | Set-Content -LiteralPath "$root\lab.ip" -Encoding ascii
$server=Start-Process -FilePath "$root\srcds_win64.exe" -WorkingDirectory $root -WindowStyle Hidden -PassThru -ArgumentList '-console','-game','garrysmod','-nocrashdialog','-nomaster','-noworkshop','-noaddons','-condebug','-ip',$HostIP,'-port','27170','+sv_lan','1','+sv_hibernate_think','1','+hostname','Turbo7Lab','+maxplayers','2','+gamemode','sandbox','+map','gm_construct'
$server.Id | Set-Content -LiteralPath "$root\lab.pid"
Write-Output "Started isolated Sandbox PID $($server.Id)"
