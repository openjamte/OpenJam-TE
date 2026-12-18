# Install this repository's own build beside an official OpenJam release, as a separate
# folder, and put a shortcut on the desktop that starts it on the official game's data and
# saves. The official folder is only read (settings, controller database, fonts); its files
# are never changed, so the Mod Manager and the official exe keep working as before.
#
#   ./tools/install_local_build.ps1 -Official "C:\...\OpenJam-v1.2.1-win64"
param(
    [Parameter(Mandatory = $true)] [string]$Official,
    [string]$Build = (Join-Path (Split-Path -Parent $PSScriptRoot) 'out/build/local-relwithdebinfo'),
    [string]$Name = 'OpenJam (custom build)'
)
$ErrorActionPreference = 'Stop'
$Official = (Resolve-Path -LiteralPath $Official).Path
if (-not (Test-Path -LiteralPath (Join-Path $Official 'data'))) { throw "$Official has no data folder" }
$dest = Join-Path (Split-Path -Parent $Official) ((Split-Path -Leaf $Official) + '-custom')
New-Item -ItemType Directory -Force -Path $dest | Out-Null

# The build: executable, its runtime DLLs and symbols (crash reports name source lines).
foreach ($f in 'nbajam_ofe.exe', 'nbajam_ofe.pdb', 'rexruntimerd.dll', 'rexgpu-xenosrd.dll', 'TracyClientrd.dll') {
    Copy-Item -LiteralPath (Join-Path $Build $f) -Destination $dest -Force
}
# What the executable looks for beside itself. Settings are copied once, so changes made in
# the custom build stay with it; the rest is refreshed each install.
foreach ($f in 'gamecontrollerdb.txt', 'gamecontrollerdb.LICENSE.txt') {
    $src = Join-Path $Official $f
    if (Test-Path -LiteralPath $src) { Copy-Item -LiteralPath $src -Destination $dest -Force }
}
if (-not (Test-Path -LiteralPath (Join-Path $dest 'nbajam_ofe.toml')) -and
    (Test-Path -LiteralPath (Join-Path $Official 'nbajam_ofe.toml'))) {
    Copy-Item -LiteralPath (Join-Path $Official 'nbajam_ofe.toml') -Destination $dest
}
# The street court's pictures (tools/make_court_assets.ps1 makes them), if made.
$court = Join-Path (Split-Path -Parent $PSScriptRoot) '.local\court.bin'
if (Test-Path -LiteralPath $court) { Copy-Item -LiteralPath $court -Destination $dest -Force }
foreach ($d in 'ui', 'metadata') {
    $src = Join-Path $Official $d
    if (Test-Path -LiteralPath $src) { Copy-Item -LiteralPath $src -Destination $dest -Recurse -Force }
}

# Desktop shortcut: the official game's data (and its mods list) and its saves.
$exe = Join-Path $dest 'nbajam_ofe.exe'
$saves = Join-Path $Official 'saves\base'
$args = "--game_data_root=`"$Official`" --user_data_root=`"$saves`""
$lnk = Join-Path ([Environment]::GetFolderPath('Desktop')) "$Name.lnk"
$shell = New-Object -ComObject WScript.Shell
$s = $shell.CreateShortcut($lnk)
$s.TargetPath = $exe
$s.Arguments = $args
$s.WorkingDirectory = $Official
$s.IconLocation = "$exe,0"
$s.Description = 'NBA JAM: On Fire Edition - local OpenJam build (F10 live tweaks, autosave notice answered)'
$s.Save()

# Second shortcut: the same, with animation replacement on (anim_replace.bin beside the exe,
# made by nbajam-ofe-tools ant/scripts/bvh_to_anim.py). A shortcut can't set environment
# variables, so it runs a small launcher that does.
$launcher = Join-Path $dest 'play_with_animation_mods.cmd'
@"
@echo off
rem Starts the custom build with animation replacement on (anim_replace.bin beside the exe).
set NBAJAM_ANIM_REPLACE=1
start "" "$exe" $args
"@ | Set-Content -LiteralPath $launcher -Encoding ascii
$lnk2 = Join-Path ([Environment]::GetFolderPath('Desktop')) "$Name - animation mods.lnk"
$s = $shell.CreateShortcut($lnk2)
$s.TargetPath = Join-Path $env:SystemRoot 'System32\cmd.exe'
$s.Arguments = "/c `"$launcher`""
$s.WorkingDirectory = $Official
$s.WindowStyle = 7   # minimised: no console window flashing up
$s.IconLocation = "$exe,0"
$s.Description = 'NBA JAM: On Fire Edition - local OpenJam build, playing the animations in anim_replace.bin'
$s.Save()

"Installed to $dest"
"Shortcut:   $lnk"
"Runs:       `"$exe`" $args"
"Shortcut:   $lnk2 (animation replacement on)"
