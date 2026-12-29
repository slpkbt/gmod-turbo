#requires -Version 7.2
param(
    [string]$PublicPath = "$PSScriptRoot\..\updater\public.xml",
    [string]$PrivatePath = "$env:LOCALAPPDATA\GModTurbo\release-v7.dpapi"
)
$ErrorActionPreference = 'Stop'
if ((Test-Path -LiteralPath $PublicPath) -or (Test-Path -LiteralPath $PrivatePath)) {
    throw 'Refusing to overwrite existing key material.'
}
$null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($PrivatePath)))
$rsa = [Security.Cryptography.RSA]::Create(3072)
try {
    $secret = $rsa.ExportPkcs8PrivateKey()
    $encrypted = [Security.Cryptography.ProtectedData]::Protect($secret,$null,'CurrentUser')
    $file = [IO.File]::Open($PrivatePath,'CreateNew','Write','None')
    try { $file.Write($encrypted) } finally { $file.Dispose() }
    [IO.File]::WriteAllText($PublicPath,$rsa.ToXmlString($false),[Text.Encoding]::ASCII)
    Write-Host "Created public trust anchor and Windows user-bound signing key."
} finally {
    if ($secret) { [Array]::Clear($secret,0,$secret.Length) }
    $rsa.Dispose()
}
