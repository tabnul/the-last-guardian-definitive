# Starts the game from this repo through the launcher's runner (port\launcher\tlg_run.py; TLG_* variables set here win over the launcher's settings),
# with the debug server on 7777. Stops a running game first.
#
#   play_start.ps1                                   owner play, window, fps counter
#   play_start.ps1 -Extra "TLG_FPS=60"                the same with switches (comma separated NAME=VALUE list)
#   play_start.ps1 -Headless -Measure                no window, starts from the live save by itself; the measuring set (the code defaults, no play-set diagnostics)
#
# PLAY = the measuring set plus TLG_FRAME_STORE=1. The environment is set for the child only and removed again here, so the next call starts clean.
# Output of the game: <user>\log\game_<Tag>.txt and .err.
param([string]$Extra = "", [switch]$Headless, [string]$Tag = "play", [switch]$Measure)
. "$PSScriptRoot\dev_paths.ps1"
Stop-Game
Start-Sleep 3
$e = [ordered]@{
    TLG_DEBUG_SERVER_PORT = $DebugPort; TLG_GAME_DIR = $Cfg.game_dir
    TLG_DEV_KEYS = "1"             # F5-F9, F12, Print Screen: the dev tools instead of the player's keys
    MSYS2_ROOT = $Cfg.msys2_root   # the runner puts its clang64in (SDL3, FFmpeg, libc++) on the game's PATH
    # owner default: 120 fps at 4K. The fork's runner has no "120" mode: unlocked (its uncapped eboot patches) held to 120 by the 120 Hz vblank;
    # 3840x2160 is its native resolution patch. The launcher's own settings apply when the game starts from the launcher.
    TLG_FPS = "120"; TLG_RESOLUTION = "3840x2160"
    # memory: what the launcher gives players (their eboot patch sizes the GPU heap at 4064 MB, the runner sets TLG_DMEM_MB for it; merge plan M6);
    # never the old port's TLG_DMEM_MB=5056 / TLG_GARLIC_POOL_* (the engine gives up at start, notes 6)
    TLG_FRAMES_IN_FLIGHT = "1"   # depth 1
}
if (-not $Measure) { $e["TLG_FRAME_STORE"] = "1" }   # play set only
if ($Headless) { $e["TLG_HEADLESS"] = "1"; $e["TLG_AUTO_START"] = "1" } else { $e["TLG_SHOW_FPS"] = "1" }
foreach ($kv in $Extra.Split(",")) { if ($kv.Contains("=")) { $p = $kv.Split("=", 2); $e[$p[0].Trim()] = $p[1].Trim() } }
foreach ($k in @($e.Keys)) { Set-Item "Env:$k" $e[$k] }
$log = Join-Path $User 'log'
New-Item -ItemType Directory -Force $log | Out-Null
$proc = Start-Process -FilePath python -WindowStyle Hidden -ArgumentList "`"$Port\launcher\tlg_run.py`"" -WorkingDirectory $Port -RedirectStandardOutput "$log\game_$Tag.txt" -RedirectStandardError "$log\game_$Tag.err" -PassThru
Start-Sleep 5
foreach ($k in @($e.Keys)) { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
"started pid $($proc.Id), switches: $($Extra)"
