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
//     at its end, each GBuffer target's twin against the eye's. Only each eye's box region is read back. Images below
//     99% (depth) and 95% (targets) in logs\captures. Log `acc api focus: depth gate`, `acc api focus: gbuffer gate`.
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
#pragma once

struct ID3D11Device;

namespace acc {

struct ApiFocusConfig {
    bool on = false;
    bool base = true;       // step 2, the base pass
    bool after = true;      // step 3, velocity and translucency (with base)
    bool eyeCensus = true;  // log only: the per-eye passes' census at two gate frames (acc_api_eye_census)
    bool eyePasses = true;  // step 4, the per-eye passes (acc_api_focus_eye, with step 3)
    double box = 0.30;      // of the eye's tangent span, both axes
    double density = 1.50;  // focus pixels per eye pixel
    unsigned gateFirst = 300, gateEvery = 90, gateSamples = 8;
};
ApiFocusConfig api_focus_config(const wchar_t* ini);

// xrCreateSession: the game's device; the immediate context's hooks installed. False: nothing installed.
bool api_focus_start(ID3D11Device* device, const ApiFocusConfig& config);
// Every xrEndFrame.
void api_focus_frame_end();
void api_focus_stop();

// For tests.
struct ApiFocusTotals {
    unsigned long long frames = 0, reissued = 0, baseReissued = 0, skippedNoView = 0, skippedNoTwin = 0, twinsMade = 0,
                       syntheses = 0, viewWrites = 0, gates = 0, gbufferGates = 0, twinTextures = 0, srvsSwapped = 0,
                       velocityReissued = 0, translucentReissued = 0, velocityGates = 0, censusRecords = 0,
                       censusWithRect = 0, eyeDrawsReissued = 0, eyeDispatchesReissued = 0, cbsRewritten = 0,
                       lightGates = 0, screenRules = 0, fogTwins = 0, fogResamples = 0;  // screenRules: screen-to-UV rules taken through the clip remap
    int focusSize[2] = {0, 0};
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
};
ApiFocusTotals api_focus_totals();

}  // namespace acc
