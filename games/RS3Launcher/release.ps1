# The combined release: RS3Launcher.exe with both games, as a player unpacks it.
# Usage: games\RS3Launcher\release.ps1 [version]   (writes RS3Recomp-<version>.zip here; "test" by default)
# Both games must be built (games\<Game>\build.bat). No game code or game data goes in: each game's code is compiled on
# the player's PC at its first start, from their own disc, by the shared compiler folder.
#
#   RS3Launcher.exe, README.md, THIRD_PARTY.txt     the launcher (and the C++ runtime it needs)
#   assets\                                         empty: the player's discs (.iso) or extracted folders go here
#   compiler\                                       shared: the recompiler, both games' .lib, their configs
#   RainbowSix3\, BlackArrow\                     each game's exe, key icons, shader compiler and C++ runtime
param([string]$Version = 'test')
$ErrorActionPreference = 'Stop'
# the launcher shows its version and checks GitHub for a newer one (launcher.cpp kVersion): a release's must match
if ($Version -ne 'test') {
    $src = Get-Content (Join-Path $PSScriptRoot 'launcher.cpp') -Raw
    if ($src -notmatch 'kVersion = L"([^"]+)"') { throw 'launcher.cpp has no kVersion' }
    if ($Matches[1] -ne $Version) { throw "launcher.cpp's kVersion is $($Matches[1]), not ${Version}: set it and build again" }
}
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$games = 'RainbowSix3', 'BlackArrow'
$out = @{}
foreach ($g in $games) {
    $out[$g] = Join-Path $root "games\$g\out\build\release"
    if (-not (Test-Path "$($out[$g])\$g.exe")) { throw "$g is not built: run games\$g\build.bat" }
}
$launcher = Join-Path $out['RainbowSix3'] 'RS3Launcher.exe'
if (-not (Test-Path $launcher)) { throw 'RS3Launcher.exe is not built (built with RainbowSix3)' }

$sevenzip = (Get-Command 7z -ErrorAction SilentlyContinue).Source
if (-not $sevenzip) { $sevenzip = "$env:ProgramFiles\7-Zip\7z.exe" }
if (-not (Test-Path $sevenzip)) { throw '7-Zip not found: install it from 7-zip.org' }
$d3dcompiler = "${env:ProgramFiles(x86)}\Windows Kits\10\Redist\D3D\x64\d3dcompiler_47.dll"
if (-not (Test-Path $d3dcompiler)) { throw 'd3dcompiler_47.dll not found: install the Windows SDK' }
$vsdir = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$crt = Get-ChildItem "$vsdir\VC\Redist\MSVC\1*\x64\Microsoft.VC*.CRT" -Directory | Select-Object -Last 1
if (-not $crt -or -not (Test-Path "$($crt.FullName)\vcruntime140.dll")) { throw 'Visual C++ runtime not found' }
$runtime = 'msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll' | ForEach-Object { Join-Path $crt.FullName $_ }

$stage = Join-Path $root "games\RS3Launcher\out\release"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force "$stage\assets", "$stage\compiler\config" | Out-Null

# the launcher
Copy-Item $launcher, "$root\games\RS3Launcher\README.md", "$root\THIRD_PARTY.txt" $stage
Copy-Item $runtime[0], $runtime[1] $stage

# the compiler: RainbowSix3's (both have the same recompiler, XDK layouts and headers), without its work folder (the
# game code it built), and Black Arrow's .lib beside RainbowSix3's. Each game's config is config\game.toml at build:
# renamed after its game here (the runtime picks a config by the entry point in it, not by its name)
$compiler = Join-Path $out['RainbowSix3'] 'compiler'
Get-ChildItem $compiler | Where-Object { $_.Name -notin 'work', 'config' -and $_.Extension -ne '.dll' } |
    ForEach-Object { Copy-Item $_.FullName "$stage\compiler" -Recurse }
foreach ($g in $games) {
    Copy-Item "$($out[$g])\compiler\$g.lib" "$stage\compiler"
    Copy-Item "$($out[$g])\compiler\config\game.toml" "$stage\compiler\config\$g.toml"
}
# xbe_recomp.exe needs the C++ runtime beside it (Windows looks only beside the exe it starts)
Copy-Item $runtime[0], $runtime[1] "$stage\compiler"

# each game: its exe (no game code: its .dll is built at the first start), the menus' key icons, the shader compiler
foreach ($g in $games) {
    $dir = New-Item -ItemType Directory -Force "$stage\$g"
    Copy-Item "$($out[$g])\$g.exe", $d3dcompiler $dir
    Copy-Item $runtime $dir
    # key icons made ahead (Rainbow Six 3 makes its own in game from the player's copy: key_icons.cpp, no tool)
    $icons = "$root\games\$g\tools\make_key_icons.ps1"
    if (Test-Path $icons) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File $icons "$dir\textures\replacement\@keyboard" | Out-Null
        if ($LASTEXITCODE) { throw "$g's key icons were not made" }
    }
}

$zip = Join-Path $PSScriptRoot "RS3Recomp-$Version.zip"
if (Test-Path $zip) { Remove-Item $zip }
Push-Location $stage
& $sevenzip a -tzip $zip * | Out-Null
Pop-Location
if ($LASTEXITCODE) { throw '7-Zip failed' }
Get-Item $zip | Select-Object Name, Length
