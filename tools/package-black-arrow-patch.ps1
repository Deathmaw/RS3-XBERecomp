# Run after building Black Arrow in the release preset.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = Split-Path -Parent $PSScriptRoot
$release = Join-Path $root 'games/BlackArrow/out/build/release'
$files = [ordered]@{
    'BlackArrow/BlackArrow.exe' = Join-Path $release 'BlackArrow.exe'
    'compiler/BlackArrow.lib' = Join-Path $release 'compiler/BlackArrow.lib'
    'Play Black Arrow System Link.bat' = Join-Path $PSScriptRoot 'black-arrow-patch/Play Black Arrow System Link.bat'
    'SYSTEM-LINK.txt' = Join-Path $PSScriptRoot 'black-arrow-patch/SYSTEM-LINK.txt'
    'SYSTEM-LINK-LICENSE.txt' = Join-Path $root 'LICENSE'
}
foreach ($source in $files.Values) {
    if (!(Test-Path -LiteralPath $source -PathType Leaf)) { throw "Missing $source" }
}
$out = Join-Path $root 'build'
New-Item -ItemType Directory -Path $out -Force | Out-Null
$path = Join-Path $out 'BlackArrow-SystemLink-v0.9-patch.zip'
$temp = Join-Path $out ([IO.Path]::GetRandomFileName())
$zip = [IO.Compression.ZipFile]::Open($temp, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($entry in $files.GetEnumerator()) {
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $entry.Value, $entry.Key) | Out-Null
    }
} finally {
    $zip.Dispose()
}
Copy-Item -LiteralPath $temp -Destination $path -Force
Remove-Item -LiteralPath $temp
Get-FileHash -LiteralPath $path -Algorithm SHA256
