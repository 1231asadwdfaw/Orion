@echo off
python "%~dp0cloud_version.py" 23B
if errorlevel 1 (
  pause
  exit /b 1
)
