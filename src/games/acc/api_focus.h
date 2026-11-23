// ACC's API-level QVFR, route R1 ([experiment] acc_api_focus=1, with baseline=1: ACC's own two eyes;
// docs/recon-acc.md "API-level QVFR + multi-view: fit"): UE's two-eye scene draws are drawn once more for the focus
// views, into focus-size twins of UE's targets, with the eyes' View buffers swapped for their focus views'
// (focus_view.h) and the focus pair's viewport, through Direct3D alone (engine/context_hooks.h): no game code hooked,
// no game memory read or written. What the headset shows doesn't change yet; gates measure the twins.
//   - View buffers: UE writes them by UpdateSubresource or Map; a CPU copy of every 4 and 8 KB constant buffer is kept
//     as it is written, and each eye View's focus twin made from it when it changed (or the focus box did).
//   - Twins: every texture of the eye pair's target size (the Views' BufferSize) that a re-issued draw binds, as a
//     render target, depth or shader resource, has a twin at the focus pair's size (UE's format and flags), with views
//     made like the game's; UE's clears of a texture clear its twin.
//   - Step 1, the depth prepass (two-eye draws with only the eye depth bound). Step 2 (acc_api_focus_base, default 1),
//     the base pass (two-eye draws into 3 or more targets on the eye depth): the GBuffer twins. Screen-space inputs
//     (decal buffers) read from their twins, which hold UE's clear until the per-eye passes are drawn again.
//   - The focus box: acc_api_focus_box percent of the eye's tangent span (default 30), centred straight ahead (no gaze
//     yet), at acc_api_focus_density percent of the eye's pixels per tangent (default 150). The pair laid out as UE
//     lays out its eyes: left at 0,0, right 2 px after it, one viewport over both.
//   - Gates (from frame acc_api_gate_first, default 300, every acc_api_gate_every = 90, until acc_api_gate_samples = 8
//     counted; menus and loading, 90% empty depth, don't count): at the base pass's start, the twin's depth against
//     the eye's at the same points (the focus pixel mapped back through the clip remap), with an alignment search;
//     at its end, each GBuffer target's twin against the eye's. Only each eye's box region is read back. With
//     acc_api_gate_images=1 (default 0) images below 99% (depth) and 95% (targets) in logs\captures. Log `acc api focus: depth gate`, `acc api focus: gbuffer gate`.
//   - Step 3 (acc_api_focus_after, default 1, with the base pass): the velocity pass (two-eye draws into one R16G16
//     target) and translucency (one or two targets) drawn again, their screen inputs from twins. A velocity gate after
//     the velocity pass: motion present in both or neither, the focus's equal to the eye's times the remap's scale
//     (`acc api focus: velocity gate`). Translucency isn't gated until the lighting passes are drawn again.
//   - The per-eye pass census (acc_api_eye_census, default 1, log only): at the gate frames after the 1st and 5th counted gates, every
//     draw and dispatch from the base pass on, with the eye View it binds, other constant buffers holding the eye's
//     rectangle, and its targets, UAVs and screen inputs by size: logs\acc-focus-eye-census-<frame>.txt.
//   - Step 4 (acc_api_focus_eye, default 1, with step 3): the per-eye passes after the base pass (lighting, shadow
//     projection, AO, reflections, fog): each draw at an eye's rectangle (full or half size) into twinned targets, and
//     each dispatch with one eye's View into twinned UAVs, drawn again for that eye's focus view: the View's focus
//     twin, parameter buffers with the eye's geometry mapped to the focus pair's (sizes, offsets, reciprocals, UV
//     ratios), the viewport and scissor mapped, compute groups scaled. Half-size targets get half-size twins. A light
//     gate (`acc api focus: light gate`) compares the lit scene colour before the first pass at output resolution,
//     and a stage gate (`acc api focus: stage gate`) every other eye-size target those passes wrote (AO,
//     reflections), as it stands then: which stage a difference in the light comes from.
//   - Step 5 (acc_api_focus_dlaa, default 1, with step 4; log only so far): at the scene's end each focus view's lit
//     scene colour through DLAA of our own with its own history (focus_dlaa.h). A DLAA gate (`acc api focus: dlaa
//     gate`) at each eye's tone mapping pass: the focus view's output against the eye's upscaled colour, and the
//     focus view's motion vectors against the game's own.
//   - Step 5b (acc_api_focus_tone, default 1, with the DLAA): the eye's tone mapping pass (its whole output
//     rectangle) drawn again for its focus view into a final image of ours, nothing of it interpreted: every parameter
//     and input the eye's own, over the whole eye as it would lie around the focus view at the focus view's density
//     (a viewport larger than the target, the scissor the focus view), with the colour input alone replaced by a
//     texture laid out like the eye's holding the focus view's DLAA output (its scene colour without NGX) in its
//     place. A tone gate (`acc api focus: tone gate`): that image against the eye's final one.
//   - Step 6 (acc_api_focus_compose, default 1, with step 5b): QVFR shown. The focus view is the box in the eye's
//     OUTPUT pixels (the output size from the tone mapping pass; one focus pixel per output pixel, its corner on a
//     whole pixel, whatever the game's upscaling ratio), and right after the eye's tone mapping pass its final image
//     goes into the eye's own final image texel for texel, with a feathered edge. Everything the game does with its
//     final image after that (its mirror, the frame for the runtime) carries it. A compose gate (`acc api focus:
//     compose gate`) reads it back.
//   - Step 7 (acc_api_focus_gaze, default 1): the box follows the gaze: its centre each frame from the tangents the
//     layer hands over at xrLocateViews (GameAdapter::wants_gaze), clamped inside the eye, then on the output grid.
//     The focus Views carry the previous frame's box in their previous-frame matrices, so motion vectors and the
//     focus views' DLAA history hold while it moves.
//   - Step 8, cost (log only): every 900 frames the render thread's time in our observers (and in which part), and the
//     GPU's time in each section of our work from timestamp queries around each piece, one frame in
//     acc_api_gpu_timing (default 8; 0: off), gate frames left out (engine/d3d11_section_timer.h), with the frame's GPU
//     period beside it and the heaviest pieces (`acc api focus: GPU`, `acc api focus: CPU`). Gate and census frames
//     count in neither. acc_api_focus_ab=N: from frame 1200 the focus views' work (every draw drawn again, DLAA, tone
//     mapping, paste) skipped every other N frames, the hooks still watching: `acc api focus: A/B`. With
//     acc_api_focus_ab_parts=1 the OFF windows take turns leaving out one part (the two-eye scene draws, the per-eye
//     passes' draws and dispatches, DLAA + tone mapping + paste) or all of it; the box is not pasted in any OFF window;
//     each window's first 30 frames count nowhere; the totals are the session's so far. acc_api_focus_ab_parts=2:
//     the OFF windows leave out every draw of ours (buffer writes, binds, clears kept), then every draw and our buffer
//     uploads, then all: what the work around the draws costs.
//   - Batching (acc_api_focus_batch, default 1; runs 4-6: the target switches around each re-issue cost ~2.8 ms): the
//     two-eye re-issues recorded on a deferred context of ours, each with the whole pipeline state and its parameter
//     buffers' contents of the moment, executed once when the game changes targets or before anything that could change
//     what a recorded draw reads (`acc api focus: batches`). acc_api_focus_ab_parts=4: OFF windows interleaved, all.
#pragma once

#include <cstdint>
#include <vector>

#include "../adapter.h"

struct ID3D11Device;
struct ID3D11Texture2D;

namespace acc {

struct ApiFocusConfig {
    bool on = false;
    bool base = true;       // step 2, the base pass
    bool after = true;      // step 3, velocity and translucency (with base)
    bool eyeCensus = true;  // log only: the per-eye passes' census at two gate frames (acc_api_eye_census)
    unsigned censusFrame = 0;  // also a census at this frame, whatever the gates (acc_api_census_frame)
    bool eyePasses = true;  // step 4, the per-eye passes (acc_api_focus_eye, with step 3)
    bool dlaa = true;       // step 5, each focus view through DLAA at the scene's end (acc_api_focus_dlaa, with step 4)
    bool dlaaEvaluate = true;  // false: its inputs only, no NGX (checks on any GPU)
    bool tone = true;       // step 5b, the tone mapping pass drawn again per focus view (acc_api_focus_tone, with dlaa)
    bool maskEyeLayout = true;  // mask passes (shadow projection): the pixel shader gets the eye's View laid out around
                                // the focus view (acc_api_focus_mask_eye)
    bool traceInEye = true;     // passes tracing through the screen (reflections) work in the eye's screen
                                // (acc_api_focus_trace_eye)
    bool gaze = true;           // step 7, the focus box follows the gaze (acc_api_focus_gaze, with [quad] gaze)
    bool gazeSweep = false;     // diagnostics: a gaze that circles slowly, for runs with nobody in the headset
                                // (acc_api_focus_gaze_sweep)
    bool compose = true;    // step 6, each focus view's final image into its eye's (acc_api_focus_compose, with tone)
    bool composed = false;  // the API path under QVFR: no paste, the layer composes from api_focus_atlas (adapter)
    double feather = 0.04;  // the blended edge, of the box's shorter side (acc_api_focus_feather, percent)
    bool outline = false;   // diagnostics: the box's edge drawn (acc_api_focus_outline)
    bool shaders = false;   // diagnostics: keep the shaders' code, write a pass's disassembly (acc_api_focus_shaders)
    double box = 0.30;      // of the eye's tangent span, both axes (composed: horizontally)
    double boxY = 0.30;     // composed: vertically
    double density = 1.50;  // focus pixels per eye pixel
    unsigned gateFirst = 300, gateEvery = 90, gateSamples = 8;
    bool gateImages = false;  // diagnostics: the gates save images to logs\captures (acc_api_gate_images; off: numbers only)
    unsigned gpuTimingEvery = 8;
    bool batch = true;        // step 8: the two-eye re-issues recorded and executed once per pass (acc_api_focus_batch)
    unsigned abFrames = 0;    // step 8 diagnostics: from frame 1200, the focus views' work off and on every this many frames
                              // (acc_api_focus_ab; 0: never off): GPU, CPU and frame time of each, in one session
    unsigned abParts = 0;     // the OFF windows take turns (acc_api_focus_ab_parts): 1 the scene draws, the per-eye passes,
                              // DLAA + tone + paste, all; 2 every draw (writes and binds kept), every draw and our buffer
                              // uploads, all; 3 every draw and upload, and the target switches, and every bind, all;
                              // 4 the batching (the two-eye draws interleaved as before), all  // step 8: GPU timestamps around our work in one frame of this many (acc_api_gpu_timing, 0: off)
};
ApiFocusConfig api_focus_config(const wchar_t* ini);

// xrCreateSession: the game's device; the immediate context's hooks installed. False: nothing installed.
bool api_focus_start(ID3D11Device* device, const ApiFocusConfig& config);
// Every xrEndFrame.
void api_focus_frame_end();
// Every stereo xrLocateViews (GameAdapter::qvfr_set_gaze): where each eye looks, as tangents (x right, y up) in that
// eye's frame; `tracked` false: no gaze sample (straight ahead, with the menu's offset).
void api_focus_set_gaze(const float (&tan)[2][2], const bool (&valid)[2], bool tracked);
void api_focus_stop();

// For tests.
struct ApiFocusTotals {
    unsigned long long frames = 0, reissued = 0, baseReissued = 0, skippedNoView = 0, skippedNoTwin = 0, twinsMade = 0,
                       syntheses = 0, viewWrites = 0, gates = 0, gbufferGates = 0, twinTextures = 0, srvsSwapped = 0,
                       velocityReissued = 0, translucentReissued = 0, velocityGates = 0, censusRecords = 0,
                       censusWithRect = 0, eyeDrawsReissued = 0, eyeDispatchesReissued = 0, cbsRewritten = 0,
                       lightGates = 0, screenRules = 0, fogTwins = 0, fogResamples = 0, dlaaRuns = 0, dlaaGates = 0, toneReissued = 0, toneCbsRewritten = 0, toneGates = 0, pastes = 0, maskDraws = 0, eyeLayoutViews = 0, traceDraws = 0, gazeSets = 0, boxMoves = 0;  // screenRules: screen-to-UV rules taken through the clip remap
    int focusSize[2] = {0, 0};
    double lastComposeSame[2] = {0, 0};  // the last compose gate's share of equal texels per eye (0-1)
    double lastDlaaBlockAgree[2] = {0, 0};  // the last DLAA gate's block-mean agreement per eye (0-1)
    double lastToneBlockAgree[2] = {0, 0}, lastTonePointAgree[2] = {0, 0}, lastToneRatio[2] = {0, 0};  // the last tone gate's, and focus/eye brightness
    int stageTargets = 0;          // the last stage gate's targets compared
    double lastStageWorst = 1;     // and its worst agreement over them and both eyes (0-1)
    double lastAgree[2] = {0, 0};  // the last depth gate's agreement at 0,0 per eye (0-1)
    int lastBest[2][2] = {};       // and its best offset
    double lastTargetAgree[8][2] = {};  // the last GBuffer gate's, per target and eye (0-1)
    int gbufferTargets = 0;             // targets it compared
    double lastVelocityAgree[2] = {0, 0};     // the last velocity gate's, per eye (0-1)
    double lastVelocityWritten[2] = {0, 0};   // the share of points with motion in the eye
    double lastVelocityRatio[2][2] = {};      // median focus/eye motion, per eye, x and y
    double lastVelocityDepthAgree[2] = {0, 0};  // its .zw depth where both moved (0-1; 0: no .zw)
    double lastLightAgree[2] = {0, 0};  // the last light gate's (lit scene colour), per eye (0-1)
    double lastLightRatio[2] = {0, 0};  // its focus/eye brightness
    unsigned long long batchedDraws = 0, batches = 0;
    unsigned long long rewriteHits = 0, rewriteMisses = 0, poolHits = 0;
    unsigned long long gridRemaps = 0;  // focus light grids made (UE's ForwardLightData grid, per eye and frame)  // parameter buffer rewrites cached, pooled  // step 8: two-eye re-issues recorded, lists executed
    int lastFlipLargest[2] = {0, 0};    // its flip check: the largest region of 16-pixel blocks flipped one way
    double lastFlipShare[2] = {0, 0};   // and the share of lit blocks flipped (0-1)
};
ApiFocusTotals api_focus_totals();

// The API path composed by the layer (ApiFocusConfig::composed): each focus view `width` x `height` pixels for a box of
// `boxX` x `boxY` of the eye's tangent span (any thread; taken at the next frame's start, every twin made again).
void api_focus_set_layout(int width, int height, double boxX, double boxY);
// Tests: the composed path switched on after the start (a QVFR launch sets it through the adapter).
void api_focus_test_set_composed(bool on);
// Tests: eye `e`'s focus light grid as last made (2 uints a cell) and its sizes: focus cells x, y, depth slices, the focus
// cells' shift, the eye's cells across, the eye's shift. False: none made.
bool api_focus_test_grid(int e, std::vector<uint32_t>& values, uint32_t (&dims)[6]);
// The atlas's cell: every view's region fits one (GameAdapter::qvfr_target_sizes).
void api_focus_cell(int (&cell)[2]);
// This frame's record for the layer's composition (Views4Frame: tangents left, right, up, down; the focus views
// off-centre, unturned). False: none yet.
bool api_focus_record(simqvfr::Views4Frame& frame);
// xrEndFrame, the game's render thread: the eyes' submitted regions and the focus views' final images copied into one
// texture of four cells (eyes on top, focus views below), each view's region (u0, v0, du, dv). Null: nothing to
// compose this frame (no focus views made, another thread, formats that don't copy).
ID3D11Texture2D* api_focus_atlas(ID3D11Texture2D* const (&eyes)[2], const XrRect2Di (&rects)[2], float (&uv)[4][4]);

}  // namespace acc
