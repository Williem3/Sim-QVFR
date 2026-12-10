# Assetto Corsa Competizione

[Back to the README](../../README.md)

## Must-knows

- **One-time setup first:** ACC's VR has to run through OpenComposite. Follow
  [ACC in VR through OpenComposite](../acc-opencomposite.md) (about five minutes: one file swapped in ACC's folder,
  easy to undo). The launcher's **Launch checks** tells you if it's missing.
- **Version 1.10.4** (Steam). Sim-QVFR draws the four views with ACC's own engine, changing a few things in ACC's code
  while it runs (nothing on disk), so it only runs on the version it was made for: on any other build, Sim-QVFR stays
  off, ACC runs as usual, and the headset and the launcher say so until a Sim-QVFR update.
- **Turn DLSS on in ACC's video settings** (NVIDIA RTX) for Sim-QVFR's DLSS: see [DLSS](#dlss). With ACC's DLSS
  off, Sim-QVFR runs without it and the headset says so.
- **Then pick Assetto Corsa Competizione** in the launcher's game list and click **Launch**. The launcher starts ACC
  in VR mode for you.
- **Eye tracking works** without any other tool.
- **On Pimax and Varjo,** Sim-QVFR puts the picture together itself in ACC (runtime composition is Le Mans Ultimate
  only).
- **Online play** is at your own risk: see [Online play and anti-cheat](online-play.md).

What works in ACC: the sharp area that follows your eyes, the headset menu, the performance overlay, the view crop,
the helmet overlay, resolution changes while you drive, sharpening, and Sim-QVFR's DLSS (below). Frame generation
isn't available in ACC yet.

## DLSS

With ACC's DLSS on in its video settings (its quality setting doesn't matter), Sim-QVFR runs it its own way:

- **Your side vision gets DLAA:** drawn at full size, DLSS only smooths it.
- **The sharp area gets DLSS** at the headset menu's **Focus views** mode (DLAA, Quality, Balanced, Performance).
- **Presets** for the sharp area and your side vision are in the headset menu too. They change while you drive: a
  preset change restarts DLSS for a moment (a short stutter).
- Sim-QVFR uses its own, newer DLSS for ACC (it changes nothing in ACC's folder), so the presets work.
- If Sim-QVFR's DLSS can't start, the headset says so and ACC's own DLSS runs as usual.

### For developers

`[experiment]` keys in `sim-qvfr.ini`, for measuring only (not for play):

- `acc_four_views_dlss=0`: ACC's own DLSS on every view, as its menu sets it.
- `acc_four_views_dlss_dll=0`: ACC's own DLSS DLL instead of Sim-QVFR's.
- `acc_bloom_rule=0`: the focus views' bloom as before 2.0.1.
- `acc_rendering_method=api`: the older API route (no game code changed), for comparisons.
- Focus as its own layer (Settings, Advanced; `[quad] focus_layer_on=1`, off by default): no full-size picture put
  together by Sim-QVFR. ACC's side vision goes to the headset as ACC drew it, and the sharp area goes as a second layer
  on top of it, which the headset's software blends in itself. Without it, Sim-QVFR builds each eye's picture at the
  focus density (a 140% focus density makes a 140% picture). With the helmet on, the picture is put together as before.
  Off by default because some headsets' software (outside Pimax's) shows it misplaced or with a coloured edge.
- `focus_layer_alpha`: how the sharp area's edge is handed to the headset. Unset (default), it's picked for the
  headset's software: 7 on Pimax, 8 elsewhere (SteamVR). Both send the sharp picture alone with Feather as its fade,
  so the headset blends it over its own side vision with no coloured fringe.
  9 sends the same picture not premultiplied, with OpenXR's flag for that set, for headset software that fades 7 and
  8 too dark or too light. 0-6 are for headsets that blend layers differently and for diagnostics; the log says which
  one is on.
  `focus_layer_edge` (percent) only applies to modes 0-2.

## What's different with Sim-QVFR

- **Both eyes' sharp areas meet where you look** (convergence), on the dash as well as down the track, with or without eye
  tracking (Sim-QVFR uses how far away what you look at is).
- **Bloom and lens flares** look as they do without Sim-QVFR.
- **Contact shadows are off** while Sim-QVFR runs: those small shadows came out differently in the sharp area than
  around it.
