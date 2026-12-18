# Assetto Corsa (experimental)

[Back to the README](../../README.md)

> **Experimental.** Sim-QVFR for the original Assetto Corsa is new: it has run well on the developer's PC, with
> Custom Shaders Patch and Content Manager, and needs players' runs on other PCs and headsets. Tell us how it goes,
> with a report from the launcher (**Game › Get help › Report an issue…**).

## Must-knows

- **You keep starting races from Content Manager.** The launcher doesn't start Assetto Corsa: you enable Sim-QVFR
  for it once (below), and from then on every race Content Manager starts runs with it.
- **Custom Shaders Patch (CSP) is required,** with its **single-pass stereo off** (Content Manager › Settings ›
  Custom Shaders Patch › VR tweaks). Without CSP, or with single-pass stereo on, Sim-QVFR stays off and the game runs
  as usual.
- **OpenComposite is required:** Assetto Corsa's VR speaks SteamVR's OpenVR, and Sim-QVFR works through OpenXR. You
  download OpenComposite and put one file in the game's folder yourself (below). SteamVR's OpenVR directly isn't
  supported.
- **Online play** is at your own risk: see [Online play and anti-cheat](online-play.md).

## One-time setup

### 1. OpenComposite for Assetto Corsa

OpenComposite is a separate free project ([GitLab](https://gitlab.com/znixian/OpenOVR), GNU GPL v3). Sim-QVFR doesn't
include it, and isn't made by its authors. This changes one file in Assetto Corsa's folder; your other SteamVR games
aren't affected.

1. **Close Assetto Corsa and Content Manager.**
2. **Download OpenComposite's 64-bit DLL:**
   <https://znix.xyz/OpenComposite/download.php?arch=x64&branch=openxr>
   If it arrives as a ZIP, unzip it: you need the `openvr_api.dll` inside.
3. **Open the game's folder:** in Steam, right-click Assetto Corsa, then **Manage › Browse local files**.
4. **Go to** `system\x64`.
5. **Keep a backup:** rename the `openvr_api.dll` that's there to `openvr_api.dll.original`.
6. **Copy the downloaded `openvr_api.dll` into that folder.**

The launcher's Assetto Corsa card (**Game** tab) says whether OpenComposite is in place. To undo it, delete
OpenComposite's file and rename `openvr_api.dll.original` back, or let Steam verify the game's files.

### 2. Custom Shaders Patch

Install CSP from Content Manager (**Settings › Custom Shaders Patch**) if you haven't. In its **VR tweaks**, leave
**single-pass stereo** off. The launcher's card checks both.

### 3. Enable Sim-QVFR for Assetto Corsa

1. In the launcher, pick **Assetto Corsa** in the game list on the left, then **Set up AC** (top right), or open the
   **Game** tab.
2. Click **Enable for Assetto Corsa** on the card **Start AC from Content Manager**.

That's all. Start a race from Content Manager as you always do.

What this does: Sim-QVFR registers its OpenXR add-on once for your Windows user (one entry in Windows' list of OpenXR
add-ons, pointing at the launcher's own folder). Assetto Corsa started by Content Manager then loads it by itself,
without the launcher running. **Disable** on the same card takes it out again; uninstalling Sim-QVFR takes it out too.
Updates and **Go back** keep it working (the folder stays the same).

## Every day

- **Start races from Content Manager.** The launcher doesn't need to be open.
- **Settings:** change them in the launcher between races; they apply at the next race start. In the headset menu,
  the focus size and focus density change at once; the **periphery's resolution applies at the next race**, and a
  **tighter view crop shows at once** while the game keeps rendering the race's starting view until the next race
  (the headset menu says so).
- **The headset menu, overlay and hotkeys** work as in the other games, and so do **Sharpening**, **Color** and the
  **helmet** (they change while you drive).
- **Logs:** each race writes its own session log in `games\ac\logs`; the newest 30 are kept, as for the other games.
  **Detailed logs** (Game tab, Diagnostics) stay on for every race until you switch them off: races started from
  Content Manager don't count them down.

## DLSS / FSR and frame generation

Both are **off until you turn them on**, and each is Assetto Corsa's own setting (your other games keep theirs).
After updating Sim-QVFR, **open the launcher once** before your next race: it switches both off for Assetto Corsa once
(settings from before this update may hold another game's choice). Until then a race runs without them, and the
headset says *"Open Sim-QVFR's launcher once, then turn on what you want for Assetto Corsa."*

**What the game needs:** Custom Shaders Patch with single-pass stereo off (as for Sim-QVFR itself), **anti-aliasing
(MSAA) on** in the game's video settings (2x, 4x or 8x; we have tested 4x), and **post-processing on**. We have run
them with Custom Shaders Patch 0.3.0 (preview 622) and Pure 3.59.

### DLSS (or FSR)

NVIDIA DLSS on an RTX card, AMD FSR on other cards: it smooths the whole picture (DLAA), and can draw the sharp area
smaller and upscale it if you pick a faster mode for it.

- **To switch it on:** in the launcher, pick **Assetto Corsa**, open the **Picture** tab, and turn on **Use DLSS** on
  the **DLSS** card (**Use FSR** on the **FSR** card on a PC without an NVIDIA RTX card). It applies at the next race.
- **In the headset:** a race started with it on shows its rows on the headset menu's **Picture** page: switch it off
  and on again, pick DLSS or FSR, the sharp area's mode and the presets, while you drive. A race started with it off
  has no DLSS rows: turn it on in the launcher for the next race.

### Frame generation

The game runs at half your headset's refresh rate and Sim-QVFR makes the frame between from the game's motion, so the
headset still gets its full rate.

- **To switch it on:** in the launcher, pick **Assetto Corsa**, open the **Picture** tab, and turn on **Frame
  generation** on its card. It applies at the next race. **Fixed 2x** (the default) makes every other frame;
  **Automatic** makes frames only while the game can't hold the headset's refresh. Fixed 2x is what we have tested in
  Assetto Corsa so far.
- **In the headset:** a race started with it on has a **Frame generation** section on the headset menu's **Perf.
  Enhancers** page: Off, Fixed 2x or Automatic, while you drive.
- **Don't use another frame generation** (VectorXR, the headset's own) at the same time.

DLSS and frame generation work together; switching one off in the headset leaves the other running.

### When one of them can't run

Sim-QVFR then leaves it off for that race, shows a short notice in the headset, and the game looks as it does without
it (never a broken picture). The notices:

- **"DLSS and FSR are off for this race"**, with one of:
  - *"Assetto Corsa doesn't draw its picture the way Sim-QVFR expects. Turn on post-processing in the game's video
    settings."*
  - *"Assetto Corsa draws its picture in a format Sim-QVFR can't upscale. The race runs without it."*
  - *"Sim-QVFR couldn't read the game's camera or depth. The race runs without it."*
  - *"NVIDIA DLSS and AMD FSR couldn't run on this PC. Sim-QVFR's log says why."*
- **"Frame generation is off for this race"**, with *"Sim-QVFR couldn't read the game's camera or depth."*
- **"DLSS, FSR and frame generation are off for this race"**: both stopped in the same race, with the reason for each.
- With **anti-aliasing (MSAA) off**, Sim-QVFR itself stays off for the race ("Sim-QVFR is off", below), and both with
  it.

### Known issues

- **With DLSS on,** faint road detail such as tyre marks can fade in and out where you look, and the sharp area can look
  very slightly brighter than around it.
- **With frame generation on,** other cars can smear for the first seconds of a race, until Sim-QVFR has learned them.
  Cars Sim-QVFR can't measure, and wheels, can show artefacts in the frames it makes.

## When the headset says "Sim-QVFR is off"

The game then runs as it would without Sim-QVFR, and the notice says why. For Assetto Corsa:

- **Custom Shaders Patch isn't installed:** install it from Content Manager.
- **CSP's single-pass stereo is on:** turn it off in Content Manager (Settings › Custom Shaders Patch › VR tweaks).
- **The eyes couldn't be widened:** Sim-QVFR draws the sharp area beside each eye in the same pass, which needs a
  little more graphics memory. If the graphics card didn't have it, Sim-QVFR stays off for that race; lower the
  periphery's resolution, or close other programs using graphics memory, and start the next race.
- **Nothing could be put together** in the race's first seconds: Sim-QVFR gives up for that race and says so. A
  report from the launcher helps us find out why.

## Known limits

- **The periphery's resolution applies at the next race,** not while you drive: Sim-QVFR sets it when the race
  starts. **The view crop** shows at once where you crop more than at the race's start (the edges go dark, the focus
  area stays inside); the game renders the smaller view, and any side you crop less, from the next race. With the
  helmet on, the crop applies at the next race.
- **Post-processing:** Sim-QVFR gives the sharp area the game's own look by running the game's post-processing on it.
  With post-processing off, YEBIS depth of field, or some CSP filters it doesn't know yet, it uses an approximate
  colour match instead: the sharp area may then look slightly different from around it.
- **SteamVR's OpenVR directly isn't supported:** OpenComposite is required (above).
- **Single-pass stereo** (CSP) isn't supported yet.

## Content Manager run as administrator

If Content Manager runs as administrator (for example "Run this program as an administrator" in its properties, or on
a PC with User Account Control turned off, where an administrator's programs all run that way), Assetto Corsa starts as
administrator too, and Windows' OpenXR then ignores add-ons registered for your user only. Sim-QVFR is then registered
machine-wide as well:

- **Sim-QVFR's launcher running as administrator** (as it does on a PC with User Account Control off): **Enable for
  Assetto Corsa** registers it for your user and machine-wide in the same click, with no extra question. The card shows
  both, and **Disable** takes out both.
- **The launcher running normally:** when it finds Content Manager or Assetto Corsa set to run as administrator (or
  running that way), the card shows **Programs run as administrator › Enable…**, which registers Sim-QVFR machine-wide
  too; Windows asks for administrator rights once. **Disable** takes out both (Windows asks again for the machine-wide
  one).

Otherwise the card doesn't show this part. Uninstalling Sim-QVFR takes out both registrations.

## Other OpenXR programs

Windows loads a registered OpenXR add-on into every OpenXR program, as it does for any other. Sim-QVFR does nothing in
any program but Assetto Corsa (`acs.exe`): no files, no logs, no changes; every call passes straight through. To keep it
out of one program altogether, set the environment variable `DISABLE_XR_APILAYER_SIM_qvfr=1` for it. Games you start
from the launcher run with the launcher's own copy, as before.

## What Sim-QVFR does in Assetto Corsa

Sim-QVFR draws each eye's periphery at a lower resolution and the area you look at (or the centre, without eye
tracking) sharper, in the same pass as the eye: with NVIDIA's multi-view rendering on an RTX 20 series or newer,
else Sim-QVFR's own. Nothing of the game's code or files is changed (only the OpenComposite file you put in place
yourself).
