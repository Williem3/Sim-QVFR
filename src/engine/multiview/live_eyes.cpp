// Live eyes: the eyes drawn into a smaller region (viewports, scissors, clears).
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_gpu_time.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- live eyes (Options::liveEyes; d3d12_multiview_live_eyes.h): the eyes drawn into a smaller region ----

std::atomic<uint64_t> liveAsked{0};  // the share asked: two floats (x low, y high); 0: none (1, 1)
std::atomic<bool> liveModHold{false};
SRWLOCK liveStateLock = SRWLOCK_INIT;
std::atomic<uint32_t> liveSettleFrames{30};
std::atomic<uint64_t> liveScaledPasses{0}, liveOutsideClears{0};
SRWLOCK liveClearLock = SRWLOCK_INIT;
// Rises each time the frames go back to the launch size (live_frame): they draw the outside again, so a region asked
// after them is cleared again.
std::atomic<uint64_t> liveClearEpoch{1};
// Armed at the first live request the mod doesn't hold (set_eye_region): before it no list latches a region, no call
// looks up its plan and no ExecuteIndirect its signature (a mod that always holds costs nothing per call). Pipelines
// are noted from the start (live_pipe_note: none missed when it arms; plans are made at their first live use).
std::atomic<bool> liveArmed{false};
std::atomic<uint64_t> liveLatches{0}, liveIndirectLooks{0};  // (the tests: per-list and per-ExecuteIndirect work)
// The one place a list reads its region: latched at its first use from the geometry its focus draws are made with.
bool live_list(ListState& s, LiveEyes& le) {
    if (!opts.liveEyes || !liveArmed.load(std::memory_order_relaxed)) return false;
    if (!s.liveLatched) {
        Geometry g;
        if (!list_geometry(s, g)) return false;
        s.live = live_of(g);
        s.liveLatched = true;
        liveLatches.fetch_add(1, std::memory_order_relaxed);
    }
    le = s.live;
    return le.on();
}
std::atomic<uint64_t> slotLive[kFrames];
std::atomic<uint64_t> liveComputeAt{0}, liveMixedDraws{0}, liveMixedFocusAt{0}, liveMixedEyesAt{0};
// Each frame: a run of frames with focus draws at another share than the eyes' told once it ends (or every 600
// frames while it lasts): the focus views read the eyes' tile lists and rooms at the other share then.
void live_mixed_frame() {
    static uint64_t runDraws = 0, runFrames = 0, focusAt = 0, eyesAt = 0;
    static int linesSaid = 0;
    const uint64_t n = liveMixedDraws.exchange(0, std::memory_order_relaxed);
    const uint64_t f = n ? liveMixedFocusAt.load(std::memory_order_relaxed) : 0,
                   e = n ? liveMixedEyesAt.load(std::memory_order_relaxed) : 0;
    auto size = [](uint64_t v, int axis) {  // (w or h; the launch size's when 0)
        const uint64_t share = v >> (16 * axis) & 0xffff, launch = v >> (32 + 15 * axis) & 0x7fff;
        return static_cast<unsigned>(share ? share : launch);
    };
    const bool same = n && f == focusAt && e == eyesAt;
    if (runFrames && (!same || runFrames >= 600)) {
        if (linesSaid++ < 32)
            logf(
                "d3d12 multiview: live share: %llu focus draw(s) at %ux%u while the eyes were drawn at %ux%u, for "
                "%llu frame(s)",
                static_cast<unsigned long long>(runDraws), size(focusAt, 0), size(focusAt, 1), size(eyesAt, 0),
                size(eyesAt, 1), static_cast<unsigned long long>(runFrames));
        runDraws = runFrames = 0;
    }
    if (!n) return;
    if (!runFrames) focusAt = f, eyesAt = e;
    runDraws += n;
    ++runFrames;
}
// A room pass bound: the game's own target handles kept (they address slice 0 only), for the clear outside the region
// at its first draw.
void live_targets(ListState& s, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                  const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    LiveEyes le;
    s.liveClearDue = false;
    if (!live_pass(s, le) || n > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (n && !rts)) return;
    s.liveRtN = n;
    for (UINT i = 0; i < n; ++i) {
        s.liveRt[i] = single ? rts[0] : rts[i];
        if (single) s.liveRt[i].ptr += static_cast<SIZE_T>(i) * rtvStep;
    }
    s.liveDsSet = ds != nullptr;
    if (ds) s.liveDs = *ds;
    s.liveClearDue = true;
}
// Each room texture the pass draws into, once per region: what lies outside the region cleared (colour 0, depth 0) on
// slice 0, so an edge tap past the region never reads what a larger region left there; in each room's own pixels (a
// half or quarter resolution room's region is its share of that room). A read-only depth is left (its state is a read
// state). Not inside a render pass or off a direct list: the launch size held instead (the rooms can't be cleared).
void live_clear(List* l, ListState& s) {
    s.liveClearDue = false;
    LiveEyes le;
    if (!live_pass(s, le)) return;
    if (const char* why = live_record_refused(s.renderPass, l->GetType(), LiveRecord::kTargetClear))
        return live_hold_at(s, LiveHold::kPass, why);
    const uint64_t key = le.w | static_cast<uint64_t>(le.h) << 32;
    const uint64_t epoch = liveClearEpoch.load(std::memory_order_relaxed);
    D3D12_RECT out[2];
    auto due = [&](ID3D12Resource* room, uint32_t& n) {
        Room made;
        if (!room_of(room, &made)) return false;
        n = live_outside_room(le, made.width, made.height, 0, out);
        if (!n) return false;
        AcquireSRWLockExclusive(&liveClearLock);
        const bool d = live_clear_due(liveClearedRooms[room], made.generation, key, epoch);
        ReleaseSRWLockExclusive(&liveClearLock);
        return d;
    };
    const FLOAT zero[4] = {};
    uint32_t n = 0;
    for (UINT i = 0; i < s.liveRtN; ++i) {
        View v;
        if (!view_of(s.liveRt[i], v) || v.depth || v.mip || !due(v.resource, n)) continue;
        const uint32_t timed = lg_begin(l);  // (live gpu time)
        clearRtvOriginal(l, s.liveRt[i], zero, n, out);
        lg_end(l, timed, kLgTargetClear);
        liveOutsideClears.fetch_add(1, std::memory_order_relaxed);
    }
    if (View v; s.liveDsSet && view_of(s.liveDs, v) && v.depth && !v.readOnlyDepth && !v.mip && due(v.resource, n)) {
        const uint32_t timed = lg_begin(l);
        clearDsvOriginal(l, s.liveDs, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, n, out);
        lg_end(l, timed, kLgTargetClear);
        liveOutsideClears.fetch_add(1, std::memory_order_relaxed);
    }
}

}  // namespace impl
}  // namespace simqvfr::mv12
