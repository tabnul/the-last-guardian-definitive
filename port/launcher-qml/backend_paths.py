"""backend_paths.py: finds the port folder (the one with launcher/tlg_run.py) and puts its launcher/ and scripts/ folders on sys.path.
TLG_PORT_DIR wins; otherwise the first folder above this launcher (the source folder, or the packaged exe's folder) that holds
launcher/tlg_run.py: port/ itself when this is port/launcher-qml."""
import os
import sys
from pathlib import Path


def find_port():
    if os.environ.get("TLG_PORT_DIR"):
        return Path(os.environ["TLG_PORT_DIR"])
    start = Path(sys.executable if hasattr(sys, "_MEIPASS") else __file__).resolve().parent
    for folder in (start, *start.parents):
        if (folder / "launcher" / "tlg_run.py").is_file():
            return folder
    return start.parent


PORT = find_port()
for sub in ("launcher", "scripts"):      # scripts/ ends up first on the path
    if str(PORT / sub) not in sys.path:
        sys.path.insert(0, str(PORT / sub))
