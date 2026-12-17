// Probes for an API-level QVFR (ACE): the game renders only its own two eyes; the layer replays the eyes' command lists
// for the focus views at the D3D12 level.
// Hooks on the shared ID3D12GraphicsCommandList vtable record each list's state and draw calls into a compact stream.
// mode 1/2 (gate G5): at Close, a list that looks like a scene pass (enough draws, a large viewport) is re-emitted on the
//   same thread into a private command list that is closed and never executed: the CPU cost of re-emission. Mode 2
//   re-emits in alternate 900-frame windows (an A/B). Every 900 frames: lists, calls and draws re-emitted per frame, the
//   re-emission's CPU time, the recording hooks' own time, the game's Reset-to-Close time of the same lists.
// mode 3 (R1/R2, replays that draw): a list with two eye-sized viewports side by side (the game's single-pass-stereo
//   scene lists; R1: depth-only ones, R2 `allTargets`: also velocity and colour) is replayed for both focus views at
//   once into twins of its targets: every render or depth target the list binds gets a focus-size twin of ours (same
//   format and samples), and each OMSetRenderTargets of the list is redirected to the twins. The pass constants (root
//   parameter 1) are copied on the GPU into our buffer with an off-axis focus remap of every projection (x' = a x + b w,
//   y' = c y + d w around each eye's own centre); the viewports and scissors are our focus rects. The replay executes on
//   the game's queue right after the game's list, inside its batch (replay_interleave; 0: after the whole batch). At
//   sample frames the same lists are also replayed unchanged into eye-size reference twins; depth and colour twins are
//   saved (logs\replay) and compared pixel by pixel through the remap. Nothing of the game's is written or
//   transitioned.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <d3d12.h>

#include "../../quad/focus_mask.h"

namespace simqvfr {

struct ReplayProbeStats {
    uint64_t frames = 0;
    uint64_t listsSeen = 0;       // lists recorded (any)
    uint64_t listsReplayed = 0;   // lists that qualified and were re-emitted
    uint64_t callsReplayed = 0;   // command-list calls re-emitted
    uint64_t drawsReplayed = 0;   // draws and ExecuteIndirects re-emitted
    double replayMs = 0;          // CPU time re-emitting (sum over threads)
    double hookMs = 0;            // CPU time inside the recording hooks (sum over threads)
    double gameMs = 0;            // the game's Reset-to-Close time of the qualifying lists (sum over threads)
    uint64_t focusReplays = 0;    // mode 3: focus replays executed
    uint64_t twinsMade = 0, twinsRemade = 0;  // mode 3, since start (not zeroed): twins made, and made again
    uint64_t tileReplays = 0;     // R2b: focus tile-culling replays executed
    uint64_t fogReplays = 0;      // R2c: focus fog replays executed (both eyes each)
    uint64_t shadowReplays = 0;   // R2c: focus deferred-shadow replays (normals + both eyes' shadow)
    uint64_t screenShadowResamples = 0;  // focus screen-space shadow resamples (ACE's map through the boxes)
    uint64_t monoReplays = 0;     // R2c: per-eye lists replayed into their eye's focus view
    uint64_t oitReplays = 0;      // R2c: OIT composites replayed
    uint64_t atmoReplays = 0;     // R2c: atmosphere resamples (8 maps each)
    uint64_t postReplays = 0;     // P1: focus post replays (bloom, tonemap, fxaa)
    uint64_t blurReplays = 0;
    uint64_t dlssEvaluations = 0;  // P2a: our focus DLSS evaluations (both eyes)
    uint64_t skyPatches = 0;      // focus sky draws given our cbSky (clouds through the box)     // P1: focus refraction blurs (opaqueSceneBlur: our colour + the eye's mips resampled)
};

// The focus replay's settings (mode 3).
struct ReplayFocusSettings {
    double boxFraction = 0.20;    // the focus box's half extent in each eye's NDC (0.2: 20% of the eye's tangent extent)
    double pixelScale = 2.0;      // focus pixels per eye pixel
    double boxFractionY = 0;      // the box's half extent in NDC y, when it differs from x's (0: the same): a FOV crop
                                  // or a focus height of its own
    double pixelScaleY = 0;       // focus pixels per eye pixel, vertically (0: pixelScale)
    uint64_t saveFirst = 1800;    // the first sample frame (xrEndFrame count), then every `saveEvery`, `saveCount` times
    uint64_t saveEvery = 900;
    uint32_t saveCount = 3;
    bool allTargets = false;      // R2: replay every stereo scene list (depth, velocity, colour), not only depth-only ones
    bool tiles = false;           // R2b: the focus views' own light tiles (ACE's tileFrustums + tiledCulling replayed)
    bool oitOwnTwins = true;      // the OIT composite makes its inputs' twins itself (replay_oit_own_twins)
    int fog = 0;                  // R2c: the focus views' own volumetric fog grids (needs `tiles`: its descriptors):
                                  // 1 ACE's fog passes replayed with focus constants; 2 ACE's grids resampled through
                                  // each focus box (its values, far scatter included, at the focus positions)
    int shadows = 0;              // R2c: the focus views' own deferred sun shadow (needs `tiles`: its depth view); 2: A/B,
                                  // the lighting uses it at samples 1, 3, ... and not at 2, 4, ... (replayed either way)
    bool shadowJitter = true;     // replay_shadow_jitter: the focus shadow's matrix given the focus views' jitter; 0
                                  // ACE's eye jitter kept, as before (focus shadows flicker with DLSS)
    int screenShadow = 1;         // replay_screen_shadow: ACE's screen-space shadow map resampled through each box for
                                  // the focus views (needs `tiles`); 0 ACE's map as before, 2 A/B (ours at samples 1,
                                  // 3, ...; screen_shadow.h)
    int transparents = 0;         // R2c: the per-eye lists (transparents: one eye-size viewport) into that eye's focus
                                  // view, and the order-independent-transparency composite into the focus colour;
                                  // 2: A/B, replayed before samples 1, 3, ... and not before 2, 4, ...
    bool post = false;            // P1: the focus views' post: the eye's bloom through the box, the game's tonemap and
                                  // fxaa replayed on the focus colour (exposure, grading from the game's own)
    double dlssScale = 1.0;       // the focus views' DLSS mode: their render size as a share of their output size each way
                                  // (1: DLAA; 0.67 Quality, 0.58 Balanced, 0.5 Performance); with `dlss`
    int dlss = 0;                 // P2a: our NVIDIA DLSS per focus view (NGX's exports, inside the game's NGX session),
                                  // fed by ACE's velocity packing replayed with focus constants (needs `post`)
    bool sky = false;             // the sky draw's screen-space clouds: its cbSky (a CBV table entry) patched to name our
                                  // resampled clouds in the focus replay (needs `tiles`)
    bool depthFade = true;        // the focus replays' frame constants name our resolved focus scene depth
                                  // (depthBindlessIndex), which ACE's particles (water spray, smoke) fade against
    bool flagsWidth = true;       // ACE's `flags` pass under single-pass stereo draws into viewports half the eye's
                                  // width: widened to the eye's, in ACE's own list (its OIT composite reads them)
    bool tyres = false;           // ACE's tyre pipeline has no single-pass-stereo variant (one instance, viewport 0: the left
                                  // eye only): each tyre draw in a stereo list drawn again for the right eye, in ACE's own
                                  // lists and in the focus replays
    int brightSteps = 0;          // [experiment] ace_brightness_steps=1: the right-eye brightness steps (Ctrl+Alt+B);
                                  // 2: Ctrl+Alt+B turns the right-eye match (rightAtmo) off and on
    bool rightOwn = false;        // replay_right_eye_own (default off: no measurable gain): ACE's right eye gets its own haze and fog (fix B; when off or
                                  // unavailable, rightAtmo's match of ACE's eye-0 edge takes over); 3 in
                                  // ace_brightness_steps: Ctrl+Alt+B turns it off and on
    int rightSkyFog = 1;          // replay_right_sky_fog: the fog over the right focus box's sky (fix D): 0 off, 1 match
                                  // (eye 0's grid through the right box, as ACE's right eye reads it), 2 own (voxelGrid1
                                  // for ACE's right sky half and the right box)
    bool rightAtmo = true;        // replay_right_atmo: the focus views' sky and haze match ACE's right eye, which reads
                                  // eye 0's maps (the sky at its own place, the haze at their right edge)
    bool fixation = true;         // replay_fixation: the left focus view's depth at its centre read (replay_fixation.cpp),
                                  // the layer converging both eyes' boxes at that distance (qvfr_fixation_m)
    bool interleave = true;       // replay_interleave (default 1): each focus replay runs right after the game's list it
                                  // copies, inside the game's batch, so it reads the game's buffers (indirect
                                  // arguments, counts, instances) as that list did, before a later list rewrites them.
                                  // 0: after the game's whole batch, as before (recon: ace/amd-device-hung)
    int cull = 0;                 // replay_cull: ACE's instance visibility pass replayed with the focus frustums, the focus
                                  // replays' indirect draws from its results: 1 computed only, 2 used, 3 used in alternate
                                  // 900-frame windows (an A/B)
    bool cullProbe = false;       // replay_cull_probe=1 (diagnostic): by 900-frame window, the focus scene replays whole,
                                  // without their ExecuteIndirect draws, without their direct draws: each kind's GPU share
                                  // (with gpuSteps); the focus picture is missing those objects meanwhile
    bool maskAb = false;          // replay_mask_ab=1 (diagnostic, with gpuSteps): the focus mask in alternate 900-frame
                                  // windows (on, off, ...), each window's "replay gpu:" line one side
    bool gpuSteps = false;        // replay_gpu_steps=1 (diagnostic): GPU time by step from timestamps on ACE's queue, one
                                  // frame in sixteen, logged every 900 frames ("replay gpu:")
    bool costAb = false;
    bool dredMarks = false;       // [experiment] dred=1 (diagnostic, the core's DRED report on): our lists named and
                                  // their steps marked, a SetMarker before every draw and ExecuteIndirect of the focus
                                  // scene replays, and per replayed ACE list (its first frames) a table of what follows
                                  // each marker ("ace amd diag: replay ops of"): a DRED report's "after SetMarker #K"
                                  // names the op (probe/dred_ops.h)
    bool opCensus = false;        // replay_op_census=1 (diagnostic): the calls in a replayed ACE list that the recorder
                                  // doesn't replay as made, counted and logged once per kind and list over the first
                                  // frames with replays ("ace amd diag: op census:"); a few more pass-through hooks
    bool recordTiming = false;    // replay_record_timing=1 (diagnostic): where the CPU time recording the focus scene
                                  // replays goes (lock wait, work under the lock, setup, re-emission, its sky checks,
                                  // Close), logged every 900 frames at debug level ("replay record:")
    bool barrierTrace = false;    // ace_replay_barrier_trace=1 (diagnostic): the shadow and tiles steps' depth barriers,
                                  // our MSAA depth resolve made again and pipeline kind labels dropped or found stale
                                  // ("replay trace:")
    uint32_t constDump = 0;       // replay_const_dump: dump frames of ACE's raw root-1 constants (replay_const_dump.cpp)
    uint64_t constDumpFirst = 3600;  // replay_const_dump_first: the first of them
    int diagMode = 0;            // replay_diag value (2: our MSAA refraction source only before samples 1, 3, ...)
    bool diag = false;            // a per-sample schedule: sample 1 as set, 2 our fog off, 3 our 3D atmosphere maps on,
                                  // 4 also the sky maps (needs `atmosphere` for the maps to exist)          // cost A/B: every focus replay on for 2 windows (1800 frames), off for 2, ...
    int atmosphere = 0;           // R2c: the atmospheric scattering maps (per eye, screen-shaped) resampled through each
                                  // focus box into focus copies the focus pass constants name (needs `tiles`); 2: A/B,
                                  // named at samples 1, 3, ... and not at 2, 4, ... (resampled either way); 3: the
                                  // sky maps too (the sky draw reads them at screen position)
};

// R2b: the focus inverse projection from an eye's (4 rows as the shader uses them, view = rows . clip): the eye's
// projection inverted, its x/y rows remapped around the eye's own centre (half extent `box` in NDC), inverted back.
// Returns false when the matrix doesn't invert. Exposed for the offline test.
bool replay_focus_inverse_projection(const float (&eye)[16], double box, float (&focus)[16], double gazeX = 0,
                                     double gazeY = 0, double boxY = 0);

// One ExecuteCommandLists call of a game batch with focus replays: the game's lists [from, from + count) of the batch,
// or (`ours`) the batch's replays [from, from + count), in the order they were found.
struct ReplayBatchPart {
    bool ours = false;
    uint32_t from = 0;
    uint32_t count = 0;
};

// The calls a game batch of `n` lists runs as. `found` holds, in batch order, each game list with replays: its index
// in the batch and the number of the batch's replays up to and including its own. `interleave` (replay_interleave):
// each such game list, and the game's lists before it, then its replays; then the rest of the batch. Otherwise the whole
// batch, then every replay. Pure, for tests/replay_focus_test.cpp.
std::vector<ReplayBatchPart> replay_batch_order(uint32_t n, const std::vector<std::pair<uint32_t, size_t>>& found,
                                                bool interleave);

// The depth terms (depth = a + b / w, w the view distance) and the centre ray's tangents (tx, ty) of a focus view from
// its inverse projection as the tile culling takes it (q[i][k] = inverse[k * 4 + i], view = q . clip). False: not a
// perspective view's. Pure, for tests/ace_fixation_test.cpp.
bool replay_fixation_terms(const float (&inverse)[16], double& a, double& b, double& tx, double& ty);
// How far the eyes look (the left focus view's depth at its centre, smoothed), metres; 0 before the first read or off.
double replay_probe_fixation_m();
// The depth's terms the focus views were last drawn with, depth = a + b / distance (their projection's near and far
// planes, the eyes' own: ACE draws both with the same), as the fixation read them from the focus passes' inverse
// projection. False: none yet (replay_fixation=0, or before the first focus pass with it).
bool replay_probe_depth_terms(double& a, double& b);

// Frame generation's breadcrumb: the sample counts (and formats) of ACE's depth and velocity targets as the replay knows
// them (its twins: every target the stereo scene lists bind), e.g. "msaaDepth 4 samples (format 39)". Empty: none seen.
std::string replay_probe_msaa_note();

// mode 1/2: re-emission cost (never executed); mode 3: focus depth replay (executed on `queue`).
bool replay_probe_start(ID3D12Device* device, int mode, ID3D12CommandQueue* queue = nullptr,
                        const ReplayFocusSettings& focus = {});
void replay_probe_frame_end();
// At instance creation (before the game makes its D3D12 device and pipelines): the hooks on pipeline creation,
// pipeline-library loads and constant-buffer views, on D3D12's shared device vtable, through a throwaway device. The
// game's pipelines come from its PSO cache before the session; hooks installed at the session see none of them.
// `skyCbvs`: every constant-buffer view's desc is kept (the sky, tyres); otherwise only checked against our slots.
void replay_probe_early_sky(bool skyCbvs);
// At instance creation too: ACE's command signatures followed from their creation, so the focus replays know which
// indirect calls run compute work and leave them out (recon: ace/amd-device-hung). `diag` (dred=1 or
// replay_op_census=1): each signature's layout kept and ACE's buffers followed too, for the "ace amd diag:" lines.
// Pass-through hooks.
void ace_amd_diag_early_hooks(bool diag);
// [experiment] replay_shader_capture=1: every distinct shader of ACE's pipelines saved (logs\replay\shaders), a diagnostic.
void replay_shader_capture_enable();
// At instance creation too: the game's window swap chain is watched from its creation, so its back buffers never enter
// the view records (they hold references, and DXGI refuses to resize a swap chain whose buffers are still held).
void replay_probe_early_swap_chain();
bool replay_probe_installed();
// The draw census (a development build's capture hotkey, [experiment] replay_census_hotkey=1): every list the game
// begins in the rest of this frame and the next `frames` logs, at its Close, its targets, viewports, how the replay
// takes it and its draws by pipeline (name, instance counts, our right-eye draws). False when the API path isn't running.
bool replay_probe_census(unsigned frames);
// Development builds: live diagnostic switches for the focus replays' stages (replay_internal.h liveDiag has the bits).
void replay_probe_set_live_diag(unsigned bits);
// P3: the focus views' final image (both eyes side by side, after the post: the swapchain's format, typeless), its
// rest state, and the focus box (half extent in each eye's NDC, centred on its forward axis). False before the first
// post replay.
// `offset`: each eye's box centre off its forward axis in that eye's NDC (the gaze, as this frame's passes used it).
bool replay_probe_focus_image(ID3D12Resource*& image, D3D12_RESOURCE_STATES& state, double& box, float (&offset)[2][2],
                              double* boxY = nullptr);
// The gaze: where each eye's focus box should sit, off the eye's forward axis in the eye's NDC (x right, y up; 0: on
// the axis). Taken at the frame's end for the next frame; the box is kept inside the eye's image.
void replay_probe_set_gaze(const float (&ndc)[2][2]);
// The focus box's half extent in each eye's NDC, while running: taken at the frame's end. The focus views keep their
// pixel size (made at the start), so their density changes with it.
// The focus views' output size as a share of the eye's size each way (focus density x focus box) and the share of it
// they are rendered at (the Focus views DLSS mode; 1: DLAA), while running: taken at a frame's end, everything
// sized is then made again.
void replay_probe_set_size(double k, double kY, double renderScale);
void replay_probe_set_box(double box, double boxY = 0);
// The focus mask ([quad] focus_mask; quad/focus_mask.h), live, any thread: the focus views skip their pixels more than
// `marginTexels` outside the focus shape. Settable before the start (the launch's values).
void replay_probe_set_focus_mask(bool on, const FocusArea& area, unsigned marginTexels);
// The live periphery: ACE's own eyes drawn at `scale` (0.25..1) of their launch size each way, into the top left of its
// launch-size targets (1: off). Taken at a frame's end once the value has settled; only while the compositor reads the
// region in use (replay_probe_eye_allow, each frame: whether the frame was composed).
void replay_probe_set_eye_scale(double scale);
// The showcase's Stock (quad/showcase.h): no focus replays from the next frame's end, ACE's eyes at their launch size and
// uncomposed. The layer asks only when that size is the native eye (periphery 100%, no crop at launch).
void replay_probe_set_stock(bool on);
// ACE's stereo lists: the right eye's previous projection corrected for DLSS's motion vectors (on by default).
// ACE's stereo lists: the right eye drawn with the left eye's vertical jitter sign (as its packing and NGX assume).
void replay_probe_set_right_jitter_flip(bool on);
void replay_probe_eye_allow(bool composed);
// Periphery texture match ([quad] periphery_texture_match), live: ACE's own eye passes sample their material textures
// sharper by `share` (0..1; 0 off) of the mip levels the focus views are sharper by, so see-through surfaces (fences,
// lattices) look the same in the periphery as in the focus views. One value for every material texture of the
// periphery: sharper also means more shimmer. `mips` other than 0 (a diagnostic) sets the levels instead.
void replay_probe_set_eye_texture_match(double share, double mips);
// GPU time by step: the batches this thread executes from now on are our compositor's (true) or the game's (false).
void replay_probe_gpu_scope(bool compositor);
// The share of each eye's launch-size image in use, each way (true while the live periphery is in effect).
bool replay_probe_eye_region(float& fx, float& fy);
// The counters since the last call, then zeroed (tests; the frame-end report uses them too).
ReplayProbeStats replay_probe_take_stats();
// Qualifying thresholds for modes 1/2 (tests use small ones).
void replay_probe_set_thresholds(uint32_t minDraws, float minViewportWidth);
// A pipeline-state stream's vertex and pixel shaders, its subobjects walked as the runtime reads them (for tests).
bool replay_probe_stream_shaders(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, D3D12_SHADER_BYTECODE& vs,
                                 D3D12_SHADER_BYTECODE& ps);
// Mode 3: the last sample's comparison (tests): depth pixels compared and the share that agree within 1% (best shift);
// colour (the first colour twin of a supported format) at that shift.
struct ReplayFocusCompare {
    uint64_t sample = 0;          // how many samples were compared so far
    uint64_t pixels = 0;
    double agree = 0;             // 0..1
    int shiftX = 0, shiftY = 0;
    uint64_t colourPixels = 0;
    double colourAgree = 0;       // 0..1: every channel within 3% (+0.003)
    uint64_t colourEyePixels = 0;  // the same at the eye's pixel size: focus blocks averaged to one eye pixel each
    double colourEyeAgree = 0;     // (detail the eye can't hold doesn't count against the focus view)
    double colourHoodAgree = 0;    // the same blocks within the eye's 3x3 neighbourhood (min..max, + the 3% tolerance):
                                   // edges a pixel apart in sharpness don't count
};
ReplayFocusCompare replay_probe_focus_compare();

}  // namespace simqvfr
