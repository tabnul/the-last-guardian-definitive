@echo off
rem Builds the test exe: dist\The Last Guardian\The Last Guardian.exe (PyInstaller, launcher.spec). Needs pyinstaller in .venv.
cd /d "%~dp0"
".venv\Scripts\python.exe" -m PyInstaller --noconfirm --clean --log-level WARN --distpath dist --workpath build launcher.spec
