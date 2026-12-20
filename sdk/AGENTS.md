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
| `set_dlss_presets`, `dlss_state` | optional, for DLSS of your own | The player's presets; what runs, for the headset menu. |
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
| **Frame generation** (Sim-QVFR's own 2x: D3D11 games on the layer's D3D11 compositor, ACE's D3D12 replay composition through D3D11On12) | The game at half the headset's refresh, the frames between made by the core from the game's motion (Fixed 2x or Automatic) | Motion vectors and depth per view, full resolution, with every moving object in them (other cars, traffic) and the head's own motion taken out: `framegen_caps` (`vectors`, `depth`, `focusVectors`, `uiMask`) and, each xrEndFrame, `framegen_view` for views 0-1 (the eyes) and 2-3 (the focus views), plus `qvfr_ui_mask` for the HUD's coverage (with `qvfr_separate_views` only: one R8 texture laid out as your atlas, 1 minus the UI's coverage, asked right after the atlas). Draw the vectors only while `sqvfr::framegen_wanted(host)` says so. A D3D12 game hands its textures instead of D3D11 views (`api` 1, with `motionState` / `depthState`: the states they rest in on the game's queue); the core wraps them (D3D11On12) and warps on that queue. Vectors that still carry the head's motion: report `headRemoved` 0 and the core takes a head-only reprojection out of them. Particles, smoke and spray (transparent, no vectors of their own): hand a `reactive` mask (one channel 0-1 over the vectors' texels, such as your DLSS bias mask; `reactiveState` with `api` 1) and the core keeps the real frame's pixels there instead of dragging them with the surface behind; `reactiveBits` says how the core reads that mask where the player's ini doesn't (1-255: a texel is held where its byte has one of those bits; -1: by its value; 0: the mask stays off, the core's default). Glass: hand the view's colour before its translucent layers and after them (`glassOpaque`, `glassComposed`, over the vectors' texels; `glassState` with `api` 1) and the core takes where they differ as pixels that don't move with the vectors. The views you hand over are yours, on the game's device, valid until that view's next pass. A mod that reports no vectors leaves frame generation off in its game. Appended after ABI 1 froze: set `"minSimQvfr": "2.0.0"`. A game without motion vectors of its own can have the core make them (appended to ABI 1 on 2026-12-12): hand `sqvfr::vectors_make` each view's depth and its camera of this frame and the last, and `sqvfr::framegen_view_from` turns the result into this entry's answer ("The vector helper: the details" below). "Frame generation: is it running?" below has the log lines that say why it isn't. |
| **Focus mask and corner radius** | The focus views skip pixels outside the focus shape (a rounded box, or a free-form outline) | Turn on `focusMask` (section 7). Apply `qvfr_set_focus_mask` (the focus area and a margin): keep the focus views from rendering outside the area, for example with a depth mask drawn before the scene so its draws skip those pixels (early depth). Stay a margin outside the shape, so nothing that is shown, or that DLSS, sharpening or ambient occlusion read next to it, is lost. The rounding and the feather come with `qvfr_set_look`. The mask's triangles are the core's (appended to ABI 1 on 2026-12-12): hand `sqvfr::focus_mask_mesh(host, area, margin, width, height, out, &share)` the area and margin `qvfr_set_focus_mask` gave you, with the four values of the last `qvfr_set_focus_visible` copied into `area.visible` (that area always says the whole box; the part the headset shows comes separately, and only differs where the runtime composes the views itself: leave it out and you mask less than the compositor leaves out), and your focus view's size in texels; you get a triangle list in the focus view's clip space (exactly what the compositor leaves out, the margin kept) and the share of its texels saved. Ask when the shape, the margin, the visible part or the focus view's size changes and keep the mesh, not every frame. Draw it into the focus viewport's depth at the nearest depth (a viewport whose MinDepth and MaxDepth are both the near value), depth only, before the pass's first depth-tested draw, and put the game's state back. The core clamps what you hand over as its own path does (a radius 0..1, an outline's points 0..1) and treats a value that isn't finite as nothing to mask. The log says `focus mask mesh (<modId>): asked for ...` for a set of inputs not among the last few asked (32 lines a process). An older core answers 0 (no mesh): go on without a mask. |
| **View crop** | The game stops drawing the edges a helmet would hide | Turn on `fovCrop` (section 7). Nothing else when the game renders the field of view OpenXR gives it: the core narrows it. A game with fixed cameras has to apply the layout's `cropWidth` / `cropHeight`. |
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

- `api` 0 (D3D11; anything else is refused), `view` (0-1 the eyes, 2-3 their focus views) and `purpose`:
  `SQVFR_VECTORS_FRAMEGEN` or `SQVFR_VECTORS_UPSCALER`. The core keeps one result per view and purpose, so asking for
  frame generation's vectors never wipes an upscaler's.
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
| `framegen: off (this game's mod delivers no motion vectors yet)` | `framegen_caps` isn't answered, or its `vectors` is 0 (also: a mod built before these entries, or a core older than them). |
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
| `liveResolution` | resolution changes while playing (else: at the next launch) |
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

## 12. When working on this as an agent

- Follow sections 2 and 6 strictly. If a feature seems to need a code patch, stop and say so before writing one.
- Keep public files free of game internals (section 2, "Never").
- Change one thing at a time, and say what the player should see change.
- Don't edit `mod_api.h` or `mod.hpp` in a mod. They are the core's contract: a change there is a change to
  Sim-QVFR, made in its repository.
