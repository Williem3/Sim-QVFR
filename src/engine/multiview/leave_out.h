// What other files use from leave_out.cpp ([experiment] ace_multiview_leave_out, _leave_out_dump, _leave_out_fill): a
// diagnostic that leaves chosen pipelines' focus work out of the focus views, the eyes drawn as always.
// (recon: ace/four-views-shadow-pass-plan)
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;
struct PostPlan;

// The focus work a pipeline does (the list line's kind).
enum LeaveKind : uint8_t {
    kLeaveDoubled = 1,       // a stereo draw made for the focus views too (a twin, split or instanced)
    kLeavePerEye = 2,        // a draw into one eye made again into its focus view (per_eye_after)
    kLeavePostDraw = 4,      // a post draw made again for the focus views (post_after)
    kLeavePostDispatch = 8,  // a post dispatch made again for the focus views (post_after)
    kLeaveFinal = 16,        // the final pass drawn again into our texture (post_after)
};

// Anything asked (a set, the list): the hooks look. Off, a draw costs this one load.
extern std::atomic<bool> leaveOutOn;
// A split draw's focus call not made (set by the draw hooks around a split list's draw whose eyes the flag twin draws:
// its eyes stay as they are).
extern thread_local bool leaveFocusCall;
struct LeaveSplit {
    bool on;
    explicit LeaveSplit(bool b) : on(b) {
        if (on) leaveFocusCall = true;
    }
    ~LeaveSplit() {
        if (on) leaveFocusCall = false;
    }
};

bool leave_out_slow(List* l, const ListState& s, ID3D12PipelineState* pso, uint8_t kind, const D3D12_VIEWPORT* focusVp,
                    const D3D12_RECT* focusRc);
// A doubled draw's focus views left out (the caller takes the eyes-only route, or skips the split's focus call).
inline bool leave_out_doubled(List* l, const ListState& s, ID3D12PipelineState* game) {
    return leaveOutOn.load(std::memory_order_relaxed) && leave_out_slow(l, s, game, kLeaveDoubled, nullptr, nullptr);
}
// per_eye_after: its focus redraw left out (true: not drawn; leave_out_fills: drawn as a clear instead).
bool leave_out_per_eye_slow(List* l, const ListState& s, const Geometry& g, int eye);
inline bool leave_out_per_eye(List* l, const ListState& s, const Geometry& g, int eye) {
    return leaveOutOn.load(std::memory_order_relaxed) && leave_out_per_eye_slow(l, s, g, eye);
}
bool leave_out_fills();
// The left-out per-eye redraw's focus view cleared to the fill (its slice-1 or focus-texture targets, `rect`).
void leave_out_fill_per_eye(List* l, const ListState& s, const D3D12_RECT& rect);
// post_after, between post_begin and post_end: true when its again() isn't to be made (filled where it can be).
bool leave_out_post_slow(List* l, const ListState& s, bool dispatch, bool finalPass, const PostPlan& plan);
inline bool leave_out_post(List* l, const ListState& s, bool dispatch, bool finalPass, const PostPlan& plan) {
    return leaveOutOn.load(std::memory_order_relaxed) && leave_out_post_slow(l, s, dispatch, finalPass, plan);
}
// A game dispatch with no focus dispatch of its own (post_after didn't make it again): named by hash, it is counted
// as shared, never left out.
void leave_out_shared_slow(const ListState& s);
inline void leave_out_shared(const ListState& s) {
    if (leaveOutOn.load(std::memory_order_relaxed)) leave_out_shared_slow(s);
}
// A graphics pipeline made: its outputs (blend, depth, targets) kept for the list lines.
void leave_out_note(ID3D12PipelineState* pso, const void* stream, size_t size);
// A compute pipeline made: a graphics pipeline's record at its address forgotten (its key is its cs).
void leave_out_forget(const void* pso);
// Each frame (frames counted): the asked set taken, the list frozen, the confirmation line, the dump's rows written.
void leave_out_frame(uint64_t frame);

}  // namespace impl
}  // namespace simqvfr::mv12
