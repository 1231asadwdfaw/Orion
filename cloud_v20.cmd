@echo off
python "%~dp0cloud_version.py" 20
if errorlevel 1 (
  pause
  exit /b 1
)
