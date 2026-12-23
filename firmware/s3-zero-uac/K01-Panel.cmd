@echo off
setlocal
cd /d "%~dp0"
python -B k01_panel.py %*
if errorlevel 1 pause
