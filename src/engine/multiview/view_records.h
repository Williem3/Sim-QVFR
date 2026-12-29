// What other files use from view_records.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/rooms.h"

namespace simqvfr::mv12 {
namespace impl {

// A view as the game made it: the resource (no reference: a released one leaves a stale pointer, never called through
// unless its liveness says so), its full desc, and the resource's size and format when the view was made. Interned:
// a heap slot holds the id of its view (4 bytes a slot: ACE's 999,424-slot heap costs 4 MB).
struct ViewRec {
    ID3D12Resource* resource = nullptr;
    ID3D12Resource* counter = nullptr;
    uint8_t kind = 0;  // 1 SRV, 2 UAV, 3 CBV
    uint8_t hasDesc = 0;
    uint16_t mips = 0;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    uint32_t samples = 0;  // the resource's when the view was made (a stale record told from the live one)
    union {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
    };
};
// (the census's name for what it reads of one)
using DescRecord = ViewRec;
extern SRWLOCK poolLock;
extern std::vector<ViewRec> pool;
extern std::unordered_map<uint64_t, uint32_t> poolIndex;
inline bool rec_of(uint32_t id, ViewRec& out) {
    if (!id) return false;
    AcquireSRWLockShared(&poolLock);
    const bool ok = id < pool.size();
    if (ok) out = pool[id];
    ReleaseSRWLockShared(&poolLock);
    return ok;
}

// The game's CBV/SRV/UAV heaps, each slot's view id; a shader-visible one also each slot's origin (the CPU-heap slot it
// was copied from: our tables copy the bytes from there, never reading the shader-visible heap, which D3D12 forbids).
struct HeapRec {
    ID3D12DescriptorHeap* heap = nullptr;  // (identity only)
    SIZE_T cpu = 0;
    UINT64 gpu = 0;
    UINT count = 0, step = 0;  // the slots the game asked for
    bool visible = false;
    uint32_t tail = 0;  // our slots after the game's (a grown shader-visible heap: F1b's remade tables)
    uint32_t maskAt = UINT32_MAX;  // focus screen masks: our tables' first slot (the tail's last kFrames x 8), or none
    uint32_t cullAt = UINT32_MAX, cullN = 0;  // focus culling's fixed view slots (before the masks'), or none
    uint64_t generation = 0;
    std::unique_ptr<std::atomic<uint32_t>[]> ids;
    std::unique_ptr<std::atomic<SIZE_T>[]> origin;
    // (viewAges on at its making) each slot's view's age: viewAgeNow when the view was written (a copy keeps its
    // source's), 0 never written; a record left from a texture released before tells by its age
    std::unique_ptr<std::atomic<uint32_t>[]> age;
    std::mutex ringLock;
    DescriptorRing ring;
};
extern SRWLOCK descRecordLock;
extern std::vector<std::shared_ptr<HeapRec>> recHeaps;
extern std::atomic<uint64_t> heapGeneration;
extern std::atomic<uint64_t> descCopied, descUntracked;
extern std::atomic<bool> recording;
extern std::atomic<UINT> viewStep;
// The views' ages (the sky's own map, asked at launch): heaps made from then on keep each slot's; one more each view
// written and each resource made (view_age_tick).
extern std::atomic<bool> viewAges;
extern std::atomic<uint32_t> viewAgeNow;
extern std::atomic<bool> viewAgesCopyFresh;
inline uint32_t view_age_tick() {
    return viewAgeNow.fetch_add(1, std::memory_order_relaxed) + 1;
}
extern std::atomic<uint64_t> recViews, recViewTicks, recBarriers, recBarrierTicks;
std::shared_ptr<HeapRec> heap_at_cpu(SIZE_T cpu, UINT& index);
std::shared_ptr<HeapRec> heap_at_gpu(UINT64 gpu, UINT& index);
void forget_grown(ID3D12DescriptorHeap* heap);
inline void forget_heap(ID3D12DescriptorHeap* heap, uint64_t generation) {
    AcquireSRWLockExclusive(&descRecordLock);
    const auto gone = std::remove_if(recHeaps.begin(), recHeaps.end(), [&](const auto& h) {
        return h->heap == heap && (!generation || h->generation == generation);
    });
    const bool any = gone != recHeaps.end();
    recHeaps.erase(gone, recHeaps.end());
    ReleaseSRWLockExclusive(&descRecordLock);
    if (any) forget_grown(heap);
}
extern SRWLOCK liveLock;
extern std::unordered_set<ID3D12Resource*> live;
inline bool is_live(ID3D12Resource* r) {
    AcquireSRWLockShared(&liveLock);
    const bool yes = live.count(r) != 0;
    ReleaseSRWLockShared(&liveLock);
    return yes;
}
void forget_post(ID3D12Resource* r);
bool keep_live(ID3D12Resource* r);
void forget_closed(ID3D12Resource* r);
extern std::atomic<SIZE_T> maskWatch[64];
extern std::atomic<uint64_t> maskWatchHit;
extern std::atomic<bool> maskWatching;
extern std::atomic<UINT64> maskHeapGpuNow;
extern std::atomic<uint64_t> maskSuspend;
// (ace_multiview_mask_writers) the resolved slots' textures, followed for writers other than their producer
struct MaskWriterTexture {
    ID3D12Resource* tex = nullptr;  // (identity only: no reference)
    int slot = -1;
};
constexpr uint32_t kMaskWriterTextures = 8;
extern SRWLOCK maskWriterLock;
extern MaskWriterTexture maskWriterSet[kMaskWriterTextures];
extern std::atomic<uint32_t> maskWriterN;
inline bool mask_writers_on() {
    return opts.maskWriters && maskWriterN.load(std::memory_order_relaxed) != 0;
}
inline void mask_writers_set(const MaskWriterTexture* t, uint32_t n) {
    if (!opts.maskWriters) return;
    AcquireSRWLockExclusive(&maskWriterLock);
    for (uint32_t i = 0; i < n; ++i) maskWriterSet[i] = t[i];
    maskWriterN.store(n, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&maskWriterLock);
}
inline int mask_writer_slot(ID3D12Resource* r) {  // (-1: not a resolved slot's texture)
    if (!r || !mask_writers_on()) return -1;
    int slot = -1;
    AcquireSRWLockShared(&maskWriterLock);
    for (uint32_t i = 0; i < maskWriterN.load(std::memory_order_relaxed) && slot < 0; ++i)
        if (maskWriterSet[i].tex == r) slot = maskWriterSet[i].slot;
    ReleaseSRWLockShared(&maskWriterLock);
    return slot;
}
// What the descriptor at a shader-visible GPU handle names (false: not a heap we follow, or nothing recorded there).
inline bool census_descriptor(UINT64 gpu, DescRecord& out) {
    UINT index = 0;
    const std::shared_ptr<HeapRec> h = heap_at_gpu(gpu, index);
    return h && rec_of(h->ids[index].load(std::memory_order_relaxed), out);
}
extern SRWLOCK rootShapeLock;
extern std::unordered_map<ID3D12RootSignature*, std::shared_ptr<const RootShape>> rootShapes;
void census_root(ID3D12RootSignature* r, const void* blob, SIZE_T size);
inline std::shared_ptr<const RootShape> shape_of(ID3D12RootSignature* r) {
    AcquireSRWLockShared(&rootShapeLock);
    std::shared_ptr<const RootShape> s;
    if (const auto it = rootShapes.find(r); it != rootShapes.end()) s = it->second;
    ReleaseSRWLockShared(&rootShapeLock);
    return s;
}
void STDMETHODCALLTYPE srvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h);
void STDMETHODCALLTYPE uavHook(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* counter,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h);
using CbvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
extern CbvFn cbvOriginal;
void STDMETHODCALLTYPE cbvHook(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h);
bool view_heaps(ID3D12Device* d);
// F1b stage 1's final pass: the game's render target views of textures that aren't room textures, 2D, single-sample,
// in a display format (its swap chain images among them): what a full-screen draw into one of them writes.
struct PlainRtv {
    ID3D12Resource* resource = nullptr;  // (identity and the bind's lifetime only: the game binds it alive)
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t w = 0;
    uint32_t h = 0, samples = 0;
};
extern SRWLOCK plainLock;
extern std::unordered_map<SIZE_T, PlainRtv> plainRtvs;
extern std::unordered_map<SIZE_T, ID3D12Resource*> aaTargets;
extern std::unordered_map<SIZE_T, PlainRtv> maskRtvs;
extern std::unordered_map<SIZE_T, PlainRtv> anyRtvs;
extern std::unordered_map<SIZE_T, PlainRtv> widthRtvs;
inline bool width_rtv(D3D12_CPU_DESCRIPTOR_HANDLE h, PlainRtv& out) {
    AcquireSRWLockShared(&plainLock);
    const auto it = widthRtvs.find(h.ptr);
    const bool found = it != widthRtvs.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&plainLock);
    return found;
}
inline bool any_rtv(D3D12_CPU_DESCRIPTOR_HANDLE h, PlainRtv& out) {
    AcquireSRWLockShared(&plainLock);
    const auto it = anyRtvs.find(h.ptr);
    const bool found = it != anyRtvs.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&plainLock);
    return found;
}
inline bool mask_rtv(D3D12_CPU_DESCRIPTOR_HANDLE h, PlainRtv& out) {
    AcquireSRWLockShared(&plainLock);
    const auto it = maskRtvs.find(h.ptr);
    const bool found = it != maskRtvs.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&plainLock);
    return found;
}
bool aa_auto();  // (focus_aa's triggers on: below)
inline ID3D12Resource* aa_target_of(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    AcquireSRWLockShared(&plainLock);
    const auto it = aaTargets.find(h.ptr);
    ID3D12Resource* r = it != aaTargets.end() ? it->second : nullptr;
    ReleaseSRWLockShared(&plainLock);
    return r;
}
extern SRWLOCK chainLock;
extern std::unordered_map<ID3D12Resource*, const void*> chainOf;
extern std::unordered_map<const void*, SubmittedLayout> submittedNow;
inline bool submitted_layout(ID3D12Resource* r, SubmittedLayout& out) {
    AcquireSRWLockShared(&chainLock);
    bool found = false;
    if (const auto it = chainOf.find(r); it != chainOf.end())
        if (const auto sub = submittedNow.find(it->second); sub != submittedNow.end()) out = sub->second, found = true;
    ReleaseSRWLockShared(&chainLock);
    return found;
}
inline bool plain_rtv(D3D12_CPU_DESCRIPTOR_HANDLE h, PlainRtv& out) {
    AcquireSRWLockShared(&plainLock);
    const auto it = plainRtvs.find(h.ptr);
    const bool found = it != plainRtvs.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&plainLock);
    return found;
}
// Our view for a game handle, while its resource is still a room texture.
inline bool view_of(D3D12_CPU_DESCRIPTOR_HANDLE h, View& out) {
    AcquireSRWLockShared(&viewLock);
    const auto it = views.find(h.ptr);
    const bool found = it != views.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&viewLock);
    return found && room_of(out.resource);
}
void STDMETHODCALLTYPE rtvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h);
void STDMETHODCALLTYPE dsvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h);
void STDMETHODCALLTYPE copyDescriptorsHook(ID3D12Device* d, UINT nDst, const D3D12_CPU_DESCRIPTOR_HANDLE* dst,
                                           const UINT* dstSizes, UINT nSrc, const D3D12_CPU_DESCRIPTOR_HANDLE* src,
                                           const UINT* srcSizes, D3D12_DESCRIPTOR_HEAP_TYPE type);
void STDMETHODCALLTYPE copySimpleHook(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                      D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type);

}  // namespace impl
}  // namespace simqvfr::mv12
