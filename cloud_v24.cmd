@echo off
python "%~dp0cloud_version.py" 24
if errorlevel 1 (
  pause
  exit /b 1
)
