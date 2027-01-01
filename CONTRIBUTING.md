# Contributing to Sim-QVFR

This is the technical guide for developers working on Sim-QVFR. Players should start with the
[README](README.md): everything a player sets is in the launcher, so the ini keys below are for
development and diagnosis only.

Maintainers: how to build, package, sign and publish the stable releases, the nightly and Sim-QVFR's own game mods
is in [docs/RELEASING.md](docs/RELEASING.md).

Sim-QVFR is an `lmu_quadview`-style OpenXR layer for **Assetto Corsa EVO** that makes the game
render a wide low-resolution outer view and a sharp focus view per eye, to cut GPU and VRAM use. In any
other OpenXR app the DLL does nothing.

## How it works

The layer **changes how ACE renders**. It patches the game in memory, after checking the exe's
SHA-256 and code anchors. `[experiment] mode` in `sim-qvfr.ini` picks the rendering path:

- `views4`, **Quad View Foveated Rendering (QVFR)**: one ACE frame renders four views (the two
  outer eye views at `periphery_scale` and two focus views at `focus_density` over `focus_percent`
  of the FOV). The layer blends each focus view into its eye at the headset's native size, following
  the eyes when eye tracking is available. This is the launcher's default.
- `quad` and `two_loops` were **Two-Loop**, removed: an ini still set to either runs as `views4` (QVFR), with a
  log line, and the launcher reads it as QVFR.
- `off`: rendering unchanged. Only the log-only probes run.
- Experiments for diagnosis, not for driving: `focus_only`, `views3`, and
  `double_render`, which crashes ACE. The comments in `manifest/sim-qvfr.ini` describe each one.

With `probes=1` (the default), the layer also logs the views, swapchains and frame submission. It
puts log-only hooks on ACE's VR functions, which log call stacks and per-frame call order, and runs
a D3D12 trace. The launcher's QVFR setup writes `probes=0`. The reverse-engineering notes are kept
out of the repository, one file per game (`docs/recon-<game>.md`, listed in `.gitignore`).

### Games

Everything specific to one game is in `src/games/<id>/`: its identity (exe, builds, Steam id), its
addresses, and its QVFR engine code behind `GameAdapter`. The layer and the launcher only use
`src/games/game.h` and `src/games/adapter.h`. To add a game, start with
[src/games/README.md](src/games/README.md); `src/games/ace/` is the worked example.

### Features

**Cheeky Foveated DLSS** was removed in 2.0.1 (Sim-QVFR's own DLSS replaces it). What remains: the launch check for
Cheeky's `dxgi.dll`/`version.dll` loader left in a game folder, and Cheeky's OpenXR layer handled as a foreign layer.

**Performance overlay (`[osd]`, off by default).** A card in the headset view (`src/quad/osd.h`) shows
ACE's frame rate and pacing, its CPU and GPU time with their headroom and which one limits the frame,
VRAM, frame generation and eye tracking. The GPU time is the whole GPU's, from Windows' GPU engine
counters (`src/probe/gpu_load.h`), so the runtime's compositor and frame generation count too, split by
who used it. The CPU time includes ACE's busiest thread (`src/probe/cpu_load.h`) as well as the render
thread.

**Field-of-view crop (`[crop]`, QVFR only, off by default).** Narrows each eye's field of view before
ACE sees it (`src/quad/fov_crop.h`). The outer views shrink with the crop at the same pixel density, the
focus box keeps its size, and the headset shows black outside the crop. Live without DLSS; with DLSS the
outer views' pixels follow at the next launch.

**Helmet overlay (`[helmet]`, QVFR only, off by default).** Draws a helmet's visor opening around each
eye (`src/quad/helmet.h`), lit by the frame along each side. The package ships `assets/helmet/`
(installed to `layer\helmet`): `top.png`, `bottom.png` and `visor.png` with alpha. They're drawn into a
head-locked layer of their own that the headset composites after any frame generation, so the scene keeps
the FOV ACE rendered and any frame generation stays aligned. Only the bands the pieces draw on are
rendered and composited, at 2048 or, with `detail`, 4096 pixels a side. The log suggests the crop that
matches the images' opening.

## Build

### Requirements

- Windows 10 or 11, x64.
- **Visual Studio 2026**, or the free **Build Tools for Visual Studio 2026**, with the **Desktop development
  with C++** workload, including these components (check they're ticked in the installer):
  - MSVC v14.50 x64/x86 build tools,
  - a Windows 11 SDK,
  - **C++ CMake tools for Windows**: the CMake and **Ninja** the build uses.

Nothing else: MinHook and the OpenXR headers are vendored in `third_party/` (see `third_party/README.md`).
A separately installed CMake (3.24 or newer) works too.

**DLSS in LMU (optional): NVIDIA's DLSS SDK, local only.** DLSS in LMU builds only with NVIDIA's DLSS
SDK ([github.com/NVIDIA/DLSS](https://github.com/NVIDIA/DLSS)), which is **never committed or published**: its
licence allows it only in object code inside an application, so its headers, libraries and DLLs stay on your
machine. `.gitignore` ignores its folder and its files (`nvsdk_ngx*.h`, `nvsdk_ngx*.lib`, `nvngx_*.dll`) anywhere in
the tree, and `package.ps1` refuses a commit holding any of them. Put these files side by side in one folder, of the
same SDK release:
- `include\*.h` (the SDK's `include` folder),
- `nvsdk_ngx_s.lib` and `nvsdk_ngx_s_dbg.lib` (from `lib\Windows_x86_64\x64`),
- `nvngx_dlss.dll` (from `lib\Windows_x86_64\rel`: the release DLL, not `dev`),
- `LICENSE.txt`.

That folder is either `third_party\nvidia-dlss-sdk\` in your checkout (gitignored; CMake finds it there) or anywhere
outside it, given to CMake as `-DNGX_SDK_DIR=<folder>`. Without it everything builds and DLSS answers that it isn't
available. With it, the build copies `nvngx_dlss.dll` beside `sim-qvfr.dll`, as a release has it.

### Building

From any PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```
```powershell
powershell -ExecutionPolicy Bypass -File build.ps1 -Test
```

The first command builds Release into `build\Release`. The second also runs the offline tests.

Ninja needs Visual Studio's build environment (`cl.exe`, the SDK's headers and libraries on `PATH`, `INCLUDE`
and `LIB`), which an ordinary shell doesn't have, so `build.ps1` loads it itself (`tools\vs_env.ps1`):
- It finds Visual Studio with `vswhere`, runs `vcvars64.bat` and keeps what it changed in
  `%LOCALAPPDATA%\sim-qvfr-dev`, so later builds start in under a second.
- It configures `build\` with the `Ninja Multi-Config` generator on the first run.
- It builds and tests at normal priority: several builds often run at once, and a raised or lowered one makes them
  starve or crash one another.

Options:
- `-Filter lmu` runs only the tests whose names match.
- `-Target sim_qvfr_launcher` builds one target.
- `-Jobs 8` caps compiler jobs. `-TestJobs 8` independently caps CTest slots.
- [Managed offline verification](docs/VERIFICATION.md) selects related tests and records timings and failures.

A `build\` folder made by the Visual Studio generator is switched to Ninja: only CMake's cache
(`CMakeCache.txt`, `CMakeFiles\`) is removed, so `build\Release` keeps the development launcher's settings,
logs and profiles.

In a **Developer PowerShell for VS 2026** or an **x64 Native Tools Command Prompt**, the environment is
already there, and plain CMake works the same way:

```bash
cmake -S . -B build -G "Ninja Multi-Config"
```
```bash
cmake --build build --config Release
```
```bash
ctest --test-dir build -C Release -j 16 --output-on-failure
```

The Visual Studio generator (`-G "Visual Studio 18 2026" -A x64`) still works, but rebuilds more slowly.

On an 8-core, 16-thread machine:
- a clean build takes under a minute,
- a change to one source file rebuilds in 2 to 3 seconds,
- a no-op build takes under a second.

Ninja runs about one job per logical processor across the whole build. The big targets precompile the
standard and Windows headers.

### Tests

The offline tests (`tests/*_test.cpp`: hook stub, code patch, compositor, focus outline/cull/turn,
launcher settings and plan, layer hooks and quad flow, and others) are linked into one program,
`build/Release/sim_qvfr_tests.exe`, which runs one by name: `sim_qvfr_tests osd_test`
(`sim_qvfr_tests --list` names them all). Each test exits non-zero on failure. ctest runs them all side
by side, each as its own process, except for isolated timing tests. The hardware checks (`tests/*_check.cpp`) are in
the same program and not in the suite: `sim_qvfr_tests nvapi_stereo_check --timing`.

A new test is a `tests/<name>_test.cpp` whose entry point is `int SIM_QVFR_TEST_MAIN()` (or with
`int argc, char** argv`), added in `CMakeLists.txt` with `sim_qvfr_test(<name>_test tests/<name>_test.cpp)`.
Keep its helpers in an anonymous namespace: every test shares the one program.

Each test gets its own TEMP folder and log, under `%TEMP%\sim-qvfr-tests\`. The tests are one program
and not one each because Windows Defender checks every new executable on its first start, one at a
time: with an exe per test, the first suite after a build waited over a minute on those checks, and
Defender's machine-learned verdicts kept flagging one or another small test exe. The program links
deterministically, so a build that changes nothing it uses leaves it as it was.

### Packages

`package.ps1 -Version <version>` builds a release zip in `dist\` from a clean checkout of a commit,
after running every test. It needs the same Visual Studio setup and loads its environment the same way.
`packaging/README.txt` is the user guide that ships in the zip. Without
`-Version` it packages the release planned in `CMakeLists.txt` (`SIM_QVFR_RELEASE`), the one the
launcher's About pane names in a development build. Update that line when the next release is planned.
The whole release process, step by step (stable, nightly, mods, signing, the mods index), is
[docs/RELEASING.md](docs/RELEASING.md).

A test package for a headset run doesn't need that second build: `package.ps1 -FromBuild build -Version <name>`
(with the same `-NgxSdk` / `-FfxSdk` the folder was configured with) packages what `build.ps1` built and tested in
`build\`, in seconds. It refuses a folder whose binaries are newer than its last test run or whose last run failed,
writes a verification summary into `VERSION.txt`, makes no SDK zip, and is never used for a release.
For a build managed by `tools/verify.ps1`, run `tools/verify.ps1 -Stage integration` before packaging.
The package checks all batches and the staged copies. A targeted run cannot supply full coverage.

Every package says whether it has DLSS: `-NgxSdk <folder>` (the SDK folder above) builds with it and ships
`nvngx_dlss.dll` beside the layer, with NVIDIA's licence in `licenses\`; `-NoDlss` builds without it. The package
never carries the SDK's headers or libraries (`package.ps1` checks the zip), only its library compiled into
`sim-qvfr.dll`, the DLL and the licence. The DLL must be one of the SDK's release DLLs that `package.ps1` lists
(`$dlssReleases`, by git blob hash in github.com/NVIDIA/DLSS): never the development one (`dev`), which has the same
signature and version. For a newer SDK, add its `rel` DLL's blob hash there.

A release with DLSS goes out under NVIDIA's RTX SDKs licence as it stands, which grants the distribution itself
(section 1c: the SDK in object code inside an application). The rules for it:
- **Notify NVIDIA first** (developer.nvidia.com/sw-notification; the licence's supplement, section 4).
- **A text credit only, no NVIDIA logos or mark artwork.** The supplement asks for NVIDIA's written approval of each
  use of its marks (section 7.2c; no answer counts as not approved), and none has been given. The About page, the
  README and the release notes name NVIDIA and DLSS only to say what the software uses, with the trademark and
  "not sponsored or endorsed" lines. When NVIDIA answers, its answer replaces this rule.
- **NVIDIA's names stand on their own:** "Sim-QVFR uses NVIDIA DLSS", never "Sim-QVFR's DLSS" (section 7.3b).
- **No promotion with NVIDIA's name:** not in a release title, a banner or a post's headline.
- **If NVIDIA asks for a change or a removal,** make it at once: `-NoDlss` builds the same release without DLSS.

## The launcher

`build/Release/sim-qvfr-launcher.exe` opens a settings window and starts Assetto Corsa EVO in VR with
the layer for that launch only; nothing is installed or registered. It reads `sim-qvfr.ini` next to
it (the layer's settings, plus a `[launcher]` section), finds the game through Steam, and writes a run
folder under `logs/` with the layer's manifest, a snapshot of the ini and `launch.txt` (what it did). The
layer's log for that launch is `logs/session-<time>.log`.

**Launch checks** (`src/launcher/preflight.h`): the exe build (SHA-256, hashed in the background), Steam
running and ACE closed, Cheeky's `dxgi.dll` or `version.dll` loader left in the game folder, and OpenXR
Toolkit's Turbo mode with Sim-QVFR's. After a game update the layer refuses to patch, ACE runs unchanged, and the headset
shows a notice for the first 30 seconds.

**Profiles (`profiles\`, `[profiles]`).** Presets (Performance, Balanced, Quality) set only the
resolution, with a set per foveated mode. A saved profile is every key the launcher writes for the
picture, in `profiles\<name>.ini` (`src/profile/profiles.h`); the panels' places, hotkeys and OpenXR
layers are not in one. Share copies a profile as `QVFR1:` and base64 of only what differs from the
defaults; Paste takes in only a profile's keys.

**Updates (`src/launcher/update_check.h`, `src/launcher/install.h`).** `[launcher] update_check` (off by
default) asks GitHub's API for the newest release. Install (packaged installs only, not while ACE runs)
downloads the release zip, checks it against GitHub's SHA-256, unpacks it with `tar.exe`, checks every
file against `SHA256.txt`, then replaces the program files, keeping `sim-qvfr.ini`, files the release
doesn't have and files the user changed. Replaced files go to `update\backup-<old version>\`, everything
rolls back if a step fails, and the launcher restarts.

**Hotkeys (`[hotkeys]`, `src/input/hotkeys.h`).** Keys act while ACE has focus; wheel buttons are read
through DirectInput on a thread of the layer's own whenever one is bound (`src/input/pad_input.h`),
including D-pad hats. A wheel's menu directions act only while the menu shows. `[menu] hotkey_footer`
(on by default) lists them under the headset menu.

**OpenXR layer order.** The layer is loaded nearest the game. Every enabled implicit layer that can be
switched off per launch (OpenXR Toolkit, VectorXR, ...) is loaded below it instead, in registry order,
so nothing can change what ACE renders behind the layer's back. VectorXR frame generation stays on below
the layer for QVFR. Layers that cannot be moved are listed as
staying above.

```ini
[launcher]
; game_dir=K:\SteamLibrary\steamapps\common\Assetto Corsa EVO   (default: found through Steam)
; off_layers=XR_APILAYER_MBUCCHIA_toolkit                         (turned off for ACE)
```

`sim-qvfr-launcher.exe --dry-run` writes the run folder and prints the plan without starting
the game; `--launch` launches without the window. Steam must be running and ACE closed.

**Languages (`lang\*.ini`, `src/lang.h`).** English is compiled in; every other language is a loose
file in the release's `lang\` folder, picked on the About pane (`[launcher] language`: `auto` follows
Windows, `en`, or a file's code). The English text is the key: wrap shown text in `tr(L"...")`, a
sentence with values in `trf(L"Launch {game}", {{L"game", name}})` (never glue translated pieces
together: word order differs), a counted text in `trn(n, L"{count} game", L"{count} games", {{L"count", …}})`
(each language gives its own plural forms: Polish and Russian three, `pl.one`/`pl.few`/`pl.many`; never pick the form
with `n == 1 ?` in code), and an entry of a constexpr table in `I18N(L"...")`, translated with `tr()` where it shows.
Upper-case styles go through `lang::upper` (Turkish i → İ). Logs, report bundles and ini keys stay English. After changing text:

```
python tools/lang_extract.py --sync    # lang/_template.ini and every lang/<code>.ini in step
python tools/lang_extract.py --check   # exit 1 when out of step or a translation's {placeholders} differ
```

A line not translated yet shows in English; a translation whose placeholders differ from the English
is ignored (`lang_test` fails on any such line in a shipped file).

Every language but English started as a machine draft; players send fixes through the **Translation fix** issue
form (`.github/ISSUE_TEMPLATE/translation.yml`, label `translation`, no logs zip asked for). To apply one, find the
English line in `lang/<code>.ini`, change the translation under it, then run `--check`.

## Run without the launcher (registered layer)

For development you can register the layer instead, so that ACE loads it when started from Steam.
It then runs whatever `build\Release\sim-qvfr.ini` says, which may be the launcher's last
settings. For a log-only probe session, set `mode=off` and `probes=1` in `[experiment]` first.

1. Register the layer for your user (HKCU, removable):
   ```powershell
   powershell -ExecutionPolicy Bypass -File scripts\Register-ProbeLayer.ps1
   ```
   `-Machine` registers it in HKLM instead (run as administrator). Use that to order it against
   another machine-wide layer such as VectorXR.
2. Start SteamVR, then ACE from Steam as usual. Load a session in VR and drive for about a minute.
3. Quit ACE. The log is `build\Release\logs\sim-qvfr.log`.
4. Unregister when done:
   ```powershell
   powershell -ExecutionPolicy Bypass -File scripts\Unregister-ProbeLayer.ps1
   ```

To skip the layer for one launch, set `DISABLE_XR_APILAYER_SIM_qvfr=1`. Offline sessions only:
the layer patches game code, and Kunos validates content online.

## Tools

`tools/` holds Python helpers for the 101 MB exe: string cross-references (`xrefs.py`), function
disassembly with string notes (`disfunc.py`), chunk-to-entry resolution through chained unwind
info and incremental-link thunks (`func_entry.py`), RTTI vtable owners (`vtable_owner.py`),
struct-field displacement search (`disp_refs.py`) and callee labelling by referenced strings
(`label_callees.py`). `gen_launcher_theme.py` and `make_app_icon.py` generate the launcher's theme
header and icon.

## Code standards

Goal: a project a newcomer can read. These apply to new and changed code; don't refactor untouched code just to
meet them, but leave every file you touch a little clearer than you found it.

**Formatting**
- `.clang-format` at the root (4 spaces, 120 columns). Format only the lines you changed:
  `git clang-format development`. Never reformat a whole file in a feature/bugfix commit.
- C++20, MSVC `/W4 /permissive-`: no new warnings.

**Naming** (what the code already does)
- Functions, variables, files: `snake_case`. Types: `PascalCase`. Constants: `kPascalCase`. Members: trailing `_`.
- Namespaces: `simqvfr`, `simqvfr::layer`, `simqvfr::launcher`, and one per game (`acc`, `lmu`, ...).
- Names say what a thing is in full words (`focus_width`, not `fw`); abbreviate only the project's own terms
  (QVFR, MVR, DLSS, FG).

**Structure**
- One file, one job. New files stay under ~1,000 lines; when a change adds a lot to a file over ~2,000 lines, put the
  new part in its own file instead.
- Functions do one thing and stay short (aim for one screen, ~60 lines); split long ones when you change them.
- Game-specific code lives in `src/games/<id>/` only; shared code never checks a game id (use the adapter/mod
  interface).
- Headers: `#pragma once`, include what you use, declarations only unless it must be inline.

**Comments**
- Every file opens with a short comment: what it does and how it fits in.
- Comments say *why* (the reason, the game behaviour, the log line that proved it), not what the next line does.
  Keep them short and plain; put long investigations in the PR or a doc, not the source.
- No commented-out code and no dead code. Temporary diagnostics sit behind an ini key and are removed when the
  bug is closed.

**Safety and resources**
- RAII everywhere: `ComPtr` for COM/D3D objects, no raw `new`/`delete`, no manual Release.
- No exceptions across the OpenXR, D3D or mod boundaries; return and log errors.
- Validate everything from outside (game data, ini, mod tables, files) before using it; fail soft with a log line,
  never crash the game.
- Hot paths (per frame, per draw) don't allocate, log every frame, or take locks they don't need.

**Settings and magic numbers**
- No bare numbers with meaning: name them as constants next to where they're used, with the unit in the name
  (`kFadeMs`, `kMaxViews`).
- Every ini key is defined once, with its default and a one-line meaning; user-facing ones are documented in
  `manifest/sim-qvfr.ini`.

**Tests**
- Every bug fix comes with a test that fails without it, where the code can be tested offline.

## Licence

Contributions are under the project's [PolyForm Noncommercial License 1.0.0](LICENSE.md). MinHook and
the OpenXR headers keep their own licences ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)). NVIDIA's DLSS SDK
parts in releases are under NVIDIA's terms (the same file), and its licence forbids reverse engineering them: debug
DLSS through its API and NGX's log, never by disassembling `nvngx_dlss.dll` or the NGX library.
