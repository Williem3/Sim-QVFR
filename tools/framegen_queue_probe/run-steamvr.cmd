@echo off
rem Sim-QVFR queue probe on SteamVR's OpenXR runtime. It names that runtime for this window only (XR_RUNTIME_JSON),
rem switches the PC's other OpenXR layers off for this window only (those that can be switched off), and changes
rem nothing on the PC. --wearer-present is passed only by this file and run-pimax.cmd.
setlocal
title Sim-QVFR queue probe - SteamVR
cd /d "%~dp0"
echo.
echo  Sim-QVFR queue probe on SteamVR
echo  ================================
echo  About a minute of test pictures in the headset. Nothing on this PC is changed.
echo  SteamVR is used for this window only. Other OpenXR add-ons are switched off for this window
echo  only, where they can be switched off.
echo.
echo  Before you start:
echo    - For a Pimax headset, Pimax Play must be running. The headset is connected and switched on.
echo    - Close every game. SteamVR starts by itself if it is not running: let it. You can close it again afterwards.
echo    - If SteamVR asks whether it should become the OpenXR runtime, answer No.
echo    - Put the headset on, then press a key here.
echo.
echo  What you will see, in this order. Each colour has a white bar that slides to the right and
echo  starts again at the left every few seconds (that is right), and a counter in the middle.
echo    1. GREEN, about 20 s. Twice the picture stops for about 3 s: that is on purpose.
echo    2. ORANGE, about 12 s. The bar moves in small even steps, the counter counts at half speed.
echo    3. BLUE, about 12 s.
echo  In the second half of each colour the test slows the graphics card down on purpose, so some
echo  stutter there is expected. Between the colours the headset may show SteamVR's own waiting
echo  scene for a few seconds. After each stop, and at each new colour, the bar and the counter
echo  go on from another place: that is right too.
echo  Wrong in any colour: flicker, black frames, the bar jumping back before it reaches the right.
echo  Note what you saw, and in which colour.
echo.
pause
"%~dp0framegen_queue_probe.exe" --runtime steamvr --wearer-present --no-implicit-layers --results "%~dp0results" --tag steamvr
set "probe_exit=%errorlevel%"
echo.
if not "%probe_exit%"=="0" (
  echo  The probe ended early. The lines above say why.
) else (
  echo  Done. The line starting with VERDICT above is the answer.
)
echo  Everything it measured is in the folder named on the last lines above, inside
echo  %~dp0results
echo  Send that folder back, with what you saw in each colour.
echo.
pause
