// What other files use from state_hooks.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::vector<std::pair<void**, size_t>> slotsLeftIn;
extern std::atomic<bool> nullLeftRuleForTests;
extern std::atomic<int> grpRefuseSlotForTests;
extern int grpWalkMode, grpWalkIndex, grpWalkOurs, grpWalkTotal;
bool group_walk(int mode);
bool group_walk(int mode);
bool aa_state_hooks(bool on);
inline void STDMETHODCALLTYPE gfxTableHook(List* l, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookLists);
    if (!ownCalls && index < 64) {
        ListState& s = state_of(l);
        s.gfxTables[index] = h.ptr;
        s.gfxTableGen[index] = s.heapGen;
        grp_param(s, index, kParamTable, h.ptr);
    }
    gfxTableOriginal(l, index, h);
}
inline void STDMETHODCALLTYPE computeTableHook(List* l, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookLists);
    if (!ownCalls && index < 64) {
        ListState& s = state_of(l);
        s.computeTables[index] = h.ptr;
        s.computeTableGen[index] = s.heapGen;
        s.computeKind[index] = 1;
    }
    computeTableOriginal(l, index, h);
}
extern std::atomic<bool> ghostProbeOn;  // (the spray ghost's probe, below)
void ghost_copy_seen(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, const D3D12_TEXTURE_COPY_LOCATION* src,
                     const D3D12_BOX* box);
void STDMETHODCALLTYPE copyRegionHook(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                      const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box);
bool comp_copy(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
               const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box, const Room& rs);
extern std::atomic<UINT> tailWanted;
// F1b (post): a resolve of a multisampled room texture into another room texture (the game's MSAA resolve of its scene
// colour before its post) resolves slice 1 too, so the post made on slice 1 reads the focus views resolved.
using ResolveFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT);
extern ResolveFn resolveOriginal;
void STDMETHODCALLTYPE resolveHook(List* l, ID3D12Resource* dst, UINT dstSub, ID3D12Resource* src, UINT srcSub,
                                   DXGI_FORMAT format);

// GetDesc on a heap grown with our tail: the game's NumDescriptors to every caller but the runtime (the vtable copy, as
// a room texture's GetDesc).
using HeapGetDescFn = D3D12_DESCRIPTOR_HEAP_DESC*(STDMETHODCALLTYPE*)(ID3D12DescriptorHeap*,
                                                                      D3D12_DESCRIPTOR_HEAP_DESC*);
struct HeapClass {
    ObjectVtable vtable;
    HeapGetDescFn getDesc = nullptr;
};
extern HeapClass heapClasses[4];
extern SRWLOCK grownLock;
extern std::unordered_map<ID3D12DescriptorHeap*, UINT> grownHeaps;

void masks_new_heap(ID3D12Device* d, const HeapRec& h);  // (focus screen masks: below)
HRESULT STDMETHODCALLTYPE heapHook(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** out);
void copy_census_log();

// The twin for this draw, or null: when it may be bound (a session, not failed safe, our CBV bound for this root
// signature, the twin ready). The twins draw the eyes too, so a depth prepass and its main pass must come from one
// pipeline set (F1a's first run lost the steering wheel and driver with twins and the game's pipelines mixed): a list
// doubles every stereo draw or none (DoublingMode, before_draw).
inline ID3D12PipelineState* focus_twin(ListState& s, int& kind) {
    ID3D12PipelineState* twin = nullptr;
    kind = s.gamePso ? twin_of(s.gamePso, twin) : 0;
    if (kind == 2 && s.rootIndex != UINT32_MAX && is_active()) return twin;
    if (kind == 1 && s.stereo && s.roomTargets) bump(kStereoDrawsNoTwin);
    return nullptr;
}

inline bool geometry_now(Geometry& g) {
    if (!geometryKnown.load(std::memory_order_acquire)) return false;
    AcquireSRWLockShared(&geometryLock);
    g = geometry;
    ReleaseSRWLockShared(&geometryLock);
    return g.focusW && g.focusH;
}

inline void set_four(List* l, ListState& s) {
    Geometry g;
    if (!list_geometry(s, g)) return;
    D3D12_VIEWPORT four[4];
    D3D12_RECT rects[4];
    four_views(g, s.eyes, four, rects, s.eyeRectsSet ? s.eyeRects : nullptr);
    live_four(s, four, rects);
    viewportsOriginal(l, 4, four);
    scissorsOriginal(l, 4, rects);
}
// A widened flags pass with two viewports (ace_multiview_flags_two_viewports): the eyes' two as the replay binds them,
// the four only around its focus draws (FourAround).
inline void bind_two(List* l, ListState& s) {
    D3D12_RECT rects[2];
    for (int i = 0; i < 2; ++i)
        rects[i] = s.eyeRectsSet
                       ? s.eyeRects[i]
                       : D3D12_RECT{static_cast<LONG>(s.eyes[i].TopLeftX), static_cast<LONG>(s.eyes[i].TopLeftY),
                                    static_cast<LONG>(s.eyes[i].TopLeftX + s.eyes[i].Width),
                                    static_cast<LONG>(s.eyes[i].TopLeftY + s.eyes[i].Height)};
    put_viewports(l, s, 2, s.eyes);
    put_scissors(l, s, 2, rects);
}
extern std::atomic<bool> fourAroundOff;
struct FourAround {
    List* l;
    ListState& s;
    bool on;
    FourAround(List* list, ListState& state)
        : l(list), s(state), on(state.flagsTwoVp && !fourAroundOff.load(std::memory_order_relaxed)) {
        if (on) set_four(l, s);
    }
    ~FourAround() {
        if (on) bind_two(l, s);
    }
};
extern std::atomic<bool> flagsWidthOn, oitCompositeOn;
extern SRWLOCK flagsLock;
extern FlagsRoomList flagsRooms;
extern std::atomic<uint32_t> flagsRoomsN;
extern std::atomic<bool> flagsTestAll;
inline bool is_flags_room(const void* r) {
    if (r && flagsTestAll.load(std::memory_order_relaxed)) return true;
    if (!r || !flagsRoomsN.load(std::memory_order_relaxed)) return false;
    AcquireSRWLockShared(&flagsLock);
    const bool has = flagsRooms.has(r);
    ReleaseSRWLockShared(&flagsLock);
    return has;
}

}  // namespace impl
}  // namespace simqvfr::mv12
