@echo off
rem Puts your own ACC settings back (menuSettings.user-backup.json over menuSettings.json). ACC must be closed.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0acc-profiles.ps1" -Restore
set code=%errorlevel%
pause
exit /b %code%
