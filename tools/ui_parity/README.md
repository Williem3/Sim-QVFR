# UI parity kit

Proves that a change to the launcher's look kept every function. It drives a launcher build through its UI Automation
tree (`src/launcher/ui/accessibility.cpp`: every control and text element, AutomationId `ctl<Ctl>_<option>`) and records
what each page shows and what each setting control does; a later capture of the changed build is compared against it.
Test-only: nothing under `src/` depends on it.

```powershell
# capture a build (a folder with sim-qvfr-launcher.exe): about an hour for everything
powershell -ExecutionPolicy Bypass -File tools\ui_parity\ui_parity.ps1 -Capture -Build build\Release -Name after-spacing
# compare it with a baseline: exit code 1 when any function differs
powershell -ExecutionPolicy Bypass -File tools\ui_parity\ui_parity.ps1 -Compare -Before <root>\run-baseline-a -After <root>\run-after-spacing
```

`-Root` (default `E:\Development\ReverseEngineer\sim-qvfr-local\launcher-ui`) holds the runs, the stage and the
comparisons. `-Passes dumps,tab,languages,replay` picks passes; `-Games 3,7` limits a trial to those rail indices;
`-NoShots` skips screenshots; `-Seed` is the installed Sim-QVFR the settings and mods are copied from (only read).
`-Scale` (percent, default 150) is the scale the launcher draws at, whatever the display's: the kit tells its own launcher
process its DPI changed (WM_DPICHANGED, as a move to another monitor does), so a client size is always the same pixels
(1440 x 900 at 150%: 2160 x 1350) and captures made on different displays pair up. Windows' scale settings are never
touched; `-Scale 0` keeps the display's.

Faster: `-Parallel 6` runs the capture's parts side by side, each in its own stage under `<Root>\par\` with its own
launcher (English dark, English light, the replay, the languages in pairs), and merges them into the run: about 25 min
instead of 90. `-Quick -Since <git ref>` is for rounds in between: English at 1440 x 900 only, the replay, and only the
languages whose `lang\<code>.ini` changed since that ref; the final proof stays the full capture. The Tab walk takes the
foreground and the keyboard for a few minutes, so it runs only with `-Interactive` (with the PC left alone for it).

Never a game: each launcher the kit starts is shown without the keyboard focus (a key typed for another window never
reaches it: its Return is Launch), a watchdog stops at once any process it starts and `capture.md` lists it, Launch is
never pressed, and the Tab walk (the one pass that brings its window to the front) waits while a game runs.

## What a capture does

1. **Stage** (`<root>\stage`, the same folder every run, so the paths the launcher draws match): the build's launcher,
   layer, `lang\`, `helmet\`, `vulkan\`; the installed Sim-QVFR's `mods\` (not its `.backup`/`.update`); the installed
   `sim-qvfr.ini`, `games\*.ini`, `runtime.ini` and `sessions\` as the seed (`run-<name>\seed`, with `update_check=0`
   and the test mod approved); and `fixture\parity-mod`, a mod for its own game with five tabs of its own (`layout.json`:
   Picture's and Headset's places and ModTab3..5) and every kind of mod setting, with a stand-in DLL (the launcher only
   hashes it). The stage's settings are put back from the seed before each launcher start.
2. **Dumps** (`dumps\<lang>-<theme>\<state>.jsonl`, English light and dark and the ten other languages dark, at
   1440 x 900 client DIPs): every element in reading order: AutomationId, the Ctl enum's name (`ctl-names.json`),
   control type, name, help text, toggle state, range value|min|max, selected, value. Geometry (rectangles,
   IsOffscreen) goes to `geometry\` and never fails a compare. States: every game on the rail x every top tab x every
   page of its strip; on each page every More opened (one at a time) and every card's ⋯ menu; per game the profile
   menu and the panels (Manage profiles, About, Settings and each mod's Details in it, the game's colour menu and
   the Colour panel, Report an issue). The tree lists only what shows (the last frame's hits), so each state is read
   from the top, then a screenful further down at a time ({"scrolled":N} lines between). Card menus in English only.
3. **Tab order** (`dumps\en-dark-tab\<state>.txt`): the focused element after each Tab on every page and panel,
   until it comes round, or until a native field (Report an issue's description) takes the keyboard. The only time
   the test window comes to the front (keys are posted to it, never typed).
4. **Screenshots** (`shots\<lang>-<theme>-<w>x<h>\<state>__sNN.png`): pages and panels at 1024 x 768, 1440 x 900 and
   1920 x 1080 (client DIPs; the window sits off screen, captured with PrintWindow), each screenful down the page by
   the mouse wheel; Mores and menus at 1440 x 900; zh-CN, de and ru at 1440 x 900 dark. Names are stable, so before
   and after pairs line up.
5. **Replay** (`replay\replay.jsonl`, English dark, fresh seed): on every page (its Mores opened) and in About and
   Settings, each switch on and back, each slider to its min, max and back, each segment's options and back, each
   pop-up's items (the profile menu's too) and back, the card menus' Reset this card…, and a short list of setting
   buttons (`$ReplayButtons`). After each action, once the tree settled and the ini files stopped changing: the
   SHA-256 of `sim-qvfr.ini` and `games\*.ini`, and the tree's changed lines. A sheet that opens is recorded and
   cancelled with Escape; a panel opened is closed. `replay-skipped.txt` lists every control not acted on and why.

Never pressed (`$Denylist` in `ui_parity.ps1`): Launch, Ko-fi, Discord and other links, the update check, download,
install, restore, Report an issue's send and Export logs, the logs folder, adding, removing, approving or updating
mods, profiles' Delete, Share, Paste, Save, Use, the OpenXR layers list and Apply/Revert, Choose… file pickers,
Run with anti-cheat, launch checks' fixes, LMU's In-game settings (the game's own files), catching a hotkey, the
Developer tab's switches, Find a setting, the undo bar's Undo (it shows for 8 s: pressing it would depend on timing),
and navigation (tabs, pages, Mores, panels: the explorer does those). Each
launcher started is killed by its process id (Close would hide it to the tray).

## Compare

`compare-<before>-vs-<after>\summary.md`: dumps (with Tab orders) and replay file by file, any difference a FAIL
listed in `report.txt`; geometry counted only; screenshots pixel by pixel, a changed pair written to `shots\` as
before | after | changed pixels in red (identical pairs are counted, not written).

What is compared is function, not where it showed. A dump is read a screenful at a time, so a change to heights (a
label that wraps, a taller control) moves where each screenful starts: the same controls fall into other screenfuls,
repeat across two, and the texts (`kText_N`, `kNone_N`, numbered by what shows) renumber. So each state's screenfuls
are merged before comparing: every line once, in the order first seen, the `{"scrolled":N}` markers dropped and the
text keys unnumbered. Tab orders are compared as they are. The replay is compared step by step on its page, action,
control, argument and the ini files' hashes after it; its tree changes (what else showed after the action, which also
depends on the screenful) go to `replay-tree.txt` as information, compared as sets with the text keys unnumbered.

## Normalised

Dates, clock times and run folder names in names, help and values (`Norm.Rules` in `UiParity.cs`), and in the
replay's tree changes the undo bar (its text and Undo: it shows for 8 s after a change). Settings is read once its online
part (More games from Sim-QVFR, the mods index) stopped changing; a change to that index between two captures shows
in panel-settings and is not the launcher's doing. `capture.md` lists what matched.
