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
#include <string>
#include <vector>

#include "../adapter.h"

struct ID3D11Device;
struct ID3D11Texture2D;
struct ID3D11DeviceContext;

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
    bool lightEyeMarch = true;   // ... and its contact shadows marched over the eye's own depth (add_eye_march)
    bool lightEyeLayout = true;  // the deferred directional light: the eye's View laid out (its contact shadows the eye's)
    bool maskEyeLayout = true;  // mask passes (shadow projection): the pixel shader gets the eye's View laid out around
                                // the focus view (acc_api_focus_mask_eye)
    bool traceInEye = true;     // passes tracing through the screen (reflections) work in the eye's screen
                                // (acc_api_focus_trace_eye)
    bool traceUpscale = true;   // ... and are not traced again for the focus views: the eye's image of such a pass is
                                // resampled smoothly into the focus view's (acc_api_focus_trace_upscale). The eye is
                                // the low-resolution periphery, and rays traced through it for a focus view several
                                // times denser land in steps of an eye texel (streaks and blocks, 2026-11-23)
    bool aoUpscale = true;      // the screen-space ambient occlusion pass (a full-screen draw into an 8-bit single-
                                // channel target, reading the eye's HZB) the same way: the eye's image resampled
                                // (acc_api_focus_ao_upscale). Drawn again it differed most along the focus view's
                                // border (2026-11-23 19:21 dumps: 74-95% of points agree)
    bool traceHybrid = true;    // ... and then the tracing pass IS drawn again, in the focus view's own screen (its own
                                // depth pyramid: sharp, this frame's), over that resampled image: where its rays hit
                                // inside the focus view its own reflection shows, where they leave it the eye's does
                                // (acc_api_focus_trace_hybrid). The eye's image alone trailed behind a moving head at
                                // the periphery's resolution (2026-11-23 20:17: gone with the eye's image off). The
                                // filter's image for the focus view is then that hybrid image, unfiltered
    bool hybridGameFilter = true;  // the hybrid image then goes through the GAME's own reflection filter, dispatched
                                   // again for the focus view (its own history, at the focus view's size): the game's
                                   // look. Off: the blur below in its place (acc_api_focus_hybrid_game_filter). That
                                   // filter failed for the focus views before because its viewport's last pixel
                                   // (X1+W-1, H-1 as integers) wasn't in the value map: with ACC's DLSS on the focus
                                   // view was cut at the eye's 1039x834 (the hard-edged block of 2026-11-23 19:21)
    unsigned reflectionBlur = 6;  // the hybrid image's grain taken out in place of the game's filter: a blur of this
                                  // many focus pixels each way (0: none), kept on each surface by its depth (a
                                  // surface's device depth is a plane across the screen: texels off that plane don't
                                  // count). No history, so nothing trails (acc_api_focus_reflection_blur). The user,
                                  // 2026-11-23: the hybrid "the most stable but ridiculously grainy"
    bool bloomUpscale = true;   // without DLSS, the tone mapping pass's bloom for a focus view is the eye's bloom image
                                // resampled (acc_api_focus_bloom_upscale): the bloom chain below quarter size has no
                                // focus twins, so the focus chain mixed in the eye's small images pixel for pixel
                                // (rows of lights that aren't there; the focus image far darker than the eye's)
    bool filterFromTrace = false;  // the reflection filter's image for a focus view from the eye's UNFILTERED tracing
                                   // image of this frame (no history in it: nothing can trail behind a moving head;
                                   // grainier), not the eye's filtered one (acc_api_focus_filter_from_trace)
    bool upscaleByDepth = true; // those resamples follow the focus view's own depth: each focus pixel takes the eye's
                                // texels that lie on its surface (weighted by how close their depth is to its own),
                                // so the eye's coarse edges don't show beside the focus view's sharp ones
                                // (acc_api_focus_upscale_depth; 2026-11-23 19:51: a beam's AO outline beside the beam,
                                // moving with the head; a shimmering shade around a rail)
    bool toneEyeScreen = true;  // without DLSS, the eye-size tone mapping pass is drawn for a focus view over the whole
                                // eye's screen (a viewport of the eye at the focus view's density, cut to the focus
                                // view): its vignette is then the eye's at that place, not one across the focus view
                                // (acc_api_focus_tone_eye_screen)
    bool boxMatrices = true;    // a draw's own box -> clip and SV_Position -> box matrices (decals, AO volumes) taken
                                // to the focus view (acc_api_focus_box_matrices)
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
    // [experiment] acc_gpu_marks=1 (development): GPU progress marks (engine/gpu_marks.h) for the session's first 600
    // frames and 300 after every new focus size; a stall or a removed device logs the draw the GPU stopped at.
    bool gpuMarks = false;
    // [experiment] acc_fixation (default 1): the focus boxes converge at ACC's depth where the eyes look (0: parallel)
    bool fixation = true;
    bool gpuGame = false;  // diagnostics: ACC's own draws, dispatches and clears timed too, by size (acc_api_gpu_game)
    // The settings resilience fixes ([experiment], default 1): scene colour known by identity (the base pass's target 0)
    // in R11G11B10_FLOAT as well as 16-bit float, and float targets of their own in R11G11B10_FLOAT taken
    // (acc_scene_colour_any_format); the final (tone) image in R10G10B10A2 as well as 8 bits, composed into the atlas by a
    // draw where the eyes' images are of another format (acc_tone_any_final_format).
    bool sceneColourAnyFormat = true;
    bool toneAnyFinalFormat = true;
    // Phase 4 (default 1, flipped with the two above): ACC's final image two eyes wide with no gap taken (AA at TAA,
    // FSR's output: acc_tone_no_gap_target); one tone pass per eye a frame, never one reading an 8-bit image
    // (acc_tone_single_claim).
    bool toneNoGapTarget = true;
    bool toneSingleClaim = true;
    // Phase 6 ([experiment] acc_cut_uv_rewrite, default 0; flipped with the others): the cut rewrites the eye's
    // normalised values (output ratios, the right eye's centre in pixels, its UV minimum beside its maximum)
    bool cutUvRewrite = true;
    // Phase 7 ([experiment] acc_mirror_stale_view, default 0; flipped with the others): a View that is no eye's, bound
    // only in the pixel stage of a draw with no pixel shader, doesn't make the draw another View's (ACC's mirror frames)
    bool mirrorStaleView = true;
    // Phase 8 ([experiment] acc_dlaa_output_format, default 0; flipped with the others): our DLSS output in the format of
    // ACC's DLSS output (R16G16B16A16 while ACC's scene colour is R11G11B10 at Effects below Epic)
    bool dlaaOutputFormat = true;
    // [experiment] acc_settings_ab_seconds (default 0: off): both fixes flipped together every this many seconds (on,
    // off, on, ...), each flip logged, shown in the headset and captured once; the ledger's fixes= says which.
    unsigned settingsAbSeconds = 0;
    bool batch = true;        // step 8: the two-eye re-issues recorded and executed once per pass (acc_api_focus_batch)
    unsigned abFrames = 0;    // step 8 diagnostics: from frame 1200, the focus views' work off and on every this many frames
                              // (acc_api_focus_ab; 0: never off): GPU, CPU and frame time of each, in one session
    unsigned abParts = 0;     // the OFF windows take turns (acc_api_focus_ab_parts): 1 the scene draws, the per-eye passes,
                              // DLAA + tone + paste, all; 2 every draw (writes and binds kept), every draw and our buffer
                              // uploads, all; 3 every draw and upload, and the target switches, and every bind, all;
                              // 4 the batching (the two-eye draws interleaved as before), all  // step 8: GPU timestamps around our work in one frame of this many (acc_api_gpu_timing, 0: off)
};
ApiFocusConfig api_focus_config(const wchar_t* ini);
// [experiment] acc_mvr_late_twins (after api_focus_config): D3D11's device creation hooked until the first frame, so
// the shaders ACC makes before its session are kept (their MVR twins used while round 4 is on).
void api_focus_early_hook();
// Tests: round 4's logging path run dry (no device, no game): the A/B's phases, the 900-frame lines, the self-check.
void api_focus_test_round4_dry_run();
// Tests (acc_rt_round5_log_test): round 5's logging path run dry (acc_rt_ab=3's three phases, the gates' and the exact
// compare's tallies, one buffer that differs), then the 900-frame lines and the self-check; the log file holds them.
void api_focus_test_round5_dry_run();

// xrCreateSession: the game's device; the immediate context's hooks installed. False: nothing installed.
bool api_focus_start(ID3D11Device* device, const ApiFocusConfig& config);
// Every xrEndFrame.
void api_focus_frame_end();
// [experiment] baseline=1 (ACC as it is) with acc_baseline_draws=1 (default): the game's direct draws counted, "acc
// baseline draws:" every 900 frames (to match the QVFR run's traffic). Start at the session (false: not hooked), the
// frame end at each frame's end, stop at the session's end.
bool api_focus_baseline_start(ID3D11Device* device);
void api_focus_baseline_frame_end();
void api_focus_baseline_stop();
// [experiment] acc_native_probe=1 (with the above): one frame in 300 sampled, ACC's scene targets against its eyes'
// viewports, "acc native room probe:" every 900 frames (room_census.h); call before the session starts
void api_focus_baseline_probe(const wchar_t* ini);
// acccpu3c: [experiment] baseline_match=WxH, the QVFR run's cut eyes the baseline's drawn eyes are checked against
void api_focus_baseline_config(const wchar_t* ini);
// Every stereo xrLocateViews (GameAdapter::qvfr_set_gaze): where each eye looks, as tangents (x right, y up) in that
// eye's frame; `tracked` false: no gaze sample (straight ahead, with the menu's offset).
void api_focus_set_gaze(const float (&tan)[2][2], const bool (&valid)[2], bool tracked);
void api_focus_stop();
// The distance in metres to where the eyes look (ACC's scene depth at the left focus box's centre), smoothed; 0: none
// (off, or no read yet). Any thread.
double api_focus_fixation_m();
// Where the fixation read looks: the left eye's gaze tangents with no convergence (GameAdapter::qvfr_set_fixation_aim);
// `valid` false: the left box's centre. Any thread.
void api_focus_set_fixation_aim(const float (&tan)[2], bool valid);

// For tests.
struct ApiFocusTotals {
    unsigned long long frames = 0, reissued = 0, baseReissued = 0, skippedNoView = 0, skippedNoTwin = 0, twinsMade = 0,
                       syntheses = 0, viewWrites = 0, gates = 0, gbufferGates = 0, twinTextures = 0, srvsSwapped = 0,
                       velocityReissued = 0, translucentReissued = 0, velocityGates = 0, censusRecords = 0,
                       censusWithRect = 0, eyeDrawsReissued = 0, eyeDispatchesReissued = 0, cbsRewritten = 0,
                       lightGates = 0, screenRules = 0, fogTwins = 0, fogResamples = 0, dlaaRuns = 0, dlaaGates = 0, toneReissued = 0, toneCbsRewritten = 0, toneGates = 0, pastes = 0, maskDraws = 0, screenLights = 0, eyeMarches = 0, eyeLayoutViews = 0, traceDraws = 0, gazeSets = 0, boxMoves = 0, cutBufferKept = 0, cutRulesKept = 0, cutPairsMapped = 0, roundPairsMapped = 0;  // screenRules: screen-to-UV rules taken through the clip remap
    // Phase 4: tone passes taken as an eye's second in a frame (a double claim); the tone pass's eye-layout colour
    // texture made (again), and its MB (2026-12-02 FSR: 1.1 GB made every frame)
    unsigned long long toneSecondClaims = 0, virtualColourMade = 0;
    unsigned long long cutUvRects = 0;
    unsigned long long dlssTwinRefused = 0;  // our DLSS output refused by ACC's DLSS output twin (formats of two families)  // acc_cut_uv_rewrite: right-eye UV minimums rewritten beside their maximum
    unsigned long long mvrFocusDraws = 0, mvrNoTwinDraws = 0;  // two-eye draws drawn with their focus views through MVR, and not
    double virtualColourMB = 0;
    int focusSize[2] = {0, 0};
    unsigned long long focusResizes = 0, focusRemakes = 0;  // the focus views made again at a new size (live changes, the HZB, the DLSS mode)
    double focusDensityLimited = 1;  // the shown focus size / the chosen one, the room limiting it (1: as chosen)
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
    unsigned long long aoResamples = 0, traceComputeResamples = 0;  // the AO pass; compute passes fed by a tracing pass
    unsigned long long reflectionBlurs = 0;
    unsigned long long traceHybrids = 0, filterCopies = 0, bloomResamples = 0;
    unsigned long long filterFromTrace = 0;  // filter outputs taken from the unfiltered tracing image
    unsigned long long poseChecks = 0;      // dump frames' pose checks (the focus depth against the eye's, moved about)
    int lastPoseBest[2][2] = {};            // the last one's best offset per eye, eye pixels
    unsigned long long depthResamples = 0;  // of all those, the ones done by depth
    unsigned long long traceResamples = 0;  // tracing passes whose eye image was resampled into the focus view
    unsigned long long toneEyeScreens = 0;  // eye-size tone passes drawn over the eye's screen for a focus view
    unsigned long long dumpPasses = 0;  // per-eye passes compared on dump frames (Ctrl+Alt+D), and those marked
    unsigned long long dumpPassesMarked = 0;
    unsigned long long boxDraws = 0;    // per-eye draws whose own box matrices were taken to the focus view
    unsigned long long gridRemaps = 0;  // focus light grids made (UE's ForwardLightData grid, per eye and frame)  // parameter buffer rewrites cached, pooled  // step 8: two-eye re-issues recorded, lists executed
    int lastFlipLargest[2] = {0, 0};    // its flip check: the largest region of 16-pixel blocks flipped one way
    double lastFlipShare[2] = {0, 0};   // and the share of lit blocks flipped (0-1)
};
ApiFocusTotals api_focus_totals();

// The API path composed by the layer (ApiFocusConfig::composed): each focus view `width` x `height` pixels for a box of
// `boxX` x `boxY` of the eye's tangent span (any thread; taken at the next frame's start, every twin made again).
void api_focus_set_layout(int width, int height, double boxX, double boxY);
// The focus views' DLSS ([dlss] focus_scale, focus_preset; launch and live, any thread): drawn at `focusScalePercent` of
// their size each way and upscaled to it by our DLSS (100: DLAA), with NGX preset `preset` (0: its default). Drawn at
// the size shown while ACC's own DLSS is off or ours can't run. Taken at a frame's start (a new mode: every twin again).
void api_focus_set_dlss(int focusScalePercent, int preset);
// The focus views' leaf edges, percent of the way to the eyes' coarser cut: trees (instanced foliage), fences (the rest).
void api_focus_set_leaf_edges(int trees, int fences);
// How the last frame drew the focus views: 0 multi-view off, 1 NVIDIA's multi-view rendering, 2 Sim-QVFR's own
// (instancing), 3 on but in passes of their own (the overlay's Fallback).
int api_focus_multi_view_way();
// R2 (docs/recon-acc.md): the periphery at `scale` (<= 1) of the size ACC was launched with, live: the eyes drawn into
// their targets' corner up to ACC's DLSS, which upscales them to their output. 1: as launched.
void api_focus_set_cut(double scale);
// R2's room (option B): ACC renders `scale` times its output on both axes before its DLSS; the eyes are cut to their
// output size (times the live periphery's share) in the corner. 1: none.
void api_focus_set_room(double scale);
// The room without ACC's DLSS: the layer offered ACC `scale` times the periphery's size, so its targets hold the room;
// the cut draws the eyes at the periphery's size in their corner through ACC's whole post chain, and the eyes' images
// handed to the compositor are taken from that corner (api_focus_atlas).
void api_focus_set_room_no_dlss(bool on);
// Tests: a development switch flipped (1 the AO resample, 2 the reflections' resample, 3 the filter from the unfiltered
// tracing image), as Ctrl+Alt+1 / 2 / 3 do in development builds.
void api_focus_test_switch(int which);
// Tests: `n` more gate frames, from the next frame on.
void api_focus_test_more_gates(unsigned n);
// Tests: everything made again at the next frame (as a new size past the twins would), at the same sizes.
void api_focus_test_remake();
// Tests: the next frame is a dump frame (development builds: Ctrl+Alt+D).
void api_focus_test_dump();
// Tests: the composed path switched on after the start (a QVFR launch sets it through the adapter).
void api_focus_test_set_composed(bool on);
// Tests: eye `e`'s focus light grid as last made (2 uints a cell) and its sizes: focus cells x, y, depth slices, the focus
// cells' shift, the eye's cells across, the eye's shift. False: none made.
bool api_focus_test_grid(int e, std::vector<uint32_t>& values, uint32_t (&dims)[6]);
// Tests: the value map built for this geometry (a pass after the eye's DLSS, outside the cut: the eyes `eyeW` x `eyeH`,
// the right one at `eyeX1`, in targets `bufferW` x `bufferH`; the focus views `focusW` x `focusH` in their twins) and
// the eye float2 (x, y) taken through it as a cb rewrite does; false: either value left as the eye's.
// `cut`: the cut instead (the eyes ACC's Views, `focusW` x `focusH` the cut's size in the same targets).
struct ApiFocusTestGeometry {
    int eyeW = 0, eyeH = 0, eyeX1 = 0, bufferW = 0, bufferH = 0, focusW = 0, focusH = 0;
    bool cut = false;
};
bool api_focus_test_map_float2(const ApiFocusTestGeometry& g, float x, float y, float& ox, float& oy);
// Tests (phase 6): the cut's map for that geometry with acc_cut_uv_rewrite `uv` and the eyes handed over at `outW` x
// `outH`, the floats `in` (n of them, a buffer's) taken through it as focus_cb takes a right-eye pass's buffer (`eye`);
// how many changed.
int api_focus_test_cut_floats(const ApiFocusTestGeometry& g, bool uv, int outW, int outH, int eye, const float* in, float* out, int n);
// Tests (phase 6): the picture probe on `texture` (a device of its own: WARP), its four rectangles (x, y, w, h), read back
// at once: the sample the brightness probe logs.
struct ApiFocusPictureRects {
    unsigned r[4][4] = {};
};
bool api_focus_test_picture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture,
                            const ApiFocusPictureRects& rects, double (&luma)[4], double (&black)[4]);
// Tests: the map api_focus_test_map_float2 last built (eye value -> focus value; pixel counts; values standing for two).
struct ApiFocusTestMap {
    std::vector<std::pair<double, double>> entries, pixels;
    std::vector<double> ambiguous;
};
const ApiFocusTestMap& api_focus_test_last_map();
// Tests ([experiment] acc_rt_scan_prefilter): focus_cb's full scan with and without the prefilter on `buffers` random
// parameter buffers made from geometry `g`'s value map (its values exact and at the tolerances' edges, its float2 pairs,
// screen-to-UV rules, round values, pixel counts as integers' bits, NaN, infinities, denormals), each for eye 0, eye 1
// and a two-eye pass (in the cut: with and without last frame's DLSS output bound), and as many plain buffers (ordinary
// floats, a few of the map's), timed. Every float's bits, the screen rules found and the counts compared; true: all equal.
struct ApiFocusScanCheck {
    uint64_t buffers = 0, floats = 0, changed = 0, tested = 0, mismatches = 0;
    uint64_t cutUvRects = 0;  // eye rectangles rewritten (acc_cut_uv_rewrite, the cut), without the prefilter
    uint64_t plainFloats = 0, plainTested = 0, plainChanged = 0;
    double plainMsOff = 0, plainMsOn = 0;  // the plain buffers' scans: without, with the prefilter
    size_t entries = 0, pairSets = 0, bufferValues = 0;  // the map's sizes
    // [experiment] acc_rt_layout_ops (`layouts` > 0): buffers scanned frame after frame from their layout entry,
    // against the full scan each frame (mismatches counted in both)
    uint64_t layoutFrames = 0, layoutHits = 0, layoutFails = 0, layoutRerun = 0, layoutFloats = 0, layoutMismatches = 0;
    double layoutMsFull = 0, layoutMsLayout = 0;  // those frames: the full scans', the layout path's (with its full scans)
    // [experiment] acc_rt_layout_fast: the same frames through a second entry as round 5 asks it (first, no key hash, no
    // scratch copy, the four-words compare), against the full scan; a hit's time both ways (round 4: the key's hash, the
    // scratch copy and the word-by-word compare before the steps)
    uint64_t layoutFastHits = 0, layoutFastMismatches = 0;
    double layoutHitMsRound4 = 0, layoutHitMsRound5 = 0;
    // acccpu3: the same frames through focus_cb's own scan stage (scan_stage) as it calls it: asked of the entry first
    // with a stale scratch (it held, it gave up: the hit-then-fail sequence), against the full scan
    uint64_t stageFirstHits = 0, stageFirstFails = 0, stageMismatches = 0;
    std::string first;  // the first mismatch, described
};
bool api_focus_test_scan_check(const ApiFocusTestGeometry& g, unsigned seed, int buffers, ApiFocusScanCheck& out,
                               int layouts = 0);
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
