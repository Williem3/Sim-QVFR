@echo off
rem ACC graphics profile for a Sim-QVFR test run: backup-and-switch.cmd <profile>  (no name: the list)
rem The first time it keeps your own menuSettings.json as menuSettings.user-backup.json. ACC must be closed.
if "%~1"=="" (
  powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0acc-profiles.ps1" -List
  echo.
  echo Usage: backup-and-switch.cmd ^<profile^>
  pause
  exit /b 1
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0acc-profiles.ps1" -Switch "%~1"
set code=%errorlevel%
pause
exit /b %code%
