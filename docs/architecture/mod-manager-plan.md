# Mod manager plan (short)

The full plan, with the reasoning, is the doc "Sim-QVFR mod manager plan":
https://claude.ai/artifact/J96YZDxfot26NXZDr3X7PE. This file is its summary in the repo, plus what each phase left in
the code.

How to release the nightly and the mods, step by step, is [docs/RELEASING.md](../RELEASING.md): this file says why.

## Goal

Sim-QVFR splits into a signed **core** and one **mod DLL per game**:

- The core is `sim-qvfr.dll` (the OpenXR layer, the compositors, the headset menu and overlay, the gaze) and the
  launcher.
- Each mod (`sim-qvfr-<id>.dll`) has its own manifest, its own ini and its own logs folder.
- First-party games use the same plugin path as community mods.
- The launcher gives each installed mod its own tab, and a mod can be updated on its own.

## Where this work lives: the nightly line

This work is **never merged into `development` or `main`** (the user's rule, 2026-11-24). It lives as its own
**nightly** line. From it come nightly builds for players who want to test, and for mod authors who want to build
against the SDK. The stable releases (1.2.x and on) don't change.

- **Branch.** Today the work is on `claude/mod-manager`, cut from development 58d60ae. It can be renamed to a
  long-lived `nightly` branch when the first nightly build goes out (the user's call).
- **Keeping it current.** Merge `development` into nightly regularly, never the other way and never by cherry-pick.
  Stable fixes then reach nightly testers, and nightly never leaks into a release.
- **Version.** `<release>-nightly`, set by hand with no date (Willie, 2026-11-30): `2.0.0-nightly (<short sha>)`, the
  release numbers from `SIM_QVFR_RELEASE` in CMakeLists.txt (2.0.0). The next signed nightly raises them
  (`2.0.1-nightly`); `publish-nightly.ps1` refuses a version whose tag `v<version>` exists already. Older nightlies
  carried a date (`1.2.4-nightly.20261129`); the launcher still reads those, and `2.0.0-nightly` is newer. A nightly
  build is told apart from a release in the About pane, the log header and the report bundle.
- **Not offered to stable players.** The shipped launchers' updater takes the highest GitHub release that has a
  `sim-qvfr-*.zip` asset (`update_check.cpp` `package_zip`). Its version compare reads only the leading numbers, and
  a tag with no numbers compares equal to every version, so it is kept if it comes first in the list. So:
  - a nightly published in the Sim-QVFR repository must **not** have an asset named `sim-qvfr-*.zip`. Decided
    (the user, 2026-11-24): nightly packages are named `sqvfr-nightly-<version>.zip`;
  - this matters for launchers already out there, so it can't be fixed in their code. It is a rule for how nightly
    builds are published.
- **The nightly launcher's own updater** follows the nightly channel only. It looks for `sqvfr-nightly-*.zip`, and
  offers going back to stable as an explicit choice. Built (2026-11-26): Settings > Release channel > Go Back to
  Stable… (nightly builds only) finds the newest `sim-qvfr-*.zip` release, checks it as the updater does
  (`trusted_download`, GitHub's SHA-256, each file against its SHA256.txt) and installs it with `dropOld`
  (install.h `plan_drop`): the nightly's own files stable lacks (its `mods\`) go into `update\backup-<nightly>\` with
  the files it replaces, so About's Go back (stable has it since 1.2.2) returns to the nightly. sim-qvfr.ini, profiles,
  logs and files the user changed stay; each game's `games\<id>\sim-qvfr-<id>.ini` is copied to the
  `games\<id>.ini` stable reads (the older one into the backup). A confirm sheet says Sim-QVFR's mods go and added
  mods stay unloaded.
- **Built (2026-11-24, cloud; not yet compiled on Windows):**
  - CMake `SIM_QVFR_CHANNEL` (`stable` default, or `nightly`), in `launcher_version.h` as `SIM_QVFR_CHANNEL`.
  - `update_check.h` `Channel`: `newest_release` takes the channel and matches only that channel's asset prefix
    (`sim-qvfr-` or `sqvfr-nightly-`). `compare_versions` orders nightlies by their release numbers
    (`2.0.1-nightly` after `2.0.0-nightly`), and still counts an older nightly's date as one more number. Tests in
    `launcher_install_test`.
  - `package.ps1 -Nightly`: version `<release numbers>-nightly` (no date), `SIM_QVFR_CHANNEL=nightly`,
    `SIM_QVFR_SCS_AS_MOD=ON`, `mods\scs\` staged, zip `dist\sqvfr-nightly-<release>.zip`, VERSION.txt
    says `channel: nightly`. With `-Sign` the mod DLL is signed too. A guard refuses any file under `mods\` that is
    not on the first-party list, in every package. A stable package is built with the switch off and has no `mods\`.
- **Settings and data.** A nightly install keeps its own folder. Its one-time migration (phase 2) works on a copy and
  never on a stable install's `sim-qvfr.ini`, so a tester can go back to stable.
- **Signing.** Nightly builds are signed like releases, by hand, or left unsigned. An unsigned nightly can't start
  a Run with anti-cheat launch (the launcher refuses one, and EAC refuses the DLL). That keeps nightly testers out
  of anti-cheat games unless a build is signed.
- **Semi-automatic publishing (the user, 2026-11-26).** Two kinds of nightly:
  - **Unsigned, automatic.** Every push to `feature/mod-manager` builds the nightly on GitHub's runner
    (`.github/workflows/nightly-package.yml`: `-NoDlss`, every offline test) and replaces the one rolling
    pre-release tagged `nightly-unsigned`, its assets named `sqvfr-unsigned-*`; the 14-day artifact too. For
    downloading by hand only: no launcher offers it (the update check skips that tag and matches neither prefix, a
    mod release needs a `mod-<id>-v` tag), and a nightly launcher installs only what Sim-QVFR signed.
  - **Signed, by hand: cutting a nightly.** On the maintainer's PC, SimplySign Desktop logged in, the change pushed:

    ```
    powershell -ExecutionPolicy Bypass -File tools\publish-nightly.ps1 -NgxSdk <DLSS SDK folder> [-DryRun]
    ```

    It refuses a dirty tree; builds the local `feature/mod-manager` commit (which must be on GitHub) in the stable
    configuration (tests) and as the nightly package (tests, Defender, `-Sign`): version
    `<release>-nightly`, refused when its tag is there already (raise `SIM_QVFR_RELEASE`, commit, push). It checks
    every signature (valid, the pinned thumbprint), writes release notes from the commits since the last `v*-nightly*` tag, picks the mods
    whose sources (or `src/mod_api/`, `src/engine/`) changed since it, prints the tags, assets and SHA-256s, and waits
    for `yes` typed in full. Then it pushes the tags and makes the pre-releases: `v<version>` (the package and the
    SDK zip) and `mod-<id>-v<version>` per changed mod. `-DryRun` stops before publishing and doesn't sign (no
    SimplySign login; `-SignDryRun` signs it too). Nightly launchers' Check for Updates and Settings > Mods offer only these.
  - **What a nightly launcher installs** (`install.h` `unofficial_binary`): the launcher, the layer and every mod DLL
    of a package, or a mod release's DLLs, must carry Sim-QVFR's own signature, or nothing is installed. Going back
    to stable is checked the same way (stable releases are signed).
- **SDK on nightly.** The ABI is `SQVFR_ABI_VERSION` 1, **frozen on 2026-11-25** (Willie's call, after the review
  below): from here it only grows by appending (the rule is at the top of `mod_api.h`), and a breaking change would be
  `SQVFR_ABI_VERSION` 2, an old mod then refused with a reason instead of crashing.

## Releasing one mod on its own (Willie, 2026-11-26; feature/mod-updates)

Five changes to LMU and one to ACC in development: ship only a new `sim-qvfr-lmu.dll`, offered by the Update button
of that mod; community mods the same, from their own repositories.

- **Each mod has its own version** (`src/games/<game>/mod.json` "version", 1.0.0 to start) and the oldest Sim-QVFR
  it needs ("minSimQvfr", 2.0.0 to start). The package keeps both (it stamps only "sdk") and names
  each mod's zip by its version; it refuses a first-party mod.json without them. The launcher won't add a mod, or
  update to a release, whose floor is newer than itself, and says which Sim-QVFR it needs.
- **`tools\publish-mod.ps1 -Mod <id>`** releases one first-party mod: the version must be new (raise it, commit, push
  first), the full nightly package is built and tested with DLSS, the mod's DLLs signed and checked, and after a typed
  yes the tag `mod-<id>-v<version>` and a pre-release with `sqvfr-mod-<id>-<version>.zip` are published. Notes: the
  commits since the mod's last tag that touched its sources, then the shared code built into every mod. The launcher
  side was there already (`src/launcher/mod_update.h`). `publish-nightly.ps1` tags a changed mod by its own version
  and leaves out one whose version is released already.
- **Community mods**: mod.json "updates" { repo (owner/name), asset (a zip's name with one * for the version),
  prerelease }. Check for Updates reads that repository's releases; Install downloads only from them, checks GitHub's
  SHA-256 and the zip's SHA256.txt (one of them must be there), reads it as Add a mod does, and keeps a backup for Go
  back. Never first-party.
- **Re-approval** (Willie deciding; `mod_trust.h kSignedUpdatesKeepApproval`, one constant to switch): an approval
  records the approved file's signer ([mods] <id>_signer); a changed file signed and trusted with the same
  certificate keeps the approval, Allow online included. Anything else is approved again; unsigned never runs online.
- **Trying an update without publishing**: developer mode's `[mods] developer_releases=<folder>` (nightly only)
  stands in for GitHub: `<folder>\<owner>\<name>\releases.json` (GitHub's JSON) and the assets under
  `<folder>\<owner>\<name>\<tag>\`. The SDK's `tools\make-dev-release.ps1` writes them. The demo mod names a
  repository, so its update flow can be shown with two of its own zips.
- **A Sim-QVFR install never touches mods\\** (2026-11-30, feature/per-mod-releases): installing a package over an
  install that has mods (its SHA256.txt lists files under `mods\`), and Go back to the package's backup, add, replace
  and remove nothing under `mods\`: each mod is installed and updated on its own. The new SHA256.txt keeps the old
  one's `mods\` lines, so the mods in place still count as the package's and Go Back to Stable still moves them into
  the backup (`dropOld` as before). The signature check (`requireSigned`) still covers every mod DLL the package holds.
  A new first-party mod in a package therefore reaches existing installs through Add a mod / its Update, not the
  package install.
- **The mods index** (2026-11-30): `sqvfr-mods-index.json`, the only asset of the rolling pre-release `mods-index`
  (never `sim-qvfr-*`, never GitHub's latest). Schema 1: `{"schema":1,"updated","mods":[{"id","name","game",
  "description","latest":{"version","tag","asset","url","size","sha256","minSimQvfr"},"history":[up to 5 older]}]}`.
  `tools\mods-index.ps1` reads GitHub's copy (none yet: an empty one), makes the release the mod's latest (the old one
  to the front of its history), checks it by the launcher's rules and uploads it with `--clobber`;
  `publish-mod.ps1` and `publish-nightly.ps1` call it after a real publish, and a dry run only writes the would-be
  index into the output folder and prints it. The launcher's Check for Updates reads it first (`mod_update.h`
  `fetch_mods_index`, at most 256 KB, `parse_mods_index`): each of Sim-QVFR's own mods is offered the newest release
  (latest or history) whose `minSimQvfr` this Sim-QVFR meets, and a newer one it doesn't says "<Mod> <version> needs
  Sim-QVFR <x>. Update Sim-QVFR first." Missing or unreadable: the releases list as before. The download is checked as
  before (the index's SHA-256, the zip's SHA256.txt, Sim-QVFR's signature on a nightly). The core refuses a mod whose
  `mod.json` floor is newer than itself at load (`mod_loader.h` `mod_needs_newer_core`, logged), with the launcher's
  comparison (`src/version_compare.h`); a development build ("dev") never.
- **GitHub vouches too** (Willie, 2026-11-30): a release found through the index is installed only once GitHub's own
  release of its tag gives that asset the same URL, size and `sha256:` digest (`mod_update.h` `check_against_github`);
  no digest or another one refuses the install. The SHA256.txt and signature checks stay.
- **Descriptions**: each first-party `mod.json` says "Williem3's (Honest) own mod for <game>" (SCS: both truck
  simulators); the index falls back to that wording. The SDK schema has an optional `description`.
- **Mods built on GitHub** (`.github/workflows/mod-build.yml`, `contents: read`, every action pinned by commit): started
  by pushing the tag `ci-mod-<id>-v<version>` on the commit to build. GitHub starts a `workflow_dispatch` only for a
  workflow on the default branch (main), which the nightly line never reaches; a tag push runs the workflow as that
  commit has it. The workflow refuses a tag whose mod isn't first-party or whose version isn't that commit's mod.json;
  `workflow_dispatch` stays for if it ever is on main. The tag is a trigger only: `publish-mod.ps1` deletes it here
  and on GitHub once the artifact is downloaded; it matches no launcher pattern (`mod-<id>-v`, `v*-nightly`,
  `nightly-unsigned`) and `nightly-package.yml` runs on branch pushes only. It builds the nightly package with every offline test (load_test aside, `-NoScan`), NVIDIA's DLSS SDK
  (310.9.1, NVIDIA/DLSS 3749594) and AMD's FidelityFX SDK (v2.4.0, 7539ae8, its `signedbin` DLLs) checked out at those
  commits, each file checked against its git blob, then laid out for `-NgxSdk` / `-FfxSdk`. Only one mod's zip is
  kept, as `sqvfr-unsigned-mod-<id>-<version>.zip` with `build.json` (`tools\mod-build-artifact.ps1`), an artifact
  for 30 days, never a release. `publish-mod.ps1 -FromCI [-RunId n]` pushes the tag (refused when GitHub has it on
  another commit; the commit must be on GitHub already), finds the push run of `mod-build.yml` on that tag and commit
  (or takes the run), waits, and uses it only if it succeeded, is `mod-build.yml` of Williem3/Sim-QVFR, was started by
  Williem3 and ran on this very commit; checks build.json and every file against the zip's SHA256.txt; signs the mod's DLLs
  (the pinned thumbprint), runs Defender's scan, writes SHA256.txt again and zips `sqvfr-mod-<id>-<version>.zip`;
  puts it into a copy of the newest signed nightly package (in `dist\`, or a `sqvfr-nightly-*` folder beside the
  checkout) and prints that launcher's path; then the same
  summary, typed yes, publish and index as `-Local` (still the default). `-ArtifactFolder` (dry runs only) takes the
  artifact from a folder, to try the path without a run.
- **Choosing games: a core-only nightly** (step 4, 2026-11-30). `package.ps1 -Nightly` zips the core only: no `mods\`,
  none in its SHA256.txt; each mod is still built, signed and zipped on its own (`sqvfr-mod-<id>-<version>.zip`).
  `-IncludeMods` puts them in the package too, for local test packages only (`publish-nightly.ps1` refuses it). An
  update over an install keeps its mods (step 1). On a nightly's first start, when `[mods] picked` isn't set and no
  first-party mod is installed, the **game picker** opens over the window (`src/launcher/game_picker.h`,
  `ui/game_picker_ui.cpp`): Sim-QVFR's own mods from the mods index, each with its game's tile, description, download
  size and badges (Found on this PC: the launcher's game detection; You used this: the stable release's
  `games\<id>.ini`). Nothing is ticked; Select Found Games ticks the found ones. Install goes through the index's path
  (GitHub's digest, SHA256.txt, Sim-QVFR's signature), one mod at a time with progress, a failure on its row with
  Retry; Skip for Now (or Esc) always; picked=1 after either. An install that already has mods sets picked=1 silently.
  The index unreadable: said, with Retry and Skip, pointing at Settings > Mods and Add Mod. **Settings > Mods** lists
  the first-party mods not installed under "More games from Sim-QVFR" (Install, and Go back when a backup is there),
  and Sim-QVFR's own mods now have Remove: `remove_first_party_mod` moves the folder into `mods\.backup` (Go back
  brings it), leaving `games\<id>\`; never while a game runs.
- **The installer** (step 6, 2026-11-30): `packaging\installer\sim-qvfr.iss` (Inno Setup 6), built by `package.ps1
  -Nightly -Installer` beside the zip as `sim-qvfr-setup-<release>.exe` (never `sim-qvfr-*.zip`: no update check takes
  it) and attached by `publish-nightly.ps1`; with `-Sign` the setup and its uninstaller are signed with the same
  certificate. A per-user install, no admin (`PrivilegesRequired=lowest`), into `%LOCALAPPDATA%\Programs\Sim-QVFR`,
  fixed AppId, Start menu shortcut, optional desktop one, uninstall entry in Apps (HKCU). It installs exactly the
  core-only package's files (its `sim-qvfr.ini` only where there is none), so the first start shows the game picker.
  An opt-in page copies a portable folder's settings (`sim-qvfr.ini`, `profiles\`, `games\`; never program files,
  mods or logs; the folder must hold `sim-qvfr-launcher.exe` or `sim-qvfr.ini`; `/COPYFROM=` for silent installs).
  Updates stay the launcher's (the folder is the user's own). The uninstaller removes everything in the install folder
  but, when kept (asked; the default, and silent; `/KEEPDATA=0|1`), `sim-qvfr.ini`, `profiles\`, `games\` and `logs\`:
  what an update added and `update\` and `mods\` go too. It never touches another folder. `tools\installer-check.ps1`
  checks it (file list = the package, silent install, use and update, uninstall, portable copy).
- **Test packages** (`package.ps1 -TestBuild`, never with `-Sign`, never published): CMake `SIM_QVFR_TEST_BUILD`
  compiles in a local stand-in for the index and mod releases, `test-releases.txt` beside the launcher, its first line a folder (its
  `sqvfr-mods-index.json` and `<tag>\<asset>`). Its installs skip GitHub's digest and the signature rule (a test
  package's mods aren't signed); the index's SHA-256 and SHA256.txt still hold, and the picker and Settings say
  TEST BUILD. Published builds have none of this code.
- **ACC is in `publish-mod.ps1`**: `src/games/acc/` and what its DLL builds from outside the shared code
  (`quad/d3d11_view_resample`, `probe/d3d11_capture`, `games/multi_view`).
- **`minSimQvfr` is plain release numbers** (2.0.0): `publish-mod.ps1` refuses `-nightly`, a date or any suffix.
  Versions compare by their numbers alone, so a nightly's date reads as a fourth number: `1.2.5-nightly.20261201`
  would refuse the 1.2.5 release itself. Every first-party mod needs 2.0.0 to start (Willie, 2026-11-30).

## Decisions

1. **Plugin ABI: a versioned C function table, wrapped in a header-only C++ class for mod authors.** We don't
   export the C++ `GameAdapter` class itself:
   - a C++ class ties every mod to our compiler and to the exact layout of `adapter.h`;
   - the core builds with the static CRT, so each DLL has its own heap and STL, and nothing but plain C can cross.
2. **Trust:**
   - *Official* means the Authenticode signer matches a certificate thumbprint pinned in the core. The core checks
     this inside the game process, before `LoadLibraryExW`, so it holds however the game was started.
   - *Community* means everything else. Nothing in `mod.json` can claim Official.
   - An anti-cheat launch loads Official mods only.
   - A community mod loads only after the user approves that exact file (its SHA-256 is stored in `[mods]`).
   - `package.ps1` signs only a fixed list of first-party files.
3. **First game through the seam: SCS Software's adapter** (ATS and ETS2), not ACC, which is being remade. LMU
   comes last.
4. **Mod authors and our launcher (Willie, 2026-11-25).**
   - **No launcher branding of their own.** The launcher always looks like Sim-QVFR's: it is what players learn to
     trust, a rebranded one is how a malicious mod would pass itself off as ours, and it keeps support and the
     licence clear. A mod brings its game's identity inside it instead (mod.json): the game's name, short name, art
     and accent colour, and on its Game tab "Mod by <author>, v<version>" with the mod's source / support link and
     its settings. Built (2026-11-26): a game entry's `accent` ("#rrggbb") colours its tab until the player picks a
     colour, its `icon` (a PNG in the mod's folder) and "Mod by <author>, v<version>" with its source link open its
     Game tab as the first card (pane_mods.cpp mod_game_card).
   - **Developer mode.** Local and explicit, never online, never in a stable build, always shown as on: a build
     folder trusted so each rebuild needn't be approved again. Built (feature/mod-dev-mode): `[mods] developer_mode=1`
     and `developer_folder=<a folder of mod folders>` in sim-qvfr.ini (mod_trust.h `developer_folder`); compiled into
     nightly builds only (`SIM_QVFR_NIGHTLY`); the core lists the games of the mods there and loads them from there,
     offline only whatever their signature or Allow online, labelled third-party ("from the developer folder"); the
     launcher's Mods screen says "Developer mode is on" and lists them under Developer folder, with no Approve, Allow
     online or Remove for them. Detailed logs stay the player's own switch.
   - **SDK self-test.** Each nightly package builds `examples/hello` from its own SDK zip, outside the repository, so
     the zip is proven to be all an author needs. Built: package.ps1 -Nightly refuses the package when it doesn't.
   - **A crash in a mod is its author's.** The core makes that plain and limits it: the crash report and report
     bundle name the module that faulted (the mod's DLL or ours) and the mod's id, version, author and source link,
     and the launcher sends players to that author; the core's calls into a mod's table are guarded, a fault logs
     "<mod> faulted in <entry>" and turns that mod off for the session; after two crashes in a row with a community
     mod loaded the launcher offers one launch without it. A crash in the core, or caused by a host entry, stays
     ours, so the report keeps the two apart. Built (feature/mod-crash-handling):
     - Fail-soft: `mod_api/mod_guard.h`. Every PluginAdapter entry and each callback a mod hands the host table (the
       D3D11 observers, Aftermath marker names, the hang watch's) runs under SEH. A fault stops: access violation,
       illegal instruction, divide by zero, a C++ exception leaving the mod; never a stack overflow or a breakpoint.
       Then the log says `mod: <id> faulted in <entry> (exception 0x... at <module>+0x...)`, adding "Sim-QVFR's own
       code" when the address is in sim-qvfr.dll. The mod is off for the session: its entries answer as if null, its
       callbacks are skipped. The entry point is guarded too. Its hooks into the game are not.
     - Attribution: `launcher/crash_blame.h`. After a crash the launcher reads, in order: a minidump since the launch
       (the game's crash reports, or `%LOCALAPPDATA%\CrashDumps\<exe>.<pid>.dmp`); Windows' Application Error record
       (event 1000) of the pid; the guard's log line. The module decides whose it was: a mod's folder (third-party by
       the core's verdict, or the developer folder) is its author's; sim-qvfr.dll and our own mods are ours; anything
       else is nobody's. A community mod's crash says "crashed in the mod X by Y", and a sheet links its `source`;
       ours keep Report an issue. The report's details get a "Last crash" line (runtime.ini `[last_crash]`).
     - Safe mode: `launcher/safe_mode.h`. It lives in sim-qvfr.ini `[safe_mode]` as `<game>_streak/_mod/_next`. After
       two crashes (or hangs) in a row with a community mod loaded, the sheet offers "Launch without it". That launch
       sets `SIM_QVFR_SAFE_MODE=<id>`, and the layer leaves that mod out (`mod_trust.h safe_mode_names`, never a
       first-party mod), so the game runs with Sim-QVFR only logging. A clean run clears the streak.
   - **Debug symbols.** Each nightly's SDK zip carries `symbols\` (built): stripped PDBs (public symbols and frame data)
     of the layer, the launcher and our own mods, at each binary's path in the package, so an author's debugger or a
     crash dump names our frames and shows when a bug is in the core. The package builds on a drive letter of its own
     (subst), so the PDBs name no folder of the build machine's user; sdk/README.md "When it crashes" says how to use
     them.

Layout on disk:

- `mods/<id>/`: code that an update replaces. It holds `mod.json`, `settings.json`, the DLL and the mod's assets.
- `games/<id>/`: user data that no update touches. It holds `sim-qvfr-<id>.ini` and `logs/`.
- `sim-qvfr.ini`: global keys only.

## ABI 1 review before the freeze (2026-11-25; frozen the same day)

**Outcome.** Willie chose to fix the four breaking items (1, 2, 3 with 4, and 5), then freeze ABI 1. Done on
`feature/sdk-finish`, one commit each, then the freeze:

- **Item 1 (sized structs):** every struct passed by pointer leads with `size`; one `d3d11_hooks_install` takes
  every observer (`SqvfrD3D11ObserversMore` and `d3d11_hooks_install_more` are gone); `SqvfrQvfrStart` points at its
  layout instead of embedding it; an array of `SqvfrView` is walked by its first element's size. `mod.hpp`'s
  `sqvfr::sized`, `read_sized`, `write_sized` and `sized_at` do the reading and writing.
- **Item 2 (patching first-party only):** `hook`, `unhook`, the `hook_*` steps, `module_base`, `code_*`,
  `vtable_slot*` and `readable` are a first-party host extension, `sqvfr.game_code` v1. The core marks a mod's own
  host table first-party before its entry runs (built-in games, and files the trust check took for the package's);
  a community mod, a developer-folder build or a mod's copy of a first-party table gets null, and one log line.
- **Items 3 and 4 (internals and one-game entries by name):** `SqvfrHost::extension` and `SqvfrMod::extension`
  (`mod_ext.h`, not in the SDK). Host side, first-party only: `sqvfr.aftermath`, `sqvfr.pass_census`,
  `sqvfr.diagnostics` (probes, frame parts, the capture arm, `request_game_exit`), `sqvfr.switches` (stock and car
  lighting), `sqvfr.multi_view_counters` (YEBIS, final blits). Mod side, asked for once at load: `sqvfr.road_focus`,
  `sqvfr.object_detail`, `sqvfr.car_lighting`, `sqvfr.copies_layout`, `sqvfr.game_image`, `sqvfr.dlss_nr`,
  `sqvfr.upscaler`, `sqvfr.adapter_qvfr`. `eye_off` stayed public (the `eyeOff` feature is for any game). Both
  tables were regrouped while they could still move.
- **Item 5 (layout maths):** `SqvfrHost::view_rect(host, view, targetWidth, targetHeight, out)` answers the
  compositor's own rect (the start layout, then each live one; eye columns or side by side); `sqvfr::view_rect` wraps
  it and the demo mod uses it. Not done, on purpose: `focus_tangents` (the box an unrecorded frame composes is
  `focusFraction` of the eye's tangent span, a definition rather than layout maths; it can be appended later) and
  trimming `SqvfrLayout` (Sim-QVFR's own mods convert it back to `Views4Layout` whole).
- **Item 12 (the rule)** is written at the top of `mod_api.h`, with item 9 (one mod per game) and item 6 (UTF-16
  paths, UTF-8 the rest). Items 7, 8, 10 and 11 remain documentation to do; none needs a break.

The review as written before the decision:

What in the mod interface (`mod_api.h`'s `SqvfrHost` and `SqvfrMod`, `mod.hpp`, `mod.json`, `settings.json`) looks
wrong, awkward or risky to keep forever, each with a recommendation. Breaking changes are cheap now (only Sim-QVFR's
own five mods and the SDK examples use ABI 1) and expensive after the freeze (`SQVFR_ABI_VERSION` 2 and every
community mod rebuilt).

1. **`SqvfrD3D11Observers` has no `size`.** It can't grow, which is why rF2 needed `SqvfrD3D11ObserversMore` and
   `d3d11_hooks_install_more`. Recommend: before the freeze, give it a leading `size`, fold `resolve`, `resolved`
   and `other_targets` into it, and keep one `d3d11_hooks_install`. Every struct passed by pointer should start with
   its size (as `SqvfrFocusImagesStart` does); `SqvfrQvfrStart`, `SqvfrLayout`, `SqvfrViews4Frame`, `SqvfrView`,
   `SqvfrLiveView`, `SqvfrDlssSettings` and `SqvfrNrSettings` don't either.
2. **Game patching services in the host table.** `hook`, `unhook`, `code_matches`, `code_write`, `code_redirect`,
   `vtable_slot`, `vtable_slot_replace`, `readable`, `module_base` and `hook_*` let any mod patch a game's code, which
   AGENTS.md forbids for community mods (and which anti-cheats look for). Recommend: the core gives them to
   first-party mods only (null in a third-party mod's copy of the table), so the rule is enforced, not just written.
   Revisit if a community game truly needs one.
3. **First-party and diagnostic internals in the public table.** `aftermath_*`, `pass_census_*`,
   `probe_set_observer`, `d3d11_capture_armed`, `frame_part_add`, `note_scene_frame`, `stock_wanted` /
   `set_stock_active`, `eye_off`, `car_lighting_bits`, and the YEBIS / final-blit counters of
   `multi_view_shaders_count` name LMU's and ACE's internals. Freezing them makes them promises forever. Recommend: a
   small, documented public core (logs, settings, paths, D3D11 hooks, multi-view shaders, NVIDIA multi-view, GPU load)
   plus an extension lookup, `const void* (*extension)(const char* name, uint32_t version)`, for everything else: a
   first-party mod asks for "sqvfr.aftermath" v1 and gets null when it's gone, with no ABI break.
4. **Game-specific entries in `SqvfrMod`.** `qvfr_set_focus_corridor` (road focus), `qvfr_set_object_detail`,
   `qvfr_car_light_costs`, `qvfr_copies_layout` (ACC's gates), `qvfr_game_image`, `qvfr_upscaler`, the regulator
   entries (rF2) and DLSS-NR's 20-field settings are one game's features. Recommend: the same: keep the generic QVFR
   entries in the table, and move one-game features behind the extension lookup in the other direction (the mod's
   `extension(name)`), so the core asks a mod for "sqvfr.road_focus" instead of carrying an entry for it.
5. **Mods re-implement the core's layout maths.** The demo mod copies `views4_rect_eye_columns` to find where its
   views go, and `SqvfrLayout` exposes engine internals (`layerFloor`, `secondViewRoom`, `secondViewBeside`,
   `sharedColumnWidth`) to do it. Recommend: a host entry `view_rect(view, targetWidth, targetHeight, out)` (and the
   focus box's tangents per eye, `focus_tangents(eye, out[4])`), and trim `SqvfrLayout` to what a mod can't get that
   way. Then a layout change in the core never silently breaks a mod.
6. **Two string encodings.** Paths come as `wchar_t*` (UTF-16), names and logs as `char*` (UTF-8). Workable, but
   say it in the header per field. Recommend: keep, and document "UTF-16 paths, UTF-8 everything else" in
   `mod_api.h`'s preamble.
7. **Answers and booleans.** Some entries return a query (`int32_t`, below 0 = the core's default), some 0/1
   (`qvfr_start`, `qvfr_take_frame`), some `bool`-like `int32_t` arguments. Recommend: keep (it works), and mark every
   entry in the header as "(query)", "(0/1)" or "(void)" so authors don't guess. `mod.hpp` already hides it.
8. **Threads and lifetimes aren't per entry.** AGENTS.md says "the game's threads"; the header doesn't say which entry
   runs on which thread, or how long a returned pointer must live (`qvfr_upscaler`'s badge, `focus_images`' table).
   Recommend: one line per entry in `mod_api.h` (thread, may block or not, pointer lifetime) before the freeze.
9. **One mod per game, one game per process.** The fail-soft guard and the host callbacks assume one mod in a process
   (`current_guard`). Fine today; recommend writing it down as a rule of ABI 1, so a future "two mods in one game"
   (an add-on mod beside a game mod) is a planned ABI 2 change, not a surprise.
10. **`mod.json`.** Recommend: add `"schema": 1` (as settings.json's own version) so the launcher can refuse a newer
    manifest cleanly; keep the `games[].id` rule (a-z, 0-9, `_`, `-`) and the reserved first-party ids; consider
    `games[].minNightly` (the oldest Sim-QVFR it needs), since `abi` alone can't say "needs the slider settings".
11. **`settings.json`.** Values are text in `[mod_<id>]` (sliders on their step). Recommend: keep; add a `"schema": 1`
    as above; reserve the type names `text` and `key` (a hotkey) for later instead of inventing new ones.
12. **The freeze rule itself.** Recommend writing it into `mod_api.h`: tables and sized structs only grow at the end;
    an entry is never removed or reordered (a retired one stays, the core never calling it); a changed meaning is a
    new entry; `SQVFR_ABI_VERSION` 2 only for what can't be done by appending.

Suggested order: items 1, 2, 3 and 5 are the breaking ones and should land before the freeze; 6 to 12 are
documentation and can land any time.

## Phases

Each phase leaves the app working.

1. **Seams, no behaviour change.** Status: done, see below.
2. **Per-game ini and logs.** `games/<id>/` folders, `SIM_QVFR_INI` plus a global ini path, per-game log folders,
   and a one-time migration that deletes nothing. Status: first step done, see below.
3. **Trust and loading.** The pinned-thumbprint check in the core, approval by hash, refusal under anti-cheat, safe
   `LoadLibraryExW`, and a packaging guard. Status: first step done, see below.
4. **Extract the games into their own DLLs.** The SCS games first (after `lmu/mvr_probe` becomes an engine service),
   then X-Plane, ACC once it is remade, ACE, and LMU last. Status: SCS, X-Plane, ACE, LMU and rFactor 2 done (ACC waits for its
   remake), see below.
   Since 2026-11-26 the channel decides, not a per-game option: a nightly build (`SIM_QVFR_CHANNEL=nightly`) has every
   game only as its own mod DLL, a stable build every game in the core. The `SIM_QVFR_<GAME>_AS_MOD` switches below
   follow the channel and can't be set apart.
5. **Dynamic tabs.** The launcher scans `mods/*/mod.json` and builds each tab from `settings.json`. It never loads a
   mod DLL itself. Status: first step done (the Mods card), see below.
6. **The SDK and its docs.** An `sdk/` folder with `mod_api.h`, `mod.hpp`, helpers that hold no global state, a
   CMake function, JSON schemas, an example identity-only mod, and a making-a-mod guide.
7. **Per-mod updates.** Release tags `mod-<id>-v<version>`, the `mods/<id>/` folder swapped whole, the old folder
   kept for rollback.

## New games from mods (Willie, 2026-11-24: the SDK is mainly for the community to bring new games)

- A `games` entry in mod.json with an `exe` adds a game (games/game.h `ModGame`, games.cpp): id, name, short name,
  exe, Steam folder and app id, launch arguments, the QVFR image kind, anti-cheat processes, and the core features it
  supports (live resolution, helmet, crop, sharpening, focus mask, eye off, multi-view). Features tied to one game's
  code (Cheeky's DLSS, road focus, car lighting, object detail) aren't offered.
- Read from `mods\` beside each module the first time the games are listed (the launcher and the core alike), and again
  when a mod is added. Listed after Sim-QVFR's own games. A mod can't take a game Sim-QVFR has (its id or exe), nor
  another mod's. A removed mod's game stays listed until the launcher restarts.
- The core loads that mod's DLL for the game through the trust check (games/adapters.cpp). The launcher treats its
  build as supported: the mod knows its builds.
- The SDK (`sdk/`): AGENTS.md (the walkthrough for agents and people; CLAUDE.md imports it), the CMake helper, schemas,
  and examples/hello.

## Phase 5, first step: Settings panel and mod settings

Willie, 2026-11-24: mods are managed in one place, not per game. That place is a **Settings** button on the rail,
between Ko-fi and About.

- **Settings panel → Mods** (`src/launcher/ui/pane_mods.cpp`, `src/launcher/mod_catalog.h`)
  - Lists every installed mod with its author, version, signer and games.
  - Each mod gets a label from the same `decide_mod_trust` the core runs: Official, Built in (unsigned build),
    Third-party approved, or not approved.
  - Third-party mods get **Approve…** (with a warning) and **Take back**. Once approved, they get **Allow online**
    (with a ban-risk warning). Allow online is greyed out unless the mod is signed by its author.
  - **Remove…** sends the mod's folder to the Recycle Bin. **Open the mods folder** and **Look again** are there too.
  - The launcher never loads a mod's DLL.
- **Game tab → Mod settings:** the `settings.json` controls of the mods that cover the shown game.
  - `settings.json` v1 has two setting types: `toggle`, and `choice` (2 to 4 options).
  - Values go to `[mod_<id>]` in sim-qvfr.ini and are shared by every game.
- **Updates for first-party mods** (`src/launcher/mod_update.h`):
  - **Check for updates** reads the repository's releases. A mod's release is tagged `mod-<id>-v<version>`, with
    the asset `sqvfr-mod-<id>-<version>.zip`. Pre-releases are offered to nightly launchers only.
  - **Install** downloads the zip and checks its SHA-256 and every file against its SHA256.txt. Its mod.json must
    be the same mod.
  - The installed mod moves to `mods/.backup/<id>-<version>` (one backup kept), and **Go back** swaps it back in.
    Neither runs while a game is running.
  - `package.ps1 -Nightly` stamps the package version into each first-party `mod.json` and writes
    `sqvfr-mod-<id>-<version>.zip` (signed files plus SHA256.txt). CI uploads it with the nightly zip.
  - Third-party mods are never offered updates: their authors ship them.
- **A mod reads its settings** through its copy of the host table: `SqvfrHost::mod_setting` (the section comes from the table's `modId`, its `mods\<id>` folder, so a mod sees only its own; never `[mods]`). In C++: `sqvfr::setting_on(host, "key", def)`, `sqvfr::setting_choice(host, "key", "def")` and, for a slider (settings.json
`"type": "slider"`, `min`/`max`/`step`/`unit`, at most 1000 steps, the value kept on its step), `sqvfr::setting_float(host,
"key", def)` (mod.hpp). Read at launch: a change applies on the next launch.
- **Not yet:** sliders.

## Phase 3, first step: the trust check (option A)

Willie chose option A (2026-11-24): community mods may run online, but only signed by their own author.

- The code is in `src/mod_api/mod_trust.h/.cpp`, and `load_checked_mod` in `mod_loader.cpp`.
- **Official:** Windows trusts the signature, and the certificate is the pinned one (`kOfficialThumbprints`).
- **First-party, unsigned build:** a dev or nightly core that isn't signed loads the package's own mods, offline
  only. Nothing is signed, so no signature is lent.
  - "The package's own" means the file, not the id: its SHA-256 must be the one the package's root `SHA256.txt`
    lists for `mods/<id>/<dll>` (`shipped_by_package`). A build tree has no `SHA256.txt`, so the path decides there.
  - Add a mod refuses a zip that uses a first-party id (`scs`, `xplane`, `ace`, `lmu`, `rf2`) unless its DLL carries the maintainer's
    signature. Before this (found 2026-11-24), a zip saying `"id": "scs"` replaced the shipped mod and loaded on an
    unsigned nightly with no approval.
  - A first-party mod updated from its own release on an unsigned build no longer matches the package's
    `SHA256.txt`. Built (2026-11-26): after an install or Go back of one of Sim-QVFR's own mods, the launcher records
    each of its DLLs whose hash its folder's `SHA256.txt` (the release's, already checked against GitHub's digest)
    lists, in `[mods] <id>_update_sha256` (the newest 4); the core and the Mods screen take a recorded hash as the
    package's. Only for a first-party id: a community mod's is never recorded. Signed releases need none of it.
- **Third-party:** needs the user's approval of that exact file (`[mods] <id>_sha256`).
  - Online (an anti-cheat running), it also needs the author's own trusted signature and `[mods] <id>_online=1`.
  - Unsigned never loads online.
- The file is held open (no write, rename or delete) from the check until it is loaded.
- The session log names each mod's label and its signer, for example "third-party, not made by Sim-QVFR".
- Not yet: the launcher screen to approve a mod and to switch on Allow online. It comes with the mods tab (phase 5).
  Until then the keys are written by hand.

## Phase 2, first step: per-game folders

- Each game's settings copy is now `games/<id>/sim-qvfr-<id>.ini` (was `games/<id>.ini`).
- Each launch from the launcher logs into `games/<id>/logs/`: session log, run folder, CPU captures, hang dumps,
  Cheeky's snapshot. The Diagnostics pane, Open logs folder and the report follow the game the launcher shows.
- The launcher's own logs (OpenXR registrations, registry backups) stay in `logs/`. Old sessions there are still
  pruned as before.
- Migration: at start, each `games/<id>.ini` without a new copy is copied over. Copy only: the old file stays as a
  backup, and nothing is overwritten.
- Not yet: the global ini still holds the shown game's values (the swap model), and the layer started without the
  launcher still logs to `<package>/logs/`.

## Phase 1: what is in the code

All new code is in `src/mod_api/`:

- **`mod_api.h`**: the C ABI. Its version is `SQVFR_ABI_VERSION` 1. It has two tables:
  - `SqvfrHost` (core to mod): the game this process is (`gameId`, `modId`), logs, folders and the mod's
    settings, the D3D11 hooks, multi-view, the GPU's load, the hang watch, `eye_off`, `view_rect` and `extension`
    (since the freeze, see the ABI 1 review above; patching and Sim-QVFR's internals are first-party extensions).
  - `SqvfrMod` (mod to core): `GameAdapter`'s generic methods, then `extension` for one game's. Each entry takes
    `void* self`.

  Both tables start with `size` and `abi`. New entries are only ever appended. An entry beyond the table's size, a
  null entry, or a query answered below 0 means the core uses `GameAdapter`'s default. A table of another ABI
  version, a table too short to hold its own header, or a table for another game is refused.
- **`mod.hpp`**: the SDK's `sqvfr::Mod` base class, plus `sqvfr::mod_table`, which builds the C table from an
  instance.
- **`plugin_adapter.{h,cpp}`**: `PluginAdapter`, which presents a mod's table to the layer as a `GameAdapter`.
- **`host_services.{h,cpp}`**: the core's `SqvfrHost`.
- **`convert.h`**: converts the core's types to the ABI's structs and back. This is core only.
- **`adapter_mod.h`**: `AdapterMod`, which wraps a built-in `GameAdapter` as a mod. It is the bridge for games that
  are still built into the DLL.

The SCS games go through the table even though they are still built into the DLL:

- `src/games/scssoftware/mod_entry.cpp` is one mod for two games. It reads `SqvfrHost::gameId` ("ats" or "ets2")
  and returns that game's table, each forwarding to `scs::adapter(game)`.
- `adapter_for()` returns a `PluginAdapter` for ATS and for ETS2. If the core refuses the mod, the game falls back
  to log only.
- The other games are unchanged, ACC included.
- `tests/mod_api_test.cpp` covers:
  - the refusals and the defaults beyond a table's size;
  - a round trip of every struct;
  - the game named in the host table;
  - that ATS and ETS2 answer the same through the tables as they do directly.

**One mod, several games.** The manifest needs a `games` array instead of one identity. Each entry has its own `id`,
names, exe, Steam folder and app id, builds and defaults. `features`, `qvfrImage`, `dll`, `version` and `update`
are shared at the top level, and an entry can override them. The launcher makes one tab per entry. The layer finds
the entry by exe and passes its `id` as `SqvfrHost::gameId`. Each game keeps its own `games/<id>/` ini and logs.

## Phase 4, first step: the SCS games as their own DLL

What it does:

- **The option.** Build with `-DSIM_QVFR_SCS_AS_MOD=ON` (default OFF; OFF builds as before). The SCS sources then
  leave the core and become `<build>\<config>\mods\scs\sim-qvfr-scs.dll`. Its one export is `sqvfr_mod_entry`, and
  `mod.json` (with a `games` array for `ats` and `ets2`) is copied beside it.
- **Loading.** The core loads the DLL from the package's `mods` folder by full path, with
  `LoadLibraryExW(LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)` (`mod_api/mod_loader.cpp`). There
  is no trust check yet: the log says the mod was loaded UNVERIFIED. A mod that won't load leaves the game on log
  only.
- **The mod side.** The game's sources are unchanged. `mod_api/core_shim.cpp`, compiled into the mod only, defines
  the core functions they call, each forwarding to `SqvfrHost`: log, D3D11 context hooks, the multi-view shader
  service, NVAPI, Aftermath, the hang watch, and the layer's switches. Stateless helpers are compiled into the DLL:
  `d3d11_state`, `dlss_math`, `corner_fit`, `D3D11Fixation`, `d3d11_capture`.
- **Shared state moved into the core.** The process-wide state that sat in inline headers is in
  `quad/shared_state.cpp` now: showcase, car lighting, eye off and the frame parts. The mod reads it through the host
  table.
- **Tests.**
  - With the option on, the test program links an in-process copy of the SCS sources for the SCS code's own tests.
  - `mod_api_test` loads the built DLL through the real loader and checks the tables.
  - It also drives the host's D3D11 hooks with C observers on a WARP device.

Left for later:

- `lmu/mvr_probe` stays where it is. It is reached as a service through the host, but it still lives in LMU's folder
  and includes LMU's YEBIS shaders.
- The mod-side context-hook trampolines are exercised only in a game. First headset run: ATS with
  `SIM_QVFR_SCS_AS_MOD=ON`, 2026-11-24, ran fine for the user. The log shows the DLL loaded, the context hooks
  installed through the host (44 d3d11 functions), the multi-view shaders through the host (93 converted, none
  failed), and the corner and focus view on.

**Their DLSS in the mod** (2026-11-30, feature/nightly-dev-sync, from development's SCS DLSS): `sim-qvfr-scs.dll` links
the engine's DLSS / FSR views as LMU's mod does (NVIDIA's and AMD's DLLs stay in `layer\`, found from the core's
folder). The three GameAdapter methods it needs from the core cross as Sim-QVFR's own mod extension
`sqvfr.dlss_chain` v1 (`mod_ext.h`: `views_located`, `reference_space_created`, `dlss_waiting`), so ABI 1's tables are
unchanged and the mod's `minSimQvfr` stays 2.0.0 (no 2.0.0 core without the extension was ever published). The DLSS probe's
shader observer (development builds only, log only) isn't offered to a mod. Not yet checked in a headset.

## Phase 4, next: X-Plane as its own DLL

- **The option.** `-DSIM_QVFR_XPLANE_AS_MOD=ON` (nightly: on). X-Plane's sources leave the core and become
  `mods\xplane\sim-qvfr-xplane.dll` with its `mod.json`. Built in, the same entry (`xplane/mod_entry.cpp`) runs
  through `through_mod`, so both builds use the mod ABI.
- **Code patches through the host.** X-Plane's patches and its one MinHook detour now go through `simqvfr::code_*`,
  `hook_function` and `unhook_function`, which `core_shim.cpp` forwards to the host table. One MinHook stays in the
  core.
- **Early start moved out of DllMain.** A mod DLL can't be loaded under the loader lock. DllMain now only notes the
  early load. The Vulkan layer's `vkCreateInstance` runs `games::early_load()` once, before passing the call on. That
  is still before X-Plane makes any shader module.
- **Not yet checked in a headset.** First run: X-Plane 12 from a nightly build, with the log showing the mod loaded
  and the patches in.

## Phase 4: rFactor 2 as its own DLL (2026-11-25, feature/rf2-as-mod)

rF2 (experimental, from development's 1.2.4) makes QVFR itself at the D3D11 level (`adapter_qvfr`). Its renderer is
header-only; `SIM_QVFR_RF2_AS_MOD` (on for nightly packages) builds `mods\rf2\sim-qvfr-rf2.dll` from `rf2/adapter.cpp`
and `rf2/mod_entry.cpp`. Fingerprints only: no game code, memory or addresses. What it needed of ABI 1 (as frozen):

- The mod extension `sqvfr.adapter_qvfr` (`mod_ext.h`): `adapter_qvfr`, `set_regulator`, `set_density`,
  `set_focus_look`, `regulator_status`. A mod without it gets GameAdapter's defaults.
- `SqvfrHost`: the observers `resolve`, `resolved` and `other_targets` (in the sized `SqvfrD3D11Observers`),
  `d3d11_hooks_retarget`, and `gpu_load_latest` (the GPU regulator's load feed).
- `SQVFR_D3D11_RESOLVE_SUBRESOURCE` (14).

No settings.json: rF2's player settings (the GPU regulator) are the core's, on its Game tab.

## Phase 4, next: ACE as its own DLL (map, 2026-11-24)

ACE's QVFR is the D3D12 "replay" (`games/ace/replay_*`): it re-draws the game's own stereo lists into the focus views.
Today the layer drives it directly, not through ACE's adapter. What the core reaches into:

| Core file | What it uses from ACE | Where it goes |
| --- | --- | --- |
| `layer/session.cpp` | `replay_probe_start` (device, queue, `ReplayFocusSettings`) | a D3D12 session entry on the mod table |
| `layer/frame.cpp` | `replay_probe_frame_end` | `qvfr_frame_end` (exists) |
| `layer/views.cpp` | `replay_probe_set_gaze` | `qvfr_set_gaze` (exists) |
| `layer/live_ini.cpp` | size, box, eye scale, Stock, texture match, live diag | `qvfr_set_live` (exists) + new live-periphery entries |
| `layer/views4.cpp` | focus image, eye region, eye allow, GPU scope | new D3D12 compose entries |
| `layer/optimizer.cpp` | the draw census hotkey | dev only: a mod diagnostic entry |
| `layer/state.h` | ~25 `replay_*` switches | the mod's own `[mod_ace]` settings and `[experiment]` reads |
| `xr_layer.cpp` | single-pass stereo flag, early sky, early swap chain | `instance_created` (exists) |
| `probe/probe.cpp`, `probe/cpu_profile.cpp` | `ace/abi.h` probe targets and labels | developer tools: from the mod, or left out of nightly |

Most of the steering already has an entry in `SqvfrMod` (gaze, live size, focus mask, frame end). The gap is D3D12:
a session with the game's device and queue, the focus image (resource, state, box, offsets) for the compositor, the
eye region in use, and the live periphery. Recommended (pending Willie's choice): append these as a general D3D12
"focus image" interface, so community mods for D3D12 games can use the same path.

ACE's address patches (`ace/abi.h`) move with it unchanged; update resilience is separate work.

## What phase 4 has to solve first

Found while sizing the boundary:

- **The SCS games** use:
  - logging (`logf`, `log_line`, `log_directory`);
  - `kDevBuild` (dev-only diagnostics);
  - `games/lmu/mvr_probe` (shader twins, the backend, and the private-data GUIDs);
  - `engine/context_hooks` (`install`, `rescan`, `uninstall`, `Entry`, the draw kinds);
  - `engine/nvapi_stereo` (`set_two_views`, `query`, `status_name`);
  - `engine/d3d11_state` (`D3D11StateGuard`) and `engine/dlss_math`;
  - `probe/aftermath` (GPU crash dumps), `probe/hang_watch` (`hang_watch_on_fire`), `probe/d3d11_capture`
    (`write_png_bgra`);
  - `quad/showcase` (`stock_wanted`, `set_stock_active`, `note_scene_frame`), `quad/d3d11_fixation` and
    `quad/corner_fit`.

  Unlike ACC they hook no game code: everything is at the D3D11 and OpenXR level. But `context_hooks`, `mvr_probe`,
  `aftermath`, the hang watch and the showcase flags all hold process-wide state. Each needs a host entry, or has to
  move into the core, before SCS can be its own DLL.
- **Shared state in inline headers** would split per DLL: `quad/showcase.h`, `quad/car_lighting.h`,
  `quad/eye_off.h` and `probe/frame_parts.h`. These need host entries before LMU, SCS or ACE can move out.
- **The SCS games are built on `games/lmu/mvr_probe`.** It has to become an engine service first.
- **ACE's API path** is called from the layer directly: `games/ace/replay_probe.h` is included in 7 layer files, and
  the layer checks `id == "ace"`. `probe/probe.cpp` is an ACE probe table. All of this has to go behind the adapter
  first.
- **X-Plane's early load** runs in `DllMain` under the loader lock. Its mod can't be loaded with `LoadLibrary` at
  that point.

## Phase 4: ACE as its own DLL (done in code, 2026-11-24; headset-checked 2026-11-24)

- **The option.** `-DSIM_QVFR_ACE_AS_MOD=ON` (nightly: on) builds `mods\ace\sim-qvfr-ace.dll` with its `mod.json`.
  Built in, the same entry (`ace/mod_entry.cpp`) runs through `through_mod`, so both builds use the mod ABI.
- **Focus images.** The layer reaches ACE's replay only through `quad/focus_images.h` (`GameAdapter::focus_images`),
  carried by the ABI as `SqvfrMod::focus_images` / `SqvfrFocusImages` (start, gaze, live sizes, the focus image, the
  eye region, DLSS presets and state). Any D3D12 mod can render its own focus views this way.
- **ACE's own switches.** The `replay_*` diagnostics and pass switches are read by ACE's mod (`ace/focus_images.cpp`);
  the layer keeps only what it composes with. `focus_ngx` (ACE's NGX hooks) moved with ACE.
- **Host entries added.** MinHook in steps (`hook_create` .. `hook_apply_queued`, so the process keeps one MinHook),
  the pass census, and the probe observer. The stateless patch shapes are in `engine/code_shapes.cpp`, linked by both.
- **Verified.** Stable and nightly configs build with no warnings; 81/81 tests in each. Headset-checked 2026-11-24:
  every ACE test build of the right-eye DLSS fix ran ACE from `mods\ace\`.

## Phase 4: LMU as its own DLL (done 2026-11-24/25; headset-checked 2026-11-24, capture hotkey not yet checked)

- **The option.** `-DSIM_QVFR_LMU_AS_MOD=ON` (nightly: on; package.ps1 lists it with the other first-party mods) builds
  `mods\lmu\sim-qvfr-lmu.dll` with its `mod.json`. Built in, the same entry (`lmu/mod_entry.cpp`) runs through
  `through_mod`, so both builds use the mod ABI. `lmu` is a first-party mod id.
- **The multi-view shader service stays in the core.** LMU's MVR probe became `engine/multi_view_shaders.{h,cpp}`
  (namespace `simqvfr::mvs`): the one D3D11 device-creation detour and the shader twins, which the SCS games and LMU
  share. The private-data GUIDs the twins and facts are stored under are public in `engine/multi_view_shaders_abi.h`,
  so a mod reads them off the game's shaders with GetPrivateData. LMU's reflection rules stay in the service as its
  options.
- **What moved into the mod.** LMU's sources, and the engine pieces only it uses: its DLSS / DLSS-NR / FSR views
  (`dlss_views`, `ngx_dlss`, `nr_views`, `ngx_nr`, `fsr_upscale`, the `d3d12_bridge` FSR runs on), its DXBC twins
  (`dxbc_patch`), `object_vtable`, `d3d11_vtables`, `nvapi_gpus`, `multi_view.cpp`'s GPU choice, and the stateless
  D3D11 helpers (view resample, fixation, depth probe, capture). Its MinHook use (mvr_pass's context hooks) goes
  through the host's `hook_create` / `hook_enable` / `hook_remove`.
- **Host entries added** (`SqvfrHost`, appended): `frame_part_add` (the layer's per-part timing, probe/frame_parts.h;
  `FramePartTimer` adds through it), `d3d11_capture_armed` (the capture hotkey's arm is the core's; a mod's linked
  d3d11_capture.cpp leaves its own out), `multi_view_shaders_count` (`SQVFR_MVS_COUNT_*`: the service's flags and
  counters LMU reads), and `core_dir`.
- **NVIDIA's and AMD's DLLs stay in layer\.** `core_dir` is the core's folder (`log.h core_directory`); `ngx_dlss` and
  `fsr_upscale` look there for nvngx_dlss.dll and AMD's FSR DLLs, from the core or from LMU's mod alike. package.ps1's
  DLSS / FSR checks read the layer and LMU's mod.
- **One adapter entry added** (`SqvfrMod`, appended): `qvfr_upscaler` (games/adapter.h). The overlay asks the game for
  its upscaler's badge and evaluation count instead of calling dlss_views in the core, which is idle when LMU is a mod.
- **Verified.** Stable and nightly configs: no warnings, 83/83 tests in each. In the nightly the layer keeps 11 `lmu::`
  symbols (the game list's kGame / kBuilds / kAntiCheat and YEBIS's shader roles, which the service uses), against
  3,068 in the stable layer. Headset 2026-11-24 (sqvfr-nightly-lmu-test1, 8902d48): the mod loaded from `mods\lmu\`,
  NVIDIA's multi-view rendering drew the focus views, focus size, focus density and periphery resolution live, DLSS
  then AMD FSR 3.1.5 live with AMD's runtime from `layer\`, Game Lighting Enhancement toggled, the overlay's badges.
  Not yet checked: the capture hotkey (`[experiment] d3d11_capture_hotkey=1`).
