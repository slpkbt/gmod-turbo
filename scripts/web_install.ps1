# Run this script from a saved file. For an unpublished candidate use the local ZIP.
param(
    [string]$GModPath,
    [ValidateSet("Quality", "Balanced", "Performance", "Custom", "MaxFPS", "Extreme")]
    [string]$Preset
)
$ErrorActionPreference = 'Stop'
$repo = 'slpkbt/gmod-turbo'
$headers = @{ 'User-Agent' = 'GModTurbo-Installer' }
$release = Invoke-RestMethod -Uri "https://api.github.com/repos/$repo/releases/latest" -Headers $headers
if ($release.tag_name -notmatch '^v7\.\d+\.\d+$') {
    throw 'No compatible v7 stable release. For a candidate, use the local ZIP.'
}
$zip = $release.assets | Where-Object name -eq 'GModTurbo-x64.zip' | Select-Object -First 1
$sum = $release.assets | Where-Object name -eq 'GModTurbo-x64.zip.sha256' | Select-Object -First 1
if (-not $zip -or -not $sum) { throw 'Missing ZIP or SHA256 in release.' }
$line = (Invoke-RestMethod -Uri $sum.browser_download_url -Headers $headers).Trim()
if ($line -notmatch '^([a-f0-9]{64})\s+GModTurbo-x64\.zip$') { throw 'Invalid SHA256 file.' }
$expected = $Matches[1]
$temp = Join-Path $env:TEMP ([guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $temp | Out-Null
try {
    $path = "$temp\GModTurbo-x64.zip"
    Invoke-WebRequest -Uri $zip.browser_download_url -OutFile $path -UseBasicParsing
    if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $expected) {
        throw 'Downloaded ZIP failed SHA256 verification.'
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::ExtractToDirectory($path, "$temp\release")
    & "$temp\release\GModTurbo-x64\install.ps1" @PSBoundParameters
} finally {
    Remove-Item -LiteralPath $temp -Recurse -Force
}
