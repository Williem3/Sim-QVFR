ACC graphics profiles for the settings resilience test run
==========================================================

The test run, in order (files in the package root, ACC closed before each): 1 - Launch DLSS on, 2 - Launch DLSS off FXAA, 3 - Launch FSR, then 9 - Restore my ACC settings.

Close Assetto Corsa Competizione first (both scripts refuse while AC2-Win64-Shipping.exe runs).

  backup-and-switch.cmd <profile>   The first time, your own Documents\Assetto Corsa Competizione\Config\menuSettings.json
                                    is kept as menuSettings.user-backup.json next to it (never overwritten later).
                                    The profile is then made from that backup, with only its keys changed, and
                                    written over menuSettings.json. No name: the list.
  restore-mine.cmd                  Your backup copied back over menuSettings.json (the backup stays).

Profiles (each changes its keys in graphicOptions and customGraphicOptions, wherever the key is there):
  mine-skip-intro   your settings
  dlss-off-taa      dLSSEnable=false, aMDFSREnable=false, isAATemporal=true
  dlss-off-fsr      dLSSEnable=false, aMDFSREnable=true
  dlss-off-no-aa    dLSSEnable=false, aMDFSREnable=false, isAATemporal=false, temporalUpsampling=false,
                    antiAliasingQuality=0
  dlss-on-res80     resolutionQuality=80
  dlss-on-pd120     pixelDensity=1.2
  launch-1          dLSSEnable=true, aMDFSREnable=false                    (1 - Launch DLSS on.cmd)
  launch-2          dLSSEnable=false, aMDFSREnable=false, isAATemporal=false (2 - Launch DLSS off FXAA.cmd)
  launch-3          dLSSEnable=false, aMDFSREnable=true, aMDFSRQuality=1    (3 - Launch FSR.cmd)
  one-step-down     every quality key at 3 set to 2 (viewDistanceQuality, antiAliasingQuality, shadowQuality,
                    postProcessQuality, textureQuality, effectsQuality, foliageQuality, foliageLodQuality,
                    shadowDistanceQuality, volumetricFog), mirrorQualityLevel 4 -> 3, bloomQuality 5 -> 4;
                    gfxPreset left alone

Every profile also sets skipIntroSequence=true and pre-selects Monza practice in the single player menu for the season
that menu has selected (singlePlayerSeason): seasonGameMode.<season>="Practice", globalSeasonTrackName.<season>="monza".
ACC still opens in its menu: start the session there.
