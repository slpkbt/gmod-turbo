<#
.SYNOPSIS
    Zero-touch one-line installer for GModTurbo x64.
.EXAMPLE
    irm https://raw.githubusercontent.com/slpkbt/gmod-turbo/main/scripts/web_install.ps1 | iex
#>
$ErrorActionPreference = "Stop"

$Repo = "slpkbt/gmod-turbo"
Write-Host "==================================================" -ForegroundColor Cyan
Write-Host "  GModTurbo x64 — Zero-Touch Installer (@slpkbt)" -ForegroundColor Cyan
Write-Host "==================================================" -ForegroundColor Cyan

Write-Host "[1/4] Fetching latest release from github.com/$Repo..."
$rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ "User-Agent" = "GModTurbo-Installer" }
$zipAsset = $rel.assets | Where-Object { $_.name -eq "GModTurbo-x64.zip" } | Select-Object -First 1
if (-not $zipAsset) {
    throw "Could not find GModTurbo-x64.zip in release $($rel.tag_name)!"
}

$tmpDir = Join-Path $env:TEMP ("gmod_turbo_" + [System.Guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force $tmpDir | Out-Null
$zipPath = Join-Path $tmpDir "GModTurbo-x64.zip"

try {
    Write-Host "[2/4] Downloading $($rel.tag_name) ($([math]::Round($zipAsset.size / 1MB, 2)) MB)..."
    Invoke-WebRequest -Uri $zipAsset.browser_download_url -OutFile $zipPath -UseBasicParsing

    # Verify SHA256 if published alongside release
    $shaAsset = $rel.assets | Where-Object { $_.name -eq "GModTurbo-x64.zip.sha256" } | Select-Object -First 1
    if ($shaAsset) {
        $expectedLine = (Invoke-RestMethod -Uri $shaAsset.browser_download_url -Headers @{ "User-Agent" = "GModTurbo-Installer" }).Trim()
        $expectedHash = ($expectedLine -split '\s+')[0].ToUpperInvariant()
        $actualHash   = (Get-FileHash -Path $zipPath -Algorithm SHA256).Hash.ToUpperInvariant()
        if ($actualHash -ne $expectedHash) {
            throw "SHA256 mismatch! Expected $expectedHash, got $actualHash"
        }
        Write-Host "      SHA256 verified OK ($($actualHash.Substring(0, 16))...)" -ForegroundColor Green
    }

    Write-Host "[3/4] Extracting release bundle..."
    tar.exe -xf $zipPath -C $tmpDir

    $installer = Join-Path $tmpDir "GModTurbo-x64\install.ps1"
    if (-not (Test-Path $installer)) {
        throw "install.ps1 not found inside extracted archive."
    }

    Write-Host "[4/4] Running auto-installer..."
    & powershell -NoProfile -ExecutionPolicy Bypass -File $installer
} finally {
    Remove-Item $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
}
