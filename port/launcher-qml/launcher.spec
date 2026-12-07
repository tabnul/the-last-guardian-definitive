# -*- mode: python ; coding: utf-8 -*-
# launcher.spec: the new launcher as one folder, dist\The Last Guardian\The Last Guardian.exe (build.cmd runs it).
# Test build: the port's Python (tlg_run.py, scripts/) is NOT frozen in; the exe loads it from the port folder above it at
# run time (backend_paths.py), so only the standard-library modules those files import are added here.
import ast
import sys
from pathlib import Path

HERE = Path(SPECPATH)
sys.path.insert(0, str(HERE))
from backend_paths import PORT  # noqa: E402

# every standard-library module the port's launcher/ and scripts/ import (they are loaded from the checkout, not analysed)
stdlib = set()
for path in [*(PORT / "launcher").glob("*.py"), *(PORT / "scripts").rglob("*.py")]:
    try:
        tree = ast.parse(path.read_text(encoding="utf-8"))
    except (SyntaxError, UnicodeDecodeError):
        continue
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            names = [alias.name for alias in node.names]
        elif isinstance(node, ast.ImportFrom) and node.module and node.level == 0:
            names = [node.module]
        else:
            continue
        stdlib.update(name for name in names if name.split(".")[0] in sys.stdlib_module_names)
stdlib = {name for name in stdlib if name.split(".")[0] != "tkinter"}   # only the old Tk launcher's own pages use Tk
hidden = sorted(stdlib) + ["PIL.Image"]          # Pillow: some scripts draw images

# no game art ships: the logos and engravings are read from the player's own game at run time (gameart.py)
datas = [(str(HERE / "Main.qml"), "."), (str(HERE / "icon" / "mirror_feather_c_256.png"), "icon"),
         (str(HERE / "fonts" / "CormorantGaramond-wght.ttf"), "fonts"), (str(HERE / "fonts" / "OFL.txt"), "fonts")]

a = Analysis([str(HERE / "main.py")], pathex=[str(HERE)], datas=datas, hiddenimports=hidden,
             excludes=["tkinter", "PySide6.QtWebEngineCore", "PySide6.Qt3DCore"], noarchive=False)
exe = EXE(PYZ(a.pure), a.scripts, [], exclude_binaries=True, name="The Last Guardian", console=False,
          icon=str(HERE / "icon" / "mirror_feather_c.ico"), debug=False, strip=False, upx=False)
COLLECT(exe, a.binaries, a.datas, strip=False, upx=False, name="The Last Guardian")
