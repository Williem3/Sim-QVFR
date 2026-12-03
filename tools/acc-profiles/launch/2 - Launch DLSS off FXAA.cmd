@echo off
rem Launch 2 of 3: ACC with DLSS off, FSR off, AA at FXAA.
rem Writes ACC's settings for this launch from your backup (menuSettings.user-backup.json, made once and never
rem overwritten), reads them back, then starts Sim-QVFR straight into ACC. Refuses while ACC runs.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0acc-profiles\acc-profiles.ps1" -Switch launch-2 -Start "%~dp0sim-qvfr-launcher.exe"
if errorlevel 1 pause
exit /b %errorlevel%
