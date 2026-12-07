@echo off
rem Opens the new launcher from source (.venv: see README.md)
cd /d "%~dp0"
start "" ".venv\Scripts\pythonw.exe" main.py
