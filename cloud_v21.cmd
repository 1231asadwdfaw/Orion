@echo off
python "%~dp0cloud_version.py" 21
if errorlevel 1 (
  pause
  exit /b 1
)
