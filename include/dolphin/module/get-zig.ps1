# Fetches the compiler for the modules of the plugins for GameCube games (build-module.ps1) into
# the folder zig next to this script, which git ignores. Only needed to change a module: the compiled modules are checked in.
#   get-zig.ps1                   downloads it from ziglang.org
#   get-zig.ps1 -Archive <zip>    uses an archive that is already there
[CmdletBinding()]
param([string]$Archive)
$ErrorActionPreference = 'Stop'
$version = '0.17.1'
$sha256 = 'b03f477a1943673e02aca0f570e8030dffd536ce1f45cbc4d3326ec31159562e'
$name = "zig-x86_64-windows-$version"
$directory = Join-Path $PSScriptRoot 'zig'
$zig = Join-Path $directory "$name/zig.exe"
if (Test-Path -LiteralPath $zig) { return $zig }

New-Item -ItemType Directory -Path $directory -Force | Out-Null
$temporary = Join-Path $directory ([Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $temporary | Out-Null
try {
    if (!$Archive) {
        $Archive = Join-Path $temporary "$name.zip"
        $url = "https://ziglang.org/download/$version/$name.zip"
        Write-Host "Downloading $url"
        [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
        $ProgressPreference = 'SilentlyContinue'
        Invoke-WebRequest -Uri $url -OutFile $Archive -UseBasicParsing
    }
    if ((Get-FileHash -LiteralPath $Archive -Algorithm SHA256).Hash -ne $sha256) { throw "$Archive is not the expected archive." }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $unpacked = Join-Path $temporary 'unpacked'
    [IO.Compression.ZipFile]::ExtractToDirectory((Resolve-Path -LiteralPath $Archive).Path, $unpacked)
    Move-Item -LiteralPath (Join-Path $unpacked $name) -Destination $directory
} finally {
    Remove-Item -LiteralPath $temporary -Recurse -Force
}
return $zig
