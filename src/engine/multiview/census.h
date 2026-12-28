// What other files use from census.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/msaa_diag.h"

#include <tuple>

namespace simqvfr::mv12 {
namespace impl {

struct CensusEntry {
    uint64_t draws = 0, indirect = 0;
    uint32_t instancesMin = UINT32_MAX, instancesMax = 0;
    PipeKind kind = kPipeNeverSeen;
};
extern std::unordered_map<ID3D12PipelineState*, CensusEntry> census;
void note_no_twin(ID3D12PipelineState* pso, PipeKind kind, uint32_t instances /* UINT32_MAX: indirect */);
void census_log();

// The room census: draws into room targets outside a stereo pass (per-eye passes, a whole-target post or composite), by
// pipeline: what F1b's focus post and per-eye passes have to cover. Each second, with the stereo census.
bool geometry_now(Geometry& g);
struct RoomDrawEntry {
    uint64_t draws = 0;
    uint32_t instancesMin = UINT32_MAX, instancesMax = 0, vpCount = 0;
    D3D12_VIEWPORT vp0{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint8_t rts = 0;
    bool depth = false;
};
extern std::unordered_map<ID3D12PipelineState*, RoomDrawEntry> roomCensus;
void note_room_draw(const ListState& s, uint32_t instances);
void room_census_log();

// What one pass's tables and targets name (max over its calls this second), by pipeline. F1b's option A doubles on
// slice 1 only passes whose outputs are all room textures and whose room reads go through tables (not bindless).
// The census runs on one sample frame every kCensusEvery ms, scanning each (pipeline, root signature) pair once a
// session, within a budget of our own time per sample frame (F1b run 6: a scan at every draw made ACE's frames 40 ms).
// Outside a sample frame a draw or dispatch costs the census one atomic load.
constexpr ULONGLONG kCensusEvery = 5000;
extern double censusBudgetMs;
extern std::atomic<uint64_t> censusFrame;
extern std::atomic<uint64_t> censusSample;
extern std::atomic<bool> censusSpent;
extern std::atomic<uint64_t> censusTicks;
extern std::atomic<uint32_t> censusScanned, censusSkipped, censusRepeats;
extern SRWLOCK censusSeenLock;
extern std::unordered_set<uint64_t> censusSeen;

inline bool census_sampling() {
    const uint64_t f = censusFrame.load(std::memory_order_relaxed);
    return f && f == frames.load(std::memory_order_relaxed) && !censusSpent.load(std::memory_order_relaxed);
}
bool census_repeat(const void* pso, const void* root);
// The first sight of a pair this session (and a budget left): scan it.
inline bool census_take(const void* pso, const void* root) {
    const uint64_t key = reinterpret_cast<uint64_t>(pso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(root);
    AcquireSRWLockExclusive(&censusSeenLock);
    const bool first = censusSeen.insert(key).second;
    ReleaseSRWLockExclusive(&censusSeenLock);
    if (!first) censusRepeats.fetch_add(1, std::memory_order_relaxed);
    return first;
}
inline void census_spend(int64_t t0) {
    const uint64_t t = censusTicks.fetch_add(static_cast<uint64_t>(ticks() - t0)) + static_cast<uint64_t>(ticks() - t0);
    if (ms(t) > censusBudgetMs) censusSpent.store(true, std::memory_order_relaxed);
}

struct PassEntry {
    uint64_t draws = 0, dispatches = 0;
    uint32_t roomSrv = 0, roomUav = 0, otherSrv = 0, otherUav = 0, unknown = 0, unbounded = 0;
    uint32_t roomRts = 0, otherRts = 0;
    bool roomDepth = false;
    uint32_t otherUavW = 0, otherUavH = 0, otherUavFormat = 0, groups[3] = {};
};
extern SRWLOCK passCensusLock;
extern std::unordered_map<ID3D12PipelineState*, PassEntry> passCensus;
PassEntry scan_tables(ID3D12RootSignature* root, const UINT64* tables);
void note_pass(ID3D12PipelineState* pso, const PassEntry& one, bool dispatch, const UINT (&groups)[3]);

// A draw outside a stereo pass, or a dispatch: its tables and targets into the table census.
inline void census_draw(const ListState& s) {
    PassEntry one = scan_tables(s.gfxRoot, s.gfxTables);
    one.roomRts = s.roomTargets ? s.roomRts : 0;
    one.roomDepth = s.roomTargets && s.roomDepth;
    one.otherRts = s.otherRts;
    const UINT none[3] = {};
    note_pass(s.gamePso, one, false, none);
}
void table_census_log();

// The copy census: CopyTextureRegion from or into a room texture (ACE 0.10's per-view DLSS inputs are such copies).
struct CopyEntry {
    uint64_t n = 0;
};
extern SRWLOCK copyCensusLock;
extern std::unordered_map<std::string, CopyEntry> copyCensus;

std::shared_ptr<const RootShape> shape_of(ID3D12RootSignature* r);
void cull_after_dispatch(List* l, ListState& s, UINT x, UINT y, UINT z);  // (focus culling, below)
// (focus groups) where a split list's focus ExecuteIndirect draws from: our culled commands, the vertex buffers moved
struct CullEiPlan {
    ID3D12Resource* commands = nullptr;
    uint32_t moved = 0;
    D3D12_GPU_VIRTUAL_ADDRESS from = 0, to = 0;
};
// (a plan: nothing drawn, what to draw from said in it)
bool cull_focus_ei(List* l, ListState& s, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argOffset,
                   ID3D12Resource* count, UINT64 countOffset, CullEiPlan* plan);
void cull_barriers(List* l, ListState& s, UINT n, const D3D12_RESOURCE_BARRIER* b);
void cull_indirect(ListState& s);
void cull_clear(ListState& s, ID3D12Resource* r, const char* what);
void cull_immediate(ListState& s, D3D12_GPU_VIRTUAL_ADDRESS va);
void cull_copy(List* l, ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src, UINT64 srcOffset, UINT64 bytes,
               bool whole);
void ao_dispatch(List* l, ListState& s, UINT x, UINT y, UINT z);  // (focus screen masks' diagnostics)
void msaa_again(List* l, ListState& s);                           // (below)
void ghost_dispatch(List* l, ListState& s);                       // (the spray ghost's probe, below)
void aa_trace_dispatch(List* l, ListState& s);                    // (mv12_aa_trace, below)
void STDMETHODCALLTYPE dispatchHook(List* l, UINT x, UINT y, UINT z);
void STDMETHODCALLTYPE computeRootSigHook(List* l, ID3D12RootSignature* r);
// The compute root arguments (F1b: put back after the veil resample) and root UAVs (a pass writing a buffer).
using Const1Fn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT);
using ConstsFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, const void*, UINT);
using RootVaFn = void(STDMETHODCALLTYPE*)(List*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
extern Const1Fn computeConst1Original;
extern ConstsFn computeConstsOriginal;
extern RootVaFn computeCbvOriginal, computeSrvOriginal, computeUavOriginal, gfxUavOriginal;
inline void note_consts(List* l, UINT index, UINT n, const void* data, UINT offset) {
    if (ownCalls || index >= 64 || offset >= 64 || !data) return;
    ListState& s = state_of(l);
    if (!s.consts) s.consts.reset(new uint32_t[64 * 64]());
    n = std::min<UINT>(n, 64 - offset);
    std::memcpy(&s.consts[index * 64 + offset], data, n * 4);
    for (UINT i = 0; i < n; ++i) s.constSet[index] |= 1ull << (offset + i);
    s.computeKind[index] = 2;
}
inline void STDMETHODCALLTYPE computeConst1Hook(List* l, UINT index, UINT value, UINT offset) {
    note_consts(l, index, 1, &value, offset);
    computeConst1Original(l, index, value, offset);
}
inline void STDMETHODCALLTYPE computeConstsHook(List* l, UINT index, UINT n, const void* data, UINT offset) {
    note_consts(l, index, n, data, offset);
    computeConstsOriginal(l, index, n, data, offset);
}
inline void note_root_va(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va, uint8_t kind) {
    if (ownCalls || index >= 64) return;
    ListState& s = state_of(l);
    s.computeKind[index] = kind;
    s.computeVa[index] = va;
    if (kind == 5) s.computeUavSet |= 1ull << index;
}
inline void STDMETHODCALLTYPE computeCbvHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    note_root_va(l, index, va, 3);
    computeCbvOriginal(l, index, va);
}
inline void STDMETHODCALLTYPE computeSrvHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    note_root_va(l, index, va, 4);
    computeSrvOriginal(l, index, va);
}
inline void STDMETHODCALLTYPE computeUavHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    note_root_va(l, index, va, 5);
    computeUavOriginal(l, index, va);
}
// focus_aa: the game's graphics root CBVs and descriptor heaps, recorded (its projections read; put back after ours).
using HeapsFn = void(STDMETHODCALLTYPE*)(List*, UINT, ID3D12DescriptorHeap* const*);
extern HeapsFn heapsOriginal;
extern RootVaFn gfxCbvOriginal;
inline void STDMETHODCALLTYPE gfxCbvHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!ownCalls && index < 64) {
        ListState& s = state_of(l);
        s.gfxCbv[index] = va;
        grp_param(s, index, kParamCbv, va);
    }
    gfxCbvOriginal(l, index, va);
}
void STDMETHODCALLTYPE heapsHook(List* l, UINT n, ID3D12DescriptorHeap* const* h);
bool aa_note_copy(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, const D3D12_TEXTURE_COPY_LOCATION* src,
                  const D3D12_BOX* box, bool fromRoom, bool intoRoom);
inline void STDMETHODCALLTYPE gfxUavHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!ownCalls && index < 64) {
        ListState& s = state_of(l);
        s.gfxUavSet |= 1ull << index;
        s.gfxUav[index] = va;
        grp_param(s, index, kParamUav, va);
    }
    gfxUavOriginal(l, index, va);
}
extern std::atomic<uint64_t> aaStateCalls, aaStateTicks;
extern thread_local uint32_t aaStateN;
int64_t clock_pair_cost();
struct AaStateClock {
    bool timed = (++aaStateN & 63) == 0;
    int64_t t0 = timed ? ticks() : 0;
    ~AaStateClock() {
        if (!timed) return;
        const int64_t t = std::max<int64_t>(0, ticks() - t0 - clock_pair_cost());
        aaStateCalls.fetch_add(64, std::memory_order_relaxed);
        aaStateTicks.fetch_add(static_cast<uint64_t>(t) * 64, std::memory_order_relaxed);
    }
};
extern Const1Fn gfxConst1Original;
extern ConstsFn gfxConstsOriginal;
extern RootVaFn gfxSrvOriginal;
using TopologyFn = void(STDMETHODCALLTYPE*)(List*, D3D12_PRIMITIVE_TOPOLOGY);
using VbFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
using IbFn = void(STDMETHODCALLTYPE*)(List*, const D3D12_INDEX_BUFFER_VIEW*);
extern TopologyFn topologyOriginal;
extern VbFn vbOriginal;
extern IbFn ibOriginal;
inline void note_gfx_consts(List* l, UINT index, UINT n, const void* data, UINT offset) {
    if (ownCalls || index >= 64 || offset >= 64 || !data) return;
    const AaStateClock clock;
    ListState& s = state_of(l);
    if (!s.gfxConsts) s.gfxConsts.reset(new uint32_t[64 * 64]());
    n = std::min<UINT>(n, 64 - offset);
    std::memcpy(&s.gfxConsts[index * 64 + offset], data, n * 4);
    for (UINT i = 0; i < n; ++i) s.gfxConstSet[index] |= 1ull << (offset + i);
    grp_consts(s, index, n, data, offset);
}
inline void STDMETHODCALLTYPE gfxConst1Hook(List* l, UINT index, UINT value, UINT offset) {
    note_gfx_consts(l, index, 1, &value, offset);
    gfxConst1Original(l, index, value, offset);
}
inline void STDMETHODCALLTYPE gfxConstsHook(List* l, UINT index, UINT n, const void* data, UINT offset) {
    note_gfx_consts(l, index, n, data, offset);
    gfxConstsOriginal(l, index, n, data, offset);
}
inline void STDMETHODCALLTYPE gfxSrvHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!ownCalls && index < 64) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.gfxSrv[index] = va;
        grp_param(s, index, kParamSrv, va);
    }
    gfxSrvOriginal(l, index, va);
}
inline void STDMETHODCALLTYPE topologyHook(List* l, D3D12_PRIMITIVE_TOPOLOGY t) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.topology = t;
        grp_topology(s, t);
    }
    topologyOriginal(l, t);
}
void STDMETHODCALLTYPE vbHook(List* l, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v);
using BlendFn = void(STDMETHODCALLTYPE*)(List*, const FLOAT[4]);
using StencilFn = void(STDMETHODCALLTYPE*)(List*, UINT);
using PredicationFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT64, D3D12_PREDICATION_OP);
using ViewMaskFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList1*, UINT);
using ShadingRateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList5*, D3D12_SHADING_RATE,
                                               const D3D12_SHADING_RATE_COMBINER*);
using ShadingImageFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList5*, ID3D12Resource*);
extern BlendFn blendOriginal;
extern StencilFn stencilOriginal;
extern PredicationFn predicationOriginal;
extern ViewMaskFn viewMaskOriginal;
extern ShadingRateFn shadingRateOriginal;
extern ShadingImageFn shadingImageOriginal;
inline void STDMETHODCALLTYPE blendHook(List* l, const FLOAT f[4]) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        for (int i = 0; i < 4; ++i) s.blend[i] = f ? f[i] : 1.0f;
        grp_blend(s, f);
    }
    blendOriginal(l, f);
}
inline void STDMETHODCALLTYPE stencilHook(List* l, UINT ref) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.stencilRef = ref;
        grp_stencil(s, ref);
    }
    stencilOriginal(l, ref);
}
inline void STDMETHODCALLTYPE predicationHook(List* l, ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP op) {
    grp_flush(l, kGrpQuery);
    if (!ownCalls) {
        const AaStateClock clock;
        state_of(l).predicated = buffer != nullptr;
    }
    predicationOriginal(l, buffer, offset, op);
}
inline void STDMETHODCALLTYPE viewMaskHook(ID3D12GraphicsCommandList1* l, UINT mask) {
    grp_flush(l, kGrpRaster);
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.viewMask = mask;
        s.viewMaskSet = true;
    }
    viewMaskOriginal(l, mask);
}
void STDMETHODCALLTYPE shadingRateHook(ID3D12GraphicsCommandList5* l, D3D12_SHADING_RATE rate,
                                       const D3D12_SHADING_RATE_COMBINER* c);
using ClearUavFloatFn = void(STDMETHODCALLTYPE*)(List*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                 ID3D12Resource*, const FLOAT[4], UINT, const D3D12_RECT*);
using ClearUavUintFn = void(STDMETHODCALLTYPE*)(List*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                ID3D12Resource*, const UINT[4], UINT, const D3D12_RECT*);
extern ClearUavFloatFn clearUavFloatOriginal;
extern ClearUavUintFn clearUavUintOriginal;
// (the spray ghost: a flags room's UAV clear logged, made whole with the whole clear on; below)
enum GhostClearKind : int { kClearRtv, kClearDsv, kClearUavUint, kClearUavFloat, kClearCopy, kClearCopyResource };
const char* const kGhostClearNames[] = {"RTV clear",         "DSV clear",    "UAV clear (uint)",
                                        "UAV clear (float)", "copy into it", "CopyResource into it"};
bool flags_uav_clear(List* l, ID3D12Resource* res, int kind, UINT n, const D3D12_RECT* r,
                     const std::function<void()>& whole);
void STDMETHODCALLTYPE clearUavFloatHook(List* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                         ID3D12Resource* r, const FLOAT v[4], UINT n, const D3D12_RECT* rects);
void STDMETHODCALLTYPE clearUavUintHook(List* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                        ID3D12Resource* r, const UINT v[4], UINT n, const D3D12_RECT* rects);
inline void STDMETHODCALLTYPE shadingImageHook(ID3D12GraphicsCommandList5* l, ID3D12Resource* image) {
    grp_flush(l, kGrpRaster);
    if (!ownCalls) {
        const AaStateClock clock;
        state_of(l).shadingRateImage = image != nullptr;
    }
    shadingImageOriginal(l, image);
}
extern void** aaListVtable;
extern void** aaList1Vtable;
extern void** aaList2Vtable;
extern void** aaList5Vtable;
extern void** grpList3Vtable;
extern void** grpList4Vtable;
extern void** grpList6Vtable;
extern void** grpList8Vtable;
extern void** grpList9Vtable;
extern void** grpList10Vtable;
extern bool aaStateHooked;
extern bool groupHooksIn;
extern bool endPassIn;
extern void** endPassVtable;
// (focus culling) an immediate write into a followed buffer: ours can't follow it
using WriteImmediateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList2*, UINT,
                                                  const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER*,
                                                  const D3D12_WRITEBUFFERIMMEDIATE_MODE*);
extern WriteImmediateFn writeImmediateOriginal;
void STDMETHODCALLTYPE writeImmediateHook(ID3D12GraphicsCommandList2* l, UINT n,
                                          const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p,
                                          const D3D12_WRITEBUFFERIMMEDIATE_MODE* m);
void STDMETHODCALLTYPE ibHook(List* l, const D3D12_INDEX_BUFFER_VIEW* v);
// Focus groups: the list's calls that a recorded focus draw can't be moved across and that nothing else of ours hooks:
// the group drawn first (`Why`); `Breaks`: state we don't follow after it (nothing recorded in that list since).
// (the resolve census: ResolveSubresourceRegion is seen only here, while these hooks are in)
inline void resolve_census_region(ID3D12GraphicsCommandList1* l, ID3D12Resource* dst, UINT dstSub, UINT x, UINT y,
                                  ID3D12Resource* src, UINT srcSub, D3D12_RECT* rect, DXGI_FORMAT format,
                                  D3D12_RESOLVE_MODE) {
    if (!ownCalls && !passing) resolve_census(l, dst, dstSub, src, srcSub, format, true, rect, x, y);
}
// A ResolveSubresourceRegion between two rooms with focus textures in use: not made between their textures (slice 1
// isn't written either); the destination's focus texture booked stale for the freshness fill, said once a session.
void resolve_region_comp(ID3D12GraphicsCommandList1* l, ID3D12Resource* dst, ID3D12Resource* src);
template <int Id, uint8_t Why, bool Breaks, class I, class... A>
struct GroupHook {
    static inline void(STDMETHODCALLTYPE* original)(I*, A...) = nullptr;
    static void STDMETHODCALLTYPE hook(I* l, A... a) {
        if constexpr (Id == 12) resolve_census_region(l, a...);
        if (!ownCalls && opts.focusTextures) {
            ListState& s = state_of(l);
            if (s.grp.draws) group_flush(l, s, Why);
            if (Breaks) s.grp.broken = true;
        }
        original(l, a...);
        if constexpr (Id == 12) resolve_region_comp(l, std::get<0>(std::tie(a...)), std::get<4>(std::tie(a...)));
    }
};
using List1 = ID3D12GraphicsCommandList1;
using List3 = ID3D12GraphicsCommandList3;
using List4 = ID3D12GraphicsCommandList4;
using List6 = ID3D12GraphicsCommandList6;
using List8 = ID3D12GraphicsCommandList8;
using List9 = ID3D12GraphicsCommandList9;
using List10 = ID3D12GraphicsCommandList10;
using GhClearState = GroupHook<1, kGrpBundle, true, List, ID3D12PipelineState*>;
using GhDiscard = GroupHook<2, kGrpClear, false, List, ID3D12Resource*, const D3D12_DISCARD_REGION*>;
using GhCopyTiles = GroupHook<3, kGrpCopy, false, List, ID3D12Resource*, const D3D12_TILED_RESOURCE_COORDINATE*,
                              const D3D12_TILE_REGION_SIZE*, ID3D12Resource*, UINT64, D3D12_TILE_COPY_FLAGS>;
using GhBeginQuery = GroupHook<4, kGrpQuery, false, List, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT>;
using GhEndQuery = GroupHook<5, kGrpQuery, false, List, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT>;
using GhResolveQuery =
    GroupHook<6, kGrpQuery, false, List, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT, UINT, ID3D12Resource*, UINT64>;
using GhBundle = GroupHook<7, kGrpBundle, true, List, ID3D12GraphicsCommandList*>;
using GhAtomic = GroupHook<8, kGrpCopy, false, List1, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT,
                           ID3D12Resource* const*, const D3D12_SUBRESOURCE_RANGE_UINT64*>;
using GhAtomic64 = GroupHook<9, kGrpCopy, false, List1, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT,
                             ID3D12Resource* const*, const D3D12_SUBRESOURCE_RANGE_UINT64*>;
using GhDepthBounds = GroupHook<10, kGrpRaster, false, List1, FLOAT, FLOAT>;
using GhSamplePositions = GroupHook<11, kGrpRaster, false, List1, UINT, UINT, D3D12_SAMPLE_POSITION*>;
using GhResolveRegion = GroupHook<12, kGrpResolve, false, List1, ID3D12Resource*, UINT, UINT, UINT, ID3D12Resource*,
                                  UINT, D3D12_RECT*, DXGI_FORMAT, D3D12_RESOLVE_MODE>;
using GhProtected = GroupHook<13, kGrpRaster, false, List3, ID3D12ProtectedResourceSession*>;
using GhInitMeta = GroupHook<14, kGrpDispatch, false, List4, ID3D12MetaCommand*, const void*, SIZE_T>;
using GhExecMeta = GroupHook<15, kGrpDispatch, false, List4, ID3D12MetaCommand*, const void*, SIZE_T>;
using GhBuildAs = GroupHook<16, kGrpDispatch, false, List4, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*,
                            UINT, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*>;
using GhEmitAs =
    GroupHook<17, kGrpDispatch, false, List4, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*, UINT,
              const D3D12_GPU_VIRTUAL_ADDRESS*>;
using GhCopyAs = GroupHook<18, kGrpCopy, false, List4, D3D12_GPU_VIRTUAL_ADDRESS, D3D12_GPU_VIRTUAL_ADDRESS,
                           D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE>;
using GhStateObject = GroupHook<19, kGrpDispatch, false, List4, ID3D12StateObject*>;
using GhRays = GroupHook<20, kGrpDispatch, false, List4, const D3D12_DISPATCH_RAYS_DESC*>;
using GhMesh = GroupHook<21, kGrpDraw, false, List6, UINT, UINT, UINT>;
using GhStencilPair = GroupHook<22, kGrpRaster, true, List8, UINT, UINT>;  // (two references: ours sets one)
using GhDepthBias = GroupHook<23, kGrpRaster, false, List9, FLOAT, FLOAT, FLOAT>;
using GhStripCut = GroupHook<25, kGrpRaster, false, List9, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>;
using GhProgram = GroupHook<26, kGrpDispatch, false, List10, const D3D12_SET_PROGRAM_DESC*>;
using GhGraph = GroupHook<27, kGrpDispatch, false, List10, const D3D12_DISPATCH_GRAPH_DESC*>;
// Stream output: the group drawn first; while it is bound no focus draw is recorded (both views write its buffers).
using SoFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, const D3D12_STREAM_OUTPUT_BUFFER_VIEW*);
extern SoFn soOriginal;
void STDMETHODCALLTYPE soHook(List* l, UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v);

}  // namespace impl
}  // namespace simqvfr::mv12
