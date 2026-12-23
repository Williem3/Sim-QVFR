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
// A whole copy of a room into a texture of its size that isn't one (live_passes.cpp): its eyes packed as the room's.
void live_note_carried(ID3D12Resource* made, ID3D12Resource* room);

}  // namespace impl
}  // namespace simqvfr::mv12
