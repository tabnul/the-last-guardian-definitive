#!/usr/bin/env python3
"""One comparable picture of one scene, for one renderer. Linux, virtual screen (Xvfb). No AI inside.

Recipe per take: fresh start (clean save from scene-check/start.save) -> title -> retarget CONTINUE to
STAGE/SCENE -> wait until the load overlay ended -> 8 s -> hide Trico -> own camera at a fixed position,
set every tick -> freeze -> 4 s -> picture of the game window on the virtual screen.
SHOT_FREEZE chooses the freeze: "pause" (default) is the game's own pause, the way the in-game photo mode
freezes by default (luaCommand('trico pause'), checked again every 30 ticks); "speed" is the old way, game speed 0.001
(the photo mode's optional "Stop time" choice), with the game's own step (TLG_GAME_STEP=game; the continuous step of
unlocked mode lets the world creep at that speed and puts torch flames out, issue 409). At speed 0.001, and at 0.01 too, the new engine draws the water of
s10_Pit and s11_ColumnCorridor wrong, with the pause it does not: near-zero speed is a fault of the test and not of
play. "speed" stays only for comparisons with data made before 2026-12-08 (answer key, noise masks). The log line "shot state at picture" says, at each picture, whether the game is paused, its
speed, and where the camera, Trico and the boy are.
SHOT_EXPOSURE_S=N (issue 254) lets the game run N s at normal speed at the photo camera before the freeze step, so
its eye adaptation settles there (default 0 = off, the recipe of the answer key). Without it the photo keeps the
brightness the game had adapted to while its own camera looked elsewhere, which differs per take and per engine.
SHOT_EXPOSURE_S=steady runs the game at normal speed at the photo camera until the game's own exposure value stops
moving (less than 1% change over 2 s of game time, and the luminance it reads less than 2%; at most
SHOT_EXPOSURE_MAX_S seconds of wall time, default 40), then freezes: the photo's exposure then no longer depends on
what the game's camera saw before, even after it was inside a wall (there the game reads luminance 0 and raises its
exposure towards the maximum; 4 s did not bring it back). It does not undo every other state from before (see README:
in 2 of 10 normal-renderer takes after a wall the camera still saw nothing or a room was missing). Set it for both
engines whenever both are taken fresh in the same run.
SHOT_TRICO=show (environment) leaves out the "hide Trico" step only; the default is SHOT_TRICO=hide.
SHOT_TRICO=away hides him as now and then sends him 1000 units up (MS.CondorSetPosition), so his occluder spheres
no longer darken walls and floor near the camera (issue 260); the log says where he was before and after.
SHOT_LEAVEOUT=camera,pose,freeze,tick leaves out those photo steps (active camera, camera pose once, freeze, camera tick;
"speed" is the old name of "freeze").
SHOT_PLAY_S=N lets the game play N seconds after the load, before the photo steps (measurement runs; default 0).
SHOT_GAME_CLOCK=0 turns off the game clock line (default on): the sum of the game's per-frame steps from the end of
loading to the photo, printed as "shot game clock <game s> over <wall s>" (below 20 FPS the game moves its
world by at most 50 ms a frame, so the same 8 s of wall time are different game moments on different builds).
SHOT_PAD_PATTERN=FILE plays a timed pad pattern (pads/*.txt) during that time; the play time is at least the pattern's.
SHOT_BURST=N takes N pictures per take instead of one (issue 327): the first as always, then N-1 more, SHOT_BURST_GAP_S
apart (default 0.2), named TAG_b02.png ... A still scene must give N equal pictures; a picture that changes between
them while the game stands still is a flicker (threadcheck.py uses this).
SHOT_PORT=DIR runs the game build in DIR (a worktree's port folder) with this copy of the script (default: the port
folder this script is in), so a build made before a change to this script can be photographed the same way.
One game at a time: a test start may never restart itself (NO_RESTART). A scene that asks for it (the end of s18_Ending
_070_Ending_Owari) ends, and the take says "the scene restarted the game", which is not a crash and is not retried. A take
during which a second game ran fails.
A take that ends during the photo steps says "crash during photo (before the picture)" (issue 20); sweep.py retries those.
No FPS here: photo mode pauses the game, so its frame rate says nothing (FPS: scene-check or bench).

Usage: shot.py OUT STAGE SCENE VKB TAKES [--cam "X Y Z PITCH YAW"] [NAME=VALUE ...]
  OUT   folder for the pictures and logs (outside the repo). Pictures: OUT/STAGE__SCENE/vkbV_takeN.png
  VKB   0 = normal renderer (the Classic Engine: only builds up to v0.99.3 have it), 1 = new engine (always set explicitly)
The fixed camera is taken from the game's own camera in the first take ever made of that scene and kept in
OUT/STAGE__SCENE/camera.txt; every later take, of either renderer, uses the same one. --cam overrides it.
Run with the build environment loaded (source /home/runner/loop/build-env on the test box)."""
import glob, http.client, os, re, shutil, signal, subprocess, sys, threading, time, urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import compare  # noqa: E402  (blank picture check)

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = os.path.abspath(os.environ.get("SHOT_PORT") or os.path.dirname(os.path.dirname(HERE)))
if not os.path.isfile(os.path.join(PORT, "launcher", "tlg_run.py")):
    sys.exit(f"SHOT_PORT={PORT}: no launcher/tlg_run.py there (give a build's port folder)")
START = os.path.join(PORT, "tools", "scene-check", "start.save")
# Windows (owner's PC sweep, issue 89): the game runs from an install folder (SHOT_INSTALL, a staged release with
# this build's out/), fullscreen on the real screen; the picture is the game window's area of that screen.
WIN = os.name == "nt"
INSTALL = os.environ.get("SHOT_INSTALL", "")
if WIN and not os.path.isfile(os.path.join(INSTALL, "Play The Last Guardian.exe")):
    sys.exit("Windows: set SHOT_INSTALL to the test install (the folder with 'Play The Last Guardian.exe')")
USER = os.path.join(INSTALL, "user") if WIN else os.environ.get("TLG_USER_DIR", os.path.expanduser("~/tlgrun/user"))
DISPLAY = os.environ.get("SHOT_DISPLAY", ":93")
TITLE_S, LOAD_S, WAIT_S, SETTLE_S = 400, 240, 8, 4
# Empty: a game that asks for a restart ends instead (runtime_restart in src/probe.c, also in v0.99.3). Otherwise it starts
# a second game that this script does not know: two games at once, and one left open after the run (AMD PC, 2026-12-29).
NO_RESTART = {"TLG_RESTART_COMMAND": ""}
RESTART_LINE = "sceSystemServiceLoadExec("
PLAY_S = float(os.environ.get("SHOT_PLAY_S", "0"))
GAME_CLOCK = os.environ.get("SHOT_GAME_CLOCK", "1") != "0"
# eye adaptation settles at the photo camera first; "steady" = until the game's exposure stops moving
EXPOSURE_STEADY = os.environ.get("SHOT_EXPOSURE_S", "0").strip().lower() == "steady"
try:
    EXPOSURE_S = 0.0 if EXPOSURE_STEADY else float(os.environ.get("SHOT_EXPOSURE_S", "0"))
    EXPOSURE_MAX_S = float(os.environ.get("SHOT_EXPOSURE_MAX_S", "40"))
except ValueError:
    sys.exit("SHOT_EXPOSURE_S: seconds (0 = off) or 'steady'; SHOT_EXPOSURE_MAX_S: seconds")
if EXPOSURE_S < 0 or EXPOSURE_MAX_S <= 0:
    sys.exit("SHOT_EXPOSURE_S: seconds, 0 or more (0 = off), or 'steady'; SHOT_EXPOSURE_MAX_S: more than 0")
PAD_PATTERN = os.environ.get("SHOT_PAD_PATTERN", "")
try:  # issue 327: pictures per take, and the time between them
    BURST = int(os.environ.get("SHOT_BURST", "1"))
    BURST_GAP_S = float(os.environ.get("SHOT_BURST_GAP_S", "0.2"))
except ValueError:
    sys.exit("SHOT_BURST: a whole number of pictures; SHOT_BURST_GAP_S: seconds")
if BURST < 1 or BURST_GAP_S < 0:
    sys.exit("SHOT_BURST: 1 or more; SHOT_BURST_GAP_S: 0 or more")


def read_pattern(path):
    """A pad pattern (pads/README.md): lines "SECONDS TOKENS..." in rising order; the tokens of a line (the game's
    TLG_PAD_FILE tokens, none = let go) hold from that time to the next line; the last line ends the pattern."""
    steps = []
    with open(path) as f:
        for n, line in enumerate(f, 1):
            line = line.split("#", 1)[0].split()
            if not line:
                continue
            try:
                t = float(line[0])
            except ValueError:
                sys.exit(f"{path}:{n}: a line starts with its time in seconds")
            if steps and t < steps[-1][0]:
                sys.exit(f"{path}:{n}: times must rise")
            steps.append((t, " ".join(line[1:])))
    if not steps:
        sys.exit(f"{path}: empty pad pattern")
    return steps


PATTERN = read_pattern(PAD_PATTERN) if PAD_PATTERN else []
GB = 1 << 30
JOURNAL = os.environ.get("SHOT_JOURNAL", "/home/runner/loop/journal.md")

HEAD = ("local ls = loadstring or load\n"
        "local function L(s) local g = ls('--TLGLOG ' .. tostring(s)) if g then g() end end\n")
WARP = HEAD + """L('shot warp @STAGE@ @SCENE@')
if ControllerMenu and ControllerMenu.Tick then
  pcall(function()
    UnRegisterTick(ControllerMenu.Tick)
    DelayExec(function() GUI_DrawText(0, 0, 1, 1, "0x0", " ") end)
  end)
end
local orig = LoadCheckPoint
LoadCheckPoint = function(...)
  LoadCheckPoint = orig
  local r = orig(...)
  GameFlag.Stage, GameFlag.Scene = '@STAGE@', '@SCENE@'
  L('shot retarget ' .. GameFlag.Stage .. ' ' .. GameFlag.Scene)
  return r
end
local ok, e = pcall(GameMenu_AutoAsing_SelectTitleContinue)
if not ok then L('shot warp error: ' .. tostring(e)) end
"""
CAM = HEAD + """local ok, e = pcall(function()
  local src = FindObject('_world').activeCamera
  local p = Vector(src.worldPosition) local r = Vector(src.worldRotation:ToEuler())
  L(string.format('shot cam %.4f %.4f %.4f %.4f %.4f from=%s', p.X, p.Y, p.Z, r.X, r.Y, tostring(src:GetName())))
end)
if not ok then L('shot cam error: ' .. tostring(e)) end
"""
# game clock: a tick that sums the two step numbers every tick gets (dt, edt) from the end of loading; read at the photo
CLOCK_START = HEAD + """if _TLG_SHOTCLK then pcall(UnRegisterTick, _TLG_SHOTCLK) end
local c = {n = 0, dt = 0, edt = 0}
_TLG_SHOTCLK_SUM = c
_TLG_SHOTCLK = function(dt, edt)
  c.n = c.n + 1
  if type(dt) == 'number' then c.dt = c.dt + dt end
  if type(edt) == 'number' then c.edt = c.edt + edt end
end
RegisterTick(_TLG_SHOTCLK)
L('shot clock start')
"""
CLOCK_READ = HEAD + """local c = _TLG_SHOTCLK_SUM
if c then
  pcall(UnRegisterTick, _TLG_SHOTCLK)
  L(string.format('shot clock read frames=%d dt=%.4f edt=%.4f', c.n, c.dt, c.edt))
else
  L('shot clock read none')
end
"""
# the paused state as text; 'x' when the game's function fails (a pcall, so a missing function cannot stop the photo)
PAUSED = "local function paused() local ok, v = pcall(TricoGame_IsGamePause) return ok and tostring(v) or 'x' end\n"
# the game's current (adapted) exposure: the post-process object of the default environment; 'x' when not found
EXPO = ("local function exposure() local ok, v = pcall(function() return FindObject('_default_env_pp').exposure end)\n"
        "  return ok and tostring(v) or 'x' end\n")
# How the photo freezes the game (SHOT_FREEZE). "pause" does what the in-game photo mode does by default
# (PhotoOnLua in port/app/tlg_lua.cpp): the game's own pause, and a tick that pauses again every 30 ticks when
# something let the game run on (photo mode logged paused=false right after the command once). Ticks keep running in
# the pause, so the camera tick still holds the pose. "speed" is the old game speed 0.001.
FREEZE_MODE = os.environ.get("SHOT_FREEZE", "pause")
FREEZE_STEP = {
    "speed": "  MS.SetGameSpeed(0.001, 0)",
    "pause": ("  if not TricoGame_IsGamePause() then luaCommand('trico pause') end\n"
              "  if _TLG_SHOTPAUSE then pcall(UnRegisterTick, _TLG_SHOTPAUSE) end\n"
              "  local n, again = 0, 0\n"
              "  _TLG_SHOTPAUSE = function()\n"
              "    n = n + 1\n"
              "    if n % 30 ~= 0 then return end\n"
              "    if n == 30 then L('shot freeze tick 30 paused=' .. paused()) end\n"
              "    if not TricoGame_IsGamePause() then\n"
              "      again = again + 1 luaCommand('trico pause')\n"
              "      if again <= 5 then L('shot freeze pause again at tick ' .. n .. ' (' .. again .. ')') end\n"
              "    end\n"
              "  end\n"
              "  RegisterTick(_TLG_SHOTPAUSE)"),
}.get(FREEZE_MODE)
# Game speed 0.001 only stands the world still with the game's own step: the game cuts its step to whole 1/360 s, so a
# step that small is 0. The continuous step that unlocked mode turns on (TLG_GAME_STEP=raw, set by tlg_run.py since
# 2026-11-21, after the answer key of 2026-11-18) hands the game the uncut step: the world creeps, and fire shows only
# sparks (issue 409: torches out in 6 of 10 takes of AT_PullSwitch_002, 0 of 6 with the game's own step) and the water
# of issue 290 breaks. So "speed" asks for the game's own step, as the normal renderer had it; a NAME=VALUE wins.
FREEZE_GAME_ENV = {"speed": {"TLG_GAME_STEP": "game"}}.get(FREEZE_MODE, {})


def freeze_env(env):
    """The game's settings with what the freeze needs added (FREEZE_GAME_ENV); a setting given as NAME=VALUE stays."""
    return dict(FREEZE_GAME_ENV, **env)


PHOTO = HEAD + PAUSED + """local ok, e = pcall(function()
@TRICO@
@CAMERA@
@POSE@
@TICK@
@FREEZE@
  L('shot photo on cam=' .. tostring(FindObject('_world').activeCamera:GetName()) .. ' speed=' .. tostring(MS.GetGameSpeed())
    .. ' paused=' .. paused())
end)
if not ok then L('shot photo error: ' .. tostring(e)) end
"""
# issue 254: the game adapts its exposure over game time to what the camera sees (luminance read back from the GPU
# each frame); the freeze stops that state. So the photo camera is held at normal speed first, then frozen.
FREEZE = HEAD + PAUSED + EXPO + """if _TLG_SHOTEXP then pcall(UnRegisterTick, _TLG_SHOTEXP) end
local ok, e = pcall(function()
@FREEZE@
end)
local lum = 'none'
pcall(function() lum = tostring(FindObject('_default_env').averageLuminance) end)
local speed = 'none'
pcall(function() speed = tostring(MS.GetGameSpeed()) end)
L('shot freeze ' .. tostring(ok) .. ' ' .. tostring(e) .. ' speed=' .. speed .. ' paused=' .. paused() .. ' luminance=' .. lum
  .. ' exposure=' .. exposure())
""".replace("@FREEZE@", FREEZE_STEP or "")
# The state at each picture: paused, game speed, camera, Trico and the boy (world positions)
STATE = HEAD + PAUSED + EXPO + """local function at(name)
  local ok, v = pcall(function()
    local o = name == 'cam' and FindObject('_world').activeCamera or FindObject(name)
    local p = Vector(o.worldPosition)
    return string.format('%.4f,%.4f,%.4f', p.X, p.Y, p.Z)
  end)
  return ok and v or 'x'
end
local speed = 'x'
pcall(function() speed = tostring(MS.GetGameSpeed()) end)
L('shot state at picture paused=' .. paused() .. ' speed=' .. speed .. ' cam=' .. at('cam') .. ' trico=' .. at('Condor')
  .. ' boy=' .. at('Player') .. ' exposure=' .. exposure())
"""
# SHOT_EXPOSURE_S=steady: a tick sums the game's step (dt) and keeps the exposure and the luminance the game reads
# back over the last 2 s of game time; when that window spans 2 s, the exposure values lie within 1% of each other and
# the luminance values within 2%, it logs "shot exposure steady" and stops. The luminance is checked too because
# right after the camera cut it can still be moving (the new engine's reading creeps for about 3 s), and the
# exposure then has not started to follow it yet; ticks whose luminance cannot be read are left out of that check
# ("luminance not read" on the line when none could be). "shot exposure unknown" when the exposure cannot be read
# for 10 ticks in a row (then the script freezes at once, as without the switch).
STEADY = HEAD + EXPO + """if _TLG_SHOTEXP then pcall(UnRegisterTick, _TLG_SHOTEXP) end
local t, n, misses, hist = 0, 0, 0, {}
-- values of field i in the window lie within share of each other (fields that could not be read are left out;
-- true when none was read)
local function within(i, share)
  local lo, hi
  for _, h in ipairs(hist) do
    if h[i] then lo = math.min(lo or h[i], h[i]) hi = math.max(hi or h[i], h[i]) end
  end
  return lo == nil or hi - lo <= share * math.abs(hi)
end
_TLG_SHOTEXP = function(dt)
  n = n + 1
  if type(dt) == 'number' then t = t + dt end
  local v = tonumber(exposure())
  if not v then  -- 10 ticks in a row without a value: give up (one missing tick does not end the wait)
    misses = misses + 1
    if misses == 10 then L('shot exposure unknown') pcall(UnRegisterTick, _TLG_SHOTEXP) end
    return
  end
  misses = 0
  local ok, lum = pcall(function() return tonumber(FindObject('_default_env').averageLuminance) end)
  if not ok then lum = nil end
  hist[#hist + 1] = {t, v, lum}
  while #hist > 1 and t - hist[2][1] >= 2.0 do table.remove(hist, 1) end
  if t - hist[1][1] < 2.0 then return end
  if within(2, 0.01) and within(3, 0.02) then
    -- luminance 0 = the camera sees nothing (inside geometry, or nothing drawn): the take fails (shot.py)
    L(string.format('shot exposure steady %.4f after %.2f s game time (%d ticks) luminance %s%s', v, t, n,
      lum and string.format('%.4f', lum) or 'not read', lum == 0 and ' (luminance 0: the camera sees nothing)' or ''))
    pcall(UnRegisterTick, _TLG_SHOTEXP)
  end
end
RegisterTick(_TLG_SHOTEXP)
L('shot exposure watch start ' .. exposure())
"""
# the photo setup as separate steps; SHOT_LEAVEOUT=camera,pose,freeze,tick leaves those out (measurement, issue 20).
# The camera tick comes before the freeze, so a failing freeze cannot leave the camera without its tick (the take then
# fails with "photo setup failed").
STEPS = {
    "camera": "  CameraManager:SetActiveCamera('default')",
    "pose": ("  local cam = FindObject('_default_camera')\n"
             "  cam.position = Vector(@PX@, @PY@, @PZ@) cam.rotation = Vector(@PITCH@, @YAW@, 0)"),
    "freeze": FREEZE_STEP,
    "tick": ("  local pos, rot = Vector(@PX@, @PY@, @PZ@), Vector(@PITCH@, @YAW@, 0)\n"
             "  RegisterTick(function() local c = FindObject('_default_camera') if c then c.position = pos c.rotation = rot end end)"),
}
# "speed" is the old name of the freeze step (before 2026-12-08)
LEAVEOUT = ["freeze" if x == "speed" else x for x in os.environ.get("SHOT_LEAVEOUT", "").split(",") if x]
HIDE = """  local t = FindObject('Condor')
  if t then
    pcall(MS.CondorStopAll)
    local ok, e = pcall(MS.InvisibleEntity, t)
    L('shot trico hide ' .. tostring(ok) .. ' ' .. tostring(e))
  else
    L('shot trico hide none')
  end"""
AWAY = """
  local function P(tag) pcall(function() local q = Vector(t.worldPosition) L(string.format('shot trico pos %s %.2f %.2f %.2f', tag, q.X, q.Y, q.Z)) end) end
  if t then
    P('before')
    local ok2, e2 = pcall(MS.CondorSetPosition, Vector(185.5, 1000, -141.2))
    L('shot trico away ' .. tostring(ok2) .. ' ' .. tostring(e2))
    P('after')
    local n = 0
    RegisterTick(function() n = n + 1 if n == 30 or n == 300 then P('tick' .. n) end end)
  end"""
SHOW = "  L('shot trico hide off (SHOT_TRICO=show): Trico stays visible and keeps moving')"
# SHOT_TRICO=show leaves out the "hide Trico" step (no CondorStopAll, no InvisibleEntity); every other step stays
TRICO = os.environ.get("SHOT_TRICO", "hide")


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


class Screen:
    """Own Xvfb, so the game window is the only thing on it and the display number is known. Windows: the real screen."""
    def __init__(self):
        if WIN:
            return
        if os.path.exists(f"/tmp/.X11-unix/X{DISPLAY[1:]}"):
            sys.exit(f"display {DISPLAY} is in use (set SHOT_DISPLAY)")
        self.proc = subprocess.Popen(["Xvfb", DISPLAY, "-screen", "0", "1920x1080x24", "-nolisten", "tcp"],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(50):
            if run(["xwininfo", "-root", "-display", DISPLAY]).returncode == 0:
                return
            time.sleep(0.1)
        sys.exit("Xvfb did not start")

    def close(self):
        if WIN:
            return
        self.proc.terminate()
        self.proc.wait(10)


TITLE = "Lua: demo game/stages/s01_OpeningA/demo/opA_010 titleScreen"


def said(lines, text):
    """The log has this line, also when another thread wrote into the middle of it. Seen at the title, where the new
    engine's camera cut warning comes at the same moment: "GLua: demo game/Pstages/.../opA_010U [Render.Vul titleScreenk"."""
    for i, line in enumerate(lines):
        if text in line:
            return True
        both = line + (lines[i + 1] if i + 1 < len(lines) else "")
        at = start = both.find(text[0])
        for c in text:
            at = both.find(c, at) + 1
            if not at or at - start > len(text) + 200:  # the other thread's line in between
                break
        else:
            return True
    return False


def win_pids():
    """Windows: the process ids of this install's game, by the program's full path (never another install's game)."""
    exe = os.path.join(os.path.abspath(INSTALL), "out", "tlg-probe.exe").replace("'", "''")
    out = run(["powershell", "-NoProfile", "-Command", "Get-Process tlg-probe -ErrorAction SilentlyContinue | "
               f"Where-Object Path -eq '{exe}' | ForEach-Object Id"]).stdout
    return {int(p) for p in out.split()}


def win_raise(hwnd):
    """Windows: one try to make this window the foreground window; True when it is."""
    import ctypes
    from ctypes import wintypes
    u, me = ctypes.windll.user32, ctypes.windll.kernel32.GetCurrentThreadId()
    u.GetForegroundWindow.restype = wintypes.HWND
    u.SetForegroundWindow.argtypes = u.BringWindowToTop.argtypes = u.IsIconic.argtypes = [wintypes.HWND]
    u.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
    u.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.c_void_p]
    front = u.GetForegroundWindow()
    if front == hwnd:
        return True
    # Windows refuses SetForegroundWindow from a program that is not in front itself: this thread joins the input of
    # the front window's thread for the call and taps Alt
    them = u.GetWindowThreadProcessId(front, None) if front else 0
    joined = bool(them and them != me and u.AttachThreadInput(me, them, True))
    u.keybd_event(0x12, 0, 0, 0)  # VK_MENU down
    u.keybd_event(0x12, 0, 2, 0)  # VK_MENU up
    if u.IsIconic(hwnd):
        u.ShowWindow(hwnd, 9)  # restore
    u.BringWindowToTop(hwnd)
    u.SetForegroundWindow(hwnd)
    if joined:
        u.AttachThreadInput(me, them, False)
    return u.GetForegroundWindow() == hwnd


def win_front(game, seconds=10):
    """Windows: "" once the game window is the foreground window, else why not. A game that is not in front gives no
    picture, so the take stops here and not after the waits for the title and the load."""
    opened, hwnd = time.monotonic() + TITLE_S, None  # the launcher prepares the game files first
    while not hwnd:
        if game.ended() is not None or time.monotonic() > opened:
            return "no window"
        game.wait(1)
        hwnd = win_window()
    end = time.monotonic() + seconds
    while not win_raise(hwnd):
        if time.monotonic() > end:
            return "not in front: Windows keeps another window before the game"
        game.wait(1)
    return ""


def win_window():
    """Windows: the largest visible window of the game, or None."""
    import ctypes
    from ctypes import wintypes
    u = ctypes.windll.user32
    pids, found = win_pids(), []

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def each(hwnd, _):
        pid = wintypes.DWORD()
        u.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        r = wintypes.RECT()
        if pid.value in pids and u.IsWindowVisible(hwnd) and u.GetWindowRect(hwnd, ctypes.byref(r)):
            found.append(((r.right - r.left) * (r.bottom - r.top), hwnd))
        return True
    u.EnumWindows(each, 0)
    return max(found)[1] if found else None


def win_picture(path):
    """Windows: bring the game window to the front, then save only that window's area of the screen."""
    import ctypes
    from ctypes import wintypes
    from PIL import ImageGrab
    u = ctypes.windll.user32
    u.SetProcessDPIAware()
    hwnd = win_window()
    if not hwnd:
        return "no window"
    u.ShowWindow(hwnd, 9)  # restore if minimised
    win_raise(hwnd)
    time.sleep(1.0)
    r, pt = wintypes.RECT(), wintypes.POINT(0, 0)
    u.GetClientRect(hwnd, ctypes.byref(r))
    u.ClientToScreen(hwnd, ctypes.byref(pt))
    w, h = r.right, r.bottom
    if w <= 0 or h <= 0:
        return "no window"

    # Windows may refuse SetForegroundWindow (someone uses the PC): a grab of the screen area would then hold other
    # windows (owner rule: pictures of the game window only). Grab only when the game window is in front and owns
    # the centre and the four corners of its area, before and after the grab; else save nothing.
    for f, args in ((u.GetForegroundWindow, []), (u.WindowFromPoint, [wintypes.POINT]), (u.GetAncestor, [wintypes.HWND, wintypes.UINT])):
        f.argtypes, f.restype = args, wintypes.HWND  # full-width handles (int), as EnumWindows gives

    def on_top():
        if u.GetForegroundWindow() != hwnd:
            return False
        for fx, fy in ((0.5, 0.5), (0.02, 0.02), (0.98, 0.02), (0.02, 0.98), (0.98, 0.98)):
            at = u.WindowFromPoint(wintypes.POINT(pt.x + int(w * fx), pt.y + int(h * fy)))
            if u.GetAncestor(at, 2) != hwnd:  # GA_ROOT
                return False
        return True
    if not on_top():
        return "not in front: another window covers the game, no picture taken"
    picture = ImageGrab.grab(bbox=(pt.x, pt.y, pt.x + w, pt.y + h), all_screens=True)
    if not on_top():
        return "not in front: another window came over the game, no picture taken"
    picture.save(path)
    return f"{w}x{h}" if os.path.exists(path) else "import failed: grab saved nothing"


def game_window():
    """The largest mapped top level window on the virtual screen (the game's)."""
    best = None
    out = run(["xwininfo", "-root", "-children", "-display", DISPLAY]).stdout
    for wid in re.findall(r"^\s+(0x[0-9a-f]+)", out, re.M):
        info = run(["xwininfo", "-id", wid, "-display", DISPLAY]).stdout
        if "IsViewable" not in info:
            continue
        w = int(re.search(r"Width: (\d+)", info)[1])
        h = int(re.search(r"Height: (\d+)", info)[1])
        if not best or w * h > best[1] * best[2]:
            best = (wid, w, h)
    return best


def picture(path):
    if WIN:
        return win_picture(path)
    win = game_window()
    if not win:
        return "no window"
    r = run(["import", "-display", DISPLAY, "-window", win[0], path])
    return f"{win[1]}x{win[2]}" if r.returncode == 0 and os.path.exists(path) else "import failed: " + r.stderr.strip()


class MemoryGuard:
    """GPU memory guard. A run that filled the GPU memory once hung the game inside the kernel driver
    (unkillable, the host had to be power-cycled: issue 11). While the game runs, a thread reads the GTT use
    of every AMD card from sysfs every 0.25 s; above the limit it kills the whole process group of the game at
    once, before the driver can block. SHOT_GTT_LIMIT_GB (default 16, 0 = off) is the switch."""
    FILES = "/sys/class/drm/card[0-9]*/device/mem_info_gtt_used"

    def __init__(self):
        text = os.environ.get("SHOT_GTT_LIMIT_GB", "16")
        try:
            self.limit = float(text) * GB
        except ValueError:
            sys.exit(f"SHOT_GTT_LIMIT_GB={text!r} is not a number")
        self.files, self.unreadable = sorted(glob.glob(self.FILES)), set()
        if self.limit <= 0:
            print("GPU memory guard: OFF (SHOT_GTT_LIMIT_GB=0)", flush=True)
            self.files = []
        elif not self.files:
            print("GPU memory guard: NOT ACTIVE, no mem_info_gtt_used in sysfs (not an AMD card on Linux?)", flush=True)
        else:
            print(f"GPU memory guard: limit {self.limit / GB:.2f} GB GTT, cards: "
                  + " ".join(f.split("/")[4] for f in self.files), flush=True)

    @staticmethod
    def read(path):
        try:
            with open(path) as f:
                return int(f.read())
        except (OSError, ValueError):
            return None

    def use(self):
        """(highest GTT use, its VRAM use, card) over the cards, in bytes."""
        best = (0, 0, "")
        for f in self.files:
            gtt = self.read(f)
            if gtt is None:  # an unreadable file is said once, never counted as 0 silently
                if f not in self.unreadable:
                    self.unreadable.add(f)
                    print(f"  GPU memory guard: cannot read {f}; that card is not guarded", flush=True)
                continue
            if gtt >= best[0]:
                best = (gtt, self.read(f.replace("gtt_used", "vram_used")) or 0, f.split("/")[4])
        return best

    def before(self):
        """Before the game starts: the start value. Returns a failure reason when the limit is already passed."""
        self.fired, self.peak, self.stop, self.thread = "", (0, 0, ""), threading.Event(), None
        if not self.files:
            return ""
        gtt, vram, card = self.use()
        print(f"  GPU memory at start: GTT {gtt / GB:.2f} GB, VRAM {vram / GB:.2f} GB ({card})", flush=True)
        if gtt > self.limit:
            return self.trip(gtt, card, "before the game started; not started")
        return ""

    def watch(self, proc):
        self.proc = proc
        if self.files:
            self.thread = threading.Thread(target=self.loop, daemon=True)
            self.thread.start()

    def loop(self):
        while not self.stop.is_set():
            gtt, vram, card = self.use()
            if gtt > self.peak[0]:
                self.peak = (gtt, vram, card)
            if gtt > self.limit:
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                self.trip(gtt, card, "game killed")
                return
            self.stop.wait(0.25)

    def trip(self, gtt, card, what):
        self.fired = f"GPU memory guard: {gtt / GB:.2f} GB used, limit {self.limit / GB:.2f} GB ({card}, {what})"
        print("  " + self.fired, flush=True)
        line = f"{time.strftime('%F %T')} MAJOR: shot.py stopped a take because the GPU memory passed the guard ({self.fired})."
        if os.path.isfile(JOURNAL):
            with open(JOURNAL, "a") as f:
                f.write(line + "\n")
        else:
            print(f"  (no journal at {JOURNAL}: {line})", flush=True)
        return self.fired

    def end(self):
        if not self.files:
            return
        self.stop.set()
        if self.thread:
            self.thread.join(5)
        gtt, vram, card = self.peak
        print(f"  GPU memory peak during the take: GTT {gtt / GB:.2f} GB, VRAM {vram / GB:.2f} GB ({card})", flush=True)


class Game:
    def __init__(self, env, log_path, exec_path):
        self.log_path, self.seen = log_path, []
        if WIN:
            return self.win_start(env, exec_path)
        # no TLG_ setting of the calling shell reaches the game: only the fixed ones below and NAME=VALUE
        base = {k: v for k, v in os.environ.items() if not k.startswith("TLG_")}
        full = dict(base, DISPLAY=DISPLAY, MESA_VK_WSI_DEBUG="sw", TLG_USER_DIR=USER, TLG_SKIP_LOGOS="1",
                    TLG_FPS="unlocked", TLG_HDR="0", TLG_FG="0", TLG_DLAA="1", TLG_LUA_EXEC=exec_path)
        full.update(env, **NO_RESTART)
        self.log = open(log_path, "w")
        self.proc = subprocess.Popen([sys.executable, os.path.join(PORT, "launcher", "tlg_run.py")], cwd=PORT,
                                     env=full, stdout=self.log, stderr=subprocess.STDOUT, start_new_session=True)

    def win_start(self, env, exec_path):
        """Windows: start the install's launcher exe; the game writes its own log in out/logs (copied to TAG.log)."""
        base = {k: v for k, v in os.environ.items() if not k.startswith("TLG_")}
        full = dict(base, TLG_SKIP_LOGOS="1", TLG_FPS="unlocked", TLG_HDR="0", TLG_FG="0", TLG_DLAA="1",
                    TLG_FRAME_STATS="1", TLG_LUA_EXEC=exec_path)
        full.update(env, **NO_RESTART)
        self.launched, self.game_log, self.log = time.time(), None, None
        # logs that exist before the start are never this game's: the previous take's game can still write its last
        # lines (a newer time) when this one starts, and was then taken for this game's log
        self.old_logs = set(glob.glob(os.path.join(INSTALL, "out", "logs", "run-*.log")))
        self.proc = subprocess.Popen([os.path.join(INSTALL, "Play The Last Guardian.exe")], cwd=INSTALL, env=full,
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def ended(self):
        """None while the game runs, else its exit code ("unknown" on Windows, where the launcher starts it)."""
        if not WIN:
            return self.proc.poll()
        return None if game_running() or time.time() - self.launched < 30 else "unknown"

    def win_lines(self):
        if not self.game_log:
            logs = []
            for p in glob.glob(os.path.join(INSTALL, "out", "logs", "run-*.log")):
                if p in self.old_logs:
                    continue
                try:
                    if os.path.getmtime(p) >= self.launched - 1:
                        logs.append((os.path.getmtime(p), p))
                except OSError:
                    continue  # the game deletes old logs while we look
            if not logs:
                return self.seen
            self.game_log = max(logs)[1]
        try:
            with open(self.game_log, errors="replace") as f:
                self.seen = f.read().splitlines()
        except OSError:
            pass
        return self.seen

    def lines(self):
        if WIN:
            return self.win_lines()
        with open(self.log_path, errors="replace") as f:
            self.seen = f.read().splitlines()
        return self.seen

    def wait(self, seconds, until=lambda ls: False):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if until(self.lines()):
                return True
            if self.ended() is not None:
                return False
            time.sleep(0.2)
        return False

    def find(self, text, start=0):
        return next((l for l in self.lines()[start:] if text in l), "")

    def close(self):
        if WIN:  # our own test start of the game (never the owner's): closed like bench.py does
            for pid in win_pids():
                run(["taskkill", "/F", "/PID", str(pid)])
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:  # a launcher that stays could still start a game after this take
                run(["taskkill", "/F", "/T", "/PID", str(self.proc.pid)])
            if self.game_log:
                shutil.copyfile(self.game_log, self.log_path)
            if not gone():
                raise SystemExit("the game did not exit after the take; stopped")
            return
        for sig in (signal.SIGTERM, signal.SIGKILL):
            try:
                os.killpg(self.proc.pid, sig)
            except ProcessLookupError:
                break
            try:
                self.proc.wait(10)
                break
            except subprocess.TimeoutExpired:
                pass
        self.log.close()
        if not gone():
            raise SystemExit("the game did not exit after the take; stopped")


def game_running():
    if WIN:
        return "tlg-probe.exe" in run(["tasklist", "/FI", "IMAGENAME eq tlg-probe.exe"]).stdout
    return run(["pgrep", "-x", "tlg-probe"]).returncode == 0


def games():
    """The command lines of all running games, of any install. The game program also runs as a helper that reads or packs
    a .zar file; that is not a game."""
    if WIN:
        out = run(["powershell", "-NoProfile", "-Command",
                   "Get-CimInstance Win32_Process -Filter \"Name='tlg-probe.exe'\" | ForEach-Object { 'game ' + $_.CommandLine }"]).stdout
    else:
        out = run(["pgrep", "-x", "-a", "tlg-probe"]).stdout
    return [line for line in out.splitlines() if line.strip() and " --zar-" not in line]


def gone(seconds=20):
    """True once no game process is left (a killed game takes a moment to go)."""
    end = time.monotonic() + seconds
    while game_running():
        if time.monotonic() > end:
            return False
        time.sleep(0.5)
    return True


def take(guard, out, tag, stage, scene, env, cam_file, cam_arg):
    exec_path = os.path.join(out, "exec.lua")

    def send(text):
        with open(exec_path + ".new", "w", newline="\n") as f:
            f.write(text + f"-- {time.time()}\n")
        os.replace(exec_path + ".new", exec_path)  # the game never reads a half written file
    send("-- idle\n")
    why = guard.before()
    if why:
        return why
    game = Game(env, os.path.join(out, tag + ".log"), exec_path)
    guard.watch(game.proc)
    try:
        status = steps(game, send, out, tag, stage, scene, env, cam_file, cam_arg)
        code = game.ended()
        running = games()
        if len(running) > 1:
            status = f"two games at once: {len(running)} games ran during the take, its result does not count"
        elif code is not None and game.find(RESTART_LINE):
            status = "the scene restarted the game (not a crash; test starts end there)"
        elif code is not None and not guard.fired:  # it ended by itself, before this script closed it
            print(f"  game ended by itself before the take was done (exit code {code})", flush=True)
    finally:
        try:
            game.close()
        finally:
            guard.end()
    return guard.fired or status


def steps(game, send, out, tag, stage, scene, env, cam_file, cam_arg):
    why = win_front(game) if WIN else ""
    if why:
        return "picture failed: " + why
    if not game.wait(TITLE_S, lambda ls: said(ls, TITLE)):
        return "no title" if game.ended() is None else "ended before title"
    # the renderer that really runs: the new engine says so in its log, the normal renderer (builds up to v0.99.3) does not
    # Windows (issue 89): the release launcher writes no "Renderer:" line; the new engine's own frame-rate lines end in
    # "; new engine" (TLG_FRAME_STATS=1, every 5 s; the title can come first, so wait for one such line)
    if WIN:
        game.wait(8, lambda ls: any(l.startswith("Frame stats:") for l in ls))
    new_engine = any(l.startswith("Renderer: engine-to-Vulkan backend") or (l.startswith("Frame stats:") and "new engine" in l)
                     for l in game.seen)
    if new_engine != (env["TLG_VKB"] == "1"):
        return f"wrong renderer: TLG_VKB={env['TLG_VKB']} but the new engine {'ran' if new_engine else 'did not run'}"
    game.wait(1)
    why = win_front(game) if WIN else ""
    if why:
        return "picture failed: " + why
    send(WARP.replace("@STAGE@", stage).replace("@SCENE@", scene))
    if not game.wait(20, lambda ls: any("Lua: shot retarget" in l or "Lua: shot warp error" in l for l in ls)):
        return "no continue"
    seen = next(i for i, l in enumerate(game.seen) if "Lua: shot retarget" in l or "shot warp error" in l)
    if "error" in game.seen[seen]:
        return game.seen[seen]

    def loaded(ls):
        new = ls[seen:]
        i = next((j for j, l in enumerate(new) if "blocking overlay started" in l), None)
        return i is not None and any("blocking overlay ended" in l for l in new[i:])
    if not game.wait(LOAD_S, loaded):
        return "no load" if game.ended() is None else "ended during load"
    clock = None
    if GAME_CLOCK:
        mark = len(game.lines())
        send(CLOCK_START)
        game.wait(5, lambda ls: any("Lua: shot clock start" in l for l in ls[mark:]))
        clock = time.monotonic() if game.find("Lua: shot clock start", mark) else None
    game.wait(WAIT_S)
    if PATTERN:
        why = play_pattern(game, send, env["TLG_PAD_FILE"])
        if why:
            return why
    if PLAY_S > 0 and not PATTERN:
        print(f"  playing {PLAY_S:.0f} s before the photo (SHOT_PLAY_S)", flush=True)
        game.wait(PLAY_S)
        if game.ended() is not None:  # (Windows: game.proc is the launcher, which may end early)
            return "ended while playing"
    cam = cam_arg or (open(cam_file).read().split() if os.path.exists(cam_file) else None)
    if not cam:
        mark = len(game.lines())
        send(CAM)
        game.wait(5, lambda ls: any("Lua: shot cam" in l for l in ls[mark:]))
        m = re.search(r"shot cam (-?[\d.]+) (-?[\d.]+) (-?[\d.]+) (-?[\d.]+) (-?[\d.]+)", game.find("Lua: shot cam", mark))
        if not m:
            return "no camera position: " + game.find("Lua: shot cam", mark)
        cam = list(m.groups())
        with open(cam_file, "w") as f:
            f.write(" ".join(cam) + "\n")
        print(f"  camera taken from the game in this take: {' '.join(cam)}", flush=True)
    if GAME_CLOCK:
        report_clock(game, send, clock)
    lua = PHOTO.replace("@TRICO@", SHOW if TRICO == "show" else HIDE + (AWAY if TRICO == "away" else ""))
    settle = (EXPOSURE_S > 0 or EXPOSURE_STEADY) and "freeze" not in LEAVEOUT
    for k, v in STEPS.items():
        if k == "freeze" and settle:
            v = ("  L('shot freeze later: normal speed until the exposure is steady (SHOT_EXPOSURE_S=steady)')" if EXPOSURE_STEADY else
                 f"  L('shot freeze later: {EXPOSURE_S:g} s at normal speed first, the exposure settles (SHOT_EXPOSURE_S)')")
        lua = lua.replace("@" + k.upper() + "@", f"  L('shot step {k} left out (SHOT_LEAVEOUT)')" if k in LEAVEOUT else v)
    for k, v in zip(("PX", "PY", "PZ", "PITCH", "YAW"), cam):
        lua = lua.replace(f"@{k}@", v)
    mark = len(game.lines())
    send(lua)
    game.wait(5, lambda ls: any("Lua: shot photo" in l for l in ls[mark:]))
    for text in ("Lua: shot trico hide", "Lua: shot photo"):
        print("  " + (game.find(text, mark)[5:] or f"no '{text}' line"), flush=True)
    if game.ended() is not None:
        return "crash during photo (before the picture)"
    if "photo on" not in game.find("Lua: shot photo", mark):
        return "photo setup failed"
    if settle and EXPOSURE_STEADY:
        mark = len(game.lines())
        send(STEADY)
        if game.wait(EXPOSURE_MAX_S, lambda ls: any("Lua: shot exposure steady" in l or "Lua: shot exposure unknown" in l
                                                     for l in ls[mark:])):
            print("  " + (game.find("Lua: shot exposure steady", mark) or game.find("Lua: shot exposure unknown", mark))[5:],
                  flush=True)
        elif game.ended() is None:
            print(f"  exposure not steady within {EXPOSURE_MAX_S:g} s (SHOT_EXPOSURE_MAX_S): picture taken anyway", flush=True)
    elif settle:
        game.wait(EXPOSURE_S)
    if settle:
        if game.ended() is not None:
            return "crash during photo (before the picture)"
        mark = len(game.lines())
        send(FREEZE)
        game.wait(5, lambda ls: any("Lua: shot freeze" in l for l in ls[mark:]))
        line = game.find("Lua: shot freeze", mark)
        print("  " + (line[5:] or "no 'Lua: shot freeze' line"), flush=True)
        if not line.startswith("Lua: shot freeze true"):
            return "photo setup failed (freeze)"
    game.wait(SETTLE_S)
    if game.ended() is not None:  # issue 20: the fault after the photo setup, within the settle wait
        return "crash during photo (before the picture)"
    state(game, send)
    png = os.path.join(out, tag + ".png")
    size = picture(png)
    counters(env, out, tag)
    if size.startswith(("no", "import")):
        return "picture failed: " + size
    # a blank picture (black screen) can never be compared: the take fails and the picture is set aside
    why = compare.blank(compare.rgb(png)[2])
    if not why and "the camera sees nothing" in game.find("Lua: shot exposure steady"):
        why = "the camera sees nothing at the photo (luminance 0, SHOT_EXPOSURE_S=steady)"
    if why:
        os.replace(png, os.path.join(out, tag + ".blank.png"))
        return f"picture failed: {why} (kept as {tag}.blank.png)"
    for b in range(2, BURST + 1):  # SHOT_BURST: more pictures of the same still state
        game.wait(BURST_GAP_S)
        if game.ended() is not None:
            return f"crash during the burst (before picture {b})"
        png_b = os.path.join(out, f"{tag}_b{b:02d}.png")
        size_b = picture(png_b)
        if size_b.startswith(("no", "import")):
            return f"picture {b} of the burst failed: {size_b}"
        why = compare.blank(compare.rgb(png_b)[2])
        if why:  # as the first picture: a blank one is set aside, never compared
            os.replace(png_b, png_b[:-4] + ".blank.png")
            return f"picture {b} of the burst failed: {why} (kept as {os.path.basename(png_b)[:-4]}.blank.png)"
    faults = sum(1 for l in game.lines() if "Fault: exception" in l)
    return f"ok {size}, faults {faults}" + (f", burst {BURST}" if BURST > 1 else "")


def state(game, send):
    """Logs and prints the game's state just before a picture (STATE): paused, speed, camera, Trico, boy."""
    mark = len(game.lines())
    send(STATE)
    game.wait(5, lambda ls: any("Lua: shot state at picture" in l for l in ls[mark:]))
    print("  " + (game.find("Lua: shot state at picture", mark)[5:] or "no 'shot state at picture' line"), flush=True)


def report_clock(game, send, start):
    """Reads the game clock tick (CLOCK_START) just before the photo steps and says it in the take's output.
    Wall seconds are measured here, from the "clock start" line to the "clock read" line (both seen in the game log)."""
    mark = len(game.lines())
    send(CLOCK_READ)
    game.wait(5, lambda ls: any("Lua: shot clock read" in l for l in ls[mark:]))
    end = time.monotonic()
    line = game.find("Lua: shot clock read", mark)
    m = re.search(r"frames=(\d+) dt=([\d.]+) edt=([\d.]+)", line)
    if not m or start is None:
        print("  shot game clock: not read (" + (line[5:] or "no 'shot clock read' line") + ")", flush=True)
        return
    wall = end - start
    print(f"  shot game clock {float(m[2]):.2f} s over {wall:.2f} wall s (frames {m[1]}, "
          f"step sum edt {float(m[3]):.2f} s; ratio {float(m[2]) / wall:.3f} game s per wall s)", flush=True)


def play_pattern(game, send, pad_file):
    """SHOT_PAD_PATTERN: writes each step's tokens to the game's pad file at its time (the game reads the file when
    it changes, every 20 ms). The game log gets "Lua: shot pad pattern start" first and "... end" after, so a
    counter can be read from a fixed moment after the load; the game's own "Runtime: pad file:" lines show each
    step it took. Then the rest of SHOT_PLAY_S, if that is longer."""
    def put(tokens):
        with open(pad_file + ".new", "w", newline="\n") as f:
            f.write(tokens + "\n")
        os.replace(pad_file + ".new", pad_file)
    print(f"  pad pattern {os.path.basename(PAD_PATTERN)}: {len(PATTERN)} steps, {PATTERN[-1][0]:.0f} s", flush=True)
    mark = len(game.lines())
    send(HEAD + "L('shot pad pattern start')\n")
    game.wait(5, lambda ls: any("Lua: shot pad pattern start" in l for l in ls[mark:]))
    start = time.monotonic()
    try:
        for t, tokens in PATTERN:
            if not game.wait(start + t - time.monotonic()) and game.ended() is not None:
                return "ended while playing"
            put(tokens)
    finally:
        put("")
    mark = len(game.lines())
    send(HEAD + "L('shot pad pattern end')\n")
    game.wait(5, lambda ls: any("Lua: shot pad pattern end" in l for l in ls[mark:]))  # read before the next send
    game.wait(max(0.0, PLAY_S - PATTERN[-1][0]))
    return "ended while playing" if game.ended() is not None else None


def counters(env, out, tag):
    """With TLG_DEBUG_SERVER_PORT set (NAME=VALUE), the game's counters at the moment of the picture are kept as
    TAG.stats.json and TAG.native.json (the debug server's /stats and /native). A failed read is said, not hidden."""
    port = env.get("TLG_DEBUG_SERVER_PORT", "0")
    if not port.isdigit() or int(port) <= 0:  # the game starts its server only for a port above 0
        return
    for name in ("stats", "native"):
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/{name}", timeout=5) as r:
                data = r.read()
            with open(os.path.join(out, f"{tag}.{name}.json"), "wb") as f:
                f.write(data)
        except (OSError, ValueError, http.client.HTTPException) as e:
            print(f"  counters: /{name} not read: {e}", flush=True)


def main():
    args = [a for a in sys.argv[1:]]
    cam_arg = None
    if "--cam" in args:
        i = args.index("--cam")
        cam_arg = args[i + 1].split()
        del args[i:i + 2]
    if len(args) < 5 or args[3] not in ("0", "1"):
        sys.exit(__doc__)
    root, stage, scene, vkb, takes = args[0], args[1], args[2], args[3], int(args[4])
    if any(x not in STEPS for x in LEAVEOUT):
        sys.exit(f"SHOT_LEAVEOUT={LEAVEOUT}: use a list of {', '.join(STEPS)}")
    if FREEZE_STEP is None:
        sys.exit(f"SHOT_FREEZE={FREEZE_MODE}: use pause (the default) or speed")
    if TRICO not in ("hide", "show", "away"):
        sys.exit(f"SHOT_TRICO={TRICO}: use hide (the default), show or away")
    env = freeze_env(dict(e.split("=", 1) for e in args[5:]))
    env["TLG_VKB"] = vkb
    if PATTERN:
        if "TLG_PAD_FILE" in env:
            sys.exit("SHOT_PAD_PATTERN writes the pad file itself: leave out TLG_PAD_FILE")
        env["TLG_PAD_FILE"] = os.path.abspath(os.path.join(root, f"{stage}__{scene}", "pad.txt"))
    if "TLG_USER_DIR" in env:
        sys.exit("set TLG_USER_DIR in the shell, not as NAME=VALUE (the script backs up the save in it)")
    if not gone():
        sys.exit("the game is running")
    out = os.path.join(root, f"{stage}__{scene}")
    os.makedirs(out, exist_ok=True)
    save = os.path.join(USER, "savedata", "1", "CUSA03745.memory")
    backup = os.path.join(root, "save_backup")
    if os.path.exists(backup):
        sys.exit(f"{backup} is left from a run that did not finish: put it back by hand, then delete it")
    if FREEZE_GAME_ENV:
        print(f"  freeze: game speed 0.001, TLG_GAME_STEP={env.get('TLG_GAME_STEP')} (game: the world stands still)", flush=True)
    guard = MemoryGuard()
    screen = Screen()
    if os.path.exists(save):
        shutil.copytree(save, backup)
    failed = 0
    try:
        n = 0
        for _ in range(takes):
            n += 1
            while any(os.path.exists(os.path.join(out, f"vkb{vkb}_take{n}.{e}")) for e in ("png", "blank.png", "log")):  # never overwrite
                n += 1
            tag = f"vkb{vkb}_take{n}"
            shutil.rmtree(save, ignore_errors=True)
            shutil.copytree(START, save)
            t = time.monotonic()
            status = take(guard, out, tag, stage, scene, env, os.path.join(out, "camera.txt"), cam_arg)
            print(f"{tag}: {status}  ({time.monotonic() - t:.0f} s)", flush=True)
            failed += not status.startswith("ok ")
            if guard.fired:
                print(f"remaining takes not started: {guard.fired}", flush=True)
                break
    finally:
        screen.close()
        shutil.rmtree(save, ignore_errors=True)
        if os.path.exists(backup):
            shutil.copytree(backup, save)
            shutil.rmtree(backup)
            print("save restored", flush=True)
        else:
            print("no save before the run: start save removed", flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
