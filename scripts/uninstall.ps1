param(
    [string]$GModPath,
    [switch]$Rollback
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\setup.ps1"
if ($Rollback) { Invoke-TurboSetup -Game $GModPath -Action Rollback }
else { Invoke-TurboSetup -Game $GModPath -Action Uninstall }
