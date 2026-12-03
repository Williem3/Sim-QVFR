@echo off
rem Puts your own ACC settings back: your backup (menuSettings.user-backup.json) over menuSettings.json. ACC must be closed.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0acc-profiles\acc-profiles.ps1" -Restore
pause
exit /b %errorlevel%
