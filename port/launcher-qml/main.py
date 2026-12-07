# main.py : the new launcher (python main.py). Settings, Play and the developer tools work through the port's own launcher code (backend.py).
#   --shots DIR : saves pictures of the three views (main, developer tools on, advanced settings) and quits
#   packaged (PyInstaller, launcher.spec): "The Last Guardian.exe" in dist\, running the port folder above it
import sys
from pathlib import Path

# Test build: the exe runs the port folder of this checkout (port/), not a release package. The port's modules read sys.frozen once
# at import and would then look for out/ and scripts/ next to the exe, so the flag goes before any of them loads.
PACKAGED = bool(getattr(sys, "frozen", False))
if PACKAGED:
    sys.frozen = False
HERE = Path(getattr(sys, "_MEIPASS", Path(__file__).resolve().parent))

# The port runs its preparation scripts as "<python> script.py args" (tlg_run.python_command), and its in-game restart the
# same way with tlg_run.py: in the packaged launcher, sys.executable is this exe, so it runs them itself, without a window.
if PACKAGED and len(sys.argv) > 1 and sys.argv[1].endswith(".py"):
    import backend_paths  # noqa: E402  (puts the port's launcher/ and scripts/ on sys.path)
    import tlg_run  # noqa: E402
    sys.exit(tlg_run.run_script(sys.argv[1:]))

from PySide6.QtGui import QGuiApplication, QIcon  # noqa: E402
from PySide6.QtQml import QQmlApplicationEngine  # noqa: E402
from PySide6.QtQuickControls2 import QQuickStyle  # noqa: E402

app = QGuiApplication(sys.argv)
app.setApplicationName("The Last Guardian")
icon = HERE / "icon" / "mirror_feather_c_256.png"
if icon.exists():
    app.setWindowIcon(QIcon(str(icon)))
QQuickStyle.setStyle("Basic")      # the plain style, so every control can be drawn our way
# The title before a game folder is chosen (the game's own logo comes from its files): Cormorant Garamond, SIL OFL (fonts/OFL.txt)
from PySide6.QtGui import QFontDatabase  # noqa: E402
_font = QFontDatabase.addApplicationFont(str(HERE / "fonts" / "CormorantGaramond-wght.ttf"))
TITLE_FONT = (QFontDatabase.applicationFontFamilies(_font) or ["Georgia"])[0] if _font >= 0 else "Georgia"

import backend  # noqa: E402  (after the application: it starts threads that emit Qt signals)
launcher = backend.Launcher()
engine = QQmlApplicationEngine()
engine.rootContext().setContextProperty("launcher", launcher)
engine.rootContext().setContextProperty("titleFont", TITLE_FONT)
engine.load(str(HERE / "Main.qml"))
if not engine.rootObjects():
    sys.exit(1)

if "--shots" in sys.argv:
    from PySide6.QtCore import QObject, QTimer
    out = Path(sys.argv[sys.argv.index("--shots") + 1]); out.mkdir(parents=True, exist_ok=True)
    win = engine.rootObjects()[0]
    dev = win.findChild(QObject, "devSwitch")
    steps = [("main", lambda: None), ("developer", lambda: dev.setProperty("checked", True)),
             ("advanced", lambda: win.setProperty("advOpen", True))]
    def step(i=0):
        if i == len(steps):
            app.quit(); return
        name, act = steps[i]; act()
        QTimer.singleShot(900, lambda: (win.grabWindow().save(str(out / f"{name}.png")), step(i + 1)))
    QTimer.singleShot(1500, step)
code = app.exec()
del engine      # the window goes before the launcher object it reads
sys.exit(code)
