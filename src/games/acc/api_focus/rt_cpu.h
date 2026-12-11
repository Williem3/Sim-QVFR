// ACC's API route: the render thread's CPU, measured piece by piece (rt_cpu.h).
// What the rest of the route (src/games/acc/api_focus/) uses from rt_cpu.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include <atomic>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>

#include "games/acc/room_census.h"
#include "games/acc/rt_cpu.h"
#include "games/acc/api_focus/common.h"

namespace acc {

namespace api_focus_impl {

extern bool rtMemoOn, rtAgeOn, rtStateOn;
extern bool rtBigOn, rtPrefilterOn, rtSlotKeepOn, rtSlotCheck;
extern bool rtLayoutOn;
extern bool rtAb;
extern bool rtCutsNow;
bool rt_memo();
bool rt_age();
bool rt_state();
bool rt_prefilter();
bool rt_slot_keep();
bool rt_layout();
extern bool rtBufInfoOn, rtMvrPlanOn, rtMvrStickyOn, rtUploadReuseOn, rtRecordLeanOn;
extern bool rtCheck;
extern bool rtSrvExactOn;
extern bool rtSteady;
extern int rtAbMode;
extern rt::Round4Phase rt4Now;
bool rt_bufinfo();
bool rt_mvr_plan();
bool rt_mvr_sticky();
bool rt_upload_reuse();
bool rt_record_lean();
extern bool rtClockLeanOn, rtDispatchCutOn, rtUploadRingOn, rtUploadTopupOn, rtLayoutFastOn;
extern bool rt5Now;
bool rt_clock_lean();
bool rt_dispatch_cut();
bool rt_upload_topup();
bool rt_layout_fast();
extern bool rtRoomInputsOnce, rtBoundMirror, rtBoundMirrorCheck;
extern bool rtTrimsOn;
extern uint64_t rtTrimSwaps;
extern std::atomic<bool> rtFlatHash;
extern bool rtFlatHashSet;

struct PtrHash {
    size_t operator()(const void* p) const noexcept {
        if (!rtFlatHash.load(std::memory_order_relaxed))
            return std::hash<const void*>{}(p);
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)) >> 4;  // (16-byte aligned: low bits zero)
        x *= 0x9E3779B97F4A7C15ull;
        return static_cast<size_t>(x ^ (x >> 32));
    }
};

template <typename K, typename V>
using PtrMap = std::unordered_map<K, V, PtrHash>;

// acc_rt_bound_mirror: the targets the game bound (on_targets), its depth target's texture worked out once there.
// Raw pointers: the context holds the bound views, a view its texture. Not valid (read back instead) until the game's
// first bind, and from a bind we don't keep (inside ACC's DLSS: NGX's own) to the game's next. ClearState: none bound.
// Our own binds go round the hooks and are put back as they were (StateGuard) before the game's next call.
struct BoundTargets {
    bool valid = false;
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11Texture2D* dsvTex = nullptr;
};
extern BoundTargets boundMirror;
extern uint64_t boundMirrorUses, boundMirrorReads, boundMirrorChecked, boundMirrorDiffer;
extern uint64_t roomInputsLooked, roomInputsSkipped, edgeRejected, edgeTried;
extern bool rtFogKeepOn;
extern bool rt5FogKeepNow, rt5StateOnceNow;
bool rt_fog_keep();
extern bool rtStateOnceOn;
bool rt_state_once();

// Why the state left was put back ("acc rt state once:") and why a draw fell back to the old way
enum SoWhy {
    kSoSignature, kSoOtherDraw, kSoRedraw, kSoDispatch, kSoClear, kSoTargets, kSoOurWork, kSoFrameEnd, kSoCheck,
    kSoFellBack, kSoOff, kSoWhyCount
};

const char* const kSoWhyNames[kSoWhyCount] = {"a new signature", "a draw not cut",  "the focus views' redraw",
                                              "a dispatch",      "a clear",         "targets",
                                              "our work",        "the frame's end", "the binding check",
                                              "a draw falling back", "state once off"};

enum SoFell { kSoFellExact, kSoFellDump, kSoFellSlotCheck, kSoFellRound3, kSoFellCount };
const char* const kSoFellNames[kSoFellCount] = {"exact frame", "dump or isolate frame", "acc_rt_slot_check", "round 3's MVR"};
extern bool rtPictureFull, rtLightTrail, rtCensusOn;
extern acc::room::Census roomCensus;
extern int rtPhasePictureEvery, rtPictureCap, rtLightCrops, rtLightCropEvery;
extern int rtLightTrailEvery, rtPictureScale, rtGateVramCap, rtGateMaxMs;
extern bool trailActive;
extern unsigned trailGateCount, gateSkips;
extern double gateStartMs, lastGateMs;
extern uint64_t gateFrameAt;
extern int rt5PhaseNow;
extern unsigned rt5PhasesDone;
extern uint64_t rt5Uses[3][rt::Round5TestFacts::kFixes];

inline void phase5_use(int k) {
    if (rt5PhaseNow >= 0 && rt5PhaseNow < 3)
        ++rt5Uses[rt5PhaseNow][k];
}

inline int rt5_slot() { return rt5PhaseNow >= 0 && rt5PhaseNow < 3 ? rt5PhaseNow : 3; }  // [3]: outside the A/B

extern bool rtExactOn;
extern bool exactFrameNow;
extern int rtSkipFrames;
extern uint64_t rtDrawsFrame, rtMvrDrawsFrame;

// "acc rt light gates:" the gates (depth, GBuffer, velocity, light, DLAA) run all session at a low rate, tallied by
// round 5's phase: runs, mean and worst agreement, the mean focus/eye brightness of the lit scene colour
struct RtGateTally {
    static constexpr int kKinds = 5;
    uint64_t gateFrames = 0, runs[kKinds] = {};
    double sum[kKinds] = {}, worst[kKinds] = {2, 2, 2, 2, 2};
    double brightSum = 0;
    uint64_t brightN = 0;
    // acccpu3: the depth gate's agreement at 0,0 by depth band (rt::DepthBand: points, agreeing), the light gate's
    // focus/eye ratios by band and channel (rt::BandTally), the light gates run without a depth read-back
    uint64_t depthBandN[rt::kBandCount] = {}, depthBandAgree[rt::kBandCount] = {};
    rt::BandTally light;
    uint64_t lightNoDepth = 0;
};

const char* const kGateKinds[RtGateTally::kKinds] = {"depth", "gbuffer", "velocity", "light", "dlaa"};
extern RtGateTally rtGates[4];
void rt_gate_note(int kind, double agree, double bright = -1);
extern rt::DiffNotes rtCheckInfo, rtCheckPlan, rtCheckSticky, rtCheckUpload, rtCheckRecord;
extern rt::DiffNotes rtCheckRound5;
bool rt_check_now(int k);
extern uint64_t mvrPlanSerial;
void mvr_plan_stale();
extern bool rtTestStaticDone, rtTestFullDone, rtMultiViewSeen;
extern std::string rtTestProblems;
extern uint64_t rtPhaseUses[3][6];
extern int rtPhaseNow;
extern unsigned rtPhasesDone;

inline void phase_use(int fix) {
    if (rtPhaseNow >= 0 && rtPhaseNow < 3)
        ++rtPhaseUses[rtPhaseNow][fix];
}

size_t ops_bound();
size_t pool_bound();
size_t pool_byte_bound();
extern rt::TickScale rtScale;
extern bool rtSlackOn;

struct SlackCount {
    std::vector<uint64_t> pending[2];  // [0] per-eye redraws, [1] two-eye draws recorded: their stamps
    uint64_t hist[2][4] = {}, byWhy[2][8] = {}, queued[2] = {}, flushes = 0;
    bool inEye = false;
};
extern SlackCount slack;
void slack_queue(int kind);
void slack_flush(int why);
extern rt::AbClock rtAbClock;

// acccpu3: who called focus_cb ("acc rt cb by class:"), set around each call site (CallerScope), and this draw's class
// (rt::draw_class, set by the draw and dispatch hooks)
enum CbCaller { kCallerRedraw, kCallerDispatchRedraw, kCallerCutSlot, kCallerCutLegacy, kCallerDispatchCut, kCallerOther, kCallerCount };

const char* const kCbCallerNames[kCallerCount] = {"per-eye redraw",       "per-eye dispatch redraw", "the cut's slots",
                                                  "the cut (per-draw path)", "the dispatch cut",       "other"};

extern int cbCallerNow;
extern int drawClassNow;

struct CallerScope {
    int was;
    explicit CallerScope(int c) : was(cbCallerNow) { cbCallerNow = c; }
    ~CallerScope() { cbCallerNow = was; }
};

// This 900-frame window's pieces (ticks unless named otherwise; counts per window)
struct RtWindow {
    // acccpu3 change A ("acc rt state once:"): draws through it, those that set nothing of the cut's shared state (the
    // context held it), those whose slot work was left out (the same signature), the draws the old way would have put
    // back after, the put-backs made (by SoWhy), the set calls made against the old way's (sets and put-backs), the
    // draws fallen back (SoFell), the game's binds over a slot holding ours, and the old-way compares
    uint64_t soDraws = 0, soNothingSet = 0, soSigSame = 0, soOldPutBacks = 0, soPutBacks = 0, soSets = 0, soOldSets = 0;
    uint64_t soWhy[kSoWhyCount] = {}, soFell[kSoFellCount] = {}, soBindsOver = 0, soTicks = 0;
    // focus_cb: every call (the prelude: the shadow's lookup, the buffer's size from d3d11, the View test), the ones the
    // same frame already did, the memo's, the key's hash, the ops replayed (cache hits), the full scans (misses), the
    // pool (its hash and compare) and the uploads (CreateBuffer)
    uint64_t cbTicks = 0, cbCalls = 0, sameFrame = 0, memoHits = 0, memoTicks = 0;
    uint64_t hashTicks = 0, hashBytes = 0, hitTicks = 0, missTicks = 0, missBytes = 0;
    uint64_t poolTicks = 0, poolCalls = 0, uploadTicks = 0, uploads = 0;
    // The skip asked for (counted, not applied: rt_cpu.h PlainStreak): scans it would have left out, their time, and
    // those of them that did rewrite something (the skip would have drawn those wrong)
    uint64_t skipScans = 0, skipTicks = 0, skipWrong = 0, plainScans = 0;
    // The caches' bound: cleared whole, or entries let go by age
    uint64_t opsCleared = 0, opsEvicted = 0, poolCleared = 0, poolEvicted = 0;
    // The cut's bound-state path a draw (cut_draw_bound / restore_cut_bound): its slot loop (focus_cb / twin_view and
    // the cut set's swap), the constant buffers set, the fog views, the viewports and scissors (a draw drawn alone), the
    // MVR branch's reads of the game's state (VS/GS/HS/DS/PS shaders, input layout, PS constant buffers), its lookups
    // (twins, boxes, remap, leaf and position twins), its sets (shaders, buffers, layout, viewports, scissors), NVIDIA's
    // two views on; after the draw: the game's bindings put back, NVIDIA's two views off
    uint64_t cutSlots = 0, cutCbSet = 0, cutFog = 0, cutFogCached = 0, cutRs = 0, cutMvrGets = 0, cutMvrLookups = 0;
    uint64_t cutMvrSets = 0, cutNvOn = 0, cutRestore = 0, cutNvOff = 0, cutRest = 0, cutBoundDraws = 0;
    // Round 2: the full scans' floats and those the prefilter let through to any test; the cut's slot loop: its calls
    // into focus_cb / twin_view / pair_params_cb and their time (the loop's own is cutSlots less this), the slots kept
    // by acc_rt_slot_keep, and with acc_rt_slot_check those checked against the old way and found different
    uint64_t scanFloats = 0, scanTested = 0, slotCalls = 0, slotCallTicks = 0, slotKept = 0, slotChecked = 0,
             slotDiffer = 0;
    // Round 3: acc_rt_layout_ops' scans from a layout entry (their time: the compare, the steps run again, the copy), the
    // floats their steps ran again over, and the entries that didn't hold (more than a quarter changed: the full scan)
    uint64_t layoutHits = 0, layoutTicks = 0, layoutRerun = 0, layoutFloats = 0, layoutFails = 0;
    uint64_t layoutLapTicks = 0;  // the layout scans' whole path (hash to the pool: the grid, the fog, the box with it)
    // Round 4, per fix: its uses and their time (ticks)
    uint64_t infoViewCached = 0, infoViewTests = 0, infoNoneHits = 0, infoNoneSet = 0, infoSlotLooks = 0, infoTicks = 0;
    uint64_t planHits = 0, planMisses = 0, planTicks = 0, boxesSkipped = 0;
    uint64_t stickyKept = 0, stickyFlushes = 0, stickyFlushTicks = 0, stickySetsSkipped = 0;
    uint64_t flushWhy[12] = {};  // the sticky state put back: why (kStickyWhy)
    uint64_t reuses = 0, reuseTicks = 0, reuseRefused = 0, freeHeld = 0, lateTwinDraws = 0;
    uint64_t recDraws = 0, recState = 0, recCbs = 0, recSrvs = 0, recSamplers = 0, recRest = 0, recCached = 0;
    // Round 5: layout_fast's scans asked of the layout entry first (it held, it didn't), the top-up's copies let go;
    // focus_cb's calls by path (CbPath); the cut's dispatch hook by piece (ticks; "acc rt dispatch cut:") and its
    // focus_cbs' calls, scans, uploads and bytes; the per-eye redraws by piece ("acc rt per-eye redraw:") and by kind
    uint64_t layoutFirstHits = 0, layoutFirstFails = 0, topupLetGo = 0, cbByPath[8] = {};
    uint64_t dspCount = 0, dspCut = 0, dspRead = 0, dspLastOut = 0, dspMap = 0, dspCbs = 0, dspFog = 0, dspSets = 0,
             dspDispatch = 0, dspRestore = 0, dspRestores = 0, dspFogSwaps = 0;
    uint64_t dspCbCalls = 0, dspCbScans = 0, dspCbUploads = 0, dspCbBytes = 0;
    uint64_t eyeRedraws = 0, eyeFlush = 0, eyeMap = 0, eyeTwins = 0, eyeReads = 0, eyeCbs = 0, eyeSets = 0, eyeDraw = 0,
             eyeRestore = 0;
    uint64_t eyePath[8] = {}, eyeUploads = 0, kindCount[6] = {}, kindTicks[6] = {};
    // The layout scans' failures (scan_layout -1) by reason and size: [reason][size class]
    uint64_t layoutFailBy[4][8] = {};
    // The cut's hooks besides the bound-state path ("acc rt cut hooks besides:"): ticks per piece
    uint64_t hookLock = 0, hookNewFrame = 0, hookGpu = 0, hookBefore = 0, hookAfter = 0, hookAfterLock = 0;
    uint64_t hookDispatch = 0, hookBind = 0, hookBinds = 0, hookVp = 0, hookVps = 0, hookDraws = 0, hookAfters = 0;
    // acccpu3: the fog twins made (new textures) and kept (the other size's twin swapped back in), "acc rt fog twins:"
    uint64_t fogMade = 0, fogKept = 0;
    // "acc rt focus passes:" the eyes' AO and reflection passes ACC drew (the per-eye redraw's verdicts) and what the
    // focus views got: resampled from the eye, hybrid (resampled, then traced over), or traced / drawn again in the
    // focus view (not resampled: off, A/B, or the resample refused); float passes reading the eye's HZB not taken for
    // the tracing pass (their reasons: pass_classify.h)
    uint64_t aoSeen = 0, aoResampled = 0, aoAgain = 0, traceSeen = 0, traceResampled = 0, traceHybrid = 0,
             traceAgain = 0, hzbNotTaken = 0;
    // focus_cb's calls and time by caller (CbCaller) and the draw's class (rt::DrawClass): "acc rt cb by class:"
    // (calls with a buffer bound: the slots without one aren't counted here)
    uint64_t cbBy[kCallerCount][rt::kClassCount] = {}, cbByTicks[kCallerCount][rt::kClassCount] = {},
             cbByRewritten[kCallerCount][rt::kClassCount] = {};
};
extern RtWindow rtw;

// The A/B's phase totals (frames without a gate or a census): frames, wall ms, our observers' and the cut hooks' ms, the
// parameter-buffer work's
struct RtPhase {
    uint64_t frames = 0;
    double wallMs = 0, observerMs = 0, cutMs = 0;
    uint64_t cbTicks = 0, cutTicks = 0;
};

extern RtPhase rtPhase;
extern double rtLastCpu, rtLastCut, rtLastFrameEnd;
extern uint64_t rtLastCb, rtLastCutTicks;
extern uint64_t twinViewWrites, pairParamsWrites;
extern uint64_t rewriteIds;
extern uint64_t shadowGenerations;
extern uint64_t rtSrvChanges;
extern uint64_t srvIsFogEpoch;
extern uint64_t rtLeanClocks, rtQpcClocks;
unsigned buffer_bytes(ID3D11Buffer* b);
bool shadowed_size(unsigned bytes);
extern unsigned gatesTaken, censusesWritten;
extern bool censusNow;
extern uint64_t cutCensusAt[2];
extern bool cutSuppressed;
bool census_frame(uint64_t f);
bool shadow_all();

}  // namespace api_focus_impl

}  // namespace acc
