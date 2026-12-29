param(
    [string]$GModPath,
    [ValidateSet("Quality", "Balanced", "Performance", "Custom", "MaxFPS", "Extreme")]
    [string]$Preset
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\setup.ps1"
Invoke-TurboSetup -Game $GModPath -Action Install -Preset $Preset
