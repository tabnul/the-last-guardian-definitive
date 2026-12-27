#!/usr/bin/env python3
"""Picture gate: does Arico still draw the same picture after a code change? No AI inside, no Classic renderer needed.

Usage: gate.py install
         packs the build in this worktree's port/out (packaging/windows/package.sh) and puts it in the gate's test install.
         Run it after every build; baseline and check use that install, like every Windows sweep (SHOT_INSTALL).
       gate.py baseline BASE [--scenes fast|full|FILE] [--takes 3] [NAME=VALUE ...]
         photographs every scene TAKES times and keeps the folder BASE.
       gate.py check BASE OUT [--scenes fast|full|FILE] [--takes 1] [NAME=VALUE ...]
         photographs the scenes again (default: every scene of BASE) into OUT, at the baseline's cameras, compares them
         with BASE and writes OUT/summary.txt and OUT/summary.json.
       gate.py score BASE OUT        the compare step alone, on pictures that exist (starts no game)
Options: --margin P       how far a tile may go above the scene's own noise, in % of its pixels (default 5)
         --allow-stale    run although the install is not the newest state of the source files
         --keep-bursts    keep all burst pictures (default: only those of a scene that is not clean)
Exit code: 0 every scene clean; 1 a scene changed or failed; 2 could not run or is not complete.
The same command goes on where it stopped. NAME=VALUE goes into the game's environment (a test switch).

One take = one fresh game start by shot.py (camera fixed, Trico sent away, exposure settled, game paused) and a
burst of 3 pictures. What a scene must do to be clean is in GATE.md."""
import argparse, glob, hashlib, json, os, re, shutil, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import numpy as np  # noqa: E402
from PIL import Image, ImageDraw  # noqa: E402

import sweep  # noqa: E402  (counters, the full scene list)
import threadcheck  # noqa: E402  (per-tile difference)
import verdict  # noqa: E402  (log check, log-only list)

# next to the checkout, so every worktree in that folder shares the install and the lock
WORK = os.path.abspath(os.environ.get("GATE_HOME", os.path.join(PORT, "..", "..", "tlg-picture-gate")))
INSTALL = os.path.abspath(os.environ.get("GATE_INSTALL", os.path.join(WORK, "install")))
LOCK = os.environ.get("GATE_LOCK", os.path.join(WORK, "game.lock"))
LOCK_HOLD_S, LOCK_GAP_S, LOCK_OLD_S = 11 * 60, 20, 30 * 60
SIZE = os.environ.get("GATE_SIZE", "3840x1600")
GX, GY = 16, 9
# the top left corner is painted black in every compared picture: the owner's hardware monitor (MSI Afterburner / RTSS)
# writes its numbers over the game there, and shot.py's picture has them. "0x0" = compare everything.
MASK = tuple(int(v) for v in os.environ.get("GATE_MASK", "260x160").split("x"))
SHIFT_MARGIN = 2.0   # colour check: mean colour of a tile, in steps of 0..255, above the noise
BURST = 3
RETAKES = 2          # extra takes of a scene whose picture differs, and tries again after harness trouble
BUILT = os.path.join(PORT, "out", "tlg-probe.exe")     # what build.sh made
PROBE = os.path.join(INSTALL, "out", "tlg-probe.exe")  # the same program without debug information, as package.sh ships it
HOOKS = os.path.join(PORT, "gpu", "native", "data", "CUSA03627.hooks.json")
SHOT_ENV = {"SHOT_EXPOSURE_S": "4", "SHOT_TRICO": "away", "SHOT_BURST": str(BURST), "SHOT_FREEZE": "pause"}
# the default log level, like every sweep before
GAME_ENV = ["TLG_DEBUG_SERVER_PORT=8790"]
# the gate's own tlg.ini, written before every take (the player's file is never touched)
INI = {"renderer": "vulkan", "display_mode": "fullscreen", "audio_mute": "1", "texture_pack": "off", "hdr": "0",
       "frame_generation": "0", "aa_row": "1", "dlaa": "1", "upscaler": "dlss", "preset": "0", "vsync": "0",
       "show_fps": "0"}
MUST_STAY = ("audio_mute", "texture_pack", "dlaa", "hdr", "frame_generation")
# trouble of the PC or the tool, not of the engine: the take is made again (a crash never is)
HARNESS = ("picture failed: not in front", "picture failed: no window", "picture failed: import")
# the take never came into the scene: made again too (a mixed log line can hide a step from shot.py), but always said in the
# summary, and when it stays that way the take counts as failed
NOT_THERE = ("no title", "no continue", "no load")
AA_TROUBLE = re.compile(r"DLAA asked for, but|DLAA failed|AA off|falls? back", re.I)


def stop(text):
    print(f"gate: {text}", flush=True)
    sys.exit(2)


def write_json(path, data):
    with open(path + ".new", "w", encoding="utf-8") as f:
        json.dump(data, f, indent=1)
    os.replace(path + ".new", path)


def read_json(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


# --- the build ---------------------------------------------------------------------------------------------------

_hashes = {}


def digest(path):
    st = os.stat(path)
    key = (path, st.st_mtime_ns, st.st_size)
    if key not in _hashes:
        h = hashlib.sha256()
        with open(path, "rb") as f:
            for part in iter(lambda: f.read(1 << 22), b""):
                h.update(part)
        _hashes[key] = h.hexdigest()
    return _hashes[key]


def install():
    """Packs this worktree's build the way a release is packed and replaces the test install (its user folder stays)."""
    if not os.path.isfile(BUILT):
        stop(f"no {BUILT}: build first")
    fresh = newer_sources()
    if fresh:
        print(f"gate: note: {len(fresh)} source files are newer than {BUILT} (first: {fresh[0]})", flush=True)
    before, name = digest(BUILT), "tlg-picture-gate"
    bash = os.path.join(os.environ.get("MSYS2_ROOT", r"C:\msys64"), "usr", "bin", "bash.exe")
    env = dict(os.environ, MSYSTEM="CLANG64", CHERE_INVOKING="1", TLG_PACKAGE_NAME=name)
    if not env.get("WINPYTHON"):  # package.sh looks in two folders only; the py launcher knows every installed Python
        try:
            found = subprocess.run(["py", "-3.12", "-c", "import sys; print(sys.executable)"], capture_output=True, text=True)
            env.update({"WINPYTHON": found.stdout.strip()} if found.returncode == 0 else {})
        except OSError:
            pass
    if subprocess.run([bash, "-lc", "bash packaging/windows/package.sh"], cwd=PORT, env=env).returncode:
        stop("package.sh failed")
    if digest(BUILT) != before:
        stop(f"{BUILT} was rebuilt while it was packed: run install again")
    lock = Lock("picture gate: install")
    lock.take()  # no game may run from the install while its files are replaced
    try:
        os.makedirs(INSTALL, exist_ok=True)
        for e in os.scandir(INSTALL):
            if e.name != "user":
                shutil.rmtree(e.path) if e.is_dir() else os.remove(e.path)
        shutil.copytree(os.path.join(PORT, "out", "stage", name), INSTALL, dirs_exist_ok=True)
    finally:
        lock.free()
    write_json(os.path.join(INSTALL, "gate-build.json"),
               {"from": BUILT, "from_sha256": before, "built": time.strftime("%F %T", time.localtime(os.path.getmtime(BUILT))),
                "sha256": digest(PROBE)})
    packed = os.path.join(PORT, "dist", name + ".zip")  # package.sh zips too; nobody needs this one
    if os.path.exists(packed):
        os.remove(packed)
    print(f"gate: {BUILT} ({before[:16]}) is in {INSTALL}", flush=True)
    return 0


def build_id():
    """The program under test: where it came from, its time and hashes, and the DLSS files next to it."""
    try:
        out = read_json(os.path.join(INSTALL, "gate-build.json"))
    except (OSError, ValueError):
        stop(f"no test install in {INSTALL}: run gate.py install")
    if os.path.normcase(out["from"]) != os.path.normcase(BUILT):
        stop(f"{INSTALL} holds the build of another worktree ({out['from']}): run gate.py install")
    if digest(PROBE) != out["sha256"]:
        stop(f"{PROBE} is not the one gate.py install put there")
    for name in ("tlg_dlss.dll", "nvngx_dlss.dll"):
        out[name] = digest(os.path.join(INSTALL, "out", name))
    return out


def newer_sources():
    """Engine sources changed after the build."""
    limit, found = os.path.getmtime(BUILT), []
    for top in ("src", "gpu"):
        for folder, dirs, files in os.walk(os.path.join(PORT, top)):
            dirs[:] = [d for d in dirs if d not in ("third_party", "build", "__pycache__", ".git")]
            found += [os.path.join(folder, f) for f in files
                      if f.endswith((".c", ".cpp", ".h", ".hpp", ".inc", ".comp", ".frag", ".vert", ".glsl"))
                      and os.path.getmtime(os.path.join(folder, f)) > limit]
    return found


def driver():
    try:
        r = subprocess.run(["nvidia-smi", "--query-gpu=name,driver_version", "--format=csv,noheader"], capture_output=True, text=True)
        return r.stdout.strip()
    except OSError:
        return "unknown"


# --- the one-game lock -------------------------------------------------------------------------------------------

def games():
    out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq tlg-probe.exe", "/FO", "CSV", "/NH"], capture_output=True, text=True).stdout
    return re.findall(r'"tlg-probe\.exe","(\d+)"', out)


class Lock:
    """One game on this PC. Both spellings are taken (folder game.lock.d and file game.lock), so a tool that knows only
    one of them still sees it. Held for LOCK_HOLD_S at most, then given up for LOCK_GAP_S so that others get a turn."""
    PARTS = (LOCK + ".d", LOCK)

    def __init__(self, task):
        self.task, self.since = task, None

    def take(self):
        if self.since is not None:
            if time.time() - self.since < LOCK_HOLD_S:
                return
            self.free()
            time.sleep(LOCK_GAP_S)
        said = ""
        while not self.attempt():
            why = self.why()
            if why != said:
                print(f"gate: waiting for the game lock: {why}", flush=True)
                said = why
            time.sleep(3)
        self.since = time.time()

    def attempt(self):
        if games():
            return False
        folder, file = self.PARTS
        os.makedirs(os.path.dirname(os.path.abspath(folder)), exist_ok=True)
        text = f"{self.task}, pid {os.getpid()}, {time.strftime('%F %T')}\n"
        try:
            os.mkdir(folder)
        except OSError:
            return self.clear_old()
        try:
            with open(file, "x") as f:
                f.write(text)
        except OSError:
            os.rmdir(folder)
            return self.clear_old()
        with open(os.path.join(folder, "owner.txt"), "w") as f:
            f.write(text)
        return True

    def clear_old(self):
        """A lock older than 30 minutes with no game running was left behind: removed, the next try takes it."""
        here = [p for p in self.PARTS if os.path.exists(p)]
        try:
            if here and all(time.time() - os.path.getmtime(p) > LOCK_OLD_S for p in here) and not games():
                print(f"gate: taking over an old lock ({self.why()})", flush=True)
                for p in here:
                    shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)
        except OSError:
            pass
        return False

    def why(self):
        if games():
            return "a tlg-probe.exe runs"
        for p in (self.PARTS[1], *glob.glob(os.path.join(glob.escape(self.PARTS[0]), "*"))):
            try:
                with open(p, errors="replace") as f:
                    return f.read().strip() or p
            except OSError:
                pass
        return "held"

    def free(self):
        if self.since is None:
            return
        self.since = None
        folder, file = self.PARTS
        shutil.rmtree(folder, ignore_errors=True)
        if os.path.exists(file):
            os.remove(file)


# --- one take ----------------------------------------------------------------------------------------------------

def private_home():
    """The install's user folder and the gate's own launcher settings; from the player's come only the places of the game files."""
    user, appdata = os.path.join(INSTALL, "user"), os.path.join(WORK, "appdata")
    mine = os.path.join(appdata, "tlg-launcher", "settings.json")
    theirs = os.path.join(os.environ.get("GATE_APPDATA", os.environ.get("APPDATA", "")), "tlg-launcher", "settings.json")
    try:
        s = read_json(theirs)
    except (OSError, ValueError) as e:
        stop(f"cannot read the game's place from {theirs}: {e}")
    keep = {k: v for k, v in s.items() if k in ("game_dir", "system_lib_dir", "gpu_id") or re.search(r"_20\d\d_\d\d$", k)}
    if not os.path.isdir(keep.get("game_dir", "")):
        stop(f"{theirs}: game_dir is not a folder")
    keep.update(renderer="vulkan", display_mode="Fullscreen", resolution=SIZE, frame_rate="unlocked", vsync=False,
                game_language="en", ui_language="en", skip_logos=True, auto_continue=False, update_check=False,
                menu_music=False, native_audio=True, level_select=True, gpu_readbacks="2", vram_budget_mb=7000,
                show_fps=False, texpack_dir=os.path.join(WORK, "no-texture-pack"), arico_notice_shown=True)
    os.makedirs(os.path.dirname(mine), exist_ok=True)
    os.makedirs(user, exist_ok=True)
    write_json(mine, keep)
    with open(os.path.join(user, "tlg.ini"), "w", newline="\n") as f:
        f.writelines(f"{k}={v}\n" for k, v in INI.items())
    return user, appdata


def read_ini(path):
    with open(path, errors="replace") as f:
        return dict(l.strip().split("=", 1) for l in f if "=" in l)


def proofs(log, ini):
    """What the game's own log says about engine, anti-aliasing and hooks; and the settings it ran with."""
    out, bad = {}, []
    with open(log, errors="replace") as f:
        lines = f.read().splitlines()

    def last(text):
        return next((l.strip() for l in reversed(lines) if text in l), "")
    out["build"] = last("Build: ")
    out["renderer"] = next((l for l in lines if l.startswith("Renderer: ")), "")
    if not out["renderer"].startswith("Renderer: engine-to-Vulkan backend"):
        bad.append(f"engine: not proven to be Arico ({out['renderer'] or 'no Renderer line'})")
    out["picture"] = last("Picture: ")
    m = re.search(r"Picture: (\S+) on screen, rendered at (\S+); anti-aliasing (.*?); frame generation (.*?); new engine", out["picture"])
    if not m or m[1] != SIZE or m[2] != SIZE or m[3] != "dlss Native AA" or m[4] != "off":
        bad.append(f"settings: not {SIZE} with DLAA and frame generation off ({out['picture'] or 'no Picture line'})")
    trouble = [l.strip() for l in lines if "vkb aa" in l and AA_TROUBLE.search(l)]
    if trouble:
        bad.append(f"anti-aliasing: {trouble[0][:200]}")
    trouble = [l.strip() for l in lines if "guest hook" in l and "<Error>" in l]
    if trouble:
        bad.append(f"hooks: {trouble[0][:200]}")
    out["settings"] = next((l for l in lines if l.startswith("Settings: ")), "")
    if os.path.normcase(out["settings"][len("Settings: "):]) != os.path.normcase(os.path.join(INSTALL, "user", "tlg.ini")):
        bad.append(f"settings: the game did not read the gate's own tlg.ini ({out['settings'] or 'no Settings line'})")
    out["muted"] = ini.get("audio_mute") == "1"
    for k in MUST_STAY:
        if ini.get(k) != INI[k]:
            bad.append(f"settings: tlg.ini has {k}={ini.get(k)} after the run, asked {INI[k]}")
    return out, bad


def hooks_in(path):
    """(installed, asked): the game's counters list every installed hook, the hook file every one that should be."""
    asked = sum(h.get("enabled", True) for h in read_json(HOOKS)["hooks"])
    try:
        return len(read_json(path)["hooks"]), asked
    except (OSError, ValueError, KeyError, TypeError):
        return 0, asked


def counters_of(path):
    """(sweep.py's counters, record-mode twins refused). The engine counts a record-mode twin it does not make
    (native_vkb_graphics.cpp, "or no record twin") as failed too; that draw goes the ordinary way and is on the picture,
    so those are taken off gfx_failed here."""
    out = sweep.counters(path)
    try:
        refused = sweep.total(read_json(path)["vkb"]["graphics"]["record"]["refused"])
    except (OSError, ValueError, KeyError, TypeError):
        return out, None
    if out and out.get("gfx_failed"):
        out["gfx_failed"] = max(0, out["gfx_failed"] - refused)
    return out, refused


def aa_ran(path):
    """The engine's own counters at the moment of the picture: DLAA is what runs, at full size, without a fault."""
    try:
        aa = read_json(path)["vkb"]["graphics"]["aa"]
        have = {"kind": aa["kind"], "size": aa["size"], "on": aa["on"], "faults": aa["dlaa"]["faults"], "failed": aa["failed"]}
        runs = aa["runs"]
    except (OSError, ValueError, KeyError, TypeError) as e:
        return [f"anti-aliasing: not in the game's counters ({type(e).__name__} {e})"]
    if have != {"kind": "dlaa", "size": SIZE, "on": True, "faults": 0, "failed": 0} or runs < 100:
        return [f"anti-aliasing: the counters do not show DLAA at {SIZE} ({have}, {runs} runs)"]
    return []


def load(path):
    with Image.open(path) as img:
        a = np.array(img.convert("RGB"), dtype=np.int16)
    a[:MASK[1], :MASK[0]] = 0
    return a


def change(a, b):
    """Two pictures: per tile % of pixels off by more than 16, per tile the shift of its mean colour, % of the picture."""
    share, whole = threadcheck.tiles(a, b, GX, GY)
    d = a - b
    h, w, _ = d.shape
    ys, xs = np.linspace(0, h, GY + 1).astype(int), np.linspace(0, w, GX + 1).astype(int)
    shift = np.array([[np.abs(d[ys[j]:ys[j + 1], xs[i]:xs[i + 1]].mean(axis=(0, 1))).max() for i in range(GX)] for j in range(GY)])
    return share, shift, whole


def burst_change(pics):
    """The largest change between neighbours of one burst (the game is paused): flicker."""
    share, shift = np.zeros((GY, GX)), np.zeros((GY, GX))
    img = [load(p) for p in pics]
    for a, b in zip(img, img[1:]):
        s, c, _ = change(a, b)
        share, shift = np.maximum(share, s), np.maximum(shift, c)
    return share, shift


def folder_of(root, scene):
    return os.path.join(root, "__".join(scene))


def one_take(root, scene, extra, lock):
    """One fresh game start by shot.py. The take's record (TAG.gate.json) holds status, proofs, counters and time."""
    folder = folder_of(root, scene)
    os.makedirs(folder, exist_ok=True)
    lock.take()
    end = time.monotonic() + 90  # a game that was just closed can take longer to go than shot.py waits
    while games():
        if time.monotonic() > end:
            stop("a tlg-probe.exe still runs; close it, then give the same command again")
        time.sleep(1)
    t0 = time.monotonic()
    user, appdata = private_home()
    # the save in the gate's own user folder is shot.py's start save, nothing to keep: a killed run leaves no trap
    shutil.rmtree(os.path.join(root, "save_backup"), ignore_errors=True)
    shutil.rmtree(os.path.join(user, "savedata", "1", "CUSA03745.memory"), ignore_errors=True)
    shutil.rmtree(os.path.join(user, "savedata_backups"), ignore_errors=True)
    before = build_id()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("SHOT_", "TLG_"))}
    env.update(SHOT_ENV, SHOT_INSTALL=INSTALL, APPDATA=appdata, PYTHONUTF8="1")
    r = subprocess.run([sys.executable, os.path.join(HERE, "shot.py"), root, scene[0], scene[1], "1", "1", *GAME_ENV, *extra],
                       env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    with open(os.path.join(folder, "shot.txt"), "a", encoding="utf-8") as f:
        f.write(f"== {time.strftime('%F %T')} {' '.join(extra)}\n{r.stdout}")
    m = re.search(r"^vkb1_take(\d+): (.*?)  \((\d+) s\)$", r.stdout, re.M)
    if not m:
        text = r.stdout.strip().splitlines()[-1:] or ["no output"]
        return {"harness": True, "status": f"shot.py made no take: {text[0]}"}
    n, status = int(m[1]), m[2]
    stem = os.path.join(folder, f"vkb1_take{n}")
    pic = next((stem + e for e in (".png", ".blank.png") if os.path.exists(stem + e)), None)
    row = {"take": n, "ok": status.startswith("ok "), "status": status, "crash": sweep.ENDED_LINE in r.stdout,
           "harness": status.startswith(HARNESS), "not_there": status in NOT_THERE, "picture": os.path.basename(pic) if pic else None,
           "blank": bool(pic and pic.endswith(".blank.png")), "shot_seconds": int(m[3]), "extra": extra,
           "time": time.strftime("%F %T"), "program": build_id()}
    row["counters"], row["twins_refused"] = counters_of(stem + ".stats.json")
    row["proof"], row["bad"] = proofs(stem + ".log", read_ini(os.path.join(user, "tlg.ini")))
    if row["ok"]:
        row["bad"] += aa_ran(stem + ".stats.json")
        row["hooks"], asked = hooks_in(stem + ".stats.json")
        if row["hooks"] != asked:
            row["bad"].append(f"hooks: {row['hooks']} of {asked} installed")
    if row["program"] != before:
        row["bad"].append("build: the program changed while the take ran")
    if row["ok"] and not status.startswith(f"ok {SIZE},"):
        row["bad"].append(f"picture: size is not {SIZE} ({status})")
    missing = [k for k in sweep.COUNTERS if k not in (row["counters"] or {})]
    if row["ok"] and missing:
        row["bad"].append(f"skips: counters not in the game's answer: {', '.join(missing)}")
    if row["ok"]:
        share, shift = burst_change([stem + ".png"] + sorted(glob.glob(glob.escape(stem) + "_b*.png")))
        row["burst"] = {"share": share.round(3).tolist(), "shift": shift.round(3).tolist()}
    row["seconds"] = round(time.monotonic() - t0, 1)
    write_json(stem + ".gate.json", row)
    return row


def takes_of(root, scene):
    """The records of the takes of a scene, in order (a take cut off by a stop has none and does not count)."""
    found = [read_json(p) for p in glob.glob(os.path.join(glob.escape(folder_of(root, scene)), "vkb1_take*.gate.json"))]
    return sorted((t for t in found if not t["harness"] and not t.get("made_again")), key=lambda t: t["take"])


def made_again(root, scene):
    return [t for t in (read_json(p) for p in glob.glob(os.path.join(glob.escape(folder_of(root, scene)), "vkb1_take*.gate.json")))
            if t.get("made_again")]


def good(takes):
    return [t for t in takes if t["ok"] and not t["bad"]]


def drop_bursts(root, scene):
    for p in glob.glob(os.path.join(glob.escape(folder_of(root, scene)), "vkb1_take*_b*.png")):
        os.remove(p)


# --- compare -----------------------------------------------------------------------------------------------------

def as_row(root, scene, takes):
    """The form verdict.py reads."""
    d = folder_of(root, scene)
    return {"stage": scene[0], "scene": scene[1], "vkb": 1,
            "takes": [dict(t, picture=os.path.join(d, t["picture"]) if t["picture"] else None) for t in takes]}


def worst(value, noise, margin):
    """(flagged tiles, tile with the largest excess): above the noise by more than margin AND more than twice the noise."""
    excess = value - noise
    j, i = np.unravel_index(int(np.argmax(excess)), excess.shape)
    return (excess > margin) & (value > 2 * noise), (int(j), int(i))


def sheet(new, old, flags, path):
    """baseline | new | difference 4x with the flagged tiles marked, half size."""
    d = np.clip(np.abs(new - old) * 4, 0, 255)
    img = Image.fromarray(np.concatenate([old, new, d], axis=1).astype(np.uint8))
    h, w, _ = new.shape
    draw = ImageDraw.Draw(img)
    for j, i in zip(*np.nonzero(flags)):
        draw.rectangle([2 * w + w * i // GX, h * j // GY, 2 * w + w * (i + 1) // GX - 1, h * (j + 1) // GY - 1], outline=(255, 0, 0), width=6)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    img.resize((img.width // 2, img.height // 2)).save(path, quality=88)


def noise_of(base, scene, takes):
    """What the scene changes by itself: the largest change per tile between baseline takes and within their bursts."""
    d = folder_of(base, scene)
    img = [load(os.path.join(d, t["picture"])) for t in takes]
    share, shift, whole = np.zeros((GY, GX)), np.zeros((GY, GX)), 0.0
    for i in range(len(img)):
        for j in range(i + 1, len(img)):
            s, c, w = change(img[i], img[j])
            share, shift, whole = np.maximum(share, s), np.maximum(shift, c), max(whole, w)
    b_share = np.maximum.reduce([np.array(t["burst"]["share"]) for t in takes])
    b_shift = np.maximum.reduce([np.array(t["burst"]["shift"]) for t in takes])
    return {"img": img, "share": np.maximum(share, b_share), "shift": np.maximum(shift, b_shift), "whole": whole,
            "burst_share": b_share, "burst_shift": b_shift}


def picture_check(base, out, scene, ref_takes, takes, margin):
    """Every take of the new run against the closest baseline picture, tile by tile."""
    n = noise_of(base, scene, ref_takes)
    res = {"noise_whole": n["whole"], "blind": int((n["share"] >= 50).sum()), "takes": []}
    for t in takes:
        a = load(os.path.join(folder_of(out, scene), t["picture"]))
        if a.shape != n["img"][0].shape:
            res["takes"].append({"take": t["take"], "flag": True, "why": "picture size differs from the baseline"})
            continue
        maps = [change(a, b) for b in n["img"]]
        share, shift = np.minimum.reduce([m[0] for m in maps]), np.minimum.reduce([m[1] for m in maps])
        f1, w1 = worst(share, n["share"], margin)
        f2, w2 = worst(shift, n["shift"], SHIFT_MARGIN)
        b_share, b_shift = np.array(t["burst"]["share"]), np.array(t["burst"]["shift"])
        f3, w3 = worst(b_share, n["burst_share"], margin)
        r = {"take": t["take"], "whole": min(m[2] for m in maps), "flag": bool(f1.any() or f2.any() or f3.any()),
             "share": float(share[w1]), "share_noise": float(n["share"][w1]), "share_tile": w1, "share_tiles": int(f1.sum()),
             "shift": float(shift[w2]), "shift_noise": float(n["shift"][w2]), "shift_tile": w2, "shift_tiles": int(f2.sum()),
             "flicker": float(b_share[w3]), "flicker_noise": float(n["burst_share"][w3]), "flicker_tiles": int(f3.sum())}
        why = []
        if f1.any():
            why.append(f"{r['share_tiles']} of {GX * GY} tiles differ; worst (column {w1[1] + 1}, row {w1[0] + 1}) "
                       f"{r['share']:.1f}% of its pixels, noise {r['share_noise']:.1f}%")
        if f2.any():
            why.append(f"{r['shift_tiles']} tiles changed colour; worst (column {w2[1] + 1}, row {w2[0] + 1}) by "
                       f"{r['shift']:.1f} of 255, noise {r['shift_noise']:.1f}")
        if f3.any():
            why.append(f"flicker while the game stands still: {r['flicker_tiles']} tiles, worst (column {w3[1] + 1}, row "
                       f"{w3[0] + 1}) {r['flicker']:.1f}%, baseline {r['flicker_noise']:.1f}%")
        r["why"] = "; ".join(why)
        if r["flag"]:
            k = int(np.argmin([m[2] for m in maps]))
            r["sheet"] = os.path.join(out, "sheets", "__".join(scene) + f"__take{t['take']}.jpg")
            sheet(a, n["img"][k], f1 | f2 | f3, r["sheet"])
        res["takes"].append(r)
    return res


def judge(base, out, scene, margin, listing):
    """{"scene", "verdict": clean|changed|failed, "why": [...], "notes": [...], ...}"""
    ref_all, takes = takes_of(base, scene), takes_of(out, scene)
    ref = good(ref_all)
    row = {"scene": " ".join(scene), "takes": len(takes), "why": [], "notes": [], "judged": "picture and log",
           "seconds": [t["seconds"] for t in takes]}
    log = verdict.log_verdict(as_row(out, scene, takes), as_row(base, scene, ref_all))
    log["reasons"] = [r.replace("normal renderer", "baseline") for r in log["reasons"]]
    # a warning is a note only; so is the engine's "rare event" line (a guard on the game's own timing that worked)
    warn_only = [k for k in log["new_kinds"] if "<Warning>" in k or "rare event " in k]
    row["new_kinds"] = log["new_kinds"]
    for reason in log["reasons"]:
        if reason.startswith("lines:") and "line kind" in reason and len(warn_only) == len(log["new_kinds"]):
            row["notes"].append(f"{len(warn_only)} new warning or rare-event kind(s) in the log, first: {warn_only[0][:140]}")
        else:
            row["why"].append(reason)
    row["why"] += [f"new error line: {k[:160]}" for k in log["new_kinds"] if k not in warn_only][:3]
    row["why"] += [f"take {t['take']}: {b}" for t in takes for b in t["bad"]]
    if any(v for t in ref_all for v in (t["counters"] or {}).values()):
        row["notes"].append("the baseline has skip/fail counters above 0 too")
    for t in made_again(out, scene):
        row["notes"].append(f"LOOK: take {t['take']} ended with '{t['status']}' and was made again (see vkb1_take{t['take']}.log)")
    refused = [max((t.get("twins_refused") or 0 for t in ts), default=0) for ts in (ref_all, takes)]
    if refused[1] > refused[0]:
        row["notes"].append(f"{refused[1]} record-mode twins refused, baseline {refused[0]} (those draws go the slower way; speed, not picture)")
    failed = bool(row["why"])
    changed = False
    usable = [t for t in takes if t["ok"]]
    status, reason = listing.get(scene, (None, ""))
    if len(ref) < 2:
        row["judged"] = f"log only: the baseline has {len(ref)} good take(s), 2 are needed"
    elif not usable:
        row["judged"] = "log only: no picture in this run"
    else:
        p = row["picture"] = picture_check(base, out, scene, ref, usable, margin)
        flagged = [t for t in p["takes"] if t["flag"]]
        text = [f"take {t['take']}: {t['why']}" for t in flagged]
        if status == "confirmed":
            row["judged"] = f"log only: on log-only.txt ({reason})"
        elif p["noise_whole"] > threadcheck.UNSTABLE_WHOLE:
            row["judged"] = (f"log only: the baseline's own takes differ in {p['noise_whole']:.1f}% of the picture "
                             f"(limit {threadcheck.UNSTABLE_WHOLE:.0f}%)")
        elif len(flagged) * 2 > len(usable):
            changed = True
            row["why"] += text
        elif flagged:
            row["notes"].append(f"LOOK: {len(flagged)} of {len(usable)} takes differed: " + " | ".join(text))
    row["verdict"] = "failed" if failed else "changed" if changed else "clean"
    row["flagged"] = bool(row.get("picture") and any(t["flag"] for t in row["picture"]["takes"]) and row["judged"] == "picture and log")
    return row


def numbers(row):
    p = row.get("picture")
    if not p:
        return ""
    t = max(p["takes"], key=lambda t: t.get("whole", 100))
    if "whole" not in t:
        return ""
    return (f"differs in {t['whole']:.2f}% of the picture (baseline's own takes {p['noise_whole']:.2f}%), worst tile {t['share']:.1f}% "
            f"(noise {t['share_noise']:.1f}%), colour {t['shift']:.2f} (noise {t['shift_noise']:.2f})"
            + (f", {p['blind']} of {GX * GY} tiles too restless to judge" if p["blind"] else ""))


def summary(base, out, rows, missing, meta):
    count = {v: sum(r["verdict"] == v for r in rows) for v in ("clean", "changed", "failed")}
    log_only = [r for r in rows if r["judged"] != "picture and log"]
    code = 2 if missing or not rows else 1 if count["changed"] or count["failed"] else 0
    lines = [f"Picture gate: {'PASS' if code == 0 else 'FAIL' if code == 1 else 'NOT COMPLETE'}  ({count['clean']} clean, {count['changed']} changed, "
             f"{count['failed']} failed, {len(missing)} not run; {len(log_only)} of them judged by log only)",
             f"baseline  {base}\n          program {meta['base']['program']['sha256'][:16]} built {meta['base']['program']['built']}",
             f"this run  {out}\n          program {meta['out']['program']['sha256'][:16]} built {meta['out']['program']['built']}"
             + (f", switches {' '.join(meta['out']['extra'])}" if meta["out"]["extra"] else "")]
    lines += [f"NOTE: {n}" for n in meta["notes"]]
    looks = [r for r in rows if any(n.startswith("LOOK") for n in r["notes"])]
    if looks:
        lines.append("Clean or not, but look at the notes: " + ", ".join(r["scene"] for r in looks))
    lines.append("")
    for r in sorted(rows, key=lambda r: ("failed", "changed", "clean").index(r["verdict"])):
        lines.append(f"{r['verdict']:8}{r['scene']}  [{r['judged']}]")
        lines += [f"          {w}" for w in r["why"]]
        if numbers(r):
            lines.append(f"          {numbers(r)}")
        lines += [f"          note: {n}" for n in r["notes"]]
        lines += [f"          sheet: {t['sheet']}" for t in (r.get("picture") or {"takes": []})["takes"] if t.get("sheet")]
    lines += [f"not run {' '.join(s)}" for s in missing]
    secs = [s for r in rows for s in r["seconds"]]
    if secs:
        lines += ["", f"{len(secs)} takes, {sum(secs) / len(secs):.0f} s per take (shortest {min(secs):.0f}, longest {max(secs):.0f})"]
    with open(os.path.join(out, "summary.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    write_json(os.path.join(out, "summary.json"), {"code": code, "count": count, "scenes": rows, "not_run": [" ".join(s) for s in missing], "meta": meta})
    return code, lines


# --- commands ----------------------------------------------------------------------------------------------------

def scene_list(arg):
    known = {(p["stage"], p["scene"]) for p in read_json(os.path.join(sweep.CHECK, "scenes.json"))}
    if arg == "full":
        return sweep.default_scenes()
    path = os.path.join(HERE, "gate-fast.txt") if arg == "fast" else arg
    if not os.path.isfile(path):
        stop(f"no scene list {path}")
    with open(path, encoding="utf-8") as f:
        scenes = [tuple(l.split()[:2]) for l in f if l.strip() and not l.startswith("#")]
    wrong = [s for s in scenes if s not in known]
    if wrong or not scenes:
        stop(f"{path}: empty, or not in ../scene-check/scenes.json: " + ", ".join(" ".join(s) for s in wrong))
    return list(dict.fromkeys(scenes))


def open_run(root, kind, extra, allow_stale):
    """gate.json of a run folder: one folder holds pictures of one build with one set of switches."""
    program, path = build_id(), os.path.join(root, "gate.json")
    fresh = newer_sources()
    if fresh and not allow_stale:
        stop(f"{len(fresh)} source files are newer than {BUILT} (first: {fresh[0]}): build and install first, or --allow-stale")
    if digest(BUILT) != program["from_sha256"] and not allow_stale:
        stop(f"{BUILT} was rebuilt after gate.py install: install again, or --allow-stale")
    now = {"kind": kind, "program": program, "extra": extra, "size": SIZE, "shot": SHOT_ENV, "ini": INI, "driver": driver(),
           "started": time.strftime("%F %T"), "newer_sources": [os.path.relpath(p, PORT) for p in fresh]}
    if os.path.exists(path):
        old = read_json(path)
        for k in ("kind", "extra", "size", "shot", "ini", "program"):
            if old[k] != now[k]:
                stop(f"{root} was made with another {k}; use a new folder")
        return old
    if os.path.isdir(root) and os.listdir(root):
        stop(f"{root} is not empty and is not a gate folder")
    os.makedirs(root, exist_ok=True)
    write_json(path, now)
    return now


def tried_take(root, scene, extra, lock, program):
    """A take; harness trouble (another window in front) is tried again, engine trouble never."""
    for left in range(RETAKES, -1, -1):
        if build_id() != program:
            stop(f"{PROBE} changed since this run started: a run holds one build only. Use a new folder.")
        t = one_take(root, scene, extra, lock)
        print(f"  {' '.join(scene)}: {t['status']}" + (f" ({t['seconds']:.0f} s)" if "seconds" in t else "")
              + "".join(f"\n    {b}" for b in t.get("bad", [])), flush=True)
        if t.get("not_there") and left and not t["crash"]:
            t["made_again"] = True
            write_json(os.path.join(folder_of(root, scene), f"vkb1_take{t['take']}.gate.json"), t)
            continue
        if not t["harness"]:
            return t
    stop(f"{' '.join(scene)}: no take after {RETAKES + 1} tries: {t['status']}")


def baseline(a, extra):
    base, scenes, lock = os.path.abspath(a.base), scene_list(a.scenes or "fast"), Lock("picture gate: baseline")
    if a.takes < 2:
        stop("a baseline needs 2 takes or more, else the noise is unknown")
    meta = open_run(base, "baseline", extra, a.allow_stale)
    todo = [tuple(s) for s in meta.get("unfinished", [])]
    todo += [s for s in scenes if s not in todo]

    def still(left):  # a check refuses these: "all clean" must not mean "all that was photographed before it stopped"
        meta["unfinished"] = left
        write_json(os.path.join(base, "gate.json"), meta)
    still(todo)
    weak, lines = [], []
    try:
        for k, scene in enumerate(scenes, 1):
            print(f"[{k}/{len(scenes)}] {' '.join(scene)}", flush=True)
            while len(good(takes_of(base, scene))) < a.takes and len(takes_of(base, scene)) < a.takes + RETAKES:
                tried_take(base, scene, extra, lock, meta["program"])
            lock.free() if k == len(scenes) else None
            todo.remove(scene)
            still(todo)
            takes = takes_of(base, scene)
            ok = good(takes)
            if not a.keep_bursts:
                drop_bursts(base, scene)
            text = f"{' '.join(scene)}: {len(ok)} good of {len(takes)} takes"
            if len(ok) >= 2:
                n = noise_of(base, scene, ok)
                text += (f", own takes differ in {n['whole']:.2f}% of the picture, worst tile {n['share'].max():.1f}%, colour {n['shift'].max():.2f}, "
                         f"flicker {n['burst_share'].max():.1f}%, {int((n['share'] >= 50).sum())} tiles too restless"
                         + (" -> TOO RESTLESS, log only" if n["whole"] > threadcheck.UNSTABLE_WHOLE else ""))
            counted = {k: v for t in takes for k, v in (t["counters"] or {}).items() if v}
            if len(ok) < a.takes or counted:
                weak.append(scene)
                text += "  <-- LOOK" + "".join(f"\n    take {t['take']}: {t['status']} {'; '.join(t['bad'])}" for t in takes if t not in ok) \
                        + (f"\n    skip/fail counters {counted}" if counted else "")
            lines.append(text)
            print("  " + text, flush=True)
    finally:
        lock.free()
    with open(os.path.join(base, "summary.txt"), "w", encoding="utf-8") as f:
        f.write(f"Baseline {base}\nprogram {meta['program']['sha256'][:16]} built {meta['program']['built']}\n" + "\n".join(lines) + "\n")
    print(f"gate: baseline of {len(scenes)} scenes in {base}" + (f"; {len(weak)} need a look" if weak else ""), flush=True)
    return 1 if weak else 0


def scenes_in(root):
    return [tuple(os.path.basename(d).split("__", 1)) for d in sorted(glob.glob(os.path.join(glob.escape(root), "s*__*"))) if os.path.isdir(d)]


def check(a, extra, run):
    base, out = os.path.abspath(a.base), os.path.abspath(a.out)
    if not os.path.isfile(os.path.join(base, "gate.json")):
        stop(f"{base} is not a baseline")
    ref = read_json(os.path.join(base, "gate.json"))
    have = [s for s in scenes_in(base) if takes_of(base, s)]
    scenes = scene_list(a.scenes) if a.scenes else have
    if not a.scenes and ref.get("unfinished"):
        stop(f"the baseline is unfinished, {len(ref['unfinished'])} scenes to go: give its command again")
    absent = [s for s in scenes if s not in have or list(s) in ref.get("unfinished", [])]
    if absent or not scenes:
        stop("not in the baseline, or unfinished there: " + ", ".join(" ".join(s) for s in absent))
    if ref["size"] != SIZE:
        stop(f"the baseline is {ref['size']}, this run {SIZE}")
    if run and ref["shot"] != SHOT_ENV:  # such as a baseline from before the pause, made at game speed 0.001
        stop(f"the baseline was photographed another way ({ref['shot']}, now {SHOT_ENV}): make a new baseline")
    extra = ref["extra"] + extra
    if run:
        mine = open_run(out, "check", extra, a.allow_stale)
    elif os.path.isfile(os.path.join(out, "gate.json")):
        mine = read_json(os.path.join(out, "gate.json"))
    else:
        stop(f"{out} is not a gate run")
    notes = [f"{n} differs from the baseline's" for n in ("tlg_dlss.dll", "nvngx_dlss.dll") if ref["program"][n] != mine["program"][n]]
    if ref["driver"] != mine["driver"]:
        notes.append(f"graphics driver differs: baseline {ref['driver']}, now {mine['driver']}")
    if mine["newer_sources"]:
        notes.append(f"{len(mine['newer_sources'])} source files were newer than the program (--allow-stale)")
    listing, rows, missing, lock = verdict.load_list(), [], [], Lock("picture gate: check")
    try:
        for k, scene in enumerate(scenes, 1):
            if run:
                print(f"[{k}/{len(scenes)}] {' '.join(scene)}", flush=True)
                os.makedirs(folder_of(out, scene), exist_ok=True)
                shutil.copyfile(os.path.join(folder_of(base, scene), "camera.txt"), os.path.join(folder_of(out, scene), "camera.txt"))
                while len(takes_of(out, scene)) < a.takes:
                    tried_take(out, scene, extra, lock, mine["program"])
            if not takes_of(out, scene):
                missing.append(scene)
                continue
            row = judge(base, out, scene, a.margin, listing)
            # a picture that differs is photographed again: a real change comes back, a chance difference does not
            while run and row["flagged"] and row["verdict"] != "failed" and row["takes"] < a.takes + RETAKES:
                tried_take(out, scene, extra, lock, mine["program"])
                row = judge(base, out, scene, a.margin, listing)
            if run and row["verdict"] == "clean" and not row["flagged"] and not a.keep_bursts:
                drop_bursts(out, scene)
            rows.append(row)
            print(f"  -> {row['verdict']}: {'; '.join(row['why']) or numbers(row) or row['judged']}", flush=True)
            summary(base, out, rows, [s for s in scenes if s not in {tuple(r['scene'].split()) for r in rows}],
                    {"base": ref, "out": mine, "notes": notes})
    finally:
        lock.free()
    code, lines = summary(base, out, rows, missing, {"base": ref, "out": mine, "notes": notes})
    print("\n".join(lines) + f"\n\nsummary: {os.path.join(out, 'summary.txt')}", flush=True)
    return code


def main():
    if os.name != "nt":
        stop("this gate is for the Windows PC (the Linux box has sweep.py and threadcheck.py)")
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("command", choices=("install", "baseline", "check", "score"))
    p.add_argument("base", nargs="?")
    p.add_argument("rest", nargs="*", help="OUT (check, score), then NAME=VALUE")
    p.add_argument("--scenes")
    p.add_argument("--takes", type=int)
    p.add_argument("--margin", type=float, default=5.0)
    p.add_argument("--allow-stale", action="store_true")
    p.add_argument("--keep-bursts", action="store_true")
    a = p.parse_intermixed_args()
    if a.command == "install":
        sys.exit(install())
    if not a.base:
        stop("give the baseline folder BASE")
    a.takes = a.takes or (3 if a.command == "baseline" else 1)
    if a.command != "baseline":
        if not a.rest or "=" in a.rest[0]:
            stop("give the folder OUT for this run")
        a.out = a.rest.pop(0)
    extra = a.rest
    if any(not re.match(r"TLG_\w+=", e) for e in extra):
        stop("switches are TLG_NAME=VALUE")
    try:
        code = baseline(a, extra) if a.command == "baseline" else check(a, extra, a.command == "check")
    except KeyboardInterrupt:
        stop("stopped; the same command goes on from here")
    sys.exit(code)


if __name__ == "__main__":
    main()
