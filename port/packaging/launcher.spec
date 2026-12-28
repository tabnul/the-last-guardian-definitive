# -*- mode: python ; coding: utf-8 -*-
# PyInstaller spec shared by packaging/linux/package.sh and packaging/windows/package.sh: one folder
# with the Tk launcher "$PORT_NAME". The scripts pass native paths in the environment; PyInstaller
# options are fixed here because a .spec file ignores most of the CLI.
#   TLG_SPEC_NAME   executable name           TLG_SPEC_ROOT   the port/ folder
#   TLG_SPEC_ICON   .ico (Windows only)       TLG_SPEC_HIDDEN space-separated modules for --script
#   TLG_SPEC_TK     launcher script (Tk)
#   TLG_SPEC_QML    optional: the new launcher's folder (launcher-qml, PySide6 + QML), built as the beta launcher
#                   "$PORT_NAME (beta launcher)" into the same folder, sharing _internal with the Tk one
import ast
import os
import sys
from pathlib import Path

name = os.environ['TLG_SPEC_NAME']
root = Path(os.environ['TLG_SPEC_ROOT'])
icon = os.environ.get('TLG_SPEC_ICON') or None
hidden = os.environ['TLG_SPEC_HIDDEN'].split()
paths = [str(root / 'scripts'), str(root / 'launcher')]

# The benchmark's clean start save (launcher/benchmark.py reads it from _MEIPASS when frozen).
datas = [(str(root / 'tools' / 'scene-check' / 'start.save'), 'scene-check/start.save')]
# The shipped language packs and the menu text list (launcher/langpack.py: HERE / 'lang').
datas += [(str(path), 'lang') for path in sorted((root / 'launcher' / 'lang').glob('*.json'))]
# The known GPU problems for the report page (launcher/report.py: HERE / 'data' / 'known_issues.json').
datas += [(str(root / 'launcher' / 'data' / 'known_issues.json'), 'data')]

# PIL._tkinter_finder: PyInstaller's PIL hook drops PIL's tkinter link, and ImageTk (the home
# picture) then fails with "No module named 'PIL._tkinter_finder'" once Pillow is in the build env.
a = Analysis([str(root / 'launcher' / os.environ['TLG_SPEC_TK'])], pathex=paths, datas=datas,
             hiddenimports=hidden + ['PIL._tkinter_finder'], excludes=['PySide6', 'shiboken6'], noarchive=False)
exe = EXE(PYZ(a.pure), a.scripts, [], exclude_binaries=True, name=name, console=False, icon=icon,
          debug=False, strip=False, upx=False)
parts = [exe, a.binaries, a.datas]

qml = os.environ.get('TLG_SPEC_QML')
if qml:
    qml = Path(qml)
    # It runs the preparation scripts too (--script): every standard module they import comes along, found by reading them.
    standard = set()
    for path in [*(root / 'scripts').rglob('*.py'), *(root / 'launcher').glob('*.py')]:
        try:
            tree = ast.parse(path.read_text(encoding='utf-8'))
        except (SyntaxError, UnicodeDecodeError):
            continue
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                standard.update(alias.name for alias in node.names)
            elif isinstance(node, ast.ImportFrom) and node.module and node.level == 0:
                standard.add(node.module)
    standard = sorted(m for m in standard if m.split('.')[0] in sys.stdlib_module_names and m.split('.')[0] != 'tkinter')
    qml_datas = [(str(qml / 'Main.qml'), '.'), (str(qml / 'icon' / 'mirror_feather_c_256.png'), 'icon'),
                 (str(qml / 'fonts' / 'CormorantGaramond-wght.ttf'), 'fonts'), (str(qml / 'fonts' / 'OFL.txt'), 'fonts')]
    q = Analysis([str(qml / 'main.py')], pathex=[str(qml), *paths], datas=qml_datas,
                 hiddenimports=hidden + standard + ['tlg_run', 'PIL.Image'], excludes=['tkinter'], noarchive=False)
    qexe = EXE(PYZ(q.pure), q.scripts, [], exclude_binaries=True, name=f'{name} (beta launcher)', console=False,
               icon=str(qml / 'icon' / 'mirror_feather_c.ico') if icon else None, debug=False, strip=False, upx=False)
    parts += [qexe, q.binaries, q.datas]

COLLECT(*parts, strip=False, upx=False, name=name)
