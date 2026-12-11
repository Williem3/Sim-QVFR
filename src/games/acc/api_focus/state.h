// ACC's API route: shared state, types and helpers every part of src/games/acc/api_focus/ uses.
// What the rest of the route (src/games/acc/api_focus/) uses from state.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/gpu_cost.h"

namespace acc {

namespace api_focus_impl {

extern uint64_t marksDraws, marksDispatches, marksBatches;
FILE* open_write(const wchar_t* path, const wchar_t* mode);

constexpr int kSlots = 8;            // constant buffer slots looked at per stage

constexpr UINT kViewBytes = 8192;    // UE's View pool size in ACC (2026-11-15 census)

constexpr UINT kInstancedBytes = 4096;  // InstancedView's

constexpr int kMaxView = 8190;  // a focus view at most (the atlas holds two across: 16384 pixels)

constexpr int kGap = 2;              // between the pair's two views, as UE lays out its eyes

extern ApiFocusConfig config;
extern ComPtr<ID3D11Device> device;
extern ComPtr<ID3D11DeviceContext1> context1;
extern std::mutex mutex;
extern ApiFocusTotals totals;
extern std::atomic<uint64_t> frame;

// R2, the cut (docs/recon-acc.md "R2: room in ACC's targets"): the eyes drawn at the live periphery's share of their
// size, into the top left of ACC's own targets laid out as the focus pair is (eye 1 at cutW + 2), up to ACC's DLSS,
// which upscales them to their output. cutPhase: the cut's set swapped in around one of ACC's own draws.
// A clear of a game texture that has no twin yet, this frame: the twin made later in the frame (at the first redraw
// into it) takes it. ACC's render-target pool hands out a new texture now and then; its twin was made after ACC
// cleared it, uninitialised, and the focus views read that for one frame: the decal buffers' twins (three format-90
// eye-size targets before the base pass) left the road, kerbs and stands at a third of their light, the "black road"
// flashes in the focus area (2026-11-25: 11 of 11 events in three runs fell on such a twin's creation).
struct PendingClear {
    uint64_t frame = ~0ull;
    float color[4] = {};
    D3D11_RENDER_TARGET_VIEW_DESC view{};
};

extern std::unordered_map<ID3D11Resource*, PendingClear> pendingClears;
extern uint64_t noteClearsNoTwin, noteClearsReplayed;
extern bool cutPhase;
extern bool toneEyeVs, cutHeldOff;
extern bool cutLegacy;
extern bool toneKeepBigVs;
extern bool toneWhiteInputs, focusAllOff;
extern bool toneVignetteFix;
extern ComPtr<ID3D11Buffer> toneVsFixed[2];
extern UINT toneVsFixedBytes[2];
extern int abForce;
extern bool focusComposeOff;

// The last 240 frames' counters (development builds), written to the log at Ctrl+Alt+D: the road pop-in is
// intermittent, so the press after seeing it shows the frames before.
struct FrameNote {
    uint64_t frame = 0, prepass = 0, base = 0, eyeDraws = 0, eyeDispatches = 0, dlssEvals = 0, gameDraws = 0,
             gamePairDraws = 0, batched = 0, fallback = 0, noView = 0, noTwin = 0, otherDepth = 0, maskDraws = 0,
             lights = 0, d36 = 0, d36Box = 0, maskClears = 0, lightCbs = 0, clearsNoTwin = 0, clearsReplayed = 0;
    bool tone0 = false, tone1 = false, dlaa = false, record = false;
    double ms = 0;
};

extern FrameNote frameNotes[240];
extern uint64_t frameNoteCount, frameNoteSeq;
extern uint64_t gameDrawsNow, gamePairDrawsNow;
extern uint64_t noteBatched, noteFallback, noteNoView, noteNoTwin, noteOtherDepth, noteMask;
extern ComPtr<ID3D11Texture2D> maskGameNow, maskTwinNow;
extern uint64_t noteLights, note36, note36Box, noteMaskClear, noteLightCbs;
extern ComPtr<ID3D11Texture2D> afterLights, afterLightsNow;

// The two-eye depth-only draws (counted as prepass) of this frame and the last, by what they are: on the frames where
// the focus views lose their direct light their count jumps by 25-60 (2026-11-25 rings 2206, 3133); the extra ones are
// logged with their state (development builds, the first 6 jumps).
struct PrepassSig {
    const void* vs;
    const void* ps;
    UINT count, instances;
    UINT depthWrite, depthFunc, stencil, stencilRef, writeMask, targets;
    bool operator<(const PrepassSig& o) const {
        return std::tie(vs, ps, count, instances, depthWrite, depthFunc, stencil, stencilRef, writeMask, targets) <
               std::tie(o.vs, o.ps, o.count, o.instances, o.depthWrite, o.depthFunc, o.stencil, o.stencilRef, o.writeMask,
                        o.targets);
    }
    bool operator==(const PrepassSig& o) const { return !(*this < o) && !(o < *this); }
};

extern std::vector<PrepassSig> prepassNow, prepassLast;
void note_prepass_frame(uint64_t frameNo);
extern double frameNoteLast;
void print_frame_notes();
ID3D11ShaderResourceView* white_srv();
extern bool cutReadsLastOutput;
extern std::string cutOutputSlots;
extern double wantCut;
extern double cutScale;
extern int cutGap;

constexpr double kMinCut = 0.5;  // NGX's lowest render size for ACC's DLSS feature, of its output

extern int cutW, cutH;
int cutW_(), cutH_();
int cutH_();
extern double abCpuMs[kAbGroups], abWallMs[kAbGroups], abGpuMs[kAbGroups], abFrameCpuStart, abLastFrameEnd;
extern uint64_t abFrames[kAbGroups], abGpuFrames[kAbGroups];
extern bool abWasOff, abResetDlaa;

// Frames the focus views are drawn but not shown after a gap (run 7, 2026-11-16: the user saw a black box right as
// they came back: their first frames' histories, last frame's matrices and DLAA's, are seconds old).
constexpr int kWarmFrames = 3;
extern int warmFrames;
extern int64_t abWindow;
extern int abWindowSkip;
extern double abWindowMs;
extern uint64_t abWindowN;
extern double abDeltaSum[kAbGroups], abDeltaSq[kAbGroups];
extern int abDeltaN[kAbGroups];
void ab_window_done();
extern double cutHookMs;

struct ObserverClock {  // an observer's CPU time, into `into`
    double& into;
    double t0 = 0;
    uint64_t tk = 0;    // acc_rt_clock_lean: the time-stamp counter at the start
    bool lean = false;
    explicit ObserverClock(double& d);
    ObserverClock(double& d, uint64_t startTicks);  // (a hook's own read of the counter: one read fewer)
    ~ObserverClock();
};

double qpc_ms();

}  // namespace api_focus_impl

}  // namespace acc
