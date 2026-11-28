# AGENTS.md: bringing a new game to Sim-QVFR

This file is for coding agents (Codex, Cursor, Copilot, Gemini, Claude Code and others) and for the people who drive
them. Its main use is a walkthrough: **taking a VR game Sim-QVFR doesn't support yet and giving it QVFR as a
community mod.** It is the one source of truth for how a mod is built. `CLAUDE.md` only points here. Read all of it
before writing code.

**Start from the demo.** `examples/demo-game` is a small open VR game of our own and `examples/demo-mod` a whole mod
for it: the game added to the launcher, recognised by its passes, and given QVFR at a fixed size at the D3D11 level
(README.md section 2). Build and run it once before your own game; its `demo_mod.cpp` is the template for a game that
renders each eye in a pass of its own.

**What "done" looks like for a new game:** the launcher lists and starts it, the game draws a sharp focus view and a
cheaper periphery for each eye, the two meet with no visible seam, and the overlay shows more GPU frame time than the
same scene without Sim-QVFR.

## 1. What Sim-QVFR is for

Sim-QVFR adds **Quad View Foveated Rendering (QVFR)** to VR games. Each eye's picture is drawn as two views:

- a **periphery** (the wide view): the whole field of view at a lower resolution, and
- a **focus view**: a small area at full or higher sharpness, in the middle of the view or wherever eye tracking says
  the player looks.

Sim-QVFR then blends each eye's two views into one picture and hands it to the headset's software.

**The goal:** give the player more GPU frame time with no loss they can see. Every feature below serves that goal, and
a mod is judged by it. A mod that saves frames but makes the picture shimmer, swim or double up has failed.

Sim-QVFR has two parts:

- the **core**: an OpenXR API layer (`sim-qvfr.dll`) plus the launcher;
- **game mods**: one DLL per game (`mods/<id>/sim-qvfr-<id>.dll`) that tell the core how that game draws.

The core owns everything that isn't game-specific. A mod supplies only what only the game knows.

## 2. The integration rule: work at the API layer, don't hack the game

**Build your mod on the graphics API and OpenXR, not on the game's own code.** In order of preference:

1. **OpenXR only.** Ask for four views (or two plus multi-view), locate them, and compose. This works when the game's
   renderer already draws any number of views it is given.
2. **The D3D11 (or D3D12) API level.** Watch and adjust the game's own API calls: render targets, viewports,
   constant buffers and draws. Use the core's shared services for this: `d3d11_hooks_*` (one set of context hooks for
   the whole process), `multi_view_shaders_*` (every vertex shader gets a twin that draws the focus view in the same
   pass) and `nvapi_*` (NVIDIA multi-view). Each eye's pass then also draws its focus view, so the game's CPU cost
   stays the same.
3. **The game's own code: not for a community mod.** Sim-QVFR's services for patching or hooking a game's code are
   its own mods' alone: a community mod asking for them (`extension("sqvfr.game_code", 1)`) gets null, and the
   game's log says so. If 1 and 2 truly can't work for your game, raise it with the maintainer.

**If your mod patches the game's code anyway** (its own code writing to the game's memory or exe, or hooking the
game's functions), it must say so in `mod.json`: `"patchesGameCode": true`. That is its tier, and it costs:

- the launcher shows a **Patches game code** pill in the Mods list and in Details, and the player must confirm a
  warning when approving the mod (the button reads *I Understand, Approve*);
- the core **never loads it while a game's anti-cheat runs**, whatever its signature or Allow online (there is no
  override), and offline the log and crash reports name the tier;
- it is never listed as verified or curated by Sim-QVFR;
- the core's own code services (`sqvfr.game_code`) stay Sim-QVFR's alone: the flag doesn't unlock them.

The "Never" list below still holds for public files, and the flag is no reason to reach for a patch: an API-level
mod keeps working across game updates and online. Leaving the flag out of a mod that patches game code misleads
players: don't.

**Why this order:**

- **Game updates.** An API-level mod keeps working when the game updates. A code patch breaks on every update, and the
  core then turns QVFR off for that build.
- **Online play and anti-cheat.** Patching or hooking a game's code is what anti-cheat looks for. API-level work
  touches only what any overlay or capture tool touches. Players get banned for this, so treat it seriously.
- **Relations with game makers.** Sim-QVFR stays welcome by not taking games apart.
- **One renderer for everyone.** Features in section 5 work in every game once the mod reports where the views are.

**Never:**

- write to the game's memory or exe, or hook its functions (your own code doing it is no better than the core's);
- inject into other processes, or load code from outside your mod's folder;
- disable, bypass or hide from an anti-cheat;
- put the game's code or data addresses (RVAs), offsets into its memory, or anything about its anti-cheat in public
  files (the repository, logs, issues), nor patch or hook its code.

**What may be in your (public) repository:** how the game *draws*, not its code. That doesn't help anyone cheat, and
it keeps mods reviewable (section 8):

- the game exe's hash (to tell builds apart);
- shader bytecode checksums (the DXBC hash RenderDoc shows);
- draw and pass patterns: bound targets, formats, sizes, sample counts;
- constant-buffer variable names, read through shader reflection;
- the OpenXR sizes and fields of view the layer hands the game.

**Recognise by bindings, with checksums only as a fast path.** A game update recompiles shaders; a mod that also
knows a pass by what it binds keeps working. Take values (cameras, eye index, render scale) from what the layer sees
(OpenXR, the constant buffers the game binds), never from the game's memory. Sim-QVFR's own Le Mans Ultimate support
works this way on builds it doesn't know: the model to follow.

**Stop and ask the human when:**

- the game has an anti-cheat (it runs online, or ships EasyAntiCheat, BattlEye or similar);
- a step seems to need the game's code or memory changed;
- a test needs the headset on (the human runs it, and tells you what they saw);
- the game is D3D12, Vulkan or OpenGL (below).

**D3D12 games:** the core's compositor and its DLSS-NR and FSR backends already run on D3D12, but the per-draw services
above are D3D11 only for now. For a D3D12 game, raise it with the maintainer before you start.

## 3. Triage a new game

Before writing code, find out, and write down for the human:

- **Graphics API:** D3D11, D3D12, Vulkan or OpenGL (which DLLs it loads; its settings files).
- **VR path:** OpenXR of its own, OpenVR through OpenComposite, or a VR mod. Sim-QVFR is an OpenXR layer: the game
  must reach OpenXR.
- **Engine:** Unreal, Unity, an in-house one. It tells you how the game lays out its eyes.
- **Stereo layout:** two passes (one per eye), instanced stereo (one pass, two views), or one double-wide target.
- **Views:** does it render any number of views OpenXR gives it? Then section 2's first option (OpenXR only) may be enough.
- **Anti-cheat and DRM:** see "Stop and ask" above.
- **Store:** its Steam app id and install folder, for `mod.json`.

The fit, best first: the game draws four views when asked (OpenXR only); the game's eye passes take a second view
(D3D11 multi-view); anything else (ask the human first).

## 4. The ladder: one step per test run

Climb one rung at a time. Each rung ends with a launch, and the log or the human's eyes saying it works.

1. **Identity.** `mod.json` with your game's entry (section 7, in place of the example's ATS and ETS2), the DLL
   from `examples/hello`. Add the zip, approve it.
   The launcher lists the game and starts it.
2. **The core loads you in the game.** The game's log says your mod loaded, and your `instance_created` logs a line.
   `has_qvfr` still answers 0.
3. **Quad views running.** `has_qvfr` 1, `qvfr_start`, and the four views drawn where the layout puts them
   (`host->view_rect` says where each view goes in your target: don't redo the layout's maths). Expect a
   fixed focus box in the middle. `examples/demo-mod` is this rung: with no frames recorded (`qvfr_take_frame` false),
   the core composes a box of the set size centred on each eye's view axis, so the mod only has to draw that part of
   the eye into the focus view.
4. **The focus box in the right place.** It sits where the periphery says it should, at every distance: convergence
   and depth agree (`qvfr_fixation_m` from `sqvfr::Fixation`: section 5's Convergence row; with the outline on, a near
   object sits inside both eyes' boxes), and moving the head doesn't make it swim.
5. **Focus matches the periphery.** Same exposure, colour, bloom, glare and fog in both. Post-processing that reads the
   whole screen is the usual culprit.
6. **Eye tracking.** The box follows the eyes (`wants_gaze`, `qvfr_set_gaze`).
7. **Live resolution.** Periphery and focus sizes change while playing (`qvfr_live_resolution`).
8. **The extras** in section 5: focus mask, crop, helmet, upscalers.

## 5. Features the core provides, and what your mod must supply

Each feature lights up only when the mod gives the core what the feature needs. The names below are `sqvfr::Mod`
methods (`mod.hpp`). Each one mirrors an entry of the C table in `mod_api.h`, and the comments there are the full
contract. Any method you don't override answers "the core's default".

| Feature | What the player gets | What your mod supplies |
| --- | --- | --- |
| **QVFR itself** | Four views drawn, two composed | `has_qvfr`, `qvfr_start`, then a frame each time: `qvfr_take_frame` / `qvfr_latest_frame` (where each view sits), `qvfr_note_views`, `qvfr_frame_end`. Report multi-view with `qvfr_multi_view`. A D3D11 game answers `qvfr_composable` 0 and `qvfr_compose_d3d11` 1 (Sim-QVFR's D3D11 compositor); with `qvfr_composable` left at its default nothing composes a D3D11 game and the headset shows the views as drawn. |
| **QVFR at the D3D12 level** (the game draws only its two eyes) | The same, for a D3D12 game whose engine can't be asked for four views | Render the focus views yourself (for example by re-drawing the game's own command lists into focus-sized targets) and hand the core their image: return a table from `focus_images` (`sqvfr::FocusImages`, `focus_images_table`). The core calls `start`, `set_gaze` and the live `set_*` entries, reads `focus_image` each frame and composes it with the game's eyes. Leave `has_qvfr` at 0. |
| **Live periphery and focus resolution** | Resolution changes while driving, from the headset menu or Auto-fit | Turn on `liveResolution` (section 7). Answer `qvfr_live_resolution` with 1, then apply `qvfr_set_live_layout` each time it's called. The game keeps the size it launched with; you draw into the part the new size needs. Only lowering works live; raising above the launch size waits for the next start. |
| **Focus area size and position** | The sharp box's size and offset, changed live | Apply `qvfr_set_live` (the focus box's share of the eye, width and height). |
| **Eye tracking** | The focus box follows the player's eyes | Answer `wants_gaze` with 1 and aim the focus views from `qvfr_set_gaze`. The core reads the tracker, applies the dead-zone, and makes both eyes' boxes meet where the eyes converge (convergence, next row). |
| **Convergence** (required for any game with near objects: a cockpit, a dashboard, hands) | Both eyes' focus boxes cover the same thing, near or far: the dash sits in both boxes, not in one eye's and beside the other's | Answer `qvfr_fixation_m` with how far away the player looks, in metres; the core turns both boxes to meet there (eye tracking or fixed). Don't measure it yourself: `sqvfr::Fixation` (`host->fixation_*`) reads your scene depth at the box's centre without stalling and smooths it. Start it on the game's device, each frame `request` with your scene depth, the left eye's rectangle in it, the box centre's pixel and tangents and your depth terms (`depth = a + b / z`, z in metres; a reversed infinite projection: `a = 0`, `b` = its near plane), then `frame_end`; answer `metres()`. 0 (or no answer) leaves the boxes parallel: correct only at infinity. Check it on rung 4: with the outline on, the dash sits inside both eyes' boxes. |
| **Foveated DLAA / DLSS (and FSR)** | DLAA on the periphery, DLAA or upscaling on the focus views | Your views need what the upscaler needs: colour, depth and motion vectors per view, and sub-pixel jitter. Apply `qvfr_jitter_views` to the cameras you draw with, and `qvfr_set_dlss` for the settings. `qvfr_target_sizes` reports render and output sizes. |
| **Focus mask and corner radius** | The focus views skip pixels outside the focus shape (a rounded box, or a free-form outline) | Turn on `focusMask` (section 7). Apply `qvfr_set_focus_mask` (the focus area and a margin): keep the focus views from rendering outside the area, for example with a depth mask drawn before the scene so its draws skip those pixels (early depth). Stay a margin outside the shape, so nothing that is shown, or that DLSS, sharpening or ambient occlusion read next to it, is lost. The rounding and the feather come with `qvfr_set_look`. |
| **View crop** | The game stops drawing the edges a helmet would hide | Turn on `fovCrop` (section 7). Nothing else when the game renders the field of view OpenXR gives it: the core narrows it. A game with fixed cameras has to apply the layout's `cropWidth` / `cropHeight`. |
| **Helmet overlay** (racing-style games) | A visor round the view, lit by the scene | Nothing: the core draws it over the composed eyes. Turn on `helmet` in your game's `features` (section 7) so the launcher offers it. |
| **CAS sharpening, feather, colour correction** | A crisper focus area, a soft blend at its edge, exposure, contrast and saturation | Turn on `sharpening` (section 7): it covers sharpening and colour correction. The feather is always on. Nothing else when the core composes (the default). If your game composes the views itself (`qvfr_composable` 0), these are yours to match. |
| **Headset menu, performance overlay, launcher tab** | Every core setting, live, in the headset; frame times | Nothing for the core's settings. Your own settings go in `settings.json` (section 7). |
| **Hang watch, logs, captures** | A dump when the game hangs; one log per game | `hang_watch_s` (seconds of no frames before it fires) and `host->log`. |
| **"Sim-QVFR is off" notice** | When your QVFR can't run on this launch (the game updated, or draws its frames in a way you don't follow), the headset says so once and the game looks as without Sim-QVFR | Pass through yourself (stop drawing anything of yours, leave the game's calls as it made them), then call `sqvfr::qvfr_off(host, reason, detail)`: `SQVFR_QVFR_OFF_GAME_BUILD` for a build you don't know, `SQVFR_QVFR_OFF_RENDERING` when a check of yours fails on the frames (`detail`: a short English line for the log). Only for the whole launch, not for a frame or a stretch that comes back. Check your gates without a game update: `[experiment] qvfr_off_test=1` in a development core makes `sqvfr::qvfr_off_test(host, SQVFR_QVFR_OFF_TEST_START)` true at your start; `qvfr_off_test=N` makes `sqvfr::qvfr_off_test(host, SQVFR_QVFR_OFF_TEST_RUNNING)` true N seconds after its first call (ask it once a frame). The `hello` example shows both. |

The less your mod does, the more of this works without extra code. The order to aim for:

1. a mod that identifies the game and leaves it alone (the example);
2. QVFR at a fixed size;
3. live resolution and eye tracking;
4. the focus mask;
5. the upscalers.

## 6. The ABI rules

- **C only across the boundary.** `mod_api.h` is plain C. `mod.hpp` is a header-only C++ wrapper that builds the C
  table from a class. Don't pass C++ types, STL containers or exceptions through the table.
- **One export:** `sqvfr_mod_entry(const SqvfrHost* host)`. Check `host->abi == SQVFR_ABI_VERSION`. Pick the game
  from `host->gameId` and return a table whose `gameId` is that game. Return null to refuse; log why first.
- **What's in the tables is for every mod.** Both tables also have an `extension` entry (a further table by name and
  version). Sim-QVFR's own mods use it for one game's features and Sim-QVFR's internals; those aren't in the SDK and
  aren't promised to anyone else. A community mod leaves the mod's `extension` at null (`sqvfr::Mod`'s default).
- **Append-only.** Both tables start with their own `size`. Read a host entry only when `host->size` covers it
  (`mod.hpp`'s helpers do this). The core does the same with yours. A breaking change is a new `SQVFR_ABI_VERSION`,
  and the core refuses a table of another version.
- **Sized structs.** Every struct passed by pointer starts with its own `size` too (the D3D11 observers, the frame
  record, the settings). Set it when you fill one (`sqvfr::sized<T>()`), read one only as far as its `size` covers
  (`sqvfr::read_sized`), and write into one the core hands you only as far as its `size` (`sqvfr::write_sized`).
  `mod.hpp`'s methods already hand you whole structs of your own build.
- **ABI 1 is frozen** (2026-11-25). What's in `mod_api.h` stays as it is: entries and fields only ever appended, none
  removed, moved or given a new meaning (the rule is at the top of `mod_api.h`). A mod built against ABI 1 keeps
  loading in every later Sim-QVFR that has ABI 1; a newer core's appends are there for you once you rebuild.
- **One mod per game, one game per process.** The callbacks you give the host (D3D11 observers, the hang watch) are
  the one mod's.
- **Threads:** table entries are called on the game's threads (frame end, the render thread). Don't block in them.
  Anything that observes D3D11 calls runs on the game's thread before its call goes on, and must not call the hooked
  functions itself.
- **Static C runtime.** A mod is loaded with only its own folder and System32 searched for DLLs, so link the runtime
  in. `sqvfr_add_mod` does this for you.

## 7. mod.json: your game, and your settings

**Your game.** A `games` entry with an `exe` adds a new game (schema: `schemas/mod.schema.json`):

```json
{
  "id": "spacesim-qvfr", "name": "Space Sim QVFR", "author": "you", "version": "0.1.0",
  "dll": "sim-qvfr-spacesim-qvfr.dll",
  "games": [{
    "id": "spacesim", "name": "Space Sim", "short": "SPC",
    "exe": "SpaceSim.exe", "steamFolder": "Space Sim", "exeFolder": "Binaries\\Win64",
    "steamAppId": "123456", "launchArgs": "-vr",
    "features": { "liveResolution": true, "helmet": false }
  }]
}
```

Two keys give your game its look in the launcher: `accent` (`"#rrggbb"`, its tab's colour until the player picks one)
and `icon` (a PNG in your mod's folder, up to 1024 x 1024 and 1 MB). Its Game tab then opens with your mod's card:
the icon, "Mod by <author>, v<version>" and your `source` link.

The `features` flags (all false unless you set them) decide what the launcher, the headset menu and the core offer
for your game. Turn one on only once your mod supports it:

| Flag | Offers |
| --- | --- |
| `liveResolution` | resolution changes while playing (else: at the next launch) |
| `helmet` | the helmet overlay |
| `fovCrop` | the view crop |
| `sharpening` | CAS sharpening and colour correction |
| `focusMask` | the focus mask (pixels outside the focus shape skipped) |
| `eyeOff` | one eye off, for a player who sees with one eye |
| `multiView` | NVIDIA multi-view rendering |
| `layerMultiView` | multi-view through the D3D11 layer alone (each eye's pass draws its focus view) |

Two more keys: `image` says how the core offers the game its views, so the launcher checks the right size
(`doubleWide`, the default; `eyeColumns`; `oneViewSize`; `separateViews`). `antiCheat` lists up to 4 anti-cheat
process names: while one runs, Sim-QVFR stays off in that launch and only logs (section 9).

The launcher lists the game once the mod is added, and the core loads your DLL when that exe starts OpenXR (after the
player approves it). Turn a feature on in `features` only once your mod supports it: the launcher and the headset menu
offer it from there. A mod can't take a game Sim-QVFR already has (its id or its exe), nor another mod's. An entry
with only an `id` (`{"id": "ats"}`) names a game Sim-QVFR has: your settings show on its tab.

**Your settings.** List them in `settings.json` (schema: `schemas/settings.schema.json`, every type in the demo mod's
`settings.json`). Up to 32 entries, shown in order on the Game tab's **Mod settings** card for the games in your
`mod.json`; values are saved in `[mod_<id>]` of `sim-qvfr.ini`. A bad entry refuses the whole file, and the card says
why.

| `type` | What it is | Its own keys |
| --- | --- | --- |
| `toggle` | a switch | `default` (true/false) |
| `choice` | 2 to 4 options in a segmented control | `options` (`value`, `label`), `default` |
| `slider` | a number dragged along a track, kept on its step and in its range (at most 1000 steps) | `min`, `max`, `step`, `default`, `unit` |
| `number` | an exact number typed in (no step limit) | `min`, `max`, `step` (default 1, or 0.01), `integer`, `default`, `unit` |
| `preset` | 2 to 4 options, each setting several other settings at once; shows **Custom** when the values match none. Not stored itself | `options` (`value`, `label`, `set`: `{ "key": value, ... }`) |
| `section` | a heading and a description over the entries after it, up to the next section; the player can close it | `label`, `help`, `collapsed` |
| `text` | static words, or with `"status": true` and a `key` a live line your mod writes (below) | `text`, `status` |
| `image` | a PNG of your mod's folder (512 KB and 1024 x 1024 at most), shown up to 200 px high | `file`, `caption` |

Every entry can also have `label`, `help` (the line under it), `tooltip` (shown on hover), and `show_if` / `enable_if`
naming another toggle, choice, slider or number with one of `equals`, `not_equals`, `in` (a list), `above`, `below`:
`"show_if": { "key": "mode", "equals": "fine" }`. A hidden entry isn't shown; a disabled one is greyed out with what
it waits for. A section's condition applies to every entry in it. Keys are a-z, 0-9 and `_`, up to 32; a section, a
static text and an image need none.

Read them in the mod with `sqvfr::setting_on(host, "key", default)`, `sqvfr::setting_choice(host, "key", "default")`,
`sqvfr::setting_float(host, "key", default)` and `sqvfr::setting_int(host, "key", default)`. A mod sees only its own
section. You get your default when the player never changed a setting, or when the core is too old to have this
service. Settings are read when the game starts, so a change applies at the next launch.

**Your game's tabs** (`layout.json`, schema `schemas/layout.schema.json`): for the game your mod adds (a `games` entry
with an `exe`), you design the tabs between Overview and Game, up to five, each named (`label`, up to 16 characters;
the top bar cuts names with … when the window is too narrow) and marked: `icon` square, circle, diamond or ring, and
`color` blue, red, green, orange or yellow (defaults by place). Keep names short (a word or two): with five tabs and long
names, a small window cuts every tab's name (its full name shows on hover).

```json
{ "pages": [
    { "id": "look", "label": "Look", "icon": "square",
      "cards": [ { "mod": "look" }, { "core": "resolution" }, { "core": "foveation" } ] },
    { "id": "diagnostics", "label": "Diagnostics", "icon": "circle",
      "cards": [ { "mod": "diagnostics" }, { "core": "overlay" } ] } ] }
```

- `{"core": "<id>"}` is one of Sim-QVFR's cards, exactly as on its own tabs (it still needs your `features`):
  `resolution`, `foveation`, `preview`, `gpu_regulator`, `color`, `game_lighting`, `view_helmet`, `rendering`, `fsr`,
  `dlss`, `dlss_nr`, `foveated_dlss`, `frame_generation`, `headset_menu`, `overlay`, `clock`, `vision`, `placement`,
  `hotkeys`. Sim-QVFR's own mods' `layout.json` (in their `mods\<id>\` folders) list them all: today's tabs.
- `{"mod": "<id>"}` is a `section` of your `settings.json` with that `"id"`: a card titled with its label.
- **What you can't change:** Overview, the top bar (Launch, the status, the crash badge), and the Game tab (launch
  checks, racing online, getting help, CPU, diagnostics, layers) are Sim-QVFR's on every game. A community mod's
  "Mod by" card, with its approval and "Patches game code" warnings, leads your first tab and the Game tab. A card that
  can't be placed (an unknown id, a Game tab card, a missing section, twice) is left out and named in your mod's
  Details > Technical details. Without `layout.json`, your game has Sim-QVFR's Picture and Headset tabs.

**Settings on a game you don't add** (`{"id": "ats"}` in your `games`): your sections can't go into a layout there.
Each `section` names its `"tab"` (`picture`, `headset`, `game`: the default) and shows on that tab as a card of its own,
headed **From <your mod>**; entries before your first section go on the Game tab. You can't change or hide Sim-QVFR's
settings.

**Reports from players** (`mod.json` `"issues"`): on your game's Game tab, Get help > Report an issue… opens a new
issue in **your** repository, never Sim-QVFR's, and saves the logs as a zip for the player to attach:

```json
"issues": { "repo": "you/your-mod", "template": "sqvfr-report.yml",
            "fields": { "what": "description" } }
```

`repo` defaults to your `source` link's GitHub repository. `template` is your issue form (copy
`templates/.github/ISSUE_TEMPLATE/sqvfr-report.yml`, which uses our keys as its ids: `what`, `files`, `version`,
`mod`, `game`, `headset`, `runtime`, `gpu`, `settings`, `crash`); `fields` maps our keys to your own form's ids. With no
form, the issue's body holds every field. Before naming your form, the launcher asks GitHub whether it is on your
repository's default branch (once a session); if it isn't, or GitHub can't be asked, the player gets the plain issue
instead of GitHub's own new-issue page. Long reports are trimmed to fit GitHub's link and say so; the zip has
everything. When the launcher found the last crash in Sim-QVFR's own core, the report goes to Sim-QVFR instead and
says why.

**Live status lines** (`mod_status.hpp`, optional and header-only, outside the ABI): `static sqvfr::Status status;`
then `status.set("frames", "QVFR on, 90 fps")` writes `status.json` beside your DLL, and a `text` entry with
`"key": "frames", "status": true` shows that line while the launcher is open (from the last run once the game has
closed). Call it when something changes, at most a few times a second, never per draw.

## 8. Packaging: what "Add a mod" accepts

A player adds a mod by dropping its zip on the launcher, or with **Settings > Mods > Add a mod…**. The zip must hold:

- `mod.json` (schema: `schemas/mod.schema.json`), with an `id` of a-z, 0-9, `_` and `-` (up to 32 characters), and
  its `source` and `license` (below);
- the DLL that `mod.json`'s `dll` names;
- optionally `settings.json`, your assets, and a `SHA256.txt` (lines of `<sha256>  <file>`; when present, every file
  must match it).

Put the files at the zip's root, or in one folder. Use one mod per zip, under 64 MB. `sqvfr_add_mod`'s
`sqvfr_mod_zip_<name>` target makes this zip for you.

**Mods are open source.** A mod's `mod.json` must link its source code and name its licence, or the launcher refuses
it:

```json
"source": "https://github.com/you/spacesim-qvfr",
"license": "MIT"
```

- `source`: an https link to the mod's repository (a host and a path). Players see it in Settings > Mods, with a
  **View source** button, and on the card that asks them to add the mod.
- `license`: the source code's licence, as an SPDX id (`MIT`, `Apache-2.0`, `GPL-3.0-only`).
- `sdk` and `abi`: the SDK version and mod ABI the mod was built with. `sqvfr_add_mod` writes them into the built
  mod.json, and the launcher's mods list shows them. Don't set them yourself.
- The repository holds everything needed to build the DLL you ship. The link is a promise the launcher can't check, so
  keep it true: players and reviewers rely on it.
- **Updates:** add an `updates` block (your repository and your release zip's name with a `*` for the version) and
  publish each version as a GitHub release of that repository with that zip. Players then update from Settings > Mods.
  README.md, "Publishing updates", has the steps and how to try one before publishing.

## 9. Trust: what players see

- A mod not made by Sim-QVFR runs **only after the player approves** that exact file in Settings > Mods. A rebuilt or
  updated DLL needs approving again, except when you sign it with the same certificate as the version the player
  approved (the approval follows your signature), and on your own machine in **developer mode** (nightly builds only;
  `README.md`): mods in the developer folder load without approval, offline only.
- It runs **in an online, anti-cheat-protected launch** only when the player also turns on **Allow online** for it,
  **and** the DLL carries a valid Authenticode signature of **your own**. Unsigned mods never run online.
- Sim-QVFR's own signature never covers your mod. Logs and reports label it "third-party".
- A mod with `"patchesGameCode": true` (section 2) never runs online at all, shows a **Patches game code** pill, and
  is approved only after the player confirms a warning.
- **Pick your own id.** The ids of mods Sim-QVFR ships (`scs`, `xplane`, `ace`, `lmu`, `rf2`) are reserved: Add a mod refuses a zip that
  uses one, and a file that isn't the package's own is never taken for first-party.

## 10. Building, testing and debugging

**Tools.** Use them offline only (below):

| Tool | For |
| --- | --- |
| **RenderDoc** | Frame captures on D3D11 and D3D12. The first tool: find the eye passes, their targets, viewports and cameras. |
| **PIX on Windows** | D3D12 GPU captures and timing (its GPU captures are D3D12 only); CPU timing for any game. |
| **NVIDIA Nsight Graphics** | Captures and GPU traces: where the frame's GPU time goes, pass by pass. |
| **NVIDIA Nsight Aftermath** | GPU crash and hang dumps (the core can write them in developer builds). |
| **The D3D11 / D3D12 debug layer** | API misuse while you develop (Windows' optional feature "Graphics Tools"). |
| **OpenXR layer tools** | The runtime's own tools and an OpenXR layer list, to check which layers load and in what order. |
| **Sim-QVFR itself** | Detailed logs, the performance overlay's frame times, and Diagnostics' "Next launch without QVFR" to compare. |

- **Never run a capture tool in an online or anti-cheat-protected launch.** Capture tools inject into the game, which
  is what anti-cheat looks for.
- **Captures can hang a game** (one hung at its menu under PIX). Capture offline, and keep a way back.


- Build and run the demo first (`examples/demo-game`, `examples/demo-mod`, README.md section 2), then your own copy of
  an example: add its zip through the launcher, approve it (or use developer mode), and check the game's log for its
  line. That proves your tool chain, packaging and trust steps before any rendering work.
- Then grow it one feature at a time (section 4's ladder). After each step, launch with **Game › Diagnostics › Next
  launch without QVFR** and compare: frames gained, and nothing visibly worse.
- Turn on **Detailed logs** for `SQVFR_LOG_DEBUG` lines. Check `host->log_debug_on()` before building costly ones.
- **A crash: yours or the core's?** Use the SDK's `symbols\` (README.md, "When it crashes") with your debugger or the
  crash dump: the faulting module tells you. A crash in your DLL is yours to fix; one in `sim-qvfr.dll` goes to
  Sim-QVFR with the dump and the session log. A fault in one of your entries is stopped and turns your mod off for the
  session (`mod: <id> faulted in <entry>` in the log). After a crash in your DLL the launcher sends players to your
  `source` link, and after two in a row it offers them a launch without your mod (README.md, "When it crashes").
- Keep a mod's own tests runnable without the game: pure maths in headers, tested on their own.
- **Measure before you change anything.** Capture a frame with RenderDoc and go pass by pass: which pass draws the
  eyes, at what size, into which target, with which cameras. Write down what you found before you write code.
- **Short headset runs, one question each.** "Is the box in the middle, sharp, and does it stay put when you turn
  your head?" is a good run. "Does it work?" isn't.
- **Common faults and their usual causes:**
  - the focus area brighter, darker or blurrier than around it: a screen-wide pass (exposure, bloom, tone mapping)
    sees only the focus view;
  - black wedges or edges at the box's border: the focus view's cameras or scissor don't match its projection;
  - the box swims or doubles: the eyes' boxes aren't converged (the core does this when you report the views it gives);
  - one eye wrong or swapped: the eye index of the pass;
  - flicker: a resource shared between the focus view and the eye, written by one and read by the other.

## 11. When working on this as an agent

- Follow sections 2 and 6 strictly. If a feature seems to need a code patch, stop and say so; don't write one.
- Keep public files free of game internals (section 2, "Never").
- Change one thing at a time, and say what the player should see change.
- Don't edit `mod_api.h` or `mod.hpp` in a mod. They are the core's contract: a change there is a change to
  Sim-QVFR, made in its repository.
