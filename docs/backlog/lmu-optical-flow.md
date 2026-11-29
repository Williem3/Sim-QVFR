# LMU: NVIDIA Optical Flow for DLSS's motion vectors (experiment)

Code: `src/engine/nvof_flow.h` / `.cpp` / `_shaders.h`, wired in `src/engine/dlss_views.cpp` (`run_view`), keys in
`src/games/lmu/dlss_flow_key.h` and `adapter.cpp`.

## Where the vectors' cost really is

- **The world and the cockpit**: one full-screen GPU pass (`kVectorsShader`) reprojects depth through this and last
  frame's view x projection; the cockpit takes the head's motion alone. Exact for static geometry, next to nothing on
  the CPU. The optical flow can't beat it there, and the hybrid keeps it.
- **The other cars** ("Other cars' motion", `[dlss] car_vectors`): their part matrices read in hooks on the game's
  per-draw calls (`car_motion.h`, ~7,000 hooked calls a frame on track), plus slot targets. About **0.5 ms CPU and
  0.2-0.5 ms GPU** in a full field (LMU-OPTIMIZATION-GUIDE.md 4.2). This is the CPU the flow can give back.

## What the experiment does

`lmu_dlss_flow=1` (hybrid): the car tracking isn't installed. Per eye, the HDR colour becomes a log-luminance image at
half size each way; NVOFA (the GPU's optical flow engine) compares it with the last frame's, with the reprojection as
its external hints. A pixel takes the flow's vector only where:
- **the depth says it moved**: reprojected into the frame before, it lands where last frame's depth isn't the depth
  the reprojection predicts (within 2%, the gate's test). What stood still (the road, kerbs, barriers, trees) keeps the
  reprojection's exact vector whatever the flow says. Without this test the flow's mismatches on fast road texture
  were taken as motion and the road went soft (see Results);
- it is beyond the cockpit (2.5 m) and short of the sky (1 km);
- its 4x4 block agrees with at least two neighbours, and its matching cost is low (Ampere and later);
- it differs from the reprojection by more than 1.5 px and 10%.

In practice: other cars, and what they uncover. The focus views take their eye's flow through the clip remap (no flow
runs of their own).

`lmu_dlss_flow=2`: every vector the flow's (no hints): the pure screen-space comparison.

## Build

Download NVIDIA's Optical Flow SDK 5.x (developer.nvidia.com/opticalflow-sdk, needs a developer login; its licence
keeps it out of the repository) and point CMake at the folder holding `nvOpticalFlowD3D11.h` and
`nvOpticalFlowCommon.h` (`-DNVOF_SDK_DIR=...`, or put the SDK in `third_party/nvidia-optical-flow-sdk/`, gitignored).
CMake prints `NVIDIA Optical Flow SDK headers: ...` when found. Without it the module builds as stubs and nothing
changes. The runtime is the driver's `nvofapi64.dll` (System32).

Checked against SDK 5.0's headers: the D3D11 function list matches, and the session sets SDK 5's `inputBufferFormat`
(grey first, RGBA if the driver refuses it), `predDirection` (forward) and `enableGlobalFlow` (off).

## Keys (`[experiment]` in sim-qvfr.ini, read at launch)

| Key | Default | Meaning |
|---|---|---|
| `lmu_dlss_flow` | 0 | 0 off, 1 hybrid, 2 the flow alone |
| `lmu_dlss_flow_keep_cars` | 0 | 1: keep the CPU car tracking too (A/B; the flow then only adds what tracking misses) |
| `lmu_dlss_flow_downscale` | 2 | flow input at 1/n each way (1, 2, 4) |
| `lmu_dlss_flow_perf` | 2 | NVOFA preset: 2 fast, 1 medium, 0 slow |
| `lmu_dlss_flow_grid` | 4 | output grid; 2 and 1 need Ampere or later and cost far more |
| `lmu_dlss_flow_hints` | 1 (0 in mode 2) | the reprojection as NVOFA's external hints |
| `lmu_dlss_flow_near_cm` | 250 | hybrid: nearer than this always the reprojection |
| `lmu_dlss_flow_threshold_x10` | 15 | hybrid: 1.5 px disagreement before the flow is taken |
| `lmu_dlss_flow_max_cost` | 160 | hybrid: worst NVOFA match cost accepted (0-255; 255 no test) |

## What to measure

1. The log: `lmu dlss flow: eye 0's flow made ...` (or why not), then every 900 frames the eye flows, views merged,
   our CPU per frame and the GPU per eye flow.
2. CPU: `lmu_mvr_timing=1` with `lmu_dlss_flow=0` vs `1`; the car hooks' share should go.
3. GPU: the flow's own line, and total frame time. DLSS waits for the vectors in the same pass, so NVOFA's time is on
   the critical path. NVIDIA's figures at 1080p, 4x4, fast: Ada ~0.8 ms, Ampere ~1.6 ms, Turing ~1.3 ms; an eye at half
   size each way is about that size.
4. Picture: cars alongside at speed, cars crossing in front, the cockpit, mirrors, the sky, rain on the glass, night.
   Compare `car_vectors=1` (tracking), `lmu_dlss_flow=1`, `lmu_dlss_flow=2`, and `car_vectors=0` (smearing baseline).

## Results (RTX 5090, Ryzen 7 9800X3D, Sim-QVFR 1.2.4-beta, Optical Flow SDK 5.0)

- **NVOFA runs on Blackwell.** The SDK's tables list Turing, Ampere and Ada only, and DLSS 4's frame generation
  moved off the engine, but the 5090's driver offers API 5.0 and every session started: grey input, cost on, hints on.
- **Cheap on the GPU:** 961x393 per eye (1/2 of 1923x787), grid 4, fast: 0.03-0.14 ms an eye flow as timed on the 3D
  queue (luma to decode). Two flows and four merged views a frame, 0 failures over several sessions.
- **Our CPU: 0.28-0.32 ms a frame**, more than the draws should cost: most likely `nvOFExecute` waiting on the CPU
  (not yet timed alone). Against ~0.5 ms for the tracking in a full field, the saving is about 0.2 ms, not 0.5.
- **Picture:** the first hybrid (disagreement alone) made the road and fine detail soft: the flow's wrong matches on
  repetitive road texture passed the 1.5 px test. With the depth test ("only what moved") the player found it "a lot
  better". Car edges against the tracked vectors not yet compared side by side.
- **Night car lighting (`[car_lighting]`) keeps the tracking installed** (its slots say which pixels are cars'). With
  it on, the flow saves no CPU at all: it adds its ~0.3 ms beside a tracking that runs anyway, and replaces the
  tracking's exact car motion with an approximation. `lmu_dlss_flow=0` is better there; the adapter logs this.

So: worth it only for CPU-bound players without night car lighting, and then for ~0.2 ms. Next steps if kept: time
`nvOFExecute` alone, start the flow earlier in the eye pass (after the depth copy) so DLSS doesn't wait on it, and an
A/B of car edges against `car_vectors=1`.

## Known limits

- A GPU without NVOFA (or a driver that refuses it): the log says so; with `keep_cars=0` the cars then have no
  motion at all (they smear).
- Blocky edges: one vector per 8x8 eye pixels at the default size; DLSS dilates vectors, but a car's silhouette can
  ghost more than with the tracked vectors.
- Screen-space flow can't see occlusion, transparency (glass, rain), flat colour or lighting changes (headlight beams,
  shadows sweeping); the hybrid's gates keep the reprojection there, mode 2 doesn't.
- Mirrors: LMU's mirror contents move with the cars behind; the flow may pick that up where the reprojection can't.
