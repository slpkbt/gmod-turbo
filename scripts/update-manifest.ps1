#requires -Version 7.2
param(
    [Parameter(Mandatory)][string]$OutRoot,
    [Parameter(Mandatory)][string]$Version,
    [string]$PublicPath = "$PSScriptRoot\..\updater\public.xml",
    [string]$SignKey, [switch]$SignFromEnvironment
)
$ErrorActionPreference='Stop'
$zip = Join-Path $OutRoot 'GModTurbo-x64.zip'
$manifest = Join-Path $OutRoot 'turbo-update.json'
$sig = Join-Path $OutRoot 'turbo-update.sig'
if ([IO.File]::Exists($sig) -and !$SignKey -and !$SignFromEnvironment) {
    throw 'A previous signature exists. Choose a fresh output directory.'
}
$body = [ordered]@{
    schema=1; version=$Version; target='win64'
    size=(Get-Item -LiteralPath $zip).Length
    sha256=(Get-FileHash -LiteralPath $zip).Hash.ToLowerInvariant()
}
$bytes=[Text.Encoding]::UTF8.GetBytes((ConvertTo-Json $body -Compress))
[IO.File]::WriteAllBytes($manifest,$bytes)
if (!$SignKey -and !$SignFromEnvironment) { return }
$rsa=[Security.Cryptography.RSA]::Create()
$verifier=[Security.Cryptography.RSA]::Create()
try {
    if ($SignFromEnvironment) {
        if (!$env:TURBO_SIGNING_KEY) { throw 'Missing release signing secret.' }
        $secret=[Convert]::FromBase64String($env:TURBO_SIGNING_KEY)
    } else {
        $secret=[Security.Cryptography.ProtectedData]::Unprotect([IO.File]::ReadAllBytes($SignKey),$null,'CurrentUser')
    }
    $verifier.FromXmlString([IO.File]::ReadAllText($PublicPath))
    $count=0
    $rsa.ImportPkcs8PrivateKey($secret,[ref]$count)
    if ($count -ne $secret.Length -or $rsa.KeySize -ne 3072) { throw 'Expected a 3072-bit RSA PKCS#8 key.' }
    $hash=[Security.Cryptography.HashAlgorithmName]::SHA256
    $pad=[Security.Cryptography.RSASignaturePadding]::Pkcs1
    $signature=$rsa.SignData($bytes,$hash,$pad)
    if (!$verifier.VerifyData($bytes,$signature,$hash,$pad)) { throw 'Key does not match the pinned public key.' }
    [IO.File]::WriteAllBytes($sig,$signature)
    Write-Host 'Verified release signature against the compiled trust anchor.'
} finally {
    if ($secret) { [Array]::Clear($secret,0,$secret.Length) }
    $rsa.Dispose()
    $verifier.Dispose()
}
