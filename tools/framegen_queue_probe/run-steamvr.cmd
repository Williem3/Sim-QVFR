@echo off
rem Sim-QVFR queue probe on SteamVR's OpenXR runtime: names that runtime for this window only (XR_RUNTIME_JSON),
rem switches the PC's other OpenXR layers off for this window only, and changes nothing on the PC.
setlocal
title Sim-QVFR queue probe - SteamVR
cd /d "%~dp0"
echo.
echo  Sim-QVFR queue probe on SteamVR's OpenXR runtime
echo  ==================================================
echo  About one minute of test pictures in the headset. Nothing on this PC is changed: SteamVR's
echo  runtime is used for this window only, and other OpenXR layers are switched off for this window only.
echo.
echo  Before you start: The headset connected and switched on. SteamVR starts by itself if it is not running: let it. Close every game.
echo  Put the headset on, then press a key here.
echo.
echo  What you will see, in this order:
echo    1. BLUE, about 12 s: a white bar sliding left to right, a counter counting up in the middle.
echo       Steady and smooth is right. In the second half it may stutter: the test slows the
echo       graphics card down on purpose.
echo    2. GREEN, about 18 s: the same picture. Twice it freezes for about 3 s: that is on purpose.
echo    3. ORANGE, about 12 s: the bar moves in small even steps, the counter counts at half speed.
echo  Wrong in any colour: flicker, black frames, the bar jumping back. Note what you saw, and in which colour.
echo  Between the colours the headset may show SteamVR's own grey waiting room for a few seconds.
echo.
pause
"%~dp0framegen_queue_probe.exe" --runtime steamvr --no-implicit-layers --results "%~dp0results" --tag steamvr
set "probe_exit=%errorlevel%"
echo.
if not "%probe_exit%"=="0" (
  echo  The probe ended early: the lines above say why.
) else (
  echo  Done. The two VERDICT lines above are the answer.
)
echo  Everything it measured is in the folder named on the last lines above, under
echo  %~dp0results
echo  Send that folder back, with what you saw in each colour.
echo.
pause
