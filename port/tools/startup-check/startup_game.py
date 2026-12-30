"""One start of the game for startup_check.py (Windows): the lock, a private settings and save folder, the start through
the launcher's own tlg_run.py, the way into a scene, live changes, the picture, the sound meter and the clean quit.

The scene is entered the way port/tools/scene-check does it: its Lua (WARP_LUA, JUMP, STAT) is read out of
scene_check.py, not copied. The window is found, brought to the front and photographed by the functions of
port/tools/vkb-sweep/shot.py, read out of that file the same way."""
import ast
import ctypes
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.request
from ctypes import wintypes
from pathlib import Path

HERE = Path(__file__).resolve().parent
PORT = HERE.parent.parent
OUT = PORT / 'out'
PROBE = OUT / 'tlg-probe.exe'
SCENE_CHECK = PORT / 'tools' / 'scene-check'
DEBUG_PORT = 7787                    # our own, so a game started by someone else on 7777 is never asked by mistake
STALE_LOCK_S = 30 * 60
TITLE_S = 400                        # window and title screen, as in shot.py
SAVE_NAME = 'CUSA03745.memory'

LANDED_S = 10                        # the game writes the scene's name a few log lines after the load has ended


def warp_lua():
    """HEAD, WARP_LUA, JUMP and STAT of scene_check.py (importing it would start its command line)."""
    names, found = ('HEAD', 'WARP_LUA', 'JUMP', 'STAT'), {}
    for node in ast.parse((SCENE_CHECK / 'scene_check.py').read_text(encoding='utf-8')).body:
        if isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name) and node.targets[0].id in names:
            code = compile(ast.Expression(node.value), 'scene_check.py', 'eval')
            found[node.targets[0].id] = eval(code, {'__builtins__': {}}, dict(found))  # noqa: S307 (text constants only)
    missing = [n for n in names if n not in found]
    if missing:
        raise RuntimeError(f'scene_check.py no longer defines {", ".join(missing)}')
    return found


def shot_windows(pids):
    """win_window, win_front, win_picture and the win_ functions they use, out of shot.py, for the processes `pids()` gives
    (importing shot.py needs an install folder). Theirs is the way that has worked on this PC, so there is no second one here."""
    source = (PORT / 'tools' / 'vkb-sweep' / 'shot.py').read_text(encoding='utf-8')
    names = ('win_window', 'win_front', 'win_picture')
    found = [node for node in ast.parse(source).body if isinstance(node, ast.FunctionDef) and node.name.startswith('win_') and node.name != 'win_pids']
    space = {'os': os, 'time': time, 'TITLE_S': TITLE_S, 'win_pids': pids}
    exec(compile(ast.Module(found, []), 'shot.py', 'exec'), space)  # noqa: S102 (our own file)
    missing = [n for n in names if n not in space]
    if missing:
        raise RuntimeError(f'shot.py no longer defines {", ".join(missing)}')
    return space


def native_size():
    """The one size tests on this PC run at: SIZE of port/tools/vkb-sweep/gate.py (with its GATE_SIZE), which is also what shot.py's
    pictures are taken at. Read out of that file, so there is no second rule here."""
    for node in ast.parse((PORT / 'tools' / 'vkb-sweep' / 'gate.py').read_text(encoding='utf-8')).body:
        if isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name) and node.targets[0].id == 'SIZE':
            size = eval(compile(ast.Expression(node.value), 'gate.py', 'eval'), {'os': os})  # noqa: S307 (our own file)
            if re.fullmatch(r'\d+x\d+', size):
                return size
    raise RuntimeError('gate.py no longer defines SIZE')


def newer_sources():
    """Engine sources changed after the program was built: newer_sources() of the picture gate, read out of gate.py."""
    source = (PORT / 'tools' / 'vkb-sweep' / 'gate.py').read_text(encoding='utf-8')
    found = [node for node in ast.parse(source).body if isinstance(node, ast.FunctionDef) and node.name == 'newer_sources']
    space = {'os': os, 'PORT': str(PORT), 'BUILT': str(PROBE)}
    exec(compile(ast.Module(found, []), 'gate.py', 'exec'), space)  # noqa: S102 (our own file)
    return space['newer_sources']()


def scene_point(stage, area):
    """The point's scene name from scene-check/scenes.json."""
    for p in json.loads((SCENE_CHECK / 'scenes.json').read_text(encoding='utf-8')):
        if (p['stage'], p['area']) == (stage, area):
            return p['scene']
    raise KeyError(f'{stage}:{area} is not in scenes.json')


# --- processes and the lock ---------------------------------------------------------------------------------------

class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('th32ProcessID', wintypes.DWORD),
                ('th32DefaultHeapID', ctypes.c_size_t), ('th32ModuleID', wintypes.DWORD), ('cntThreads', wintypes.DWORD),
                ('th32ParentProcessID', wintypes.DWORD), ('pcPriClassBase', wintypes.LONG), ('dwFlags', wintypes.DWORD),
                ('szExeFile', wintypes.WCHAR * 260)]


def processes():
    """[(pid, parent pid, file name)] of every process."""
    k = ctypes.windll.kernel32
    k.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    for f in (k.Process32FirstW, k.Process32NextW):
        f.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
    k.CloseHandle.argtypes = [wintypes.HANDLE]
    snap = k.CreateToolhelp32Snapshot(2, 0)
    entry, found = PROCESSENTRY32W(dwSize=ctypes.sizeof(PROCESSENTRY32W)), []
    more = k.Process32FirstW(snap, ctypes.byref(entry))
    while more:
        found.append((entry.th32ProcessID, entry.th32ParentProcessID, entry.szExeFile))
        more = k.Process32NextW(snap, ctypes.byref(entry))
    k.CloseHandle(snap)
    return found


def family(root, table):
    """The process ids under `root` in a processes() table, root included. The python of a virtual environment is a stub that
    starts the real one, so the game is not always the direct child of what we started."""
    found, more = {root}, True
    while more:
        new = {pid for pid, parent, _ in table if parent in found} - found
        found |= new
        more = bool(new)
    return found


def process_path(pid):
    k = ctypes.windll.kernel32
    k.OpenProcess.restype = wintypes.HANDLE
    k.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.c_void_p]
    k.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = k.OpenProcess(0x1000, False, pid)   # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return None
    size = wintypes.DWORD(1024)
    text = ctypes.create_unicode_buffer(size.value)
    ok = k.QueryFullProcessImageNameW(handle, 0, text, ctypes.byref(size))
    k.CloseHandle(handle)
    return text.value if ok else None


def game_pids():
    return [pid for pid, _, name in processes() if name.lower() == 'tlg-probe.exe']


class Job:
    """A Windows job: everything the launcher starts belongs to it, so all of it can be ended, whenever it was started. Windows
    also ends it when this script itself is killed."""

    def __init__(self):
        self.k = ctypes.WinDLL('kernel32')
        self.k.CreateJobObjectW.restype = wintypes.HANDLE
        for name, args in (('SetInformationJobObject', [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]),
                           ('QueryInformationJobObject', [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p]),
                           ('AssignProcessToJobObject', [wintypes.HANDLE, wintypes.HANDLE]), ('TerminateJobObject', [wintypes.HANDLE, wintypes.UINT]),
                           ('CloseHandle', [wintypes.HANDLE])):
            getattr(self.k, name).argtypes = args
        self.handle = self.k.CreateJobObjectW(None, None)
        limits = (ctypes.c_ubyte * 144)()          # JOBOBJECT_EXTENDED_LIMIT_INFORMATION, all zero but LimitFlags
        wintypes.DWORD.from_buffer(limits, 16).value = 0x2000                  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not self.k.SetInformationJobObject(self.handle, 9, limits, len(limits)):
            raise OSError('no Windows job for the game')

    def start(self, command, **how):
        """Popen, held until it is in the job."""
        started = subprocess.Popen(command, creationflags=0x08000000 | 0x4, **how)     # CREATE_NO_WINDOW, CREATE_SUSPENDED
        handle = wintypes.HANDLE(int(started._handle))
        if not self.k.AssignProcessToJobObject(self.handle, handle):
            started.kill()
            raise OSError('the launcher could not be put in the job')
        ctypes.windll.ntdll.NtResumeProcess(handle)
        return started

    def running(self):
        counts = (wintypes.DWORD * 12)()           # JOBOBJECT_BASIC_ACCOUNTING_INFORMATION; ActiveProcesses is the 11th number
        self.k.QueryInformationJobObject(self.handle, 1, counts, ctypes.sizeof(counts), None)
        return counts[10]

    def end(self):
        self.k.TerminateJobObject(self.handle, 1)

    def drop(self):
        self.k.CloseHandle(self.handle)


class StillRunning(RuntimeError):
    """Our game could not be ended. The lock stays, so nobody starts a second game beside it."""


class GameLock:
    """The one-game-at-a-time lock of this PC: a folder made with mkdir (atomic), the holder's name inside."""

    def __init__(self, path, name, wait_s=3600, say=print):
        self.path, self.name, self.wait_s, self.say, self.held = Path(path), name, wait_s, say, False

    def _take_over_stale(self):
        try:
            age = time.time() - self.path.stat().st_mtime
        except OSError:
            return
        if age < STALE_LOCK_S or game_pids():
            return
        moved = self.path.with_name(f'{self.path.name}.stale-{os.getpid()}')
        try:
            os.rename(self.path, moved)      # only one of two waiting runners can do this
        except OSError:
            return
        self.say(f'lock: {self.path} was {age / 60:.0f} min old and no game ran: taken over')
        shutil.rmtree(moved, ignore_errors=True)

    def __enter__(self):
        end, told = time.monotonic() + self.wait_s, None
        while True:
            try:
                self.path.mkdir()
            except FileExistsError:
                state = 'held'
                self._take_over_stale()
            else:
                self.held = True
                (self.path / 'owner.txt').write_text(f'{self.name}\npid {os.getpid()}\n{time.strftime("%H:%M:%S")}\n')
                if not game_pids():
                    return self
                state = 'free, but a game runs that did not take it'
                self.release()
            if time.monotonic() > end:
                raise TimeoutError(f'{self.path}: {state} for {self.wait_s} s')
            if state != told:
                told = state
                self.say(f'lock: {state}, waiting')
            time.sleep(2)

    def release(self):
        if self.held:
            shutil.rmtree(self.path, ignore_errors=True)
            self.held = False

    def __exit__(self, kind, *_):
        if kind and issubclass(kind, StillRunning):
            self.say(f'lock: {self.path} stays, our game still runs')
        else:
            self.release()


# --- the private settings and saves -------------------------------------------------------------------------------

BASE_INI = {'aa_row': '1', 'upscaler': 'dlss', 'dlaa': '1', 'preset': '0', 'hdr': '0', 'frame_generation': '0', 'fps_limit': '0',
            'shadow_scale': '1', 'texture_pack': 'off', 'button_icons': 'playstation', 'shader_prebuild': '0'}
# always on top of a line's own values: a run is never heard
MUTE_INI = {'audio_mute': '1'}
BASE_SETTINGS = {'display_mode': 'Fullscreen', 'resolution': native_size(), 'frame_rate': '60', 'skip_logos': True,
                 'show_fps': False, 'debug_logging': False, 'debug_flags': {}, 'auto_continue': False, 'update_check': False,
                 'close_on_play': False, 'reopen_launcher': False, 'classic_notice_shown': True}
FROM_OWNER = ('game_dir', 'system_lib_dir', 'texpack_dir', 'game_language', 'native_audio', 'gpu_id', 'frame_rate_2026_11',
              'native_audio_2026_12')


def ini_text(values):
    return ''.join(f'{k}={v}\n' for k, v in values.items())


def read_ini(path):
    values = {}
    for line in Path(path).read_text(encoding='utf-8', errors='replace').splitlines():
        if '=' in line and not line.lstrip().startswith('#'):
            key, value = line.split('=', 1)
            values[key.strip()] = value.strip()
    return values


def owner_settings():
    """The few machine paths a start needs, READ from the player's launcher settings (never written)."""
    path = Path(os.environ['APPDATA']) / 'tlg-launcher' / 'settings.json'
    saved = json.loads(path.read_text(encoding='utf-8'))
    return {k: saved[k] for k in FROM_OWNER if k in saved}


def write_private(data, config, owner, settings, ini):
    """A fresh tlg.ini, launcher settings and start save. `data` keeps its caches between runs."""
    data.mkdir(parents=True, exist_ok=True)
    (config / 'tlg-launcher').mkdir(parents=True, exist_ok=True)
    (config / 'tlg-launcher' / 'settings.json').write_text(
        json.dumps({**owner, **BASE_SETTINGS, **settings}, indent=2), encoding='utf-8')
    with open(data / 'tlg.ini', 'w', encoding='utf-8', newline='\n') as f:
        f.write(ini_text({**ini, **MUTE_INI}))
    shutil.rmtree(data / 'savedata', ignore_errors=True)
    shutil.copytree(SCENE_CHECK / 'start.save', data / 'savedata' / '1' / SAVE_NAME)


# --- the sound meter of Windows -----------------------------------------------------------------------------------

class GUID(ctypes.Structure):
    _fields_ = [('a', wintypes.DWORD), ('b', wintypes.WORD), ('c', wintypes.WORD), ('d', ctypes.c_ubyte * 8)]

    def __init__(self, text):
        super().__init__()
        ctypes.oledll.ole32.CLSIDFromString(ctypes.c_wchar_p('{' + text + '}'), ctypes.byref(self))


def _call(this, index, *args):
    """Method `index` of a COM object's table; args are (type, value) pairs. Returns the HRESULT."""
    table = ctypes.cast(ctypes.cast(this, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
    proto = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, *(t for t, _ in args))
    return proto(table[index])(this, *(v for _, v in args))


def sound_peak(pid):
    """What Windows plays right now for the process (0..1) over every output device, or None when it has no sound session.
    It is measured after the game: a muted game that still mixes its sound shows 0.0 here."""
    ref, out = ctypes.POINTER(GUID), ctypes.POINTER(ctypes.c_void_p)
    ole = ctypes.windll.ole32
    ole.CoInitializeEx(None, 0)
    made, peak = [], None

    def get(this, index, *args):
        p = ctypes.c_void_p()
        if _call(this, index, *args, (out, ctypes.byref(p))) != 0 or not p.value:
            return None
        made.append(p)
        return p

    def query(this, iid):
        return get(this, 0, (ref, ctypes.byref(GUID(iid))))
    try:
        enum = ctypes.c_void_p()
        if ole.CoCreateInstance(ctypes.byref(GUID('BCDE0395-E52F-467C-8E3D-C4579291692E')), None, 1,
                                ctypes.byref(GUID('A95664D2-9614-4F35-A746-DE8DB63617E6')), ctypes.byref(enum)) != 0:
            return None
        made.append(enum)
        devices = get(enum, 3, (ctypes.c_int, 0), (wintypes.DWORD, 1))          # EnumAudioEndpoints(render, active)
        if devices is None:
            return None
        count = ctypes.c_uint()
        _call(devices, 3, (ctypes.POINTER(ctypes.c_uint), ctypes.byref(count)))
        for i in range(count.value):
            device = get(devices, 4, (ctypes.c_uint, i))
            manager = device and get(device, 3, (ref, ctypes.byref(GUID('77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F'))),
                                     (wintypes.DWORD, 1), (ctypes.c_void_p, None))   # Activate(IAudioSessionManager2)
            sessions = manager and get(manager, 5)                              # GetSessionEnumerator
            if not sessions:
                continue
            number = ctypes.c_int()
            _call(sessions, 3, (ctypes.POINTER(ctypes.c_int), ctypes.byref(number)))
            for j in range(number.value):
                control = get(sessions, 4, (ctypes.c_int, j))
                control2 = control and query(control, 'BFB7FF88-7239-4FC9-8FA2-07C950BE9C6D')
                owner = wintypes.DWORD()
                if not control2 or _call(control2, 14, (ctypes.POINTER(wintypes.DWORD), ctypes.byref(owner))) < 0 or owner.value != pid:
                    continue
                meter = query(control, 'C02216F6-8C67-4B5B-9D00-D008E73E0064')
                value = ctypes.c_float()
                if meter and _call(meter, 3, (ctypes.POINTER(ctypes.c_float), ctypes.byref(value))) == 0:
                    peak = max(peak or 0.0, value.value)
        return peak
    finally:
        for p in reversed(made):
            _call(p, 2)
        ole.CoUninitialize()


# --- the game -----------------------------------------------------------------------------------------------------

def own_scene(line):
    """'<stage> <scene>' when the line names a stage scene of the game, helpers left out (the rule of scene_check.py), else None."""
    name = line[len('Lua: mission '):] if line.startswith('Lua: mission ') and '_Worker' not in line else ''
    return name if ' ' in name and not name.startswith('_') and not name.split(' ', 1)[1].startswith('sub_') else None


class Game:
    """One start. The log lines carry the time we first saw them. Use it with `with`: however the block ends, the game
    is closed at its end (or StillRunning is raised)."""
    COMMAND = (sys.executable, str(PORT / 'launcher' / 'tlg_run.py'))
    PROGRAM = PROBE

    def __init__(self, folder, data, config, env):
        self.folder, self.data = folder, data
        self.lua, self.reload_file = folder / 'exec.lua', folder / 'reload'
        self.lua.write_text('-- start\n')
        full = {k: v for k, v in os.environ.items() if not k.startswith('TLG_') and k != 'RECOMPLAUNCHER'}
        full.update(APPDATA=str(config), TLG_USER_DIR=str(data), TLG_SKIP_LOGOS='1', TLG_LAUNCHER_NOTICE='0',
                    TLG_GPU_LOG='info', TLG_FRAME_STATS='1', TLG_FRAME_STATS_MS='1000', TLG_DARK_FRAMES='1', TLG_AUDIO_STATS='1',
                    TLG_LUA_EXEC=str(self.lua), TLG_SETTINGS_RELOAD=str(self.reload_file), TLG_DEBUG_SERVER_PORT=str(DEBUG_PORT),
                    PYTHONIOENCODING='utf-8')
        full.setdefault('MSYS2_ROOT', r'C:\msys64')
        full.update(env)
        self.env = {k: v for k, v in full.items() if k.startswith('TLG_') or k == 'APPDATA'}
        self.shot, self.job = shot_windows(self.pids), Job()
        ctypes.windll.user32.SetProcessDPIAware()
        self.started = time.monotonic()
        self.log, self.seen, self.pid, self.partial, self.offset = None, [], None, b'', 0
        self.launcher_out = folder / 'launcher.txt'
        with open(self.launcher_out, 'wb') as out:
            self.launcher = self.job.start(self.COMMAND, cwd=str(PORT), env=full, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def find(self):
        """Our game's process: this worktree's program, started under our launcher. The launcher first runs the same program for a
        moment (--cpu-features), so, as in shot.py, the processes are looked up again whenever the known one is gone. After the
        game's end the last one stays known."""
        if self.pid is None or not self.is_program(self.pid):
            table = processes()
            ours = family(self.launcher.pid, table)
            for pid, _, name in table:
                if pid in ours and name.lower() == self.PROGRAM.name.lower() and self.is_program(pid):
                    self.pid, self.exe = pid, process_path(pid) or str(self.PROGRAM)
        return self.pid

    def is_program(self, pid):
        return (process_path(pid) or '').lower() == str(self.PROGRAM).lower()

    def pids(self):
        return {self.pid} if self.find() and self.is_program(self.pid) else set()

    def poll(self):
        """Reads new log lines; finds the log (named by the launcher's own output) and our game's process."""
        self.find()
        if self.log is None:
            m = re.search(r'\(log: (.+?)\)', self.launcher_out.read_text(encoding='utf-8', errors='replace'))
            if not m:
                return self.seen
            self.log = Path(m[1])
        if not self.log.exists():
            return self.seen
        with open(self.log, 'rb') as f:
            f.seek(self.offset)
            data = f.read()
        self.offset += len(data)
        *full, self.partial = (self.partial + data).split(b'\n')
        now = time.monotonic() - self.started
        self.seen += [(now, line.decode('utf-8', 'replace').rstrip('\r')) for line in full]
        return self.seen

    @property
    def lines(self):
        return [line for _, line in self.seen]

    def ended(self):
        return self.launcher.poll()

    def alive(self):
        return self.ended() is None

    def wait(self, seconds, until=None, start=0):
        """Until a line from index `start` on makes until(line) true (returns its index), the time is up or the game is gone (None)."""
        end, at = time.monotonic() + seconds, start
        while True:
            running = self.alive()
            self.poll()
            if until:
                for i in range(at, len(self.seen)):
                    if until(self.seen[i][1]):
                        return i
                at = len(self.seen)
            if not running or time.monotonic() >= end:
                return None
            time.sleep(0.2)

    def front(self):
        """'' once our window is the foreground window, else why not. Asked before everything sent to the game and before each
        picture: someone may use the PC, and a window behind others takes no input and gives no picture."""
        u, owner = ctypes.windll.user32, wintypes.DWORD()
        u.GetForegroundWindow.restype = wintypes.HWND
        u.GetWindowThreadProcessId(wintypes.HWND(u.GetForegroundWindow()), ctypes.byref(owner))
        if owner.value in self.pids():
            return ''
        if self.shot['win_window']():       # an Alt tap lets a background program bring a window to the front
            u.keybd_event(0x12, 0, 0, 0)
            u.keybd_event(0x12, 0, 2, 0)
        return self.shot['win_front'](self)

    def picture(self, path):
        """Saves the game window's area and nothing else, as a small .jpg; (size text, mean brightness) or (reason, None)."""
        from PIL import Image, ImageStat
        if why := self.front():
            return why, None
        full = path.with_suffix('.png')
        said = self.shot['win_picture'](str(full))
        if not full.exists():
            return said, None
        with Image.open(full) as picture:
            small = picture.convert('RGB')
        full.unlink()
        mean = round(ImageStat.Stat(small.convert('L')).mean[0], 1)
        small.thumbnail((1920, 1920))
        small.save(path, quality=88)
        return said, mean

    def run_lua(self, text):
        new = self.lua.with_suffix('.new')
        new.write_text(f'{text}\n-- {time.time()}\n', encoding='utf-8', newline='\n')
        for _ in range(20):
            try:
                os.replace(new, self.lua)
                return
            except PermissionError:      # the game reads it this moment
                time.sleep(0.05)
        os.replace(new, self.lua)

    def change_ini(self, values):
        """A live settings change: tlg.ini as the menu would save it, then the reload trigger."""
        path = self.data / 'tlg.ini'
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(ini_text({**read_ini(path), **values, **MUTE_INI}))
        self.reload_file.write_text(str(time.time()))

    def native(self, page='native'):
        """The backend's counters, one page of its debug server; {} when it does not answer."""
        try:
            with urllib.request.urlopen(f'http://127.0.0.1:{DEBUG_PORT}/{page}', timeout=10) as r:
                return json.loads(r.read().decode('utf-8', 'replace'))
        except (OSError, ValueError):
            return {}

    def counters(self):
        """The two pages shot.py reads too, and the one with the shadow map's size."""
        return {page: self.native(page) for page in ('stats', 'native', 'zpassgen')}

    def enter(self, stage, area, title_s, load_s, jump=False):
        """Title, CONTINUE sent to the point, load; or a jump in the running game. Returns (index of the first line after the load, None) or
        (None, why not)."""
        lua, scene = warp_lua(), scene_point(stage, area)
        if why := self.front():      # stop here, not after the waits for the title and the load
            return None, why if self.alive() else 'the game ended before it had a window'
        if jump:
            seen = len(self.poll())
            self.run_lua(lua['JUMP'].replace('STAGE', stage).replace('SCENE', scene))
        else:
            if self.wait(title_s, lambda l: 'opA_010 titleScreen' in l or 'Exit row: shown in the start menu' in l) is None:
                return None, f'no title screen in {title_s} s' if self.alive() else 'the game ended before the title screen'
            self.wait(1)
            if why := self.front():
                return None, why
            self.run_lua(lua['WARP_LUA'].replace('STAGE', stage).replace('SCENE', scene))
            seen = self.wait(20, lambda l: 'Lua: warp retarget' in l or 'Lua: warp error' in l)
            if seen is None or 'warp error' in self.seen[seen][1]:
                return None, 'the main menu did not take CONTINUE' if seen is None else self.seen[seen][1]
        begun = self.wait(load_s, lambda l: 'blocking overlay started' in l or 'Lua: warp error' in l, seen)
        ended = None if begun is None or 'warp error' in self.seen[begun][1] else self.wait(load_s, lambda l: 'blocking overlay ended' in l, begun)
        if ended is None:
            return None, f'{stage} {scene} did not load in {load_s} s' if self.alive() else 'the game ended while loading'
        at = self.wait(LANDED_S, own_scene, seen)
        landed = None if at is None else own_scene(self.seen[at][1])
        if landed != f'{stage} {scene}':
            return None, f'landed in {landed}, asked for {stage} {scene}'
        return ended, None

    def quit(self, seconds=40):
        """Closes our own window once, as a click on its cross does; the game saves and ends by itself. Returns the exit code, or
        None when it did not end: close() then ends it."""
        hwnd = self.shot['win_window']() if self.alive() else None
        if hwnd:
            ctypes.windll.user32.PostMessageW(wintypes.HWND(hwnd), 0x0010, 0, 0)   # WM_CLOSE
            self.wait(seconds)
        return self.ended()

    def close(self):
        """Nothing we started runs after this. The game goes first, by its process id checked against its path, so that the
        launcher still writes the rest of the log; then whatever is left of the job."""
        for pid in self.pids():
            subprocess.run(['taskkill', '/F', '/PID', str(pid)], capture_output=True)
        try:
            self.launcher.wait(10 if self.pid else 0)
        except subprocess.TimeoutExpired:
            pass
        end = time.monotonic() + 30
        while self.job.running():
            if time.monotonic() > end:
                raise StillRunning(f'{self.PROGRAM.name} (process {self.pid}) does not end')
            self.job.end()
            time.sleep(0.2)
        self.launcher.wait()
        self.job.drop()
