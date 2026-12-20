# Record the showcase (tools/demo_showcase.txt, or -Script): the game in a window on the clean
# quick-start copy of the stock game, the computer playing everyone, the demo starting with the
# game, which records its own picture (NBAJAM_VIDEO_RECORD, through ffmpeg) and sound; then
# tools/cut_demo.py makes the full video, a clip per caption and YouTube chapters in -Out.
#
# About 8-10 minutes. The window can be covered or moved; nothing grabs the screen. Your F10
# settings (live_tweaks.ini) are set aside and put back.
param(
    [string]$Script = 'C:\Users\Nebula PC\projects\OpenJam\tools\demo_showcase.txt',
    [string]$Out = 'C:\Users\Nebula PC\Videos\OpenJamTE-showcase',
    [string]$GameRoot = 'C:\Users\Nebula PC\projects\OpenJam\.local\vanilla_quick',
    [int]$Width = 1600, [int]$Height = 900,
    [ValidateRange(20,1800)] [int]$MaxSeconds = 720
)
$ErrorActionPreference = 'Stop'
$repo = 'C:\Users\Nebula PC\projects\OpenJam'
$exe = Join-Path $repo 'out\build\local-relwithdebinfo\nbajam_ofe.exe'
$run = Join-Path $repo '.local\runs\showcase'
if (Test-Path -LiteralPath $run) { Remove-Item -LiteralPath $run -Recurse -Force }
New-Item -ItemType Directory -Path $run, $Out, (Join-Path $repo '.local\tmp') -Force | Out-Null
$log = Join-Path $run 'game.log'

$env:TEMP = Join-Path $repo '.local\tmp'; $env:TMP = $env:TEMP
$env:LOCALAPPDATA = Join-Path $repo '.local\profile\Local'
$env:APPDATA = Join-Path $repo '.local\profile\Roaming'
# through the menus into a match (as run_capture.ps1 -Quick)
$env:NBAJAM_INPUT_SCRIPT = '4000:START;1500:START;1500:START;1500:START;1500:START;1500:START;1500:START;1500:START;1500:A;1500:A;1500:A;1500:A;1500:START;1500:A;1500:A;1500:START;1500:A;1500:A;1500:A;1500:A;1500:A;1500:A'
$env:NBAJAM_INPUT_HOLD = '150'
$env:NBAJAM_DEMO = '1'
$env:NBAJAM_DEMO_SCRIPT = $Script
$env:NBAJAM_AUDIO_RECORD = Join-Path $Out 'demo_audio.raw'
$video = Join-Path $Out 'demo_video.mp4'
$env:NBAJAM_VIDEO_RECORD = $video   # video_start.txt and ffmpeg.log go beside it
foreach ($f in $video, (Join-Path $Out 'video_start.txt')) { Remove-Item -LiteralPath $f -ErrorAction SilentlyContinue }
$env:NBAJAM_LIVE_MODEL = Join-Path $repo '.local\live_model_builds.bin'
$env:NBAJAM_COURT_ASSETS = Join-Path $repo '.local\court.bin'
foreach ($v in 'NBAJAM_LIVE_RENDER', 'NBAJAM_CAPTURE_PATH', 'NBAJAM_CAPTURE_AFTER_MS', 'NBAJAM_HITCH_LOG') { Remove-Item "env:$v" -ErrorAction SilentlyContinue }

$flags = @(
    ('--game_data_root="' + $GameRoot + '"')
    ('--user_data_root="' + (Join-Path $run 'user') + '"')
    ('--cache_root="' + (Join-Path $run 'cache') + '"')
    ('--metadata_root="' + (Join-Path $repo 'metadata') + '"')
    ('--log_file="' + $log + '"')
    '--fullscreen=false', ('--window_width=' + $Width), ('--window_height=' + $Height), '--renderer=vulkan'
)
$ini = Join-Path (Split-Path $exe) 'live_tweaks.ini'
$aside = $ini + '.showcase_aside'
if (Test-Path -LiteralPath $ini) { Move-Item -LiteralPath $ini $aside -Force }

Add-Type @'
using System; using System.Runtime.InteropServices;
public static class Win { [DllImport("kernel32.dll")] public static extern uint SetThreadExecutionState(uint f); }
'@
$game = $null
# the PC stays awake while it records (ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED)
[Win]::SetThreadExecutionState([uint32]2147483651) | Out-Null
try {
    $game = Start-Process -FilePath $exe -ArgumentList $flags -WorkingDirectory $repo -PassThru
    Write-Host 'recording (the game writes the video itself)'
    $until = (Get-Date).AddSeconds($MaxSeconds); $checked = $false
    while ((Get-Date) -lt $until -and -not $game.HasExited) {
        Start-Sleep 2
        if (-not $checked -and (Get-Date) -gt $game.StartTime.AddSeconds(25)) {
            $checked = $true
            if (-not (Test-Path -LiteralPath $video) -or (Get-Item -LiteralPath $video).Length -eq 0) {
                throw "nothing is being recorded: see $(Join-Path $Out 'ffmpeg.log') and $log"
            }
        }
        if ((Test-Path -LiteralPath $log) -and (Select-String -LiteralPath $log -Pattern 'demo: stopped' -Quiet)) { Start-Sleep 2; break }
    }
} finally {
    if ($game -and -not $game.HasExited) { Stop-Process -Id $game.Id -Force }
    # the game's end closes ffmpeg's input; it finishes the file
    for ($i = 0; $i -lt 60; $i++) {
        $busy = Get-CimInstance Win32_Process -Filter "Name='ffmpeg.exe'" | ? { $_.CommandLine -like "*$video*" }
        if (-not $busy) { break }
        Start-Sleep 1
    }
    if (Test-Path -LiteralPath $aside) {
        if (Test-Path -LiteralPath $ini) { Move-Item -LiteralPath $ini (Join-Path $run 'live_tweaks.ini') -Force }
        Move-Item -LiteralPath $aside $ini -Force
    }
}
[Win]::SetThreadExecutionState([uint32]2147483648) | Out-Null   # the display may sleep again
if (-not (Select-String -LiteralPath $log -Pattern 'demo: 0.0 s match started' -Quiet)) { throw "the match never started: see $log" }
python (Join-Path $repo 'tools\cut_demo.py') $log $Out
