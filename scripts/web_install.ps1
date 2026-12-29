# Save this standalone script before running it. For unpublished builds use the local ZIP.
param(
    [string]$GModPath,
    [ValidateSet("Quality", "Balanced", "Performance", "Custom", "MaxFPS", "Extreme")]
    [string]$Preset
)
$ErrorActionPreference = 'Stop'
$repo = 'slpkbt/gmod-turbo'
# Pinned from updater/public.xml. Never fetch the key alongside the release.
$publicKey = '<RSAKeyValue><Modulus>u/jA8hMJrPbBgdRb0LVy32UuGcV/PzrFMRICpQaC6BpTXMvaayGgeWkUnTstTP9rlnfB8XX3J5ZXfwzJVKTFWIeJ/lro2hFPjXvms72ur/2Ss3uKz2eBHYktLvFUZlsVvofsWDGPa10wwLuJx+VVkwKqQzrZYa7FZmiNx8FTSCGkQzjsW/dhBDQyYxRWB7ESmwd5Thvvb+fJsW7bz/8MpRlg2vXbJJMyjg5xDtD3XWqJjvADS1+iX6zh8FRBTyhn/JLzsnT645UOrjAIrFYkMbPIO1dxB64LXgrM+kzrkRPyP3ZG8z+DmElwXmT/hpdfugtzAKWbb93tK2Rx4cQAJUGiqexKEnyeclEYpUwo/n3cwHwpTirXA4rcsMYHac75NFnCltD+jouQ5K3h8nT22H/S1Z1vrWC48JFKxHPy6caeh/LltrM3xjmC+42oEAt8wBpeakh2Ce68HFsELANFs5vAUkVf8PMrTQznQDkXoVP7odlp+I4N/eEKqkWVMqrd</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>'
$utf8 = [Text.UTF8Encoding]::new($false, $true)

function Copy-TurboBytes($Source, $Destination, $Limit, $Expected) {
    $buffer = [byte[]]::new(65536)
    $total = 0L
    while (($n = $Source.Read($buffer, 0, $buffer.Length)) -gt 0) {
        $total += $n
        if ($total -gt $Limit) { throw 'Exceeded declared size.' }
        $Destination.Write($buffer, 0, $n)
    }
    if ($Expected -ge 0 -and $total -ne $Expected) { throw 'Incomplete download or archive entry.' }
}

# Same destinations and limits as updater/FeedHttp.cs, including redirects.
function Receive-TurboFile([uri]$Uri, $Destination, $Limit, [switch]$Api) {
    $hosts = if ($Api) { 'api.github.com' } else {
        'github.com', 'release-assets.githubusercontent.com', 'objects.githubusercontent.com'
    }
    for ($i = 0; $i -le 3; $i++) {
        if ($Uri.Scheme -ne 'https' -or !$Uri.IsDefaultPort -or $Uri.UserInfo -or $Uri.Host -notin $hosts) {
            throw 'Unexpected release host.'
        }
        $request = [Net.WebRequest]::Create($Uri)
        $request.AllowAutoRedirect = $false
        $request.UserAgent = 'GModTurbo-Installer/7'
        $request.Timeout = $request.ReadWriteTimeout = 20000
        $response = $request.GetResponse()
        try {
            if ([int]$response.StatusCode -in 301,302,303,307,308) {
                $Uri = [uri]::new($Uri, [string]$response.Headers['Location'])
                continue
            }
            $size = $response.ContentLength
            if ([int]$response.StatusCode -ne 200 -or $size -gt $Limit -or
                (!$Api -and $size -ge 0 -and $size -ne $Limit)) { throw 'Unexpected release response or size.' }
            if (!$Api) { $size = $Limit }
            Copy-TurboBytes $response.GetResponseStream() $Destination $Limit $size
            return
        } finally { $response.Dispose() }
    }
    throw 'Too many release redirects.'
}

function Get-AssetSize($Release, $Name, $Limit) {
    $assets = @($Release.assets | Where-Object { $_.name -ceq $Name })
    if ($assets.Count -ne 1 -or $assets[0].state -cne 'uploaded' -or
        ($assets[0].size -isnot [int] -and $assets[0].size -isnot [long]) -or
        $assets[0].size -le 0 -or $assets[0].size -gt $Limit) { throw "Missing or invalid asset $Name." }
    return $assets[0].size
}

function Get-VerifiedDigest([byte[]]$Body, [byte[]]$Signature, $Version, $Size) {
    $rsa = [Security.Cryptography.RSACryptoServiceProvider]::new([Security.Cryptography.CspParameters]::new(24))
    try {
        $rsa.PersistKeyInCsp = $false
        $rsa.FromXmlString($publicKey)
        if (!$rsa.PublicOnly -or $rsa.KeySize -ne 3072 -or $Signature.Length -ne 384 -or
            !$rsa.VerifyData($Body, $Signature, [Security.Cryptography.HashAlgorithmName]::SHA256,
                             [Security.Cryptography.RSASignaturePadding]::Pkcs1)) {
            throw 'Invalid release manifest signature.'
        }
    } finally { $rsa.Dispose() }

    $json = $utf8.GetString($Body)
    if (!$json.TrimStart().StartsWith('{')) { throw 'Invalid manifest fields.' }
    $data = ConvertFrom-Json -InputObject $json
    $fields = @($data.PSObject.Properties.Name)
    foreach ($name in 'schema','target','version','size','sha256') {
        if ($fields.Count -ne 5 -or $fields -cnotcontains $name) { throw 'Invalid manifest fields.' }
    }
    if (($data.schema -isnot [int] -and $data.schema -isnot [long]) -or $data.schema -ne 1 -or
        ($data.size -isnot [int] -and $data.size -isnot [long]) -or $data.size -ne $Size -or
        $data.target -isnot [string] -or $data.target -cne 'win64' -or
        $data.version -isnot [string] -or $data.version -cne $Version -or
        $data.sha256 -isnot [string] -or $data.sha256 -cnotmatch '\A[a-f0-9]{64}\z') {
        throw 'Incompatible release manifest.'
    }
    return $data.sha256
}

function Expand-TurboPackage($Stream, $Directory) {
    # Only extract files required by install.ps1. Never use a ZIP name as a destination.
    $required = 'install.ps1','setup.ps1','payload.sha256',
        'bin/win64/d3d9.dll','bin/win64/d3d9_dxvk.dll','bin/win64/gmodturbo_probe.exe',
        'bin/win64/GModTurbo.Update.exe','bin/win64/gmod_turbo.ini','bin/win64/dxvk.conf'
    $extras = 'uninstall.ps1','INSTALL.md','CHANGELOG.md','LICENSE','licenses/DXVK.txt','licenses/LZMA.txt',
        'licenses/Zig.txt','licenses/MinGW.txt','licenses/libcxx.txt','licenses/libcxxabi.txt','licenses/libunwind.txt'
    $allowed = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($name in ($required + $extras)) { [void]$allowed.Add("GModTurbo-x64/$name") }

    Add-Type -AssemblyName System.IO.Compression
    $zip = [IO.Compression.ZipArchive]::new($Stream, [IO.Compression.ZipArchiveMode]::Read, $true)
    try {
        $total = 0L
        foreach ($entry in $zip.Entries) {
            $kind = ($entry.ExternalAttributes -shr 16) -band 0xf000
            if (!$allowed.Remove($entry.FullName) -or $kind -notin 0,0x8000 -or
                ($entry.ExternalAttributes -band 0x410) -or $entry.Length -le 0 -or $entry.Length -gt 64MB) {
                throw 'Unexpected or duplicate archive entry.'
            }
            $total += $entry.Length
            if ($total -gt 256MB) { throw 'Archive too large.' }
        }
        [void][IO.Directory]::CreateDirectory("$Directory\bin\win64")
        foreach ($name in $required) {
            $entry = $zip.GetEntry("GModTurbo-x64/$name")
            if (!$entry -or ($name -eq 'payload.sha256' -and $entry.Length -gt 4096)) {
                throw "Missing or invalid $name."
            }
            $file = [IO.File]::Open("$Directory\$name", 'CreateNew', 'Write', 'None')
            try {
                $source = $entry.Open()
                try { Copy-TurboBytes $source $file $entry.Length $entry.Length }
                finally { $source.Dispose() }
            } finally { $file.Dispose() }
        }
    } finally { $zip.Dispose() }
}

$temp = Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString('N'))
$protocol = [Net.ServicePointManager]::SecurityProtocol
New-Item -ItemType Directory -Path $temp | Out-Null
try {
    if ($PSVersionTable.PSEdition -eq 'Desktop') {
        [Net.ServicePointManager]::SecurityProtocol = $protocol -bor [Net.SecurityProtocolType]::Tls12
    }
    $feed = [IO.MemoryStream]::new()
    Receive-TurboFile "https://api.github.com/repos/$repo/releases/latest" $feed 8MB -Api
    $release = ConvertFrom-Json -InputObject $utf8.GetString($feed.ToArray())
    $tag = $release.tag_name
    if ($release.draft -isnot [bool] -or $release.draft -or $release.prerelease -isnot [bool] -or
        $release.prerelease -or $tag -isnot [string] -or $tag.Length -gt 96 -or
        $tag -cnotmatch '\Av7(?:\.(?:0|[1-9][0-9]*)){2}\z') {
        throw 'No compatible v7 stable release. For a candidate, use the local ZIP.'
    }
    $base = "https://github.com/$repo/releases/download/$tag"
    $zipSize = Get-AssetSize $release 'GModTurbo-x64.zip' 128MB
    $bodySize = Get-AssetSize $release 'turbo-update.json' 4096
    if ((Get-AssetSize $release 'turbo-update.sig' 384) -ne 384) { throw 'Invalid signature size.' }

    $body = [IO.MemoryStream]::new()
    $signature = [IO.MemoryStream]::new()
    Receive-TurboFile "$base/turbo-update.json" $body $bodySize
    Receive-TurboFile "$base/turbo-update.sig" $signature 384
    $expected = Get-VerifiedDigest $body.ToArray() $signature.ToArray() $tag.Substring(1) $zipSize

    $package = [IO.File]::Open("$temp\package.zip", 'CreateNew', 'ReadWrite', 'None')
    try {
        Receive-TurboFile "$base/GModTurbo-x64.zip" $package $zipSize
        $package.Position = 0
        if ((Get-FileHash -InputStream $package -Algorithm SHA256).Hash -ne $expected) {
            throw 'Downloaded ZIP failed SHA256 verification.'
        }
        $package.Position = 0
        Expand-TurboPackage $package "$temp\release"
    } finally { $package.Dispose() }
    & "$temp\release\install.ps1" @PSBoundParameters
} finally {
    if ($PSVersionTable.PSEdition -eq 'Desktop') { [Net.ServicePointManager]::SecurityProtocol = $protocol }
    Remove-Item -LiteralPath $temp -Recurse -Force
}
