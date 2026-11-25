# Sim-QVFR mod SDK

Everything you need to build a game mod for Sim-QVFR: one DLL per game that tells Sim-QVFR's core how that game draws,
so the core can give it quad-view foveated rendering and everything built on it.

**Start with [AGENTS.md](AGENTS.md).** It explains what a mod is for, the rule for how it hooks into a game, and what
to fill in for each feature. It is written for coding agents and people alike.

> The mod manager is on Sim-QVFR's **nightly** channel. The ABI (version 1) can still grow, so rebuild your mod when
> a nightly says it changed.

## What's here

| Path | What it is |
| --- | --- |
| `AGENTS.md` | The rules and the feature guide (`CLAUDE.md` points to it) |
| `include/mod_api.h` | The C contract between the core and a mod |
| `include/mod.hpp` | A header-only C++ wrapper: derive from `sqvfr::Mod`, override what your game does |
| `cmake/SqvfrMod.cmake` | `sqvfr_add_mod()`: builds the DLL and the zip players add |
| `schemas/` | JSON schemas for `mod.json` and `settings.json` |
| `examples/hello/` | The smallest mod: it identifies the game, reads its settings and logs a line |
| `symbols/` | The debug symbols of the nightly this SDK came with (the layer, the launcher, Sim-QVFR's own mods) |

Get the SDK as `sqvfr-sdk-<version>.zip`, built with each nightly: it has the headers in `include/`. In the Sim-QVFR
repository they are in `src/mod_api/`, and `SqvfrMod.cmake` finds them there.

## Making a mod, step by step

You need Windows, Visual Studio 2022 or newer (the Build Tools are enough, with the C++ workload) and CMake 3.21 or
newer.

1. **Copy `examples/hello`** to a folder of your own and rename it. In `mod.json`, set your own `id`, `name`,
   `author`, `version`, `dll` (`sim-qvfr-<id>.dll`) and `games`. In `CMakeLists.txt`, point `include(...)` at this
   SDK's `cmake/SqvfrMod.cmake`.
2. **Build it and make the zip:**
   ```
   cmake -S . -B build -A x64
   cmake --build build --config Release --target sqvfr_mod_zip_hello
   ```
   CMake picks the newest Visual Studio installed. The target is `sqvfr_mod_zip_<name>`, after the name you pass to
   `sqvfr_add_mod` in `CMakeLists.txt`. This writes `build/sqvfr-mod-<id>-<version>.zip`.
3. **Add it.** Drop the zip on the Sim-QVFR launcher window, or use **Settings > Mods > Add a mod…**. Confirm.
4. **Approve it.** In **Settings > Mods**, press **Approve** on your mod. Approval covers this exact file, so each
   rebuild needs approving again.
5. **See its settings.** The example names ATS and ETS2 in `games`, so its two settings show on those games' Game tab
   (**Mod settings**). It doesn't run in them: Sim-QVFR's own mod serves those games.
6. **Point it at your game.** Replace `games` with your game's entry (AGENTS.md section 7: its `exe`, Steam folder
   and app id). Build and add it again, and approve it. The launcher lists your game; launch it from there, then
   open the game's log (**Game › Get help › Open logs folder**). The example writes
   `hello mod: running in <your game>, feeling calm`.

From there, climb AGENTS.md's ladder (section 4) one rung at a time. For a new game, add its entry to `mod.json`
(AGENTS.md section 7): the launcher then lists it.

## Developer mode: no approval after each rebuild (nightly builds)

Approving your mod again after every build gets old fast. On a nightly build, point Sim-QVFR at your build folder
instead: in the `sim-qvfr.ini` beside the launcher, under `[mods]`, set

```
developer_mode=1
developer_folder=C:\path\to\your\mod\build\mods\Release
```

(the folder that holds your mod's folder, `<id>\` with its DLL and `mod.json`, as `sqvfr_add_mod` builds it). The
mods there then load without approval, so each rebuild runs at the next launch; you don't add the zip at all. The
launcher's **Settings > Mods** says **Developer mode is on** and lists them under **Developer folder**.

Developer mode is for your own machine only: it exists in nightly builds alone (never a stable release), mods from the
developer folder never run while a game's anti-cheat is active (whatever their signature or Allow online), and they're
still labelled third-party in the logs and reports. Set `developer_mode=0` when you're done.

## When it crashes: Sim-QVFR's or yours?

A crash inside your mod's own code or hooks is yours to fix. The SDK's `symbols\` folder tells the two apart: it has
the debug symbols (public symbols: function names, no source) of the nightly the SDK came with, at each binary's path
in the package (`symbols\layer\sim-qvfr.pdb` for `layer\sim-qvfr.dll`, `symbols\sim-qvfr-launcher.pdb`,
`symbols\mods\<id>\` for Sim-QVFR's own mods).

- **In a debugger** (Visual Studio, WinDbg) attached to the game: add the SDK's `symbols\` folders to the symbol path
  (Visual Studio: Tools > Options > Debugging > Symbols; WinDbg: `.sympath+ <sdk>\symbols\layer` and so on). Frames in
  `sim-qvfr.dll` then show Sim-QVFR's function names; frames in your DLL use your own PDB.
- **From a crash dump** (the game's own, or a Windows minidump): open it in WinDbg with the same symbol path and run
  `!analyze -v`. The faulting module says whose it is: `sim-qvfr-<your id>.dll` is yours, `sim-qvfr.dll` (or one of
  Sim-QVFR's own mods) is ours, so report it to Sim-QVFR with the dump, your mod's name and version, and the session
  log.
- The symbols match one nightly exactly. Use the SDK from the same nightly as the Sim-QVFR you test with.

## Shipping it

- Hand players the zip. They add it the same way you did.
- To let players run it in online, anti-cheat-protected sessions, sign the DLL with **your own** code-signing
  certificate (Authenticode). Players must also turn on **Allow online** for it. Unsigned mods never run online.
- Optional: put a `SHA256.txt` in the zip (`<sha256>  <file>` per line), so a damaged download is refused.
