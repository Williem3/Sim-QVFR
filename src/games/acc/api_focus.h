// ACC's API-level QVFR, R1 step 1 ([experiment] acc_api_focus=1, with baseline=1: ACC's own two eyes; docs/recon-acc.md
// "API-level QVFR + multi-view: fit", route R1): each two-eye depth prepass draw is drawn once more into a focus-size
// twin of UE's depth target, with the eyes' View buffers swapped for their focus views' (focus_view.h) and the focus
// pair's viewport, through Direct3D alone (engine/context_hooks.h): no game code hooked, no game memory read or
// written. What the headset shows doesn't change; the gate measures the twin:
//   - View buffers: UE writes them by UpdateSubresource or Map; a CPU copy of every 4 and 8 KB constant buffer is kept
//     as it is written, and each eye View's focus twin made from it when it changed (or the focus box did).
//   - The focus box: acc_api_focus_box percent of the eye's tangent span (default 30), centred straight ahead (no gaze
//     yet), at acc_api_focus_density percent of the eye's pixels per tangent (default 150). The pair laid out as UE
//     lays out its eyes: left at 0,0, right 2 px after it, one viewport over both.
//   - The depth gate (from frame acc_api_gate_first, default 300, every acc_api_gate_every = 90 frames, until
//     acc_api_gate_samples = 8 have counted; a gate whose focus boxes are 90% empty depth, menus or loading, doesn't
//     count: the samples land in the first seconds on track): after a frame's prepass, the twin's depth against the
//     eye's at the same points
//     (the focus pixel mapped back through the clip remap), per eye: agreement at offset 0,0 and the best offset within
//     2 eye pixels. Log `acc api focus: depth gate`.
#pragma once

struct ID3D11Device;

namespace acc {

struct ApiFocusConfig {
    bool on = false;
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
    unsigned long long frames = 0, reissued = 0, skippedNoView = 0, skippedNoTwin = 0, twinsMade = 0, syntheses = 0,
                       viewWrites = 0, gates = 0;
    int focusSize[2] = {0, 0};
    double lastAgree[2] = {0, 0};  // the last gate's agreement at 0,0 per eye (0-1)
    int lastBest[2][2] = {};       // and its best offset
};
ApiFocusTotals api_focus_totals();

}  // namespace acc
