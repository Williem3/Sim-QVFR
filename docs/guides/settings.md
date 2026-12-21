# Settings guide

Every setting is in the launcher window (`sim-qvfr-launcher.exe`), and your choices are saved for you. Most can
also be changed in the headset while you play. This guide explains what to set first and what each part of the
launcher does, in plain words.

[Back to the README](../../README.md) · Le Mans Ultimate players: the
[LMU optimization guide](../LMU-OPTIMIZATION-GUIDE.md) goes further.

## Contents

- [Start here](#start-here)
- [Words you'll see](#words-youll-see)
- [The launcher's tabs](#the-launchers-tabs)
- [Changing settings while you play](#changing-settings-while-you-play)
- [Optional extras](#optional-extras)
- [Profiles](#profiles)

## Start here

1. **Pick your game** in the list on the left. Each game keeps its own settings.
2. **On the Overview, pick Balanced.** **Performance** gives more frames, **Quality** a sharper picture. Try the
   others once you've played with Balanced.
3. **Try a busy scene with the performance overlay on** (Ctrl+Alt+P) and watch the frame rate: a race start, city
   traffic in a truck sim, a big airport in X-Plane.
4. **Short of frames?** Change one thing at a time, in this order:
   1. Lower **Periphery resolution** (**Picture › Resolution**). It's the outer view, seen out of the corner of your
      eye, so it costs the least picture quality.
   2. Make the **focus area** smaller (**Picture › Foveation**), especially with eye tracking.
   3. Lower **Focus density**.
5. **Frames to spare?** Raise **Focus density** first: it makes what you look at sharper.

Hover over the **ⓘ** next to any setting in the launcher to see what it does and what it costs.

## Words you'll see

| Word | What it means |
| --- | --- |
| **Focus area** (sharp area) | The part of the view drawn at full sharpness: the middle, or where your eyes look with eye tracking. |
| **Periphery** | Everything around the focus area, drawn at a lower resolution. |
| **Periphery resolution** | How sharp the periphery is, as a share of your headset's recommended resolution. Lower = more frames. |
| **Focus density** | How sharp the focus area is. 100% matches your headset's own sharpness where you look; above 100% is sharper still (more detail and smoother edges and text) and costs more, the image sent to the headset growing with it; below is softer. 50% to 400%. |
| **Eye tracked / Fixed** | Whether the focus area follows your eyes or stays in the middle. |
| **QVFR** | Quad View Foveated Rendering: the method Sim-QVFR uses (two views per eye, one wide and soft, one small and sharp). |

## The launcher's tabs

- **Overview:** the **Performance / Balanced / Quality** profiles, and how your last sessions ran.
- **Picture:** **Resolution** (periphery resolution, focus density, sharpening), **Foveation** (the focus area's size
  and shape, and whether it follows your eyes), plus per-game cards such as DLSS.
- **Headset:** the performance overlay, the helmet overlay, **Hotkeys** (keyboard keys, or wheel, joystick or
  controller buttons, for the headset menu and the overlay).
- **Game:** **Launch checks** (anything that would stop Sim-QVFR working, with the fix), **Diagnostics** (your last
  session compared with the one before), **Get help**, and game-specific options.

Each card says when its settings apply:

- **Changes now:** reaches the game while it runs.
- **Now when lowered:** lowering it reaches the running game at once; raising it above what the game started with
  waits for the next start.
- **Next game start:** takes effect the next time you launch.

**Find a setting** (Ctrl+K) jumps to any setting by its name, and **Undo** (Ctrl+Z) takes back the last change.

## Changing settings while you play

Press **Ctrl+Alt+arrow keys** (or the button you set in **Headset › Hotkeys**) to open the **headset menu**.
Up and down choose a setting, left and right change it. Changes apply straight away and are saved. Its pages are
tabs, and their sections the launcher's cards, by the same names: **Picture** (Resolution, the game's upscaler:
DLSS or FSR and DLSS-NR, or Foveated DLSS and Frame generation; Vision), **Foveation**, **View** (View & helmet),
**Headset** (Headset menu, Performance overlay, Clock) and **Game** (CPU). The tabs under the title show where you are: on the
top line, **Page**, left and right go to the page before or after. A long page scrolls; arrows at its right edge
show there is more above or below. With the
performance overlay on, the menu shows your GPU and CPU frame times, the time left in the frame and the share of missed
frames beside its title, stays open 15 s after your last press (6 s without the overlay), and the overlay's frame
graph marks each change with a white tick, so you can see what a step did.

Live changes can go down from what the game started with, and back up to it, but not above it: **launch with your
highest settings, then lower them in the headset.** A setting above the launch size shows its value in red with what
renders now, for example "185% (160% now)".

**Auto-fit to headset rate**, in the Resolution section of the headset menu's Picture tab (QVFR; not in the truck simulators), tunes
for you: press **Right** and keep driving. It measures your GPU time for a few seconds at a time and sets the periphery
resolution, focus density and focus size to fill about 88% of the frame budget (90 fps at 90 Hz). It lowers them when
frames run late and raises them, up to the launch size, when there's headroom. **Left** puts back what you had. It
can't help when the CPU limits the frame rate, and it says so. A game whose resolution changes apply only at its next
launch doesn't offer it: it measures each step while you drive.

| Keys | What it does |
| --- | --- |
| Ctrl+Alt+arrows | Open and use the headset menu |
| Ctrl+Alt+P | The performance overlay (frame rate, GPU and CPU load): off, compact, full |
| Ctrl+Alt+V | Open or close the helmet visor (when the helmet overlay is on) |

## Optional extras

These are off until you turn them on.

- **Performance overlay** (all games): a small panel in your headset with your frame rate and how hard the GPU and
  CPU work. **Ctrl+Alt+P** in the game turns it on and off at any time, or the launcher's **Headset › Performance
  overlay**.
- **Sharpening** (all games; **Picture › Resolution** or the headset menu): a crisper focus area. If the view looks soft,
  start low and raise it a little at a time while you play; too much makes it shimmer. X-Plane 12 sharpens on its own too, so start lower there.
- **View crop** (Le Mans Ultimate, Assetto Corsa EVO, Assetto Corsa Competizione): stops the game drawing the edges
  of your view that a helmet would hide anyway, for extra frames.
- **Helmet overlay** (Le Mans Ultimate, Assetto Corsa EVO, Assetto Corsa Competizione): a helmet visor around your
  view. You can swap in your own helmet images.
- **Turbo mode** (all games; **Game › CPU** or the headset menu's Game page): the game stops waiting for the headset
  at the start of each frame and starts its next frame's work while the headset waits for its display slot. It can
  give more frames when the CPU limits them, perhaps with a little more latency. Don't turn on OpenXR Toolkit's
  Turbo mode as well (the Launch checks tell you); it stays off while VectorXR's frame generation is on.
- **Eye off** (Le Mans Ultimate; **Headset**): for a player who sees with one eye. The chosen eye shows black and the
  game draws much less for it. With both eyes seeing, leave it at None.
- **DLSS** (Le Mans Ultimate, Assetto Corsa EVO; NVIDIA RTX) **or FSR** (Le Mans Ultimate, other cards): see the
  [LMU guide](le-mans-ultimate.md#dlss-and-fsr) and the [ACE guide](assetto-corsa-evo.md#good-to-know).
- **DLSS** (Assetto Corsa Competizione, NVIDIA RTX): DLAA on your side vision and DLSS on the sharp area, through ACC's
  own DLSS; see the [ACC guide](assetto-corsa-competizione.md#dlss).

## Profiles

The profile menu in the top bar saves your own settings under a name. **Manage profiles…** there can **Share** a
profile as a line of text to swap with friends, and **Paste** one they sent you.
