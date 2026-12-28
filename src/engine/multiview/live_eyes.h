// What other files use from live_eyes.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<uint64_t> liveAsked;
extern std::atomic<bool> liveModHold;
extern SRWLOCK liveStateLock;
extern LiveEyesState liveState;
extern std::atomic<uint32_t> liveSettleFrames;
extern std::atomic<uint64_t> liveScaledPasses, liveOutsideClears;
extern SRWLOCK liveClearLock;
extern std::unordered_map<const void*, LiveCleared> liveClearedRooms;
extern std::atomic<uint64_t> liveClearEpoch;
extern std::atomic<bool> liveArmed;
extern std::atomic<uint64_t> liveLatches, liveIndirectLooks;

// The region of a frame's geometry (0, 0: the launch size).
inline LiveEyes live_of(const Geometry& g) {
    LiveEyes le;
    le.launchW = g.eyeW, le.launchH = g.eyeH, le.w = g.liveW, le.h = g.liveH;
    return le;
}
bool live_list(ListState& s, LiveEyes& le);
// One frame of mixed shares at a resize (evidence only): a region packed as a word (bit 63: known; w, h, launch w, h;
// w, h 0 at the launch size), the share each ring slot's focus rows were written for (frame()), the share of the
// latest eye compute call's list (the tile lists' writer and the passes the rules cut: live_call), and the focus
// draws whose slot's share was neither that nor their own list's eyes' (focus_pass), told by frame() once a run of
// them ends.
inline uint64_t live_pack(const LiveEyes& le) {
    return 1ull << 63 | (le.w & 0xffffull) | (le.h & 0xffffull) << 16 | (le.launchW & 0x7fffull) << 32 |
           (le.launchH & 0x7fffull) << 47;
}
extern std::atomic<uint64_t> slotLive[kFrames];
extern std::atomic<uint64_t> liveComputeAt, liveMixedDraws, liveMixedFocusAt, liveMixedEyesAt;
inline void live_note_compute(const ListState& s) {
    if (!s.liveLatched) return;
    const uint64_t at = live_pack(s.live);
    if (liveComputeAt.load(std::memory_order_relaxed) != at) liveComputeAt.store(at, std::memory_order_relaxed);
}
inline void live_mixed_check(const ListState& s, uint32_t slot) {
    const uint64_t at = slotLive[slot % kFrames].load(std::memory_order_relaxed);
    if (!(at >> 63)) return;
    const uint64_t c = liveComputeAt.load(std::memory_order_relaxed);
    const uint64_t eyes = (c >> 63) && c != at ? c : s.liveLatched ? live_pack(s.live) : at;
    if (eyes == at) return;
    liveMixedDraws.fetch_add(1, std::memory_order_relaxed);
    liveMixedFocusAt.store(at, std::memory_order_relaxed);
    liveMixedEyesAt.store(eyes, std::memory_order_relaxed);
}
void live_mixed_frame();  // (frame(): the line once a run of mixed frames ends)
// A pass into room textures, live: its viewports and scissors scaled into the region (the game's kept in the state).
inline bool live_pass(ListState& s, LiveEyes& le) {
    return s.roomTargets && live_list(s, le);
}
inline D3D12_VIEWPORT live_vp(ListState& s, const D3D12_VIEWPORT& v) {
    LiveEyes le;
    return live_pass(s, le) ? live_viewport(le, v) : v;
}
inline D3D12_RECT live_rc(ListState& s, const D3D12_RECT& r) {
    LiveEyes le;
    return live_pass(s, le) ? live_rect(le, r) : r;
}
inline void put_viewports(List* l, ListState& s, UINT n, const D3D12_VIEWPORT* v) {
    LiveEyes le;
    D3D12_VIEWPORT buf[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    const D3D12_VIEWPORT* put = live_pass(s, le) ? live_viewports(le, n, v, buf) : v;
    s.liveScaled = put != v;
    if (s.liveScaled) liveScaledPasses.fetch_add(1, std::memory_order_relaxed);
    viewportsOriginal(l, n, put);
}
inline void put_scissors(List* l, ListState& s, UINT n, const D3D12_RECT* r) {
    LiveEyes le;
    D3D12_RECT buf[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    scissorsOriginal(l, n, live_pass(s, le) ? live_rects(le, n, r, buf) : r);
}
// A stereo pass's four views: the eyes' two scaled into the region, the focus views' as they are (launch-size
// constants: the focus image is the same at any live size).
inline void live_four(ListState& s, D3D12_VIEWPORT (&four)[4], D3D12_RECT (&rects)[4]) {
    LiveEyes le;
    s.liveScaled = live_pass(s, le);
    if (!s.liveScaled) return;
    for (int i = 0; i < 2; ++i) {
        four[i] = live_viewport(le, four[i]);
        rects[i] = live_rect(le, rects[i]);
    }
    liveScaledPasses.fetch_add(1, std::memory_order_relaxed);
}
void live_targets(ListState& s, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                  const D3D12_CPU_DESCRIPTOR_HANDLE* ds);
void live_hold_pass(LiveHold why, uint64_t shader, const char* detail, bool still = false);  // (live_consts.h)
void live_hold_at(ListState& s, LiveHold why, const char* detail);  // (live_passes.cpp: the pass named after detail)
void live_clear(List* l, ListState& s);

}  // namespace impl
}  // namespace simqvfr::mv12
