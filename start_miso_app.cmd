@echo off
rem Starts everything for the MISO web app:
rem   1. the MISO Hub (AI: Gemini) on http://127.0.0.1:8770   - its own window
rem   2. the bridge (holds COM7) and opens the web app at http://localhost:8765/
rem Close the bridge window, or press "Release COM7" in the app, before uploading sketches.
set "PYEXE=python"
where python >nul 2>nul || set "PYEXE=%LOCALAPPDATA%\Programs\Python\Python312-arm64\python.exe"
start "MISO Hub (AI)" /min "%PYEXE%" "%~dp0hub\miso_hub.py"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\servo_bridge.ps1" -Page miso_app.html -Open
