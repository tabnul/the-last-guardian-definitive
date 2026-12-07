# main.py : the new launcher (python main.py). Settings, Play and the developer tools work through the port's own launcher code (backend.py).
#   --shots DIR : saves pictures of the three views (main, developer tools on, advanced settings) and quits
#   packaged, two ways:
#     release: packaging/launcher.spec builds it as the beta launcher next to the Tk one, at the root of the release package
#              (out/ and scripts/ beside the exe, the port's Python frozen in): tlg_run treats it as the packaged launcher.
#     test:    launcher-qml/launcher.spec (build.cmd), dist\The Last Guardian\: runs the port folder of this checkout.
import sys
from pathlib import Path

import backend_paths  # noqa: E402  (finds the port; RELEASE: the exe sits in a release package)

PACKAGED = bool(getattr(sys, "frozen", False))
HERE = Path(getattr(sys, "_MEIPASS", Path(__file__).resolve().parent))
if PACKAGED and not backend_paths.RELEASE:
    # Test build: the port's modules read sys.frozen once at import and would then look for out/ and scripts/ next to the exe,
    # so the flag goes before any of them loads.
    sys.frozen = False

# Executable roles, as the Tk launcher's (tlg_launcher.main): the port runs its preparation scripts through the packaged launcher,
# and the in-game restart and the "Play" shortcut start the game through it. A release build is called "<exe> --script file",
# "<exe> --play"; the test build "<exe> file.py" (tlg_run then thinks it runs from source).
args = sys.argv[1:]
if PACKAGED and backend_paths.RELEASE and args[:1] in (["--script"], ["--play"], ["--clear-shader-cache"]):
    import tlg_run  # noqa: E402
    if args[0] == "--script":
        sys.exit(tlg_run.run_script(args[1:]) if len(args) > 1 else 2)
    sys.exit(tlg_run.main(args[1:] if args[0] == "--play" else args))
if PACKAGED and not backend_paths.RELEASE and args and args[0].endswith(".py"):
    import tlg_run  # noqa: E402
    sys.exit(tlg_run.run_script(args))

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
