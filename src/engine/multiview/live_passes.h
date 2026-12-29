// What other files use from live_passes.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<uint64_t> liveCutDispatches, liveRectClears;
void live_dispatch_groups(ListState& s, UINT& x, UINT& y);
// (kLiveMipFiner) the k a pass with FINER ops takes on a list with no metering pass of its own.
uint32_t live_finer_other_list(const LivePlan& plan, const LiveEyes& le);
unsigned long long cs_hash(const void* pso);  // (below)
void live_unknown_dispatch(ListState& s, bool post, const UINT (&groups)[3]);
void live_census_dispatch(ListState& s, bool post, const UINT (&groups)[3]);
// The mod's scope around the game's upscaler call (SqvfrD3D12MultiView::live_upscaler_scope), and its per-second line.
bool live_scope_set(void* list, bool open);
void live_upscaler_second();
extern std::atomic<uint64_t> liveUnruledNamed;
extern std::atomic<bool> liveComputePassOn;  // ([experiment] ace_multiview_live_compute_pass)
// An indirect dispatch of a pass the rules name: its group count is on the GPU (not cut here).
inline void live_indirect_dispatch(ListState& s) {
    const LivePlan* plan = nullptr;
    LiveEyes le;
    if (!opts.liveEyes || !liveRulesGen.load(std::memory_order_relaxed)) return;
    const bool census = !live_list(s, le);
    if (census && !liveCensusOn.load(std::memory_order_relaxed)) return;
    plan = live_plan_of(s, true);
    // (groups as given by its rules: the GPU's count is what they want)
    if (!plan || !plan->known || plan->hold || plan->wholeGroups) return;
    const char* why = "an indirect dispatch's group count is the GPU's (not cut)";
    if (census) return live_census_say(plan->shader, "cs", s.gamePso, why, "an ExecuteIndirect dispatch");
    live_hold_pass(LiveHold::kPass, plan->shader, why);
}
const D3D12_RECT* live_clear_rects(ListState& s, D3D12_CPU_DESCRIPTOR_HANDLE h, UINT n, const D3D12_RECT* r,
                                   D3D12_RECT (&buf)[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]);
extern std::atomic<uint64_t> liveEyeCopies, liveEyeClears;
extern std::atomic<bool> liveEyeCopyOld;
extern std::atomic<uint64_t> liveMovedCopies;
bool live_half_back_seen();  // (an eye-size result copied back at an atlas half this frame or the last)
// A live list's dispatch and what it wrote through a UAV a barrier then ended (live_passes.cpp).
struct LiveWriter {
    const void* pso = nullptr;
    uint64_t shader = 0;
    uint64_t frame = 0;
    bool packed = false;  // (its rules cut it to the region: its writes in the eyes' live layout)
};
void live_note_barriers(ListState& s, UINT n, const D3D12_RESOURCE_BARRIER* b);
LiveWriter live_written_by(ID3D12Resource* r);  // (a whole copy of a room this frame or the last: that room)
void live_copy_move(ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT& x, UINT& y,
                    const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX*& box, D3D12_BOX& moved, bool& skip);
extern std::mutex liveZeroLock;
extern ComPtr<ID3D12Resource> liveZero;
extern std::atomic<uint64_t> liveUavClears;
struct LiveUavKey {
    const void* room;
    UINT mip;
    bool operator==(const LiveUavKey& o) const { return room == o.room && mip == o.mip; }
};
struct LiveUavKeyHash {
    size_t operator()(const LiveUavKey& k) const { return std::hash<const void*>()(k.room) ^ (size_t{k.mip} << 1); }
};
extern std::unordered_map<LiveUavKey, LiveCleared, LiveUavKeyHash> liveUavCleared;
inline void live_uav_seen(ListState& s, ID3D12Resource* room, UINT mip) {
    if (!opts.liveEyes || !liveArmed.load(std::memory_order_relaxed) || s.liveUavN >= 8) return;
    s.liveUav[s.liveUavN] = room;
    s.liveUavMip[s.liveUavN++] = mip;
}
void live_uav_clear(List* l, ListState& s);
void live_eye_tex_clear(List* l, ListState& s);
void live_final_note(ListState& s);
void live_mixed_targets(ListState& s, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single);
// At the list's Close: our buffer back to the common state (its next list, on any queue, starts from there).
inline void live_close(List* l, ListState& s) {
    if (!s.liveK || s.liveK->state == 0 || s.liveK->type < 0) return;
    Own own;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {livePatchBuf[s.liveK->type].Get(), 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                    D3D12_RESOURCE_STATE_COMMON};
    l->ResourceBarrier(1, &b);
    s.liveK->state = 0;
}
// Where this list's focus views of `room` are: its focus texture in the list's set (subresource 0, the texture's size),
// else the room's slice 1 (the room's size). False with a set and no texture of the room in it (counted): never slice 1.
struct FocusAt {
    ID3D12Resource* resource = nullptr;
    UINT sub = 0;
    uint32_t w = 0, h = 0;  // the storage's size (copy boxes and stages from it)
    Companion* comp = nullptr;
};
bool focus_at(const ListState& s, ID3D12Resource* room, const Room& info, FocusAt& out);
// The focus texture `tex` in the list's set (a FocusSource handed back by a mod names the texture), else null.
inline Companion* comp_by_tex(const ListState& s, const void* tex) {
    if (!s.comp || !tex) return nullptr;
    for (const auto& e : s.comp->rooms)
        if (e.second->tex.Get() == tex) return comp_of(s, e.first);
    return nullptr;
}
// The geometry a list's readers of its focus views take: with a set, the one its focus draws were made with.
inline bool reader_geometry(const ListState& s, Geometry& g) {
    return s.comp ? list_geometry(s, g) : geometry_now(g);
}
bool comp_bind(List* l, ListState& s);
// The rooms' targets as the pass bound them, before the game's next draw (or our use of its targets).
inline void comp_restore(List* l, ListState& s) {
    if (!s.compBound) return;
    omOriginal(l, s.rtN, s.rtN ? s.rtBoth : nullptr, FALSE, s.dsBound ? &s.dsBoth : nullptr);
    s.compBound = false;
    compBinds.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace impl
}  // namespace simqvfr::mv12
