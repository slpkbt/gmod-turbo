#requires -Version 7.2
using namespace Microsoft.CodeAnalysis
using namespace Microsoft.CodeAnalysis.CSharp
param([Parameter(Mandatory)][string]$Stage,
      [Parameter(Mandatory)][string]$Version,
      [Parameter(Mandatory)][string]$PublicPath,
      [int]$LabPort=0)
$ErrorActionPreference='Stop'
# pwsh embeds Roslyn. Target Windows' .NET Framework without requiring a
# separate SDK or a CLR inside the game. Normalize sources for reproducibility.
$framework="$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319"
$refs=[MetadataReference[]]@(foreach ($name in 'mscorlib','System','System.Core','System.Web.Extensions','System.IO.Compression') {
    [MetadataReference]::CreateFromFile("$framework\$name.dll")
})
$api='https://api.github.com/repos/slpkbt/gmod-turbo/releases'
$assets='https://github.com/slpkbt/gmod-turbo/releases/download/'
$prefix=''
if ($LabPort) {
    if ($LabPort -lt 1024 -or $LabPort -gt 65535) { throw 'Invalid loopback port' }
    $api="http://127.0.0.1:$LabPort/releases"
    $assets="http://127.0.0.1:$LabPort/download/"
    $prefix="#define TURBO_LAB" + [Environment]::NewLine
}
$key=[IO.File]::ReadAllText($PublicPath).Trim()
if ($key -cnotmatch '^<RSAKeyValue><Modulus>[a-zA-Z0-9+/=]{512}</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>$') { throw 'Bad release public key' }
$generated=@"
[assembly:System.Reflection.AssemblyInformationalVersion("$Version")]
internal static class Trust {
    public const string Version="$Version";
    public const string PublicKey="$key";
    public const string Api="$api";
    public const string Assets="$assets";
}
"@
$files=Get-ChildItem -LiteralPath "$PSScriptRoot\..\updater" -File -Filter '*.cs' | Sort-Object Name
$trees=[SyntaxTree[]]@(
    [CSharpSyntaxTree]::ParseText($generated.Replace([string][char]13,''))
    foreach ($file in $files) {
        $source=$prefix + [IO.File]::ReadAllText($file.FullName)
        [CSharpSyntaxTree]::ParseText($source.Replace([string][char]13,''),$null,$file.Name)
    }
)
$options=[CSharpCompilationOptions]::new([OutputKind]::ConsoleApplication).WithPlatform([Platform]::X64).WithOptimizationLevel([OptimizationLevel]::Release).WithDeterministic($true)
$compiler=[CSharpCompilation]::Create('GModTurbo.Update',$trees,$refs,$options)
$file=[IO.File]::Open("$Stage\GModTurbo.Update.exe",'CreateNew','Write','None')
try {
    $result=$compiler.Emit($file)
    if (!$result.Success) { throw ($result.Diagnostics -join [Environment]::NewLine) }
} finally { $file.Dispose() }
