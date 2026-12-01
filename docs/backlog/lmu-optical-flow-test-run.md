# LMU optical flow: the one test run (two short launches)

Build: `E:\Development\ReverseEngineer\ace-quadview-optical-flow\build\Release\sim-qvfr-launcher.exe`
(branch feature/lmu-optical-flow, built with NVIDIA's Optical Flow SDK 5.0.7, DLSS SDK and FSR SDK).

Car tracking is installed at launch or not at all, so one launch can't A/B tracking and flow. The run is two short
launches, back to back, same everything else: **A flow**, then **B tracking**. Everything is already set in
`build\Release\sim-qvfr.ini`: your own settings from the installed Sim-QVFR (player sections), then:

| Key | Value | Why |
|---|---|---|
| `[launcher] game` | `lmu` | opens on LMU |
| `[dlss] on` | `1` | the flow feeds DLSS's vectors |
| `[dlss] car_vectors` | `1` | the other cars' motion on |
| `[dlss] car_motion` | `flow` | launch A takes the cars' motion from the optical flow |
| `[quad] car_light` | `1` | on as saved, so launch A shows it turned off, greyed, and the notice |
| `[experiment] lmu_mvr_timing` | `1` | the hooks' and the tracking's CPU, every 900 frames |
| `[experiment] lmu_dlss_flow`, `lmu_dlss_flow_keep_cars`, `lmu_glow_trail_cycle`, `lmu_car_vectors_ab` | `0` | no test overrides |

The original is kept beside it as `sim-qvfr.ini.before-preset`.

## Same for both launches

- Same track, car, time of day and weather (daylight is fine: the flow works on any light; Game Lighting Enhancement
  only matters at night).
- A full AI field, so many cars are on screen: start from the back of the grid (a race start) or a practice with AI.
- About **2 minutes on track**, then quit to the desktop. The log lines come every 900 frames (about 10 s), so
  2 minutes is plenty.

## Launch A: optical flow

1. Start the launcher above. Before launching, look at the Picture tab:
   - **Game Lighting Enhancement** card: its switch greyed, with "Off while Optical flow is used for DLSS car motion".
   - **DLSS** card, advanced options: "Cars' motion from" set to **Optical flow**.
2. Launch LMU. At the start, the headset shows a notice once: **"Game Lighting Enhancement is off"**.
3. Open the headset menu's Colour page: Game Lighting Enhancement reads **"Off (optical flow)"**, doesn't change when
   you press it, and its note says why.
4. Drive about 2 minutes in traffic. Watch for:
   - **Car edges**: blocky or smeared edges on cars passing alongside and ahead (the flow works in 8x8-pixel blocks).
   - **Ghosting**: trails behind cars, or cars leaving a smear on the road behind them.
   - **Road and kerb sharpness**: road texture, kerbs and barriers should be as sharp as before (the flow only
     replaces vectors where the depth says something moved on its own).
   - **Cockpit and mirrors**: unchanged (nearer than 2.5 m keeps the reprojection).
5. Quit to the desktop.

## Launch B: tracking

1. In the launcher's DLSS card, advanced options: set "Cars' motion from" to **Tracking**. The Game Lighting
   Enhancement card's switch is no longer greyed: **turn it off** for this launch, so both launches compare without the
   lighting.
2. Launch, same track, car and field, about 2 minutes, the same things to watch, then quit.

What to tell me: how A's cars looked against B's (edges, ghosting, road), and anything odd. I read both logs from
`build\Release\logs\` myself.

## What the logs answer

Launch A (`lmu dlss flow:` lines):
- Started: `NVIDIA's optical flow API loaded (built for 5.0, the driver offers ...)`; `eye 0's flow made: ...` and
  eye 1's (input size, grid, hints, cost, grey or RGBA input); `eye N's flow reads the scene directly` or
  `copies the eye from the scene first (...)`; `first vectors merged with the flow (...)`. A refusal would read
  `off for this session: ...`.
- Lighting: `lmu dlss flow: Game Lighting Enhancement off for this run ...`, `game lighting enhancement: off for this
  run ...`, `notice: Game Lighting Enhancement off for the optical flow`.
- Cost, every 900 frames: `over 900 frames: N eye flows, N views merged, N failures; CPU x ms a frame (... copy+luma,
  hints, NvOFExecute, decode, merge, rest), GPU x ms an eye flow (...), x ms a view's merge (...): about x ms a frame
  with both`.
- No car tracking: no `lmu mvr: car tracking's own CPU` lines; `lmu mvr: this code's CPU in the context hooks` for
  the hooks that remain.

Launch B:
- `lmu mvr: car tracking's own CPU x ms per frame (...)` and `car tracking's hooks' calls in all ...`: what the flow
  saves.
- `lmu mvr: this code's CPU in the context hooks`: compared with A's, the render thread's difference.

From both: the overlay's CPU and GPU frame times in the session logs (A against B), the flow's CPU against the
tracking's CPU, and the flow's GPU (eye flows plus merges per frame) against what the tracking's slot targets cost.

## After the run

Put the ini back to your normal settings (or I do it): `car_motion=tracking`, `car_light` as you want it,
`lmu_mvr_timing=0`.
