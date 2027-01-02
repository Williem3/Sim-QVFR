# AGENTS.md: bringing a new game to Sim-QVFR

This file is for coding agents (Codex, Cursor, Copilot, Gemini, Claude Code and others) and for the people who drive
them. Its main use is a walkthrough: **taking a VR game Sim-QVFR doesn't support yet and giving it QVFR as a
community mod.** It is the one source of truth for how a mod is built. `CLAUDE.md` only points here. Read all of it
before writing code.

**Start from the demo.** `examples/demo-game` is a small open VR game of our own and `examples/demo-mod` a whole mod
for it: the game added to the launcher, recognised by its passes, and given QVFR at a fixed size at the D3D11 level
(README.md section 2). Build and run it once before your own game. Section 2, "What the demo covers", says what of it
carries over to a real game.

**What "done" looks like for a new game:** the launcher lists and starts it, the game draws a sharp focus view and a
cheaper periphery for each eye, the two meet with no visible seam, and the overlay shows more GPU headroom (a shorter
GPU frame time) than the same scene without Sim-QVFR.

## 1. What Sim-QVFR is for

Sim-QVFR adds **Quad View Foveated Rendering (QVFR)** to VR games. Each eye's picture is drawn as two views:

- a **periphery** (also called the **outer view**): the whole field of view at a lower resolution, and
- a **focus view**: a small area at full or higher sharpness, in the middle of the view or wherever eye tracking says
  the player looks.

Four views in all, numbered everywhere in this SDK: **0** the left outer view, **1** the right outer view, **2** the
left focus view, **3** the right focus view.

Sim-QVFR then blends each eye's two views into one picture and hands it to the headset's software.

**The goal:** give the player more GPU headroom with no loss they can see. Every feature below serves that goal, and a
mod is judged by it. A mod that saves frames but makes the picture shimmer, swim or double up has failed.

Sim-QVFR has two parts:

- the **core**: an OpenXR API layer (`sim-qvfr.dll`) plus the launcher;
- **game mods**: one DLL per game (`mods/<id>/sim-qvfr-<id>.dll`) that tell the core how that game draws.

The core owns everything that isn't game-specific. A mod supplies only what only the game knows.

**The games Sim-QVFR already has** (a community mod can't take their game id or exe, and their mod ids are reserved):

| Game | Game id | Exe | Mod id |
| --- | --- | --- | --- |
| Assetto Corsa | `ac` | `acs.exe` | `ac` |
| Assetto Corsa Competizione | `acc` | `AC2-Win64-Shipping.exe` | `acc` |
| Assetto Corsa EVO | `ace` | `AssettoCorsaEVO.exe` | `ace` |
| American Truck Simulator | `ats` | `amtrucks.exe` | `scs` |
| Euro Truck Simulator 2 | `ets2` | `eurotrucks2.exe` | `scs` |
| Le Mans Ultimate | `lmu` | `Le Mans Ultimate.exe` | `lmu` |
| rFactor 2 | `rf2` | `rFactor2.exe` | `rf2` |
| X-Plane 12 | `xplane` | `X-Plane.exe` | `xplane` |

## 2. The integration rule: work at the API layer first

**Build your mod on the graphics API and OpenXR before the game's own code.** In order of preference:

1. **OpenXR and the core alone.** A mod that only answers the core's queries (its game, its features) needs no code
   in the game. That is rungs 1 and 2 of the ladder (section 4). It isn't QVFR yet: the core never offers a game four
   views. The game always gets its two eye images (taller or wider while QVFR runs), and the focus views have to be
   drawn into them, which takes the next step. (A game that already renders quad views itself, through the runtime's
   own quad-view support, gets them from the runtime, not from a mod.)
2. **The graphics API level: D3D11 or D3D12.** Watch and adjust the game's own API calls: render targets, viewports,
   constant buffers and draws. On D3D11 the core has shared services for this: `d3d11_hooks_*` (one set of context
   hooks for the whole process), `multi_view_shaders_*` (every vertex shader gets a twin that draws the focus view in
   the same pass) and `nvapi_*` (NVIDIA multi-view). With multi-view, each eye's pass also draws its focus view, so the
   game's CPU cost stays the same. On D3D12 you hook the API yourself (below).
3. **The game's own code and memory.** Your choice: patching or hooking the game's functions, reading or writing its
   memory by offsets, or changing its exe, with code of your own. It only has to be flagged (`patchesGameCode`,
   below), and it costs you that tier. The core's own patching services, `extension("sqvfr.game_code", 1)`, stay
   Sim-QVFR's mods' alone: a community mod asking gets null, and the game's log says so.

**Your own API hooks are fine.** A mod may hook the D3D11, D3D12 and DXGI interfaces itself (vtable hooks or detours
on the API, with a hooking library linked into your DLL) without `patchesGameCode`, as long as it never changes the
game's own code or memory. To live beside the core's D3D11 hooks:

- **Don't hook the `ID3D11DeviceContext` functions the core observes** (the `SQVFR_D3D11_*` list in `mod_api.h`):
  ask for them with `host->d3d11_hooks_install` instead. The core detours them in d3d11's code (d3d11 rewrites the
  context's vtable as it runs, so a vtable hook on the immediate context misses calls), and two detours on one function
  fight. The core hooks them only once your mod calls `d3d11_hooks_install`: a mod that never does may hook them
  itself. Never both.
- Everything else is yours to hook: the device (resource and shader creation), the DXGI swap chain, deferred contexts,
  and all of D3D12.
- Your own D3D11 calls on the hooked context outside an observer (in `frame_end`, a thread of yours) go between
  `host->d3d11_hooks_bypass(1)` and `(0)`, so the core doesn't take them for the game's. Calls you make inside an
  observer go straight through already.

**If your mod patches the game's code or memory** (hooks its functions, writes to its memory or exe, or reads or
writes its data by offsets), it says so in `mod.json`: `"patchesGameCode": true`. That is required for every such
mod, in every game. For a game with an anti-cheat (EasyAntiCheat, BattlEye or any other) also list its processes in
the game's `antiCheat` (section 7). Sim-QVFR's own ACC mod is in this tier since 2.0.1: it draws the four views
inside ACC's engine by changing a few things in ACC's code. That tier costs:

- the launcher shows a **Patches game code** pill in the Mods list and in Details, and the player must confirm a
  warning when approving the mod (the button reads *I Understand, Approve*);
- the core **never loads it while a game's anti-cheat runs**, whatever its signature or Allow online (there is no
  override), and offline the log and crash reports name the tier;
- it is never listed as verified or curated by Sim-QVFR;
- the flag doesn't unlock the core's own code services (`sqvfr.game_code`).

**Why this order:**

- **Game updates.** An API-level mod keeps working when the game updates. A code patch breaks on every update, and the
  core then turns QVFR off for that build.
- **Online play and anti-cheat.** Patching or hooking a game's code is what anti-cheat looks for. API-level work
  touches only what any overlay or capture tool touches. Players get banned for this, so treat it seriously.
- **Relations with game makers.** Sim-QVFR stays welcome by not taking games apart.
- **One renderer for everyone.** Features in section 5 work in every game once the mod reports where the views are.

**Never:**

- inject into other processes, or load code from outside your mod's folder;
- disable, bypass or hide from an anti-cheat;
- patch the game's code or memory without `"patchesGameCode": true` (and, in a game with an anti-cheat, its
  `antiCheat` names);
- put anything about an anti-cheat (how it works, how to get past it) in public files (the repository, logs, issues).

**What may be in your (public) repository:** how the game draws, and, for a mod flagged `patchesGameCode`, how it
patches the game. It keeps mods reviewable (section 8):

- the game exe's hash (to tell builds apart);
- shader bytecode checksums (the DXBC hash RenderDoc shows);
- draw and pass patterns: bound targets, formats, sizes, sample counts;
- constant-buffer variable names, read through shader reflection;
- the OpenXR sizes and fields of view the layer hands the game;
- for a `patchesGameCode` mod: byte patterns (signatures), addresses (RVAs) and struct offsets in the game's memory.
  Byte patterns are the better choice where you can: an RVA breaks on every game update, a pattern often doesn't.

**Recognise by bindings, with checksums only as a fast path.** A game update recompiles shaders; a mod that also
knows a pass by what it binds keeps working. Take values (cameras, eye index, render scale) from what the layer sees
(OpenXR, the constant buffers the game binds) rather than the game's memory. Sim-QVFR's own Le Mans Ultimate support
works this way on builds it doesn't know: the model to follow.

**Fingerprints.** A fingerprint is what your mod knows a pass, a shader or a buffer by, taken from what the game hands
the graphics API: never an address in the exe. The demo's is its pass pattern (one viewport per eye pass, the eye's
size). Build yours from the list above, most lasting first: what a pass binds (target count, formats, sizes, sample
count, depth), a shader's reflection (its constant buffers' and variables' names), then bytecode checksums as a fast
path for builds you have seen. The gate that goes with it:

1. At `instance_created`, hash the game's exe (your own code: `GetModuleFileNameW(nullptr, ...)`, then SHA-256) and
   log it. A build you have seen may skip straight to its known checksums; an unknown one isn't refused for that alone.
2. While the game draws, count what your fingerprints match. Log the count now and then, with what was bound when one
   didn't match, so a player's log from a new game build tells you what changed.
3. When they don't match (no eye pass found after the first few hundred frames on track, or a pass you depend on
   gone), pass through (draw nothing of yours, leave the game's calls alone) and call
   `sqvfr::qvfr_off(host, SQVFR_QVFR_OFF_RENDERING, "<what didn't match>")`. Use `SQVFR_QVFR_OFF_GAME_BUILD` from
   `qvfr_start` only where your mod truly can't run on a build (a `patchesGameCode` mod whose patterns aren't found).
4. Never guess: a fingerprint that half matches is a mismatch. A wrong match draws the focus view into the wrong
   pass, which players see as flicker or a black box; a pass-through they see as the game without Sim-QVFR.

**What the demo covers.** The demo game is as simple as a VR game gets: each eye drawn in a pass of its own, with one
viewport the eye's size, forward rendering, no post-processing and no shadow passes. That is why the demo can tell an
eye pass by its viewport size alone, and draw every draw a second time into the focus view. A real game has more
passes at the eye's size (shadows, reflections, post-processing), so tell the eye's scene pass by what it binds
(targets, formats, depth). Drawing every draw twice also doubles the game's draw calls, and sims are often CPU-bound:
NVIDIA multi-view or the core's instancing is the way past that on D3D11 ("Multi-view from the SDK", below). Rung 5
(the focus view matching the periphery) is where post-processing that reads the whole screen needs handling.

**Multi-view from the SDK** (D3D11; `include/mod_multi_view.hpp` has the names and the maths). Each eye's pass also
draws its focus view, so the game's draw calls stay as they are. The core makes the shaders; your mod finds the eye
pass and switches them in. What each side does:

- **The core, once you ask.** `host->multi_view_shaders_install(ini, 1, 0)` in `instance_created` (before the game
  makes its device), `multi_view_shaders_device(device)` in `d3d11_session`, `multi_view_shaders_frame_end()` once a
  frame. From then every vertex shader the game creates carries two twins as D3D11 private data, and every input
  layout its kind: `sqvfr::kMultiViewTwin` (NVIDIA's multi-view), `sqvfr::kMultiViewInstancedTwin` (instancing, any
  D3D11.3 GPU), `sqvfr::kMultiViewLayoutKind` and, on a layout with per-instance data,
  `sqvfr::kMultiViewInstancedLayout`. `multi_view_shaders_backend()` says which way this device draws
  (`SQVFR_MVS_BACKEND_NVAPI`, `_INSTANCED`, or `_NONE`: fall back to passes of your own).
- **Knowing the game's shaders.** With `multi_view_shaders_install(ini, 1, 1)` (nameShaders 1) every vertex and pixel
  shader the game creates also carries its 16-byte DXBC checksum under `sqvfr::kShaderChecksum` (RenderDoc's shader
  hash), from Sim-QVFR 2.0.2. Keep your game's list (which shader is the tonemap, the final copy, the lens mask) in
  your mod, and find a pass by its bindings first, with checksums as the fast path: a game update recompiles shaders
  and changes their checksums. The LMU mod's `src/games/lmu/yebis_shaders.h` and its `role_of_ps` are the worked
  example. The core never marks a game's shaders itself. Hooking `CreatePixelShader` yourself is still allowed.
- **What a twin draws.** View 0 is the game's own, unchanged. View 1's clip position is the game's with x and y
  remapped: `(a x + b w, c y + d w, z, w)`, with (a, b, c, d) the first vector of the vertex stage's constant buffer
  in slot 13 (`sqvfr::kMultiViewRemapSlot`). View 0 goes to viewport 0, view 1 to viewport 1. So the focus view shares
  its eye's camera: only the projection's scale and offset differ. That is all a twin knows of a focus view.
- **Another slot** (appended after ABI 1 froze). A game that binds a constant buffer of its own at slot 13 in the
  passes you double: `sqvfr::multi_view_shaders_slots(host, vertexSlot, pixelSlot)` before
  `multi_view_shaders_install` makes the twins read their remap from `vertexSlot` instead (any D3D11 slot 0-13 the
  game's shaders don't declare; a shader that declares it gets no twin). `pixelSlot` is the pixel twins' (below).
  Refused (false, the log says why) once the service is installed; an older core has no such entry (false: slot 13).
  Not called: slot 13, every twin as before.
- **Pixel-position twins** (appended after ABI 1 froze; off by default). A doubled draw whose pixel shader works out a
  screen or world position from `SV_Position` with the eye's matrices (screen-space effects, deferred decals, soft
  particles) computes the focus view's pixels at the wrong place. `multi_view_shaders_option(SQVFR_MVS_PIXEL_POSITION_TWINS, 1)`
  before the game makes its pixel shaders: every pixel shader that reads `SV_Position` carries
  `sqvfr::kMultiViewPixelPositionTwin`, which reads `SV_Position.xy` moved to where that pixel lies on the eye's
  screen inside the focus view's rectangle. Bind `sqvfr::MultiViewPixelRemap` (64 bytes;
  `sqvfr::multi_view_pixel_remap` fills an area from the viewports and edges) in pixel slot 12
  (`kMultiViewPixelRemapSlot`, or the `pixelSlot` you chose) and swap the twin in for those draws. An older core
  ignores the option (no twins: `GetPrivateData` finds none).
- **A device made after the first session** (appended after ABI 1 froze; off by default). The service hooks D3D11's
  device creation until the first `xrCreateSession`; a game that makes the device it renders with later (Assetto Corsa
  through OpenComposite) gets that device hooked only at its own session, and its shaders made before then get no
  twin. `multi_view_shaders_option(SQVFR_MVS_KEEP_DEVICE_HOOKS, 1)` before `multi_view_shaders_install` keeps device
  creation hooked for the process's life: after the first session a device is hooked from its creation when the
  game's own code made it (a module in the game's folder that isn't an OpenXR runtime, API layer or OpenVR shim);
  the runtime's and other tools' devices are left alone (a device made from inside D3D11 itself is judged by its
  caller on the stack). An older core ignores the option (hooked late, as before).
- **A device made before the layer loaded** (appended after ABI 1 froze; off by default). A game that makes its device
  before it starts VR (Assetto Corsa: its device and swap chain, then OpenVR -> OpenComposite -> OpenXR) has no creation
  to hook. `multi_view_shaders_option(SQVFR_MVS_ADOPT_EXISTING_DEVICE, 1)` (with `SQVFR_MVS_KEEP_DEVICE_HOOKS`) before
  `multi_view_shaders_install`: the service hooks D3D11's own shader, input layout and texture creation functions, and
  adopts the game's existing device at the first such call the game's own code makes on it (the same rule: a module in
  the game's folder that isn't a runtime, layer or OpenVR shim). From then on it is served like a device hooked at its
  creation; what was made on it before isn't seen. `multi_view_shaders_count(SQVFR_MVS_COUNT_SESSION_DEVICE)` says how
  the session's device was seen (`SQVFR_MVS_DEVICE_*`). An older core ignores the option.
- **Room in the game's own targets** (appended after ABI 1 froze; nothing happens until you ask). A mod that draws its
  focus views into the game's multisampled scene targets beside each eye: `sqvfr::texture_widen(host, &rule)` (a sized
  `SqvfrTextureWidenRule`: at least `minSamples` samples, exactly `width` x `height` or 0, 0 for the size offered at
  `views_offered`, any of the `bindAny` bind flags (`0xFFFFFFFF`: any bind flags at all, so a shader-read-only copy the
  game keeps of a target matches too), one mip and layer) makes every matching texture the game creates
  from then on `extraWidth` wider and `extraHeight` taller, on the devices the service hooked (so with
  `SQVFR_MVS_KEEP_DEVICE_HOOKS` and the service installed; refused otherwise, the log says why). The game draws and
  reads at the size it asked for (its viewports; `Load` at integer pixels doesn't move); with `reportAskedDesc` the
  texture's `GetDesc` answers that size too, however it is reached (its vtable, or d3d11's `GetDesc` function called
  directly through a cached pointer: the core hooks the function at the rule's first widened creation; callers that
  reach it past the vtable are named in the core's log, `SQVFR_MVS_COUNT_GETDESC_*` count them). `sqvfr::texture_widened` gives a texture's asked and real sizes. Textures
  made before the rule, or on a device not hooked, stay as asked: check the targets you see. Null clears the rule.
  D3D11 drops a `CopyResource` or `ResolveSubresource` between a widened texture and one of the asked size (the real
  sizes differ; silently without the debug layer): ask for `SQVFR_D3D11_COPY_RESOURCE`, `_COPY_SUBRESOURCE_REGION`,
  `_COPY_SUBRESOURCE_REGION1` (observer `copy`, appended 2026-12-07) and `resolve_replace` (with
  `SQVFR_D3D11_RESOLVE_SUBRESOURCE`) to see them and, returning nonzero, do them yourself on the asked part (the game's
  call is then not passed on). Not asked, those functions aren't hooked.
- **D3D12 single-pass stereo to four views** (appended 2026-12-20, experimental; nothing happens until you call it). For a
  D3D12 game that draws both eyes in one draw (`SV_InstanceID & 1` written to `SV_ViewportArrayIndex`, two viewports
  side by side in one double-wide target): `sqvfr::d3d12_multiview(host)` (mod.hpp; null from a core without it) gives
  a sized `SqvfrD3D12MultiView` table. Call its
  `early` at `xrCreateInstance` (before the game's device, and before any D3D12 hook of your own, so yours still see the
  game's root signatures as it made them), `session` with the game's device and queue, and `frame` each `xrEndFrame`
  with the box, each eye's box centre and the density. What the core then does, all at the API: every 2D render or
  depth texture of the eye atlas's size (2 x the eye offered, by the eye's height) is made with a **second array
  slice** (the game's `TEXTURE2D` views still address slice 0, so reads by normalised coordinates don't move; `GetDesc`
  answers one layer to every caller but the D3D12 runtime's own modules, which need the real two); every root signature
  gets one root CBV appended (b0 space999, all stages; refused when the 64-DWORD budget is full or the space is used);
  each pipeline with a stereo vertex shader gets a **twin** made on a worker thread and cached on disk (`logs\dxil-cache`):
  its VS rewritten by its signature for **instance doubling** (the twin's instance id is 2 x the game's + focus: the
  game's code sees `id >> 1`, so its eye and any object index are its own; a focus instance's `SV_Position` remapped
  into its eye's focus box, `SV_ViewportArrayIndex` + 2, `SV_RenderTargetArrayIndex` 1), its PS's `SV_Position` mapped
  back to its eye's pixels (so screen-space reads stay the eye's), and its input layout's per-instance step rates
  doubled (rate 0 stays 0; a rate past 2^31 refuses the twin). In a stereo pass the two viewports become four, the
  targets are bound through views of both slices, a clear clears slice 1 too, and a draw under a twin whose bound
  targets are all room textures is **one draw of the twin with `InstanceCount` x2** (the eyes in slice 0, the focus
  views in slice 1); `StartInstanceLocation` stays the game's (it offsets the per-instance fetch, not `SV_InstanceID`:
  D3D11.3 functional spec 8.4.1 and 8.18). An `ExecuteIndirect` under a twin runs from the core's copy of its
  arguments: a compute pass of the core's copies the commands (laid out as the command signature says, root constants,
  views and buffer views before the draw argument included; only as many as the game's count buffer says, read on the
  GPU) into a ring of its own (64 MB, at most 4 MB an `ExecuteIndirect`, its blocks freed by a fence of the core's
  after the game's submission), each command's `InstanceCount` doubled; the count buffer is used as the game wrote it.
  An argument or count buffer the list's own barriers put in a read state gets `NON_PIXEL_SHADER_RESOURCE` beside it
  for the copy and its state back; one the list never moved is read from `COMMON` (implicit promotion, no barrier); one
  in a write state is left alone. The copies are **batched** (core behaviour, nothing for a mod to do; 2026-12-18): the
  first doubled `ExecuteIndirect` of a run records one dispatch of the core's that copies the arguments of every
  doubled `ExecuteIndirect` of that run (one argument buffer and one count buffer; its table grows in upload memory as
  the run's calls are recorded and the dispatch reads its size there when it runs, so both are final at submission).
  A run ends where a later call could read arguments written after the dispatch: a game barrier that names the run's
  buffers, moves any resource into a state with `INDIRECT_ARGUMENT`, or is a UAV, aliasing or enhanced barrier; a game
  copy or dispatch; an `ExecuteIndirect` not doubled; other buffers; 255 calls. `[experiment]
  ace_multiview_ei_batch=0` copies each call alone (one dispatch and its barriers each, as before). Lines: `a run of
  batched ExecuteIndirects opened: ...` (the first two), and each second `ExecuteIndirect copies: last second N
  doubled, B batch(es), D dispatch(es) and K barrier(s) of ours (...); runs ended by ...` (by reason). **Focus
  culling** (on by default since 2026-12-20; `[experiment] ace_multiview_focus_cull=0` takes it out; 2026-12-18):
  `[experiment] ace_multiview_focus_cull=1` (the default) finds a game's GPU instance culling by its compute shader's reflection
  (a cbuffer with `viewProjectionTransform`, `mainViewProjectionTransform`, `dualFrustumCull`; UAVs `instanceOutputs`,
  `perActorLodInstanceCount`, `stats`; its finalize by an SRV `perActorLodInstanceCount` and a UAV `outputCommands`
  with `instanceCount`) and runs each dispatch again in the game's list into buffers of the core's, a dual-frustum
  dispatch's frustums remapped to the focus boxes (`ace_multiview_focus_cull_margin_percent`, 115); the game's
  barriers and copies on its culling buffers are recorded on the core's too. A shader that reads `hiZTexture` in a
  dual-frustum dispatch turns it off. `ace_multiview_focus_cull_proof=1` keeps the game's frustums (the core's commands
  must equal the game's), `=2` checks the core's never hold more instances. With focus culling on (1 or 2), a doubling
  list **splits** every stereo draw instead of doubling it (all or none still holds: the eyes all by the game's
  pipelines, the focus views all by twins): the game's call as it made it for the eyes, then the same call under the
  pipeline's focus-flag twin (made beside its twin: focus from row 6.x, the game's instances and step rates) for the
  focus views; no argument copy. With `=1` a split ExecuteIndirect that draws from the culling's commands buffer runs
  its focus call from the core's culled commands (same offset), the vertex buffers bound at the game's visible
  instances moved to the core's for it and put back; the game's commands instead when the core's are missing, when the
  core's last finalize into them (as recorded) wasn't whole (a culling or finalize not made again, another pipeline
  writing them) or none was recorded yet, or no vertex buffer points at the instances (each counted in the split line).
  The core's finalize runs in the game's list right after the game's, so on the GPU the core's commands always hold the
  same finalize's as the game's: a draw list recorded before its frame's culling (another thread) reads them as the
  game's draws read the game's. A focus draw reads them only once a whole finalize of the core's into them has been
  submitted. Each submission checks, in its order, that a list drawing from the core's commands comes after a whole
  finalize of theirs; one that doesn't suspends its setup (`setup N suspended: list P ... drew from our commands at
  frame F, while the last finalize submitted for them wasn't whole (recorded at frame F': why ...)`) until 8 whole
  finalizes are submitted in a row (`setup N culled again (...)`); a fourth resume in a minute leaves it unculled for
  the session. The split line counts `order violation(s) at submission` and draws left while `setup suspended`; the
  first culled draw: `focus cull: the first focus ExecuteIndirect drawn from our culled commands ...`. Another
  pipeline's dispatch makes the core's not whole only through a **buffer** UAV it declares (its reflection's Resource
  Bindings; a bindless pass of texture UAVs never does) or a root UAV; a pipeline dispatched before the reflection
  worker read it is read then (`focus cull: pipeline P (CS H) dispatched before the worker read its reflection: read
  now ...`). A UAV clear or a `WriteBufferImmediate` into a followed buffer makes them not whole too (`focus cull: a
  UAV clear (...) writes setup N's counts buffer: ...`). A setup isn't culled (`focus cull: setup N NOT culled (why)`)
  when a pipeline with the culling chain's UAV names that isn't the culling or its finalize (a GPU actor culling)
  writes its buffers, when its culling or finalize is dispatched by `ExecuteIndirect`, or when a Hi-Z culling runs it
  with two frustums. A dual-frustum culling before any focus geometry runs with the eyes' frustums (whole: a superset;
  `a dual-frustum culling before any focus geometry ...`). The core's views of its buffers go in 32 fixed slots at the
  end of the heap's tail (written once each; `focus cull: heap of N descriptors: 32 fixed slots ...`), ring slots past
  those. The split line names why each split `ExecuteIndirect` was drawn from the game's commands (ours missing, no
  finalize of ours recorded, the last recorded not whole, no vertex buffer, setup not culled, suspended, no finalize
  of ours submitted yet, the last submitted not whole, not a culling's commands, focus culling off, the focus call not
  made) and `N unaccounted` (0 when every one is counted), and the focus draws whose focus geometry wasn't their
  culling's frame slot. Each setup's first whole finalize, first not-whole one and first focus draw from the core's,
  as submitted: `focus cull: setup N: its first ... submitted: list P (i of n in submission S), recorded at frame F`.
  `[experiment] ace_multiview_focus_cull_trace=N` (a diagnostic, off by default) logs one frame, N frames after the
  first setup: each list's barriers, copies, culling and finalize dispatches (CS hash, groups, made again or why not)
  and first focus draws on the followed buffers, in its order, at its submission (`focus cull: trace: list P
  submitted i of n in submission S ...`, then `... #k: <event>`). A
  stereo pipeline whose flag twin isn't ready is drawn for the eyes alone (a blocker,
  as a pending twin); one refused turns the split off for the session (`focus cull: split OFF for the session`).
  Each second: `focus cull split on: last second N stereo draws + M ExecuteIndirects split ..., K left to the eyes
  (A focus-flag twin not ready, B no mask table bound), E with the focus views reading the eye masks (by why) ...`;
  the per-second doubling line ends with `blockers by cause: ...`. Lines:
  `focus cull: pipeline P is an
  instance culling (...)`, `... is the culling's finalize (...)`, `focus cull proof identity|focus: ... -> PASS|CHECK`,
  each second `focus cull on: last second ...`, and `focus cull: OFF for the session (why)`. The game's culling
  buffers are held (a reference of the core's) while followed; a copy that doesn't fit the core's is dropped. A game may
  run several cullings with buffers of their own (ACE: two sets in turn): each is a **setup**, keyed by its visible-
  instances buffer, with its own buffers of the core's at the game's sizes (made again only when one's size changes),
  let go after 300 frames unused; past 8 setups or 1 GB of the core's buffers (or the memory guard) a setup isn't
  culled (ocus cull: setup N NOT culled (...): its focus draws read the game's commands). Lines: ocus cull:
  setup N: visible instances P (B), counts P (B); its first dispatch with two frustums|one frustum. An enhanced
  barrier on a followed buffer, or a culling or finalize shader with a UAV beyond its named ones
  (refused at its reflection) turn it off. A **guard** runs after each finalize of the core's: an instanceCount past
  the visible instances' capacity (its bytes / 4) is not a culling's output (a stale or foreign buffer, garbage), so
  every instanceCount of the core's is zeroed on the GPU (no focus draw runs for seconds) and, read back with the
  samples, the setup is refused (`focus cull: the guard found an instanceCount past setup N's visible instances ...`;
  first run: `focus cull: the guard on our culled commands runs after each finalize of ours ...`). A focus
  `ExecuteIndirect` whose arguments would read past the core's commands is drawn from the game's (`focus cull: a focus
  ExecuteIndirect on setup N's ... reads past our commands ...`). Records that name a game texture by address without
  holding it (screen masks' read values, the upscaler inputs' traces) are dropped when it is released or another is
  made at its address (`screen masks: texture P released|made at its address: N read value(s) naming it dropped`,
  `dlss: texture P ...: N upscaler input trace(s) naming it dropped`): a target made again on an MSAA or rain change
  is never taken for the one before. **All or none:** the twins draw the eyes, so a list either doubles every stereo draw
  into the room targets or none (the game's pipelines draw every eye): a depth prepass is never tested `EQUAL` by the
  other set. The mode is decided at each `xrEndFrame` for the lists reset from then on: on after 30 frames in a row in
  which every stereo draw could be doubled and no stereo twin was pending; off at once when one couldn't (a twin not
  ready, a signature without a draw argument made out of the hooks' sight, more than 4 MB of arguments, the ring full,
  a pass binding a room beside other targets) or a twin is pending; off for the session when a stereo pipeline drawn
  into the room targets has its twin refused. In a doubling list a stereo pipeline made since (its twin pending) gets
  its twin made, or waited for (3 s at most), on the drawing thread at its first draw. A draw that still can't be
  doubled in a doubling list is drawn as the game made it and counted as mixed (that frame's focus image held). The
  focus image is shown only from frames whose every stereo draw was doubled (`focus views on: coverage ...`, 100%).
  Twins are made from the game's pipeline creations on, beside its load, on 3 threads of the core's below normal
  priority (`twinThreads`), those whose shaders are in the disk cache first; `twinsAfterFirstFrame` 1 makes them from the
  first frame on, on one thread (both appended 2026-12-15). **Coverage gate:** `debug_image` answers nothing (the eyes
  go out without focus views, `SQVFR_MV12_FRAMES_HELD` counts the frames) until 99.5% of the stereo passes' draws were
  drawn into the focus views for 30 frames in a row (draws that never get a twin don't count); it drops back when draws
  wait for twins again. Lines: `d3d12 multiview: focus views on: coverage ...` and `... focus views held back: ...`.
  Instance doubling's lines: `d3d12 multiview: four views by instance doubling: ...` at `early` (the route, all or
  none and the rooms), `doubling on: ...` / `doubling off: ...` / `doubling off for the session: pipeline P's twin
  refused: <why> ...` as the mode changes, `doubling: waited X ms on the game's thread for pipeline P's twin ...`,
  `doubling: a stereo draw in a doubling list drawn by the game's pipeline (<why>): ...` (mixed; up to 8 lines per
  reason),
  `first stereo draw doubled` / `first stereo indexed draw doubled` and `first stereo ExecuteIndirect doubled: at most
  N command(s) of B B ...` once, `command signature P: DRAW|DRAW_INDEXED|no draw argument ...` for the first 16,
  `doubling: a stereo ExecuteIndirect left as the game made it (eyes only): <why>` for the first 16, `doubling: our
  ExecuteIndirect argument ring ...` when the ring is made, and each second `doubling on|off|OFF for the session: last
  second N draws + M ExecuteIndirect doubled (B B of arguments copied, K barriers of ours; ring R of T blocks in
  flight); X blocker(s), Y drawn mixed ..., W wait(s) for a twin ...; left as the game made them: ...` (by reason, with
  the twins refused and pending, and those whose per-instance step rates were doubled). `SQVFR_MV12_DOUBLED_DRAWS` and `_DOUBLED_INDIRECT` count the
  stereo draws and `ExecuteIndirect`s that drew the focus views (one doubled call each). `SqvfrD3D12MultiViewStart`'s
  `noSecondDraw` and `noBind` turn the doubling (the draws as the game made them) or the room's binding off for an A/B
  run; `census` logs, each second, the stereo passes'
  draws that got no focus pass, by pipeline and reason (`SQVFR_MV12_NO_TWIN_*` count them); with it, `d3d12 multiview: room census:` lists the draws into room targets outside a stereo pass (per-eye passes, whole-target post), by pipeline (its shaders' hashes), viewports and targets; `table census:` lists every draw outside a stereo pass and every dispatch that touches a room texture, with what its descriptor tables name (room or other SRVs and UAVs, unbounded tables) and whether its outputs are all room textures; `copy census:` lists region copies from or into room textures (the census hooks go in only when `census` is set at `early`; tables are read on one sample frame every 5 s, each pipeline and root signature once a session, within 0.5 ms of the core's time per sample frame, logged as `census: sample frame N took X ms`; tables past 64 descriptors count as bindless and aren't read) `noRooms` (no second slices) and `noRoot`
  (no root signature appended, no twins) are bisect switches; with both the service touches nothing of the game's.
  Needs `dxcompiler.dll` (and `dxil.dll` to validate and sign) of at least the version the game was compiled with:
  `SIM_QVFR_DXC_DIR`, the core's folder, else the Windows SDK's. **Never a stale focus:** `SqvfrFocusImage.serial` (appended 2026-12-15) changes with each new image; an
  image whose serial didn't change since the last composed frame is held for 2 frames, then faded out over 4 (the eyes
  alone underneath), and a new one fades back in over 4 (`replay compose: the focus image is unchanged ...`, `... the
  focus fades out ...`, `... the focus faded out ...`, `... a new focus image again ...`; `[experiment] focus_stale_hold`
  / `focus_stale_fade`, 0 / 0 the eyes alone at once), so a game that hitches never shows a box that vanishes at once;
  0 (a mod built before it) keeps the old behaviour; the service's `debug_serial` (appended)
  gives the debug image's. Under MSAA the debug image resolves slice 1. Rooms: only the atlas-size textures made with
  `ALLOW_RENDER_TARGET` or `ALLOW_DEPTH_STENCIL` get the second slice by default (what a doubled draw draws into);
  `[experiment] ace_multiview_rooms_extra=1` gives UAV and plain atlas-size textures one too (a compute post's outputs,
  the game's copy destinations); `ace_multiview_post_chain=1` turns it on itself (logged: `rooms for UAV and plain atlas
  textures ON: the post chain needs them ...`). A region copy between two room textures copies
  slice 1 as well (`SQVFR_MV12_SLICE_COPIES`). **Placing the box:** `frame`'s `centre` is in the
  eye's NDC; set `centreOffAxis` 1 (appended 2026-12-15) to pass it as `SqvfrFocusImages::set_gaze` gives it (off the
  eye's forward axis, in half spans), and the core places it with the FOV it located the game's views with, exactly
  where the compositor places a focus image (an asymmetric, canted eye's axis is not NDC 0). With the debug image, fill
  `SqvfrFocusImage`'s box, boxY and offset from `debug_frame` (appended 2026-12-15): the frame that image was drawn
  with, not the latest. **A smaller size at once:** while a smaller focus box you asked isn't drawn yet (your own
  upscaler's feature still on the way), put the asked box in `box`, `boxY` and the box the image was drawn with in
  `drawnBox`, `drawnBoxY` (appended to ABI 1 2026-12-22; 0, and a mod built before them: the image covers `box`, as
  before): the core composes only the asked box's part of it, around the same centre (`offset`), the outline, feather
  and shape on the asked box. Larger than drawn is cut to the drawn box that way. The focus layer path places the whole
  image (no cut there: a line says so). Lines: `replay compose: crop: the focus image drawn for a box of ... shown at
  the ... asked ...` and `replay compose: crop ended ...`. Each second `d3d12 multiview: rect:` logs both eyes' drawn and composed rectangles in tangents
  and how far apart they are; the first frame logs `d3d12 multiview: hooks before the first frame` (our hooks' own time on
  the game's threads at launch, and what took the time instead). Its log lines start `d3d12 multiview:` (each decision,
  and a summary each second); `count` (`SQVFR_MV12_*`) gives the same numbers. Safe by design: a twin is bound only
  at a draw, after `session`, with the core's constants bound for that root signature; records of a pipeline or a
  room texture go when the game releases it; the game's barriers on one subresource of a room texture are mirrored to
  slice 1; enhanced barriers or render passes on a room texture make the service fail safe for the session
  (`SQVFR_MV12_FAIL_SAFE`, logged), the game then drawing as it asks. **Stages** (`SqvfrD3D12MultiViewStart.stages`,
  appended 2026-12-15; 0, and a mod built before it: none, all of the above unchanged): `SQVFR_MV12_STAGE_POST` makes
  the game's post run on the focus views. Every full-screen draw (3 to 6 vertices, one instance, one viewport over the
  atlas or one eye, no depth bound) outside a stereo pass, and every dispatch over the whole atlas, whose outputs are all
  room textures (render targets, or UAVs in its descriptor tables; never a root UAV, a buffer, a histogram, a
  swapchain) and that reads a room texture or a veil through its small tables (64 descriptors or fewer) is made again
  on slice 1 at the same coordinates, cut to the focus views' area: its targets through slice-1 views, each table that
  names a room texture remade (slice-1 views of the room textures, the other descriptors copied from the CPU-heap slot
  they came from, or made again from their recorded desc while their resource lives) in a tail of ours at the end of
  the game's main shader-visible heap (one of 65536 descriptors or more is made up to 4096 larger, within the device's
  heap limit). A **veil** (a texture the atlas's size over 2^k each way: bloom, blur levels made from the eyes) is
  resampled per focus box into a texture of ours just before the doubled pass reads it. A dispatch's groups are cut
  with its compute shader's numthreads, read from its PSV0 part (validator 1.6 on: an older shader's dispatches stay
  single), and a dispatch whose groups fit one eye (at any pixels a thread, unless its height says the atlas at the
  same pixels a thread each way) stays single; a pass whose tables are in another heap (a library's own, NGX's) stays
  single and its room outputs' slice 1 is left as it was. Never doubled either: a pass with a root UAV, a bound table
  with an unbounded UAV range, a root signature with `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` (what its shaders touch isn't
  in its tables), a pass on a compute list (async compute), and a full-screen draw stage 1 refused for any reason but
  "a scene draw" never goes on to stage 2. The heap tail's slots are freed by a fence of the core's, signalled on the
  queue right after each submission that holds them (`ExecuteCommandLists` is hooked with the stage); the grown heap's
  `GetDesc` answers the game's size (the runtime's own modules see ours). **Post whole or no focus image:** a pass that
  should be doubled but was kept single for a passing reason (the tail full, a veil's state or a numthreads not known),
  a doubled pass that reads an atlas-size texture outside the room (eye layout at focus coordinates), or a frame whose
  doubled outputs are all HDR intermediates holds the focus image (the eyes alone, `SQVFR_MV12_POST_HELD`) until a
  whole frame: `post: focus image held: ...` / `post: focus image shown again ...`. **Slice probe:** stage 1 reaches
  slice 1 through `Texture2DArray` views of first slice 1 where the game's shaders declare one layer, proven on WARP
  and NVIDIA; at the first doubled dispatch and every 900 frames after, the core copies slice 0's focus-view area before
  and after its doubled dispatch and slice 1's after, compares them on the GPU and reads the counts once the list has
  run: `post: slice probe N on P (...): slice 0 unchanged by our dispatch (0 of W words), slice 1 differs from it in D
  -> PASS`; slice 0 changed turns stage 1 off for the session (`-> CHECK`, `SQVFR_MV12_SLICE_PROBE_FAILS`). On an
  adapter that isn't NVIDIA's stage 1 stays off (`post: adapter ... stage 1 OFF on this adapter`). Veils the game
  releases or makes again at another size retire the core's texture made for them (`post: veil P changed ...`,
  `SQVFR_MV12_VEILS_MADE` / `_VEILS_RETIRED`). A `ResolveSubresource` between two room textures
  (the game's MSAA resolve) resolves slice 1 too (`SQVFR_MV12_SLICE_RESOLVES`). With the stage, `debug_image` answers slice 1 of the game's
  final room output (last frame's last doubled pass's output in a display format, 8- or 10-bit UNORM: never an HDR
  intermediate; copied as each frame's doubled pass into it ends) as it is, no tonemap (`debugImage` 1 keeps the scene-colour debug view). The core records every CBV/SRV/UAV view and
  descriptor copy the game makes, and its compute root arguments (put back after its own dispatch) once a stage or the
  census is asked for. Lines: `d3d12 multiview: post: pipeline P <vs> <ps> full-screen draw|dispatch WxHxD: <verdict>
  (tables: ...)` once per pipeline and verdict, `post: veil ...`, `post: the focus image from ...`, `post: the game's
  shader-visible heap of N descriptors ...` and a summary each second (`post: last second ...`;
  `SQVFR_MV12_POST_*`, `_VEILS_RESAMPLED`, `_FINAL_COPIES` count it), and `post: last second heap tail slots in flight
  N of T; ...` with `recording: last second ...` (what recording views and barriers cost on the game's threads).
  Every copy, resolve, view and barrier the core issues for these stages is first checked against the resource's
  real desc (subresource, box, format, flags, mips and slices); one past the resource is refused, never issued
  (`d3d12 multiview: validate: <site> refused (<why>): ...` once per site; `validate: last second N call(s) of ours
  checked (T ms), M refused`). `[experiment] ace_multiview_validate=0` turns it off; `ace_multiview_ring_by_frames=1`
  frees the heap tail's slots by frames counted instead of a fence of the core's signalled on the game's queues.
  Bisect switches (each 1 by default but `_rooms_extra`, `0` takes that part out; `bisect switches: ...` logs them):
  `ace_multiview_heap_tail` (the game's big shader-visible heap grown with the core's tail), `_heap_getdesc` (that
  heap's GetDesc narrowed), `_execute_hook` (ExecuteCommandLists hooked; off implies frames counted, for the heap tail
  and the argument ring alike; a hook that is refused does the same, logged: `the ExecuteCommandLists hook refused:
  ...`), `_rooms_extra` (0 by default: render targets and depth only; 1: rooms for UAV and plain
  atlas textures too), `_slice_copies` (the game's copies between room textures made for slice 1 too). `memory: the process uses N of B MB of video memory ...` each second.
  Memory guard (`[experiment] ace_multiview_vram_guard_percent`, 85 by default, 0 off): past that share of the OS
  budget the core's **optional** buffers (the slice probe, focus culling's, frame generation's inputs) are left out
  (`memory: <what> (N MB) not made: ...`, up to 8 a kind). A room's second slice and every texture a focus view needs
  (veils, hand-backs, depth stages, the heap tail, the final pass's, focus AA's, masks', the argument ring) are made
  past it (`ace_multiview_vram_guard_rooms=0`, the default since 2026-12-19): one left out keeps its passes off the
  focus views for that texture's whole life (ACE's MSAA x4 made live at 98% of the budget lost the focus area).
  Lines: `memory: a room texture WxH fmt F samples S flags 0xX (second slice N MB) made past the guard ...` (48 at
  most), `memory: <what> (N MB) made past the guard: ...` (4 a kind), and the per-second `memory: ...; N thing(s) of
  ours left out by it, M of the focus views' own made past it`. `ace_multiview_vram_guard_rooms=1` leaves them out as
  before (`memory: a room texture ... left out by the guard: made as the game asked, its passes get no focus views`).
  The focus image that `debug_image` answers and the copy it is made from are made past the guard with either setting
  (one left out lost the focus area, or froze it at the old box, on a live focus size change): `focus image: WxH made
  for the new focus size (was WxH), past the guard: yes|no`; one that can't be made keeps the old one, the eyes alone,
  asked again every 30 frames (`focus image: <what> WxH not made (...)`, then `... made after N failure(s)`). Past it
  alone never pauses anything (a game may sit at 95% of its budget a whole race). A room or texture of the focus
  views' own that would take the process past the OS's budget itself first sheds at once, before it is made
  (`memory: <what> (N MB) would take the process past the OS's budget (U + N > B MB): SHEDDING now, before it is made:
  ...`); the room's own
  line then gives the usage right after it was made. Over the OS's budget itself for 0.5 s (the eviction risk) the core
  sheds: nothing new of its own optional buffers is made and those are let go (focus culling's: culling off, the focus
  views drawn from the eyes' culling), while the focus views stay on (pausing them would free nothing): `memory: over
  the OS's budget for 0.5 s (U of B MB): SHEDDING: nothing new of ours made; let go: focus culling's buffers N MB
  ...; the focus views stay on; restored under L MB for 10.0 s; ours: ...`. Under 97% of the budget for 10 s it
  restores (`memory: under L MB for 10.0 s (...): RESTORED: new things of ours made again; focus culling's buffers
  made again from its next culling`); a third shed within a minute holds the next restore 30 s more (`FLAPPING`). A
  frame or two past it (the OS's budget dipping as other processes take video memory) changes nothing. The rooms
  stay (they can't be shrunk live). Every 10 s `memory: ours: rooms' second slices N MB (R rooms, ...), <textures made through the guard>`.
  **Focus textures** (`[experiment] ace_multiview_focus_textures`, 0 by default; appended 2026-12-21, for a mod that
  opts in with `SqvfrD3D12MultiViewStart.focusTextures` = 1, appended to ABI 1 2026-12-21). A mod that leaves it 0 (and
  every mod built before it) is untouched: the key is ignored for it (`focus textures asked for by the key
  (ace_multiview_focus_textures=1) but the mod hasn't opted in ...`) and the focus views stay in slice 1 at its capped
  size, as before. Opting in, the mod takes on: `focus_source` may hand out a focus texture in place of a room texture
  (below: `room` that texture, one slice, `subresource` 0, `rect` past the eye's size, `stateFrom` 1), so it sizes its
  upscaler's buffers from `rect`, never from the eye or the room; it never barriers a focus texture (the core moves
  them in each list and puts them back in COMMON at its close); it hands a source back to `focus_copy` /
  `focus_hand_back` as it got it. With the key 1, a focus size the eye can't hold (`focus_size`'s cap, "the asked density didn't fit the room") is
  drawn at its size (8192 px a view at most) into one texture of the focus views' own size per room of the eye atlas
  (2 x focusW x focusH, one slice), and every stereo draw is split: the eyes into the room as bound, the focus views by
  the focus-flag twin into those textures (row 6.w of the twins' constants: the focus views' array slice, 1 in slice
  1, 0 in a texture of their own). A size that fits stays in slice 1 (nothing made). A new size is acted on once it
  held 0.5 s; rooms of the eye atlas made or released make the set again at once (every room has its texture, or none
  is used; rooms of another size change nothing; a check that finds every texture reused and no room added or removed
  keeps the set and its epoch: `focus textures: rooms checked again: every texture of set N reused, ...`). They
  are made past the memory guard, never smaller: `focus textures: on|off: <why> (asked WxH per view, eye WxH, N
  rooms, M MB, past the guard yes|no; S sample(s))` (past the guard only when something new was made; S the eye
  atlas's rooms' most samples). Multisampled rooms (the game's MSAA; appended 2026-12-22, `[experiment]
  ace_multiview_focus_textures_msaa`, live, 1 by default) get focus textures at their own sample count (one mip, no
  UAV, their format and flags), drawn into as into the rooms; copies and resolves between rooms and slice-1 fills are
  made between their textures, and the focus image is our box resolve of the set. The texture handed as
  `SqvfrD3D12MultiViewSource.room` (and the one your upscaler or `focus_hand_back` gets) is then multisampled at the
  room's sample count (one slice, one mip). A live sample-count change is a rooms change: the set is made again at
  the new count (both room generations' textures while the game keeps both; with video memory short the old set is
  let go first, as at a size change: `focus textures: memory short at a sample-count change (N -> M sample(s)) ...`).
  A ResolveSubresourceRegion between rooms isn't made between their textures (`focus textures: a
  ResolveSubresourceRegion of room ... isn't made between their focus textures ...`, once a session).
  The game's own resolve made again for the focus views ((b)) and the MSAA depth fill aren't made inside focus
  textures yet: with a set in use the focus views get the box resolve and the eye's screen masks. With the key 0 the
  focus views stay in slice 1 at its capped size under MSAA, as before. Counted in `SQVFR_MV12_FOCUS_TEXTURES_MADE` and `_PAST_GUARD` (a mod may tell
  the player the focus size needs more video memory than is free: the ACE mod's headset notice). A creation that
  fails lets the whole set go and draws slice 1 at its capped size (`focus textures: NOT made (<why>, hr 0x...) ...`,
  `SQVFR_MV12_FOCUS_TEXTURES_FAILED`, once per failed size), asked again at a size change, when the eye atlas's rooms
  change, when the process's usage dropped by what the set needs, else after 5 s, 15 s, then every 60 s; a larger set
  that failed while a smaller one was in use is asked again once that one is freed (`focus textures: the set let go
  for the failed WxH is held by nothing now ...`). Each of the game's lists holds the set in use at its reset only as
  long as it may need it: to its close when it used none of it, else to its submission (the textures then kept
  kGraveFrames, 16 frames, for the GPU); a list that used a set and is closed but never submitted keeps it, said 64
  frames after the set was replaced (`focus textures: set N (WxH a view, M MB) replaced 64 frames ago is still held
  by L list(s) closed and not submitted ...`); a list executed again without a reset after its set was let go can't
  be made right (`focus textures: list <p> executed again without a reset after set N was let go ...`). While a set is
  in use:
  `focus textures: last second: N focus draws into them, B target binds, S skipped (<reasons>), C copies, R barriers
  mirrored; ...`. **Focus groups** (`[experiment] ace_multiview_focus_group`, on unless 0; live, each list takes it
  at its reset; appended 2026-12-21): a pass's focus draws are recorded and drawn after its eyes' draws, in the same
  list, in one bind of the focus textures' targets instead of a bind and a restore each (each switch of targets costs
  the GPU ~5 us). A mod sees no change: the focus draws land in the same textures, in their own order, with the state
  each was recorded with. Anything a focus draw can't be moved across draws the group first: render targets or a
  render pass, any barrier, copies, resolves, clears and discards, dispatches, queries and predication, heaps set, a
  bundle, an immediate write, raster state the core doesn't follow (viewports, scissors, depth bounds, ...), another
  draw, the core's own work on the list (`focus_source`, `focus_copy`, `focus_hand_back` included) and the list's
  close, and a vertex buffer set at slot 16 or past. An ExecuteIndirect whose command signature sets root constants,
  root views, vertex or index buffers before its draw is grouped too: after the call the core takes those bindings as
  D3D12 leaves them (constants 0, null views and buffers: DirectX-Specs, Indirect Drawing, "State leakage"), so a draw
  after it gets what it would have got per draw; set them again after an ExecuteIndirect before a draw that reads them,
  as D3D12 requires anyway. A stereo draw whose pipeline declares a UAV (or whose shaders don't say), under stream
  output, inside a render pass, after a bundle or ClearState in that list, or an ExecuteIndirect whose signature sets
  more than the core follows or was made for another root signature than the bound one stays per draw. Lines: `focus
  groups ON|off (ace_multiview_focus_group=N): <why>` once and on a change; while groups are drawn: `focus groups:
  last second N groups of M focus draws (X a group; drawn at: <the most common reasons>), B target binds; K stereo
  draws kept per draw (<why>); CPU: replays T ms, records U us a draw`; once a session, at the first second with split
  draws: `focus groups: [WARNING: only ]P% of the split draws grouped (G of S in the last second); per draw: <the most
  common reasons>` (the warning under 90%); `focus groups: a flush hook refused: focus groups off ...` when a hook
  they need can't go in (nothing else is turned off). Focus screen masks follow: a mask's focus views are drawn into its room's focus texture (a mask
  that isn't a room: into ours, one slice of the focus views' size), and the readers' reads at an atlas UV are scaled to
  that store by rows 3.w and 5.w (exactly 1 in slice 1); a slot whose mask was written for another set reads the eye
  mask that frame (`a mask written for another set` among the skip reasons). With the post chain off, the final pass
  and the scene colour's composite are drawn again over the whole focus texture (viewport = scissor = 2 x focusW by
  focusH, a texture of ours that size for the final pass): its room reads take the focus textures, the colour one the
  scene copy, and the veil is resampled with a target UV over the focus texture. Only once a guard proves it: every
  binding the core replaces is either sampled at a TEXCOORD exactly as interpolated (no arithmetic, no offset, no size
  query), or loaded at the target's own pixel (TextureLoad at the converted SV_Position x and y, mip 0, no offset; the
  texture bound there of the target's size); SV_Position is used for nothing else, and no texture the core doesn't
  replace is loaded at the pixel. Read once per pipeline (`focus textures: guard read pipeline <p> (vs <hash> ps
  <hash>): ...`, both forms counted; when drawn: `focus textures: the final pass's|the composite's pipeline <p> drawn
  WxH over its list's set N ...`). With the upscaler or focus AA in use, a set's image is held (the last good one
  shown) until the first hand-back into that set (one into its textures under a set made earlier for a room change
  counts): `focus textures: focus image held: no hand-back into set N yet ...`; after it, a frame without a hand-back
  is drawn as slice 1 draws it. A set that gets none in 30 frames and 1 s (both) from its first use is refused. A pass the guard can't prove, a per-eye viewport, a display tail, or a post chain pass with
  the chain on refuses the set (`focus textures: refused by pipeline <p> (vs <hash> ps <hash>), set N: <why>`, then the
  `off: a reader can't take them` line; a room read through a view other than a 2D one of its top mip adds `(binding
  t<r> space <s>: view dimension, format, first mip, mips, slices, desc; room <p> format, mips, samples: <why>)`). The
  views taken besides a 2D one of the top mip: a multisampled view of a single-sample room, a 2D view of the game's
  plane, and a 2D view covering lower mips only where every read of it is a same-pixel load of mip 0 (the focus
  texture has one mip): `focus textures: pipeline <p> reads a room through <binding ...>: remade over its focus
  texture as ...`; that frame's focus image is held, never slice 1's stale views. A refusal
  counts only for the set the refusing list drew with (`a refusal by a list of set N ... ignored` otherwise). Readers
  still not made for focus textures are skipped while a set is in use, each reason said once (`focus textures:
  skipped: <reason> (first time; ...)`) and counted: the slice probe and the box-edge check. The upscaler's path (stage DLSS) reads the focus textures: `focus_source` hands
  out the list's focus texture as `room` (subresource 0, `state` that texture's in the list, `stateFrom` 1) and `rect`
  at the size the focus views are drawn at, so a mod sizes its upscaler from `rect` as before; `focus_copy` and
  `focus_hand_back` take it from there (a mod hands the struct back as it got it; one of another list's set is
  refused). The core moves a focus texture itself and puts it back in COMMON when the list closes: a mod never
  barriers it. Focus AA's input copies and the chain-off scene copy are taken from the focus textures too. All or
  nothing: when the upscaler or focus AA can't take them (a format that doesn't copy, FSR or a texture of ours not
  made at that size, or no hand-back into the set 30 frames and 1 s from its first use) every focus view goes back to slice 1 at
  its capped size until the asked size changes (`focus textures: off: a reader can't take them (<why>): ...`).
  Multisampled rooms stay in slice 1 for now (`focus textures: off: multisampled rooms: ...`). A core
  before them answers 0 for the three counters.
  **Live eyes** (`[experiment] ace_multiview_live_eyes`, on by default only with focus textures on, experimental;
  appended to ABI 1 2026-12-22, for a mod that opts in with `SqvfrD3D12MultiViewStart.liveEyes` = 1). The periphery
  changed live, downward from the launch size, with no relaunch: the game keeps its launch-size targets and the core
  draws the eyes into a smaller region of them. The mod calls `set_eye_region(shareX, shareY, hold)` with the share of
  each launch eye (1: the launch size, 0.25 at least); the core takes a new share once it has stood 30 frames, rounds
  each side down to whole 16-pixel blocks (at least a quarter of the launch size), and from that frame on scales the
  viewports and scissors of every pass into room textures by the share (eye e lands at x = e x the region's width, from
  the top left: the compositor's `eye_region` layout), clears what lies outside the region (colour 0, depth 0) once per
  room per region at the pass's first draw (each room in its own pixels, half and quarter resolution ones too; again
  after frames at the launch size), and leaves the focus views at the launch size's constants (their image is
  the same at any region). Hand the compositor `drawn_eye_region`'s answer (the region the frame of the image
  `debug_image` last answered was drawn with) from your `eye_region`, never the newest setting. The core also tags
  each swapchain image with the size its final pass was drawn at (no mod work): a frame the layer can't compose (no
  focus image, faded out, an output wait timed out, an `xrEndFrame` without a new release) goes out at that size, eye e
  at e x the live width (or, with no focus image, the eyes composed alone), and composed frames read the eyes by that
  tag rather than by a held focus image's shares. Lines: `d3d12 multiview: live eyes: the swapchain image <p> tagged
  at the live size|at the launch size (...)`, `views4 uncomposed: run N: M frame(s) without focus views (<reason>)
  ...`, `replay compose: eyes alone (<reason>) ...`. What only the mod can
  resize stays the mod's: the game's own constants, its compute dispatch sizes, its copies (but one: the mirror copy
  below, if you opt in) and its upscaler call; until it does, pass `hold` 1 (log your reason) and the launch size stays. The core holds it itself with frame generation on. With the focus fitting slice 1, a live region keeps the focus views there when every stereo draw is split (focus
  culling's split: the eyes by the game's pipeline with the live constants, the focus views by the flag twin; appended
  2026-12-22, `[experiment] ace_multiview_live_slice1`, live, 1 by default): no focus textures are made for it. Where a
  draw can't split (the doubled route's one call, the key 0) the focus textures for the region, as before,
  until the rooms, the post path or the rules change. Lines: `... live eyes: slice 1: the eyes by their own call ...`,
  `... live eyes: slice 1 can't serve the live region (<why>): the focus textures for it, as before`, `... live eyes:
  slice 1: a stereo draw (shader H) drawn as one call ...`, `... live eyes: slice 1 tried again: ...`.
  **Live eyes' mirror fix** (appended to ABI 1 2026-12-28, for a mod that sets `SqvfrD3D12MultiViewStart.liveMirror` = 1
  with `liveEyes`; `[experiment] ace_multiview_live_mirror_fix`, live, 0 by default: the fix is on only with it at 1).
  While the eyes are live, a game's own desktop or spectator mirror copies its submitted eye image whole and shows the
  packed eyes small, with stale frames around them. With the flag the core replaces that one copy: a whole copy (no box,
  or a box of the whole image) of a swapchain image the game submits, 1:1 at 0,0, subresource 0, into a single-sample 2D
  texture of the same size that isn't an eye texture of the core's, nor a swapchain image, on a direct list outside a
  render pass. The core takes the region the image was written with (the game's draw or copy into it this frame or the
  last), copies it into a texture of its own, stretches it over the whole size by a compute pass (each eye's half
  clamped half a texel inside, no sRGB view: a texel hit exactly keeps the copy's value) and copies the result into the
  game's texture. The game's textures stay in their states; the core puts its compute pipeline and bindings back, and
  its two views go in its tail of the game's bound shader-visible heap, or, where the list has none of the game's tailed
  heaps set (a copy-only list), in a small heap of its own, the list's heaps (or none) and tables set back after. Every
  other copy goes as the game made it, and so does a copy recorded on a thread while the layer's call into the OpenXR
  runtime runs there (the runtime's own, or the layer's), or on a list made inside such a call (a runtime's work on a
  thread of its own outside these calls isn't told apart); a copy whose image was last written by a list whose region
  isn't known; at the launch size nothing changes. Formats: 8-bit RGBA/BGRA, 10:10:10:2, 16-bit float RGBA, 11:11:10
  float. Lines: `... live mirror fix: offered|not offered (the mod set|didn't set SqvfrD3D12MultiViewStart::liveMirror)`
  at the start, `... live mirror fix: in force: on|off (ace_multiview_live_mirror_fix=N, read live)`, `... live mirror
  fix: drew: ...` once a region, `... live mirror fix: a copy left as it is: <reason>: <both sides> (each reason said
  once an image)`, `... live mirror fix: off for the session: lists with our pass went to two queues ...` (`... on again
  (a new session|another device): its queue check starts over`), `... the image P written in frame N by a list whose
  region isn't known (not latched) ...`, `... a write into the image P by a list whose region isn't known ... the known
  region kept`. 0 (and a mod built before it): every copy as the game made it.
  **The focus corner mask** (appended to ABI 1 2026-12-29, for a mod that sets `SqvfrD3D12MultiViewStart.focusMask` = 1;
  used only with the player's `[experiment] multiview_focus_mask=1`, 0 by default, and `[quad] focus_mask`; the corner
  radius and `focus_mask_margin` read live). Right after the game's whole clear of a focus view's depth to 0 (reversed)
  or 1 (normal), the core clears the texels of the rounded box's corners the compositor never shows, whole 8-texel cells
  more than the margin outside the rounded edge, to the near value (1 or 0), so the game's depth-tested draws skip them;
  in slice 1, in focus textures and in multisampled rooms alike. The margin is the player's, at least 16 eye texels at
  the focus views' density and at least the upscaler's reach (8 input texels), so nothing shown, nor what an effect or
  the upscaler reads next to it within the margin, changes. Each eye's corners are cleared only after focus AA filled
  its own copies of that eye (the colour, depth and vectors the core's FSR or the mod's upscaler reads) from the nearest
  texel the scene drew, along the corner's radius half the margin outside the edge; without focus AA, where it refused
  that view, or with a copy format that takes no typed UAV load and store, that eye's view is drawn whole. A frame's
  clear and fill take the shape the frame was drawn with; the compositor takes the live setting, so a corner that opens
  up while the player moves the slider shows the fill's stretched neighbouring colour for the frames in flight, and the
  upscaler's history starts over once when the drawn area grows. A custom outline isn't served (the box stays whole).
  Set it only if no pass of your game that ignores the depth writes something a shown texel reads within the margin.
  Lines: `... focus corners: asked|off (multiview_focus_mask=N, the mod set|didn't set ...)` at the start, `... focus
  corners: on: N rectangle(s) a view, ... texels (P% of WxH) at the near depth ...` once a size and shape, `... focus
  corners: off: <reason>` once a reason, `... focus corners: last second: ...`, `... focus corners: focus view E not
  filled before the upscaler: <reason> ...`. 0 (and a mod built before it): the whole box drawn.
  Live eyes and multisampled eye textures: a mod that sets `liveEyes` on a game with multisampled eye textures (the
  game's MSAA) gets live eyes there too, in slice-1 mode and with a focus past the eye's size through multisampled
  focus textures (the eyes are drawn into the region of the multisampled targets, their outside cleared by
  render-target and depth clears: a multisampled texture has no UAV; the focus views at the launch size's
  constants). Give rules for the game's MSAA resolves like any other pass (a per-eye viewport offset and size), or
  keep a hold of your own (`set_eye_region`'s `hold` 1) while its MSAA runs. The player's `[experiment]
  ace_multiview_live_slice1_msaa=0` (live, 1 by default) holds the launch size in the core whenever the eye atlas's
  rooms are multisampled, on every route (hold reason "the game's MSAA: ace_multiview_live_slice1_msaa=0"). Lines:
  `... live eyes: slice 1 under MSAA on|off (ace_multiview_live_slice1_msaa=K)`, `... live eyes: held at the launch
  size WxH (asked ...): the game's MSAA: ...`.
  Say your reason for the headset menu in `SqvfrFocusDlssState.liveHold` (appended to ABI 1 2026-12-22) from your
  focus-image table's `dlss_state`: `SQVFR_LIVE_HOLD_PASSES` (your game's own passes not resized yet), `_MSAA`, `_FSR`,
  `_FRAMEGEN`, and (appended 2026-12-22) `_DLSS_MODE` (5: your game's DLSS below DLAA) and `_NO_DLSS` (6: no DLSS
  evaluation of the game's seen yet); 0 (and a mod built before it) lets the menu say only that the mod holds it. The menu's Periphery row then
  reads `(launch size now)` with the reason in plain words; with nothing held it is live from the launch size down and
  says that above it needs a relaunch. The launcher's Resolution card follows the layer's `launch_periphery_live` (0
  next launch, 1 live, 2 held now); the layer logs `frame: four views: the periphery ... (told the launcher)` on each
  change.
  A mod that leaves `liveEyes` 0 (and every mod built before it) is untouched: the eyes at the launch size, as before;
  a core before the entries doesn't reach them. Log: `d3d12 multiview: live eyes: on (launch WxH -> live wxh, x% x
  y%)`, `... off (the launch size WxH)`, `... held at the launch size WxH (asked ...): <why>`, each second `... last
  second: passes scaled N, outside clears N`, and at the start `... live eyes: on|off (ace_multiview_live_eyes=K, the
  mod opted in|didn't opt in)`.
  **Live eyes' constants** (`SqvfrD3D12MultiView::set_live_constants`, appended to ABI 1 2026-12-22): the game's
  shaders that read the launch eye size from a constant buffer, as rules (`SqvfrLiveConstantRule`, sized; the first
  rule's `size` is the stride): a shader by the FNV-1a 64 hash of its bytecode (the `%016llx` the core's logs print;
  0: every shader of that stage that binds the cbuffer, unless it has rules of its own for that same cbuffer), its
  stage, the cbuffer's
  `register(b<reg>, space<space>)` and size in rows, a row, components (bits 0-3) and an operation: `KEEP` (reviewed,
  nothing changes), `SCALE_X/Y` (x the region's share: a width, an x offset of eye x the launch width), `INV_X/Y` (a
  reciprocal size), `SCALE_AREA` (a pixel count), `HOLD` (the launch size while that shader runs). Value types: float,
  int, uint, and float of whole pixels (rounded after). The core finds each cbuffer in the bound root signature: a
  root CBV is copied into a buffer of ours and patched on the GPU in the game's list right before the eyes' call that
  first reads it (so it sees what that call sees, however and whenever the game wrote it), then the game's address put
  back; root constants are patched as set and put back. A copy is read only as far as the game's buffer goes (a
  buffer made while live eyes are on, CreateCommittedResource3 included; one the core didn't see made is bounded by
  the size the bound shader's own reflection declares for that cbuffer, which the game must back: read once per shader
  from its disassembly, `... shader H declares cbuffer bR spaceS as N row(s)` and `... pipeline P: cbuffer bR spaceS's
  buffer wasn't seen made: our copy reads the N row(s) its shader declares`; neither known holds the launch size,
  named), is reused for the list's later eye calls until a copy in that list writes the buffer again (then made
  again; a compute shader's write into a constant buffer between two eye calls of one list isn't seen), and lives in
  a ring of ours freed as the core's other rings are (our fence on the queue, or 8 frames with
  `ace_multiview_ring_by_frames=1`). Nothing of ours is recorded inside a render pass, in a bundle or on a copy list
  (the launch size holds, named); a compute list takes patches and compute rooms' clears. The core does no per-list or
  per-call work for live eyes until the first `set_eye_region` below 1 without `hold` (log `... live eyes: armed by
  the first live request (x% x y%, not held by the mod) ...`). The focus views always read the game's values. A cbuffer
  behind a descriptor table, an ExecuteIndirect whose commands set a patched argument, or a stereo draw drawn as one
  call for the eyes and the focus views (the focus views fit the targets' second slice: no focus textures) can't be
  patched: the launch size holds from the next frame on until the share is asked again. Rules only apply to graphics
  passes into room textures and to dispatches; at the launch size nothing runs. Read your shaders' reflection for
  rows and fields. A matrix remapped for the region (a projection whose uv must land at the share x its launch uv,
  or an inverse fed the region's NDC) takes `ADD_X/Y`: the value += c x a source (`srcRow`, `srcComp` 0-3 or 4 for
  the same component) as the game wrote it, c one of `SQVFR_LIVE_COEF_*` (f - 1, 1 - f, 1 - 1/f, 1/f - 1, f the
  axis's share); a forward projection's x row takes `SCALE_X` plus `ADD_X` (f - 1) of its w row, y (NDC y up) `SCALE_Y`
  plus `ADD_Y` (1 - f). `COPY` sets the value to a source's bits. A dispatch that isn't by pixel (by particle) takes
  `WHOLE_GROUPS`: its groups as given (otherwise they are cut by the share). Ops apply in the rules' order; a source
  is always read as the game wrote it. `DIVISOR` (compute only): the shader's float divisors made from (row,
  components) as uint (uitofp, used only as a divisor: 1 / size) read `srcRow`'s same components in a twin the core
  makes from the bytecode at the first live dispatch (rules given before the pipeline is made) and runs for the eyes
  only while live; pair it with a `COPY` that fills that row (for a bound test at the region's size and a uv at the
  launch size's). Log: `... pipeline P (cs H): its eyes' twin made (N divisor(s) from row R read from row S), used
  only while live` or `... its eyes' twin can't be made (<why>)` (the launch size then holds).
  **The finer mip** (appended to ABI 1 2026-12-29: `MIP_FINER` 12, `FINER_X` 13, `FINER_Y` 14, `FINER_AREA` 15,
  `FINER` 16), for a pass that meters a picture at a mip level by thread id, such as an auto exposure histogram: live,
  the same mip of a smaller picture covers more angle a texel, so the meter sees a different picture. `MIP_FINER` on
  the level (a uint, `srcRow` the SRV register `t<srcRow>` of the cbuffer's space it reads) makes the eyes read k levels
  finer, k = round(log2(1 / share)) of the area's share, at most the level its grid covers (one or two launch eyes at
  1/2^L) less its view's first mip; that dispatch's groups then cover the region at the finer level (more groups than
  the game gave when needed). The pass's resolution takes `FINER_X/Y` (x share x 2^k), a divisor `COPY` made takes
  `FINER` after the copy (x 2^k), and a pixel count in a later pass on the same list `FINER_AREA` (x both shares x
  4^k): they use the k of the last `MIP_FINER` dispatch on that list (on a list with none, the k that pass last used at
  the same region, said once: `... finer mip: cs H: its FINER ops on a list with no metering pass: k K of cs M at the
  same region WxH`, or at another region k 0: `... its FINER ops at k 0 on a list with no metering pass ...`), and act as `SCALE_X/Y`, `SCALE_AREA` and `KEEP`
  when k is 0 (the launch size, a share within a mip step, a grid or view not known). Opt in only for such a pass; a
  core before them refuses the rules (`set_live_constants` answers fewer taken): send your rules again without them.
  Log: `d3d12 multiview: live eyes: finer mip: cs H: region WxH of LWxLH (share a x b), its grid at level L of a WxH
  texture (view mips m-n), k K: read at level L-K, groups AxB -> CxD` or `... k 0 (<why>): its level and groups as the
  region's cut gives them` (once a shader, region and answer).
  Log: `d3d12 multiview: live eyes: constants: N rule(s) taken (...), R refused`, `... rule I (shader H) refused:
  <why>`, `... pipeline P (shader|cs H): N parameter(s) patched for the eyes`, `... our patch ready ...` or `... our
  patch can't be made (<why>) ...`, `... live eyes: shader H: <why>: the launch size held from the next frame on
  (<reason>)`, `... pipeline P: root parameter N (a CBV its rules patch) not bound as one at an eye call`, and each
  second `... constants last second: copies N (K KB), eye calls patched N, root constant words N, copies refused for
  room N; dispatches cut N, rect clears scaled N, twin dispatches N; copies made again after a copy wrote their buffer
  N, released pipelines forgotten N`. A core before the entry: hold the launch size (`set_eye_region`'s `hold` 1).
  With rules given, the rest of the eyes' frame: a dispatch of a shader with rules is cut to the region (its grid,
  one pixel a thread, matched to a texture of one eye or both at the launch size or 1/2, 1/4, 1/8 of it, then as few
  groups as cover the region's part; a grid that matches none: each axis by the region's share, rounded up); rect
  clears of a room are scaled as the viewports are. Held (the launch size from the next frame on, the shader or reason
  named once): a dispatch with no rule, unless its recorded tables prove it touches no eye's image (appended
  2026-12-22, `[experiment] ace_multiview_live_compute_pass`, live, 1 by default; 0: every dispatch with no rule holds,
  as before): it writes no room, every write of it is seen, it reads no room, no table of it is unbounded, bindless or
  unrecorded, and no output of it is eye-shaped (one eye or both at the launch size or the live region's, or 1/2 to
  1/64 of either, rounded either way; a buffer of one element of 1-64 bytes a pixel or tile of those). Such a pass runs
  whole with the game's constants: `... live eyes: no rule, let through: cs H (pipeline P) dispatch XxYxZ: ...; reads
  ...; writes ...`; a held one's line says which condition failed (give a pass that isn't an eye pass a `WHOLE_GROUPS`
  rule, which also says "nothing to patch"), a
  dispatch whose rules are `WHOLE_GROUPS` alone (nothing patched) that writes a room all the same, a draw into room
  textures whose pixel shader has no rule (a draw without one writes depth by NDC and is served), an indirect dispatch
  of a pass with rules that cut its groups (its group count is the GPU's; a `WHOLE_GROUPS` pass is served), a part of
  a room copied to or from a texture that isn't a room, a room's mip
  past 0 copied by part, a box that doesn't move to whole pixels at the share, a pass with room and other targets at
  once. A shader with no rule holds still (appended 2026-12-22): a new share asked isn't tried again, and no focus
  textures are made for a try, until the eye atlas's rooms, the game's AA or post path or your rules change. Each
  distinct shader with no rule met in the eyes' frame is named once a session with its call (the hold stops at the
  first, the rest of that frame's lists name the others): `... live eyes: no rule: cs H (pipeline P) dispatch XxYxZ,
  threads AxBxC: <why>; writes <texture P WxHxD fmt F (a room) | buffer P N B, ...> (each shader named once a
  session)`, `... live eyes: no rule: ps H (vs V, pipeline P): a draw into room textures; draws into <rooms> ...`,
  `... live eyes: a new share asked (x% x y%): held still at the launch size, no new try (...)` and `... live eyes:
  shader H's pass tried again: ...`. To find every shader your rules miss in one drive, set `[experiment]
  ace_multiview_live_census=1` (live, 0 by default; appended 2026-12-22): each dispatch and each draw into room
  textures is judged as live periphery would judge it, at any size and with live periphery never asked, nothing drawn
  changed and nothing held, and each shader that would hold is named once a session: `... live eyes: census: would
  hold: cs H (pipeline P) dispatch XxYxZ, threads AxBxC: <why>; writes a room=0|1: ...` and `... live eyes: census:
  would hold: ps H (vs V, pipeline P): <why>; draws into <rooms> ...`. The census also judges copies, binds and
  clears (appended 2026-12-22): `... live eyes: census: would hold: a copy: <why>; from P WxH fmt F sub S (a room |
  a swapchain image | not a room), box l,t-r,b at x,y into P WxH fmt F sub S (...)` and `... census: would hold: cs|ps
  H (pipeline P): <why>; <objects>` for a draw doubled in one call, constants set by an ExecuteIndirect's commands, an
  indirect dispatch, targets mixing rooms and other textures, and our patch or clear refused where the call is
  recorded (a render pass, a bundle). Every hold line names its objects on the line itself. A part of a swapchain
  image copied out (after the eyes' frame: a mirror or the desktop) never holds: `... live eyes: a part of a swapchain
  image copied out (not an eye's input ...): left as it is, the region not held; <the copy> (said once)`. A half of a texture of the atlas's
  size that isn't a room copied into an eye-size texture while an eye-size result is copied back at a half of such a
  texture (this frame or the last: a game's per-eye upscale out of its atlas and back) is left as the game gave it: the
  round trip is an identity in the atlas's coordinates, the eyes' packed regions go through it where they lie: `...
  live eyes: a half of P copied into an eye-size texture, left as the game gave it: ...` (once a texture); a half of a
  room copied into an eye-size texture (the same evaluation's depth) is then left as given too, so every input of it
  lies under the others. The first copy back is named once a session: `... live eyes: an eye-size result copied back
  at an atlas half: from P WxH fmt F into P WxH fmt F at X,0 (the left|right eye's half): ...`. Without such
  a copy back it holds, its line naming the writer seen this frame (`; its writer this frame: pipeline ... (its rules
  cut it to the region | its rules hold or leave its groups whole | no rule)`, or `; no writer seen this frame`).
  The game's own upscaler at its native size (appended to ABI 1 2026-12-23, `SqvfrD3D12MultiView::
  live_upscaler_scope(list, open)`): an upscaler that runs per eye over the halves the game copies out and back (the
  round trip above) is an identity in the atlas's coordinates, but its passes are shaders of a vendor DLL with no rule
  of yours (and other hashes in each version). Call `live_upscaler_scope(list, 1)` right before the game's upscaler
  call on `list` and `live_upscaler_scope(list, 0)` right after it, on the same thread and the same list, closing only
  an open that answered 1 (decide once per call; a key of yours read in between must not unpair them). Inside the
  scope the core checks much less than for other unruled dispatches: reads of rooms, writes it doesn't see and
  bindless or unbounded tables are not checked; only a write the core sees into a room holds (`... live eyes: no rule:
  cs H ...: the game's upscaler call (the mod's scope) writes a room texture; writes ...`). A shader your
  `set_live_constants` rules name keeps its rules inside it. A scope left open lasts until that list's Reset (every
  unruled dispatch on it let through until then): pair them. Tell the upscaler the region yourself, from
  `list_eye_region` on that list: its jitter x the region's share each way (the game's NDC jitter moves the geometry
  by its told pixels x the share), a vector scale that is the launch eye's (uv vectors) x the share (pixel vectors
  stay 1, 1), and its render size as told. Reset its history whenever the region its list is drawn with changes,
  the way back to the launch size included (its history holds the region's layout): once per context, on the first
  call at the new region. Only call the scope, and change what the game tells its upscaler, where the upscaler really
  runs at its native size (render = upscale = the launch eye); otherwise hold the launch size. Sim-QVFR's ACE mod hands
  AMD's ffx-api a copy of the game's description while live, one copy with reset 1 on the way back, and the game's own
  description byte for byte otherwise. A mod that never calls it gets every dispatch judged as before; on a core
  before the entry, hold the launch size while the game's upscaler runs. Lines: `... live eyes: the game's upscaler
  call (the mod's scope): cs H (pipeline P) dispatch XxYxZ let through: ...` (once a shader; `census: ` before it
  under the census) and each second `... live eyes: upscaler calls last second: N scope(s), D dispatch(es) let
  through, H held (a room written)`.
  The census also names what live periphery never judges, once a pipeline: `... census: not judged: cs pipeline ...
  dispatch XxYxZ: the post stage left it before its verdict ...` and `... census: not judged: draw pipeline ... into a
  target that isn't a room (P WxH fmt F) ...` (at most 128). A mask producer's twin (a per-eye pass the core makes again
  for the focus views) reads a texture of the eyes' that isn't remade for them (ACE's normals) at the eye-atlas UV x the
  live region's share while the eyes are live (the eyes' texture holds them packed there); at the launch size the read
  is as before. To see every
  hold of a drive at once, set `[experiment] ace_multiview_live_holds_off=1` (live, 0 by default, a diagnostic): a
  pass's hold is logged once a kind and not applied, the eyes stay live and the picture may be wrong: `... live eyes:
  holds not applied (...)` when set, then `... live eyes: hold not applied (ace_multiview_live_holds_off=1: the
  picture may be wrong): shader H: <why and objects> (...)`. Frame generation, MSAA rooms, the mod's hold, the key, the
  opt-in and our constants' ring running out still hold. A part copied between two rooms is moved into the region (each x by its eye: e x the room's live eye width +
  its x in the eye x the share; y x the share); the focus views' copy keeps the launch size's box. Log: `... live
  eyes: shader H: <why>: the launch size held from the next frame on`, the second's line's `dispatches cut N, rect
  clears scaled N` and `... live eyes: last second: passes scaled N, outside clears N (compute rooms N), copies moved
  N`. A room a dispatch writes through a UAV (found by the post stage) is cleared outside the region at that mip once
  per region and room, right after the first eye dispatch that writes it there (a copy from 4 MB of zeros of the
  core's: `... compute rooms' outside clear ready`): a filter's taps past the region's edge read 0 there.
  **Live eyes with the game's own upscaler** (appended to ABI 1 2026-12-22): a part copied between a room and a
  texture of one of its eyes (half the room's width, all its height: an upscaler's per-eye inputs and output, ACE's
  `dlss_*_viewN`) is moved: out of the room, the eye's region (at e x the live width) into the texture's top left; back
  in, the texture's top left into the room at e x the live width. The texture copied into is cleared outside the
  region to 0 (colour black, an inverted depth's far, no motion) right after the game's copy, once per region (kept on
  the texture: one made again at the same address is cleared again), so an upscaler that reads the whole launch-size
  texture never pulls in an older region. An eye-atlas texture that isn't a room copied out by part holds the launch
  size. `SqvfrD3D12MultiView::list_eye_region(list, out[4])` (call it while recording, on the list's thread) answers
  the region the work on `list` is drawn with (launch then live sizes; 0, 0: the launch size): the list keeps one
  region, so the inputs drawn on it and the upscaler call agree. Keep the game's own upscaler feature and its own call;
  in your evaluate detour tell it, for that call only, the jitter x the region's share each way (the game's NDC jitter
  moves the geometry by its told pixels x the share), the vectors' scale x the share when the game hands them in uv
  (a scale of its launch eye; 1, 1 pixels need nothing once its packing pass runs at the region's resolution), and a
  reset on the call the region changed for (each eye once), then put the game's values back right after its call.
  `SQVFR_MV12_GAME_MSAA_RESOLVES` counts the game's MSAA resolve dispatches (the post stage finds them): rising, the
  game's MSAA runs now. Log: `d3d12 multiview: live eyes: eye texture copies out of a room|back into a room: box
  ... to x,y (launch WxH -> live wxh ...)`, `... eye texture P (WxH fmt F) cleared outside its wxh region ...`, the
  per-second line's `eye texture copies moved N, eye textures cleared outside N`. A core before the entry: hold the
  launch size.
  **Focus image format:** `debug_image` hands an image in the submitted swap chain image's own format, holding the bytes
  the game's final pass wrote; the compositor reads it by the same rule as the eyes (`post: focus image handed as fmt
  F (the submitted image's fmt S; ...)`, `compositor: focus image fmt F read as R, eyes fmt E read as R2 ...: decoded
  as the eyes are`). **Slice 1's freshness:** each room texture's slice 0 and slice 1 last writes are followed from what
  D3D12 shows (draws into its targets, its UAVs in a dispatch's tables, copies, resolves and clears into it, and the
  UAV state entered and left while work the core can't read ran: an unseen writer such as NGX). A doubled or final pass
  that reads a room whose slice 1 is behind gets it filled first from its nearest fresh ancestor of a format that
  copies into it, walking up its lineage past ancestors that are stale too (the room made readable as the unseen
  writer's window opened, the room a kept-single pass read, a multisampled room resolved); last resort, this frame's
  room of its format the stereo draws wrote (the lit scene, the steps after it skipped: no AA in the focus then):
  `post: room P slice 1 filled from Q (copy|resolve, ...): ...; walked: A (fmt F, slice 1 stale) <- Q (...)`. With none,
  the read is held against the frame's pass graph (what each post pass wrote from what it read): the focus image is
  held only if that pass feeds the final pass's image (`post: stale read on the final pass's path (the focus image
  held): the final pass <- ... read stale by pipeline ...: room P`; off the path: `post: N stale read(s) off the final
  pass's path: not held ...`). Each read's state and reason: `post: chain:
  <pass> reads room P (fmt F): slice 1 stale: slice 0 last written by <writer> kept single: <why>; filled from Q|not
  filled: <why>; its lineage: ...` / `... fresh`. `[experiment] ace_multiview_check=1` (off by default): at each phase
  change and every 5 s a small readback of the focus image as handed (any source; the final pass's own texture when it
  is the source) and the eye over the box edge, logged as `check: focus vs eye at the box edge: luma focus A eye B
  (ratio R) ... (in range|out of 0.9-1.1|not judged: the debug source; focus image source: ...)`, `check: eye 1
  (right) at its box edge: luma focus A eye B (ratio R, ...); left vs right focus ..., eye ...` (each eye judged on its
  own) and `check: tonemap input slice 1: mean ...`; `check: not recorded: <why>` once per reason; a readback not back
  in 120 frames, or whose list was reset unsubmitted, is dropped and the next one recorded (`check: the readback
  recorded at frame N ... dropped ...`). 3 checks in a row outside 0.9-1.1 (either eye) and more than 0.02 of luma
  apart (a dim scene's small differences never count) hold the focus image (`check: THE FOCUS IMAGE DOESN'T MATCH THE
  EYE: ...`) until one matches; the held line names it apart (`post: focus image held: ..., the luma check holds
  it|doesn't hold it, ...; the display output's pass: [the writer of the final pass's input: ]...`).
  **The post chain and the scene colour** (`[experiment] ace_multiview_post_chain`, 0 by default; `post chain on|off`
  at start): off, only the final pass is made again; every other pass that would be doubled stays single (`... the
  post chain off ...`, its reads and writes still recorded in the pass graph). The final pass's input is chosen among
  all the 2D textures it reads, rooms or not (the most colour-like view format: with rooms for render targets and depth
  only it is often a compute pass's output); it and the final pass's colour room inputs (a 2D view of the top mip)
  read a copy of the **scene colour**'s slice 1 instead: the colour render target the stereo passes drew this frame or
  last that the chosen input descends from in the pass graph (any format, size or pass order), else the most
  colour-like one most drawn (`post: final pass input P (a room|not a room, fmt F) chosen of N 2D read(s); scene
  colour: room P (fmt F, N sample(s)) of K stereo-drawn colour target(s): the final pass's input descends from it (pass
  graph: ...)|fallback: ...`). A chosen input outside the room read through anything but a 2D view of its top mip
  keeps the final pass single. Its
  slice 1 is copied (a multisampled one resolved) into a texture of the core's as each stereo pass into it ends
  (`post: scene copy: ...`); the final pass stays single without a copy in the last 2 frames. Other room reads keep
  their own slice 1 (`post: final pass reads room P ... through its own slice 1: <why>`). What the focus then lacks
  next to the eyes: every pass between the scene and the final pass (AA/upscaling such as TAA, DLSS, FXAA and the MSAA
  resolve's own filter beyond a box resolve, sharpening, compute AO or effects applied after lighting); the final
  pass's own work (exposure, LUT, bloom veil resampled per box, grain) stays. **The display tail** (appended
  2026-12-17): a final pass whose chosen input is display-referred (8- or 10-bit UNORM: an LDR pass after the tonemap,
  such as FXAA) while the scene colour is HDR can't be fed the scene copy (it would skip the tonemap: a darker, wrong
  focus image). The core follows that input up the pass graph through every display-referred room to the HDR image
  the first of them reads (`post: chain off: the final pass's input P is display-referred (fmt F) while the scene copy
  is HDR (fmt G): its display tail room P (fmt F) <- ..., first fed from N HDR read(s) (Q): ...`), makes those passes
  (full-screen draws) again on slice 1 from the next frame, the first one fed from the scene copy (`post: the display
  tail's first pass input ...`), and the final pass then reads their slice 1. Until each tail room's slice 1 is drawn
  this frame or last, or when the lineage can't be followed (the eyes at another scale of the atlas, an atlas-size
  texture no texture of ours can stand in for, a pass not seen, more than 8 passes, no HDR image above them), the final
  pass stays single with the reason (`post: final pass ... kept single: its input is display-referred ...`; the
  `no display tail now` line names the texture it stops at: pointer, size, format, flags, name, room verdict): the
  periphery alone, never a wrong image. Only the image's lineage is followed: a display-referred input of another size
  (a colour LUT, a noise or vignette texture) is a side input, read as it is (`display tail: side input ... read as it
  is, not followed`). A tail pass may be a draw or a dispatch; an atlas-size tail texture outside the room (a plain
  target, a UAV-only texture) gets a texture of ours holding its focus views (`display tail texture P ... isn't a room:
  our texture T made for its focus views`): its pass is made again into ours (our RTV, or our UAV over the focus
  groups), the passes after it read ours (a 2D view of its top mip). With focus_aa's deferred list, the tail's passes are drawn again there before the final pass, so the
  focus AA reaches them (`post: focus aa: the display tail's N pass(es) drawn again in our deferred list ...`). Each
  change of the game's AA or post path as the final pass sees it is one line (`post: the game's AA or post path
  changed: the scene colour P at N sample(s) (was M), the final pass pipeline ... (was ...)`). While the scene colour
  is multisampled and the final pass's input comes through a pass the core doesn't make again (the game's own MSAA
  resolve: a compute pass reading the MSAA rooms into a texture that isn't a room), the focus views take one of three
  paths (`[experiment] ace_multiview_msaa_focus`, 2 by default): **(b)** the game's resolve made again for them, when its
  shader is one by structure (a compute shader reading a Texture2DMS that stores one texture at its thread id plus a
  viewport offset from its constants, rebuilds a position from a depth read with one block of its constant buffer and
  projects it with a second, the previous frame's, its w checked, into a history read; its depth and history read at
  mip 0 only, since the core stands in one-mip textures for them): after each of its dispatches
  (one per eye) the core patches a copy of its constants on the GPU (the viewport at the focus view, both blocks taken
  to the focus view's NDC with this frame's and last frame's box, the history reset by the previous w when the box
  jumps over `focus_aa_jump_percent`, after a frame without it, a sample-count change or our textures made), copies
  sample 0 of the multisampled depth room's slice 1 into a depth of its own, and dispatches the game's pipeline over the
  focus view with its table pointing at the scene colour's slice 1, that depth, a history and an output of its own; the
  output becomes the next frame's history and the final pass reads it in place of the scene copy (the game's own filter
  and history, as the eyes have them). Its four bindings may sit in one table or in several (its SRVs and UAVs in
  tables of their own, or a table each): each table holding one is remade in the heap tail and set; a binding in a
  table with a bindless range or past 64 descriptors refuses it, named once with the root signature's parameters
  (`post: msaa: the game's resolve (cs H): <why>; its root signature's parameters: ...`), and the first run across
  several tables says which (`post: msaa: the game's resolve (cs H) binds its four bindings in N tables (parameters:
  ...)`). Any other UAV in those tables (ACE's 1x1 exposure texture) is a 1x1 texture of the core's for the focus
  dispatches, never the game's (`post: msaa: a UAV of the game's resolve besides its output (T, fmt F) written by our
  focus dispatches into a 1x1 texture of ours, never the game's`, once per format). Neither this nor a producer's depth
  fill runs inside a render pass or while a split barrier on a room it touches is begun and not ended; a room's slice-1
  state is booked as the core mirrors the game's per-subresource barriers onto it. **(a)** our box resolve of slice 1
  (the scene copy), when
  the resolve isn't one by structure or can't be made again this frame (the reason is logged: among them a typed
  `D32_FLOAT` depth room, which takes no `R32_FLOAT` view, and a room's state not known in the list nor exactly carried
  from the list closed last; a read-only depth's `DEPTH_READ` counts as a read state); **off** only with
  `=0`. Lines: `post: msaa: compute pipeline P (cs H, ...) is an MSAA resolve with history by structure (...)` /
  `... reads a multisampled texture but isn't a resolve the focus views can make again: <why>` (once per shader),
  `post: msaa: the focus views get (b) the game's resolve made again|(a) our box resolve|off: ...` (each change),
  `post: msaa: the game's resolve (cs H) not made again for the focus views: <why> ((a) our box resolve stands in)`,
  `post: msaa: focus view E history reset: <why> (box moved X,Y focus px; jump limit N%)`, `post: msaa: the game's
  resolve (cs H, N samples) made again for the focus views for the first time ...`, and the check line ends with the
  MSAA path (`check: focus vs eye at the box edge: ... MSAA: <path>)`). With `=0`: `post: focus views off: the game's
  MSAA resolve (cs H) feeds the final pass and ace_multiview_msaa_focus=0; ...`, `post: focus views on again: ...`.
  That resolve is named once per shader with every binding (`post: the game's MSAA resolve: pipeline P (cs H, ...),
  groups ..., reads room R (fmt F, N samples), writes T (WxH fmt F, not a room); its bindings: ...`). On (`=1`), every post
  pass is made again
  on slice 1 and the final pass reads that chain, as before. **The shown source** changes only after its condition has
  held 2 s (a frame between two final passes, or a phase that comes and goes, never flips it; no final pass for 2 s
  shows the periphery alone; the debug source is the debug mode's only): `post: focus image source: S (was T): its
  condition held N s (hold 2.0 s)` and each second `post: last second focus image source S; frames with the final
  pass drawn again ... N, without M; scene colour P (...)`. Assumes the post reads by pixel position or by
  the atlas's UV (a pass that reads its own eye's constants by x sees the left eye's in the right focus view when that
  view sits left of the eye split). `SQVFR_MV12_STAGE_PER_EYE`: each draw (or `ExecuteIndirect`) outside a stereo pass
  into room targets with one viewport over exactly one eye (transparents, OIT, particles, mirrors: drawn once per eye)
  is made a second time into that eye's focus view by a **per-eye twin** of its pipeline (VS rewritten `kPerEyeToPair`
  with the focus from the pass flag and slice 1; its PS's `SV_Position` mapped back to the eye's pixels from viewport 1),
  with two viewports (the eye, its focus view) and the eye's own constants (the core's ring holds four views a frame).
  A pipeline whose VS isn't a stereo one is kept (its stream and shaders, up to 256 MB) and its twin made on the core's
  threads (disk-cached) at the first draw it makes into one eye; until it lands those draws stay eye only
  (`SQVFR_MV12_PER_EYE_WAITING`). Never a draw that may write a UAV (written twice would be wrong: OIT lists, counters):
  its VS or PS declares one (PSV0), or, its shaders not saying, its root signature binds one (a root UAV set, a UAV
  range in a bound table, the heap indexed by the shaders): `... into the left eye: its shaders declare a UAV ...: eye
  only` (`SQVFR_MV12_PER_EYE_UAV_KEPT`). Lines: `d3d12 multiview: per eye: pipeline P <vs> <ps> into the left|right eye:
  <what it got>` (once per pipeline, eye and outcome), `pipeline P: per-eye twin T ready (...)` or `no per-eye twin:
  <why>`, and `per eye: last second ...` (`SQVFR_MV12_PER_EYE_DOUBLED`, `_PER_EYE_TWINS`). `SQVFR_MV12_STAGE_DLSS`
  (with POST): the game's upscaler can't read a second array slice, so a mod that knows the game's upscaler calls
  (ACE: its NGX evaluations) upscales the focus views itself: `focus_source(list, input, &src)` traces each input to
  the room texture whose slice 1 holds its focus views (the texture itself, one it was copied from, one a pass that
  made it read, else the only single-sample room texture of its format) and gives that slice's subresource, its state
  (`stateFrom` 1: the list's own barriers; 2: as the list closed last that moved it left it; 0: not known, never
  assume one), each focus view's rectangle and the density (the factor the eye's jitter and motion vectors take in the
  focus view); `focus_copy(list, &src, eye, ours, oursState)` (appended 2026-12-15) copies the focus view out into
  your texture at 0,0, moving slice 1 from its state and back (a depth-stencil room texture goes whole into a stage of
  the core's first: D3D12 copies those only whole; refused, 0 and a line, when the state isn't known); the mod
  upscales it and calls `focus_hand_back(list, gameOutput, eye, ours, state)`: ours goes into slice 1 of the game's
  output if it is a room texture; else the game's next pass that reads its output over that eye and is made again on
  slice 1 reads ours in its place (its own work, a composite or a sharpen, then applies to ours: `dlss: focus view E's
  upscaled image read in place of the game's output ...`, `SQVFR_MV12_HANDS_READ`), or, when none is, ours is copied
  after the game copies its output into a room texture or a pass reads it and writes one (within two frames; that
  pass's own work is then missing from the focus view). Keep `ours` alive until the list has run: retire a texture or
  upscaler you replace (a live resize) only frames later. `SqvfrD3D12MultiViewFrame.focusShift`
  (appended) shifts each focus view's geometry in the focus pass by sub-pixels (focus pixels, x right, y down): the
  mod's own jitter in place of the eye's. Lines: `d3d12 multiview: dlss: texture P's focus views are in room texture
  R (...)`, `dlss: texture P traced to room texture R (...)`, `dlss: focus view E's upscaled image put into ... /
  waits for ... / dropped`, `dlss: last second ...` (`SQVFR_MV12_FOCUS_SOURCES`, `_FOCUS_COPIES`, `_HAND_BACKS`,
  `_HANDS_READ`, `_HAND_BACKS_DROPPED`).
  Not yet: an upscaler below DLAA on the focus views, placed (heap) targets, multisampled final copies.
  **The focus views' temporal AA by the core** (`focus_aa`, appended to ABI 1 2026-12-17; on unless the player's
  `[experiment] focus_aa=0` since 2026-12-20; on, it also turns the upscaler inputs' tracing above on): a mod that knows where the game
  hands its own temporal AA or upscaler its inputs for an eye calls `focus_aa(&in)` with a `SqvfrFocusAaInputs`
  (sized; a field beyond `size` takes its default): `list`, `eye`, the game's `colour`, `depth` and `motion` textures
  for that eye, `gameOutput` (where the game's AA output for that eye goes), the eye's projection `jitter` this frame
  (eye render pixels; 0, 0 for none known), `motionScale` (the game's vectors times it are eye render pixels to where
  the texel was; 0 reads 1), `flags` (`SQVFR_FOCUS_AA_HDR`, `_DEPTH_INVERTED`, `_RESET` when the game dropped its own
  history this frame), and `frameMs`, `cameraNear`, `cameraFar`, `fovY` (0: defaults). The core traces the three inputs
  (as `focus_source`), copies the focus view out (as `focus_copy`), turns the vectors into focus pixels (x the
  density, plus the focus box's move since the last frame, into RG16F), runs AMD's FSR (FidelityFX upscaler at 1x,
  native AA; HDR with FSR's own exposure) on the game's device and `list`, and hands the result back (as
  `focus_hand_back`: 1 now, 2 pending, 0 not done and the game's own output stays). FSR's history resets on the first
  frame, a focus size or density change, the box moving more than `[experiment] focus_aa_jump_percent` (25) of the
  focus view in a frame, or `_RESET`. Like an NGX evaluation, it leaves its own descriptor heaps, compute root
  signature and pipeline on `list`: set yours again before your next draw or dispatch there. AMD's
  `amd_fidelityfx_loader_dx12.dll` and `amd_fidelityfx_upscaler_dx12.dll` (signed by AMD) beside Sim-QVFR or the game.
  Lines: `d3d12 multiview: focus aa: focus view E anti-aliased by FSR (...)` (once per context), `focus aa: focus view
  E history reset: <why> (box moved X,Y focus px ...)`, `focus aa: focus view E not anti-aliased: <why>`, `focus aa:
  off for the session: <why>`, `focus aa: last second ...` (`SQVFR_MV12_FOCUS_AA`, `_FOCUS_AA_RESETS`), and
  `fsr: D3D12-direct on the game's device ...`.
  **Without a call of yours** (`SqvfrD3D12MultiViewStart.focusAa`, appended 2026-12-17): set it to
  `SQVFR_FOCUS_AA_AUTO` plus your game's `_HDR` / `_DEPTH_INVERTED` and the core calls `focus_aa` itself where the
  game copies its upscaler's output for an eye back into a room texture, or, with no such copy, at the first draw after
  that list copied the eye's colour, depth and vector textures out of room textures (an upscaler is compute: the post
  after it draws); the inputs are those copies, by format, and the game's own state is put back after. With no room
  texture to hand back into, the result goes into slice 1 of the room texture the colour input came from (the scene
  colour, which the final pass reads with the post chain off). A mod that sees the game's upscaler call (an observer
  on its upscaler) calls `focus_aa_after_upscaler(&in)` (appended 2026-12-17) after that call returned: the core
  runs `focus_aa` before the next draw the game records on that list, never at a barrier, heap or root signature
  change, dispatch or copy (a wrapper such as Streamline records those for its state restore before its own call
  returns, and doesn't draw). A list that closes with no draw after the trigger: that eye is declined that frame
  (`focus aa: eye E declined this frame: armed (...) but its list closed with no draw after it ...`), nothing of
  ours runs. Each eye runs once per list. Nothing of the focus AA is recorded in the game's lists: each trigger
  queues the work. The final pass is drawn again in the game's list as without focus_aa (the focus image always
  exists) and also captured there (its pipeline, root signature and every root argument, heaps, input assembler,
  blend factor, stencil reference, view-instance mask, shading rate, draw). Right after the game's whole
  ExecuteCommandLists that holds the final pass's list, the core records and submits one list of its own on that
  queue: the queued focus AA, the hand-back into slice 1, the final pass drawn again over our texture and the focus
  image. Every state is the one the explicit barriers of the lists submitted on that queue left; a texture no list
  the core follows ever moved is in the state it was made in, when that isn't COMMON (seen made, no simultaneous
  access, no enhanced barrier naming it, no unfollowed list submitted since). Refused (the game list's redraw stands,
  the frame's focus AA dropped): a list the core didn't follow, another queue's last move, a simultaneous-access
  texture, COMMON (a copy may have promoted it to a write state no barrier shows), a state never known (the refusal
  line names the texture: pointer, root parameter and slot, size, format, debug name, the state it was made in), a
  room the focus AA needs whose end state isn't exact, a hand-back target the final pass doesn't read, a texture the final
  pass reads written again later in the submission (by a copy, resolve, clear, UAV clear or draw), a descriptor it
  reads rewritten after recording, a root UAV, a predicated draw, a shading-rate image, a capture frames old or of a
  list reset before it was submitted. A texture the game made read-only (no render target, depth, UAV or simultaneous
  access) with no barrier on it and no write to it in the submission, which the game's own pass reads there, is read
  as it is with no barrier of ours (COMMON promoted implicitly, or a read state; appended 2026-12-17: `focus aa:
  deferred: texture ... read as it is ...`, once per texture). The reads are checked first: a refused frame runs none
  of its focus AA. The focus AA takes its rooms as they are at the end of the
  submission (what the final pass drawn again reads); a room written after the trigger is named once (`focus aa:
  deferred: eye E's <role> room ... written after its trigger: N write(s) in the trigger's list after it, M into slice
  1 ...: <writers>; ...`), not refused. Work
  queued more than a frame before the final pass is dropped. On one queue the core's book update, the game's call and
  its own list are one step (two threads submitting wait in turn). The capture's pipeline, root signature, heaps and
  textures are held until our list's fence passed. Your upscaler is called with that list; `in->gameList` (appended
  2026-12-17) is the game's list the trigger was seen on, submitted before the call: work you recorded on that list
  (a copy of the game's exposure, say) has run by then; work on another list may not have. The per-second line adds
  `deferred lists N (focus views N, dropped N; final pass drawn again N, not N; X ms on the submitting thread, X of it the book and checks); state
  hooks N calls X ms; focus images AA'd / plain: left N / N, right N / N` (the graphics-state hooks only run with
  focus_aa's triggers), and once `focus aa: final pass root signature ...` names the final pass's root parameters.
  With the post chain off (the default) the final pass reads the core's copy of the scene colour's slice 1, so the
  deferred work is "ours in, ours out": colour from that copy, depth from the scene's own depth target and vectors from their room (the core's copies of their
  slice 1 made on the game's list at the end of the stereo pass that drew them, from the state that pass left; not the
  depth the game hands its upscaler, made by a pass kept single with the chain off), the
  result copied into the scene copy before the final pass is drawn again; nothing of the game's rooms is read or
  written there. The vectors' scale comes from the vectors pass's pixel shader, found by structure: k x (A.xy/A.w -
  B.xy/B.w) of two interpolated clip positions, the current one the vertex shader's plain projection (`focus aa:
  pipeline P writes motion vectors as k x (A - B) of NDC: ...`); a vectors room drawn by any other shader: not done
  (`deferred: the vectors' pipeline has no motion-vector encoding the core recognises`). Give the trigger the game's
  own jitter (`in.jitter`, eye render pixels as the game draws it; the core's measured one is its cross-check, logged
  every 600 frames) and the game's exposure texture (`in.exposure`, appended 2026-12-17): the core copies it into a 1x1
  of its own in the deferred list from the state the queue's book holds and hands it to your upscaler as
  `in->exposure` (appended 2026-12-17); null with `exposureWanted` 1 when that state isn't exact (`focus aa: deferred:
  the game's exposure not copied: ...`): decline rather than guess one. **Focus quality** (appended to ABI 1 2026-12-22):
  `SqvfrD3D12MultiViewFrame.renderScale` is the share of the focus size the game draws each way before your focus AA
  upscales it to the size asked (1 DLAA, 0.67 Quality, 0.58 Balanced, 0.5 Performance; clamped to 0.5..1; 0, and a mod
  built before it: 1, drawn at the size asked as before). Below 1 the focus views always go to focus textures (even
  where the drawn size fits slice 1), drawn at the share of the size asked (even, at least 16, rounded to nearest by the
  core: not NGX's own query); `SqvfrFocusUpscale.outWidth`/`outHeight` (appended the same day; a core before them:
  `width` x `height`) is the size your upscaler writes `output` at, larger than the inputs' `width` x `height` below
  DLAA. Upscaled views are counted in `SQVFR_MV12_FOCUS_UPSCALED` (58). `[experiment] ace_multiview_focus_upscale=0`
  (live) keeps DLAA whatever you ask. Lines: `focus upscale: on: drawn WxH -> WxH a view (P% asked, ...)`, `focus
  upscale: off: <why> (asked P%; drawn at the full WxH a view)` (the key off, focus textures off, the game's MSAA, the
  focus textures refused or not made yet), `focus upscale: keys ...` when a key changes. Below DLAA the core runs your
  upscaler only in its deferred list (the chain off, "ours in, ours out"): `output` is a texture of the core's at
  `outWidth` x `outHeight`, put into its output texture (`focus upscale: our output texture WxH fmt F made ...`) that
  the final pass drawn again there reads (`focus upscale: deferred: the final pass drawn again at WxH ...`). Only that
  redraw is shown below DLAA, and only with both eyes upscaled; otherwise the last image is held. The game's own list
  then doesn't draw the final pass again (`focus upscale: the game list's final pass not drawn again below DLAA`;
  counted in the per-second line); its capture for the redraw is still taken. The core goes below
  DLAA only once both eyes' focus AA has run for a second (a session starts at DLAA), and back to DLAA once an eye has
  not run for over a second and 30 frames (no trigger, e.g. the game's own FSR, or your upscaler declining an eye):
  `focus upscale: gate: below DLAA: ...` / `focus upscale: gate: DLAA: <why>`. Each drop and return makes your
  upscaler's features (both eyes) and the focus textures again, so after a drop the core waits 1, 4, 16 then 60 s
  before going below DLAA again (`gate: DLAA: backing off: ...`; a minute with focus AA running throughout starts it
  over), and goes below DLAA at most 4 times a minute and 16 a session (`gate: DLAA: capped this minute: ...` /
  `capped for this session: ...`; the menu says so). While the gate has dropped and the focus textures drawn below DLAA
  are still in use (until DLAA's are made), the image is held and the line says `focus upscale: off: <why> (... the set
  in use still drawn WxH -> WxH, the last image held ...)`. A share whose drawn size no DLSS mode takes (under 32 px a
  side) stays at DLAA (`focus upscale: off: too small to draw smaller ...`). Once a second while anything happens below
  DLAA: `focus upscale: last second N focus view(s) upscaled, N image(s) published from our deferred list; the game
  list's final pass N held, N not drawn again ...; images held: <count why, ...> ...; longest gap between published
  images N ms` (a why for each image not published: an eye not upscaled, the final pass not captured, its descriptors
  rewritten, the capture frames old, no list of ours or our ring busy, a read not exact, our list not reset or
  closed). Keep a feature you replaced for a while (the ACE mod keeps the newest per eye ~20 s): when the gate drops
  and returns, take it again instead of making one. Your upscaler keys its feature on all four
  sizes (`width`, `height`, `outWidth`, `outHeight`): DLAA at one output and a lower mode at a larger one can draw the
  same input size. Send the player's mode once their slider rests (the ACE mod waits 500 ms, the core's focus-texture
  settle time), and fall back to 1 when your feature for a mode can't be made (the core then draws the full size); say which mode in `SqvfrFocusDlssState.focusRefusedScale` (appended 2026-12-22; 0 none) from your focus-image table's `dlss_state`, and keep it refused until the player asks another mode (no timed retry): the headset menu's Focus views row says so. If your mod limits how often it makes upscaler features (each mode needs one per eye; making and releasing them many times a minute is what to avoid: keep the ones made for modes the player may go back to and take them again, and keep a budget a minute and a session), a mode the player asks that doesn't fit it waits, the mode in use still drawn: keep sending the old render scale and say which mode waits in `SqvfrFocusDlssState.focusWaitScale` and the limit in `focusWaitWhy` (1 this minute's, 2 this session's; appended 2026-12-22, 0 none); the row shows `(waits)` and a note in plain words, and you send the mode once there is room, never dropping it. The core shows the last image at most 3 of its lists while an eye isn't upscaled, then the current frame's own focus views at the output size until both eyes are upscaled 15 lists running (`focus upscale: an eye not upscaled 4 lists running` / `both eyes upscaled 15 lists running: focus AA's output published again`), and frames where your game draws no focus views (a pause, a loading screen) are no drop of focus AA (`focus upscale: gate: the game draws no focus views`). Say your game's own anti-aliasing in `SqvfrFocusDlssState.gameAa` (appended to ABI 1 2026-12-22; 0, and a mod built before it: not said): with `SQVFR_GAME_AA_MSAA` the Focus views row reads `MSAA (the game's)` and can't be changed, and with `SQVFR_GAME_AA_FSR` the held note says focus modes need the game's DLSS (and, while the core's focus AA doesn't run, that the focus views are drawn without anti-aliasing). Say FSR only from the game's own FSR calls, never from an FSR DLL being loaded (the core's own focus AA loads one). The core also looks for itself: on the D3D12 multi-view service, multisampled eye rooms give the MSAA row and note whatever your mod says, a mod built before `gameAa` too. Where the core draws the focus views smaller than asked (no focus textures: MSAA rooms, the key off, refused or not made yet) the Focus density row shows `(N% now)` and the note says so, with one headset notice per session for the MSAA case (`d3d12 multiview: focus cap: on: ...` / `off: ...`); a cap while the focus textures for a new size are still being made counts only once it has stood 5 s. The menu reads the rest from the core: `(DLAA now)` on the row and a note naming why (your mod hasn't sent the mode, the key off, focus textures off or refused, the game's MSAA, no focus AA, starting). Below DLAA the core draws the focus views with a jitter of its own (`[experiment] ace_multiview_focus_jitter`, live, on unless 0): the phases your upscaler wants for the share (18, 24, 32 at 67, 58, 50%), the game's predicted jitter taken out; the `jitter` you are told already holds it and `SqvfrFocusUpscale.shift` (appended to ABI 1 2026-12-22; 0, and a core before it: none) says how much of it is the core's, so a check of `jitter` against your game's own skips while it isn't 0. Nothing to do on your side. Lines: `focus upscale: jitter: ours, N phases ...`, `focus upscale: jitter: the game's kept: <why>` (the key 0, the game's jitter not predicted yet, or images drawn with two constant slots: past 8 the game's for the session), `focus upscale: an image drawn with two constant slots ...`. The focus views drawn below DLAA also sample their textures log2(drawn / asked) mip levels sharper (`ace_multiview_focus_mip`, live, on unless 0; the focus-flag and per-eye twins carry the bias, the eyes keep theirs): `focus upscale: texture detail: focus -1.00 mip level(s) ...`. Once your upscaler has done a focus view, FSR
  isn't used in its place for that eye (no switching); a frame the work didn't run in resets the history.
  Camera motion: a game whose vectors room holds object motion only (zero for static geometry) and makes the camera
  motion in a packing pass from depth is found by that pass's compute shader structure (where a texel is zero: a
  position rebuilt from depth with one 4-register block of its constant buffer, projected with two more, k x (current
  - previous) NDC written in the texel's convention; its pixel offset row tells the eyes' dispatches apart). Each
  frame the core takes the root CBV address of its two dispatches and, in its deferred list, fills our vectors copy
  where it is zero from our depth copy with those rows (each focus texel's eye position from the drawn box). Lines:
  `focus aa: pipeline P makes camera motion from depth (...)`, once `focus aa: camera motion from the game's packing
  pass P (rows i-j inverse, k-l current, m-n previous): N focus texels/frame filled`; a frame without its dispatches
  (or with a constant buffer that isn't a root CBV) gets no focus AA, and says why.
  Line, every second: `focus aa: last second trigger sites (seen / done): after the game's upscaler call N / N, the
  game's output copy into a room N / N, the first draw after its inputs' copies N / N; armed but no draw before the
  list closed N[; NO trigger site seen ...]`. With no trigger the tail says why: `no trigger site: the game's MSAA
  resolve made again for the focus views (N time(s)) is their anti-aliasing`, or `NO trigger site seen: the game's
  upscaler wasn't called (...) and the final-pass site waits for the mod's upscaler (N final pass(es), input a room|not
  a room ...)` (a mod with `SQVFR_FOCUS_AA_MOD_UPSCALER` whose game anti-aliases another way). `[experiment]
  mv12_aa_trace=1` (off by default) names, once per pipeline, each pass kept single that reads three or more textures
  and writes one of the eye's or the atlas's size, with every binding: `focus aa: trace: dispatch|draw <p> (vs/cs <hash>
  ps <hash>) GxGxG kept single (<why>); reads N: [t<r> space <s>: <p> WxH fmt F view fmt V, a room|copied from a
  room|made from a room by a pass|not a room[, the final pass's input]] ...; writes: [...]`. With it on, the compute
  shaders made are kept (64 MB at most) and a dispatch it names has its DXIL saved once beside the session log
  (`focus aa: trace shader: cs <hash> (<why>) N B saved to logs\mv12-aa-trace\cs_<hash>.dxil`, or `... not saved: its
  bytes weren't kept ...`), its root arguments said once (`focus aa: trace args: cs <hash> (pipeline <p>) root
  arguments at its dispatch #N: [p<i> table|constants|CBV|SRV|UAV ...]`) and its root CBVs' rows 0-3 copied on the GPU
  and said a few frames later (`focus aa: trace cb values: pipeline <p> (cs <hash>) ..., root CBV param <i> va <a>,
  rows 0-3: r0 = (...) ...`); the hash is the FNV-1a of the shader's bytes, as the trace line prints it.
  The jitter: the core finds, in each stereo vertex shader, the projection SV_Position is drawn with (and, where the
  shader has one, another output that shares every matrix but the last); once a frame its dispatch copies those rows
  out of the game's constant buffer (a root CBV, by GPU address) into a readback buffer of its own and reads them three
  frames later. The jitter comes from the drawn rows alone: the offset term of the x and y rows at the w row's largest
  column, over that w term. Each eye's static off-axis asymmetry is removed for x by the eye pair ((left + right) / 2:
  headsets' horizontal fields of view mirror), for y by the mean over the sequence's period (1-64 frames, found from
  the offsets repeating); a period of 1 (nothing changes) is no jitter. It is carried to the frame recorded by that
  period. A game whose eyes jitter differently, or a headset whose fields of view don't mirror, shows in the
  `focus aa: jitter from the drawn projections' offset terms ...` line (the per-eye running mean's x against the
  pair's). Nothing of the game's memory is mapped. No pair, a table-bound buffer, a difference of 0 or more than a pixel: jitter
  0 and a line. Lines: `focus aa: vertex shader H: projections found: ... / no projection pair: <why>` (once per
  shader), `focus aa: focus view E gets jitter 0: <why>`, `focus aa: the projections' constant buffer ... not read`;
  `[experiment] focus_aa_jitter_log=1` logs both projections' rows and the jitter derived for the first 300 frames.
  `SqvfrD3D12MultiViewStart.focusAaMotionScale` (appended 2026-12-17): the scale your game hands its own upscaler for
  its vectors (they times it are render pixels; 0 reads 1). The inputs are the latest colour, depth and vector copies
  of one size (the output's size first) for that eye, so other copies the list makes (a bloom level, a depth pyramid)
  are left out; a whole double-wide copy serves both eyes. Each eye's rows are traced from SV_InstanceID & 1 (a
  branch or a select), the view's too: a jump of the view (a camera cut) resets FSR's history. Nothing of ours is
  recorded inside a render pass or on a list that isn't a direct one. Lines: `focus aa: eye E not run: <why>`,
  `focus aa: the view jumped in frame F (eye E): a cut, history reset`, `focus aa: a stereo draw inside a render pass
  ...`. Only a mod that sets `SQVFR_FOCUS_AA_AUTO` (and the player's key) gets the extra hooks; with `focus_aa=1` the
  ACE mod installs no NGX hook of its own anywhere (its frame generation, which needs them, stays off).
  **Your own upscaler in place of FSR** (`set_focus_upscaler`, `SQVFR_FOCUS_AA_MOD_UPSCALER`, appended 2026-12-17):
  add the flag to `SqvfrD3D12MultiViewStart.focusAa` and, once `early` answered 1, call
  `set_focus_upscaler(fn, context)`. Inside `focus_aa`, after the core's copies, `fn` gets a `SqvfrFocusUpscale`: the
  list, the eye, the core's colour, depth and vectors (RG16F, focus pixels, towards the frame before, the box's move in:
  scale 1) in `NON_PIXEL_SHADER_RESOURCE`, the core's output in `UNORDERED_ACCESS` (leave it so), the size, the density
  and the eye's jitter x density (measured from the game's projections). Read the struct only up to `in->size` (a
  newer core's is longer; an older one's shorter: decline what you can't read). It runs under the core's own-calls
  scope (your D3D12 calls there pass the core's hooks as they are) and its lock (one at a time, any render thread):
  never call `set_focus_upscaler` from inside it (the lock is held), and keep it short. Return 1 when `output` holds
  your result; return 0 having recorded nothing, and FSR does that focus view until your upscaler has done it once
  (then no FSR in its place: switching pops). Once it has, that view's FSR context is let go (appended 2026-12-22: its
  video memory back; made again only if FSR is wanted there, say you remove your upscaler; lines `focus aa: focus view
  E: FSR context made (...): about N MB ...`, `... FSR context released (...)`, `focus aa: N FSR context(s) destroyed:
  ...`). The call goes through your mod's crash
  guard like every other callback. **Ordering:** anything your upscaler needs made first (an NGX feature) goes on a
  list of your own; the game's list given to you is submitted later, possibly on another queue, so use it only once
  your list has completed (your fence's completed value on the CPU), and decline until then. With the flag the core
  takes exact states only: a room texture's state only carried from a closed list, or a game output that isn't a
  room texture (a hand-back that would wait for a later list), and the focus view isn't done that frame.
  `list_state(list, resource, subresource, &state)` (appended 2026-12-17) answers the state the list's own barriers
  recorded so far left a resource in (0 when none named it: never a carried state; only while stage
  `SQVFR_MV12_STAGE_POST` runs): use it before you copy or transition a game resource the core didn't hand you. Lines:
  `focus aa: the mod's upscaler set ...`, `focus aa: focus view E done by the mod's upscaler for the first time ...`,
  `focus aa: focus view E: the mod's upscaler declined ...: FSR this frame`, `focus aa: last second, left: by the
  mod's upscaler N / by FSR M / not K; right: ...`, and `focus aa: focus view E not anti-aliased: a room texture's
  state only carried from a closed list (exact states only)`. A core before it doesn't reach `set_focus_upscaler` and
  drops the flag: FSR as before. ACE's mod: `[experiment] focus_aa_dlss=1` (with `focus_aa=1`) makes its DLSS this
  upscaler (`ace multiview: focus dlss: ...` lines). ACE's mod defaults both to 1 when its multi-view path can start,
  and drops those defaults (not a key the player set) when it then doesn't, so the replay runs as before
  (`ace multiview: defaults: ...`, `ace multiview: focus aa: its default ... dropped ...`).
  **Saying your upscaler waits** (`focus_upscale_wait(eye, why)`, appended to ABI 1 2026-12-22): a focus-texture set
  waits 30 frames and 1 s for its first hand-back, then is refused (the focus views back in slice 1 at their capped
  size until the size changes). If you decline while your own feature is knowingly on the way, call
  `focus_upscale_wait(eye, SQVFR_FOCUS_WAIT_*)` from your upscaler on each such call (`_SIZE_RESTS` a new size you let
  rest first, `_OLD_RELEASED` old features you release first, `_BUDGET` your own cap on creations, `_MAKING` its
  creation not completed yet): those frames don't count and the clock starts again after them, up to 10 s from the
  set's first use. Lines: `focus textures: set WxH handed back N ms after its first use; M ms of it allowed for the
  mod's waits (last: ...)` and `focus textures: set WxH refused: no hand-back ... (last: ...)`. A core before it has no
  entry (check the table's `size`): the 1 s rule as before. ACE's mod reports its waits.
  **Dispatch probes** (`set_dispatch_probes(probes, count, fn, context)`, appended to ABI 1 2026-12-29), a
  diagnostic: up to 16 `SqvfrDispatchProbe`s, each a compute shader (its hash) with what to read: `cbvRows` (1-4) of
  `b<cbvReg>` (a root CBV or root constants) before the dispatch, the first 16 bytes of the buffer behind `u<uavBefore>`
  before it, texel (0, 0) of the R32_FLOAT textures behind `uavAfter[0..1]` after it (`SQVFR_PROBE_NONE` for none).
  Shaders are known by their hash with `SQVFR_MV12_STAGE_POST` started (as for the `post:` lines); the finer mip's
  groups likewise need its threads, recorded then (else `k 0 (its threads aren't known)`).
  Once a second the next dispatch of each is read on the game's own list by compute shaders of the core (root views
  and a table in the heap's tail; UAV barriers only: no state of the game's changed, no wait); about 10 frames later
  `fn` gets that round's `SqvfrDispatchProbeShot`s (`shots[0].size` bytes apart: step by it, read each as far as its
  size): the rows as the game wrote them and as the eyes' dispatch read them
  (the live rules applied with the list's region and finer-mip k), the values, the groups as dispatched, and `got`
  (bits 1 rows, 2 before, 4 / 8 after) for what was read. Count 0 or `fn` null turns them off. Log: `d3d12 multiview:
  dispatch probes: N set ...`, `... probe I (cs H) refused: <why>`, `d3d12 multiview: dispatch probe: cs H: <what> not
  read: <why> (once a shader and reason)`. A core before it has no entry: no probe. ACE's mod uses it for its exposure
  line (`[experiment] ace_live_exposure_log`, live, 0 by default: `ace live exposure: ...` a second).
  **Frame generation takes live eyes** (`framegen_live_eyes()`, appended to ABI 1 2026-12-29): 1 when this session's
  frame generation takes a live eye size: hand the live size with each frame. You do nothing more for it than hand your
  eye inputs at your upscaler call as always (`focus_aa_after_upscaler`, with the game's own launch values): the core
  reads the region of the list that call is on (`list_eye_region`) and copies the region, its bases and a uv vector
  scale by the region's share, pixel vectors as they are; its jitter in the region's texels. Under the paced engine a mod
  hands launch values (the game's render size, bases and told vector scale, as the game gives them) and the core scales
  them: don't scale them yourself. Focus views: their rings follow the focus size the same way. So frame generation is no
  reason of yours to hold the eyes at the launch size (`set_eye_region`'s `hold`). 0: it holds them, as before (the
  core engine, or any frame generation but the paced D3D12 one, `framegen_engine_d3d12=paced`). It can change when a
  session starts; read it where you decide your hold. A core before it has no entry: hold the eyes for frame generation
  as before. What the player sees at a size change: a few frames shown twice (the inputs and the warp's maps of the new
  size are made on threads of their own, never in your upscaler call or the presenter's refresh), and the first frame
  at the new size is shown twice rather than moved. Lines: `d3d12 multiview: live eyes: frame generation takes live
  sizes (the paced D3D12 engine: ...)` / `... holds the eyes at the launch size again ...`; `d3d12 multiview: framegen:
  eye N's ring of WxH made on a thread of its own, in place (K size(s) alive)`; `... eye N's inputs now WxH (were WxH):
  this frame is shown twice, not moved ...`; video memory short: `... eye N's ring of WxH couldn't be made ...: its
  frames are shown twice until another size is asked (never a lower density)` and `framegen paced d3d12: the warp's
  maps of W x H couldn't be made (video memory short) ...`. ACE's mod reads it.
  **The size to come** (`focus_size_next(out)`, appended to ABI 1 2026-12-28): the size the core will draw each focus
  view at once the change in progress settles (a size or mode it was sent, focus textures still to be made): `out[0]` x
  `out[1]` drawn, `out[2]` x `out[3]` its output. It answers 1 while such a change is pending (the size before is still
  drawn meanwhile, with what your upscaler already has for it); 0 when the size drawn now is the one to come, so you
  need no rest of your own before making its feature; 2 when there is nothing to make now but the size isn't settled
  either (the focus textures refused or failed and tried again later, or video memory short: the process past 90% of its
  budget, or the old set being let go first), so keep your own rest then and make nothing ahead.
  `sqvfr::focus_size_next(table, out)` in mod.hpp reads it as far as the table's `size` (-1: a core without it). Your
  first call also tells the core you know about the size to come: from then on, this session, while a size that needs
  focus textures settles the core keeps drawing the size before when the box is unchanged (`[experiment]
  ace_multiview_focus_hold_size`, live, 1 by default; lines `focus textures: the mod reads the size to come ...` once,
  then `focus textures: settling: the focus views kept at the WxH drawn before ...`); with the box changed too, slice
  1's capped size meanwhile. A mod that never calls it gets slice 1's capped size meanwhile, as before (`focus textures:
  settling: hold size not in force: ...` once). A core before it has no entry: make a size's feature at its first call,
  as before. ACE's mod makes them ahead (`[experiment] ace_focus_dlss_premake`, live, 1 by default; with it off the mod
  doesn't ask, though a hold already in force stays for the session; line `... made ahead for the size the core draws
  next, on the shelf ...`).
  **Handing over the game's own FSR** (appended to ABI 1 2026-12-22): a game that runs AMD's FSR (ffx-api) at its
  native size can have the core's FSR anti-alias and upscale each focus view the same way as after its DLSS. The
  ffx-api hook is not an SDK service: your mod brings its own observer of the game's `ffxDispatch` (after AMD's
  function returned, every argument and result passed through untouched, Sim-QVFR's own FSR calls told apart and
  skipped), and hands each dispatch over through the public entry: for each upscale dispatch call `focus_aa_after_upscaler`
  on its command list with `colour`, `depth`, `motion` and `gameOutput` as the dispatch names them, `flags` with
  `SQVFR_FOCUS_AA_GAME_FSR` (that entry only: the direct `focus_aa` drops it; every other bit of `flags` is reserved:
  set 0), `motionScale` the `motionVectorScale` the game told FSR (FSR's convention is the core's:
  texel x scale = render pixels towards the frame before; a game that hands UV vectors tells the render size), and
  `jitter` in the core's convention (eye render pixels as the eye draws it, as an NGX evaluation is told): mind the
  sign and any share your game doesn't draw. ACE draws half of x and the sign it tells FSR, so its mod hands
  `x * 0.5, y`; the core's `focus aa: focus view E
  jitter: told ... measured ...` line (every 600th) checks it against the drawn projections. Tell which eye a game
  context serves from evidence (its textures' debug names in ACE, `_view0` / `_view1`), never from the order the
  contexts were made; one you can't tell is not handed, and two live contexts claiming one eye hand neither (decide
  again when one is destroyed: a game may make its new context before it destroys the old one). Hand nothing while the game's FSR renders below its output
  (its `maxRenderSize` below `maxUpscaleSize`, or `renderSize` below the output): the focus views have no render-size
  targets there; say so to the player. With the flag the core asks AMD's runtime what the context will take
  (`FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE_V2`, about 68 bytes an output pixel when it gives no answer),
  books it with the memory guard (made past it all the same: `SQVFR_MV12_FOCUS_FSR_PAST_GUARD` counts those, for your
  notice) and releases the booking with the context. When the game's upscaler changes in a session (its DLSS to its
  FSR or back), call `focus_aa_restart()` (appended 2026-12-22) once: both focus views' histories reset and the
  rule that FSR never takes over a view once your upscaler worked there starts over (your upscaler stays set and is
  still asked first: decline it while the game's FSR runs). A core before it: check the table's `size` (no restart:
  FSR stays off after your upscaler worked). Your own NGX budget isn't needed for focus sizes or modes while FSR does
  the work. The menu: `SqvfrFocusDlssState::gameAa` `SQVFR_GAME_AA_FSR_NATIVE` (the Focus views notes and row say FSR
  and Native AA) or `SQVFR_GAME_AA_FSR_BELOW` (the note asks for Native AA). Lines: `d3d12 multiview: focus aa: focus
  view E: FSR context WxH -> OxP: AMD's memory query says N MB, booked with the memory guard (...)`, `focus aa: focus
  view E's trigger is the game's own FSR dispatch: its vectors x X,Y ...`, `focus aa: the mod says the game's upscaler
  changed: ...`. ACE's mod: `[experiment] ace_focus_fsr` (on by default, `0` turns it off with its FSR hooks;
  ACE's FSR jitter handed as told, which equals the jitter the core measures from the drawn projections;
  `ace_focus_fsr_jitter_flip=1` negates it, the sign before), lines `ace focus fsr: ...`. Your game's sign: compare `told` and `measured` in the core's `focus aa: focus
  view E jitter: told X,Y eye px, measured X,Y` line; they must agree.
  The same hand-over gives frame generation its eyes' inputs on this path (start `framegen` 1, see "Frame
  generation's inputs from the service"): the core copies the dispatch's depth and vectors at that call and, for an arm
  with `SQVFR_FOCUS_AA_GAME_FSR`, makes the vectors render pixels by the told `motionScale` (a compute pass on the
  game's list right after its FSR dispatch returned, into an RG16F texture of its own; the list's descriptor heaps,
  compute root signature, arguments and pipeline put back as the game's calls left them, and of its tables only those
  set under the heaps bound then: a table set under earlier heaps is stale and stays unset); every other arm stays the
  plain copy. Its objects are made at the session, for that session's device. Set `frameMs` to the dispatch's `frameTimeDelta`: between 2 and 100 ms it is handed as the eyes'
  `SqvfrFramegenView::frameTimeMs`, else 0 (the core's median). Hand nothing else for frame generation; an FSR
  dispatch with no reactive mask gives the eyes none. Lines: `d3d12 multiview: framegen: eye E's vectors made render px
  by the game's FSR told scale X,Y (...)` (once per eye), `framegen: eye E's inputs not copied this frame: its vectors
  (the game's FSR, told scale X,Y) not made render px: <why>` (the list's heaps, pipeline or compute root signature not
  known: they couldn't be put back; or the pass not made at the session: `framegen: the eyes' scale pass NOT made at
  the session (<why>)`), `framegen: the scale pass's descriptor pair N written again M frame(s) after its last use ...`
  (once: more passes a frame than one an eye). ACE's mod: with frame generation on its FSR is still handed (`ace
  framegen: multi-view: the core supplies frame generation's inputs (... ACE's FSR vectors and depth copied at its
  dispatch at Native AA ...)`); with `focus_aa_dlss=0` on a PC with an NVIDIA adapter the start stays as before (the
  replay by default), and ACE's FSR hand-over alone gives the eyes' inputs only on a PC with none (`ace framegen: no
  NVIDIA adapter among this PC's (DXGI): ...`). Its notice `Frame generation: no frames now` shows, once, when neither
  ACE's DLSS evaluates nor its FSR is handed at Native AA, or when no eye inputs reach the core (the core's
  `framegen_caps`), whatever ACE runs: `ace framegen: notice: no frame generation inputs for 6 s while the multi-view
  draws: <why>`.
  **Focus screen masks** (`SqvfrD3D12MultiViewStart.screenMasks`, appended to ABI 1 2026-12-17; on when the mod
  sets 1, unless the player's `[experiment] focus_screen_masks=0` (on by default since 2026-12-20); needs stages POST and PER_EYE). Many deferred renderers
  light their materials with screen-space masks (shadows, ambient occlusion) read at `SV_Position / k` through a
  bindless index in a constant buffer; a focus twin then reads the eye's mask at the eye position, so shadows in the
  focus area come out at eye resolution, magnified, and differ per eye. With it the core, by structure only (no
  offsets, no game constants):
  - finds a mask's **producer**: a per-eye full-screen pass that reads depth at `TEXCOORD x k + c` (the eye-atlas UV)
    and rebuilds a position with a 4x4 block of one constant buffer applied to `(2 tc - 1, +-(2 tc - 1), depth, 1)`.
    Stage 2 makes it again into each eye's focus view (its TEXCOORD stays the eye UV of each focus pixel; its eye-atlas
    reads go to the focus view's own UV in slice 1, their tables remade with slice-1 views). A producer that reads a
    room texture at any other coordinate is kept eye only (`per eye: ... a mask producer reading a room texture at a
    coordinate other than the eye-atlas UV`). An input it reads at the eye-atlas UV that isn't a room texture (a
    texture of the eye's size only, such as normals) keeps its eye-atlas UV, per binding: read at the eye's resolution
    (`screen masks: pipeline P, a mask producer's read at the eye-atlas UV of tN spaceS isn't a room texture we
    remake: read at the eye's resolution (its coordinate unmapped)`); only its room inputs (the depth) come from slice 1.
  - a mask drawn at its **own scale** of the atlas (a half-resolution one, which is never a room): a producer drawing
    one eye of a target that isn't a room, at any scale of the atlas (the factor read from the target's size and the
    viewport, never assumed), is made again too, into a texture of the core's (the atlas's size, two slices, the focus
    views in slice 1 at full focus density), only once a read index has named that target (a mask in use; other
    passes of the same shape are left alone). The tables name that texture in place of the game's mask; the readers'
    coordinate (`SV_Position / k`, a UV over the atlas) needs no change. A producer that reads `SV_Position` is drawn
    again only at the atlas's own scale.
  - rewrites each focus twin's **mask read**: in a focus view, where its slot is resolved, it reads a table the core
    appends to every root signature (8 SRVs at t0 space998, pixel stage; root signatures without room for it keep
    the eye masks) at the unmapped `SV_Position / k`; elsewhere the game's read, untouched (a branch: the eyes pay
    nothing). The slot is a pure function of where the index is (`register x 4 + component + the buffer's
    register`, mod 8: two buffers' same register get slots of their own; changed 2026-12-19, cached twins with the
    old slots are rewritten). Our tables take 8 x 8 slots of a heap's tail only past the 448 the post stage
    keeps (`screen masks: heap of N descriptors, a tail of T: ...` says which).
  - **resolves** each index: its value copied on the GPU at a draw that reads it (a root CBV; never a Map of the game's
    memory), read back 3 frames later, the heap slot it indexes looked up in the views recorded. A slot is resolved
    only when the index names a room texture the producer twin wrote in the last two frames (or a mask whose focus
    views it drew into the core's texture), the same one two reads in a row; otherwise that mask stays the eye's.
    A **depth derivative** resolves too (2026-12-19): a single-sample 32-bit float room made from the scene depth by
    one or two passes kept single (the pass graph), its own slice 1 not drawn, while focus AA's depth copy (the depth
    room's slice 1, copied where the stereo pass that drew it ends) was made in the last two frames: its slot names
    that copy, so a screen-space read of it at the pixel (a particles' depth fade: ACE's spray) fades against the focus
    view's own depth, not the eye's at focus coordinates (`screen masks: texture T (WxH fmt F, N mips) is made from the
    scene depth D by N pass(es) kept single, ...: a slot naming it reads our copy of the depth's slice 1 C ...`, and
    the slot's `... names a texture made from the scene depth by a pass kept single ...: the focus views read our copy
    of the depth's slice 1` decision). It needs focus AA's depth copy: the core's focus AA on its auto triggers
    (`[experiment] focus_aa=1` with the mod's `kFocusAaAuto`); not with MSAA (the copy is single-sample only). A
    texture an index names that isn't taken says why once per reason (`screen masks: texture T (...) an index names
    isn't taken as a depth derivative: <why> ...`). One
    register may name different textures at different pipelines' draws (the mask at the materials', the hi-Z at
    another's): each value is followed on its own, the slot resolves for the one the producer drew, and the other
    values' draws keep the game's texture. A register is copied once per buffer it is read from in a frame (up to
    4), so the pipeline that draws first never hides another's value. A producer's redraw refused suspends the masks
    only when its target is one a resolved slot names. Each read also compares its own index with the value its slot was
    resolved for, so a second pass reading the same register with another index (a mirror, another view) keeps its
    own mask, per draw; a draw in another heap than the one the value was looked up in reads none; a game write over
    the descriptor a resolved index names (a texture made again at that index) turns the masks off at once until it
    is read back again; every texture our tables name is held (a reference) until no table can name it.
  Log lines to search for: `screen masks: ON` / `OFF` (at start), `screen masks: root signature ...` (the table
  appended or not), `screen masks: heap of N descriptors: ...` (the tables in the tail), `screen masks: pipeline P's
  stereo|per-eye twin reads the index at cb spaceS bR register N.c -> slot K` and `... is a mask producer: its reads
  at eye-atlas UV mapped (...)`, `screen masks: pipeline P, a mask producer, made again into the left|right eye's
  focus view`, `screen masks: the game's mask M ... isn't a room (...): our texture T ... made for it` and
  `screen masks: pipeline P, a mask producer drawing the game's mask M ... made again into the left|right eye's focus
  view in our texture T` (or `..., not made again into its focus view: <why>`), `screen masks: the index at ... also
  reads V at other draws (...): those draws keep the game's texture`, one `screen masks: the index at ... (slot K) <decision>` line each time an index's decision changes
  (resolved, not read back yet, not a room texture, not written by the producer, another texture than before, ...),
  `screen masks: the descriptor slot K's index names was written again by the game: ...`, `screen masks:
  pipeline P's per-eye twin: a mask producer kept eye only (<why>)` (its reads can't all go to slice 1: a binding also
  read elsewhere, with a texel offset or by Load, or a bindless read at the eye-atlas UV; it is then doubled as before),
  and `screen masks: per second: producer draws N (eye only N), index copies N, reads back N, table descriptors
  written N, our CPU T ms; slots resolved R of K known; MSAA depth fills N (refused N)`. Under MSAA a producer's room
  read made from the multisampled depth (the pass graph, two passes up at most) by a pass kept single (a single-sample
  32-bit float depth of its size, as ACE's deferred shadows read) has no focus depth in its slice 1: before the
  producer's focus draw the core fills that slice (mip 0, over both focus views) with sample 0 of the multisampled
  depth's slice 1 (its compute, exact states only); one it can't fill refuses the producer, so its readers read the eye
  masks, never a slice 1 that was never written. Each pipeline, room and verdict once: `screen masks: pipeline P, a
  mask producer's read of room R (WxH fmt F, N sample(s), N mips) at tN spaceS: <verdict>[ -> filled (sample 0, our
  compute)| -> NOT filled, the producer refused: <why>| -> the producer refused] (the multisampled depth D, N
  sample(s), N pass(es) up)`; the texture it fills from, once per size: `screen masks: our depth texture for a producer
  under MSAA made (WxH, R32_FLOAT)`. A mask made by a **compute** pass (an ambient-occlusion
  pass: a sample at a UV made from the thread id, a position rebuilt from its depth by a 4x4 block, a store at the
  thread's pixel) is recognised by structure and named, not made again: its mask stays the eye's (`screen masks:
  compute pipeline P (cs H, X x Y x Z threads) makes a screen-space mask from depth (... registers R ...): no compute
  producer is made again for the focus views, its mask stays the eye's`, once per shader; the registers its UV is
  made with say whether a dispatch offset moves it per eye). While the masks are on, diagnostics name what such a
  producer does, for focus-resolution compute producers to come: `screen masks: ao dispatch: producer pipeline P (cs
  H, X x Y x Z threads), groups ... dispatch #N of a direct|compute list ...: <bindings>` at its dispatches in its first
  8 frames and again when its UAVs change, `ao dispatch: K after producer P: ...` for the 4 compute dispatches after it
  on its list (a blur), each binding with its resource, size, slices, mips, format and whether it is a room (and the
  depth room last bound as a depth target); `screen masks: ao cb values: ...` its constant-buffer rows (its UV's, and
  8, 12, 13 as far as it reads) and a bindless read's index and texture, copied on the GPU, never a Map; `screen
  masks: ao dispatches per frame: ...` when they change (2: one per eye, 1: one over both eyes); and `screen masks:
  mask texture changed: ...` when the texture behind a material's mask index changes (resource, size or room).
  A slot that was resolved and stops being so says why once per slot and reason (`screen masks: slot K (texture T) no
  longer resolved at frame F (the index <decision>); our producer twin last drew it at frame G`). `[experiment]
  ace_multiview_mask_writers=1` (a diagnostic, off by default) names whatever else writes a resolved slot's texture
  (a draw into it, a dispatch's UAV, a copy, a resolve or a clear), once per texture and writer, 48 lines at most:
  `screen masks: writer: slot K's texture T (WxH fmt F) written in frame N by <how>: pipeline P (cs|vs/ps hashes) in
  a direct|compute or copy list L (not its producer)`.
  In a focus culling split list, a twin reading masks with no slot of ours to read at its draw (no slot resolved,
  masks suspended, a heap without the core's table, another heap) draws its focus views with the focus constants and
  no slot resolved: they read the eye masks, and the draw is no blocker (`focus cull: a split draw whose twin reads
  masks, with no mask slot of ours to read here (<why>): ...`, twice per why). Only a draw with no shader-visible heap
  set at all is left to the eyes.
  ACE's mod sets it from `[experiment] focus_screen_masks` (1 unless 0).
  **Lower periphery texture detail** (`SqvfrD3D12MultiViewStart.peripheryMip`, appended to ABI 1 2026-12-18; 0 and
  a mod built before it: none). The mod sets 1 and the core does the rest: every stereo twin's pixel shader adds a
  per-view mip bias to its implicit-LOD samples (Sample becomes SampleBias, a SampleBias adds it to its own bias, a
  SampleGrad's gradients are scaled by 2^bias), read from the core's constants (row 6.y the eyes', 6.z the focus
  views'), so the eyes sample coarser mips while the focus views keep the game's. SampleLevel (depth pyramids, LUTs,
  chosen mips), comparisons (shadow maps), loads and gathers are never touched, and only stereo scene draws have
  twins (no UI, no post pass); a render target read as a texture has one mip, so a bias leaves it as it is. With
  focus culling's split lists the eyes are drawn by the focus-flag twin too (flag 0), every stereo draw of a list
  alike. Per-eye draws (stage PER_EYE) keep the game's pipeline for the eyes, unbiased. The amount is the player's
  (`[quad] periphery_detail_lower`, `periphery_detail_mips` in hundredths of a mip level; live, through the
  constants: no pipeline is made again); the core's `[experiment] ace_multiview_periphery_mip=0` takes it out. A
  pixel shader the bias can't be added to is made without it (its eyes at the game's detail). Log lines to search
  for: `d3d12 multiview: periphery texture detail: ON|off` (at start), `... pipeline P's doubled|focus-flag twin's
  pixel shader carries the per-view mip bias (N sample(s) biased)` and `... twin made WITHOUT the mip bias (<why>)`,
  and `d3d12 multiview: periphery texture detail: eyes +L mip level(s), focus views +0 ...; twins so far N with the
  bias (S samples), M without` at each change. ACE's mod sets it.
  **Quarter-width stereo pairs** (`SqvfrD3D12MultiViewStart.widenQuarterStereo`, appended to ABI 1 2026-12-19; 0 and
  every mod built before it: a pair is taken as it is). 1: a pass that sets two side-by-side viewports each a quarter
  of its target's width (a room, or since 2026-12-20 a target that isn't one: rooms off or refused, as the replay;
  a game's own half-resolution stereo pair in a full-width target, such as ACE's per-pixel flags, which its
  transparency composite reads at the pixel to keep spray off the car) has them and its scissors
  widened to the target's halves before the core binds its four views, also when the viewports are set before the
  target. The player's dev key `[experiment] ace_multiview_flags_width=0` (live) takes it out. Lines: `d3d12
  multiview: flags: a stereo pair a quarter of its target wide (WxH each in a N-wide room R) widened to the target's
  halves ...` (once per room), `flags: a stereo pair a quarter of its target wide (WxH each in a N-wide target T that
  isn't a room: rooms off or refused) widened to the target's halves as the replay does ...` (once per target),
  `flags: pipeline P (vs H ps H) reads the flags room R (a stereo|one-viewport|other
  draw, N viewport(s))` (once per pipeline, 48 at most: which draws read those rooms), `rain switches: ...` at each
  change of the dev keys. A widened pass's stereo draws are split (`[experiment] ace_multiview_flags_eyes_game`, live,
  1 by default; 0 doubled by the twin as before): the eyes drawn by the game's own pipeline, the focus views by the
  pipeline's focus-flag twin (made for every stereo pipeline while it is on), as focus culling's split (`flags: a
  widened flags pass's stereo draws split ...`, once; `flags eyes: ...` at each change; each second with one drawn:
  `flags: last second N widened flags draws split (...; N split calls made), M not split (<count> <why>, ...); N rect
  clears made whole; N flags room(s)`). The flags rooms follow the game's re-created ones (a released room is
  forgotten: `flags: room R released: no longer a flags room (N left)`), and a pass ends when another target is bound. A rect clear of a widened
  flags target is made whole too, so the halves never keep an older frame's flags (`flags: the game clears its flags
  room R with N rect(s) ...: cleared whole as well`, once). ACE's mod sets it.
  The core's dev keys for a widened flags pass (live, 0 by default, no ABI field): `[experiment]
  ace_multiview_flags_whole_clear=1` clears each flags room and its depth room whole (both slices, the game's own
  clear values where seen, else 0) at the first draw of the frame's first widened flags pass, and makes a DSV or UAV
  rect clear of a flags room whole (`flags: whole clear ...`, `flags: the game clears its flags depth room R with N
  rect(s) ...`, `... as a UAV ...`); `ace_multiview_flags_two_viewports=1` keeps the game's two viewports for the
  pass's eyes and binds the four only around its focus draws (`flags: a widened flags pass keeps two viewports ...`).
  **Frame generation's inputs from the service** (`SqvfrD3D12MultiViewStart.framegen`, appended to ABI 1 2026-12-20;
  0 and every mod built before it: none). 1: the core supplies Sim-QVFR's frame generation with each view's vectors,
  depth and reactive mask on this path, so a mod hands nothing of its own. It needs stage POST and `focusAa`
  `SQVFR_FOCUS_AA_AUTO`, with your observer calling `focus_aa_after_upscaler` (else `d3d12 multiview: framegen:
  inputs provider OFF: the mod asked for it, but ...`). What the mod hands, in that call's `SqvfrFocusAaInputs`
  (appended 2026-12-20 after `exposure`): `motion` (the upscaler's own vector input, the camera's motion and the
  objects' packed together, never a velocity texture of the objects alone), `depth`, `reactive` (the upscaler's "bias
  current colour" mask, or null) with `reactiveBits` (how frame generation reads its bits), and `inputBase[3][2]`, each
  input's eye region base as the upscaler's subrect (`[0]` depth, `[1]` motion, `[2]` reactive; a struct cut before
  it: x = eye x the eye's width in a texture holding both eyes, else 0), and `inputSize[2]`, the region's width and
  height (the upscaler's render subrect, below the eye's size in an upscaling mode; 0 or a struct cut before it: the
  eye's). What the core does: right after that call, on the game's list, it copies each input's eye region out of
  slice 0 into a ring of 3 textures of its own per view (resting in `NON_PIXEL_SHADER_RESOURCE`), from the state that
  list's own barriers left it in, never another (not exact: nothing copied, that frame not fresh); a depth-stencil
  depth (D32 or D16) is copied whole into a stage first. The rings are optional memory: the core's memory guard
  refuses them past its share and lets them go when it sheds (`framegen: the memory guard sheds: frame generation's
  rings let go ...`, `... restored ...`); frame generation then repeats the real frame. No eye copied within 90
  frames: no focus view is copied either (`framegen: focus view E's copy skipped: eye N not copied within 90 frames
  ...`). The reactive
  mask is copied there and then (a game may clear its flags at the frame's end). An arm with `SQVFR_FOCUS_AA_GAME_FSR`
  (the game's own FSR, its told vector scale) has its vectors made render pixels into an RG16F ring texture instead of
  copied ("Handing over the game's own FSR"); a start whose `focusAaMotionScale` isn't 1,1 still hands the eyes'
  vectors as the game gives them (said once: `framegen: the start's focusAaMotionScale X,Y isn't 1,1 ...`). The
  focus views' (views 2-3): focus_aa's
  own vectors (RG16F, focus pixels, towards the frame before with the box's move in: they end in the previous box) and
  depth, copied in its deferred list right after it ran; a frame whose focus history was reset (a box jump, a size
  change) is never fresh. Each view is handed over by the table's `framegen_view(view, &v)` (appended after
  `focus_aa_after_upscaler`): `api` 1, the core's textures, `width` x `height` the eye's render size or the focus
  view's as drawn (below DLAA smaller than the focus image, which is at the output's size: lay the vectors over the
  view by its tangents or UV, never by the image's pixels; their values and `jitter` are in the drawn size's pixels),
  `fresh` 1 only for the copy of the frame the focus image handed to the compositor was drawn in, and only
  once; `jitter` the content's shift (where the unjittered point is drawn) in the view's texels, from each eye's drawn
  projection offsets (x by the eye pair, y less that eye's own mean: an eye whose y jitter runs the other way keeps
  it), times the density for a focus view; `depthTerms` from the drawn projection's z and w rows (`depth = t0 + t1 /
  distance`; not known: no depth handed, never an assumed near plane); `headRemoved` 0. `framegen_caps(&c)` says what
  it can answer now (vectors once both eyes were copied within 90 frames, depth once both eyes' terms are known,
  focusVectors once the focus views' were). Answer your own `framegen_caps` / `framegen_view` with these (ACE's mod
  does), or leave yours reporting no vectors: the core then answers from the service itself (`mod api: frame
  generation: the mod's own caps report no vectors: the D3D12 multi-view service's inputs answer ...`, once). Your own
  answer always wins. Frame generation's D3D11On12 device works inside the core's own scope: none of its D3D12 objects
  or submissions pass the service's hooks. Lines: `d3d12 multiview: framegen: inputs provider ON|OFF ...` (at start),
  `framegen: view V (eye|focus view E) first hand-over: <source> WxH (<each input's format and base>); <reactive
  mask or why none>; states NON_PIXEL_SHADER_RESOURCE; jitter: drawn - plain projection X,Y eye px, the drawn offsets'
  content shift X,Y eye px x density -> X,Y texels; depth handed|NOT handed = t0 + t1 / distance (residual R);
  reactiveBits 0xB; head motion left in; fresh|NOT fresh (<why>; entry frame F, image frame G)` (once per view),
  `framegen: eye E depth terms from the drawn projection's z and w rows: depth = ... (residual R)` or `... NOT known:
  <why>` (at each change), `framegen: eye E's inputs not copied this frame: <why>` (12 at most) and each second
  `framegen: last second: handed N eyes (F fresh) / M focus views (F fresh); not fresh: <count> <why>, ...; copied N
  eyes, M focus views; refused N by state (not exact), M otherwise (last: <why>); own scope: N scopes, passed through
  N submissions, N root signatures, N lists, N heaps`. ACE's mod sets it when the player has frame generation on.
  `ace_multiview_ghost_probe=1` (a diagnostic) names each flags room's clears and copies once a second (`ghost probe:
  clears: flags room R (...): last second <kind> xN <rects> in list L (...), <order>; ...`), counts our writes to
  slice 0 of any room each second (`ghost probe: our writes to slice 0 of a room, last second: N -> PASS (none)`, or
  `-> CHECK` naming the site and room; the flags clear keys' writes counted apart, on purpose), and, every 60 frames,
  copies a window of 4 frames on the GPU (exact states only, the left eye's central half into readback buffers read 8
  frames later on a thread of its own): the flags at their last draw and at their reader, the scene depth where each
  pass that writes it ends and again at the reader (a multisampled one by sample 0, our compute), the depth fade, the
  AA's depth (the MSAA resolve's t2, the upscaler's depth input, or a copy of a depth room: `ghost probe: the AA's
  depth: <route>: ...`), and at the packing pass ACE's eye velocity and the pass's projection rows. Each copy takes
  ACE's frame by GPU order: a flags room's whole clear (once an ACE frame) is the marker, numbered as its list is
  submitted (`ghost probe: frame marker: ...`); only copies of one ACE frame are paired (`ghost probe: window W (...):
  flags at their reader against their last draw (...): P pair(s) of one ACE frame (dropped D: ...), differ N, matching
  the frame before's and not this one M, unchanged while the truth changed U a pair (...); by our frame counter K of J
  pair(s) would mix ACE frames`; `... against the scene depth of the same ACE frame: fade depth ...; scene depth at the
  flags' reader ...; AA depth (<route>) ...`; `... velocity: ... disagreeing with the camera motion rebuilt from the
  scene depth and the packing rows by more than 1 eye px D, their mean offset ...`). Each temporal pass's history and
  inputs are named once (`ghost probe: temporal pass <the MSAA resolve | the upscaler>: <binding> <texture> a room
  (...), our writes to its slice 0 so far N | not a room; ...`). `ace_multiview_ghost_bisect=1` changes one switch at a
  time from the first flags pass, 20 s a phase, 10 phases (all on, flags widening off, whole clear on, two viewports
  on, depth-fade substitution off, per-eye focus redraws off, composite redraw off, focus views off entirely (each list
  latches the GPU profile's P2: the eyes alone, the rooms still made), the rooms' slice-1 copies, resolves, clears and
  fills off, focus AA off (the GPU profile's P1)) and logs each phase with the probe's sums (`ghost bisect: phase P<n>
  begins (...) at T s; the last phase ...: windows K: flags P pair(s) ...: N / M / U a pair; fade depth M / U ...;
  scene depth at the reader ...; AA depth ...; velocity ...`).
  **The scene colour's composite** (no ABI field: `[experiment] ace_multiview_oit_composite`, live, 1 by default; 0 the
  rule before it). With the chain off, a full-screen draw into the stereo-drawn scene colour whose every room read was
  a target (any render target or the depth, not only the first: ACE's per-eye transparents write accumulation and
  reveal at once) of a pass that drew focus views this frame or last (not the scene colour itself) and that reads
  nothing in the eye layout
  (a transparency composite: the transparents' rooms and the flags) is made again on slice 1, and the scene copy is
  taken again after it, so the focus views get what it adds (spray, glass). Line: `post: the scene colour's composite:
  pipeline P (vs H ps H) reads N room(s) the stereo passes drew this frame or last and writes the scene colour R: made
  again on slice 1 ...` (once per pipeline). One that writes the scene colour or reads a flags room and isn't taken
  says why, once per pipeline and reason: `post: not the scene colour's composite: pipeline P (vs H ps H), <why>; it
  writes|doesn't write the scene colour R[, reads a flags room]; room reads (N, M with focus passes drawn this frame
  or last): R fmt F drawn|NOT drawn, ...; atlas-size reads outside the rooms N (...) (the memory guard: N room(s) left
  out so far): kept single, its focus views without it`. A mask producer whose shaders were diverted once and a later pipeline of
  them isn't says why (`screen masks: pipeline P (vs H ps H), a mask producer's shaders, not drawn by its per-eye
  twin: <why> (viewports N, the first X,Y WxH; eye WxH)`, once per pipeline and reason).
  **GPU profile** (a core diagnostic, no ABI field: `[experiment] mv12_gpu_profile=1`, off by default). GPU timestamps
  around each piece of the service's work (the deferred list: its prep (camera motion, the exposure copy, the read
  barriers), its upscale and in it the copy in, vectors, evaluate and hand back, the tail and final redraws and the
  publish copy; in the game's lists the final redraw, post passes, per-eye redraws, mask producers (a room's: eye and
  focus in one draw) and plain mask producers (focus only), ExecuteIndirect argument copies, slice copies and
  resolves, the scene copies and the focus AA copies) and around each game direct list, read a few frames late with no
  wait:
  `gpu profile: <phase>, F fps, ...: ms a frame: GPU busy B (game lists G + deferred list D; ...); ...` once a
  second. Then an A/B cycle (`mv12_gpu_profile_start_s`, 60 s after the focus views are on;
  `mv12_gpu_profile_phase_s`, 20; `mv12_gpu_profile_cycles`, 2): P0 as configured, P1 no focus AA, P2 no focus views
  (the eyes alone), P3 no post or final redraw, each latched by a list at its reset, logged as `gpu profile: phase
  <P> begins ...; <the last phase> measured ...` and closed by `gpu profile: summary over N cycle(s): ...` (the parts
  as differences of the phases). The focus image goes away in P2 and P3. `mv12_gpu_profile_split_phases=1` (off by
  default) adds P4 (as P3, stereo ExecuteIndirects for the eyes only) and P5 (as P3, stereo direct draws for the eyes
  only): the doubling's share of each; they mix the game's pipelines and the twins for the eyes in one list, which all
  or none otherwise never does. `mv12_gpu_profile_mask_phase=1` (off by default; only with focus screen masks on) adds
  P6, as P0 with the masks off as a refused producer leaves them (producers not made again, readers read the eye
  masks): the masks' cost is P0 - P6 in the summary; its first skip says `gpu profile: P6: mask producer ... not made
  again`. `mv12_gpu_profile_settle_s` (3) is each phase's unmeasured start. `mv12_gpu_profile_stats=1` adds one pipeline
  statistics query per game direct list (VS invocations, primitives into and out of the clipper, PS invocations).
- **Readers of a widened texture's size** (appended after ABI 1 froze; off by default). A shader that asks a
  multisampled texture its size (`GetDimensions`, DXBC `resinfo`) and scales a coordinate by it reads the widened size.
  `multi_view_shaders_option(SQVFR_MVS_MS_DIMS_TWINS, 1)` before the game makes its pixel shaders: each such pixel
  shader carries `sqvfr::kMultiViewMsDimsRegisters` (the texture registers it asks) and its twin
  `sqvfr::kMultiViewMsDimsTwin`, which answers those sizes from the pixel slot's constant buffer: bind
  `sqvfr::MultiViewPixelConstants` there (the pixel-position remap's four rows, then one row per texture register,
  `sqvfr::multi_view_ms_dims`) with the asked size and swap the twin in for that draw.
- **Shaders made before the service saw the device** (appended after ABI 1 froze; off by default). An adopted device's
  (or one hooked late) shaders made before that have no twins and no marks, and their bytecode can't be had.
  `multi_view_shaders_option(SQVFR_MVS_MARK_SEEN, 1)` before the game makes its shaders: every vertex and pixel shader
  whose creation the service examines carries `sqvfr::kMultiViewShaderSeen` (a UINT 1; never the service's own twins),
  so a shader without it was made unseen. Such a shader that reads a widened texture's size can't be twinned: change
  what it reads instead (Assetto Corsa's mod binds an asked-size, per-sample copy of the widened texture for its draw,
  `src/games/ac/mod_asked_copy.h`). `multi_view_shaders_count(SQVFR_MVS_COUNT_SHADERS_MARKED_SEEN)` counts the marks
  (0 from an older core, which ignores the option: then treat every shader as seen). With the same option each such
  shader also carries `sqvfr::kMultiViewShaderIdentity` (appended 2026-12-08; a sized `MultiViewShaderIdentity`: its
  `hash`, the name the service's log gives it, `sqvfr::multi_view_shader_name`, and `facts`, `kMultiViewFact*`: what a
  walk of its bytecode found, such as `resinfo` on a multisampled texture in a vertex shader, or a load with a texel
  offset). An older core leaves it off: `GetPrivateData` fails.
- **Shader bytecode for offline study** (appended 2026-12-08; a developer's diagnostic, off by default).
  `multi_view_shaders_option(SQVFR_MVS_DUMP_SHADERS, 1)` before the game makes its shaders: every vertex and pixel
  shader the service examines is written once to `<captures_dir>\shaders\vs-<hash>.dxbc` / `ps-<hash>.dxbc` (at most
  4096 a process; `SQVFR_MVS_COUNT_SHADERS_DUMPED` counts them). A game's shaders are its own: keep the files local,
  never in a repository or a release.
- **A widened multisampled texture sampled through a Texture2D declaration** (appended 2026-12-08; off by default).
  A game that binds a multisampled view where its pixel shader declares a plain `Texture2D` and samples it by UV reads
  it as a 2D texture of the real width: widened, the eye arrives squeezed.
  `multi_view_shaders_option(SQVFR_MVS_SAMPLE_SCALE_TWINS, 1)` before the game makes its pixel shaders: each pixel shader
  that samples a `Texture2D` carries `sqvfr::kMultiViewSampleScaleRegisters` (those registers) and its twin
  `sqvfr::kMultiViewSampleScaleTwin`, which multiplies each such address by its register's row of the pixel slot's
  buffer: bind `sqvfr::MultiViewPixelConstantsScaled` there, `sqvfr::multi_view_sample_scale` (asked / real) in the
  widened register's row (every other row stays 1). Exact at texel centres; a gather in the eye's last column reaches
  the room's first texel. `SQVFR_MVS_COUNT_SAMPLE_SCALE_*` count them.
- **Which texture registers a shader declares** (appended 2026-12-08; off by default).
  `multi_view_shaders_option(SQVFR_MVS_SHADER_RESOURCES, 1)` before the game makes its shaders: every vertex and pixel
  shader the service examines carries `sqvfr::kMultiViewShaderResources` (its declared registers, and which of them are
  multisampled): a register a shader doesn't declare is never read, whatever is bound there.
- **What a layout made before the service saw the device holds, measured** (appended 2026-12-08; off by default).
  D3D11 can't describe a layout, and one made before the device was hooked or adopted carries no
  `kMultiViewLayoutKind`. `multi_view_shaders_option(SQVFR_MVS_INPUT_ECHO, 1)` before the game makes its vertex shaders:
  each vertex shader the service examines carries `sqvfr::kMultiViewInputEchoStride` (0: it reads nothing from its
  layout, so any layout doubles as it is) and, with a stride, its input echo `kMultiViewInputEcho` and the echo's
  stream-output shader `kMultiViewInputEchoStreamOut`. Bind the echo and that geometry shader with the game's layout,
  every vertex buffer slot reading one pattern, stream out one point at `StartInstanceLocation` 0, 1 and 65537: three
  identical vertices mean the shader reads no per-instance data through that layout (double it as it is); differing ones
  mean it does (draw it for the eye alone, or again for the second view). Put the game's state back after; read the
  result a frame later. Assetto Corsa's mod does this (`src/games/ac/mod_layout_probe.*`).
- **Your mod, in each eye pass.** Set two viewports: the eye's outer view and its focus view (`host->view_rect`).
  Bind a 16-byte constant buffer in vertex slot 13 holding `sqvfr::multi_view_remap(outerTan, focusTan)`: the same
  edges you put in the frame record. For each draw, swap the bound vertex shader for its twin (`GetPrivateData` with
  the GUID; it hands the twin over with a reference) and put the game's back after. Then, by backend:
  - **NVIDIA's:** `host->nvapi_set_two_views(context, 1, 1, 0)` at the pass's start and `(context, 0, 1, 0)` at its
    end. Draws go on as the game made them.
  - **Instancing:** make every draw with twice its instances (your `draw_replace` observer: a draw without instances
    becomes an instanced one with 2). Where the bound input layout's kind is `kMultiViewLayoutPerInstance`, bind its
    `kMultiViewInstancedLayout` twin for the draw. A layout with no kind (made before the service saw the device:
    measurable with `SQVFR_MVS_INPUT_ECHO`, above), a per-instance one with no twin, an indirect draw whose count the GPU
    writes: draw that draw for the eye alone.
- **A shader with no twin** (the log says why, at most eight times: `...: no instanced twin: <reason>`) draws in the
  eye alone: with the game's own shader, its draw lands in viewport 0 only. Count them; a few are normal (full-screen
  passes), many mean this game needs passes of your own.
- **Report it.** `qvfr_multi_view` answers `SQVFR_MULTI_VIEW_NVIDIA` or `_SOFTWARE` while it runs, `_FALLBACK` when you
  fell back to separate passes: the overlay's badge. Turn on `multiView` in `features` once it works (`layerMultiView`
  too when it needs no game code).

**What multi-view doesn't solve.** Only the vertex stage is twinned. A pixel shader that works out a world position
or a screen coordinate from `SV_Position` (deferred lighting, screen-space reflections, soft particles reading depth)
computes it for the eye's viewport and is wrong in the focus view's: those passes need handling of your own, as does
every full-screen post pass (rung 5). A game that already binds its own buffer in vertex slot 13 during the eye pass:
keep its buffer (`VSGetConstantBuffers`) and put it back after each of your draws. A game whose draws already hold both
eyes as instances (Unreal's instanced stereo) needs twins the service doesn't make for a community mod. And the
service was built on Le Mans Ultimate and the truck sims: on a new engine expect refusals to read, one by one. So start
with passes of your own (the demo's way), and move to multi-view when the game is CPU-bound and its eye pass is plain
forward rendering.

**D3D12 games.** Open to community mods, two ways:

- **The focus-image path** (Sim-QVFR's own Assetto Corsa EVO support works this way). The game draws only its own two
  eyes, at the size the core offers; your mod draws both focus views into an image of its own (for example by drawing
  the game's command lists again into focus-sized targets) and hands it over; the core composes the two. Your mod
  answers `has_qvfr` 1 and returns a table from `focus_images` (`sqvfr::FocusImages`, `focus_images_table`); the
  launch must be in QVFR mode (the launcher's default). The core then runs the game's eyes as without its own views4
  (`qvfr_start` isn't called, and `instance_created`'s `mode` reads "off") and calls the table instead. The eye size
  the game is offered comes to `views_offered` before `start`. What the game must submit: one double-wide D3D12
  swapchain image, each eye its half (single-sample, not an array). D3D12 only: a D3D11 mod returns no table (one that
  does gets no QVFR, and the log says `...'s mod offers focus images, a D3D12 path, but the game is D3D11`).
- **Four views in the game's image**: the D3D12 compositor composes a double-wide eye image holding all four views
  (`qvfr_composable` at its default, `"image": "doubleWide"`, frame records as on D3D11). No game uses this today, so
  it is untested with a new one.

There are no per-draw D3D12 services (the D3D11 ones above): hook D3D12 yourself (command lists, the queue), as the
section above allows. Convergence (`fixation_*`) reads D3D11 depth only.

**Will this work for my D3D12 game?** The entries above are the same for every game; making the focus views is a project
of its own for each. Check before you start:

- **The core composes it** only when the game reaches OpenXR and submits its eyes as one double-wide swapchain image,
  each eye its half, single-sample, not an array. Each eye in a swapchain of its own, or the eyes as slices of a
  texture array: not composed today.
- **Drawing the focus views again is easier** when the game draws both eyes in one pass (single-pass stereo: one
  replay covers both focus views) and keeps its camera in constant buffers you can find and change.
- **It gets harder** with each eye in a pass of its own, GPU-driven drawing (ExecuteIndirect with arguments the GPU
  writes), async compute queues, temporal effects that need the focus views' own history (TAA, previous-frame reads),
  screen-space effects that read the whole image, ray tracing (DXR), mesh shaders or work graphs. Each is solvable,
  and each is research.
- **It has to pay:** drawing the focus views costs CPU time for every replayed command list, so the GPU time saved must
  be more than that. A CPU-bound game may gain nothing (section 3, "Does QVFR pay?").
- **Anti-cheat:** hooking D3D12 needs no `patchesGameCode`, but in an anti-cheat game your mod still runs online only
  when the game is started through its anti-cheat (`antiCheatStart`), your DLL is signed and the player allowed it
  (section 9), and the anti-cheat may object anyway.

The focus-image table's entries (`mod_api.h` `SqvfrFocusImages` has each in full):

| Entry | Needed? | When the core calls it, and what it means |
| --- | --- | --- |
| `start` | required | xrCreateSession: the game's device and presenting queue, the box's size and the focus views' density. 0: no focus views this session. |
| `focus_image` | required | Each frame it composes, on the thread that releases the game's eye image: your image (both eyes side by side, after your post-processing, the swapchain's format), its state, the box and each eye's box centre. 0: the eyes go out uncomposed. |
| `frame_end` | required | Every xrEndFrame: the frame is done. |
| `early` | optional | xrCreateInstance, before the game makes its renderer (no device yet). |
| `allowed` | optional | xrCreateInstance: whether your path runs on this game build. 0 turns QVFR off for the launch with the "Sim-QVFR is off" notice. |
| `set_gaze` | optional, for eye tracking | Every xrLocateViews: each eye's box centre in its NDC, for the next frame. Without it the box stays centred. |
| `set_size`, `set_box` | optional, for live sizes | After xrEndFrame when the player changes them: the focus views' size and render share; the box's half extent. |
| `set_eye_scale`, `eye_region` | optional, for the live periphery | The game's eyes drawn smaller in their image; you say which share was drawn. |
| `eye_allow`, `gpu_scope` | optional | Whether the core has composed (0: the eyes may go out whole); around the compositor's GPU work on the game's queue. |
| `take_off_notice` | optional | Each xrEndFrame: 1 once when your path turned itself off while running. |
| `set_dlss_presets`, `dlss_state` | optional, for DLSS of your own | The player's presets; what runs, for the headset menu (`focusRefusedScale`, appended 2026-12-22: a focus mode your upscaler couldn't make; `liveHold`, appended 2026-12-22: why you hold the live periphery; `focusWaitScale`, `focusWaitWhy`, appended 2026-12-22: a mode that waits for your own budget on upscaler features; `gameAa`, appended 2026-12-22: your game's own anti-aliasing now, `SQVFR_GAME_AA_DLSS`, `_MSAA` or `_FSR`, 0 not said). |
| `set_stock` | optional | The showcase's Stock: no focus views. |
| `set_eye_texture_match`, `census`, `set_live_diag` | first-party | Leave them null. |

**Instanced (single-pass) stereo.** Open to community mods. The core has the layout for it (`qvfr_one_view_size`: all
four views at one size in eye columns) and, on D3D11, the instancing backend of `multi_view_shaders_*`. The blocker
today: the core's compositors read each eye's image as one plain 2D texture, so a game that submits its eyes as slices
of a texture array isn't composed (the D3D12 compositor refuses it: the log says `quad: eye target <w>x<h> has
array=<n> samples=<n>, which the compositor cannot read`, or `... is not ACE's double-wide eye target; not adopted` for
an image that isn't double-wide). On D3D11 a mod can get round it with
`qvfr_separate_views` and an atlas texture of its own (`qvfr_views_atlas`, the slices copied in). That is untested.

**Vulkan and OpenGL games:** nothing in this SDK covers them yet.

**Stop and ask the human when:**

- the game has an anti-cheat (it runs online, or ships EasyAntiCheat, BattlEye or similar);
- a step seems to need the game's code or memory changed;
- a test needs the headset on (the human runs it, and tells you what they saw);
- the game is Vulkan or OpenGL.

Questions for Sim-QVFR's maintainer, and bugs in the core or this SDK:
[github.com/Williem3/Sim-QVFR/issues](https://github.com/Williem3/Sim-QVFR/issues).

## 3. Triage a new game

Before writing code, find out, and write down for the human:

- **Is it free?** Not in section 1's table.
- **Does QVFR pay?** QVFR saves GPU time. Check the game is GPU-bound in VR (the GPU's frame time near the headset's
  frame budget, the CPU's well under it). A CPU-bound game gains little.
- **Graphics API:** D3D11, D3D12, Vulkan or OpenGL (which DLLs it loads; its settings files).
- **VR path:** OpenXR of its own, OpenVR through OpenComposite, or a VR mod. Sim-QVFR is an OpenXR layer: the game
  must reach OpenXR. For an OpenVR game the player installs OpenComposite into the game's folder themselves (the
  launcher checks it only for Sim-QVFR's own ACC; `mod.json` has no key for it). Untested with a mod's game so far.
- **Quad views already?** A game that renders quad views itself when the runtime offers them (Varjo's and Pimax's
  runtimes do) may not need a mod for QVFR.
- **Engine:** Unreal, Unity, an in-house one. It tells you how the game lays out its eyes.
- **Stereo layout:** two passes (one per eye), instanced stereo (one pass, two views), or one double-wide target.
- **Anti-cheat and DRM:** see "Stop and ask" above.
- **Store:** on Steam, its app id and install folder, for `mod.json`. Not on Steam (a standalone install, the
  Microsoft Store, Epic): leave the Steam keys out; the player points the launcher at the game with **Choose folder…**
  on its Game tab, as with the demo game, and the launcher starts the exe from there.

The fit, best first: the game's eye passes take a second view (D3D11 multi-view); its passes can be repeated or
redirected at the API level (the demo's way); anything else (ask the human first).

## 4. The ladder: one step per test run

Climb one rung at a time. Each rung ends with a launch, and the log or the human's eyes saying it works.

1. **Identity.** Start from `examples/hello`: replace its `games` (ATS and ETS2) with your game's entry (section 7),
   build, add the zip, approve it. The launcher lists the game and starts it.
2. **The core loads you in the game.** The game's session log (`<Sim-QVFR>\games\<game id>\logs\session-*.log`, or
   **Game › Get help › Open logs folder**) has
   `game: <name>'s mod loaded from <path>: <trust> (...), ABI 1, its table <n> bytes`, then your `instance_created`'s
   line. When it doesn't load, the line is `game: <name>'s mod not loaded (<why>): Sim-QVFR only logs in this launch.`,
   `<why>` naming the cause: not approved, changed since approval, an anti-cheat running, made for a newer Sim-QVFR,
   `the mod won't load (error <n>)` (a DLL it needs is missing: link the C runtime in), `the mod has no sqvfr_mod_entry
   export`, or your entry's null table or another ABI. `has_qvfr` answers 0.
3. **Quad views running.** Move to `examples/demo-mod`'s way: `has_qvfr` 1, `qvfr_start`, and the four views drawn
   where the layout puts them (`host->view_rect` says where each view goes in your target: don't redo the layout's
   maths). Expect a fixed focus box in the middle: with no frames recorded (`qvfr_take_frame` 0), the core composes a
   box of the set size centred on each eye's view axis, so the mod only has to draw that part of the eye into the
   focus view.
4. **The focus box in the right place.** It sits where the periphery says it should, at every distance: convergence
   and depth agree (`qvfr_fixation_m` from `sqvfr::Fixation`: section 5's Convergence row; with the outline on, a near
   object sits inside both eyes' boxes), and moving the head doesn't make it swim.
5. **Focus matches the periphery.** Same exposure, colour, bloom, glare and fog in both. Post-processing that reads the
   whole screen is the usual culprit.
6. **Eye tracking.** The box follows the eyes (`qvfr_set_gaze`, and frame records: section 5's QVFR rows).
7. **Live resolution.** Periphery and focus sizes change while playing (`qvfr_live_resolution`).
8. **The extras** in section 5: focus mask, crop, helmet, upscalers.

## 5. Features the core provides, and what your mod must supply

Each feature lights up only when the mod gives the core what the feature needs. The names below are `sqvfr::Mod`
methods (`mod.hpp`). Each one mirrors an entry of the C table in `mod_api.h`, whose comment says what it means, its
default and when it's called. Any method you don't override answers "the core's default".

| Feature | What the player gets | What your mod supplies |
| --- | --- | --- |
| **QVFR, a fixed box** (rung 3, the demo) | Four views drawn, two composed, the focus box centred | `has_qvfr` 1, `qvfr_start`, the layout queries (`qvfr_eye_columns`...; as `mod.json`'s `image`, section 7), and the views drawn where `host->view_rect` says. No frame records: `qvfr_take_frame` answers 0 and the core centres the box. A D3D11 game answers `qvfr_composable` 0 and `qvfr_compose_d3d11` 1 (Sim-QVFR's D3D11 compositor); with `qvfr_composable` left at its default, the D3D12 compositor is asked and a D3D11 game isn't composed. Report multi-view with `qvfr_multi_view`. |
| **QVFR, a moving box** (eye tracking, per-frame sizes) | The focus box where the player looks | Everything above, plus a frame record per frame: `qvfr_take_frame` fills `SqvfrViews4Frame` with what that frame was drawn with (each eye's outer and focus tangents, the focus camera's turn, the views' sizes), in drawing order; `qvfr_latest_frame` the same without taking it. `qvfr_note_views` gives you the FOV the game renders with. |
| **QVFR with the views in your own textures** (your own DLSS) | The same four views, for a game that renders each view into a texture of its own and whose mod runs its own DLSS or TAA per view (an OpenVR game through OpenComposite) | `qvfr_separate_views` 1 and `qvfr_focus_own_targets` 1: the core offers the game only the periphery's size (times `qvfr_offer_scale`, when its targets need room beside the eyes it draws), the game draws its two eyes there, and you draw the focus views into textures of your own. At every xrEndFrame `qvfr_views_atlas_rects` hands the core one texture with all four views (the game's eye images copied in, each eye's region of its submitted image in `rects`) and their places in it. The `eyes` it hands you are the game's swapchain images, already released to the runtime: on Varjo they read back black, so copy each eye from your own eye image (the source of the game's copy into that swapchain image), and use `eyes` only to tell which view is which. `qvfr_focus_dlss` 1 when your mod runs the focus views' upscaler: the headset menu then offers their DLSS mode and preset, handed to you by `qvfr_set_dlss`. `defer_swapchain_destroy` 1 when the game destroys swapchains on another thread than its frames' (OpenComposite games). Appended after ABI 1 froze: set `"minSimQvfr": "2.0.0"` (README section 8). The reference for this hand-off is Sim-QVFR's own ACC adapter (`src/games/acc/adapter.cpp` in Sim-QVFR's source: its API route). Since 2.0.1 ACC no longer uses that route by default: it draws the four views inside ACC's own engine, which changes ACC's code (its `mod.json` declares `patchesGameCode`), and the API route stays only behind the developer key `[experiment] acc_rendering_method=api`. The API route is still the one to copy for a mod that works at the API layer. |
| **QVFR at the D3D12 level** | The same, for a D3D12 game | See section 2, "D3D12 games": what today's core has, and what you build yourself. |
| **Live periphery and focus resolution** | Resolution changes while driving, from the headset menu or Auto-fit | Turn on `liveResolution` (section 7). Answer `qvfr_live_resolution` with 1, then apply `qvfr_set_live_layout` each time it's called. The game keeps the size it launched with; you draw into the part the new size needs. Only lowering works live; raising above the launch size waits for the next start. A game whose eye targets are made once while its focus sizes stay live (its periphery and eye scale apply only at its next start): also answer `qvfr_periphery_next_start` with 1 (appended 2026-12-08; an older core ignores it), and the headset menu says so on its Resolution rows. |
| **Focus area size and position** | The sharp box's size and offset, changed live | Apply `qvfr_set_live` (the focus box's share of the eye, width and height). |
| **Eye tracking** | The focus box follows the player's eyes | Aim the focus views from `qvfr_set_gaze` and record each frame (the row above). The core reads the tracker, applies the dead-zone, and makes both eyes' boxes meet where the eyes converge (next row). `wants_gaze` 1 is only for a game without the core's QVFR (`has_qvfr` 0) that follows the gaze itself. |
| **Convergence** (required for any game with near objects: a cockpit, a dashboard, hands) | Both eyes' focus boxes cover the same thing, near or far: the dash sits in both boxes, not in one eye's and beside the other's | Answer `qvfr_fixation_m` with how far away the player looks, in metres; the core turns both boxes to meet there (eye tracking or fixed). Don't measure it yourself: `sqvfr::Fixation` (`host->fixation_*`) reads your scene depth at the box's centre without stalling and smooths it (D3D11). Start it on the game's device, each frame `request` with your scene depth, the left eye's rectangle in it, the texel and tangents to read at (`qvfr_set_fixation_aim`'s) and your depth terms (`depth = a + b / z`, z in metres; a reversed infinite projection: `a = 0`, `b` = its near plane), then `frame_end`; answer `metres()`. 0 (or no answer) leaves the boxes parallel: correct only at infinity. Check it on rung 4: with the outline on, the dash sits inside both eyes' boxes. "Convergence: the details" below has the thread, the depth formats, `step`, the depth terms of other projections and the log lines to check. |
| **Foveated DLAA / DLSS (and FSR)** | DLAA on the periphery, DLAA or upscaling on the focus views, by NVIDIA DLSS or AMD FSR as the player's `[dlss]` settings say | The core runs the upscaler for you (appended to ABI 1 on 2026-12-16): hand `sqvfr::upscale_evaluate` each view's colour, depth, motion vectors and the jitter it was drawn with; the core picks DLSS or FSR from the player's `[dlss]` settings and the GPU, makes and remakes the features, and writes the result where you say. Each frame ask `sqvfr::upscale_state` (on, the render scale to draw a focus view at, the mip bias) and `sqvfr::upscale_jitter` (the jitter to draw with). No motion vectors of your own: `sqvfr::vectors_make` with `SQVFR_VECTORS_UPSCALER` makes them, and its `motionTexture` passes straight in. "The upscaler service: the details" below. (Older ways, kept: apply `qvfr_jitter_views` to the cameras you draw with and `qvfr_set_dlss` for the settings, and run your own upscaler; `qvfr_target_sizes` reports render and output sizes.) |
| **Frame generation** (Sim-QVFR's own 2x: D3D11 games on the layer's D3D11 compositor, ACE's D3D12 composition through D3D11On12, its replay or the multi-view path) | The game at half the headset's refresh, the frames between made by the core from the game's motion (Fixed 2x or Automatic) | Motion vectors and depth per view, full resolution, with every moving object in them (other cars, traffic) and the head's own motion taken out: `framegen_caps` (`vectors`, `depth`, `focusVectors`, `uiMask`) and, each xrEndFrame, `framegen_view` for views 0-1 (the eyes) and 2-3 (the focus views), plus `qvfr_ui_mask` for the HUD's coverage (with `qvfr_separate_views` only: one R8 texture laid out as your atlas, 1 minus the UI's coverage, asked right after the atlas). Draw the vectors only while `sqvfr::framegen_wanted(host)` says so. A D3D12 game hands its textures instead of D3D11 views (`api` 1, with `motionState` / `depthState`: the states they rest in on the game's queue); the core wraps them (D3D11On12) and warps on that queue. Vectors that still carry the head's motion: report `headRemoved` 0 and the core takes a head-only reprojection out of them. Particles, smoke and spray (transparent, no vectors of their own): hand a `reactive` mask (one channel 0-1 over the vectors' texels, such as your DLSS bias mask; `reactiveState` with `api` 1) and the core keeps the real frame's pixels there instead of dragging them with the surface behind; `reactiveBits` says how the core reads that mask where the player's ini doesn't (1-255: a texel is held where its byte has one of those bits; -1: by its value; 0: the mask stays off, the core's default). Glass: hand the view's colour before its translucent layers and after them (`glassOpaque`, `glassComposed`, over the vectors' texels; `glassState` with `api` 1) and the core takes where they differ as pixels that don't move with the vectors. The views you hand over are yours, on the game's device, valid until that view's next pass. A mod that reports no vectors leaves frame generation off in its game (on the D3D12 multi-view path with its start's `framegen` 1 the core supplies them: section 2, "Frame generation's inputs from the service"). Appended after ABI 1 froze: set `"minSimQvfr": "2.0.0"`. A game without motion vectors of its own can have the core make them (appended to ABI 1 on 2026-12-12): hand `sqvfr::vectors_make` each view's depth and its camera of this frame and the last, and `sqvfr::framegen_view_from` turns the result into this entry's answer ("The vector helper: the details" below). "Frame generation: is it running?" below has the log lines that say why it isn't. |
| **Focus mask and corner radius** | The focus views skip pixels outside the focus shape (a rounded box, or a free-form outline) | Turn on `focusMask` (section 7). Apply `qvfr_set_focus_mask` (the focus area and a margin): keep the focus views from rendering outside the area, for example with a depth mask drawn before the scene so its draws skip those pixels (early depth). Stay a margin outside the shape, so nothing that is shown, or that DLSS, sharpening or ambient occlusion read next to it, is lost. The rounding and the feather come with `qvfr_set_look`. The mask's triangles are the core's (appended to ABI 1 on 2026-12-12): hand `sqvfr::focus_mask_mesh(host, area, margin, width, height, out, &share)` the area and margin `qvfr_set_focus_mask` gave you, with the four values of the last `qvfr_set_focus_visible` copied into `area.visible` (that area always says the whole box; the part the headset shows comes separately, and only differs where the runtime composes the views itself: leave it out and you mask less than the compositor leaves out), and your focus view's size in texels; you get a triangle list in the focus view's clip space (exactly what the compositor leaves out, the margin kept) and the share of its texels saved. Ask when the shape, the margin, the visible part or the focus view's size changes and keep the mesh, not every frame. Draw it into the focus viewport's depth at the nearest depth (a viewport whose MinDepth and MaxDepth are both the near value), depth only, before the pass's first depth-tested draw, and put the game's state back. The core clamps what you hand over as its own path does (a radius 0..1, an outline's points 0..1) and treats a value that isn't finite as nothing to mask. The log says `focus mask mesh (<modId>): asked for ...` for a set of inputs not among the last few asked (32 lines a process). An older core answers 0 (no mesh): go on without a mask. |
| **View crop** | The game stops drawing the edges a helmet would hide | Turn on `fovCrop` (section 7). Nothing else when the game renders the field of view OpenXR gives it: the core narrows it. A game with fixed cameras has to apply the layout's `cropWidth` / `cropHeight`. A D3D11 game that takes its projection once per start, without live resolution: answer `qvfr_periphery_next_start` with 1 and `qvfr_live_resolution` with 0. The core then holds the crop the game launched with (a tighter crop shows at once as a mask, a looser one waits for the next start; log: `live: FOV crop asked`). An older core ignores that answer there and changes the crop live. |
| **Helmet overlay** (racing-style games) | A visor round the view, lit by the scene | Nothing: the core draws it over the composed eyes. Turn on `helmet` in your game's `features` (section 7) so the launcher offers it. |
| **CAS sharpening, feather, colour correction** | A crisper focus area, a soft blend at its edge, exposure, contrast and saturation | Turn on `sharpening` (section 7): it covers sharpening and colour correction. The feather is always on. Nothing else when the core composes (the default). If your game composes the views itself, these are yours to match. |
| **Headset menu, performance overlay, launcher tab** | Every core setting, live, in the headset; frame times | Nothing for the core's settings. Your own settings go in `settings.json` (section 7) and, in a game your mod adds, get a page in the headset menu too. The overlay and the menu read three things from your mod, so answer them once they are true: `qvfr_multi_view` (the overlay's badge: `SQVFR_MULTI_VIEW_NVIDIA` shows MVR, `_SOFTWARE` SMVR, `_FALLBACK` and `_EYES_ONLY` say multi-view is on but not drawing focus views that way), `qvfr_target_sizes` (the render and output sizes shown) and `qvfr_latest_frame` (the newest frame record, without taking it). |
| **Hang watch, logs, captures** | A dump when the game hangs; one log per game | `hang_watch_s` (seconds of no frames before it fires; 0: the core's 30) and `host->log`. `host->hang_watch_on_fire(fn)` calls `fn` just before the dump is written (log what your mod was doing). Your own dumps go in `host->log_dir()`, diagnostic images in `host->captures_dir()`. |
| **"Sim-QVFR is off" notice** | When your QVFR can't run on this launch (the game updated, or draws its frames in a way you don't follow), the headset says so once and the game looks as without Sim-QVFR | Pass through yourself (stop drawing anything of yours, leave the game's calls as it made them), then call `sqvfr::qvfr_off(host, reason, detail)`: `SQVFR_QVFR_OFF_GAME_BUILD` for a build you don't know, `SQVFR_QVFR_OFF_RENDERING` when a check of yours fails on the frames (`detail`: a short English line for the log). Only for the whole launch, not for a frame or a stretch that comes back. Refused from `qvfr_start` (return 0), the game is offered the headset's own eye size, not the periphery's; reported later, once the game has made its images, it keeps the size it was offered. To check your gates without a game update, in a core you build from Sim-QVFR's source (`host->flags & SQVFR_HOST_DEV_BUILD`; nightlies and releases ignore it), put `qvfr_off_test=1` under `[experiment]` in `sim-qvfr.ini` beside the launcher: `sqvfr::qvfr_off_test(host, SQVFR_QVFR_OFF_TEST_START)` is then true at your start; `qvfr_off_test=N` makes `sqvfr::qvfr_off_test(host, SQVFR_QVFR_OFF_TEST_RUNNING)` true N seconds after its first call (ask it once a frame). The `hello` example shows the first. This is the one headset notice a community mod has: the notice card for a game's own messages (the host extension `sqvfr.notice`) is Sim-QVFR's own mods' alone, and a community mod asking for it gets null and a line in the log. |

The less your mod does, the more of this works without extra code. The order to aim for:

1. a mod that identifies the game and leaves it alone (`hello`);
2. QVFR at a fixed size (the demo);
3. live resolution and eye tracking;
4. the focus mask;
5. the upscalers.

### Convergence: the details

What the Convergence row leaves out, for `sqvfr::Fixation` (`host->fixation_*`):

- **The thread.** `request` and `frame_end` go on the thread that draws with the device's immediate context: the core
  runs a small compute shader there (the game's state is put back after) and takes the result a frame or two later,
  never waiting for the GPU. Inside one of your observers that is all. Anywhere else on a context the core hooks (your
  `frame_end`), put both between `host->d3d11_hooks_bypass(1)` and `(0)`: without it the core's own calls reach your
  observers as if they were the game's. `metres()` is safe from any thread.
- **The depth texture.** The game's scene depth as the `ID3D11Texture2D` itself (not a view), made typeless and with
  shader-resource binding: R24G8, R32G8X24, R32 or R16, one layer. Multisampled works (sample 0 is read). Anything
  else is refused: `request` answers 0, and the log says once
  `depth probe: the depth texture (<w>x<h>, format <n>, <n> samples, bind 0x<flags>) can't be read by a shader`.
- **`rect`, the texel and `step`.** `rect` is the left eye's x, y, width and height in that texture, in texels.
  (`px`, `py`) is the texel to read, in the texture's own coordinates (not relative to `rect`). `step` is the spacing
  of the 3x3 grid read round it: about `rect`'s width / 150, at least 2. The grid is kept inside `rect`, and the
  median of the nine decides, so a wiper or a mirror's edge on one texel doesn't.
- **The tangents.** (`tanX`, `tanY`) are that texel's direction in the left eye, x right and y up: the core turns the
  depth along the eye's axis into a distance along that ray.
- **The depth terms.** `a` and `b` of `depth = a + b / z`, with z, the near plane n and the far plane f all in metres
  (a game in other units: convert first; Unreal's centimetres / 100):

  | The game's projection | `a` | `b` |
  | --- | --- | --- |
  | reversed (1 near, 0 far), infinite far plane | 0 | n |
  | reversed, finite far plane | -n / (f - n) | f n / (f - n) |
  | standard (0 near, 1 far) | f / (f - n) | -f n / (f - n) |

- **Where to read.** Along `qvfr_set_fixation_aim`'s tangents: the left eye's gaze (straight ahead without eye
  tracking) with no convergence, handed to you at every xrLocateViews just before `qvfr_set_gaze`. Turn them into a
  texel with the eye's projection and pass the same tangents to `request`. Don't read at `qvfr_set_gaze`'s centre:
  those tangents are already converged, so at a depth edge (the dash's top against the road) the distance found moves
  the place it is read at, and the boxes swing between the two (0.67 and 2.2 m several times a second, in Le Mans
  Ultimate before this). With `valid` false, or on a core older than the entry (it was appended to ABI 1 on
  2026-12-03 and is never called there), read at the left focus box's centre.
- **What the core does with the reads.** A read at the sky counts as 10 km; the distance is kept between 0.2 m and
  10 km; single outliers are left out (the median of the last three reads), the rest smoothed over about 0.12 s, and a
  change handed on only once it passes 5%. So answer `qvfr_fixation_m` with `metres()` as it is: don't filter it again.
- **The player's switches.** `[quad] converge_m` in `sim-qvfr.ini` is a fixed distance the core uses while your mod
  answers 0. `[experiment] views4_converge=0` turns the game's distance off (the boxes then follow `converge_m`, or
  stay parallel): the A/B for "is it my distance that is wrong?".

**The log lines to check**, in the game's session log (`<tag>` is what you passed to `start`):

| The line | What it tells you |
| --- | --- |
| `<tag>: on (the scene depth along the left eye's gaze converges the focus boxes)` | `start` worked. `<tag>: the depth probe is unavailable: the focus boxes stay parallel` instead: the device can't run the reader, and `start` answered false. |
| `<tag>: <n> reads of <n> queued (<n> refused), <n> at the sky, <n> left out as outliers (...) over the last 900 frames; distance now 0.72 m (0.70-0.74); read at texel 812,540` | Every 900 frames. **No such line:** `frame_end` isn't called. **Queued 0:** `request` isn't called, or `start` failed. **Refused as many as queued:** the texture can't be read (the `depth probe:` line says why). **Reads 0 with requests queued:** the reads never come back; check the thread. **Nearly all at the sky** while looking at the dash: wrong depth terms, or the texel is outside the eye. **A distance that isn't the dash's** (a dash is 0.5 to 1 m away): the terms or the units. **The texel:** it should sit inside `rect`, where the box is. |

### The vector helper: the details

`sqvfr::vectors_make(host, context, in, out)` (`host->vectors_make`, appended to ABI 1 on 2026-12-12) makes one view's
motion vectors for you, from what any renderer has: the view's depth and its camera. It is the static world's motion
(the camera's and the head's); anything that moves in the world on its own (other cars, their wheels, people) gets
its own motion only where you hand it as **moving volumes** (below; appended 2026-12-16).

**What you hand over** (`SqvfrVectorsView`, sized; `mod_api.h` has the convention in full above the struct):

- `api` 0 (D3D11) or 1 (D3D12, appended 2026-12-21: `context` is `ID3D12GraphicsCommandList*`, `depth` is `ID3D12Resource*` in `depthState`; `out.motion`/`out.depth` and `out.motionTexture`/`out.depthTexture` are `ID3D12Resource*` resting in `NON_PIXEL_SHADER_RESOURCE`; anything else is refused), `view` (0-1 the eyes, 2-3 their focus views) and `purpose`:
  `SQVFR_VECTORS_FRAMEGEN` or `SQVFR_VECTORS_UPSCALER`. The core keeps one result per view and purpose, so asking for
  frame generation's vectors never wipes an upscaler's.
- **D3D12 hybrid optical flow** (appended 2026-12-21, `api` = 1): set `flowColour` (`ID3D12Resource*` resolved scene colour in `flowColourState`), `flowRect` (or all 0 to reuse `rect`), and `flowFlags = SQVFR_VECTORS_FLOW_HYBRID` (`1`). The core runs geometric reprojection first, uses those vectors as external hints for optical flow (native NVOFA D3D12 on NVIDIA with automatic fallback to a vendor-neutral D3D12 compute flow on AMD/Intel; `[experiment] vectors_flow_backend=auto|nvofa|compute|off`), and merges flow only outside `headBox` and `[flowNearM, flowFarM]` where `|flow - geom| > flowThresholdPx`. `SqvfrVectorsOut` reports `flowBackend` (`0` none, `1` NVOFA, `2` compute), `flowActive`, and `flowReplacedPct`. Older mods and older cores see 0/null and behave unchanged.
- `depth`: the view's depth texture (the `ID3D11Texture2D`), one sample, bound as a shader resource, `R32_FLOAT` or a
  typeless depth format (`R32_TYPELESS`, `R24G8_TYPELESS`, `R32G8X24_TYPELESS`, `R16_TYPELESS`), and `rect`: the view's
  x, y, width and height in it (the view's render size). A multisampled depth, or one no shader can read, is refused
  with a line that names its format, samples and bind flags: resolve or copy it into one first.
- `depthTerms`: depth = a + b / distance, the same terms as convergence's (the table above) and `SqvfrFramegenView`'s.
- `viewMatrix`, `projection` (this frame's) and `viewMatrixBefore`, `projectionBefore` (the frame before's; on a view's
  first frame, this frame's again): 4x4 doubles, row-major, row vectors (clip = [x y z 1] x view x projection),
  **without jitter**. The projection's clip z / w must be the value in `depth`. A game with column vectors hands the transposes.
- `jitter`: the sub-pixel shift this frame's image was drawn with, in render pixels, x right, y down (0, 0 without).
  The core adds it as the clip shift (2 jx / width, -2 jy / height) itself. The frame before's jitter isn't needed.
- Optional, off when 0: `headBoxOn` with `headBox` (metres to the left, right, down, up, front and back of the eye in
  the tracking space): what lies inside moves with the head alone, as if fixed to the seat. `removeHead`: the head's own
  motion taken out of every pixel, as frame generation wants it (the runtime's reprojection of a generated frame already
  moves the image with the head); what is in the box then comes out still. For both, the core uses the eyes' poses from
  the game's last stereo xrLocateViews in a scene space (LOCAL, STAGE...), and its view space is x right, y up, with +z
  forward (w = z) or -z forward (w = -z); a projection of neither shape leaves them off, and the line says so. Call each
  focus view after its eye in the same frame: the core then follows a focus camera turned against its eye (a focus view
  called without its eye is taken to look where its eye looks, said once).
- **What the head's options need beyond the world's vectors.** Both `projection` and `projectionBefore` must be the
  real projections, of the same shape: the head's path is the head's view times `projectionBefore`, so a mod that
  hands the frame before's view x projection as `viewMatrixBefore` with an identity `projectionBefore` gets the world's
  vectors right and the head's wrong. The core checks the frame before's projection's shape and leaves the options off
  when it fails (`asked, the frame before's projection isn't w = z or w = -z like this frame's ...`). And the view
  space is in metres, as the tracking space is: a game in other units folds the scale into both matrices, view x
  diag(s, s, s, 1) and diag(1/s, 1/s, 1/s, 1) x projection, with s the metres per game unit (0.01 for centimetres), so
  the clip coordinates stay the same, and hands its depth terms in metres.
- **The frame before's head, frames skipped, a pause.** The frame before's head pose is the one at your call for that
  view and purpose in the frame before (the core counts frames at its xrEndFrame). On a frame you skip there is nothing
  to do. The first call after a gap of one frame or more (a pause, a loading screen, a menu), like a view's very first
  call, has no frame before's pose: for that one frame the box takes the head as still and the head's motion is left
  in (`headRemoved` 0; frame generation then takes it out itself from its own poses). The next consecutive frame has
  it again. `viewMatrixBefore` / `projectionBefore` are always the camera of the frame just before this one, whether
  or not you called then. Call before your xrEndFrame of the frame the view belongs to. The core checks it: a call
  that sees a newer eye pose than its call before with no xrEndFrame between them (a call for the next frame made
  before the xrEndFrame of this one, or the game locating the next frame before drawing this one) is out of step,
  treated as after a gap for that call, and logged. Two calls for the same view and purpose in one frame are fine:
  the second uses the first's frame before. A refused call counts as a frame without a call.
- **A game that locates its views in a VIEW space.** Poses in a head-locked space carry no head motion. A game that
  locates in a scene space as well (OpenComposite's second call) is fine: the core takes the scene space's poses. One
  that locates only in VIEW space gets the head's options off, and the state line says `asked, the game locates its
  views only in a head-locked (VIEW) space: no head motion known (off)`.

**Cameras on the GPU** (the same struct's last fields; all 0 or null: the matrices as numbers, as above). For a game
that writes its camera through write-only mapped memory, a mod can read the camera back only frames late, too late
for `vectors_make`. Hand the camera where it is instead:

- `cameraBuffer`: the constant buffer (`ID3D11Buffer`, at most 16384 bytes) holding this view's camera as it was at
  the view's draw. If the game writes one buffer per eye and rewrites it for the next eye, copy it on the GPU at the
  view's draw (`CopyResource` into a default-usage constant buffer of yours) and hand the copy. A larger game buffer is
  refused: copy the two 64-byte matrices it holds into a small default-usage constant buffer of yours on the GPU
  (`CopySubresourceRegion` with a box over them; the core does the same into its own 16 KB buffers, which works on
  D3D11 devices that allow partial constant buffer copies; where one doesn't, copy them with a small shader pass of
  your own) and hand that, with the offsets in it. The cap keeps the shader's compile near half a second (64 KB took
  about 1.4 s).
- `viewOffset`, `projectionOffset`: where the two 4x4 float matrices sit in it, in bytes (multiples of 16);
  `cameraLayout` `SQVFR_VECTORS_CAMERA_COLUMN_MAJOR` when the game stores them transposed (column-major). They are
  the same matrices as above: the view takes the world into the camera's view space, the projection that into clip
  space, without jitter (the jitter still goes in `jitter`).
- `cameraBufferBefore`: the same for the frame before, or null: the core keeps its own GPU copy of the buffer you
  handed at this view and purpose's call in the frame before. Without one (the first call, after a gap or out of step)
  this frame's camera stands for both, as a first frame's matrices do: the world's vectors are zero for that frame
  (said once: `cameras on the GPU: no camera for the frame before ...`).
- `projectionForward`: 1 when the projection's w is z, -1 when it is -z. The core can't read the buffer to see it,
  and the head's options need it: 0 leaves them off (`asked, cameras on the GPU without projectionForward ...`).
- `postProjection`, `postProjectionBefore` (both paths; all zero is identity): a matrix after the projection,
  clip' = clip x postProjection. A focus view drawn through a remap of its eye's clip hands the remap here. With
  cameras on the GPU a focus view's head is its eye's, so a focus camera turned against its eye needs its matrices as
  numbers.
- `depthTerms` stay numbers you hand over (near and far change rarely: a late read-back serves).

The core never maps or reads these buffers. At each call it copies `cameraBuffer` on the GPU into the start of a
16 KB buffer of its own (the next frame's "before"; every buffer its shader reads is the size the shader declares, so
the debug layer has no "buffer too small" to say), binds them to its vertex shader, and builds the reprojection
there, once per vertex of its one triangle: the products, the inverse, and the head's path from its own head poses.
For a view whose last column is 0, 0, 0, 1 (an affine view: every ordinary camera) it forms the frame before's view
as seen from this frame's without ever letting the two cameras' absolute translations meet: their difference, exact
in floats for nearby cameras, and the small rotation between them. So a camera kilometres from the origin keeps its
precision: in the tests, a 2048-pixel focus-like view 10 km from the origin, a cockpit 0.3-1 m away and the world
5-50 m away, the car at 60 m/s and 72 frames a second with a head turn, the GPU path is within 0.01 real pixels of
the numbers path beyond the half floats' own rounding (the old whole-matrix inverse was off by 1.2 pixels on the
cockpit with the head alone moving). A view that isn't affine is inverted whole: right, but less precise far from
the origin, and the probe line below says so.

A wrong offset or a matrix with no inverse can't be refused at the call (the core never reads the buffer back), so
the vectors are zero for it. The core checks it without waiting: at a view and purpose's first call with buffers, and
whenever the buffer's size, the offsets or the layout change (with `[experiment] vectors_service_log=1` also every
90 calls), its vertex shader's verdict is read back a few calls later, and the log says either
`cameras on the GPU: the matrices at +<v> and +<p> invert (determinants <dv> and <dp>)` or `cameras on the GPU: the
matrix at +<off> can't be inverted (all zero? a wrong offset?): the vectors are zero until it can`. A wrong offset
shows as that second line. The shaders for
this path are compiled once per process for Shader Model 5 (a feature level 11 device: its bytecode carries the
`precise` that keeps the relative translation exact to the driver), on a thread of their own (about half a second),
started by the first call
that hands buffers; until then such calls are refused (`the GPU cameras' shaders are being made ...`): no vectors for
those frames, and no stall on the game's thread. The compiled code outlives the session: a later session (or device)
only makes the shaders from it, at once. Refusals with their own reasons: a buffer that isn't a constant
buffer, one larger than 16384 bytes, an offset past the buffer or not a multiple of 16, a `cameraLayout` bit the core
doesn't know, a buffer or depth texture of another device than the context's. The state line ends `; cameras on the GPU (a <n>-byte buffer, view at byte <v>, projection at <p>[,
column-major]; the frame before's handed over|the core's copy)`.

**Moving volumes** (the struct's last fields, appended to ABI 1 on 2026-12-16; all 0 or null: none, the vectors exactly
as before). Other vehicles, their wheels and people move on their own; without help they get the world's vectors and
smear or double under frame generation and an upscaler. Hand them as volumes: shapes in each object's own space,
with the object's world matrix this frame and the frame before. A pixel whose point (from the depth and this frame's
camera) lies inside a volume, in that object's space this frame, takes the object's rigid motion: where that point of
the object was in the frame before, through the frame before's world matrix and camera, in the vectors' own convention
(render pixels, to where it was, no jitter) and for both purposes (frame generation's with the head's motion taken out
as for the world, the upscaler's with it in).

**Units.** The helper's unit is your world's: whatever `viewMatrix` maps (metres where the head's options are used,
since the tracking space is in metres). Extents, `volumeMaxMove` and the log's distances ("units") are in it. Nothing
in the volumes assumes metres or car sizes: the move limit's default is relative to each volume's size, and which
volume is the smaller is decided on a log scale of its size (2^-20 to 2^40 cubic units, about 1e-6 to 1e12).

- **A volume** (`SqvfrVectorsVolume`, an array of `volumeCount`, at most `SQVFR_VECTORS_MAX_VOLUMES` = 256; the first
  one's `size` is the array's stride, as every sized array, from 40 bytes (up to `extents`: no `axis`, so boxes and
  ellipsoids only) to 4096; outside that range none are taken): `shape`, `centre`, `extents` and `axis` in the object's
  own space and units, numbers on the CPU; `group`; `flags`; `matrix`; `parent`.
  - `SQVFR_VOLUME_BOX`: centre +- extents along the object's x, y, z. `SQVFR_VOLUME_ELLIPSOID`: semi-axes
    `extents[0..2]` along x, y, z. `SQVFR_VOLUME_CAPSULE`: the points within `extents[0]` of the segment centre +-
    `extents[1]` x `axis` (a length of 0 is a sphere). `SQVFR_VOLUME_CYLINDER`: radius `extents[0]` about `axis`
    through the centre, `extents[1]` each way along it. `axis` any length above 0 (the core normalises it).
  - A shape the core doesn't know, an extent not above 0, a value that isn't finite, an axis of length 0, a `matrix`
    past the matrices handed, or a `parent` that can't be (below) skips that volume (counted, said once); the others
    are taken. More than 256: the first 256 taken.
  - `group`: one number per object model and part ("model 12's body", "model 12's left wheel"). Pairing by nearest
    (below) stays within a group.
  - `flags`: `SQVFR_VOLUME_OVER_HEAD_BOX`: this volume wins over the head box (by default the head box wins). Other bits
    are reserved: set them 0 (the core ignores them).
  - `matrix` (0: the matrix at this volume's own index; n: the one at index n - 1): several volumes of one body can
    share the body's matrix.
  - `parent` (0: none; n: the volume at index n - 1 of the same call): parts of one vehicle: give each its body as
    parent. Used by pairing by nearest (below).
- **The world matrices** (`volumeMatrixCount` of them; 0: one per volume): 4x4, row-major, row vectors, the object's
  space into the same world as `viewMatrix`, affine: the last column exactly 0, 0, 0, 1, as a rigid object's motion is
  (one that isn't is not paired, counted in `volumesNoInverse`: with kilometres of translation a last column off by
  a float's rounding would move the object by centimetres). A view that isn't exactly affine is inverted whole, as
  the world's pass does it (right, less precise far from the origin, counted in `volumesGeneral`). Either as numbers
  or on the GPU:
  - `volumeMatrices`: 16 doubles per matrix, this frame's; `volumeMatricesBefore` the frame before's by the same index,
    or null: the core's own copy (below). With `volumeMatrices` set the buffers aren't read. Doubles are kept as two
    floats each on the GPU, so a game with double-precision positions keeps them.
  - `volumeBuffer`: an `ID3D11Buffer` (a constant buffer, a vertex buffer, a shader resource buffer; not a structured
    one) with this frame's matrices as 4x4 floats, matrix i at byte `volumeOffset + i x volumeStride` (multiples of 16,
    the stride at least 64), `volumeLayout` `SQVFR_VECTORS_CAMERA_COLUMN_MAJOR` when stored transposed (another bit:
    the buffer refused). The core copies the range on the GPU (`CopySubresourceRegion`, never read back), at most
    1 MB: a game's per-object constant buffer copied whole for each object works while matrices x stride stays under
    that (256 objects at up to 4 KB each); with a larger stride copy just each object's 64-byte matrix into a compact
    buffer of your own (stride 64). For a game that writes its object matrices through write-only mapped memory (as
    the GPU cameras above), copy each object's buffer on the GPU at its draw into your own buffer. `volumeBufferBefore`
    the frame before's in the same layout, or null: the core's own copy. The documentation of `CopySubresourceRegion`
    names no limit on partial copies out of a constant buffer, and the cameras' path does the same; a copy can't report
    failure, so a buffer that didn't copy shows in the late probe as matrices that can't be used.
- **The frame before.** Handed by you (numbers or buffer): pairs by index, volume i with matrix i before; a matrix of all
  zeros there means "none for this one". Null: the core's own copy, kept **per view and purpose** as the cameras' is:
  the volumes and matrices of this view and purpose's call in the frame before (frames counted at the core's
  xrEndFrame). So each view may hand its own, culled list: view 1's frame before is view 1's own last call. There is
  none at a view's first call, after a frame without one (a gap), after a call with no volumes, and for a call **out
  of step**: one that sees a newer eye pose than its call before with no xrEndFrame between (a call for the next frame
  made before your xrEndFrame of this one), or a second, different volume input for the same view and purpose in one
  frame. Those have no frame before (the world's vectors on them), said once; they are never paired with the frame
  before last. A second call with the same input in one frame pairs as the first did.
- **Pairing.** By index (the default): volume i with the frame before's volume i. With
  `SQVFR_VECTORS_VOLUMES_PAIR_NEAREST` in `volumeFlags` (only with the core's own copy): on the GPU, with no read-back,
  each volume without a parent takes the nearest usable volume of the frame before in its group (by the distance
  between their centres in the world; a volume skipped, singular, not affine or all zero is never a candidate), kept
  only if that one's nearest usable volume of this frame in the group is this volume again (mutual nearest; ties to the
  lower index). A volume with a `parent` is paired after its parent, among the frame before's volumes of its group
  whose parent is its parent's pair, by nearest place **in the parent's own space** (one to one as above): a part keeps
  its place on its body from one frame to the next, so repeated parts along the motion pair right at any speed (a front
  and a rear wheel of one model 2.7 units apart on a car moving 1.67 a frame: by nearest in the world the rear wheel
  takes the front wheel's place, a mutual and wrong pair; through the body each takes its own). A part whose parent has
  no pair has none. Parents may nest 4 deep; a parent index past the call's volumes, its own, or a loop skips that
  volume. Either way a pair further apart than the move allows counts as no frame before: `volumeMaxMove` world units a
  frame, or (0) 10 times the volume's own size (its bounding radius in the world: a 0.35 m wheel 3.5 m, a 2.5 m car
  body 25 m; for a part, its movement in its parent's space). What pairing by nearest gets wrong, by design:
  - Several of one group in a tight bunch moving more than about half their spacing a frame: mutual nearest can make a
    wrong pair (three boxes 1.2 apart moving 0.7: the first pairs with the second's place, the second is left without
    a pair). Give each vehicle's parts its body as parent, and keep groups per model.
  - Where nearest isn't mutual a volume is left without a pair for that frame (an enclosing volume's motion, or the
    world's) rather than paired wrongly.
  - Cost, once per call whose input or frame before differs from the others' (shared otherwise): a draw of 256 pixels
    per parent depth (one without parents), each volume testing the frame before's volumes and this frame's: about
    131,000 distances for 256 volumes.
- **Which motion a pixel takes.** The head box (when on) first, unless the volume holding the point has
  `SQVFR_VOLUME_OVER_HEAD_BOX` (your own vehicle stays with the head box); then the smallest volume (by its volume in the
  world: shape volume x the matrix's scale, compared on a log scale) that holds the point and has a frame before; then
  the world's. A volume without a frame before takes no part: its pixels keep what they would have without it (an
  enclosing volume's motion, or the world's). Membership is by the pixel's own depth: the background seen past an
  object's silhouette lies far behind it, outside its volumes, and keeps the world's motion. Only what is physically
  inside a volume moves with it (the road under a body volume that reaches too low, a second car touching it): fit
  volumes close.
- **Cameras on the GPU without a camera for the frame before** (the first call, after a gap or out of step, and no
  `cameraBufferBefore`): the world's vectors are zero that frame, and the volumes sit it out (said); their set is still
  kept, so the next frame pairs them.
- **Precision.** The object's place in the camera is formed as world matrix x view with its translation (t_world x
  A_view + t_view) in two-float arithmetic, so kilometres from the origin cancel exactly before anything meets the
  projection, and each volume's depth is re-based at its own centre so ordinary depth near 1 keeps its precision. The
  shaders are compiled for Shader Model 5 (a feature level 11 device; below it volumes are skipped, said), whose
  bytecode carries `precise` to the driver's compiler (Shader Model 4's has no such mark); a self-test of the
  shaders' own two-float functions on each device (and one of the GPU cameras' own `relative_view`, with the cameras)
  checks it and says so in the log. In the tests (a 2048-pixel narrow view, ordinary depth to 15 km, 10 km from the
  origin, the camera at 60 m/s turning, a car 12 m ahead at 60 m/s with its wheel at 80 rad/s, every matrix a float)
  the vectors are within 0.0001 pixels of the answer worked out in doubles beyond the half floats' own rounding, from
  numbers and from a buffer alike, over every pixel of the car (a point within its own depth's precision of a volume's
  boundary may be decided either way).
- **Cost, per view.** The first call of a frame that hands volumes: the world's draw, the pairing (one draw of 256 x 1
  pixels per parent depth), one prep draw (257 x 14 pixels: each volume's matrices for this view), one instanced draw
  of a rectangle per volume (4 vertices each; volumes without a frame before draw nothing) with a depth clear, and the
  uploads (the shapes; the matrices as numbers, or one GPU copy of your buffer's range). Every later call in the frame
  with the same input and frame before (another view, the other purpose) shares the uploads and the pairing: three
  draws, a clear and one constant upload. The rectangle's pixels test the pixel's point against the shape (about 15
  loads each, the same addresses across a volume's pixels); overlapping volumes each run, and the depth test keeps the
  smallest. So the cost follows how much of the view the volumes' rectangles cover, not their count. Per call, while
  none is pending, the core copies two rows of 256 texels (8 KB: the pairing and this view's validity) into a staging
  texture and maps it at a later call without waiting: the late counts and the probe line. The depth target of the
  proxy pass is one per view size in use (D3D11 binds a depth view only with render targets of its size).
- **What the call says.** `SqvfrVectorsOut` (appended): check `volumesTaken` first (a core built before the volumes
  leaves every count 0). At the call: `volumesTaken`, `volumesSkipped`, `volumesWithBefore`. Late, from a read-back
  `volumesLateCalls` calls old (-1 until the first on this core): `volumesPaired`, `volumesJumped` (further than the
  move allows), `volumesUnpaired` (no one-to-one pair, no frame before, or a parent without a pair),
  `volumesNoInverse` (a world matrix that can't be inverted or isn't affine, or a camera that can't be inverted),
  `volumesGeneral` (paired through a view that isn't affine: the
  general inverse), `volumesThroughParent` (paired through their parent).
- **Bad input never fails the call.** A count with no array, an element size outside 40 to 4096, a stride below 64 or
  not a multiple of 16, a buffer too small for the count or past the 1 MB copy, a structured buffer, one of another
  device, an unknown layout bit: none taken, the world's vectors made, one line. A bad `volumeBufferBefore`: the core's
  own copy used instead, one line. Each reason is said once per view and purpose (and every 1000th time), whatever
  numbers it carries. The volumes' shaders are compiled once a process on a thread of their own (one to two seconds),
  started by the first call that hands volumes (GPU cameras alone never make them); until then volumes are skipped (`the
  volume shaders are
  being made ...`), the world's vectors made. `volumeReserved` must be 0 (another value is ignored, said).

**Moving volumes on D3D12** (`api` 1; appended 2026-12-29, with `volumeBufferState` and `volumeBufferBeforeState` at the
struct's end). The same volumes, rules, counts and log lines as above, drawn by the same shaders after the D3D12 path's
geometric pass and before its optical flow (so the flow takes the objects' vectors as its hints). What differs:

- **Only with this SDK's struct.** Volumes are drawn on D3D12 only from a `SqvfrVectorsView` whose `size` reaches the
  two state fields (1024 bytes). A mod built before them gets what it got then: its volumes ignored on D3D12 (every
  count 0, `volumesLateCalls` -1, nothing recorded or made for them; said once: `vectors: <mod>: view V (<purpose>):
  volumes handed in a view struct of N bytes, built before the D3D12 volumes (1024 bytes): ignored on D3D12, as before
  (said once)`). Rebuild against this SDK to have them.
- `context` must be a DIRECT list (the volumes are graphics work). Another type: none taken (`... volumes: the list
  isn't a DIRECT list (type T): the volumes are graphics work: none taken`). The depth must be one sample and take a
  shader view: `R32_FLOAT` or a typeless depth format (`R32_TYPELESS`, `R24G8_TYPELESS`, `R32G8X24_TYPELESS`,
  `R16_TYPELESS`); a typed depth format (`D32_FLOAT`, `D24_UNORM_S8_UINT`, ...) takes none and is refused (`... volumes:
  the depth can't be read (...)`). It may rest in any state: from a state that writes (DEPTH_WRITE, RENDER_TARGET, ...)
  the core makes a real transition to a shader resource and back.
- `volumeBuffer` / `volumeBufferBefore` are `ID3D12Resource*` buffers (any heap but a readback one: a default buffer
  your own GPU copy fills, or an upload buffer), resting in `volumeBufferState` / `volumeBufferBeforeState`
  (`D3D12_RESOURCE_STATES`; 0: `D3D12_RESOURCE_STATE_COMMON`). The core copies their range on your list: a buffer in
  COMMON by D3D12's own promotion (no barrier, also when your list promoted it to other read states before), one in a
  state that allows copying from it, or an upload heap's, as it is; any other state by a barrier into `COPY_SOURCE` and
  back. A buffer your list wrote earlier (a copy into it, a UAV write) isn't COMMON any more in that list: hand the
  state it is in (`COPY_DEST`, `UNORDERED_ACCESS`, ...) or transition it yourself first; handing 0 for it is a state
  error the debug layer reports. So they are back in the state you handed (said once per form: `vectors: <mod>: view V
  (<purpose>): volumes: D3D12: the matrices copied on the list from the volume buffer in state 0x<S> (<a barrier into
  COPY_SOURCE and back | no barrier | COMMON: promoted, no barrier | an upload heap's: no barrier>); the frame before's
  in state 0x<S> (...), from byte <offset>`: check the states there). Same layout, offset, stride and 1 MB cap as
  D3D11's. A game that hands its own previous matrices every frame (`volumeBufferBefore`, or `volumeMatricesBefore`)
  pairs by index from the first frame the shaders are ready, with no frame before of the core's.
- Matrices as numbers are written into an upload buffer of the core's that the GPU reads directly (written once, never
  read on the CPU).
- The head box is the D3D12 path's own: about the eye in the view space, forward by `projectionForward` (its world pass
  tests the same box). `removeHead` stays off on D3D12, as for the world's vectors.
- Cameras as numbers only (this path's world pass takes no `cameraBuffer`).
- **Your list's state after the call**, only when volumes were drawn (no volumes: as before): its graphics root
  signature, pipeline state (shared with compute), primitive topology, viewports, scissor rects, render targets and
  shader-visible CBV/SRV/UAV heap are the core's. Set yours again after `vectors_make`, as after any recorded work of
  another's. Said once: `d3d12 vectors: <mod>: moving volumes are recorded on the caller's list: after the call its
  graphics root signature, ... are the core's (set yours again); every resource handed is back in the state it was
  handed in (said once)`.
- **No fence on your list, no wait, nothing let go early.** The core can't see when your list runs, so whatever the GPU
  may still read (a set's buffers, the copies, the rings of constants and descriptors, a depth target or pairing texture
  replaced when sizes change, everything at the memory guard's shed or the session's end) is let go or written again
  only 8 core frames (xrEndFrame) after the last call that used it, checked at each call and at each frame's end.
  Objects waiting unusually long are said once (`d3d12 vectors: N objects, X MB of the volumes retired more than 600
  frames ago are still waiting on a fence or frames that haven't moved (...)`). A core frame counter that doesn't move
  keeps them all: then, once the rings are full, a call is refused rather than overwrite them (`... volumes: the
  constants or descriptor ring would be overwritten while a call that may still be running reads it (...): none taken
  this call`). The late counts are copied into a readback buffer and read at a later call once the GPU has written all
  of it (`volumesLateCalls` says how old; a matrix of NaNs still gives its line: the readiness marks are values the
  shaders always write). The shaders compile on a thread of their own at the first call that hands volumes (the same
  `the volume shaders are being made ...` line), then `d3d12 vectors: the volume shaders made on this device (compiled
  in N ms on a thread of their own)` and the self-test's `d3d12 vectors: the volume shaders' precise arithmetic
  holds|does not hold on this device ...`.
- Memory, only once a call hands volumes that are taken (what is live counted with the D3D12 vectors' own for the memory
  guard, which sheds it too; what is only waiting to be let go isn't, so a shed again changes nothing: `d3d12 vectors:
  the memory guard sheds: the volumes' live objects (X MB) retired, let go once the GPU is done with them (Y MB waiting
  now; ...)`): every D3D12 resource takes at least 64 KB, whatever it uses; per view and purpose a prep target (57 KB
  used), an 8 KB readback and, with cameras on the GPU, up to 32 camera copies (16 KB used each); a 32-bit depth per
  view size (4 kept); the sets (at most 64: an upload buffer of 64 KB each, more for many matrices; with matrices from a
  GPU buffer two default buffers of at least 16 KB); the pairing textures (4 KB each, up to 8 a set); 512 KB of
  constants; a 4095-descriptor shader-visible heap; the self-test's 4x1 target; and what is retired until let go. A view
  that never hands volumes makes and draws nothing more, and its vectors are byte for byte as before.
- In the tests (`vectors_volumes_d3d12_test`, both APIs on WARP, the same scenes): the four shapes, a nested wheel, the
  core's own frame before, pairing by nearest through parents and the move limit give the same object vectors on D3D12
  as on D3D11 (within 0.001 px; see the test's lines for the measured difference).

An example, in general terms. A vehicle: one box for the body (its floor a little above the road, so the road under
it isn't taken), and one cylinder per wheel with the wheel's own world matrix (its spin is in that matrix) and the body
as its `parent`: centre the hub, `axis` the axle, `extents[0]` the tyre's radius, `extents[1]` half its width. The
wheel is smaller than the body, so where they overlap the wheel wins and the spokes get the wheel's rotation. With
several vehicles of one model whose draw order changes, `SQVFR_VECTORS_VOLUMES_PAIR_NEAREST`, a group per model for the
bodies and a group per wheel model. Your own vehicle: no volumes, the head box (or volumes with
`SQVFR_VOLUME_OVER_HEAD_BOX` if you want them to win). Far vehicles: the body alone. A person: a capsule per limb with
the torso as parent, or one for the whole body far away. Known limit: spokes that turn more than half their spacing
between two real frames (the wagon-wheel effect) can't be made right by any vector; giving fast wheels no volume of
their own (they follow the body) is the honest fallback, and that choice stays in your mod.

**What you get** (`SqvfrVectorsOut`): `motion` and `depth` as shader views (`R16G16_FLOAT` vectors, `R32_FLOAT` depth
copied from your rect), their textures (`motionTexture`, `depthTexture`), `width` and `height` (the view's render size,
also `viewWidth`, `viewHeight`), the `depthTerms` and `jitter` you gave, `fresh` 1, `headRemoved` 1 when the head's
motion is out (0 on a view's first frame, before the core has a pose for its frame before, or when the projection's
shape doesn't allow it: frame generation then takes it out itself), and `headBox` 1 when the box was applied. The
vectors are in render pixels, x right, y down, from where a pixel's point is now to where it was in the frame before,
both places without jitter. They are the core's textures on your device: valid until your next `vectors_make` for the
same view and purpose, or the session's end; never release them. For frame generation, fill your `framegen_view`
answer with `sqvfr::framegen_view_from(out, view)` (it sets motion, depth, sizes, terms, `fresh`, `headRemoved`,
`jitter` and `api` 0, and leaves your reactive and glass fields as they are; pass `fresh` false for a result from an
earlier frame).

**How to call it.** Once a frame for each view and purpose you use, on the thread that draws with the game's immediate
context, after the view's depth is complete. The core draws with its D3D11 hooks bypassed (your observers don't see
its calls), sets your predicate off for its draw (it can't skip the draw and leave old vectors marked fresh), puts the
context's state back before it returns and never waits on the GPU. Put back: the input assembler, the vertex and pixel
shaders, the pixel shader's constant buffer and resource in slot 0, the output merger's targets and depth (your depth
bound as a depth target again included) with its UAVs, blend, depth-stencil and rasterizer state, the viewports and
the predicate; with volumes also the vertex shader's resources 0-2, the pixel shader's constant buffers 0-2 and
resources 0-6. Not touched: stream-output targets (no geometry shader in its draw). The geometry, hull and domain
shaders are set off for its draw and come back without class instances (only a game using class linkage on those
stages would notice). It holds no reference on your depth after the call. Everything is let go at the session's end.

**What stays in your mod.** Your game's tuning: the box's size (how far the cockpit reaches), which views you hand
over, when your depth is complete, any jitter you draw with, which draws are other objects, how their volumes are
fitted and grouped, and how far away they get detail. The core only does the maths every game shares.

**The log lines** (in the game's session log):

| The line | What it tells you |
| --- | --- |
| `vectors: <modId>: view <n> (<purpose>): <w>x<h> at <x>,<y> of a <W>x<H> depth (<format>), depth terms <a> + <b> / distance; head box <state>; head's motion taken out: <state>` | The first call for that view and purpose, and each change of size, format or what the head's options could do. A state is `not asked`, `applied`, `applied, the head taken as still this frame (...)`, or `asked, ...` with why it is off (no located eye pose yet; no pose for this view's frame before, normal on the first call, after a gap or out of step; the projection, or the frame before's, isn't w = z or w = -z; the game locates its views only in a head-locked (VIEW) space). The first call's one-frame states don't log again when the next frame has the pose. |
| `vectors: <modId>: view <n> (<purpose>): a gap of <n> frames since its last call: the head taken as still in the box and its motion left in for this frame (<n> gaps so far)` | Once at the first gap of a view and purpose that asks for a head option, then every 1000th. Expected after a pause or a menu; many in a row mean the mod skips frames, or calls after its xrEndFrame. |
| `vectors: <modId>: view <n> (<purpose>): out of step: a new eye pose arrived since its last call while the core saw no xrEndFrame between them: ... (call vectors_make before your xrEndFrame of the frame its views were located for; <n> so far)` | Once at the first such call of a view and purpose that asks for a head option, then every 1000th. The mod calls for the next frame before the xrEndFrame of this one, or the game locates a frame ahead: move the call. |
| `vectors: <modId>: view <n> (<purpose>): no call for its eye (view <e>) in this pose sample: the focus camera is taken to look where its eye looks ...` | Once per focus view and purpose with a head option on. Right for a focus view drawn off-axis from its eye's camera; for a focus camera turned against its eye, call the eye first each frame. |
| `vectors: <modId>: view <n> (<purpose>): the depth terms handed over (...) aren't the projection's (...)` | Once a view and purpose: your `depthTerms` don't match your projection's. The vectors read the depth through the projection, frame generation through the terms: fix whichever is wrong. |
| `vectors: the GPU cameras' shaders made on this device (compiled in <n> ms on a thread of their own)` | Once per device and session, at the first call that hands its cameras as buffers once the shaders are compiled (the compile itself is once per process). |
| `vectors: the GPU cameras' shaders couldn't be made on this device: <compiler errors>` | Once per device and session: the GPU cameras' calls are refused (`the GPU cameras' shaders couldn't be made on this device`). Hand the matrices as numbers. |
| `vectors: <modId>: view <n> (<purpose>): cameras on the GPU: the matrices at +<v> and +<p> invert (determinants <dv> and <dp>[; the view isn't affine: ...])` | A few calls after the first call with buffers, and after each change of the buffer's size, offsets or layout: the camera checked. |
| `vectors: <modId>: view <n> (<purpose>): cameras on the GPU: the matrix at +<off> can't be inverted (all zero? a wrong offset?): the vectors are zero until it can` | The same check failed: most often a wrong `viewOffset` or `projectionOffset`, or the wrong buffer. |
| `vectors: <modId>: view <n> (<purpose>): cameras on the GPU: the focus camera is taken to look where its eye (view <e>) looks (...)` | Once per focus view and purpose with a head option on and cameras on the GPU: right for a focus view drawn as a remap of its eye's clip (`postProjection`); a focus camera turned against its eye needs its matrices as numbers. |
| `vectors: <modId>: view <n> (<purpose>): cameras on the GPU: no camera for the frame before (...)` | Once per view and purpose: a call with buffers and no frame before's camera (its first, after a gap or out of step); the world's vectors are zero that frame. |
| `vectors: <modId>: view <n> (<purpose>): refused: <why> (<n> refused so far)` | Not made (`vectors_make` false, `out` untouched). Logged when the reason changes, and every 1000th time. A head box side below 0 has its own reason (`a head box side below 0 ...`). |
| `vectors: <modId>: view <n> (<purpose>): volumes: <h> handed, <t> taken, <s> skipped (<m> matrices); matrices as numbers\|matrices in a GPU buffer (from byte <o>, every <s> bytes[, column-major])\|no matrices taken; the frame before's handed over\|the core's copy (this view and purpose's last call); paired by index\|by nearest within a group (one to one); at most <x> units\|10 times each volume's size a frame` | At the first call that hands volumes and whenever the way they're handed changes (the counts are in the line but not compared: a count that changes every frame doesn't log again): what the core took and how it pairs them. `no matrices taken`: the input was set aside (the issue line says why). |
| `vectors: <modId>: view <n> (<purpose>): volumes: <why> (<n> so far)` | Something about the volumes was wrong or missing; the vectors were still made. Each reason once per view and purpose, then every 1000th time (the count is per reason; the numbers in the line are the call's it was said at). The reasons: `a volume skipped: <why>` with `<why>` one of `a shape the core doesn't know`, `a centre, extent or axis that isn't finite`, `an extent not above 0`, `a capsule's or cylinder's axis of length 0`, `a matrix index past the matrices handed`, `a world matrix that isn't finite`, `a parent index past the volumes, or its own`, `a parent chain that loops or runs deeper than 4`; `volumeCount <n> is over the 256 the core takes: the first 256 taken`; `<n> matrices are over the 1024 the core takes: the volumes naming the others skipped`; `a volume flag the core doesn't know (ignored)`; `volumeMaxMove below 0 or not finite: the default (10 times each volume's size) taken`; `volumeCount <n> but no volumes array: none taken`; `the first volume's size <n> (the array's stride) is outside 40 to 4096 bytes: none taken`; `a volume layout bit the core doesn't know: none taken`; `volumes without world matrices (neither volumeMatrices nor volumeBuffer): none taken`; for the volume buffer (`the volume buffer ...: none taken`) or the frame before's (`the frame before's volume buffer ...: the core's own copy used instead`): `isn't an ID3D11Buffer`, `belongs to another device than the context's`, `is a structured buffer (the core copies from a plain one)`, `'s offset <o> or stride <s> isn't usable (multiples of 16, the stride at least 64)`, `'s <n> matrices every <s> bytes span <b> bytes (the core copies at most 1048576: copy just the matrices into a compact buffer of your own)`, `is <n> bytes: <m> matrices from byte <o> every <s> bytes don't fit`; `out of step: a new eye pose since this view and purpose's last call with no xrEndFrame between (call vectors_make before your xrEndFrame of the frame its views were located for): no frame before for it`; `a second, different volume input for this view and purpose in one frame (the next frame's, made before the core's xrEndFrame of this one?): no frame before for it`; `no camera for the frame before (cameras on the GPU: the first call, after a gap or out of step, and no cameraBufferBefore): the world's vectors are zero this frame, the volumes sit it out (kept as the next frame's frame before)`; `volumeReserved is <n>, not 0: ignored`; `the volume shaders are being made (on a thread of their own, at the first call that hands volumes): none taken this frame`; `the volume shaders couldn't be made on this device: none taken`; `the volumes' textures couldn't be made: none taken`; `the volume set or its pairing couldn't be made (32 sets in use?): none taken`. |
| `vectors: <modId>: view <n> (<purpose>): volumes (read back <k> calls late): <n> in the set, <p> paired (<a> through a parent, <g> through the general inverse), <j> moved further than <x> units\|10 times its size a frame, <u> without a pair, <x> with a matrix that can't be used; #0 (group <g>): <d> units away, <w> units a frame against the world, <c> against the camera, world matrix scale <s>[, through a view that isn't affine (inverted whole)][ (moved further than allowed: no frame before)\| (no one-to-one pair)\| (its parent has no pair)]; ...` | The late probe, never waited for: at its first read-back, when the form above changes, when matrices that can't be used, the general inverse, parents or the first pairs appear, and every 90 calls with `vectors_service_log`. Up to 8 volumes: their distance from the camera, their speeds against the world (for a part, in its parent's space) and against the camera, and their world matrix's scale (the cube root of its determinant: 1 for a rigid object; 0 or a strange number means a wrong offset, stride or layout). A volume that can't be used shows as `its world matrix can't be inverted or isn't affine, or the camera can't be inverted (world matrix scale <s>: all zero? a wrong offset, stride or layout?)`; one without a frame before as `no frame before`. |
| `vectors: the volume shaders made on this device (compiled in <n> ms on a thread of their own)` / `... couldn't be made on this device: <errors>` / `vectors: the volume shaders need a feature level 11 device (...): this device is below it, volumes are skipped` | Once per device and session. |
| `vectors: the volume shaders' precise arithmetic holds on this device (10 km from the origin: <e> units off)` / `vectors: the volume shaders' precise arithmetic does not hold on this device: object vectors far from the origin lose precision (about <n> px at 10 km for an object 10 units away in a 2600-pixel eye; <e> units off; an error-free sum's error gave <v>, wanted 1)` | Once per device and session, a few calls after the first call that hands volumes: the shaders' own two-float functions run on values that show a driver reassociating or fusing what `precise` forbids. The second line means objects far from the origin are less precise on this driver; near the origin nothing changes. |
| `vectors: the GPU cameras' precise arithmetic holds on this device (10 km from the origin: <e> units off)` / `vectors: the GPU cameras' precise arithmetic does not hold on this device: cameras far from the origin lose precision (their relative translation <e> units off at 10 km)` | Once per device and session, a few calls after the first call with GPU cameras: the cameras' shader's own `relative_view` on two views 10 km out. |
| `vectors: the GPU cameras' shaders need a feature level 11 device (...): this device is below it` | Once: GPU cameras are refused on a device below feature level 11 (their shaders are Shader Model 5, for `precise`). |

`[experiment] vectors_service_log=1` in the launch's ini adds a line every 90 calls per view and purpose with the
jitter, the clip shift, the head options' state and the gaps and out-of-step calls counted (off by default). An older
core has no entry: `sqvfr::vectors_offered` is false and `sqvfr::vectors_make` answers false without touching `out`.

### The upscaler service: the details

`sqvfr::upscale_*` (`host->upscale_start`, `_state`, `_jitter`, `_evaluate`, `_stop`, appended to ABI 1 on 2026-12-16)
run your views through NVIDIA DLSS (DLAA, or super resolution on a focus view drawn smaller) or AMD FSR (its native AA,
or upscaling). You find the views in your game and draw them with the jitter the core gives; the core does the
upscaler. Every fix for your own game (glass, lights, a TAA chain of the game's own, anything about its cars) stays
in your mod, around these calls: the service is the same for every game. On a core without the entries
`sqvfr::upscale_offered` is false and every wrapper answers false and leaves your structs as they were: draw as
without an upscaler.

**One convention for everything** (`mod_api.h` above `SqvfrUpscaleStart` has it in full):

- Views: 0-1 the eyes, 2-3 their focus views. One feature each.
- **Jitter**: the projection's sub-pixel jitter in the view's render pixels, x right, y down: the image is moved by it.
  Put it into your projection as the clip shift (2 jx / renderWidth, -2 jy / renderHeight), added to clip x and y
  (times w) after the projection; `upscale_jitter` hands you that shift too. The same convention as
  `SqvfrVectorsView::jitter`. The phase moves on once a frame, at the core's xrEndFrame.
- **Motion vectors**: `R16G16_FLOAT`, render pixels, x right, y down, from where a pixel's point is now to where it
  was in the frame before, both places **without** jitter (no jitter, and no jitter difference, in them). That is
  exactly what `vectors_make` with `SQVFR_VECTORS_UPSCALER` makes: pass its `motionTexture` as `motion`, origin 0, 0,
  and its `jitter` field is the jitter you gave it.
- **Depth**: `depthTerms` as for convergence and the vector helper, depth = a + b / distance in metres (the table in
  "Convergence: the details"). The core reads from them whether your depth is reversed (1 near) or ordinary, whether
  the far plane is infinite, and the near and far planes FSR asks for. A change of convention makes the feature again.
- **Frames**: the core's xrEndFrame is the frame boundary: live settings are taken there, the jitter's phase moves on,
  and a view's history counts frames evaluated one after the other. Call `upscale_evaluate` before your xrEndFrame of
  the frame the view belongs to, on the same thread. (A game whose xrEndFrame isn't on its drawing thread isn't served
  in this version; an entry for its own frame boundary can be appended.)
- **Sizes**: a new render or output size is taken once it has held 500 ms; the view is left as drawn meanwhile, with or
  without a feature made before (after a refusal too, and a return to an earlier size whose feature couldn't be made
  again waits the same), and one view's feature is made a frame. One exception: a focus view drawn at its full size
  right after its super resolution was refused (`renderScale` 1, the core's own answer) gets its DLAA at once. A render
  size that changes every frame (a game's own dynamic resolution) therefore stays as drawn: hold the size, or wait for
  the appendable optional largest render size (a feature made once at that size; 0 keeps today's behaviour).

**Each frame, per view, in this order**

1. `upscale_state`: whether it is on, and the size to draw at.
2. `upscale_jitter` with the sizes you will draw at and upscale to: true, draw with `j.jitter`; false, draw with none.
3. `upscale_evaluate` once the view is drawn, **whatever `upscale_jitter` answered**. False from `upscale_jitter`
   means "draw without jitter this frame", not "skip the evaluation": it is false on a view's first frame, after a frame
   without an evaluation, at a new size, mode or upscaler, and after a refusal or a failed evaluation, and it turns true
   the frame after an evaluation was done. A mod that calls `upscale_evaluate` only when the jitter is true never gets
   its first evaluation.

**What you hand over**

- `upscale_start(host, device, start)` once a session, with the game's `ID3D11Device`: `api` 0 (D3D11), `views` (bit n
  for view n: `0x3` the eyes, `0xF` the eyes and the focus views) and `colourRange`: `SQVFR_UPSCALE_COLOUR_HDR` (linear
  HDR, the scene before tone mapping: the upscaler's own exposure) or `SQVFR_UPSCALE_COLOUR_LDR` (already in 0..1).
  True: the service is yours for the session (on or off now, as the player's `[dlss] on` says). False: it isn't, one
  line says why; draw as without. Either way the headset menu offers its DLSS page for your game this session.
- `upscale_state(host, state)` each frame before you draw, `state.view` set: `on`, `upscaler`
  (`SQVFR_UPSCALE_DLSS` / `_FSR`), `renderScale` (1 for the eyes and DLAA; a focus view the player's focus mode, such
  as 0.5 at Performance: draw it at `sqvfr::upscale_render_size(outputSize, renderScale)` each way), `mipBias` (the
  player's texture sharpening: sample textures with it while the view is upscaled; 0 otherwise) and `jitterPhases`
  (written on or off). While off: `on`, `upscaler` and `mipBias` 0, `renderScale` 1. Any thread, cheap.
- `upscale_jitter(host, j)` each frame before you draw the view (above). Any thread.
- `upscale_evaluate(host, context, view)` once per view and frame, on the thread that draws with the game's immediate
  context, after the view's colour, depth and vectors are complete: `colour` and `colourRect` (x, y, width, height at
  the render size), `depth` and `motion` with the render rectangle's top-left in each (`depthOrigin`, `motionOrigin`),
  `output` and `outputRect` (any size at or above the render size: equal is DLAA / FSR's native AA, larger is
  upscaling), `depthTerms`, `jitter` as you drew it, `reset` 1 when the history must go (a camera cut, a teleport, back
  from a pause; the core also resets on its own after a frame without an evaluation and at every feature it makes or
  makes again), and `fovY`, the view's vertical field of view in radians (FSR asks; 0: 90 degrees, said once). Your
  depth may still be bound as the depth-stencil view: the core takes it off the output merger for its read and binds it
  back. True: the output rectangle holds the result. False: the output is untouched; show the view as drawn (or
  stretched, for a focus view drawn smaller). (On x64 `SqvfrUpscaleView` has 4 bytes of padding after `view`: unused.)
- `upscale_stop(host, context)` at your session's end, on the thread that draws with the game's immediate context.
  `context` is the start's `api`'s context (D3D11: the immediate context of the device you started with); null, or a
  context of another device (one line says so), and the core uses that device's own immediate context. A new device
  (the game made its device again) needs `upscale_stop`, then `upscale_start` with the new one. Not called, the core
  does the same at the session's end on its own, on the thread that ends the session (the core's own DLSS is shut down
  there too).

**The format contract** (anything else is refused with a line naming the texture's size, format, samples and bind
flags): every input a single-sample `ID3D11Texture2D` on the context's device. The colour bound as a shader resource
in a typed format other than sRGB (an sRGB colour isn't taken in this version); the depth bound as a shader resource,
`R32_FLOAT` or a typeless depth format (`R32_TYPELESS`, `R24G8_TYPELESS`, `R32G8X24_TYPELESS`, `R16_TYPELESS`); the
vectors `R16G16_FLOAT` (copied, so no binding is needed); the output single-sample, default usage, in the colour's
format family (the same typeless group: an `R16G16B16A16_FLOAT` colour into an `R16G16B16A16_*` output), and it may be
the colour texture itself (the result lands over the view in place). Every rectangle inside its texture. NGX and FSR
take whole textures, so the core copies your depth (through a small draw: a depth-stencil texture can't be box-copied)
and vectors (and, under FSR, the colour) into its own at the render size, and the result back into your output
rectangle. Under DLSS the colour is read where it is, and NGX writes the core's output texture in the colour's format
as a typed unordered-access texture: a colour format the device can't write that way is refused up front under DLSS,
the line naming the format (`R16G16B16A16_FLOAT`, `R11G11B10_FLOAT`, `R10G10B10A2_UNORM`, `R8G8B8A8_UNORM` and, where
the device has it, `B8G8R8A8_UNORM` work). Under FSR the format goes to AMD's runtime, which says itself whether it
takes it (a refusal is that view's feature line).

**What the core does**: picks the upscaler and logs why: DLSS where the player's `[dlss] upscaler` is `dlss` and the
GPU is NVIDIA's; FSR where the player asks for it, or where DLSS can't run (not an NVIDIA GPU, NGX refusing to start,
a build without NGX). It makes a feature per view at its sizes, mode, the player's preset (the eyes' `eye_preset`, the
focus views' `focus_preset`; NGX's default for the mode where the DLL lacks one), the FSR version and the depth's
convention, and makes it again when any of them changes: sizes as above, a change of the player's settings once they
have held 500 ms (texture sharpening alone at once). A focus view whose super resolution can't be made goes to DLAA
until the focus mode, the upscaler or `on` changes (`renderScale` 1, said).

The player's `[dlss]` settings drive it, live: `on`, `upscaler`, `focus_scale`, `focus_preset`, `eye_preset`,
`texture_sharpening`, `fsr_version`, and `folder` (another `nvngx_dlss.dll`, read at the start). Its other keys (the
light glow, the cars' motion) are other games' and change nothing here. They are each game's own (the launcher keeps a
copy per game). Both places below offer only these controls.

**Declare the service in `mod.json`**: a game whose mod calls `upscale_start` sets `"upscaler": true` in its `features`
(section 7). The launcher can't know otherwise, before the launch, that the game uses it: with the key it shows the DLSS
card (FSR's on a PC without an NVIDIA RTX card) on the game's Picture tab, and the game's first settings copy starts
with DLSS off (the default; players turn it on per game) instead of as another game left it. Without the key,
`upscale_start` still works, and the log says once `upscale: <modId>: the game <id>'s mod.json doesn't declare
"features": {"upscaler": true}: ...`. With a `layout.json` of your own, list the core cards `dlss` and `fsr` on a page
as well (a layout shows only the cards it names; without a layout, the default list has both): the launcher shows
whichever of the two fits the player's PC.

**The headset menu's DLSS page** shows for your game once your mod has called `upscale_start` this session, whether the
start was done or not: after a start that failed (`[dlss] on=1` but no upscaler could start) the player can still turn
DLSS off or pick the other upscaler there. While no upscaler runs, its changes are only saved; your next `upscale_start`
(a later session, or one you call again) takes them. It stays offered across an `upscale_stop` followed by a start in
the same session (a device change), and goes at the session's end.

Within the core, NGX and FSR have one user: the service, or Sim-QVFR's own DLSS for the games it runs itself (those
games never run beside a mod's game in one process). Whichever starts second is refused with a line naming the other,
and neither shuts the other's down. It works with its D3D11 hooks bypassed (NGX's and FSR's starts, its per-frame work
and its shutdown too: your observers see none of its calls), never waits on the GPU, keeps no reference on your textures
after a call, and puts the context's state back after an evaluation. Put back: the input assembler (layout, topology,
vertex and index buffers), the vertex, pixel and compute shaders with their class instances and, for those three stages,
constant buffers 0-13, shader resources 0-31 and samplers 0-15, the compute UAVs 0-7, the geometry, hull and domain
shaders (without class instances: only a game using class linkage on those stages would notice), the output merger's
targets, depth view, UAVs, blend state with its factor and mask, depth-stencil state with its reference, the rasterizer
state, viewports, scissors and the predicate (set off for its work). Not touched: stream-output targets; the geometry,
hull and domain stages' constant buffers, resources and samplers; shader resource slots 32-127. Everything is let go at
`upscale_stop` or the session's end: the features released, NGX and FSR shut down (also after a start of theirs that
failed, so a later session in the same process tries again).

**What stays in your mod**: finding the views, their colour and depth in your game, and where the scene is complete;
drawing with the jitter (your projection, your way); your game's vectors, or `vectors_make`'s; every fix for your
game's artefacts and every tuning value, in your settings. Section 11 has the upscaler's own pitfalls a mod meets: a
game that resolves its scene two ways, a focus mask's hole in the inputs, a target still bound when you read it.

**Driven by the player's switch**: the service is the player's `[dlss] on` at your `upscale_start` and live after it.
A mod that starts it only when the launch's `[dlss] on` is 1 (reading the launch's ini, `host->ini_path`) costs nothing
in a game played without it; one that starts it always lets the player turn it on live from the headset. Either way,
when your game can't feed the service on a setup (its anti-aliasing off, a resolve you don't recognise), stop it with
`upscale_stop`, say so in one log line, and draw as without it: never a picture half upscaled.

**Not in this version** (each can be appended as an optional input whose default is today's behaviour): moving
objects' own motion (object slots), half-size vectors, a bias / reactive mask, an exposure scale, a largest render size
for dynamic resolution, D3D12 games, DLSS-NR, a frame-boundary entry for a game that ends frames on another thread.

**The log lines** (in the game's session log):

- `upscale: <modId>: started: views <list>; colour <range>; [dlss] on=<0|1>, ...; jitter <n> phases`: `upscale_start`
  true, with the player's settings; ends `; off now (...)` when it is off.
- `upscale: <modId>: not started: <why>`: `upscale_start` false, the one line: api, no views, a second start, NGX and
  FSR held by the core's own DLSS views, a build without NGX and FSR, or `no upscaler could start: <why>`.
- `upscale: <modId>: <NVIDIA DLSS|AMD FSR> runs the views (<why>)`: Which upscaler, and why (the player's `upscaler`, or
  `AMD FSR where DLSS can't run: ...`).
- `upscale: <modId>: no upscaler runs: <why>: the views left as drawn until the settings change`: Later in the session
  (a live change), neither could start.
- `upscale: <modId>: view <n>: feature made in <ms> ms: <w>x<h> to <ow>x<oh> (<mode>), ...`: A feature made; `remade ...
  (<what> changed)` when made again. The milliseconds are the hitch.
- `upscale: <modId>: view <n>: its feature at ... couldn't be made (<NGX|FSR> 0x<code>): ...`: NGX or FSR refused those
  sizes and settings; not tried again until they change.
- `upscale: <modId>: view <n>: the core's textures for its feature at ... couldn't be made on this device (...)`: Its
  own copies couldn't be made (memory, or the output's format): not tried again until they change.
- `upscale: <modId>: super resolution on the focus views off until the settings change: ...`: A focus view's upscale
  couldn't be made: their render scale is 1.
- `upscale: <modId>: view <n>: a new size <w>x<h> to <ow>x<oh>: left as drawn until it holds 500 ms`: A new size
  settling.
- `upscale: <modId>: view <n>: refused: <why> (<n> refused so far)`: `upscale_evaluate` false, the output untouched:
  when the reason changes and every 1000th.
- `upscale: <modId>: view <n>: the evaluation failed (<NGX|FSR> 0x<code>; <n> failed so far): ...`: NGX or FSR failed
  the evaluation (the first five, then every 1000th).
- `upscale: <modId>: settings taken at the frame boundary: [dlss] ...`: The player changed the DLSS page; `off (the
  player's [dlss] on=0): ...` when turned off.
- `upscale: <modId>: view <n>: no fovY handed over: AMD FSR is told 90 degrees`: Once per view under FSR.
- `upscale: <modId>: upscale_stop's context isn't of upscale_start's device: ...`: `upscale_stop` got another device's
  context: the start's device's own was used.
- `upscale: <modId>: view <n>: <e> evaluated, <f> failed, <r> remade, <x> refused, ...`: Each view you declared, at
  `upscale_stop` or the session's end, then `stopped (...): features released, ...`.

`[experiment] upscale_service_log=1` in the launch's ini adds a line every 90 evaluations per view (its feature, the
jitter, whether the history was kept, the near and far planes, fovY, the frame time and the counters); off by default.

**With frame generation**: the same `vectors_make` serves both, one result per purpose: ask
`SQVFR_VECTORS_UPSCALER` for `upscale_evaluate` and `SQVFR_VECTORS_FRAMEGEN` for `framegen_view`. Hand frame
generation the jitter you drew with (its `jitter` field), as before.

### Frame generation: is it running?

The game's session log says once, and again whenever it changes, whether Sim-QVFR's frame generation runs and why not.
The lines a mod's author meets:

| The line | What it means for your mod |
| --- | --- |
| `framegen: on (2x: ...)` | Running: your vectors are in use. |
| `framegen: off` | The player has it off. `sqvfr::framegen_wanted(host)` is false: draw no vectors. |
| `framegen: off (this game's mod delivers no motion vectors yet)` | `framegen_caps` isn't answered, or its `vectors` is 0 (also: a mod built before these entries, or a core older than them). On the D3D12 multi-view path with `framegen` 1 in its start: no eye copied within 90 frames yet (the per-second `d3d12 multiview: framegen: last second: ...` line says why). |
| `framegen: off (not QVFR composed by the layer)` | The launch isn't composed by the layer's D3D11 compositor (QVFR off, or a path it doesn't compose). |
| `framegen: off (native quad views: the runtime composes the views)` | The headset's runtime composes the four views itself. |
| `framegen: off (the game waits for frames on another thread than it ends them; ...)` | Your game calls xrWaitFrame on one thread and xrEndFrame on another. The D3D11 compositor can't generate frames for it today: nothing a mod can change. |
| `framegen: off (the game chains structures into xrWaitFrame)` | The game passes its own extensions to xrWaitFrame, which the core's pacing can't carry: nothing a mod can change. |
| `framegen: off (turbo mode is on)`, `(VectorXR frame generation)` | Another feature owns the frame pacing: the player's choice, nothing for the mod. |
| `framegen: Automatic at the full rate (...)` | Automatic 2x: the game holds the headset's refresh, so nothing is generated right now. |
| `framegen: off for this session (the generated frames failed at the runtime)` | The runtime refused the generated frames: report it to Sim-QVFR with the log. |

With it on and a frame still repeated: `framegen_view` answered 0, or `fresh` 0, for that frame (the core then shows
the real frame twice instead of a generated one).

## 6. The ABI rules

- **C only across the boundary.** `mod_api.h` is plain C. `mod.hpp` is a header-only C++ wrapper that builds the C
  table from a class. Don't pass C++ types, STL containers or exceptions through the table.
- **One export:** `sqvfr_mod_entry(const SqvfrHost* host)` (`extern "C" __declspec(dllexport)`, as the examples
  have it). Check `host->abi == SQVFR_ABI_VERSION`. Pick the game from `host->gameId` and return a table whose `gameId`
  is that game. Return null to refuse; log why first.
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
  loading in every later Sim-QVFR that has ABI 1; a newer core's appends are there for you once you rebuild. Appends
  are marked "Appended to ABI 1 (date)" in `mod_api.h`: an older core never calls a mod entry appended after it (it
  answers that entry's default), so a mod whose game needs one sets `minSimQvfr` (README section 8; `2.0.0` for the
  2026-12-01 focus-view entries).
- **One mod per game, one game per process.** The callbacks you give the host (D3D11 observers, the hang watch) are
  the one mod's. The observers are plain functions with no user pointer: keep your mod in a static (the demo's
  `DemoMod::self`).
- **Static C runtime.** A mod is loaded with only its own folder and System32 searched for DLLs, so link the runtime
  in. `sqvfr_add_mod` does this for you.

**The host's services** (`SqvfrHost`, core to mod; `mod_api.h` has each in full). Read one only where `host->size`
covers it; `mod.hpp`'s helpers do that for the ones they wrap.

| Service | What it gives you |
| --- | --- |
| `gameId`, `modId`, `flags` | The game this process is, your mod's id, and `SQVFR_HOST_DEV_BUILD` when the core is a development build. |
| `log`, `log_debug_on` | A line into the game's session log (`SQVFR_LOG_INFO`, or `SQVFR_LOG_DEBUG` for Detailed logs launches only); whether debug lines are written. |
| `ini_path`, `log_dir`, `captures_dir`, `core_dir` | The launch's ini (the game's settings copy for this run), the session log's folder, the folder for diagnostic images, and the core's own folder (where the NVIDIA and AMD runtime DLLs it ships sit). Never null. |
| `mod_setting` | One of your `settings.json` values as text (`sqvfr::setting_on`, `setting_choice`, `setting_float`, `setting_int` wrap it). |
| `d3d11_hooks_install`, `_uninstall`, `_rescan`, `_bypass`, `_installed`, `_retarget` | The game's D3D11 immediate context observed (the next table). `_installed`: whether hooks are in. `_retarget`: observing moves to another immediate context, for a game whose OpenXR session and renderer use two devices (your `other_targets` observer sees the binds there first). |
| `multi_view_shaders_*`, `nvapi_*` | The multi-view shader service and NVIDIA's two views per draw (section 2, "Multi-view from the SDK"). `multi_view_shaders_option` and `_count` serve Sim-QVFR's own games' extra twins and counters: leave them. `multi_view_shaders_slots` (appended): the slots the twins read their remap from, before the install. `nvapi_query` says what the device supports (`xyzw` 1 is what the twins need); `nvapi_status_name` turns a status into text for your log. |
| `view_rect` | Where each of the four views sits in your target (`sqvfr::view_rect`). |
| `view_rect_in_image` | Appended after ABI 1 froze. Separate views with room beside each eye (`qvfr_separate_views` with the multi-view layout): where each view sits inside its own eye's image, the eye at the top-left and its focus view beside it, at the launch's or the live sizes (`sqvfr::view_rect_in_image`; false for any other layout, or from an older core). |
| `compare_regions` | Appended after ABI 1 froze. A diagnostic: two regions of the game's D3D11 textures (any of its colour formats, MSAA resolved, B resampled to A's size) compared without stalling, one line in the session log a few frames later: the best alignment, the brightness ratio, the cell median ratio and the share of cells that differ beyond it (`sqvfr::compare_regions`; call it with no texture once a frame while compares wait, `sqvfr::compare_regions_poll`). |
| `compare_result`, `save_region` | Appended after ABI 1 froze. `compare_result`: a compare's numbers back to the mod (`sqvfr::compare_result`, a sized `SqvfrCompareResult`: alignment, brightness, cell median, differing share, and each region's luminance mean and 10th/50th/90th percentiles), the oldest per tag, so the mod can log its own verdict. `save_region`: a developer's diagnostic, never on by default: a region of a game texture as a PNG in the captures folder, at most 1024 pixels, without stalling (`sqvfr::save_region`; written at a later poll, the log names the file). Both false from an older core. |
| `texture_widen`, `texture_widened` | Appended after ABI 1 froze. The game's multisampled targets of one size made wider at their creation (section 2, "Room in the game's own targets"); a texture's asked and real sizes. Both false from an older core. |
| `focus_mask_mesh` | Appended to ABI 1 (2026-12-12). The focus mask's triangles for your focus view's size, from the area and margin `qvfr_set_focus_mask` gave you with `qvfr_set_focus_visible`'s four values in `area.visible`, and the share of the view's texels they cover (`sqvfr::focus_mask_mesh`; section 5, "Focus mask and corner radius"). Ask when an input changes, not every frame (the core keeps the last few meshes, so the wrapper's count-then-fill builds one). Any thread; a brief lock. Logs `focus mask mesh (<modId>): asked for <shape>, margin <n> texels, a <w>x<h> focus view: <v> vertices (<t> triangles), <p>% of its texels saved` for a set of inputs not among the last few asked (32 lines a process). 0 and an empty mesh from an older core (`sqvfr::focus_mask_mesh_offered` false): draw no mask. |
| `vectors_make` | Appended to ABI 1 (2026-12-12). The vector helper: one view's motion vectors made by the core from its depth and its camera of this frame and the frame before, into the core's own textures (`sqvfr::vectors_make`, `sqvfr::framegen_view_from`; section 5, "The vector helper: the details"). Once a frame per view and purpose, on the thread that draws with the game's immediate context. Logs `vectors: <modId>: view <n> (<purpose>): ...` at the first call and each change, `... refused: <why>` when it can't. 0 from an older core (`sqvfr::vectors_offered` false): make your own vectors or report none. Appended to its structs (2026-12-16): moving volumes (`SqvfrVectorsView::volumes` to `volumeMatrixCount`, `SqvfrVectorsVolume`, `SqvfrVectorsOut::volumesTaken` to `volumesThroughParent`); a core built before them ignores them and leaves the counts 0. |
| `upscale_start`, `upscale_state`, `upscale_jitter`, `upscale_evaluate`, `upscale_stop` | Appended to ABI 1 (2026-12-16). The upscaler service: your views through DLSS or FSR by the player's `[dlss]` settings (`sqvfr::upscale_*`; section 5, "The upscaler service: the details"). `_state` and `_jitter` from any thread; `_evaluate` once per view and frame on the thread that draws with the game's immediate context. Logs `upscale: <modId>: ...`. False from an older core (`sqvfr::upscale_offered` false): draw without an upscaler. |
| `d3d12_multiview` | Appended to ABI 1 (2026-12-20), experimental. The D3D12 single-pass stereo to four views service's table (section 2, "D3D12 single-pass stereo to four views"). Null or beyond `size` from an older core: not offered. |
| `gpu_load_latest` | The GPU's load in percent: its busiest engine and this game's share (`valid` 0 before the second sample). |
| `hang_watch_on_fire` | Your function called when the hang watch fires, before its dump. |
| `eye_off` | The player's one eye off (the `eyeOff` feature): -1 both on, 0 the left off, 1 the right. |
| `qvfr_off`, `qvfr_off_test` | The "Sim-QVFR is off" notice and its test switch (section 5). |
| `fixation_*` | Convergence's depth reader (`sqvfr::Fixation`; section 5). |
| `framegen_wanted` | Whether frame generation wants your vectors this launch (`sqvfr::framegen_wanted`). |
| `extension` | Sim-QVFR's own mods' services by name. A community mod gets null for each, and the log says `mod: <id> asked for <name>: refused: ...`. |

**The D3D11 observers** (`SqvfrD3D11Observers`, given to `d3d11_hooks_install` with the `SQVFR_D3D11_*` bits of the
calls you want). Each is null or a function of yours, called on the game's drawing thread before the game's call goes
on, unless it says after. Ask only for what you use: every observed call costs the game a little.

| Observer | When, and what it may do |
| --- | --- |
| `targets` | The game binds render targets (OMSetRenderTargets, and that half of ...AndUnorderedAccessViews). Watch only: how you find the eye pass. |
| `draw` | Before any draw: which kind, its vertex or index count and instance count. Watch only. |
| `draw_replace` | The four direct draws, after `draw`. Answer 1 when you drew in the game's place (the game's own call is then dropped); 0 lets it go on. The demo draws each draw twice here. |
| `draw_after`, `draw_call_after` | After a draw went on: put back what you changed before it. `draw_call_after` has every argument (DrawAuto and the indirect draws too), to make the draw again. |
| `viewports`, `scissors` | Filters on RSSetViewports and RSSetScissorRects: the game's array in `in`; answer 1 to pass `out` on instead (you fill `count` entries), 0 to leave the game's. |
| `constant_buffers` | A filter on VSSetConstantBuffers1 / PSSetConstantBuffers1 (`pixel` 1): answer 1 to pass `out`'s buffers instead of the game's. |
| `bind` | A binding before it goes on, watch only: the constant buffers of any stage, the PS and CS shader resources, and ClearState (count 0). For a mod that keeps its own copy of what is bound. |
| `unmap`, `map_before`, `map`, `update` | The game fills a buffer: before Unmap (it just wrote the resource), before Map, after Map succeeded (where it will write), before UpdateSubresource. How you read cameras out of constant buffers without touching the game's memory by address. Never read back from memory the game mapped write-only (WRITE_DISCARD, WRITE_NO_OVERWRITE): it is write-combined, and reading it cost most of a game's main thread on AMD GPUs while NVIDIA's showed nothing. `update`'s `data` is ordinary memory and safe to read. |
| `resolve`, `resolved` | ResolveSubresource, before and after (the destination then holds the resolved image). |
| `execute` | ExecuteCommandList, before it runs. The calls d3d11 replays from the list are observed too. |
| `dispatch`, `dispatch_replace`, `dispatch_after` | Compute: before Dispatch and DispatchIndirect; answer 1 from `dispatch_replace` when you dispatched in the game's place; after either. |
| `clear_target`, `clear_depth` | Before ClearRenderTargetView / ClearDepthStencilView. |
| `other_targets` | A target bind on another immediate context than the observed one (`d3d11_hooks_retarget` moves to it). Deferred contexts aren't reported. |

**Mod entries the feature table doesn't name** (`SqvfrMod`; each explained at its entry in `mod_api.h`):

| Entry | When you need it |
| --- | --- |
| `attaches_action_sets` | Answer 0 for a game that uses no OpenXR input (it never calls xrAttachSessionActionSets): the core then attaches its own gaze and menu actions at xrBeginSession. Left at the default (1) in such a game, the core's gaze and menu actions are never attached. The log tells you which it is: `gaze: attached alone (the game attached no action sets)` is right for 0; `gaze: the game attaches <n> action set(s) of its own after the layer attached its gaze alone ... (GameAdapter::attaches_action_sets is wrong for this game)` means answer 1. |
| `observes_d3d11` | 1 to get `d3d11_session` (the game's device) even when the core doesn't compose your game: a mod that only watches. |
| `visibility_mask_taken` | A notice: the game fetched a view's hidden-area mesh, which fits the FOV located then. A game that bakes it into screen space has a mask for that FOV only: with the view crop or live changes, check the mask still fits. |
| `qvfr_set_focus_visible` | Live: the part of the focus box the headset shows (left, top, right, bottom shares). Skip drawing the rest. |
| `qvfr_dlss_held` | Answer 1 while the game's own DLSS keeps the views at their launch sizes: live resolution then waits for the next launch. |
| `qvfr_eye_extent` | With `qvfr_separate_views`, on a frame your atlas has no four views for (a menu): the part of each eye's image that was drawn. |
| `shows_overlay`, `live_view`, `qvfr_set_look` | For a game whose QVFR runs through none of the core's compositors (it composes its own box) but should still have the overlay and headset menu: the menu's sizes come live through `live_view`. |
| `framegen_paced_d3d12` | (appended to ABI 1 on 2026-12-29; an older core ignores it) A D3D12 game: answer 1 to let the core pace its frames with a presenter and a queue of its own, the D3D12 twin of Le Mans Ultimate's paced engine, when the player sets `[experiment] framegen_engine_d3d12=paced` (default `core`: nothing changes). Answer it only if your game calls xrBeginFrame, xrEndFrame and the swapchain image calls from one thread at a time (xrWaitFrame may come from any) and its binding queue is a DIRECT one. What the core does: the runtime gets your device with the core's own DIRECT queue in the session binding; your game draws into stand-in images (committed textures on your device, in RENDER_TARGET, or DEPTH_WRITE for depth, after xrWaitSwapchainImage as OpenXR promises); its xrWaitFrame is held to half the headset's refresh and its second picture is your frame's eyes moved on along the motion vectors and depth your mod hands the core (`[experiment] framegen_paced_picture=paced`, the default; the same `framegen_view` entries as the core engine; `framegen_mode=interpolate` gives Picture Perfect), or each frame is shown twice (`framegen_paced_picture=copy`). While no picture can be made for 30 frames in a row (no composed eyes, no vectors) or the warp broke, your game runs at its own rate (`framegen paced d3d12: waiting for the mod's motion vectors; the game at its own rate (the last frame: <why>)`), and back at 2x after 3 frames with their inputs. `framegen_automatic` works as for the D3D11 engine (`framegen paced d3d12: automatic: to the full rate: ...` / `... to 2x: ...`; once a second `... automatic: <s> s at 2x, <s> s at the full rate, <n> changes; the game's need, <n> frames: CPU <avg> / <max> ms, GPU <avg> / <max> ms (average / longest; not known in <k>, counted as the interval), the full rate under <limit> ms; split threads <n> (each thread's own work, longest: waiting <w>, rendering <r> ms)`); its GPU time is the GPU's load over the frame's interval; its CPU need leaves out the core's own holds (xrWaitFrame's pace, xrBeginFrame's and xrWaitSwapchainImage's wait for a free stand-in), and on split threads it is the largest of the waiting thread's own CPU time, the rendering thread's own time and the interval less the larger of the two threads' holds (`... automatic: split threads (the game waits on <t>, ends on <t>) ...`, once; the per-second line then adds each figure). For a game whose frames take longer than they should at 2x, `[experiment] framegen_paced_d3d12_frame_trace=1` at the launch (off by default; it only measures, every call passes through; `=2` at the launch also hooks DXGI's Present, untested so far) writes once a second `framegen paced d3d12: frame trace, <n> frames: wait return to begin call <ms> ms, wait return to first submit <ms>, ..., the frame before's GPU done to this begin <ms>; ...; its frames in flight at its begin <n> (...)` (a small, steady 'GPU done to this begin' is a game whose CPU waits for its own GPU work), with 2 names each desktop chain the game presents to once, and dumps 64 frames when the key's value changes live to another value than 0 (1 to 3, say). A lasting change of the headset's refresh (2 s) starts the pace over: `framegen paced d3d12: the headset's refresh changed: ...`; a change to 2x or 3x the period (what a runtime also reports while it shows the frames every other refresh) only if the game enabled XR_FB_display_refresh_rate and the runtime says so, else `... taken for frames shown every other refresh (...), the pace kept`. Launched with `framegen_mode=copy`, your mod makes no vectors that launch: switched live to a moving mode the game runs at its own rate (`... (framegen_mode was copy at launch: the mod makes no vectors until the game restarts)`). A picture that can't be made (inputs missing, too late in the refresh, the warp not ready, an eye not drawn) keeps the one before, or shows a new frame as drawn: `framegen paced d3d12: picture: ...` once for each reason, and `framegen paced d3d12: pictures: moved on <n> ...` each second counts them. Your queue gets one Signal per frame and never a Wait (with paced pictures also a copy of your own vectors and depth before that Signal, if they are not the core's rings). A frame you end with no layers while the runtime asks for pictures (loading, a blank screen) is shown empty, as without the core; while the runtime asks for none the picture before stays. Write or release only after `xrWaitSwapchainImage` returns `XR_SUCCESS`. On `XR_TIMEOUT_EXPIRED`, wait again on the same acquisition. After a second the core can drop an unsent frame (`... handed out (XR_SUCCESS) ...`) only when its end, copy reservation and GPU read no longer block reuse. A wait over two seconds, including an infinite wait, can return `XR_ERROR_RUNTIME_FAILURE` at the two-second safety limit (`... image not handed out`). Leave the image untouched on failure. The log: `experiment: framegen engine d3d12 paced, its picture: copy (each frame twice)` or `... paced (...)` (the only engine line such a game's log has); `framegen paced d3d12: memory at the start: <each swapchain the layer will make, WxH x images, MB, the parts it can't know marked "a guess">; the game's other swapchains not known (a guess: none); <n> MB planned, <f> MB free (85% of the budget <b> MB less <u> used): fits`; `framegen: engine paced d3d12 runs this session`; `framegen paced d3d12: session on our own queue ...`; per swapchain `framegen paced d3d12: memory: WxH, <k> stand-ins <x> MB (format <f>, <t> bytes a texel; the start's guess 4); ours <y> MB against <n> MB planned at the start (+d%)` (the start can't know your formats: an FP16 eye target takes twice the guess; each swapchain's own check uses the device's real size); and once a second `framegen paced d3d12: ...` with the game's frames, the refreshes and `game queue waits 0`. Not enough at the start: `... : not enough`, then `framegen: off for this session: not enough graphics memory for frame generation (the density stays as it is)`: today's engine runs, without frame generation. Past the limit later, at a swapchain: `framegen paced d3d12: memory: the stand-ins of WxH (<x> MB) would pass 85% of the budget ...: frame generation off for this session, the density stays as it is; this and later swapchains one stand-in each; still used by ours: <y> MB`: the game runs at its own rate, every frame still shown, and your xrCreateSwapchain never fails for it, unless not even one stand-in can be made: then `framegen paced d3d12: memory: not even one stand-in of WxH could be made: the game's xrCreateSwapchain gets XR_ERROR_RUNTIME_FAILURE; the session runs on our queue and can't go back to the core engine`. AC Evo and other large games are often near the card's limit: expect the one-stand-in case in play. Another session it can't run (the runtime refuses the queue, not composed by the layer, turbo, VectorXR) says `framegen: engine paced d3d12 can't run this session (<why>)` and runs as before. **What a D3D12 mod hands over for paced pictures** (`framegen_paced_picture=paced`): the same `framegen_view` answers as for the core engine, views 0-1 (and 2-3 for focus views), with `motion12` / `depth12` textures resting in `motionState` / `depthState`, `fresh` for the frame being submitted. Textures of the core's own input rings (the multi-view service's) are read in place and leased until our queue has read them. Your own textures are copied at your xrEndFrame, on your queue, into one of 3 slots of the core's, before that frame's one Signal: barriers and copies only, never a Wait on your queue, and never a wait on the CPU (with no slot free the frame is shown as drawn, counted). A source the core can't copy (a depth-stencil texture, MSAA, smaller than the size you name) is refused with `framegen paced d3d12: picture: view <v>'s vectors or depth (<w> x <h>) are neither the core's rings nor a texture the engine can copy (a depth-stencil, samples, too small): no generated frames from them`: hand a plain copy of your depth then. Your textures must stay valid and unchanged until your next xrEndFrame (the copy runs on your queue in order). The log: `framegen paced d3d12: picture: first frame with its inputs: eyes WxH, vectors WxH (copies of the mod's own textures | the core's rings, leased), focus views ...`; once a second `framegen paced d3d12: picture, <s> s: game frames <n>, inputs complete <n> (leased <n>, copied <n>, copies not made <n>) ...`; a frame without its inputs `framegen paced d3d12: picture: a frame shown as the game drew it, the first for this reason: <reason>`; no free slot `framegen paced d3d12: picture: a copy of the mod's own vectors and depth not made (...)`; an exception in your `framegen_view` (or the core's picture code) turns generated pictures off for the session, every frame shown as drawn, the game never blocked: `framegen paced d3d12: ERROR: an exception in the picture (...)`. |
| `session_created`'s `probed`, `early_start`, `own_qvfr`, `loads_cheeky`, `swapchain_acquired`, `swapchain_releasing`, `swapchain_destroyed`, `adjust_frame_end`, `extension` | First-party: they serve one of Sim-QVFR's own games. Leave them at `sqvfr::Mod`'s defaults. |

**Lifecycle: the order the core calls you in.**

1. `sqvfr_mod_entry`, once, when the game's process first reaches OpenXR. Your table lives for the process.
2. The queries (`has_qvfr`, `qvfr_eye_columns`...), at the launch's start and again later: answer the same each time.
   `focus_images` is asked once here, when the launch runs QVFR.
3. `instance_created` at xrCreateInstance: check the game build, log your line.
4. `qvfr_start`, right after, when `has_qvfr` is 1: QVFR's launch settings. 0 refuses (call `host->qvfr_off` first):
   the game is then offered the headset's own eye size at step 5, as without Sim-QVFR (the log's `qvfr off: the game
   is offered the native eye size`).
5. `views_offered` at xrEnumerateViewConfigurationViews: the eye image size the core offered. `host->view_rect`
   answers from here on.
6. `session_running(0)`, then `session_created`, then `d3d11_session` with the game's device (a D3D11 game, when the core composes it or
   `observes_d3d11` is 1; AddRef what you keep): install your D3D11 hooks here.
7. `session_running(1)` once xrBeginSession succeeded.
8. Every frame: `qvfr_note_views`, `qvfr_set_fixation_aim`, `qvfr_set_gaze`, `qvfr_jitter_views` at xrLocateViews; your observers while the game
   draws; at xrEndFrame `frame_end`, `qvfr_frame_end`, the core taking your frame record (`qvfr_take_frame`; with the
   D3D12 compositor, earlier, when the game releases its eye image), then any live change (`qvfr_set_live`,
   `qvfr_set_live_layout`, ...). With `qvfr_separate_views`, xrEndFrame also asks for your atlas
   (`qvfr_views_atlas_rects`, else `qvfr_views_atlas`) and, right after it on the same thread, `qvfr_ui_mask`. With
   frame generation on, the core asks `framegen_view` for each view it warps while it composes, in that same
   xrEndFrame (`framegen_caps` comes at xrWaitFrame).
9. `session_running(0)` and `session_destroyed` at xrDestroySession: uninstall your hooks, release the session's
   objects. A game may create another session in the same process: steps 6-9 again.

**Threads.** Table entries are called on the threads the game makes its OpenXR calls on (xrCreateInstance,
xrLocateViews, xrEndFrame). Don't block in them. In many games xrLocateViews and xrEndFrame aren't on the thread that
draws, so anything an entry hands to your D3D11 observers crosses threads: make it atomic or lock it (the demo's
`focusX_` and `tan_`). The observers run on the game's drawing thread, before its call goes on. D3D11 calls you make
from inside an observer go straight to D3D11 and aren't observed (the demo's draw into the focus view does this). Your
own D3D11 calls anywhere else on a hooked context need `host->d3d11_hooks_bypass(1)` before and `(0)` after.

**The D3D11 hooks.** One observer set per process. `d3d11_hooks_install` answers 0 when hooks are already installed
(or there's no context), and the log says why: uninstall in `session_destroyed` before installing again. Never call
`d3d11_hooks_uninstall` from inside an observer. Call `d3d11_hooks_rescan` once a frame (in `frame_end`).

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

The **mod id** (`"id"` at the top) names your mod: its `mods\<id>\` folder, its DLL (`sim-qvfr-<id>.dll`), its settings
section `[mod_<id>]` and its zip. The **game id** (in `games`) names the game: the rail, its Game tab, its logs folder
(`games\<game id>\`), and `host->gameId`. They may be the same (the demo's are). `description` (optional, up to 300
characters) is a line about your mod, shown with it where Sim-QVFR lists mods.

Two keys give your game its look in the launcher: `accent` (`"#rrggbb"`, its tab's colour until the player picks one)
and `icon` (a PNG in your mod's folder, up to 1024 x 1024 and 1 MB). Its Game tab then opens with your mod's card:
the icon, "Mod by <author>, v<version>" and your `source` link.

The `features` flags (all false unless you set them) decide what the launcher, the headset menu and the core offer
for your game. Turn one on only once your mod supports it:

| Flag | Offers |
| --- | --- |
| `liveResolution` | resolution changes while playing, and the headset menu's Auto-fit to headset rate (else: at the next launch, no Auto-fit) |
| `helmet` | the helmet overlay |
| `fovCrop` | the view crop |
| `sharpening` | CAS sharpening and colour correction (the core's compositor applies them; a mod composing its own box gets them in `SqvfrLiveView`'s `sharpness` and `grade`, since 2.0.1) |
| `focusMask` | the focus mask (pixels outside the focus shape skipped) |
| `eyeOff` | one eye off, for a player who sees with one eye (`host->eye_off` says which) |
| `multiView` | NVIDIA multi-view rendering |
| `layerMultiView` | multi-view through the D3D11 layer alone (each eye's pass draws its focus view) |
| `upscaler` | your mod uses the upscaler service: the DLSS (or FSR) card, the game's first settings copy with DLSS off (section 5; 2026-12-16) |

**`image`** says how the core offers the game its views. Answer the matching query in your mod as well: the core
follows the queries, and the launcher uses `image` to show the right eye size. When they disagree, the launcher shows
the wrong size.

| `image` | The eye image the game gets | Your mod answers |
| --- | --- | --- |
| `doubleWide` (default) | one double-wide image, the four views side by side | nothing (the defaults) |
| `eyeColumns` | each eye taller: its outer view on top, its focus view under it (the demo's `views.png`) | `qvfr_eye_columns` 1 |
| `oneViewSize` | eye columns with all four views at one size (instanced layers in one viewport) | `qvfr_eye_columns` 1, `qvfr_one_view_size` 1 |
| `separateViews` | each view an image of its own; the mod builds an atlas of the four | `qvfr_separate_views` 1, `qvfr_views_atlas` |

`host->view_rect(view, width, height)` gives each view's pixel rect for whichever you chose.

**`launchExe`** (optional) is the file the launcher starts, in `exeFolder`, when it isn't your `exe`: a game whose
Steam entry starts a small program that starts the real process (Automobilista 2's `AMS2.exe` starts `AMS2AVX.exe`).
`exe` stays the process the core recognises and loads your mod in; the launcher starts `launchExe` with your
`launchArgs`, follows `exe`'s process from there, and its launch checks want both files in the game's folder.

**`openvr`** (optional) is for a game that reaches OpenXR through OpenVR, so through OpenComposite:

```json
"openvr": { "dll": "x64\\openvr_api.dll", "provide": "opencomposite" }
```

`dll` is the game's `openvr_api.dll`, under its folder; `provide` is what belongs there: `"opencomposite"`, or a DLL
in your mod's folder (a file name, `"openvr_api.dll"`) when you ship your own OpenComposite build. The launcher's
launch checks then say whether the file there is the expected one. With `"opencomposite"`, Sim-QVFR ships and copies
none: the check links the guide, and the player downloads OpenComposite and puts it in place themselves (tell your
players which build). With your own file, the check's Fix puts it in place: SteamVR's file is kept beside it as
`openvr_api.dll.sim-qvfr-backup`, your file is copied in, and removing your mod puts SteamVR's back. A file there that
is neither SteamVR's, OpenComposite's nor yours (another mod's proxy) is named in the check and never overwritten. The launch sets the OpenXR layers up as for ACC (OpenComposite's own loader
can't take a list of layers: Sim-QVFR chains the ones below it). A DLL you ship counts for the online rule like any other in your folder
(section 9: signed with your certificate).

`accept` (optional, in `openvr`) names files you accept there in place of what `provide` names, for a game whose
standalone release of your mod puts its own proxy `openvr_api.dll` there (one that, started by the launcher, passes
through to OpenComposite):

```json
"openvr": { "dll": "x64\\openvr_api.dll", "provide": "openvr_api.dll",
            "accept": [{ "contains": "ams2_qvfr_proxy_mode" }] }
```

Each entry is a text the file has (ASCII, 8 to 64 characters, found as ASCII or as UTF-16; up to 4 entries): pick one
only those files have, such as an export name of your proxy. Such a file is checked before OpenComposite's name (a
proxy that loads OpenComposite may name it): the launch check says it is one your mod accepts and offers no Fix, the
Fix never copies over it, and removing your mod leaves it, SteamVR's backup beside it. Without `accept`, a proxy that
names OpenComposite counts as another OpenComposite build: the check warns, and its Fix replaces the proxy.

**`antiCheat`** lists up to 4 of the game's anti-cheat process names (`"EasyAntiCheat_EOS.exe"`): while one runs,
Sim-QVFR stays off in that launch and only logs, unless the game was started through its anti-cheat.
**`antiCheatStart`** (with `antiCheat`) names the anti-cheat's bootstrapper beside the exe
(`"start_protected_game.exe"`; never the game's own exe): the launcher then offers **Run with anti-cheat** for your
game (off until the player turns it on for this game), starts it through the bootstrapper, and your mod runs only
under section 9's online rule. A game's `exe` can't be an anti-cheat's process or another game's bootstrapper. The core knows a launch is protected only by these names:
without them it loads your mod beside a running anti-cheat. That is why a mod that patches a game with an anti-cheat
must list them.

The launcher lists the game once the mod is added, and the core loads your DLL when that exe starts OpenXR (after the
player approves it). A mod can't take a game Sim-QVFR already has (its id or its exe, section 1), nor another mod's.

**A game Sim-QVFR already has** (`{"id": "ats"}` in your `games`, as `hello` does): only your settings go there,
shown on its tabs. The core keeps running its own mod in that game and never loads your DLL there, so `hello`'s log
line doesn't appear in ATS or ETS2. To see it, give `hello` your own game's entry (section 4, rung 1).

**Your settings.** List them in `settings.json` (schema: `schemas/settings.schema.json`, every type in the demo mod's
`settings.json`). Up to 64 entries, shown in order on the Game tab's **Mod settings** card for the games in your
`mod.json` (and, in a game your mod adds, on a page of their own in the headset menu); values are saved in `[mod_<id>]` of
`sim-qvfr.ini`. A bad entry refuses the whole file, and the card says why.

| `type` | What it is | Its own keys |
| --- | --- | --- |
| `toggle` | a switch | `default` (true/false) |
| `choice` | 2 to 8 options: up to 4 in a segmented control, 5 to 8 behind a pop-up button (the headset menu steps through them) | `options` (`value`, `label`), `default` |
| `slider` | a number dragged along a track, kept on its step and in its range (at most 1000 steps) | `min`, `max`, `step`, `default`, `unit` |
| `number` | an exact number typed in (no step limit) | `min`, `max`, `step` (default 1, or 0.01), `integer`, `default`, `unit` |
| `preset` | 2 to 4 options, each setting several other settings at once; shows **Custom** when the values match none. Not stored itself | `options` (`value`, `label`, `set`: `{ "key": value, ... }`) |
| `section` | a heading and a description over the entries after it, up to the next section; the player can close it | `label`, `help`, `collapsed` |
| `text` | static words, or with `"status": true` and a `key` a live line your mod writes (below) | `text`, `status` |
| `image` | a PNG of your mod's folder (512 KB and 1024 x 1024 at most), shown up to 200 px high | `file`, `caption` |

Every entry can also have `label`, `help` (the line under it), `tooltip` (an ⓘ after the label shows it, as Sim-QVFR's
own settings show their help; its control shows it on hover too), and `show_if` / `enable_if` naming another toggle,
choice, slider or number with one of `equals`, `not_equals`, `in` (a list), `above`, `below`:
`"show_if": { "key": "mode", "equals": "fine" }`. A hidden entry isn't shown; a disabled one is greyed out with what
it waits for. A section's condition applies to every entry in it. Keys are a-z, 0-9 and `_`, up to 32; a section, a
static text and an image need none. Labels are shown as you write them (not translated). A value is read back up to
127 characters (a longer one reads as not set).

Read them in the mod with `sqvfr::setting_on(host, "key", default)`, `sqvfr::setting_choice(host, "key", "default")`,
`sqvfr::setting_float(host, "key", default)` and `sqvfr::setting_int(host, "key", default)`. A mod sees only its own
section. You get your default when the player never changed a setting, or when the core is too old to have this
service. Each call reads the current value: read once at the start and a change applies at the next launch; read
again now and then (once a second in `frame_end`, never per draw) and changes from the headset menu apply live.

**Players' values from a standalone mod** (`mod.json` `"importIni"`, optional): a mod that had its own ini before it
came to Sim-QVFR names it, and the launcher copies the player's values into your settings once:

```json
"importIni": { "path": "x64\\qvfr\\qvfr.ini",
               "map": { "quad.focus_mode": "focus_mode", "dlss.sharpness": "sharpness" } }
```

`path` is relative to the game's folder; `map` takes `"<section>.<key>"` of that ini (the last `.` splits them) to the
key of a toggle, choice, slider or number in your `settings.json`, up to 64. Before the first launch of a game your mod
covers (and again whenever `[mod_<id>]` holds none of the mapped settings), each value is converted to its setting's
type (a toggle: `1`/`0`, `true`/`false`, `on`/`off`, `yes`/`no`; a choice: an option's value or label, any case; a
slider or number: a number in its range, put on its step), written to `[mod_<id>]` of `sim-qvfr.ini`, and the import
recorded (`[mods]` `<id>_imported=1`). A value it can't take is skipped, and the launch log (`launch.txt` in the run
folder) names it. Your ini is only read, never written.

**Your game's tabs** (`layout.json`, schema `schemas/layout.schema.json`; ship it in your mod's folder through
`sqvfr_add_mod`'s `FILES`): for the game your mod adds (a `games` entry with an `exe`), you design the tabs between
Overview and Game, up to five, each named (`label`, up to 16 characters; the top bar cuts names with … when the window
is too narrow) and marked: `icon` square, circle, diamond or ring, and `color` blue, red, green, orange or yellow
(defaults by place). Keep names short (a word or two): with five tabs and long names, a small window cuts every tab's
name (its full name shows on hover).

```json
{ "pages": [
    { "id": "look", "label": "Look", "icon": "square",
      "cards": [ { "mod": "look" }, { "core": "resolution" }, { "core": "foveation" } ] },
    { "id": "diagnostics", "label": "Diagnostics", "icon": "circle",
      "cards": [ { "mod": "diagnostics" }, { "core": "overlay" } ] } ] }
```

- `{"core": "<id>"}` is one of Sim-QVFR's cards, exactly as on its own tabs (it still needs your `features`):
  `resolution`, `foveation`, `preview`, `gpu_regulator`, `color`, `game_lighting`, `view_helmet`, `rendering`, `fsr`,
  `dlss`, `dlss_nr`, `sim_qvfr_frame_generation`, `foveated_dlss`, `frame_generation`, `headset_menu`, `overlay`, `clock`, `vision`, `placement`,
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

### Port a standalone QVFR mod

A game that already has a QVFR mod of its own (its own proxy DLL or OpenXR layer, gaze layer, compositor, overlay and
settings app) comes to Sim-QVFR as a community mod. **Keep only what is the game's own:** how it draws the four views,
as a `sqvfr::Mod` (section 5). **Drop the rest** in favour of the core's: Sim-QVFR's layer replaces your proxy or
layer, its gaze (dead-zone, convergence) your gaze layer, its compositor yours, its overlay and headset menu yours, and
the launcher's Mod settings card (your `settings.json`) your settings app. Players then install nothing beside the
launcher and your zip.

The `mod.json` keys made for this, an Automobilista 2 port for example:

```json
"games": [{ "id": "ams2", "name": "Automobilista 2", "short": "AMS2", "exe": "AMS2AVX.exe", "launchExe": "AMS2.exe",
            "steamFolder": "Automobilista 2", "steamAppId": "1066890",
            "openvr": { "dll": "x64\\openvr_api.dll", "provide": "opencomposite" } }],
"importIni": { "path": "x64\\qvfr\\qvfr.ini", "map": { "settings.dlss_mode": "dlss_mode" } },
"keepFiles": ["nvngx_dlssnr.dll"]
```

- `exe` is the process that renders (the core recognises it); `launchExe` the program Steam starts, when it differs.
- `openvr`: the game's VR goes through OpenVR, so through OpenComposite: the launch checks say whether it is in place
  (the player installs OpenComposite from the guide), or put your own build of it in place (`"provide": "<your
  file>"`), and removing the mod puts SteamVR's back.
- `importIni`: your old ini, so players keep the values they had set (read once, never written).
- `keepFiles`: files players add to your folder themselves (a DLL you may not ship), kept across your updates.
- A standalone mod that renders each view into a texture of its own and runs its own DLSS per view (the usual shape of
  an OpenVR game's QVFR mod) keeps doing so: answer `qvfr_separate_views` 1 and `qvfr_focus_own_targets` 1, hand the
  four views over in `qvfr_views_atlas_rects`, and answer `qvfr_focus_dlss` 1 so the headset menu's DLSS page drives
  your upscaler through `qvfr_set_dlss` (section 5, "QVFR with the views in your own textures"). Your old compositor
  goes: the core composes that atlas. These entries came after ABI 1 froze, so your `mod.json` sets `"minSimQvfr":
  "2.0.0"`.
- `settings.json`: a `choice` takes up to 8 options and the file up to 64 entries, for a settings app's worth.
- Say in your release notes that players remove the standalone mod's files from the game's folder first: its proxy
  there would load beside Sim-QVFR's layer.

## 8. Packaging: what "Add a mod" accepts

A player adds a mod by dropping its zip on the launcher, or with **Settings > Mods > Add a mod…**. The zip must hold:

- `mod.json` (schema: `schemas/mod.schema.json`), with an `id` of a-z, 0-9, `_` and `-` (up to 32 characters), and
  its `source` and `license` (below);
- the DLL that `mod.json`'s `dll` names (`sim-qvfr-<id>.dll`);
- optionally `settings.json`, `layout.json`, your assets, and a `SHA256.txt` (lines of `<sha256>  <file>`, README.md
  section 7 has a command; when
  present, every file must match it).

Put the files at the zip's root, or in one folder. Use one mod per zip, under 64 MB. `sqvfr_add_mod`'s
`sqvfr_mod_zip_<name>` target makes this zip for you: `sqvfr-mod-<id>-<version>.zip`.

**Mods are open source.** A mod's `mod.json` must link its source code and name its licence, or the launcher refuses
it:

```json
"source": "https://github.com/you/spacesim-qvfr",
"license": "MIT"
```

- `source`: an https link to the mod's repository (a host and a path). Players see it in Settings > Mods, with a
  **View source** button, and on the card that asks them to add the mod.
- `license`: the source code's licence, as an SPDX id (`MIT`, `Apache-2.0`, `GPL-3.0-only`). Any licence you like:
  the SDK (its headers, CMake helper and examples) is MIT (`LICENSE`).
- `sdk` and `abi`: the SDK version and mod ABI the mod was built with. `sqvfr_add_mod` writes them into the built
  mod.json, and the launcher's mods list shows them. Don't set them yourself.
- The repository holds everything needed to build the DLL you ship. The link is a promise the launcher can't check, so
  keep it true: players and reviewers rely on it.
- **Files players add** (`"keepFiles": ["nvngx_dlssnr.dll"]`, plain names or `*` wildcards, up to 16): an update
  or Go back copies them over from the folder it replaces, where the new one has none of that name (README.md section
  8). Only for files players put there themselves; ship your own files in the zip. A kept DLL counts for the online
  rule like any other DLL in your folder (section 9).
- **Updates:** add an `updates` block (your repository and your release zip's name with a `*` for the version) and
  publish each version as a GitHub release of that repository with that zip. Players then update from Settings > Mods.
  README.md, "Publishing updates", has the steps and how to try one before publishing.

## 9. Trust: what players see

- A mod not made by Sim-QVFR runs **only after the player approves** that exact file in Settings > Mods. A rebuilt or
  updated DLL needs approving again, except when you sign it with the same certificate as the version the player
  approved (the approval follows your signature), and on your own machine in **developer mode** (off until you set it;
  `README.md`): mods in the developer folder load without approval, offline only.
- It runs **in an anti-cheat-protected launch** only when the game was started through its anti-cheat (`mod.json`
  `antiCheatStart` and the player's **Run with anti-cheat** for that game, section 7), the player turned on **Allow
  online** for it, the DLL carries a valid Authenticode signature of **your own**, every other DLL in its folder is
  signed by the same certificate, its `mod.json` can be read and doesn't declare `patchesGameCode`. Checked at every
  launch; the log names the rule that decided. When the core can't be sure a launch is unprotected (your game wasn't
  started directly by the launcher, a known anti-cheat runs on the PC, or one is up by the time the VR session starts),
  it applies these rules or turns your mod off. Unsigned mods never run online. README.md section 9 has the whole rule.
- A DLL signed by Sim-QVFR's maintainer is first-party only under one of Sim-QVFR's own mod ids, never for a game a
  mod adds: in a community mod's folder it is refused.
- Sim-QVFR's own signature never covers your mod. Logs and reports label it "third-party".
- A mod with `"patchesGameCode": true` (section 2) never runs online at all, shows a **Patches game code** pill, and
  is approved only after the player confirms a warning.
- **Pick your own id.** The mod ids of Sim-QVFR's own mods (section 1's table) are reserved: Add a mod refuses a zip
  that uses one, and a file that isn't the package's own is never taken for first-party.
- **Removing a mod:** the player opens it in **Settings > Mods** and presses **Remove Mod…**: its folder goes to the
  Recycle Bin, the games it added leave the rail, and its settings and approval stay in `sim-qvfr.ini`.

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

The workflow:

- Build and run the demo first (`examples/demo-game`, `examples/demo-mod`, README.md section 2), then your own copy of
  an example: add its zip through the launcher, approve it (or use developer mode), and check the game's log for its
  line. That proves your tool chain, packaging and trust steps before any rendering work.
- **Capture the demo game once in RenderDoc** before your own game: its eye pass is one viewport the eye's size, one
  colour target and a depth target, cubes drawn into it; with the demo mod on, each draw comes twice, the second into
  the focus view's rect. That is what you look for in your game's capture, among its other passes.
- Then grow it one feature at a time (section 4's ladder). After each step, launch with **Game › Diagnostics › Next
  launch without QVFR** and compare: frames gained, and nothing visibly worse.
- Turn on **Detailed logs** for `SQVFR_LOG_DEBUG` lines. Check `host->log_debug_on()` before building costly ones.
- **A crash: yours or the core's?** Use the SDK's `symbols\` (README.md, "When it crashes") with your debugger or the
  crash dump: the faulting module tells you. A crash in your DLL is yours to fix; one in `sim-qvfr.dll` goes to
  Sim-QVFR with the dump and the session log. A fault in one of your entries is stopped and turns your mod off for the
  session (`mod: <id> faulted in <entry>` in the log). After a crash in your DLL the launcher sends players to your
  `source` link, and after two in a row it offers them a launch without your mod (README.md, "When it crashes").
- Keep a mod's own tests runnable without the game: pure maths in headers, tested on their own.
- **"Any resolution works" without clicking through sizes: the scripted size sweep.** In a development build,
  `[experiment] size_sweep=<seconds per step>` walks the focus box and the focus density through a fixed table once
  a session composes (the headset menu's smallest and largest box, densities from the least to 400%, your launch's
  own values last), each step applied exactly as a headset-menu change is, then puts your values back. One line per
  step: `size sweep: step N of M: focus W% x H%, density D%: applied` (or `clamped`, with what landed). It runs
  for a game composed through the layer's four views and says `not run` otherwise; a release build ignores the key.
  The periphery's size is not walked: where your game takes it at its start, that is one launch per size.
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
  - frame generation: the generated frames wobble, smear or double: section 11.

## 11. Frame generation: common bugs and fixes

Bugs we hit while bringing Sim-QVFR's frame generation to our own games (Le Mans Ultimate, ACC, AC EVO, ATS/ETS2),
so you can skip them. Each one lists what the player sees, the log line or debug tint that shows it, the cause, the
fix, and the field of the frame generation interface it touches (section 5's "Frame generation" row; `mod_api.h`'s
`SqvfrFramegenCaps` and `SqvfrFramegenView` have every field in full). Some fixes are in the core, not in a mod: they
are here so you know the symptom isn't yours to chase. We add to this list as we find more.

### Your tools

Put these under `[experiment]` in `sim-qvfr.ini` beside the launcher:

| Key | What it does |
| --- | --- |
| `framegen_debug=1` | Tints generated frames by what the warp did with each pixel (the table below). |
| `framegen_debug=2` | Shows the push itself as colour (red across, green up and down). |
| `framegen_capture=1` | **Ctrl+Alt+F** saves the generated eyes and the real frame beside them, plus the log's numbers. |
| `framegen_automatic=0` | Fixed 2x: every other frame generated. Use it while you debug; Automatic switches on its own. |
| `mv12_framegen_vector_check=1` | D3D12 multi-view path (where the head removal check of the D3D11 warp doesn't run): every 5 s one 16x16 patch of an eye's vectors at its focus box's centre is read back beside its focus view's, once our list's fence passed (`framegen: vector check ...: \|eye\| / \|focus\| R, each moving axis's sign compared on its own -> PASS \| CHECK \| still`). |

| Tint (`framegen_debug=1`) | Meaning |
| --- | --- |
| green | moved along your vectors (normal) |
| red | suppressed: the warp couldn't settle on a source, so the real frame's pixel is shown (looks doubled) |
| cyan | held by the colour check: the source didn't match the real frame, so the real frame's pixel is kept |
| magenta | an edge: two surfaces in one vector texel, each moved with its own push |
| blue | a gap behind a moving object, filled from the background (the forward splat) |
| yellow | held as reactive (particles) or as the game's UI |

The log line to read first, once per window (ACC, a clean run):

```text
framegen: extrapolation: 900 eyes warped (900 in the output chain itself, 900 with the focus view's own vectors in its
box), 0 copied (no vectors of their frame); of the pixels counted (every 16th) 30.0% moved, 0.0% suppressed (the
unwarped pixel), 9.2% at an edge (two surfaces, each moved with its own push), 0.0% held by the colour check (900 eyes
checked against the real frame before), 0.0% the game's UI kept (0 eyes with its mask); copy and warp GPU 3.706 ms a slot
```

**First, is it frame generation at all?** Before chasing a double image or a smear in generated frames, look at the
same spot with frame generation off. AC EVO's windshield ghost looked like frame generation's doubling, but it was
the game's own spray depth fade, there with frame generation off too.

`framegen: extrapolation by region ...` splits the same numbers into the focus box, the periphery's middle and the edge
band, with the size of the push in each: that tells you **where** a problem is.

### Before your first headset run

Most early bugs are a wrong convention. Check each of these in your own log line before you hand the core anything:

- **Direction and units.** `motion` points **to the frame before**, x right and y down, in the view's **render**
  pixels. A game's vectors in UV units or pointing forward need converting. An upscaler's "MV scale" that isn't 1,1
  means they aren't in pixels yet.
- **Full resolution.** Hand vectors at the view's render size. Half-size vectors made car edges visibly low-res in
  LMU: frame generation should be invisible, so quality comes first.
- **Jitter.** `jitter` is the jitter the view was drawn at, in the textures' texels, as the **content's** shift. An
  upscaler's jitter offset is the sample's, so the content moves the other way. A single-pass stereo game may also
  draw a different jitter than it reports (AC EVO draws half the horizontal jitter and flips the right eye's
  vertical): measure it, don't assume.
- **`fresh`.** 1 only when the vectors were made for the frame being submitted. Stale vectors handed as fresh push
  the picture by the wrong frame's motion; `fresh` 0 makes the core repeat the real frame instead, which is safe.
- **Other moving objects.** Every moving thing needs its own motion in the vectors (other cars, traffic). An
  upscaler's vectors usually have it already (AC EVO's DLSS vectors carry other cars' motion); depth-and-camera
  reprojection alone doesn't.
- **Depth.** `depthTerms` such that `depth = depthTerms[0] + depthTerms[1] / distance` (a reversed infinite
  projection: 0 and its near plane). The core uses depth to tell near from far at edges and in the forward splat.
- **Simulation frame delta (`frameTimeMs`, optional).** If your mod knows the exact frame delta in milliseconds that
  produced `motion` (for example an upscaler's `FrameTimeDeltaInMsec`), set `SqvfrFramegenView::frameTimeMs`. Left at 0,
  the core uses a 5-frame median of the game's `xrBeginFrame` intervals.

### The image swims or wobbles when you turn your head, even parked

- **See it:** the whole picture judders on head turns, with the car standing still.
- **Log:** add a head check of your own. ACC's, with the car still:
  `acc framegen: head check (eye 0, mean px a frame over N frames): at 1.5 m camera 10.0, head 0.46, left 10.46 ...`.
  The game's vectors moved 10 px, the head pose we read moved 0.46 px, so 10.46 px of head motion was left in. After
  the fix: `head 9.00, left 2.68`.
- **Cause:** the head's own motion was never taken out of the vectors (the runtime already reprojects for the head).
  In ACC it was the **pose**: the game (through OpenComposite) locates its views **twice a frame**, once in its scene
  space and once in a **VIEW** space. The VIEW-space eyes sit at plus and minus half the IPD with no turn, so the
  newest pose had no head motion in it.
- **Fix:** take head motion only from locates in the scene's space: skip any whose space is a VIEW reference space
  (or whose eyes are at about plus and minus half the IPD with no rotation). Simpler still: hand the game's vectors as
  they are with `headRemoved` 0, and the core takes a head-only reprojection out of them for you (AC EVO does this
  with its DLSS vectors).
- **Field:** `SqvfrFramegenView::headRemoved`; poses from `qvfr_note_views` (called at **every** xrLocateViews).

### The focus box shimmers when your eyes move

- **See it:** fine with a fixed focus box; with eye tracking, the sharp area jitters or swims as the gaze moves.
- **Log:** a focus check of your own. ACC's after the fix:
  `acc framegen: focus check ... box moved in 600 frames (by 27.34 px): ... left 0.11 (with the box's move left out
  27.33)`.
  The box moved 27 px a frame and only 0.1 px of that leaked into the vectors. Before, all 27 px did.
- **Cause:** a focus view's vector ends in the **previous** frame's focus render, which was drawn with the previous
  frame's box. ACC's code placed both ends with this frame's box, so every box move (gaze, convergence) looked like
  motion.
- **Fix:** place the "before" end with the box that frame was drawn with (keep your frame records), not today's.
- **Field:** `framegen_view` for views 2-3; `focusVectors` in `SqvfrFramegenCaps`.

### Car edges fringe, and a sliver tears off near edges, inside the focus box

- **See it:** sharp in the real frame, but a fringe at car edges and a thin wrong sliver (AC EVO: a rear quarter
  panel) in generated frames, inside the focus box.
- **Log:** `framegen: extrapolation: 450 eyes warped (... 0 with the focus view's own vectors in its box)`. That 0 is
  the clue.
- **Cause:** with no focus vectors, the core warps the focus box with the **periphery's** vectors. At a 20% periphery
  one vector texel covers 5x5 output pixels: far too coarse for edges you look straight at.
- **Fix:** hand the focus views' own vectors and depth (your focus upscaler's inputs are usually right there) as views
  2 and 3, and set `focusVectors` 1. The count in the log then matches the eyes warped.
- **Field:** `SqvfrFramegenCaps::focusVectors`, `framegen_view(2|3, ...)`.

### Particles, smoke, spray and dust go blocky

- **See it:** solid geometry is clean, but particles and fog turn into blocks in generated frames, in both eyes.
- **Log:** `framegen: reactive: 0.00% of the counted pixels held as reactive` (or no reactive line at all).
- **Cause:** transparent effects have no vectors of their own. The warp drags them with the surface behind, in blocks
  the size of a vector texel.
- **Fix:** hand a reactive mask: one channel 0-1 over the vectors' texels where the pixels don't move with the
  vectors. A game with DLSS may have one already (its "bias current colour" mask), but check what it marks first (next
  bug). Say how to read it with `reactiveBits`: -1 by its value over `framegen_reactive_threshold` (default 0.1), or
  bit flags (next bug). Left at 0 the core ignores the mask. `framegen_debug=1` tints held pixels yellow.
- **Field:** `SqvfrFramegenView::reactive`, `reactiveBits` (`reactiveState` on D3D12).

### Dash screens, mirrors and side cameras smear

- **See it:** the car's own screens, mirrors and camera views smear or wobble in generated frames; the world is fine.
- **Log / tint:** with the mask read by value, `framegen: reactive: ...` holds almost nothing; the screens aren't
  yellow with `framegen_debug=1`.
- **Cause:** AC EVO's DLSS bias mask isn't a smoke mask. It is a **binary** flag, 0 or 0xff, that the game sets on its
  UI-like surfaces (screens, mirrors, camera views). Read as a 0-1 value it was handled as a soft particle mask.
- **Fix:** look at the mask's values in a capture before you use it. AC EVO's mod declares `reactiveBits` = 0xff, so
  the core holds the real frame's pixel fully wherever the byte has those bits set. A player can override it with
  `framegen_reactive_bits` in the ini.
- **Field:** `SqvfrFramegenView::reactiveBits`.

### The HUD smears or doubles

- **See it:** gauges, text and menus wobble or ghost in generated frames.
- **Log:** `... 0.0% the game's UI kept (0 eyes with its mask)`.
- **Cause:** the HUD is drawn over the scene with no vectors of its own, so it gets pushed with the world behind it.
- **Fix:** hand the game's UI coverage: `uiMask` 1 in the caps and `qvfr_ui_mask` (an R8 texture, 1 minus the UI's
  coverage, laid out as your views atlas). The core keeps the real frame's pixels where the UI is. Today it needs
  `qvfr_separate_views`; a per-view mask for other games is planned.
- **Field:** `SqvfrFramegenCaps::uiMask`, `qvfr_ui_mask`.

### Frame generation never starts: the game waits and ends frames on different threads

- **See it:** the game runs at the full refresh or stutters; nothing is generated.
- **Log:** `framegen: off (the game waits for frames on another thread than it ends them ...)`, or with the fix:
  `framegen: split threads: the game waits for frames on thread 47488 and ends them on thread 50776 ...`.
- **Cause:** some games (ATS/ETS2, AC EVO) call xrWaitFrame on their main thread and xrEndFrame on their render thread.
  The generated frame has to be sent from the ending thread.
- **Fix:** in the core: the generated frame goes out on the ending thread and the game's wait is held for it. The
  late-frame cover is off on split threads. Nothing for your mod to do but know it.

### Automatic 2x never engages, or slots are refused, on split threads

- **See it:** Automatic stays at the full rate while the game struggles, or switches but generated frames are refused.
- **Log:** `framegen: split threads (the game waits on thread ..., ends on ...)` together with Automatic lines whose
  CPU need looks far too small.
- **Cause:** in the core: Automatic measured the game's CPU need as its frame interval minus the time its xrWaitFrame
  was held. On split threads (AC EVO's GameThread) that hold isn't the render thread's work, so the need came out wrong.
- **Fix:** in the core: on split threads the need is the larger of the waiting thread's work outside xrWaitFrame and
  the render thread's xrBeginFrame to xrEndFrame. Nothing for your mod to do.

### Automatic never goes back to the full rate at a low "2x below" setting

- **See it:** with "2x below" set low, Automatic drops to 2x and stays there even when the game could run at the full
  rate again.
- **Log:** no `framegen automatic: 2x -> full rate` line after the game's load drops.
- **Cause:** in the core: the way back always asked for the full refresh plus the headroom, whatever "2x below" was.
- **Fix:** in the core: it returns when the full rate's predicted share is at least "2x below" times (1 + headroom),
  and keeps the old rule when that product is 100% or more. Log:
  `framegen automatic: 2x -> full rate (why: the full rate's predicted share ...)`.

### Hitches when you click a headset menu slider

- **See it:** a short freeze each time a frame generation setting changes in the headset menu.
- **Log:** many full live re-applies in a row, one per click.
- **Cause:** in the core: every ini write re-applied everything (the focus box, the API path), even when only a frame
  generation key changed.
- **Fix:** in the core: it compares the keys that changed and re-applies only frame generation, and menu writes wait
  500 ms for the last click. Log: `live: frame generation's keys only (...)`. Your own settings should do the same:
  apply only what changed (section 7's settings are re-read once a second, never per draw).

### Interpolation drops half the frames on some headsets

- **See it:** with interpolation (instead of extrapolation), judder, even though the GPU is on time.
- **Log:** missed or discarded frames at 20-35 a second, against 3-8 with extrapolation (Pimax, with the core's own
  swapchain).
- **Cause:** not pinned down yet. It isn't the swapchain (the core's own one does it too) or GPU time.
- **Fix:** use extrapolation (the default). Nothing for your mod to do.

### An A/B test's timer freezes when slots run late

- **See it:** during an A/B test the timer stops and no "test invalid" notice shows, although slots are late.
- **Cause:** in the core: the timer only advanced on generated frames, so with every slot missed it never moved.
- **Fix:** in the core: it ticks on missed slots too. If the timer stops, check the log's `missed` count.

### The overlay says frame generation is off, but the log says it runs

- **See it:** the performance overlay shows the plain frame rate and "pacing", while frames are being generated.
- **Log:** `framegen: real 450, generated 450, missed 0 ...` every window.
- **Cause:** a core bug: frame generation timed itself with the overlay's clock, which isn't set when the overlay's
  CPU timing is off (plain-eyes games), so its times read 0. Fixed in the core (its own clock).
- **Fix:** none for you. While you develop, trust the log's `framegen: real ..., generated ...` line.

### Traffic, mirrors and close objects double: vectors with only the camera's motion

- **See it:** the road and scenery are clean, but other vehicles, the mirrors' content and close objects double;
  with `framegen_debug=1` they show cyan (held by the colour check).
- **Log:** ATS: `per-vehicle vectors: views with them 0`.
- **Cause:** the vectors came from the game's TAA reprojection, which only knows the camera's motion. Anything that
  moves on its own has no motion in them.
- **Fix:** give movers their own vectors. ATS's mod decodes each vertex shader's clip-matrix rows (from its DXBC),
  matches draws from one frame to the next, and draws the moving ones again into a vector target with this frame's
  and the last frame's matrices. Optical flow is no substitute here: too coarse, and it smears.
- **Field:** `SqvfrFramegenView::motion` (what goes into it).

### Other vehicles or characters smear: they get the world's vectors: hand volumes

- **See it:** with the vector helper's vectors (`vectors_make`), the road and scenery are clean, but other vehicles,
  their wheels, or people smear or double under frame generation, and blur or ghost under DLSS or FSR (worst at a lower
  render size and far away); with `framegen_debug=1` they show cyan.
- **Log:** no `vectors: <modId>: view <n> (<purpose>): volumes: ...` line at all (no volumes handed), or the late
  probe line says `0 paired`, many `without a pair`, `further than <m> m a frame`, or `can't be used`.
- **Cause:** the helper's vectors are the static world's (the camera's and the head's). Anything that moves on its own
  takes the world's motion there.
- **Fix:** hand the movers as moving volumes (`SqvfrVectorsView::volumes`, "Moving volumes" in the vector helper's
  section): per object a box or capsule for the body, a cylinder per wheel with the wheel's own matrix, the matrices
  as numbers or a GPU buffer of copies made at the objects' draws. Read the late probe line: speeds against the world
  of tens of metres a frame or matrices that can't be inverted mean a wrong offset, stride or layout; `without a pair`
  for objects of one model whose draw order swaps means `SQVFR_VECTORS_VOLUMES_PAIR_NEAREST` with a group per model
  and part; wheels (or any repeated part) that smear only at speed, as if taking a neighbour's motion, mean the parts
  need their body as `parent` (pairing by nearest in the world swaps repeated parts along the motion once the vehicle
  moves more than about half their spacing a frame).
- **Field:** `SqvfrVectorsView::volumes` and the fields after it; `SqvfrVectorsOut::volumes*`.

### The frame rate halves and frame generation looks off: heavy work on the render thread

- **See it:** with your per-object vectors on, the game drops to half the refresh and nothing seems generated.
- **Log:** `framegen: real ..., generated 0 ... missed 450`, and your own CPU line (ATS: `CPU a frame ... 8.287 ms
  analysing`).
- **Cause:** ATS's mod matched same-mesh draws pairwise (O(n^2)) on the game's render thread, so the game missed
  every slot.
- **Fix:** do per-draw analysis on a thread of your own; skip meshes drawn more than 8 times a view (foliage,
  instanced props); cap how many draws you re-draw a frame. Log your own cost per frame, so you see it.

### Traffic doubles: a decoded flag that is never set

- **See it:** other vehicles double, while the world around them is clean.
- **Log:** ATS logs its vectors by distance band, with the share of pixels whose TAA history was dropped:
  `scs framegen: the eyes' vectors by distance ... history dropped 0.00%` in every band and every window.
- **Cause:** we decoded the game's TAA flag from the wrong bit. The flag we read was another field, set on 0.00% of
  pixels. On the right bit, the player's own cab (under 2 m) reads 100% and the roadside 0.3-0.5%.
- **Fix:** when you decode anything of the game's (a flag, a stencil bit, an ID), log its share by distance band
  before you rely on it. 0% everywhere or 100% everywhere means the wrong bit.

### Strips beside window frames and mirrors at speed (red and cyan)

- **See it:** at speed, red or cyan tinted strips (or doubling with debug off) right beside still cockpit parts: the
  window frame, the mirrors, the A-pillars.
- **Log:** `framegen: extrapolation by region` shows the edge band's suppressed and colour-held shares rising with
  speed, with pushes over 100 px there.
- **Cause:** disocclusion. The world slides out from behind a still part of the car. The warp looks backwards along
  the vectors for each pixel's source, and there is none there in the real frame, so it can't settle (more steps
  change nothing). The colour check then fires falsely: that pixel was hidden behind the frame before.
- **Fix:** in the core: big pushes in the periphery (8 px or more) go through a forward splat, which moves each
  pixel to where it goes and fills the gaps from the farther surface (tinted blue). Its log line:
  `framegen: the forward splat: ...`; `framegen_splat=0` turns it off to compare. Your part: correct depth, since
  the splat tells near from far by it. (Fix in testing.)

### Periphery doubling on trees and fences, and growing ovals on the road

- **See it:** thin objects (trees, fences, posts) doubled in the periphery; sometimes an untinted oval on the road
  ahead that grows and shrinks.
- **Log / tint:** cyan and magenta on the doubled objects, no red. The ovals are untinted.
- **Cause:** in the core, three things: the colour check was too strict for a low-resolution periphery's shimmer, so
  it held the real frame's pixel in the old place (cyan); edges blended thin objects at both their spots, since one
  vector texel covers 5x5 output pixels at a 20% periphery (magenta); and a hard "still" cutoff (pushes under 0.05
  px shown as is) drew a visible border around the nearly still middle of the view: the oval.
- **Fix:** in the core (confirmed in the headset in LMU): a colour check that allows the neighbours' range, a
  colour-guided edge blend, and a still cutoff of 0.01 px. Nothing for your mod. A very low periphery makes doubling
  more likely: its vectors are coarse.

### See-through geometry flashes now and then: two ways to resolve the multisampled scene

- **See it:** fences, foliage or other alpha-to-coverage geometry turn pale or solid for a single frame, every few
  seconds, in both eyes; with frame generation or an upscaler the flash is dragged or smeared into the next frames.
- **Log:** count, per eye and frame, how the scene was resolved: a draw of the game's own, or `ResolveSubresource`.
  The flashing frames are the ones resolved the other way.
- **Cause:** a game may resolve its multisampled scene with its own draw in most frames (a weighted, tone-aware
  average) and with `ResolveSubresource` (a plain average) in a few. A mod that replaces or redoes the resolve for its
  own views (a focus view, an upscaler's input) followed only one of the two, so those frames came out different.
- **Fix:** give both frames the same result: replay the game's own resolve (its shader and state, recorded at its last
  draw) in the frames it used `ResolveSubresource`, and take the upscaler's input from wherever the resolved colour
  lands in either case.
- **Field:** what you hand `upscale_evaluate` (`colour`) and the vectors' depth; nothing in the core.

### Some vehicles get the wrong motion: one axis convention assumed for every model

- **See it:** with moving volumes, most vehicles are clean but some models smear or tear, as if their volume sat
  rotated or beside them.
- **Log:** the late probe line (`vectors: ... volumes (read back ...)`): those models' volumes are paired, but their
  objects' texels don't move with them.
- **Cause:** a mod built every volume in one assumed body space (y up, z forward). Models come from different tools:
  one is z up, another y up, another scaled, and a box in the wrong axes misses the body.
- **Fix:** never assume a convention: take each model's box from its own meshes (their vertex bounds, in that model's
  own space), and its up and forward from those bounds and its wheels' hubs, per model.
- **Field:** `SqvfrVectorsView::volumes` (`centre`, `axis`, `extents` in the object's own space).

### Wheels spin the wrong way, or too slowly, at speed

- **See it:** wheels look right when slow, but at speed they turn backwards or barely at all in generated frames.
- **Log:** the spin you measured between two frames, against the vehicle's speed over the wheel's radius.
- **Cause:** a wheel's turn read from two frames' matrices is known only up to whole turns, and a turn of more than
  about half a revolution a frame reads as a smaller one the other way (aliasing).
- **Fix:** unwrap the measured angle from the rolling direction: the vehicle's travel this frame over the wheel's radius
  says how many whole turns (and which way) to add; above what the frame rate can show, give the wheel no volume of its
  own (it follows its body).
- **Field:** the wheel's world matrices you hand (`volumeMatrices` or `volumeBuffer`).

### The focus area shimmers or darkens at its edge under an upscaler: the mask's hole in its inputs

- **See it:** with a focus mask and DLSS or FSR on the focus views, a flicker or a dark seam just inside the rounded
  corners or along the mask's edge.
- **Log:** the upscaler's inputs around the mask: depth 0 and unshaded colour where the mask kept the scene from
  drawing.
- **Cause:** the focus mask skips pixels outside the shape by writing the nearest depth there. The upscaler reads that
  hole as real pixels: a surface at depth 0 with an unshaded colour, and its history and vectors go wrong around it.
- **Fix:** before the evaluation, fill the hole in the upscaler's inputs: its depth from the eye's depth at the same
  place, its colour from the eye's colour there (or keep the margin wide enough that the upscaler never reads it).
- **Field:** what you hand `upscale_evaluate` (`colour`, `depth`) and `vectors_make` (the depth texture).

### A pass of yours reads black: the texture is still bound as a render target

- **See it:** a copy, a replay or a check of yours reads all zeros from a texture the game (or you) just drew.
- **Log:** the D3D11 debug layer says the shader resource was unbound because it is also bound for output.
- **Cause:** D3D11 never lets one texture be a render target and a shader input at once: binding it as an input while
  it is still an output (or as an output while it is an input) silently unbinds the other side, and the read gives
  zeros.
- **Fix:** unbind it from the output merger (or bind your own target) before you read it, and put the game's targets
  back after; read the copy you made, not the live target.
- **Field:** none: your own draws.

### The HUD still smears with a UI mask: it has several shaders

- **See it:** with `uiMask` handed, part of the HUD is held (yellow with `framegen_debug=1`), but some gauges or text
  still smear.
- **Log:** your UI mask's coverage misses whole HUD elements.
- **Cause:** the mod recognised the HUD by one pixel shader, but the game draws its HUD with several (text, gauges,
  icons), each reading the same UI texture or target.
- **Fix:** recognise every shader that reads the HUD's UI texture (or draws into the HUD's target), not just the first
  one found, and draw each into your coverage.
- **Field:** `qvfr_ui_mask`.

### Your clears are skipped now and then: the game's occlusion predicate

- **See it:** a target of yours keeps old content in some frames: stale vectors, a mask from the frame before.
- **Log:** the frames where it happens have the game's predicate set (`ID3D11DeviceContext::GetPredication`).
- **Cause:** a game may leave an occlusion predicate set while it draws. Your own clears and draws inside its pass run
  under that predicate and are skipped when it says so.
- **Fix:** set the predicate off (`SetPredication(nullptr, FALSE)`) around your own clears, copies and draws, and put
  the game's back after (the core's own services already do this for their work).
- **Field:** none: your own draws.

### Flickering black frames on Varjo headsets

- **See it:** with frame generation on, every other frame is black (or stale) on a Varjo headset; the same game is
  fine with frame generation off, and on other headsets.
- **Log:** at the session's start, `framegen: the warp reads the released output image (runtime Varjo ...)` (the bug)
  or, with the fix, `framegen: the warp reads a copy taken before release (runtime Varjo ..., which shares a released
  image with its compositor; [experiment] framegen_copy_before_release=auto)`, then
  `framegen: copy before release: the output's WxH image ... copied before each release`.
- **Cause:** in the core: the generated frame was warped from the image the real frame was composed into, read after
  that image went back to the runtime (xrReleaseSwapchainImage). Varjo's runtime shares a released image with its
  compositor, so the read came back black.
- **Fix:** in the core: on such a runtime the composed image (and the focus layer's) is copied just before its
  release and the warp reads the copy; other runtimes read the released image as before, with no copy.
  `[experiment] framegen_copy_before_release=1` / `0` forces it on or off for an A/B. Your own mod's reads of the
  game's swapchain images have the same trap: read the game's own render targets, never a released swapchain image.
- **Field:** none.

### The game runs at the full refresh with nothing generated after the headset's refresh is lowered (paced engine)

- **See it:** with `framegen_engine=paced` (Le Mans Ultimate, Assetto Corsa), after the headset's refresh is lowered
  while the game runs (120 Hz to 80 or 72 Hz, 144 Hz to 90 or 72 Hz), the game's frame rate jumps to the refresh and
  no pictures are generated, until the game restarts.
- **Log:** the second's `framegen paced: 2x, ...` line counts about as many refreshes `lost by the runtime` as
  refreshes, and `generated` falls to about 0.
- **Cause:** in the core: the pace (and Automatic) keeps the shortest refresh period it ever saw, since a runtime
  reports twice the period for a late application; after a change to a period 1.5 times as long or more it counted
  each refresh as two slots. Changes to a higher refresh, or to one under 1.5 times as long (120 to 90 Hz), were fine.
- **Fix:** in the core: a reported period that lasts 2 s of refreshes really at it starts a fresh pace with the frames
  in flight carried over, and Automatic starts over at 2x (`framegen paced: the headset's refresh changed: ...`).
- **Not fixed: a change by a whole multiple** (120 to 60 Hz, 144 to 72 Hz, 90 to 45 Hz). A runtime reports the same
  period while it shows a late game every other refresh, so the core takes such a change only when the game enabled
  XR_FB_display_refresh_rate and the runtime's display rate says so (`framegen paced: the display's rate from the
  runtime ...` at the start). Without it the old behaviour stays: the game at the new refresh, nothing generated, and
  once `framegen paced: the runtime's period ... taken for frames shown every other refresh ..., the pace kept`.
  Nothing for your mod to do.
- **Field:** none.

### Generated frames barely move, or drag: UV vectors taken as pixels (likely; under the game's FSR)

Likely, not yet seen in a headset: found offline while bringing frame generation to AC EVO's FSR.

- **See it:** frame generation runs, but the generated frames hardly move with the scene (the warp pushes by almost
  nothing) or drag where the real frame moved.
- **Log:** `framegen: the vectors are zero: no pixel moved over these slots ...` while driving, a low share
  `moved` in `framegen: extrapolation: ...`, or on the D3D12 multi-view path `framegen: vector check ...: |eye| /
  |focus| 0.0006 -> CHECK`.
- **Cause:** FSR's vectors are scaled by the `motionVectorScale` the game tells it; a game that hands UV vectors tells
  the render size (AC EVO: 1816,1458). Copied as they are, they are taken as render pixels: about a thousandth of
  their real length.
- **Fix:** hand the told scale (`SqvfrFocusAaInputs::motionScale` with `SQVFR_FOCUS_AA_GAME_FSR` on the multi-view
  path: the core converts the eyes' copies); a mod answering `framegen_view` itself multiplies its vectors by the
  scale before it hands them.
- **Field:** `SqvfrFocusAaInputs::motionScale`, `SQVFR_FOCUS_AA_GAME_FSR`; `SqvfrFramegenView::motion` (render px).

### The game runs at the full refresh with nothing generated after the headset's refresh is lowered (D3D12 paced)

- **See it:** with `framegen_engine_d3d12=paced`, after the headset's refresh is lowered while the game runs (120 Hz
  to 80 or 72 Hz), the game's frame rate jumps to the refresh and no pictures are generated.
- **Log:** the second's `framegen paced d3d12: ...` line counts about as many `lost` refreshes as refreshes.
- **Cause:** in the core: the pace keeps the shortest refresh period it ever saw (a runtime reports twice the period
  for a late application), so after a change to a longer one it counted each refresh as two.
- **Fix:** in the core: a period that lasts 2 s starts a fresh pace with the frames in flight carried over
  (`framegen paced d3d12: the headset's refresh changed: ...`); 2x or 3x the period only with the runtime's word
  (XR_FB_display_refresh_rate, if the game enabled it), asked when the change is decided. A frame whose xrEndFrame
  runs across the fresh pace gets its shift too, and the fresh pace starts at least one frame of its own, so the game
  isn't let in twice in one refresh. Nothing for your mod to do.
- **Field:** none.

### The D3D12 paced engine shows copies at 2x in a menu or without vectors

- **See it:** with `framegen_engine_d3d12=paced` and paced pictures, the game at half the refresh in a menu, while
  loading, or when your mod hands no vectors, each frame shown twice.
- **Log:** `framegen paced d3d12: picture: a frame shown as the game drew it, the first for this reason: ...`.
- **Cause:** in the core: the engine knew no reason to leave 2x other than off, memory and a runtime that hung.
- **Fix:** in the core: 30 frames in a row without their inputs (or a broken warp) put the game at its own rate
  (`framegen paced d3d12: waiting for the mod's motion vectors; the game at its own rate (the last frame: <why>)`),
  3 frames with them bring 2x back. If it stays at its own rate, `<why>` names what your mod didn't hand.
- **Field:** `SqvfrFramegenView::motion12`, `depth12`, `fresh`.

### Vectors made from the game's camera matrices are off by up to a pixel: the jitter taken out where there is none

Found offline (2026-12-29) in the core's `[experiment] framegen_msaa_vectors`; not yet seen in a headset.

- **See it:** fine edges shimmer by a pixel in generated frames, the same way on every surface, while the car stands.
- **Log:** `d3d12 multiview: framegen msaa vectors: jitter: frame stamp N eye E: the resolve's matrices carry X,Y px
  of change (before - now), the drawn A,B px: ...` with X,Y near 0 and A,B not.
- **Cause:** vectors rebuilt from a frame's inverse view-projection and the frame before's view-projection carry the
  jitter's change only if those matrices are jittered. AC EVO's MSAA resolve's are not (its logged rows carry at most
  0.001 px); taking the drawn jitter's change out of them adds it instead.
- **Fix:** read the jitter from the matrices themselves (each block's NDC shift by its camera axes,
  `logic_msaa_vectors.h` `mvv_carried_px`) and take the change out only when it equals the drawn one.
- **Field:** `SqvfrFramegenView::motion`, `jitter` (the content's shift the view was drawn at).

### Frame generation's vectors never made: a list's state taken from a list that isn't known to have run (the core)

Found offline (2026-12-29) in the core's `[experiment] framegen_msaa_vectors`; nothing a mod does.

- **See it:** no generated vectors under the game's MSAA; the head's own motion only.
- **Log:** `d3d12 multiview: framegen msaa vectors: a frame NOT made: the list that left it isn't submitted yet (it
  may run after ours)` on every frame.
- **Cause:** in the core: the state of the depth texture came from the list that closed last, whose "submitted" mark
  no submission ever set, so every frame was refused.
- **Fix:** in the core: no state of the game's texture is needed at the frame's end at all. Right after the game's
  resolve, in its own list (where the resolve has just read the depth), the core copies the depth into a texture of
  its own; the frame's vectors read that copy, made only when the list holding it was submitted once, before ours.
  Later writes of the game's depth (a pass with an unbounded UAV range, say) can't reach the vectors.

### Automatic stays at 2x or switches back and forth with the D3D12 paced engine

- **See it:** with `framegen_engine_d3d12=paced` and `framegen_automatic=1`, the game never leaves 2x although it
  could hold the refresh, or on split threads it goes to the full rate and back again with a game that can't.
- **Log:** the second's `framegen paced d3d12: the game: held to its pace 0.00 ..., held in begin 11 ...` with
  `threads: waits on <a>, begins and ends on <b>`; the automatic line's `the game's need ... CPU <ms>` and, on split
  threads, `split threads <n> (averages: the waiting thread's CPU <w>, the rendering thread's own <r>, held waiting
  <hw> / rendering <hr>, from our xrBeginFrame's release to the next xrWaitFrame <gap> ms)`.
- **Cause:** in the core: Automatic took the game's CPU need as the frame's interval less only xrWaitFrame's hold.
  The core's own wait for a free stand-in in xrBeginFrame (AC EVO: 7 to 13 ms a frame) counted as the game's work.
  Two later rules were wrong as well: every hold off the interval (on split threads the two threads' holds overlap in
  time, so a slow game looked light), and each thread's wall time (AC EVO's waiting thread is never held in
  xrWaitFrame but waits in its own code for its rendering thread, which the core holds: its wall time is the whole
  interval, and 2x never ends).
- **Fix:** in the core: one thread, the interval less every hold of the core's. Split threads, the largest of the
  waiting thread's own CPU time between its waits (its cycle count, calibrated against the clock once; its wall time
  where that isn't plausible, said once), the rendering thread's xrBeginFrame to xrEndFrame less the core's holds
  there, and the interval less the larger of the two threads' holds (never their sum). Nothing for your mod to do.
  Not yet confirmed in AC EVO itself. The line's gap figure (from the core's xrBeginFrame release to the next
  xrWaitFrame call) alone doesn't prove that the core's hold gates the waiting thread: it holds the rendering
  thread's own work as well; read it with the rendering thread's own time beside it.

### The dark under a car smears every other picture: a shadow that keeps pace with the car over a moving road (D3D12 paced)

Found offline (2026-12-29) in AC EVO's own frames (`framegen_paced_dump`, chase view, DLAA) replayed on WARP; the fix
is off by default until a run in the game has shown it.

- **See it:** with `framegen_engine_d3d12=paced`, under a car in the chase view the diffuser's fins look doubled or
  faded on every generated picture: lit road shows through the dark band below the car's tail.
- **Log:** none on its own. Dump a few frames (`framegen_paced_dump`) and replay them offline (the core's
  `framegen_paced_d3d12_dump_replay_test` with `SQVFR_PACED_DUMP_DIR`): the generated picture lies outside the two real
  frames around it there.
- **Cause:** in the core: the road under the car moves and its vectors rightly say so, but its shading (the car's
  shadow, the dark between the fins) stays with the car, so the warp moves lit road into the shadow. The colour check
  meant for such pixels compares luma as the eye's view hands it. AC EVO's eye views are sRGB, so it sees linear light:
  the shadow (0.012 on a 0-1 gamma scale, 0.001 linear) and the road beside it (0.03, 0.002 linear) differ by far less
  than its floor of 0.02, and it holds nothing there.
- **Fix:** in the core: `[experiment] framegen_paced_d3d12_dark` (live, 0 by default; the D3D12 paced engine's only)
  compares on a perceptual scale whatever the view (an sRGB or float view's values encoded with sRGB's curve, a gamma
  UNORM view's as they are), with a floor of 0.005 and changes under 0.012 not counted (all on a 0-1 luma scale).
  Measured on AC EVO's dumps through their sRGB view, how far the generated picture lies outside the two real frames
  under the car, 0-1 luma: 0.0107 to 0.0006, 0.0111 to 0.0007, 0.0125 to 0.0010 (three frames). The engine's start
  names the switch: `framegen paced d3d12: the D3D12 warp's switches: ... framegen_paced_d3d12_dark=0`. Nothing for
  your mod to do.
- **Field:** none.

### The D3D12 paced engine can return a busy image

- **Symptom** The game can overwrite a stand-in before a copy or generated picture finishes. A slow first draw
  exposed the overlap on WARP. The displayed pixels alone cannot tell you whether the read finished.
- **Log** Look for `framegen paced d3d12: xrWaitSwapchainImage` and
  `XR_ERROR_RUNTIME_FAILURE, image not handed out` on the same line. The read value and reservation flag show
  what was pending at the safety limit. `ownership uncertain: session stopped` marks a failed runtime release.
- **Cause** The old wait could return success after its last fence wait timed out. The presenter could also
  start reading an image between the game's readiness check and its write.
- **Fix** The core reserves the source while recording the copy, publishes the fence value before releasing
  the runtime image and rechecks ownership before granting a write. Check for `XR_TIMEOUT_EXPIRED` even
  though it is a positive result. Wait again on the same acquisition before writing or releasing. Polling
  preserves the age of an unsubmitted frame. A pending end, reservation or GPU read still blocks reuse.
  A wait longer than two seconds, including an infinite wait, can return `XR_ERROR_RUNTIME_FAILURE` at
  the two-second safety limit. Treat this as an error and leave the image untouched. An uncertain submission
  or release stops the affected session. A restart discards unaccepted inputs so a cancelled frame cannot
  supply the next pair of eye images. A picture fault before submission can still fall back to the original.
- **Field** `SqvfrMod::framegen_paced_d3d12` with `[experiment] framegen_engine_d3d12=paced`. The default
  remains `core`. No change to the mod's view data or the SDK layout.

## 12. When working on this as an agent

- Follow sections 2 and 6 strictly. If a feature seems to need a code patch, stop and say so before writing one.
- Keep public files free of game internals (section 2, "Never").
- Change one thing at a time, and say what the player should see change.
- Don't edit `mod_api.h` or `mod.hpp` in a mod. They are the core's contract: a change there is a change to
  Sim-QVFR, made in its repository.
