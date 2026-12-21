# Releasing Sim-QVFR (maintainer guide)

How to build, package, sign and publish Sim-QVFR: the stable releases, the nightly, and Sim-QVFR's own game mods.
It is written for a new maintainer. Every command here is one the scripts take today; when a script changes, change
this guide with it.

- Building and the tests in general: [CONTRIBUTING.md](../CONTRIBUTING.md).
- Community mods (made by others, released from their own repositories): [sdk/README.md](../sdk/README.md).
- Why things are the way they are: [docs/architecture/mod-manager-plan.md](architecture/mod-manager-plan.md).

## Contents

1. [The big picture](#1-the-big-picture)
2. [One-time setup](#2-one-time-setup)
3. [Branches](#3-branches)
4. [Versions](#4-versions)
5. [Build and test locally](#5-build-and-test-locally)
6. [Tags and asset names](#6-tags-and-asset-names)
7. [What GitHub builds on its own (CI)](#7-what-github-builds-on-its-own-ci)
8. [Releasing one mod](#8-releasing-one-mod)
9. [Releasing a nightly](#9-releasing-a-nightly)
10. [Releasing a stable version](#10-releasing-a-stable-version)
11. [The mods index](#11-the-mods-index)
12. [Test builds for headset testing](#12-test-builds-for-headset-testing)
13. [Troubleshooting](#13-troubleshooting)
14. [Handing over](#14-handing-over)

## 1. The big picture

| What | Who it's for | Built from | Signed | How it's published |
|---|---|---|---|---|
| **Stable** (`1.2.4-beta`, ...) | every player | `development`, then `main` | yes | by hand: `package.ps1 -Sign`, then `gh release create` |
| **Nightly** (`2.0.0-nightly`, ...) | testers and mod authors | `feature/mod-manager` | yes | `tools\publish-nightly.ps1` |
| **A first-party mod** (`lmu 1.0.1`, ...) | nightly players | `feature/mod-manager` | yes | `tools\publish-mod.ps1` |
| **Unsigned nightly** | downloading by hand only | every push to `feature/mod-manager` | no | GitHub, automatically |

- **From 2.0.0 the release is the mod line under the stable name** (`sim-qvfr-2.0.0.zip` and the installer): the
  nightly's code with nothing held back, and no nightly is kept up beside it. Every build has the same features (games
  as mods, the game picker, developer mode); the channel only names the package. Section 10 has the steps. The rows
  above for Stable (`1.2.x`, games built in, from `development`) and Nightly describe the two lines up to then.
- The release is **core only**: the launcher and the layer. Each game is a mod (`sim-qvfr-<id>.dll`), released on its
  own. Players pick their games in the launcher's game picker, which reads the **mods index** (section 11).
- Signing always happens on the maintainer's PC. The certificate's key never goes to GitHub.
- Nothing is ever published without a typed `yes`.

## 2. One-time setup

| Tool | What for | Notes |
|---|---|---|
| Windows 10 or 11, x64 | everything | |
| Visual Studio 2026 or its Build Tools | building | "Desktop development with C++", MSVC v14.50, a Windows 11 SDK, "C++ CMake tools for Windows" (CMake + Ninja). See [CONTRIBUTING.md](../CONTRIBUTING.md#requirements). |
| Windows SDK's `signtool.exe` | signing | Comes with the Windows SDK above. The scripts look for it under `C:\Program Files (x86)\Windows Kits\10\bin`. |
| NVIDIA DLSS SDK **310.9.1** | DLSS in releases | From [github.com/NVIDIA/DLSS](https://github.com/NVIDIA/DLSS) (commit `3749594`). **Never commit it.** Lay it out as [CONTRIBUTING.md](../CONTRIBUTING.md#requirements) says; pass the folder as `-NgxSdk <your DLSS SDK folder>`. |
| AMD FidelityFX SDK **v2.4.0** | AMD FSR in releases | From [GPUOpen-LibrariesAndSDKs/FidelityFX-SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) (tag `v2.4.0`). Keep `Kits\FidelityFX\...` as AMD has it and put the two signed DLLs (`amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll`, from `Kits\FidelityFX\signedbin`) in a `bin\` folder beside `Kits\`. Pass it as `-FfxSdk <your FSR SDK folder>`. |
| Microsoft DirectX Shader Compiler (DXC) | AC EVO's four views in releases | A release zip from [github.com/microsoft/DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler/releases), unzipped as it is (`bin\x64\dxcompiler.dll`, `bin\x64\dxil.dll`, the `LICENSE*.txt` files beside `bin\`). Pass the folder as `-DxcDir <your DXC folder>`. Both DLLs ship beside the layer with Microsoft's signatures; without them a player's PC (no Windows SDK) has no compiler for the four views' shader rewrites, as in 2.0.5. |
| Inno Setup 6 | the nightly's installer | [jrsoftware.org/isdl.php](https://jrsoftware.org/isdl.php). `package.ps1 -Installer` finds `ISCC.exe` in Program Files, `%LOCALAPPDATA%\Programs\Inno Setup 6` or `PATH`. |
| GitHub CLI (`gh`) | publishing | `gh auth login` as the repository's owner. |
| A code-signing certificate (e.g. Certum via SimplySign Desktop) | signing | Sign in to the certificate's signing tool before any signing step, so the certificate shows in `CurrentUser\My` and `signtool` can use it. |

The pinned versions are the ones `.github/workflows/mod-build.yml` checks out (its `DLSS_COMMIT` and `FFX_COMMIT`).
Use the same ones locally, so a CI-built mod and a local build match. A newer DLSS DLL also has to be added to
`package.ps1`'s `$dlssReleases` list first (see [CONTRIBUTING.md](../CONTRIBUTING.md#packages)).

**The certificate.** The scripts and the launcher know it by its SHA-1 thumbprint, pinned in code (read it there, not
here). It is pinned in three places:

- `package.ps1`, `tools\publish-nightly.ps1`, `tools\publish-mod.ps1`: the `-CertificateThumbprint` default;
- `src/mod_api/mod_trust.cpp` (declared in `src/mod_api/mod_trust.h`): `kOfficialThumbprints`, the certificates a nightly launcher trusts for packages and
  mods (tests: `tests/mod_api_test.cpp`).

Its expiry date is in the certificate's own details. Renewing it: see [Handing over](#14-handing-over).

## 3. Branches

| Branch | What it is | Rules |
|---|---|---|
| `main` | the last stable release | Moves only when a stable release is published (fast-forward to the release commit). |
| `development` | the next stable release | Feature and fix branches merge here. |
| `feature/mod-manager` | **the nightly line** | **Never merges into `development` or `main`.** `development` merges into it, one way, regularly. |
| `release/<version>` | one stable release being cut | Off `development`; its release commit is fast-forwarded into `development` and `main`. |
| `feature/...`, `bugfix/...`, `deprecate/...` | work in progress | A fresh branch off `development` (or off `feature/mod-manager` for nightly-only work). Never start a name with `claude/`. |

Nightly-only work (mods, the picker, the installer) branches off `feature/mod-manager` and merges back into it.

## 4. Versions

| What | Where | Rule |
|---|---|---|
| The core's release | `set(SIM_QVFR_RELEASE "2.0.0")` in `CMakeLists.txt` | Set by hand. A nightly is `<release>-nightly` (no date). Raise it for every signed nightly: `publish-nightly.ps1` refuses a version whose tag exists already. |
| A mod's version | `"version"` in `src/games/<game>/mod.json` | Raise it, commit and push before `publish-mod.ps1`: it refuses a version already released. |
| The core a mod needs | `"minSimQvfr"` in the same `mod.json` | **Plain release numbers only** (`2.0.0`): never `-nightly`, a date or any suffix (the scripts refuse them). Raise it when the mod starts using something only a newer core has. |
| The mod ABI | `SQVFR_ABI_VERSION` in `src/mod_api/mod_api.h` | Version 1, frozen on 2026-11-25. It only grows by appending. A breaking change would be version 2. |

Suggested bump rules (a convention, not enforced by the scripts):

- **Patch** (`2.0.0` → `2.0.1`): fixes.
- **Minor** (`2.0.1` → `2.1.0`): new features, new host services for mods.
- **Major** (`2.x` → `3.0.0`): a mod ABI break, or anything players must relearn.

Older nightlies carried a date (`1.2.4-nightly.20261129`). The launcher still reads those, and `2.0.0-nightly` is newer.

First-party mods and their folders:

| Mod id | Game | Folder |
|---|---|---|
| `scs` | American Truck Simulator, Euro Truck Simulator 2 | `src/games/scssoftware/` |
| `xplane` | X-Plane 12 | `src/games/xplane/` |
| `ace` | Assetto Corsa EVO | `src/games/ace/` |
| `lmu` | Le Mans Ultimate | `src/games/lmu/` |
| `rf2` | rFactor 2 | `src/games/rf2/` |
| `acc` | Assetto Corsa Competizione | `src/games/acc/` |

## 5. Build and test locally

1. Close every game and SteamVR. Pimax's background services may keep running; a real VR session may not.
2. Stable configuration, with the full suite:

   ```powershell
   powershell -ExecutionPolicy Bypass -File build.ps1 -Test
   ```

3. Nightly configuration, in its own folder. Configure it once, in a **Developer PowerShell for VS 2026** (plain
   CMake needs Visual Studio's environment), then build it with `build.ps1` from any PowerShell:

   ```powershell
   cmake -S . -B build-nightly -G "Ninja Multi-Config" -DSIM_QVFR_CHANNEL=nightly
   ```
   ```powershell
   powershell -ExecutionPolicy Bypass -File build.ps1 -BuildDirectory build-nightly -Test
   ```

4. One test, or a group of them: `-Filter <name>` (it implies `-Test`).

**Timing tests.** `load_test` and `turbo_test` measure CPU time, so they run alone (`RUN_SERIAL`). They, and a few
GPU tests, can still fail or time out when another build, package run or test suite has the CPU busy. Before calling
it a bug:

1. Check nothing else is building: no `cl.exe`, `ninja.exe`, `ctest.exe` or `sim_qvfr_tests.exe` of another folder.
2. Run the failed tests again, alone: `build.ps1 -Filter load_test`.
3. Only a failure on a quiet machine counts.

**Warnings fail packages.** `package.ps1` refuses any compiler warning. Fix it; don't silence it.

**Translations.** After changing launcher strings, run `python tools/lang_extract.py --sync`.

## 6. Tags and asset names

| Tag | Assets | Made by | Who reads it |
|---|---|---|---|
| `v<version>` (stable up to 1.2.x, e.g. `v1.2.4-beta`) | `sim-qvfr-<version>.zip` | by hand | stable launchers' update check |
| `v<release>` (2.0.0 and later, e.g. `v2.0.0`) | `sim-qvfr-<release>.zip`, `sim-qvfr-setup-<release>.exe`, `sqvfr-sdk-<release>.zip` | `publish-nightly.ps1 -Stable` | every launcher's update check, 1.2.x ones too |
| `v<release>-nightly` (e.g. `v2.0.0-nightly`) | `sqvfr-nightly-<release>.zip`, `sim-qvfr-setup-<release>.exe`, `sqvfr-sdk-<release>-nightly.zip` | `publish-nightly.ps1` | nightly launchers' update check |
| `mod-<id>-v<version>` (e.g. `mod-lmu-v1.0.1`) | `sqvfr-mod-<id>-<version>.zip` | `publish-mod.ps1`, `publish-nightly.ps1` | the mods index, Settings > Mods |
| `mods-index` (one rolling pre-release) | `sqvfr-mods-index.json` | `tools\mods-index.ps1` | the game picker, Settings > Mods |
| `nightly-unsigned` (one rolling pre-release) | `sqvfr-unsigned-*.zip` | `nightly-package.yml` | people, by hand; no launcher |
| `ci-mod-<id>-v<version>` | none (a trigger, deleted after use) | `publish-mod.ps1 -FromCI` | `mod-build.yml` |

> [!WARNING]
> **Never attach a `sim-qvfr-*.zip` to anything but a stable release.** Stable launchers already out there take the
> highest release with a `sim-qvfr-*.zip` asset as their update, pre-releases included, and that code can't be changed
> any more. That's why nightly assets are named `sqvfr-...`. A 1.2.x launcher therefore offers 2.0.0 as its update and
> installs it over itself: try that update from a 1.2.4 install before publishing (section 10). A 1.2.x launcher reads
> only the newest ten releases of the repository, mods' releases included: `publish-nightly.ps1` therefore creates the
> release itself last, and ten or more mod releases after it hide it from 1.2.x launchers until the next release. The installer is `sim-qvfr-setup-<release>.exe`: an `.exe`,
> never a `.zip`, so no update check takes it.

Every nightly and mod release is a GitHub **pre-release**.

## 7. What GitHub builds on its own (CI)

| Workflow | Starts on | What it does | Output |
|---|---|---|---|
| `nightly-package.yml` | every push to `feature/mod-manager` or `nightly`; or by hand | `package.ps1 -Nightly -NoDlss -NoScan -SkipTest load_test`: the nightly package with every offline test but `load_test`, no DLSS, unsigned | A 14-day artifact, and (for `feature/mod-manager`) the rolling `nightly-unsigned` pre-release, replaced each push. Public. |
| `mod-build.yml` | a pushed tag `ci-mod-<id>-v<version>` | Fetches the DLSS and FidelityFX SDKs at their pinned commits (every file checked against its git blob hash), builds and tests the whole nightly package, keeps one mod | A 30-day artifact: `sqvfr-unsigned-mod-<id>-<version>.zip` + `build.json`. Never a release. |
| `needs-logs.yml` | issues and comments | Labels an issue `needs-logs` until a report zip is attached | |

Why `load_test` is skipped on GitHub: its live GPU check needs a real GPU's counters, and runners only have
Microsoft's Basic Render Driver. It still runs on every local build.

**Why `mod-build.yml` starts from a tag.** GitHub only offers "Run workflow" (`workflow_dispatch`) for workflows on
the default branch (`main`), and the nightly line never reaches `main`. A tag push runs the workflow as the tagged
commit has it. The workflow refuses a tag whose mod isn't first-party, or whose version isn't the one in that commit's
`mod.json`. `publish-mod.ps1 -FromCI` pushes the tag and deletes it again; you never push it by hand.

## 8. Releasing one mod

Use this for a mod fix between nightlies. `publish-nightly.ps1` also releases the mods that changed since the last
nightly (section 9).

### Before

1. Raise `"version"` in the mod's `mod.json` (and `"minSimQvfr"` if it now needs a newer core).
2. Commit on `feature/mod-manager` and push it. The scripts refuse a commit GitHub doesn't have.
3. Sign in to the certificate's signing tool (not needed for a dry run).

### The default: GitHub builds, you sign

```powershell
powershell -ExecutionPolicy Bypass -File tools\publish-mod.ps1 -Mod lmu -FromCI -DryRun
```
```powershell
powershell -ExecutionPolicy Bypass -File tools\publish-mod.ps1 -Mod lmu -FromCI
```

What it does:

1. Refuses a dirty working tree, a missing `version` or `minSimQvfr`, a `minSimQvfr` with a suffix, a version
   already released (`mod-<id>-v<version>`, here or on GitHub), a version not newer than the mod's last release, and
   a mod nothing touched since its last release.
2. Pushes `ci-mod-<id>-v<version>` on your commit, finds the `mod-build.yml` run it started, and waits for it.
3. Uses the run only if it succeeded, is `mod-build.yml` of `Williem3/Sim-QVFR`, was started by `Williem3`, and built
   this exact commit. Then deletes the trigger tag.
4. Checks `build.json` and every file against the zip's `SHA256.txt`.
5. Signs the mod's DLLs, checks each signature against the pinned thumbprint, runs Windows Defender's scan, writes
   `SHA256.txt` again and zips `sqvfr-mod-<id>-<version>.zip`.
6. Puts the mod into a copy of the newest signed nightly package in `dist\` (if there is one) and prints that
   launcher's path, so you can try it first.
7. Writes release notes (the commits since the mod's last release), prints the tag, asset, size, SHA-256 and the new
   mods index, and asks you to **type `yes`**.
8. Then: pushes the tag `mod-<id>-v<version>`, creates the pre-release, and uploads the updated mods index.

Options:

| Option | What it does |
|---|---|
| `-RunId <n>` | Use that `mod-build.yml` run instead of pushing a new tag (e.g. to resume after a timeout). |
| `-DryRun` | Everything but publishing, and no signing (no certificate needed). Writes the would-be index into the output folder. |
| `-SignDryRun` | With `-DryRun`: signs anyway, to try the signing. |
| `-NotesFile <file.md>` | Publish your own notes instead of the generated ones. |
| `-OutputDirectory <folder>` | Default `dist\mod-release-<id>`. |
| `-ArtifactFolder <folder>` | Dry runs only: take the artifact from a folder instead of a run. |

### Without CI: build on your PC

```powershell
powershell -ExecutionPolicy Bypass -File tools\publish-mod.ps1 -Mod lmu -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -DryRun
```

`-Local` is the default. It builds the whole nightly package on your PC (every test, Defender, every DLL signed), then
publishes only this mod's zip. Same checks, same typed `yes`.

## 9. Releasing a nightly

### Before

1. Merge what should ship into `feature/mod-manager`.
2. Raise `SIM_QVFR_RELEASE` in `CMakeLists.txt` (e.g. `2.0.0` → `2.0.1`). Commit and push.
3. Sign in to the certificate's signing tool (not needed for a dry run).

### Release day, in this order

1. **Dry runs first.** The nightly, and any mod you'll release on its own:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\publish-nightly.ps1 -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -DxcDir <your DXC folder> -DryRun
   ```

2. **Mods released on their own first** (optional, section 8), e.g. one you want built on GitHub. The nightly
   then leaves them out, because their version is released already.
3. **Then the nightly:**

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\publish-nightly.ps1 -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -DxcDir <your DXC folder>
   ```

4. **Check it on GitHub.** Download the zip and the installer; compare their SHA-256 with what the script printed.
5. **Run Defender again** 10 or more minutes after signing (its cloud can flag a file late):
   `tools\defender_scan.ps1 -Folder dist\nightly-release`.

A mod whose `minSimQvfr` is the new release shows "Update Sim-QVFR first" until the nightly is out. Keep the gap short.

### What `publish-nightly.ps1` does

1. Refuses a dirty tree, a commit GitHub doesn't have, and a version whose tag `v<release>-nightly` exists.
2. Builds the stable configuration of the same commit and runs its tests (output thrown away).
3. Builds the nightly package from a clean checkout: every test, Defender's scan, the launcher, the layer and every
   mod DLL signed, the installer (`sim-qvfr-setup-<release>.exe`, signed with its uninstaller), the SDK zip, and one
   zip per mod.
4. Checks every signature against the pinned thumbprint.
5. Writes notes from the commits since the last nightly tag. Every mod whose sources (or `src/mod_api/`,
   `src/engine/`) changed gets a `mod-<id>-v<version>` release at its own `mod.json` version. A mod whose version is
   released already is left out and named: raise it and release it with `publish-mod.ps1`.
6. Prints the tags, assets, sizes and SHA-256s, and asks you to **type `yes`**.
7. Then: pushes the tags, creates the pre-releases, and updates the mods index.

Options: `-DryRun`, `-SignDryRun`, `-NotesFile <file.md>`, `-OutputDirectory <folder>` (default
`dist\nightly-release`). It refuses `-IncludeMods`: a published nightly is core only.

### Checking the installer

`tools\installer-check.ps1 -Setup <sim-qvfr-setup-<release>.exe> -Stage <the package folder>` installs, uses, updates
and uninstalls it in a scratch folder (18 checks). Add `-PreviousSetup <the last release's setup .exe>` to also install
the last release and run the new setup over it, as a user updating by installer does (7 more checks: same folder, the
new program files, settings/profiles/games/logs/mods kept, Apps shows the new version; files the last release had and
this one doesn't are listed, since the installer leaves them).

> [!CAUTION]
> Run it only on a PC or Windows account **without Sim-QVFR installed**. Windows keeps one Apps entry per installer
> AppId: the test install takes it over and its uninstall removes it. The script refuses to run when it finds an
> install.

## 10. Releasing a stable version

### 2.0.0 and later: the mod line under the stable name

The same script as a nightly, with `-Stable`: a full GitHub release (not a pre-release; the mods' own releases stay
pre-releases, which the launcher reads all the same), version `<release>` (no `-nightly`), tag `v<release>`, the package
`sim-qvfr-<release>.zip` (core only), `sim-qvfr-setup-<release>.exe`, `sqvfr-sdk-<release>.zip`, and the mods changed
since the last 2.x tag released on their own. `-Branch` names the branch it is cut from (default `feature/mod-manager`).

```powershell
powershell -ExecutionPolicy Bypass -File tools\publish-nightly.ps1 -Stable -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -DxcDir <your DXC folder> -DryRun
powershell -ExecutionPolicy Bypass -File tools\publish-nightly.ps1 -Stable -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -DxcDir <your DXC folder>
```

**A core-only release** (no mod changed since the last tag, e.g. 2.0.6): sign only what is published. Each signature is
counted, and `-Sign` alone also signs the seven first-party mod DLLs. Add `-NoModSign`: the launcher, the layer, the
installer and its uninstaller are signed (4 signatures), the mods are built and tested but not signed, and no
`sqvfr-mod-*.zip` is made. Then tag, fast-forward `main` and `gh release create` the zip, the installer and the SDK zip.

```powershell
powershell -ExecutionPolicy Bypass -File package.ps1 -Commit <merge commit> -Sign -NoModSign -Installer -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -DxcDir <your DXC folder>
```

Before the real run, on top of section 9's steps:

1. **The mods first.** A 2.0.0 launcher has no game until its mod is in the mods index: publish the mods (or let this
   run release the changed ones) and check the index before telling anyone.
2. **Try the update from 1.2.x.** Launchers out there install `sim-qvfr-<release>.zip` over a 1.2.x folder. Do it once
   from a 1.2.4 install with an unsigned package (`package.ps1 -Installer`, no `-Nightly`): the settings upgrade runs,
   the game picker opens and ticks the games that were used, and About's Go back returns to 1.2.4.
3. **Going back.** Settings > Mods' "Go back to the previous release" installs the highest `sim-qvfr-*.zip` release
   below the running one: from 2.0.0 that is the last 1.2.x (its games built in, so Sim-QVFR's own mods are set aside);
   from 2.0.1 it is 2.0.0.

### 1.2.x: by hand

There is no publish script for the 1.2.x line: it is done by hand. It never contains the mod line.

1. Make `release/<version>` off the latest `development` (`git fetch` first).
2. Release commit: raise `SIM_QVFR_RELEASE`, update `packaging/README.txt` (ships in the zip) and `README.md`.
3. Write release notes in `dist\release-notes-<version>.md`, in plain player language. Carry the previous release's
   notes below the new ones. Fix the footer (zip name, commit).
4. Unsigned release candidate, to test:

   ```powershell
   powershell -ExecutionPolicy Bypass -File package.ps1 -Version <version>-rc1 -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -DxcDir <your DXC folder>
   ```

5. Signed package (signing tool signed in):

   ```powershell
   powershell -ExecutionPolicy Bypass -File package.ps1 -Version <version> -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -DxcDir <your DXC folder> -Sign
   ```

6. Check: every binary's signature valid (ours with the pinned thumbprint; NVIDIA's and AMD's DLLs keep their own),
   `SHA256.txt` matches the folder, the zip matches the folder, Defender clean, and again 10+ minutes later.
7. Fast-forward `development` and `main` to the release commit. Annotated tag `v<version>` ("Sim-QVFR <version>").
8. Push `development`, `main` and the tag.
9. `gh release create v<version> dist\sim-qvfr-<version>.zip --prerelease --verify-tag --title "Sim-QVFR <version>" --notes-file dist\release-notes-<version>.md`
10. Download the zip from GitHub and compare its SHA-256.
11. Merge `development` into `feature/mod-manager`, so nightly testers get the fixes too.

A release with DLSS follows NVIDIA's licence rules in [CONTRIBUTING.md](../CONTRIBUTING.md#packages) (notify NVIDIA,
text credit only).

## 11. The mods index

**Where:** `sqvfr-mods-index.json`, the only asset of the rolling pre-release `mods-index` in `Williem3/Sim-QVFR`. The
launcher fetches
`https://github.com/Williem3/Sim-QVFR/releases/download/mods-index/sqvfr-mods-index.json`.

**Schema 1:**

```json
{"schema": 1, "updated": "<ISO UTC>",
 "mods": [{"id": "lmu", "name": "Le Mans Ultimate", "game": "lmu", "description": "...",
           "latest": {"version", "tag", "asset", "url", "size", "sha256", "minSimQvfr"},
           "history": ["up to 5 older releases, the same shape"]}]}
```

**How the launcher uses it:**

- The game picker and Settings > Mods list Sim-QVFR's own mods from it.
- Each mod is offered the newest release (latest or history) whose `minSimQvfr` this Sim-QVFR meets.
- Before installing, it checks: the index's SHA-256, GitHub's own release of that tag (same URL, size and `sha256:`
  digest), the zip's `SHA256.txt`, and Sim-QVFR's signature on every DLL.
- At most 256 KB.

**Who writes it:** `publish-mod.ps1` and `publish-nightly.ps1`, after a real publish. A dry run only writes the
would-be index into its output folder.

**Fixing a bad entry.** Prefer a new release: raise the mod's version and publish a fixed one. It becomes `latest`.
To edit the index by hand (e.g. to take a broken release out of `latest`):

```powershell
. tools\mods-index.ps1
$index = Get-ModsIndex -Folder $env:TEMP\mods-index-fix
# change $index here (e.g. move a release out of a mod's latest)
Save-ModsIndex -Index $index -Path $env:TEMP\mods-index-fix\sqvfr-mods-index.json
Publish-ModsIndex -Path $env:TEMP\mods-index-fix\sqvfr-mods-index.json
```

`Save-ModsIndex` checks the index by the launcher's rules first. `Publish-ModsIndex` uploads it over GitHub's copy.

## 12. Test builds for headset testing

For packages that testers (or you) run before anything is published. **Never publish these.**

| Switch (`package.ps1`) | What it does |
|---|---|
| `-Nightly` | The nightly package (core only). |
| `-IncludeMods` | Puts `mods\` in the package too, so no picker or download is needed. `publish-nightly.ps1` refuses it. |
| `-TestBuild` | Compiles in a local stand-in for GitHub: the launcher reads `test-releases.txt` beside it. Says TEST BUILD in the picker and Settings. Never with `-Sign`. |
| `-Installer` | With `-Nightly`: also the installer. Not with `-IncludeMods`. |
| `-NoScan` | Local builds only: skips Defender's scan. |

Example, with DLSS and FSR (always include them in test packages):

```powershell
powershell -ExecutionPolicy Bypass -File package.ps1 -Nightly -TestBuild -NgxSdk <your DLSS SDK folder> -FfxSdk <your FSR SDK folder> -OutputDirectory <folder>
```

**`test-releases.txt`:** its first line is a folder that stands in for GitHub:

- `sqvfr-mods-index.json` (make it with `tools\mods-index.ps1`: `New-ModsIndex`, `Update-ModsIndex`, `Save-ModsIndex`);
- `<tag>\<asset>` for each mod release, e.g. `mod-lmu-v1.0.0\sqvfr-mod-lmu-1.0.0.zip`.

A test build's installs skip GitHub's digest and the signature rule (its mods are unsigned), but the index's SHA-256
and the `SHA256.txt` checks still hold. Published builds don't contain this code at all.

## 13. Troubleshooting

| Problem | Fix |
|---|---|
| `fatal: detected dubious ownership` (a worktree on an exFAT drive) | `git -c safe.directory=* <command>`. For scripts that start git themselves (`package.ps1`), set it for the session: `$env:GIT_CONFIG_COUNT=1; $env:GIT_CONFIG_KEY_0='safe.directory'; $env:GIT_CONFIG_VALUE_0='*'`. |
| "`<sha>` isn't on GitHub's feature/mod-manager yet" | Push the branch, then run again. |
| "already released" / "tag exists" | Raise the version (`SIM_QVFR_RELEASE`, or the mod's `version`), commit, push. |
| `-FromCI`: "still in_progress after 90 minutes", or the run couldn't be read | The run goes on at GitHub. Once it has finished, run the command the script printed (`-RunId <n>`). |
| `-FromCI`: "No mod-build.yml run ... showed up" | Find the run on the repository's Actions page and pass `-RunId <n>`. |
| `-FromCI`: "Run `<n>` can't be used" | It failed, or isn't the right workflow, actor or commit. Open the run on GitHub, fix, commit, push, run again. |
| `-FromCI`: "`ci-mod-...` is on GitHub already, on another commit" | A trigger tag left over: delete it as the message says (`git push origin :refs/tags/<tag>`), then run again. |
| "The mods index isn't on GitHub yet" / the picker says "No games are published yet" (GitHub 404) | Normal until the first mod is published. |
| A test fails only during a busy build | See [Timing tests](#5-build-and-test-locally): run it again on a quiet machine. |
| Package refused for a warning | Fix the warning (e.g. a shadowed variable, C4456). |
| SmartScreen warns on a test build | Test builds are unsigned: More info > Run anyway. Signed releases don't warn this way. |
| `signtool` fails | Sign in to the certificate's signing tool; check the certificate is in `CurrentUser\My`. |
| Building while a game or SteamVR runs | Don't. Close them first. Pimax's background services are fine. |

## 14. Handing over

**The GitHub repository and its releases** belong to the `Williem3` account (`Williem3/Sim-QVFR`). The repository name
is built into the launchers (update checks, the mods index URL, issue reports), and `publish-mod.ps1 -FromCI` only
accepts runs started by `Williem3`. A new owner either works as a collaborator on this repository, or changes these
and ships a new core first:

- `src/launcher/update_check.h`, `src/launcher/mod_update.h`, `src/launcher/mod_update.cpp`, `src/launcher/report.h`,
  `src/launcher/install.h` (the repository's release URLs);
- `tools/mods-index.ps1` (`$script:ModsIndexRepo`), `tools/publish-mod.ps1` (`$ciRepo`, `$ciActor`).

Launchers already out there keep reading the old repository.

**A different signing certificate** (a renewal, or a new maintainer's own):

1. Add its thumbprint to `kOfficialThumbprints` in `src/mod_api/mod_trust.cpp` (keep the old one while builds signed
   with it are in use), and to the tests.
2. Change the `-CertificateThumbprint` defaults in `package.ps1`, `tools\publish-nightly.ps1` and
   `tools\publish-mod.ps1`. For a different certificate authority, change the timestamp server too (`package.ps1
   -TimestampUrl`, and the one in `publish-mod.ps1`).
3. **Release a new core first**, signed with the old certificate if you still can. Nightly launchers only install
   packages and mods signed with a pinned certificate, so they must know the new one before anything is signed with it.
4. Only then sign mods and nightlies with the new certificate.

Check the current certificate's expiry date (in its details) and renew it, and ship the new thumbprint, well before then.

**What never goes public:** the DLSS SDK's files, signing secrets, and reverse-engineering notes or tools. The
package scripts refuse a commit holding SDK files.
