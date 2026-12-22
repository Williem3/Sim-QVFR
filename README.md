<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/brand/sqvfr-wordmark-on-dark.png">
    <img src="assets/brand/sqvfr-wordmark-on-light.png" alt="Sim-QVFR" width="360">
  </picture>
</p>

# Sim-QVFR

**More frames per second in VR, with a sharp picture where you're looking.**

Sim-QVFR is a mod manager for foveated rendering in VR sims. Its core draws the part of the view you're looking at in
full sharpness and the rest at a lower resolution. Your eyes only see fine detail in a small area, so you barely notice,
but your graphics card does far less work. Each game comes as a **mod**: Sim-QVFR's own for the sims below, and
community mods for more.

<p align="center">
  <img src="docs/images/launcher-overview.png" alt="The Sim-QVFR launcher's Overview: your games on the left, a profile to pick, and Launch" width="900">
</p>

- **Without eye tracking** (Quest 2, Quest 3, Index, Reverb…) the sharp area stays in the middle of your view. It
  still works: you just keep it a bit larger.
- **With eye tracking** (Quest Pro, Pimax Crystal, Varjo, Bigscreen Beyond 2e…) the sharp area follows your eyes, so it
  can be small and the savings are bigger.

How many frames you gain differs widely with your headset, PC, game and settings, so we don't quote numbers. It helps
most when your graphics card is what holds you back. **See your own gain:** **Game › Diagnostics › Next launch without
QVFR** starts the game once without it, and the Diagnostics page compares the two sessions.

## New in 2.0

- **Games are mods.** Pick the games you play at first start; each one updates on its own, so a fix for one sim
  doesn't wait for a full release. Community mods can add more games. See [Games and mods](#games-and-mods).
- **Frame generation** for Le Mans Ultimate and Assetto Corsa EVO (**Picture › Frame generation**): the game runs at
  half the headset's refresh and Sim-QVFR makes the frame in between. **Automatic** only does it while the game can't
  keep up. ACC, ATS and ETS2: coming soon.
- **Zip or installer,** your choice (see [Install](#install)).
- **Your 1.2 settings come along** automatically.
- **The launcher hides to the system tray** once the game starts, and closing it keeps it there (both can be turned
  off in **Settings › System tray**).

## Is it for me?

| Game | Status | Before you start |
| --- | --- | --- |
| **Le Mans Ultimate** (LMU) | Beta | Steam, version 1.4.2.0. [LMU guide](docs/guides/le-mans-ultimate.md) |
| **Assetto Corsa EVO** (ACE) | Beta | Steam. Turn off the game's own foveated rendering. [ACE guide](docs/guides/assetto-corsa-evo.md) |
| **Assetto Corsa Competizione** (ACC) | Beta | Steam, version 1.10.4 only (on another version Sim-QVFR stays off until an update). Needs a one-time VR setup first, and DLSS on in ACC's video settings for Sim-QVFR's DLSS. [ACC guide](docs/guides/assetto-corsa-competizione.md) |
| **X-Plane 12** | Beta | Steam, version 12.4.3-r2. [X-Plane guide](docs/guides/x-plane-12.md) |
| **American Truck Simulator** (1.62.2.2), **Euro Truck Simulator 2** (1.62.3.3) | Experimental | Steam. [Truck sims guide](docs/guides/truck-simulators.md) |
| **Assetto Corsa** (AC) | Experimental | Steam, with Custom Shaders Patch (single-pass stereo off) and OpenComposite; races started from Content Manager as usual, after a one-time Enable in the launcher. [AC guide](docs/guides/assetto-corsa.md) |
| **rFactor 2** (rF2) | Experimental | Steam, in VR through OpenComposite. Tell us how it runs, with a report from the launcher. |

### What each game gets

| | LMU | ACE | ACC | X-Plane 12 | ATS / ETS2 | rF2 |
| --- | :---: | :---: | :---: | :---: | :---: | :---: |
| Foveated rendering, eye tracked or fixed | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Headset menu and performance overlay | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Multi-view rendering (fewer passes per frame) | ✅ | ❌ | ❌ | ❌ | ✅ | ❌ |
| Foveated DLSS (NVIDIA RTX) | ✅ | ✅ | ✅ | ❌ | ✅ | ❌ |
| AMD FSR 3.1/4 (other cards) | ✅ | ❌ | ❌ | ❌ | ✅ | ❌ |
| Frame generation | ✅ | ✅ | Soon | ❌ | Soon | ❌ |
| Game Lighting Enhancement | ✅ | ❌ | ❌ | ❌ | ❌ | ❌ |
| CAS sharpening | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Color correction | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| View crop and helmet overlay | ✅ | ✅ | ✅ | ❌ | ❌ | ❌ |
| GPU regulator | ✅ | ❌ | ❌ | ❌ | ❌ | ✅ |

**After a game update**, its mod turns itself off and the game runs as normal until the mod is updated. The launcher
shows when an update is ready. Le Mans Ultimate is the exception: it keeps running on newer builds and beta branches,
untested until a release names them.

**Headsets:** any PC VR headset whose software supports OpenXR, which today is nearly all of them: Meta Quest and
Pico (through Virtual Desktop; Quest also through Quest Link or Air Link), Pimax, Varjo, Bigscreen, Valve Index and
other SteamVR headsets. [Headset setup](docs/guides/headsets.md) says what to pick in each headset's software.

**Graphics cards:** any card that runs your game in VR. Foveated DLSS needs an NVIDIA RTX card; Le Mans
Ultimate and the truck sims offer AMD FSR 3.1/4 on other cards (see the table above).

## Before you install: three things to know

> - **Online play is at your own risk.** Sim-QVFR doesn't guarantee that a game with online multiplayer won't kick or
>   ban you for running it (league racing, convoys, online flying). Le Mans Ultimate starts offline by default; its
>   opt-in **Run with anti-cheat** option may get your account **banned**. Read
>   [Online play and anti-cheat](docs/guides/online-play.md) before you play online.
> - **Unofficial and experimental.** Sim-QVFR isn't made or approved by Kunos Simulazioni, Laminar Research,
>   Studio 397 or SCS Software. It can crash the game, and a game update can stop a mod working until it's updated
>   too (it then turns itself off and the game runs as normal).
> - **Report problems here, not to the game's makers,** when they happen with Sim-QVFR running
>   (see [Getting help](#getting-help)).

## Install

From the [Releases page](https://github.com/Williem3/Sim-QVFR/releases) (under **Assets**), take one of the two:

| | **Installer** (`sim-qvfr-setup-2.0.0.exe`) | **Zip** (`sim-qvfr-2.0.0.zip`) |
| --- | --- | --- |
| Setup | Run it. No administrator rights needed. | Unzip into a folder of your own, for example `Documents\Sim-QVFR` (not under `Program Files`). |
| Start | Start menu: **Sim-QVFR** | `sim-qvfr-launcher.exe` in that folder |
| Remove | Windows **Settings › Apps** (your settings stay unless you choose otherwise) | Delete the folder |

Then:

1. **Start your headset's software** (Virtual Desktop, Pimax Play, Meta Quest Link, SteamVR…), and Steam for a
   Steam game. Quest and Pico owners: see [Headset setup](docs/guides/headsets.md#virtual-desktop-quest-pico)
   for which option to pick.
2. **Start the launcher and tick the games you play.** It fetches their mods.
3. **Pick your game** in the list on the left and **click Launch** (top right). The launcher starts the game in VR
   with Sim-QVFR on: you don't need any VR launch options of your own.

**Always start the game from the launcher** when you want Sim-QVFR. Started from Steam or a shortcut, it runs
without it. If something stops it working, **Game › Launch checks** says what and how to fix it; **Choose folder…**
there points the launcher at a game it can't find.

**Coming from 1.2?** Your settings come along. Updating in place moves them over on the first start; a new folder or
the installer offers to import them (later too: **Settings › Earlier settings › Import from Sim-QVFR 1.2**). The
launcher tells you what moved and keeps a copy of the old settings in `backup\`.

## Your first session

1. **On the launcher's Overview, pick Balanced.** **Performance** gives more frames, **Quality** a sharper picture.
2. **Press Ctrl+Alt+P in the game** to show the performance overlay: your frame rate and how hard the GPU and CPU
   work.
3. **Try a busy scene,** where frames matter: a race start with a full grid, city traffic in a truck sim, a big
   airport in X-Plane.
4. **Still short of frames? Lower the periphery resolution** (the outer part of your view) first: you see it out of
   the corner of your eye, so it costs the least picture quality.
5. **Change things while you play** with the headset menu: **Ctrl+Alt+arrow keys** (up and down pick a setting,
   left and right change it). Changes are saved.

| Keys | What it does |
| --- | --- |
| Ctrl+Alt+arrows | Open and use the headset menu |
| Ctrl+Alt+P | The performance overlay: off, compact, full |
| Ctrl+Alt+V | Open or close the helmet visor (when the helmet overlay is on) |

You can set wheel, joystick or controller buttons for these in **Headset › Hotkeys**. Every setting, what it does and
what to try first: [Settings guide](docs/guides/settings.md). Le Mans Ultimate players chasing frames: the
[LMU optimization guide](docs/LMU-OPTIMIZATION-GUIDE.md).

## Games and mods

The core does the foveated rendering, the headset menu, the overlay and the launcher. Everything game-specific lives
in a mod, one per game (the two truck sims share one). Manage them in **Settings › Mods**.

- **Sim-QVFR's own mods** cover the games above. Add more later from **More games from Sim-QVFR**, or remove one you
  don't play.
- **Community mods** come as a zip: **Add Mod…** and pick it. Nothing loads until you approve that exact file.
- **Each mod updates on its own.** An **Update** button appears beside it, and **Go back** returns to the version
  before.
- **A mod can bring its own settings,** as cards or a tab of its own in the launcher.
- **Report an issue** sends a mod's problem to its author, and a core problem here.

Each mod wears a badge, so you know what you're running:

| Badge | What it means |
| --- | --- |
| **Official** | Sim-QVFR's own, signed. The only kind that loads in an anti-cheat launch. |
| **Approved** | A community mod you approved. *Signed* ones can be allowed online; *unsigned* ones run offline only. |
| **Patches game code** | The mod changes the game's own code. It asks you separately, and never loads with anti-cheat. |

If a community mod crashes the game twice in a row, the launcher names it and offers to launch without it.

**Making a mod?** The [mod SDK](sdk/README.md) has the workflow, the rules, a demo game and a complete example mod.

## Getting help

1. **Open Game › Launch checks in the launcher.** It explains most problems and how to fix them.
2. **Check [Troubleshooting](docs/guides/troubleshooting.md)** for the common ones: the game starts on the desktop
   instead of in VR, Sim-QVFR doesn't seem to be on, the picture looks zoomed in, frames are no better.
3. **Still stuck? Use Report an issue…** in the launcher's **Game › Get help**. Describe what happened and it
   collects the logs and opens a GitHub issue for you (you need a free GitHub account).

**Updates:** a dot by the version at the bottom of the launcher's game list means a new Sim-QVFR is out, and a mod
with an update shows it in **Settings › Mods**. Your settings are kept either way.

## All guides

**Setting up**
- [Headset setup](docs/guides/headsets.md): Quest and Virtual Desktop, Pimax and Varjo, SteamVR, eye tracking
- [Settings guide](docs/guides/settings.md): every launcher setting in plain words, and the optional extras
- [Online play and anti-cheat](docs/guides/online-play.md)
- [Troubleshooting](docs/guides/troubleshooting.md)

**Your game**
- [Le Mans Ultimate](docs/guides/le-mans-ultimate.md), and the
  [LMU optimization guide](docs/LMU-OPTIMIZATION-GUIDE.md) for the most frames
- [Assetto Corsa EVO](docs/guides/assetto-corsa-evo.md)
- [Assetto Corsa Competizione](docs/guides/assetto-corsa-competizione.md), and its one-time
  [VR setup through OpenComposite](docs/acc-opencomposite.md)
- [Assetto Corsa](docs/guides/assetto-corsa.md) (experimental: Content Manager, CSP and OpenComposite)
- [X-Plane 12](docs/guides/x-plane-12.md)
- [American Truck Simulator and Euro Truck Simulator 2](docs/guides/truck-simulators.md)

**For the curious**
- [How it works](docs/guides/how-it-works.md): foveated rendering, multi-view rendering, what Sim-QVFR touches in
  each game
- [Mod SDK](sdk/README.md): build a mod for another game

## Show your appreciation

If Sim-QVFR has given you smoother VR, extra FPS, or room to turn up the resolution, please consider donating.

[![Donate on Ko-fi](https://img.shields.io/badge/Donate-Ko--fi-FF69B4?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/williem3)

## Thanks

Thanks to [DSuzuki35](https://github.com/DSuzuki35) for the breakthrough in
[LMU-Quad-View-Mod](https://github.com/DSuzuki35/LMU-Quad-View-Mod) and for the starter launcher,
both of which helped the early development of Sim-QVFR.

Thanks to [ClarkCheekyKent](https://github.com/ClarkCheekyKent) for
[Cheeky Foveated DLSS](https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS), which brought Foveated DLSS,
DLSS-NR and frame generation to earlier versions of Sim-QVFR, and for his permission to integrate it. Sim-QVFR 2.0
uses its own Foveated DLSS instead.

Thanks to [danoveb](https://github.com/danoveb) (Dan-Ove Brantholm), who built the base of Sim-QVFR's rFactor 2
support and contributed the launcher's game switch (`-<game id>`, which starts that game with its own settings).

Thanks to [fabz011](https://github.com/fabz011), who found that Sim-QVFR's DLSS took the bloom off Le Mans
Ultimate's lights at night and made the first fix, which led to the Light glow setting; his method is its
Bright lights choice.

Thanks to ecstra for [ACEvoPerf](https://github.com/Williem3/ACEvoPerf), open source under the MIT licence.
Its way of finding Assetto Corsa EVO's engine settings by name solved the problem of turning on the game's own
single-pass stereo, which QVFR in Assetto Corsa EVO is built on, without depending on addresses that change with
each game update.

## Licence

Sim-QVFR is free to use, change and share for any **noncommercial** purpose under the
[PolyForm Noncommercial License 1.0.0](LICENSE.md). Commercial use needs the author's permission.

**Credit is required.** If you share any part of Sim-QVFR, changed or not, include `LICENSE.md`
(or a link to it) and these lines:

```
Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
```

The mod SDK is the exception: everything in `sdk/`, and its headers `src/mod_api/mod_api.h`, `mod.hpp` and
`mod_status.hpp`, are under the MIT licence ([sdk/LICENSE](sdk/LICENSE)), so mods built with it may use any licence.

Third-party parts keep their own licences: see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Releases built
with DLSS contain NVIDIA's DLSS SDK (its NGX library in `sim-qvfr.dll`, and `nvngx_dlss.dll`). These parts are
NVIDIA's and aren't covered by the PolyForm licence. Their terms are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md), with NVIDIA's licence in the release's `licenses` folder. In
short: use them only as part of Sim-QVFR; don't modify, reverse engineer or redistribute them (to share
Sim-QVFR, share the link to its release); NVIDIA gives no warranty for them. Releases with AMD FSR include AMD's
FidelityFX files under AMD's licence (`licenses\AMD-FidelityFX-SDK-LICENSE.md`).

## For developers

Building from source, settings files, test tools and how the layer works are in
[CONTRIBUTING.md](CONTRIBUTING.md). Game mods: the [mod SDK](sdk/README.md).
