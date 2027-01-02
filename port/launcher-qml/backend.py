"""backend.py: what the new launcher's controls do. The game logic is the port's own (port/launcher: tlg_run.py and its
helpers): the same settings.json, tlg.ini and start-up steps as the old launcher, so both launchers can be used side by side.
QML reads values with value(key) and option lists with options(key), and writes with setValue(key, value)."""
import json
import os
import sys
import threading
import time
from pathlib import Path

from PySide6.QtCore import Property, QObject, QUrl, Signal, Slot
from PySide6.QtGui import QDesktopServices

from backend_paths import PORT  # noqa: E402,F401  (puts the port's launcher/ and scripts/ on sys.path)
import tlg_run  # noqa: E402
import game_image  # noqa: E402
import game_check  # noqa: E402
import game_merge  # noqa: E402
import gameart  # noqa: E402
import logtail  # noqa: E402
import savemanager  # noqa: E402
import start_points  # noqa: E402
import practice_save  # noqa: E402

LANGUAGE_NAMES = {
    "auto": "System language", "en": "English", "fr": "Français", "fr_CA": "Français (Canada)", "de": "Deutsch", "it": "Italiano",
    "es_ES": "Español (España)", "es_LA": "Español (Latinoamérica)", "pt_PT": "Português (Portugal)", "pt_BR": "Português (Brasil)",
    "nl": "Nederlands", "ru": "Русский", "fi": "Suomi", "sv": "Svenska", "da": "Dansk", "no": "Norsk", "pl": "Polski", "tr": "Türkçe",
    "ar": "العربية", "ko": "한국어", "zh_TW": "繁體中文", "zh_CN": "简体中文", "ja": "日本語",
}
DISPLAY = [("Fullscreen", "Fullscreen"), ("Borderless", "Borderless"), ("Windowed", "Window")]
FRAME_RATES = [("30", "30"), ("60", "60"), ("120", "120"), ("unlocked", "Max")]
# Anti-aliasing: the plain (non-AI) ones. tlg.ini holds them as dlaa=0 + game_smaa (the game's own SMAA, or none) and dlaa=1 + upscaler=taa
# (the port's TAA). Off = no AA at all (the game engine's own "no AA" mode 0).
AA_PLAIN = [("off", "Off"), ("smaa", "SMAA"), ("taa", "TAA")]
# Upscaler: the AI / temporal upscalers (dlaa=1 + upscaler=dlss / fsr3 / fsr4). While one runs the plain anti-aliasing is off: the upscaler is the AA.
# FSR 3.1 and FSR 4 are two choices (owner 2026-12-09; arico/output/native_vkb_fsr4.cpp)
UPSCALERS = [("off", "Off"), ("dlss", "DLSS"), ("fsr3", "FSR 3.1"), ("fsr4", "FSR 4")]
PRESETS = [("0", "DLAA"),("1", "Quality"), ("2", "Balanced"), ("3", "Performance"), ("4", "Ultra performance")]
# Frame generation (tlg.ini frame_generation: 0 off, 1 DLSS, 2 FSR, as the in-game menu): one made-up image between two game frames. Options carry a
# third and fourth item when they can be greyed: usable, and why not (the files they need are missing)
FRAME_GENERATION = [("0", "Off"), ("1", "DLSS"), ("2", "FSR")]
# NVIDIA Reflex (tlg.ini nvidia_reflex, as the in-game menu): on in any case while DLSS frame generation runs, which needs it
NVIDIA_REFLEX = [("0", "Off"), ("1", "On"), ("2", "On + Boost")]
# Graphics quality (owner 2026-12-09, launcher only): one row that sets the shadows and textures together, in tlg.ini keys the game reads at the
# start (tlg_settings.cpp). The game's Lua applies the lite shadows; the renderer reads the texture filtering
# (issue 42); shadow resolution is the engine's own shadowMapSize (native_scene_cull.cpp). High = the defaults (a fresh tlg.ini).
# Any other mix (changed in the in-game menu) shows as Custom.
QUALITY_KEYS = ("shadow_lite", "aniso", "shadow_scale")
QUALITY_DEFAULTS = {"shadow_lite": 0, "aniso": 16, "shadow_scale": 1}
QUALITY = [
    ("low", "Low", {"shadow_lite": 1, "aniso": 4, "shadow_scale": 1}),
    ("medium", "Medium", {"shadow_lite": 0, "aniso": 8, "shadow_scale": 1}),
    ("high", "High", dict(QUALITY_DEFAULTS)),
    ("ultra", "Ultra", {**QUALITY_DEFAULTS, "shadow_scale": 2}),
]
# Engine mode (tlg.ini engine_preset, read at the start): how the engine spreads its work, never the look. Automatic: by the graphics card in use
ENGINE_MODES = [("auto", "Automatic"), ("dedicated", "Dedicated card"), ("integrated", "Integrated graphics")]
# Two of them also have their own row (Advanced settings): key -> [(value, label), ...]. Changing one may turn the quality to Custom
QUALITY_ROWS = {
    "shadow_scale": [("0", "Low (1024)"), ("1", "Medium (2048)"), ("2", "High (4096)")],
    "aniso": [("0", "Game"), ("2", "2×"), ("4", "4×"), ("8", "8×"), ("16", "16×")],
}
# keys kept in tlg.ini (the game's own file, also changed by the in-game menu); everything else is in settings.json
INI_KEYS = ("aa", "upscaler", "preset", "frame_generation", "nvidia_reflex")


def pretty_point(stage, area):
    s = stage.split("_", 1)[-1]; a = area.strip("_").split("_", 1)[-1].replace("_001", "")
    return f"{s}: {a.replace('_', ' ')}"


class Launcher(QObject):
    statusChanged = Signal()
    busyChanged = Signal()
    valuesChanged = Signal()
    artChanged = Signal()
    problemsChanged = Signal()     # the game folder check (and the update merge offer) changed; declared before the properties that use it

    def __init__(self):
        super().__init__()
        self.settings = tlg_run.load_settings()
        self._classic_notice = self._classic_notice_text()
        self._status = ""
        self._busy = False
        self._point = ""          # developer tools: a start point for the next Play ('' = from the save)
        self._gpus = None
        self._art = {}            # art.json of the pictures read from the player's game (gameart.py)
        self._problems = []       # game_check.Problem list of the current game folder
        self._merge_offer = {}    # base + update found in two folders: what merging them would do (game_merge.py)
        self._custom_size = False  # Resolution is on Custom (public issue 234)
        self._revision = 0        # bumped when the resolution or the anti-aliasing changes (the upscaling row reads both)
        self._art_lock = threading.Lock()
        threading.Thread(target=self._first_look, daemon=True).start()

    # ---------------------------------------------------------------- the game's own pictures (never shipped)
    ART_DIR = tlg_run.config_path().parent / "art"

    def load_art(self):
        """Uses the pictures already read from this game, or reads them in the background (logos first, then the
        loading engravings); the window shows each as soon as it exists."""
        game = self.settings.get("game_dir", "")
        try:
            archive = game_image.game_path(game, gameart.ARCHIVE) if game else None
            present = archive is not None and archive.stat().st_size > 0
        except OSError:
            present = False
        if not present:
            self._art = {}; self.artChanged.emit(); return
        if gameart.is_current(self.ART_DIR, archive):
            try:
                self._art = json.loads((self.ART_DIR / "art.json").read_text(encoding="utf-8"))
                self.artChanged.emit(); return
            except (OSError, ValueError):
                pass
        threading.Thread(target=self._read_art, args=(archive,), daemon=True).start()

    def _read_art(self, archive):
        if not self._art_lock.acquire(blocking=False):
            return                      # already reading
        try:
            def progress(done, total, name):
                self._set_status(f"Reading the game's pictures… {done} of {total}")
                if done == len(gameart.LOGOS):      # the logos are written: show them while the pictures follow
                    self._art = {"logos": {k: f"{k}.png" for k in gameart.LOGOS if (self.ART_DIR / f"{k}_ink.png").is_file()},
                                 "loading": []}
                    self.artChanged.emit()
            self._art = gameart.extract(archive, self.ART_DIR, progress)
            self.refresh_status()
            self.artChanged.emit()
        except RuntimeError as error:
            if "deleted" not in str(error):     # "Signal source has been deleted": the window closed while reading; nothing to show
                raise
        except Exception as error:  # noqa: BLE001  a damaged or unexpected archive: the launcher just has no pictures
            self._art = {}
            self._set_status(f"Could not read the game's pictures: {error}")
            self.artChanged.emit()
        finally:
            self._art_lock.release()

    def _art_url(self, name):
        return QUrl.fromLocalFile(str(self.ART_DIR / name)).toString() if name else ""

    def _logo_name(self):
        logos = self._art.get("logos", {})
        key = "title_ja" if self.settings.get("game_language") == "ja" else "title_en"
        return logos.get(key) or logos.get("title_en") or ""

    def _get_logo(self):        # white, as the game shows it (over the vignette's dark corner)
        return self._art_url(self._logo_name())

    def _get_logo_ink(self):    # in the engravings' ink, for plain paper
        name = self._logo_name()
        return self._art_url(name.replace(".png", "_ink.png")) if name else ""

    def _get_pictures(self):
        return [self._art_url(name) for name in self._art.get("loading", [])]

    def _get_papers(self):
        return list(self._art.get("paper", []))

    def _get_mask(self):
        return self._art_url(self._art.get("mask", ""))

    logo = Property(str, _get_logo, notify=artChanged)
    logoInk = Property(str, _get_logo_ink, notify=artChanged)
    pictures = Property("QVariantList", _get_pictures, notify=artChanged)
    papers = Property("QVariantList", _get_papers, notify=artChanged)     # each picture's paper colour (its top-left pixel)
    mask = Property(str, _get_mask, notify=artChanged)

    # ---------------------------------------------------------------- the one-time notice for players who had the Classic Engine picked
    def _classic_notice_text(self):
        if os.environ.get("TLG_LAUNCHER_NOTICE") == "0" or not tlg_run.classic_notice_pending(self.settings):
            return ""
        return ("The Classic Engine is no longer part of the port. The game now runs on the Arico Engine. Your other settings stay as they were."
                "\n\nIf something looks wrong or runs badly, please report it with the log, so it can be fixed. The last release with the "
                f"Classic Engine is {tlg_run.LAST_CLASSIC_RELEASE}.")

    classicNotice = Property(str, lambda self: self._classic_notice, constant=True)     # '' = nothing to show

    @Slot()
    def classicNoticeSeen(self):
        self.settings["classic_notice_shown"] = True
        tlg_run.save_settings(self.settings)

    # ---------------------------------------------------------------- state for QML
    def _get_status(self): return self._status
    def _get_busy(self): return self._busy
    status = Property(str, _get_status, notify=statusChanged)
    busy = Property(bool, _get_busy, notify=busyChanged)

    revisionChanged = Signal()

    def _get_revision(self):
        return self._revision

    revision = Property(int, _get_revision, notify=revisionChanged)    # rows whose options depend on other settings re-read on a change

    def _bump(self):
        self._revision += 1
        self.revisionChanged.emit()

    def _set_status(self, text):
        self._status = text; self.statusChanged.emit()

    def _set_busy(self, on):
        self._busy = on; self.busyChanged.emit()

    def _first_look(self):
        """Is the game running already? Asked before anything reads the game folder: a .zar is read by the game's own program, and Windows'
        process list does not tell the two apart, so the wait keeps to the processes seen now. While they run Play stays off; when they
        have ended the launcher is as if just opened."""
        running = tlg_run.game_pids()
        if running:
            self._set_busy(True); self._set_status("The game is already running")
        self.load_art()
        if not running:
            self.refresh_status()
            return
        while running & tlg_run.game_pids():
            time.sleep(2)
        self._set_busy(False); self.refresh_status()

    def refresh_status(self):
        """Checks the game folder in the background (game_check: missing files, the update, cut-off archives, the version,
        the disc); the window lists the problems with their fixes above Play, and Play stays off while one is an error."""
        if not tlg_run.PROBE.is_file():
            self._set_status("Game not built yet: " + tlg_run.PROBE.name)
        elif not self.settings.get("game_dir"):
            self._set_status("Choose the game folder in Advanced settings")
        else:
            self._set_status("Checking the game folder…")
        threading.Thread(target=self._check_folder, args=(self.settings.get("game_dir", ""),), daemon=True).start()

    def _check_folder(self, game_dir):
        try:
            found = game_check.check(game_dir)
        except Exception as error:  # noqa: BLE001  the check itself failed: say so, do not block Play on it
            found = [game_check.Problem("check_failed", "warning", "The game folder could not be checked", str(error))]
        if game_dir != self.settings.get("game_dir", ""):
            return                      # the folder changed meanwhile: its own check reports
        self._problems = [p for p in found if p.key != "no_folder"]     # no folder: the status line says it
        self._merge_offer = self._find_merge(game_dir, {p.key for p in found})
        self.problemsChanged.emit()
        if not tlg_run.PROBE.is_file() or not game_dir or self._busy:
            return                      # those keep their own status line ("not built", "choose…", "Playing")
        errors = [p for p in found if p.level == "error"]
        self._set_status("The game folder needs a fix" if errors else "Ready")

    # ---------------------------------------------------------------- update in its own folder: merging it (game_merge.py)
    @staticmethod
    def _offer(p):
        return {"found": True, "base": str(p.base), "update": str(p.update), "files": p.files,
                "size": f"{p.size / 2**30:.1f} GB" if p.size >= 2**30 else f"{p.size / 2**20:.0f} MB",
                "sameDrive": p.same_drive, "enough": p.enough, "backup": str(p.backup)}

    def _find_merge(self, game_dir, keys):
        """The merge the window offers for this folder: base + update found next to each other, or what to pick by hand."""
        if not keys & {"no_update", "update_only"}:
            return {}
        try:
            pair = game_merge.find_pair(game_dir)
            if pair:
                return self._offer(game_merge.plan(*pair))
        except OSError:
            pass
        return {"found": False, "need": "base" if "update_only" in keys else "update"}

    def _get_merge_offer(self):
        return dict(self._merge_offer)

    mergeOffer = Property("QVariantMap", _get_merge_offer, notify=problemsChanged)

    @Slot(QUrl)
    def chooseUpdateFolder(self, url):
        """The player points at the update folder by hand (it was not next to the game)."""
        base, update = self.settings.get("game_dir", ""), url.toLocalFile()
        reason = game_merge.check_update_folder(base, update)
        if reason:
            self._set_status(reason); return
        try:
            self._merge_offer = self._offer(game_merge.plan(base, update))
        except OSError as error:
            self._set_status(f"Cannot read the update folder: {error}"); return
        self.problemsChanged.emit()

    @Slot()
    def mergeUpdate(self):
        offer = self._merge_offer
        if self._busy or not offer.get("found"):
            return
        self._set_busy(True)
        threading.Thread(target=self._merge, args=(offer["base"], offer["update"]), daemon=True).start()

    def _merge(self, base, update):
        try:
            game_merge.merge(base, update, lambda done, total, name: self._set_status(f"Merging the update… {done} of {total}"))
            self._set_busy(False)
            self._merge_offer = {}
            if self.settings.get("game_dir") != base:
                self.setValue("game_dir", base)        # the update folder was chosen: the merged game is the base folder now
            else:
                self.refresh_status()
            self.valuesChanged.emit()
        except OSError as error:
            self._set_busy(False)
            self._set_status(f"Merge stopped: {error}. Run it again to carry on.")
        except RuntimeError as error:
            if "deleted" not in str(error):
                raise

    def _get_problems(self):
        return [{"level": p.level, "title": p.title, "fix": p.fix} for p in self._problems]

    def _get_has_errors(self):
        return any(p.level == "error" for p in self._problems) or not self.settings.get("game_dir")

    problems = Property("QVariantList", _get_problems, notify=problemsChanged)
    hasErrors = Property(bool, _get_has_errors, notify=problemsChanged)

    # ---------------------------------------------------------------- values
    def _ini(self):
        return tlg_run.read_ini(tlg_run.user_dir() / "tlg.ini")

    # ---------------------------------------------------------------- anti-aliasing and upscaler (one tlg.ini model: dlaa, upscaler, game_smaa)
    def _upscaler(self):
        """The upscaler tlg.ini runs: dlss, fsr3 or fsr4 (dlaa=1 with that upscaler, as the game loads it), else off."""
        up = tlg_run.loaded_upscaler(self._ini())
        return up if up in ("dlss", "fsr3", "fsr4") else "off"

    def _plain_choice(self):
        """The plain anti-aliasing: what tlg.ini runs when no upscaler does, else the one remembered for when the upscaler goes off."""
        ini = self._ini()
        if self._upscaler() == "off":
            if tlg_run.loaded_upscaler(ini) == "taa":
                choice = "taa"
            else:
                choice = "smaa" if tlg_run.ini_int(ini, "game_smaa", 1) != 0 else "off"
        else:
            choice = self.settings.get("aa_plain", "smaa")
        return choice if choice in ("off", "smaa", "taa") else "smaa"

    @staticmethod
    def _plain_ini(choice):
        if choice == "taa":
            return {"aa_row": 1, "dlaa": 1, "upscaler": "taa", "game_smaa": 1}
        return {"aa_row": 1, "dlaa": 0, "game_smaa": 0 if choice == "off" else 1}

    def _fsr4_option(self):
        """FSR 4, greyed out while it cannot run: its model files (fsr4_shaders) are missing, or the game's last check of the graphics card
        (tlg.ini fsr4_supported) said no. No check yet (a fresh tlg.ini): offered. The game falls back to FSR 3.1
        itself when FSR 4 fails, so a greyed choice is only a hint."""
        if not tlg_run.fsr4_installed():
            return ["fsr4", "FSR 4", False, "the FSR 4 model files (fsr4_shaders) are not next to the launcher"]
        if tlg_run.ini_int(self._ini(), "fsr4_supported", -1) == 0:
            return ["fsr4", "FSR 4", False, "the game found that this graphics card cannot run FSR 4"]
        return ["fsr4", "FSR 4", True, ""]

    @staticmethod
    def _needs_files(value, name, files):
        """An option greyed out (third item false, the fourth says why) while a file it loads is not next to the game."""
        missing = tlg_run.missing_files(files)
        if not missing:
            return [value, name, True, ""]
        return [value, name, False, f"{', '.join(missing)} {'is' if len(missing) == 1 else 'are'} not in the game folder"]

    def _quality(self):
        """The quality level tlg.ini matches, else custom."""
        ini = self._ini()
        now = {k: tlg_run.ini_int(ini, k, QUALITY_DEFAULTS[k]) for k in QUALITY_KEYS}
        return next((value for value, _name, wanted in QUALITY if wanted == now), "custom")

    @Slot(str, result="QVariant")
    def value(self, key):
        s = self.settings
        if key == "resolution":
            size = str(s.get("resolution", tlg_run.DEFAULT_SETTINGS["resolution"]))
            return "custom" if self._custom_size or size not in tlg_run.RESOLUTIONS else size
        if key == "custom_size":
            return str(s.get("resolution", tlg_run.DEFAULT_SETTINGS["resolution"])).replace("x", " x ")
        if key == "aa":
            return self._plain_choice()
        if key == "upscaler":
            return self._upscaler()
        if key == "preset":
            return str(tlg_run.quality_preset(self._ini()))
        if key == "frame_generation":
            v = str(self._ini().get("frame_generation", "0"))
            return v if v in ("0", "1", "2") else "0"
        if key == "nvidia_reflex":
            v = str(self._ini().get("nvidia_reflex", "0"))
            return v if v in tlg_run.NVIDIA_REFLEX else "0"
        if key == "hdr":
            # tlg.ini hdr (on by default, as the game: TlgSettings hdr{true}); the game outputs HDR10 only while Windows HDR is on for the screen
            return tlg_run.ini_int(self._ini(), "hdr", 1) != 0
        if key == "rumble":
            return tlg_run.ini_int(self._ini(), "rumble", 1) != 0
        if key == "graphics_quality":
            return self._quality()
        if key == "engine_preset":
            v = str(self._ini().get("engine_preset", "auto"))
            return v if v in dict(ENGINE_MODES) else "auto"
        if key in QUALITY_ROWS:
            # the nearest offered value at or below the file's (the game rounds the same way: 3 filters as 2x, 3 shadows as 4096)
            n = tlg_run.ini_int(self._ini(), key, QUALITY_DEFAULTS[key])
            offered = [v for v, _name in QUALITY_ROWS[key] if int(v) <= n]
            return offered[-1] if offered else QUALITY_ROWS[key][0][0]
        if key == "gpu_id":
            return str(s.get("gpu_id", -1))
        if key == "start_point":
            return self._point
        if key == "game_language":
            return s.get("game_language", "auto")
        if key == "last_save":
            return self.last_save()
        v = s.get(key, tlg_run.DEFAULT_SETTINGS.get(key))
        return v if isinstance(v, (bool, int, float)) else str(v)

    @Slot(str, "QVariant")
    def setValue(self, key, val):
        if key == "resolution":
            self._custom_size = val == "custom"     # opens the field below the row; the size stays until one is typed
            if self._custom_size:
                self._bump(); return
        if key == "custom_size":
            size = tlg_run.custom_size(val)
            if size:
                self.settings["resolution"] = size
                tlg_run.save_settings(self.settings)
                self._bump()
            return
        if key == "start_point":
            self._point = str(val); return
        if key == "hdr":
            path = tlg_run.user_dir() / "tlg.ini"; path.parent.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(path, {"hdr": 1 if val else 0})
            return
        if key == "engine_preset":
            path = tlg_run.user_dir() / "tlg.ini"; path.parent.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(path, {"engine_preset": val if val in dict(ENGINE_MODES) else "auto"})
            return
        if key == "rumble":
            path = tlg_run.user_dir() / "tlg.ini"; path.parent.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(path, {"rumble": 1 if val else 0})
            return
        if key == "graphics_quality":
            wanted = next((w for value, _name, w in QUALITY if value == str(val)), None)
            if wanted:          # "custom" is only shown, never written
                path = tlg_run.user_dir() / "tlg.ini"; path.parent.mkdir(parents=True, exist_ok=True)
                tlg_run.update_ini(path, wanted)
                self._bump()
            return
        if key in QUALITY_ROWS:
            path = tlg_run.user_dir() / "tlg.ini"; path.parent.mkdir(parents=True, exist_ok=True)
            tlg_run.update_ini(path, {key: int(val)})
            self._bump()            # the Graphics quality row follows (a level, or Custom)
            return
        if key in INI_KEYS:
            path = tlg_run.user_dir() / "tlg.ini"; path.parent.mkdir(parents=True, exist_ok=True)
            if key == "preset":
                tlg_run.update_ini(path, {"preset": int(val)})
            elif key in ("frame_generation", "nvidia_reflex"):
                tlg_run.update_ini(path, {key: int(val)})
            elif key == "aa":
                # the plain anti-aliasing: remembered apart (an upscaler takes tlg.ini's upscaler slot), written while no upscaler runs
                self.settings["aa_plain"] = str(val); tlg_run.save_settings(self.settings)
                if self._upscaler() == "off":
                    tlg_run.update_ini(path, self._plain_ini(str(val)))
            elif val == "off":
                # upscaler off: the plain anti-aliasing comes back, at the native size (no upscaler: a smaller frame would only get the game's
                # own bilinear enlarge)
                tlg_run.update_ini(path, {**self._plain_ini(self._plain_choice()), "preset": 0})
            else:
                up = val if val in ("dlss", "fsr3", "fsr4") else "fsr3"
                tlg_run.update_ini(path, {"aa_row": 1, "dlaa": 1, "upscaler": up})
            self._bump()
            return
        if key == "gpu_id":
            val = int(val)
        elif key in ("mouse_sensitivity",):
            val = round(float(val), 2)
        elif key in ("stick_deadzone",):
            val = int(round(float(val))); self.settings["stick_deadzone_right"] = val
        self.settings[key] = val
        tlg_run.save_settings(self.settings)
        if key == "mouse_sensitivity":      # tlg.ini wins over settings.json for the mouse (the in-game menu changes it there too)
            tlg_run.update_ini(tlg_run.user_dir() / "tlg.ini", {"mouse_sensitivity": f"{val:.2f}"})
        if key == "game_dir":
            self.refresh_status(); self.valuesChanged.emit(); self.load_art()
        if key == "game_language":
            self.artChanged.emit()          # Japanese shows the Japanese title
        if key in ("resolution", "frame_rate"):
            self._bump()                    # the upscaling row's render sizes follow the output size; frame generation is off at 30 FPS

    @Slot(str, result=bool)
    def usableSize(self, text):
        return tlg_run.custom_size(text) is not None

    @Slot(str, result="QVariantList")
    def options(self, key):
        """[[value, label], ...] for a choice"""
        if key == "display_mode": return [list(x) for x in DISPLAY]
        if key == "frame_rate": return [list(x) for x in FRAME_RATES]
        if key == "aa":
            return [list(x) for x in AA_PLAIN]
        if key == "upscaler":
            rows = []
            for value, name in UPSCALERS:
                if value == "dlss":
                    rows.append(self._needs_files(value, name, tlg_run.DLSS_FILES))
                elif value == "fsr3":
                    rows.append([value, f"FSR {tlg_run.FSR_VERSION}"])
                elif value == "fsr4":
                    rows.append(self._fsr4_option())
                else:
                    rows.append([value, name])
            return rows
        if key == "nvidia_reflex":
            # greyed with the reason once the game found no NVIDIA Reflex on the card (tlg.ini nvidia_reflex_supported)
            if self._ini().get("nvidia_reflex_supported") == "0":
                return [[value, name, False, "the game found no NVIDIA Reflex on this graphics card or driver"] for value, name in NVIDIA_REFLEX]
            return [list(x) for x in NVIDIA_REFLEX]
        if key == "engine_preset": return [list(x) for x in ENGINE_MODES]
        if key == "graphics_quality":
            rows = [[value, name] for value, name, _w in QUALITY]
            return rows + [["custom", "Custom"]] if self._quality() == "custom" else rows
        if key in QUALITY_ROWS: return [list(x) for x in QUALITY_ROWS[key]]
        if key == "frame_generation":
            rows = []
            for value, name in FRAME_GENERATION:
                if value == "1":
                    rows.append(self._needs_files(value, name, tlg_run.DLSS_FG_FILES))
                elif value == "2":
                    rows.append([value, f"FSR {tlg_run.FSR_VERSION}"])
                else:
                    rows.append([value, name])
            return rows
        if key == "preset":
            # the render size each level gives at the chosen output size (tlg_run.render_resolution: what the launcher patches the game to)
            size = tlg_run.resolution(self.settings)
            rows = []
            for value, name in PRESETS:
                if value == "0":
                    # the upscaler as anti-aliasing only, at the output size: DLAA for DLSS (owner: not "Native")
                    name = "DLAA" if self._upscaler() == "dlss" else "FSR AA"
                render = tlg_run.render_resolution(size, int(value))
                rows.append([value, f"{name}  ·  {render.replace('x', ' × ')}" if render else f"{name}  ·  {size.replace('x', ' × ')}"])
            return rows
        if key == "resolution": return [[r, tlg_run.resolution_label(r).replace(" (16:9)", "")] for r in tlg_run.RESOLUTIONS] + [["custom", "Custom"]]
        if key == "game_language":
            return [[k, LANGUAGE_NAMES.get(k, k)] for k in tlg_run.game_language_choices(self.settings)]
        if key == "gpu_id":
            if self._gpus is None:
                self._gpus = tlg_run.gpu_list()
            return [["-1", "Automatic"]] + [[str(i), name] for i, (name, _kind) in enumerate(self._gpus)]
        if key == "start_point":
            return [["", "From the save"]] + [[f"{s}:{a}", pretty_point(s, a)] for s, a in start_points.POINTS]
        return []

    def last_save(self):
        try:
            slots = savemanager.list_slots(tlg_run.user_dir())
        except Exception:
            return ""
        if not slots:
            return "No save yet"
        t = max(s["time"] for s in slots)
        age = time.time() - t
        hours = int(age // 3600)
        when = ("just now" if age < 120 else f"{int(age // 60)} minutes ago" if age < 3600
                else f"{hours} hour{'s' if hours > 1 else ''} ago" if age < 86400
                else time.strftime("%d %b %Y", time.localtime(t)))
        return f"Last played {when}"

    # ---------------------------------------------------------------- buttons
    @Slot()
    def openLogs(self):
        tlg_run.LOG_DIR.mkdir(parents=True, exist_ok=True); tlg_run.open_external(tlg_run.LOG_DIR)

    @Slot()
    def openLastLog(self):
        logs = sorted(tlg_run.LOG_DIR.glob("run-*.log"))
        if logs: tlg_run.open_external(logs[-1])
        else: self._set_status("No game log yet")

    @Slot()
    def openUserFolder(self):
        tlg_run.user_dir().mkdir(parents=True, exist_ok=True); tlg_run.open_external(tlg_run.user_dir())

    @Slot(QUrl)
    def setGameFolder(self, url):
        self.setValue("game_dir", url.toLocalFile())

    @Slot()
    def play(self):
        if self._busy:
            return
        problems = tlg_run.check_game(self.settings.get("game_dir", ""))
        if tlg_run.blocking(problems) or self._get_has_errors():
            self.refresh_status(); return
        self._set_busy(True)
        threading.Thread(target=self._run, args=(self._point,), daemon=True).start()

    def _run(self, point):
        practice = False
        try:
            self._set_status("Preparing the game…")
            tlg_run.prepare(self.settings, log=lambda line: None)
            header = [f"Frame rate: requested {tlg_run.frame_rate(self.settings)}, applied {tlg_run.applied_frame_rate}", "Launcher: new (QML)"]
            if point:
                practice_save.begin(tlg_run.user_dir(), point); practice = True
            process, log = tlg_run.launch(self.settings, header=header, detached=True,
                                          extra_env={"TLG_START_POINT": point} if point else None)
            self._set_status("Playing")
            while process.poll() is None:
                time.sleep(0.5)
            code = process.returncode
            self._set_status("Ready" if code == 0 else f"The game stopped with code {code}: see the log")
        except Exception as error:  # shown in the window, the launcher keeps running
            self._set_status(f"Could not start: {error}")
        finally:
            if practice:
                try: practice_save.end(tlg_run.user_dir())
                except OSError as error: self._set_status(f"Practice save not restored: {error}")
            self._set_busy(False)
            self.valuesChanged.emit()
