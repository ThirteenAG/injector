# Compiles a GameCube module and writes it as a header (ModuleCode.h), which the plugin includes. The header is checked
# in, so the plugin itself builds without this compiler.
#   build-module.ps1 -Source <module.cpp> -Output <header>            compiles with the compiler get-zig.ps1 fetches
#   build-module.ps1 -Source <module.cpp> -Output <header> -Check     only compares the header with the sources
# The loader (loader.cpp, LoaderCode.h), the same for all modules, is compiled or checked along with it.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$Output,
    [string]$Zig,
    [switch]$Check
)
$ErrorActionPreference = 'Stop'
$sourcePath = (Resolve-Path -LiteralPath $Source).Path
$sourceDirectory = Split-Path -Parent $sourcePath
$outputPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
$loaderPath = Join-Path $PSScriptRoot 'LoaderCode.h'

# The sources' hash is stored in the header; line endings don't count
function Get-SourceHash([string[]]$Files) {
    $text = ($Files | ForEach-Object { [IO.File]::ReadAllText($_).Replace("`r`n", "`n") }) -join "`n"
    $sha = [Security.Cryptography.SHA256]::Create()
    return -join ($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($text)) | ForEach-Object { $_.ToString('x2') })
}
$shared = 'module.h', 'build-module.ps1' | ForEach-Object { Join-Path $PSScriptRoot $_ }
$loaderHash = Get-SourceHash (@('loader.cpp', 'loader.ld' | ForEach-Object { Join-Path $PSScriptRoot $_ }) + $shared)
$inputs = @($sourcePath) + @(Get-ChildItem -LiteralPath $sourceDirectory -File | Where-Object { $_.Extension -in '.h', '.hpp' -and $_.FullName -ne $outputPath } | Sort-Object Name | ForEach-Object { $_.FullName })
$inputs += @('hooks.hpp', 'injector.hpp', 'safetyppc.hpp', 'runtime.cpp', 'module.ld', '../ppc.hpp' | ForEach-Object { Join-Path $PSScriptRoot $_ })
$moduleHash = Get-SourceHash ($inputs + $shared)

function Test-Header([string]$Path, [string]$Hash) {
    return (Test-Path -LiteralPath $Path) -and [IO.File]::ReadAllText($Path).Contains($Hash)
}
if ($Check) {
    if (!(Test-Header $outputPath $moduleHash) -or !(Test-Header $loaderPath $loaderHash)) {
        Write-Host "$outputPath : error : the module's sources have changed, run build-module.ps1 to compile them"
        exit 1
    }
    exit 0
}

if (!$Zig) { $Zig = & (Join-Path $PSScriptRoot 'get-zig.ps1') }
$temporary = Join-Path ([IO.Path]::GetTempPath()) ('gamecube-module-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $temporary | Out-Null

function Read-Word([byte[]]$Bytes, [int]$At) {
    return [uint32](([uint32]$Bytes[$At] * 16777216) + ([uint32]$Bytes[$At + 1] * 65536) + ([uint32]$Bytes[$At + 2] * 256) + $Bytes[$At + 3])
}

# Compiles and links, and returns the code, the relocations and the symbols of the program
function Build-Program([string[]]$Sources, [string]$LinkerScript, [string]$Entry, [string]$Name) {
    $elf = Join-Path $temporary "$Name.elf"
    $objects = foreach ($file in $Sources) {
        $object = Join-Path $temporary "$Name-$([IO.Path]::GetFileNameWithoutExtension($file)).o"
        & $Zig c++ -c -target powerpc-freestanding-eabi -mcpu=750 -std=c++20 -Oz -Wall -Wextra -Werror -ffreestanding -fno-exceptions -fno-rtti `
            -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-sanitize=all -fno-builtin -fno-pic -fno-threadsafe-statics `
            -fno-c++-static-destructors -ffunction-sections -fdata-sections "-I$(Join-Path $PSScriptRoot '../..')" $file -o $object | Out-Host
        if ($LASTEXITCODE) { throw "$file was not compiled." }
        $object
    }
    & $Zig ld.lld -m elf32ppc -static -T $LinkerScript -e $Entry --build-id=none --gc-sections --emit-relocs $objects -o $elf | Out-Host
    if ($LASTEXITCODE) { throw "$Name was not linked." }

    $bytes = [IO.File]::ReadAllBytes($elf)
    function Word([int]$At) { return Read-Word $bytes $At }
    function Half([int]$At) { return [int]$bytes[$At] * 256 + $bytes[$At + 1] }
    if ((Word 0) -ne 0x7F454C46 -or (Half 18) -ne 20) { throw 'Expected a PowerPC program.' }
    $sections = for ($i = 0; $i -lt (Half 48); ++$i) {
        $at = (Word 32) + $i * 40
        [pscustomobject]@{ Type = Word ($at + 4); Flags = Word ($at + 8); Address = Word ($at + 12); Offset = Word ($at + 16); Size = Word ($at + 20); Link = Word ($at + 24); Info = Word ($at + 28) }
    }
    $code = @($sections | Where-Object { $_.Type -eq 1 -and ($_.Flags -band 2) -and $_.Size })
    if ($code.Count -ne 1) { throw 'Expected all code in one section.' }
    $program = [pscustomobject]@{ Address = $code[0].Address; Code = [byte[]]$bytes[$code[0].Offset..($code[0].Offset + $code[0].Size - 1)]; Symbols = @{}; Relocations = @() }

    $symbols = @($sections | Where-Object { $_.Type -eq 2 })[0]
    $strings = @($sections)[$symbols.Link]
    for ($at = $symbols.Offset; $at -lt $symbols.Offset + $symbols.Size; $at += 16) {
        $start = $strings.Offset + (Word $at)
        $end = [Array]::IndexOf($bytes, [byte]0, $start)
        $symbol = [Text.Encoding]::ASCII.GetString($bytes, $start, $end - $start)
        if ($symbol -and (Half ($at + 14))) { $program.Symbols[$symbol] = @{ Address = Word ($at + 4); Size = Word ($at + 8) } }
    }
    foreach ($section in $sections | Where-Object { $_.Type -eq 4 -and $_.Info -and (@($sections)[$_.Info].Flags -band 2) }) {
        for ($at = $section.Offset; $at -lt $section.Offset + $section.Size; $at += 12) {
            $symbol = $symbols.Offset + ((Word ($at + 4)) -shr 8) * 16
            $defined = Half ($symbol + 14)
            # Distances don't change, neither do constants and the address of nothing
            $type = $bytes[$at + 7]
            if ($type -in 0, 10, 11, 18, 23, 26 -or $defined -eq 0 -or $defined -eq 0xFFF1) { continue }
            $kind = switch ($type) { 1 { 'Word' } 6 { 'High' } 5 { 'Upper' } 4 { 'Low' } default { throw "Unexpected relocation $type." } }
            $program.Relocations += [pscustomobject]@{ Kind = $kind; Offset = Word $at; Target = [uint32](([int64](Word ($symbol + 4)) + (Word ($at + 8))) -band 4294967295) }
        }
    }
    return $program
}

function Format-Words([byte[]]$Code) {
    for ($i = 0; $i -lt $Code.Length; $i += 32) {
        '    ' + ((0..7 | Where-Object { $i + $_ * 4 -lt $Code.Length } | ForEach-Object { '0x{0:X8},' -f (Read-Word $Code ($i + $_ * 4)) }) -join ' ')
    }
}

try {
    $begin = @('#pragma once', '', '// Written by build-module.ps1, do not edit')
    if (!(Test-Header $loaderPath $loaderHash)) {
        $loader = Build-Program (Join-Path $PSScriptRoot 'loader.cpp') (Join-Path $PSScriptRoot 'loader.ld') 'LoaderFrame' 'loader'
        if ($loader.Address -ne 0x80001040L) { throw 'The loader is not at its address.' }
        $lines = $begin + @("// Sources: $loaderHash", '', 'inline constexpr uint32_t LoaderCode[] =', '{') + @(Format-Words $loader.Code) + '};'
        [IO.File]::WriteAllText($loaderPath, ($lines -join "`n") + "`n")
        Write-Host "$loaderPath : $($loader.Code.Length) bytes"
    }

    $module = Build-Program @($sourcePath, (Join-Path $PSScriptRoot 'runtime.cpp')) (Join-Path $PSScriptRoot 'module.ld') 'Header' 'module'
    $code = $module.Code
    if ($module.Address -ne 0 -or !$module.Symbols.ContainsKey('Data')) { throw 'The module needs a structure extern "C" Data.' }
    $size = ($module.Symbols['ModuleEnd'].Address + 31) -band -bnot 31
    for ($i = 0; $i -lt $code.Length; $i += 4) {
        # stfd f14 to f31, n(r1): half of what the game has in these registers would be lost
        $word = Read-Word $code $i
        if (($word -shr 26) -eq 54 -and (($word -shr 21) -band 31) -ge 14 -and (($word -shr 16) -band 31) -eq 1) {
            throw 'A function of the module keeps too many floats across its calls (f14 to f31 are used). Split it up.'
        }
    }
    # The header's hash and size
    $hash = [Convert]::ToUInt32($moduleHash.Substring(0, 8), 16)
    foreach ($field in @(4, $hash), @(8, $size)) {
        for ($i = 0; $i -lt 4; ++$i) { $code[$field[0] + $i] = [byte](($field[1] -shr (24 - 8 * $i)) -band 255) }
    }
    $lines = $begin + @("// Sources: $moduleHash", '', 'inline constexpr uint32_t ModuleCode[] =', '{') + @(Format-Words $code) + @('};', '', 'inline constexpr ModuleRelocation ModuleRelocations[] =', '{')
    $lines += $module.Relocations | ForEach-Object { '    {{ ModuleRelocation::{0}, 0x{1:X}, 0x{2:X} }},' -f $_.Kind, $_.Offset, $_.Target }
    $lines += @('};', '', 'inline constexpr ModuleImage Module =', '{')
    $lines += '    ModuleCode, sizeof(ModuleCode), ModuleRelocations, uint32_t(std::size(ModuleRelocations)),'
    $lines += '    0x{0:X}, 0x{1:X8}, 0x{2:X}, 0x{3:X},' -f $size, $hash, $module.Symbols['Data'].Address, $module.Symbols['Data'].Size
    $lines += '};'
    [IO.File]::WriteAllText($outputPath, ($lines -join "`n") + "`n")
    Write-Host "$outputPath : $($code.Length) bytes, $size with variables, $(@($module.Relocations).Count) relocations"
} finally {
    Remove-Item -LiteralPath $temporary -Recurse -Force
}
