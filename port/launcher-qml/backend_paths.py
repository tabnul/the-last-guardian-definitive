"""backend_paths.py: finds the port folder and, outside a release package, puts its launcher/ and scripts/ folders on sys.path.

RELEASE: this is the packaged beta launcher at the root of a release package (out/ and scripts/ next to the exe). The port's Python
(tlg_run.py and the rest) is frozen into it then, and the port folder is the package itself, as for the Tk launcher.
Otherwise TLG_PORT_DIR wins, then the first folder above this launcher (the source folder, or the test exe's folder) that holds
launcher/tlg_run.py: port/ itself when this is port/launcher-qml."""
import os
import sys
from pathlib import Path

_EXE_DIR = Path(sys.executable).resolve().parent
RELEASE = hasattr(sys, "_MEIPASS") and (_EXE_DIR / "scripts").is_dir() and (_EXE_DIR / "out").is_dir() \
    and not (_EXE_DIR / "launcher" / "tlg_run.py").is_file()


def find_port():
    if RELEASE:
        return _EXE_DIR
    if os.environ.get("TLG_PORT_DIR"):
        return Path(os.environ["TLG_PORT_DIR"])
    start = _EXE_DIR if hasattr(sys, "_MEIPASS") else Path(__file__).resolve().parent
    for folder in (start, *start.parents):
        if (folder / "launcher" / "tlg_run.py").is_file():
            return folder
    return start.parent


PORT = find_port()
if not RELEASE:
    for sub in ("launcher", "scripts"):      # scripts/ ends up first on the path
        if str(PORT / sub) not in sys.path:
            sys.path.insert(0, str(PORT / sub))
