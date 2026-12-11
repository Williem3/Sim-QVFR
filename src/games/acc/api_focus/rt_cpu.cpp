// ACC's API route: the render thread's CPU, measured piece by piece (rt_cpu.h).

#include "games/acc/api_focus/rt_cpu.h"

#include <windows.h>
#include <d3d11_4.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <cstdint>

#include "games/acc/api_focus_trace.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

// ---- The render thread's CPU, piece by piece (rt_cpu.h; 2026-12-02 accfg8) ------------------------------------------
// The cuts, each an [experiment] key (default on), all switched off and on together by the A/B (acc_rt_ab=1, 30 s each):
//   acc_rt_cb_memo: a parameter buffer whose contents, eye, box and value map are those it was last rewritten with is
//     bound to the copy made then, without hashing it, looking its ops up, applying them and finding the copy in the pool
//     again (each frame, every buffer bound: ~1600 a frame in the full grid). Only where that copy is a pure function
//     of those (no screen-to-UV rule outside the cut: those follow the gaze; no box matrices: they follow the box).
//   acc_rt_cache_age: the ops cache (8192) and the pool (4096) at their bound let go of what wasn't used this frame or
//     the last, not everything (the full grid filled them in ~10 frames, and each clear had every buffer bound each
//     frame worked out and uploaded again).
//   acc_rt_cached_state: the cut's fog-volume test of the pixel shader's views (32 slots, a map lookup each) kept until
//     the game binds other views (our own count of the binds we see), not made again at every draw.
// Round 2 (accfg9; accfg8's run: the three above saved 0.23 ms; 420-780 full scans a frame at 6-9 us each were 3.7-4.6
// ms, the full grid's working set past both caches' bounds):
//   acc_rt_cache_size: the ops cache 32768 (was 8192) and the pool 16384 buffers or 32 MB of contents (was 4096), so
//     neither is cleared on track; with acc_rt_cache_age they still let go of what wasn't used this frame or the last.
//   acc_rt_scan_prefilter: the full scan tests a float against a value set only when the set has a value in its
//     magnitude bucket (ValueMap::Filter): the same floats rewritten, bit for bit (acc_scan_prefilter_test).
//   acc_rt_slot_keep: the cut's per-slot copies are no longer all made again each time the game binds other pixel shader
//     views; only when what those views decide (last frame's DLSS output read or not, in the slot's key) changes.
//     acc_rt_slot_check=1 (the debug package): the old way run beside it for every slot kept, logged when it differs.
// Round 3 (accfg11; accfg10's run: ~825 full scans a frame at ~8.7 us each, 7.1 of the 10.8 ms of parameter buffers,
// the ops cache missing on buffers whose contents change every frame, the cars'):
//   acc_rt_layout_ops: a buffer scanned again for the same eye, size, value map, cut state and box runs again only the
//     scan's steps near the floats that changed since its last scan (LayoutScan): the same output, bit for bit.
bool rtMemoOn = true, rtAgeOn = true, rtStateOn = true;

bool rtBigOn = true, rtPrefilterOn = true, rtSlotKeepOn = true, rtSlotCheck = false;

bool rtLayoutOn = true;  // [experiment] acc_rt_layout_ops (accfg11)

bool rtAb = false;       // [experiment] acc_rt_ab

bool rtCutsNow = true;   // this frame: the cuts on (the A/B's phase; always with the A/B off)

bool rt_memo() { return rtMemoOn && rtCutsNow; }

bool rt_age() { return rtAgeOn && rtCutsNow; }

bool rt_state() { return rtStateOn && rtCutsNow; }

bool rt_big() { return rtBigOn && rtCutsNow; }

bool rt_prefilter() { return rtPrefilterOn && rtCutsNow; }

bool rt_slot_keep() { return rtSlotKeepOn && rtCutsNow; }

bool rt_layout() { return rtLayoutOn && rtCutsNow; }

// Round 4 (acccpu1, 2026-12-03), each an [experiment] key (default on); with a key at 0 its code path is round 3's:
//   acc_rt_buffer_info: the View test kept per shadow generation; a two-eye draw's slot looked up once (its shadow) for
//     the twin View and the translucency parameters, and a slot with nothing to do kept as such while its inputs hold.
//   acc_rt_mvr_plan: an MVR draw's twins and layout resolved once per (vertex shader, pixel shader, layout) until a table
//     or setting they come from changes; this frame's boxes decided once.
//   acc_rt_mvr_sticky: across back-to-back MVR draws NVIDIA's two views, the three viewports and scissors, the vertex
//     shader's twin and its cb13 stay set; the game's put back once, before anything that isn't the next MVR draw.
//   acc_rt_upload_reuse: a pooled copy let go by age filled again (UpdateSubresource) instead of a new buffer made.
//   acc_rt_record_lean: the two-eye draws' recording without allocation per draw (a flat set of the resources read)
//     and with the views' resources from the srvResource cache.
//   acc_rt_check (on in test packages): every 64th use of each also made the old way and compared ("acc rt check:").
bool rtBufInfoOn = true, rtMvrPlanOn = true, rtMvrStickyOn = true, rtUploadReuseOn = true, rtRecordLeanOn = true;

bool rtCheck = false;

bool rtSrvExactOn = true;  // [experiment] acc_rt_srv_exact (round 5, A.1: not phase-switched, a correctness fix)

bool rtSteady = false;  // acc_rt_ab=4 (acccpu3b): round 5's "plus state once" (every fix on) held the whole session

int rtAbMode = 0;            // acc_rt_ab: 0 off, 1 round 4's three phases, 2 every cut on, then off (accfg8-11)

rt::Round4Phase rt4Now;      // this frame's round 4 (the A/B's phase; all on with the A/B off)

bool rt_bufinfo() { return rtBufInfoOn && rtCutsNow && rt4Now.fixes; }

bool rt_mvr_plan() { return rtMvrPlanOn && rtCutsNow && rt4Now.fixes; }

bool rt_mvr_sticky() { return rtMvrStickyOn && rtCutsNow && rt4Now.fixes && rt4Now.sticky; }

bool rt_upload_reuse() { return rtUploadReuseOn && rtCutsNow && rt4Now.fixes; }

bool rt_record_lean() { return rtRecordLeanOn && rtCutsNow && rt4Now.fixes; }

// Round 5 (acccpu2, 2026-12-03), each an [experiment] key (default on; at 0 its code path is round 4's):
//   acc_rt_clock_lean: the CPU clocks on the per-draw paths (ObserverClock) read the time-stamp counter, scaled to ms by
//     the window's measured scale, instead of QueryPerformanceCounter; a hook's clock starts from the hook's own read.
//   acc_rt_dispatch_cut: the cut's dispatch hook reads the compute stage's views once (not up to three times) and asks
//     only the views known to be on a fog volume (srv_is_fog) for their cut twin.
//   acc_rt_upload_ring: a DYNAMIC constant buffer ring with offsets: LEFT OUT of this build (read and reported only).
//     focus_cb hands back buffers bound at ~20 call sites and recorded into deferred lists, each binding whole buffers;
//     offsets would have to go through all of them, and a ring slot written with NO_OVERWRITE can't be proven unread
//     by a deferred list still open. Not worth the risk against what upload_reuse and the top-up already save.
//   acc_rt_upload_topup: the pool lets go of copies unused for 8 frames into the free list every 8 frames (not only
//     when the pool is full), the free list bounded by bytes (16 MB) instead of 8192 buffers: more refills, fewer new.
//   acc_rt_layout_fast: a buffer whose last scan for this eye was a layout scan goes to the layout entry first (no key
//     hash, no scratch copy), and the entry's compare runs four words at a time (rt::dirty_words).
bool rtClockLeanOn = true, rtDispatchCutOn = true, rtUploadRingOn = false, rtUploadTopupOn = true, rtLayoutFastOn = true;

bool rt5Now = true;  // this frame's round 5 (the A/B's phase; on with the A/B off)

bool rt_clock_lean() { return rtClockLeanOn && rtCutsNow && rt5Now; }

bool rt_dispatch_cut() { return rtDispatchCutOn && rtCutsNow && rt5Now; }

bool rt_upload_topup() { return rtUploadTopupOn && rt_upload_reuse() && rt5Now; }

bool rt_layout_fast() { return rtLayoutFastOn && rt_layout() && rt5Now; }

// accprof2 (2026-12-04, from accprof1's CPU profile of the render thread; each default on, 0: the old way):
//   acc_rt_room_inputs_once: room_inputs looks at a view once a frame (accprof1: 0.78 ms a frame in it, a GetResource
//     and a walk of the frame's list for every bound view at every MVR draw whose views changed), and cut_edge_rect
//     rejects at once what can't be an eye rectangle (0.57 ms: eight scales tried at every even float of a cut scan)
//   acc_rt_bound_mirror: the game's bound targets (and the depth target's texture) kept when the game binds them, not
//     read back at every draw (on_draw_call's OMGetRenderTargets, its AddRef/Release and the depth's GetResource and
//     QueryInterface); acc_rt_bound_mirror_check (default 0) reads them back too and counts any difference
//   acc_rt_flat_caches: the hottest pointer-keyed maps (the parameter buffers' shadows, twins, light grids, pair
//     parameters, batch mirrors, mip twins) hash a pointer with one multiply instead of the standard library's byte-wise
//     FNV (accprof1: about 0.65 ms a frame in their lookups); read once a process, before anything is in them
bool rtRoomInputsOnce = true, rtBoundMirror = true, rtBoundMirrorCheck = false;

// accprof3, [experiment] acc_rt_trims (default 1; 0 the old way), from accprof1's callee splits, each the same result:
//   swap_set's value map swapped member by member (std::swap built and destroyed a whole ValueMap at every cut draw's
//   enter and leave: 0.14 ms a frame); eye_of_viewport_level asks ACC's output size once a call, not once a level
//   (0.05); a batch mirror's size kept, not asked of d3d11 at every use (0.01); focus_cb_fast's rewrite clock on the
//   lean counter (0.07)
bool rtTrimsOn = true;

uint64_t rtTrimSwaps = 0;

std::atomic<bool> rtFlatHash{true};

bool rtFlatHashSet = false;  // read from the ini once a process (the maps' hashing never changes under their entries)

BoundTargets boundMirror;

uint64_t boundMirrorUses = 0, boundMirrorReads = 0, boundMirrorChecked = 0, boundMirrorDiffer = 0;

uint64_t roomInputsLooked = 0, roomInputsSkipped = 0, edgeRejected = 0, edgeTried = 0;  // (the window line's counts)

// [experiment] acc_rt_fog_twin_keep (acccpu3, default 1; 0: the old way; in the A/B from "plus fog keep"): a fog
// volume's twin is kept at both sizes it alternates between within a frame (the focus views' drawn size, then their
// shown size once the post set is in: 2026-12-03 run, 6583 "made again" lines, ~29 MB each) instead of made again each
// time. A kept twin is filled again exactly as a new one would be (fog_twin); see there for what it may reuse.
bool rtFogKeepOn = true;

bool rt5FogKeepNow = true, rt5StateOnceNow = true;  // this frame's A/B phase's (acc_rt_ab=3; on with the A/B off)

bool rt_fog_keep() { return rtFogKeepOn && rt5Now && rt5FogKeepNow; }

// [experiment] acc_rt_state_once (acccpu3 change A, default 1; 0: the old way; in the A/B's phase "plus state once"):
// the cut's bound-state path decides once per state, not once per draw (rt::StateMirror, state_put_back): the state a
// cut draw set is left in the context; the next draw sets only what differs, and skips the slot work outright when its
// signature (the game's buffers in the slots, their contents' stamp, the cut's key, the frame, the views' serials) is
// the last one's. The game's own go back before anything else reads the context.
bool rtStateOnceOn = true;

bool rt_state_once() { return rtStateOnceOn && rtCutsNow && rt5Now && rt5StateOnceNow; }

// acccpu3's diagnostics (test packages; read with the round 5 keys): acc_rt_picture_full (the A/B's pictures at each
// view's own size), acc_rt_phase_picture_every (N: a picture halfway through every Nth phase over the whole run; 0: the
// first nine), acc_rt_picture_cap (pictures a launch), acc_rt_light_crops (the light gate's eye | focus panels saved, at
// most this many), acc_rt_light_trail (each lighting pass's focus/eye brightness), acc_rt_census (focus_cb's rewrites
// of the 36-vertex boxes, the bound state's repeats): the last three on gate frames only
bool rtPictureFull = false, rtLightTrail = false, rtCensusOn = false;

// acc_rt_census, acccpu3 own room (room_census.h): "acc rt own room census:", fed on gate frames only
acc::room::Census roomCensus;

int rtPhasePictureEvery = 0, rtPictureCap = 40, rtLightCrops = 0, rtLightCropEvery = 1;

// acccpu3c: acc_rt_light_trail_every N (the trail on every Nth gate), acc_rt_picture_scale (50: half size),
// acc_rt_gate_vram_cap / acc_rt_gate_max_ms (a gate's diagnostics skipped when the video memory is over that share of the
// budget, or the last gate frame took longer: acccpu3b's run hung at 93% after gate frames of 0.5-4.6 s)
int rtLightTrailEvery = 1, rtPictureScale = 100, rtGateVramCap = 88, rtGateMaxMs = 1000;

bool trailActive = true;

unsigned trailGateCount = 0, gateSkips = 0;

double gateStartMs = -1, lastGateMs = 0;

uint64_t gateFrameAt = ~0ull;

// The round 5 self-check's facts: each fix's uses by round 5's phase (acc_rt_ab=3; -1 none), the phases run to their end
int rt5PhaseNow = -1;

unsigned rt5PhasesDone = 0;

uint64_t rt5Uses[3][rt::Round5TestFacts::kFixes] = {};

// [experiment] acc_rt_exact (on in test packages): every 300th frame (150 after the gates' frames) each parameter buffer
// rewritten for the cut and the focus views is worked out again from nothing and compared byte for byte with what the
// fast paths bound ("acc rt exact:"); that frame is left out of the A/B's counts.
bool rtExactOn = false;

bool exactFrameNow = false;

int rtSkipFrames = 0;  // frames still to leave out of the A/B's counts (a picture taken)

// This frame's game draws and MVR/SMVR draws (rt_frame_end: "acc rt per 1000 draws:", "acc rt load buckets:")
uint64_t rtDrawsFrame = 0, rtMvrDrawsFrame = 0;

RtGateTally rtGates[4];

void rt_gate_note(int kind, double agree, double bright) {
    RtGateTally& t = rtGates[rt5_slot()];
    ++t.runs[kind];
    t.sum[kind] += agree;
    t.worst[kind] = std::min(t.worst[kind], agree);
    if (bright > 0) {
        t.brightSum += bright;
        ++t.brightN;
    }
}

// Round 4's checks ("acc rt check:"): per fix, the uses checked against the old way and those that differed
rt::DiffNotes rtCheckInfo, rtCheckPlan, rtCheckSticky, rtCheckUpload, rtCheckRecord;

uint64_t rtCheckCounter[8] = {};  // ([5] layout_fast, [6] dispatch_cut: round 5's)

rt::DiffNotes rtCheckRound5;  // round 5's checks ("acc rt check: round5")

// (round 5: every 16th use, was every 64th)
bool rt_check_now(int k) { return rtCheck && ((++rtCheckCounter[k] & 15) == 0 || exactFrameNow); }  // (every use on exact frames)

// acc_rt_mvr_plan's entries all stale when this moves: a twin table or setting an MVR draw's plan came from changed
uint64_t mvrPlanSerial = 1;

void mvr_plan_stale() { ++mvrPlanSerial; }

// The test run's self-check ("acc rt test:", rt::round4_test_problems): each fix's uses by the A/B's phase (round 4's
// three; -1: none running), the phases that ran to their end
bool rtTestStaticDone = false, rtTestFullDone = false, rtMultiViewSeen = false;

std::string rtTestProblems;  // (empty: valid so far)

uint64_t rtPhaseUses[3][6] = {};

int rtPhaseNow = -1;

unsigned rtPhasesDone = 0;

// The caches' bounds (acc_rt_cache_size: the large ones; else accfg8's)
size_t ops_bound() { return rt_big() ? 32768 : 8192; }

size_t pool_bound() { return rt_big() ? 16384 : 4096; }

size_t pool_byte_bound() { return rt_big() ? size_t(32) << 20 : ~size_t(0); }

rt::TickScale rtScale;

// S2 (the off-thread recorder), [experiment] acc_rt_slack (default 0, log only): how long a redraw could wait for a
// worker before it must be on the context. Each per-eye redraw and each two-eye draw recorded is stamped (the lean
// counter); at the batch's next flush (any reason; a per-eye redraw's own flush of the batch counts for the two-eye
// draws only, as if the per-eye redraws were batched too) the time since each stamp goes into a histogram
// (< 20 us, 20-100 us, 100 us-1 ms, > 1 ms), by the flush's reason. "acc rt slack:" every 900 frames.
bool rtSlackOn = false;

SlackCount slack;

void slack_queue(int kind) {
    if (rtSlackOn && slack.pending[kind].size() < 4096) {
        slack.pending[kind].push_back(rt::ticks());
        ++slack.queued[kind];
    }
}

void slack_flush(int why) {
    if (!rtSlackOn)
        return;
    const uint64_t now = rt::ticks();
    const double perTick = rtScale.msPerTick;
    ++slack.flushes;
    for (int k = slack.inEye ? 1 : 0; k < 2; ++k) {
        for (const uint64_t t : slack.pending[k]) {
            const double us = perTick > 0 ? static_cast<double>(now - t) * perTick * 1000.0 : 0.0;
            ++slack.hist[k][us < 20 ? 0 : us < 100 ? 1 : us < 1000 ? 2 : 3];
            ++slack.byWhy[k][why & 7];
        }
        slack.pending[k].clear();
    }
}

rt::AbClock rtAbClock;

int cbCallerNow = kCallerOther;

int drawClassNow = rt::kClassFullScreen;

RtWindow rtw;

RtPhase rtPhase;

double rtLastCpu = 0, rtLastCut = 0, rtLastFrameEnd = 0;

uint64_t rtLastCb = 0, rtLastCutTicks = 0;

uint64_t twinViewWrites = 0, pairParamsWrites = 0;  // in-place rewrites of a twin View / translucency copy (acc_rt_slot_check)

uint64_t rewriteIds = 0;  // the ops cache's entries numbered as made (a memo holds while its entry is the one it came from)

uint64_t shadowGenerations = 0;  // shadows' generations, unique over the session (an erased and remade shadow too)

uint64_t rtSrvChanges = 0;   // the pixel shader views bound changed (our own count: the game's binds we saw, ClearState)

uint64_t srvIsFogEpoch = 0;  // the fog test's map cleared whole this many times

// acc_rt_clock_lean: the counter's ticks in ms by the window's measured scale (rtScale, QPC over each 900 frames: the
// same unit as before), QPC until the first window measured it
uint64_t rtLeanClocks = 0, rtQpcClocks = 0;

ObserverClock::ObserverClock(double& d) : into(d) {
    lean = rt_clock_lean() && rtScale.msPerTick > 0;
    if (lean) {
        tk = rt::ticks();
        ++rtLeanClocks;
        phase5_use(0);
    } else {
        t0 = qpc_ms();
        ++rtQpcClocks;
    }
}

ObserverClock::ObserverClock(double& d, uint64_t startTicks) : into(d) {
    lean = rt_clock_lean() && rtScale.msPerTick > 0;
    if (lean) {
        tk = startTicks;
        ++rtLeanClocks;
        phase5_use(0);
    } else {
        t0 = qpc_ms();
        ++rtQpcClocks;
    }
}

ObserverClock::~ObserverClock() {
    into += lean ? rtScale.ms(rt::ticks() - tk) : qpc_ms() - t0;
    if (&into == &windowObserverMs || &into == &windowMapMs)  // the entries, not the parts timed inside them
        ++windowObserverCalls;
}

unsigned buffer_bytes(ID3D11Buffer* b) {
    if (!b)
        return 0;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    return (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? d.ByteWidth : 0;
}

bool shadowed_size(unsigned bytes) { return bytes == kViewBytes || bytes == kInstancedBytes; }

// The per-eye pass census (acc_api_eye_census, log only): the first gate frame after the 1st counted gate and the
// first after the 5th (scheduled gate frames in menus had no scene: 2026-11-15 10:13), latched at the frame's start.
// From the frame before one, every constant buffer's contents are copied as written (not only the View pools'), so the
// census can say which of a pass's other constant buffers carry the eye's rectangle.
unsigned gatesTaken = 0, censusesWritten = 0;

bool censusNow = false;  // this frame is a census frame

// The cut's census (development builds, Ctrl+Alt+D while the cut applies): one frame drawn at the eyes' full size, then
// one cut, each written as a census with every pass's constants, so the two can be compared offline (which values
// follow the cut, which don't: exposure, the passes reading last frame's images).
uint64_t cutCensusAt[2] = {0, 0};

bool cutSuppressed = false;  // this frame: the cut left off (the census's full-size frame)

bool census_frame(uint64_t f) {
    if (focus_trace::on && focus_trace::census_wanted(f))  // a capture frame of the settings trace
        return true;
    if (f && (f == cutCensusAt[0] || f == cutCensusAt[1]))
        return true;
    if (config.eyeCensus && config.censusFrame && f == config.censusFrame)  // a scene the depth gate never counts (the garage)
        return true;
    if (!config.eyeCensus || censusesWritten >= 2 || gatesTaken >= config.gateSamples || f < config.gateFirst ||
        (f - config.gateFirst) % config.gateEvery != 0)
        return false;
    return gatesTaken >= (censusesWritten == 0 ? 1u : 5u);
}

bool shadow_all() { return config.eyePasses || censusNow || census_frame(frame.load(std::memory_order_relaxed) + 1); }

}  // namespace api_focus_impl

}  // namespace acc
