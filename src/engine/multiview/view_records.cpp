// View records: what each descriptor the game writes names, and the views of ours made beside them.
#include "engine/multiview/view_records.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/sky_eye.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- view records: what each CBV/SRV/UAV descriptor the game writes names (the census; F1b remakes its tables) ----

SRWLOCK poolLock = SRWLOCK_INIT;
constexpr size_t kPoolMost = 4u << 20;             // ids past it aren't given (the slot then reads unrecorded)
std::atomic<bool> poolFullSaid{false};

uint64_t rec_hash(const ViewRec& r) {
    uint64_t h = 14695981039346656037ull;
    const auto* p = reinterpret_cast<const uint8_t*>(&r);
    for (size_t i = 0; i < sizeof(r); ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
uint32_t intern(const ViewRec& r) {
    const uint64_t h = rec_hash(r);
    AcquireSRWLockShared(&poolLock);
    if (const auto it = poolIndex.find(h);
        it != poolIndex.end() && std::memcmp(&pool[it->second], &r, sizeof(r)) == 0) {
        const uint32_t id = it->second;
        ReleaseSRWLockShared(&poolLock);
        return id;
    }
    ReleaseSRWLockShared(&poolLock);
    AcquireSRWLockExclusive(&poolLock);
    uint32_t id = 0;
    if (const auto it = poolIndex.find(h);
        it != poolIndex.end() && std::memcmp(&pool[it->second], &r, sizeof(r)) == 0) {
        id = it->second;
    } else if (pool.size() < kPoolMost) {
        id = static_cast<uint32_t>(pool.size());
        pool.push_back(r);
        poolIndex[h] = id;  // (a hash shared by two records: the later one indexed, both kept)
    }
    ReleaseSRWLockExclusive(&poolLock);
    if (!id && !poolFullSaid.exchange(true))
        logf("d3d12 multiview: view records full (%zu distinct views): later ones read as not recorded", kPoolMost);
    return id;
}
SRWLOCK descRecordLock = SRWLOCK_INIT;           // the heap list
std::atomic<uint64_t> heapGeneration{0};
std::atomic<uint64_t> descCopied{0}, descUntracked{0};
std::atomic<bool> recording{false};  // the census or a stage is on: views and copies recorded
std::atomic<UINT> viewStep{0};       // a CBV/SRV/UAV descriptor's size on the game's device
std::atomic<bool> viewAges{false};   // (the sky own map asked at launch: each slot's view age kept)
std::atomic<uint32_t> viewAgeNow{0};
std::atomic<bool> viewAgesCopyFresh{false};
// What the always-on recording costs on the game's threads (logged each second): views recorded (the intern), and
// barriers noted in a list's state map (F1b), with their QPC ticks.
std::atomic<uint64_t> recViews{0}, recViewTicks{0}, recBarriers{0}, recBarrierTicks{0};

std::shared_ptr<HeapRec> heap_at_cpu(SIZE_T cpu, UINT& index) {
    AcquireSRWLockShared(&descRecordLock);
    std::shared_ptr<HeapRec> found;
    auto it = std::upper_bound(recHeaps.begin(), recHeaps.end(), cpu,
                               [](SIZE_T v, const std::shared_ptr<HeapRec>& h) { return v < h->cpu; });
    if (it != recHeaps.begin()) {
        const auto& h = *std::prev(it);
        if (cpu >= h->cpu && cpu < h->cpu + static_cast<SIZE_T>(h->count) * h->step) {
            found = h;
            index = static_cast<UINT>((cpu - h->cpu) / h->step);
        }
    }
    ReleaseSRWLockShared(&descRecordLock);
    return found;
}
std::shared_ptr<HeapRec> heap_at_gpu(UINT64 gpu, UINT& index) {
    AcquireSRWLockShared(&descRecordLock);
    std::shared_ptr<HeapRec> found;
    for (const auto& h : recHeaps)
        if (h->visible && gpu >= h->gpu && gpu < h->gpu + static_cast<UINT64>(h->count) * h->step) {
            found = h;
            index = static_cast<UINT>((gpu - h->gpu) / h->step);
            break;
        }
    ReleaseSRWLockShared(&descRecordLock);
    return found;
}

// Resources alive now (made through our hooks, a sentinel each): a view of one may be made again in our tables.
SRWLOCK liveLock = SRWLOCK_INIT;
void forget_live(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&liveLock);
    live.erase(r);
    ReleaseSRWLockExclusive(&liveLock);
    forget_post(r);  // (ours made for it: a veil's, a hand-back's)
    forget_records(r, "released");
    sky_texture_gone(r);  // (the sky's own map: a pair naming it let go at once)
}
// (the sky's own map) a texture's release followed from now on, apart from `live` (F1b's): the post stage's
// sentinel where it has one, else a sentinel of the same kind not in `live`; its release ends in forget_live either
// way. false: it can't be followed.
bool keep_live(ID3D12Resource* r) {
    if (!r) return false;
    return is_live(r) || attach_sentinel(r, kKindLive, 0);
}
// A resource the game made (F1b: a view of it may be made again while it lives).
void note_live(void* object) {
    if (!object || ownCalls || !(opts.stages & kStagePost)) return;
    auto* r = static_cast<ID3D12Resource*>(object);
    AcquireSRWLockExclusive(&liveLock);
    live.insert(r);
    ReleaseSRWLockExclusive(&liveLock);
    if (!attach_sentinel(r, kKindLive, 0)) forget_live(r);
}

// Focus screen masks: the descriptors each resolved index names (CPU addresses), watched: a game write over one
// suspends the masks at once (a texture made again at the same index: our table would name the old one) and makes the
// next tables wait for a fresh read of it.
std::atomic<SIZE_T> maskWatch[64] = {};
std::atomic<uint64_t> maskWatchHit{0};  // (the slots whose descriptor was written)
std::atomic<bool> maskWatching{false};
std::atomic<UINT64> maskHeapGpuNow{0};  // the heap the resolved values were looked up in: a draw in another reads none
std::atomic<uint64_t> maskSuspend{0};   // the frame (+1) in which no slot is resolved (a stale slice 1 or table)
SRWLOCK maskWriterLock = SRWLOCK_INIT;
MaskWriterTexture maskWriterSet[kMaskWriterTextures];  // (maskWriterLock)
std::atomic<uint32_t> maskWriterN{0};
void mask_watch(SIZE_T from, SIZE_T to) {
    for (uint32_t i = 0; i < 64; ++i) {
        const SIZE_T w = maskWatch[i].load(std::memory_order_relaxed);
        if (w && w >= from && w < to) {
            maskWatchHit.fetch_or(1ull << i, std::memory_order_relaxed);
            maskSuspend.store(frames.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
    }
}
void census_view(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* r, uint8_t kind, const void* desc = nullptr,
                 ID3D12Resource* counter = nullptr) {
    if (!recording.load(std::memory_order_relaxed) || ownCalls) return;
    if (maskWatching.load(std::memory_order_relaxed)) mask_watch(h.ptr, h.ptr + 1);
    const int64_t t0 = ticks();
    struct Spent {
        int64_t t0;
        ~Spent() {
            recViews.fetch_add(1, std::memory_order_relaxed);
            recViewTicks.fetch_add(static_cast<uint64_t>(ticks() - t0), std::memory_order_relaxed);
        }
    } spent{t0};
    UINT index = 0;
    const std::shared_ptr<HeapRec> heap = heap_at_cpu(h.ptr, index);
    if (!heap) return;
    ViewRec rec;
    std::memset(&rec, 0, sizeof(rec));  // (the bytes are the record's identity: no stray padding)
    rec.resource = r;
    rec.counter = counter;
    rec.kind = kind;
    rec.hasDesc = desc ? 1 : 0;
    if (desc) {
        if (kind == 1)
            rec.srv = *static_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC*>(desc);
        else if (kind == 2)
            rec.uav = *static_cast<const D3D12_UNORDERED_ACCESS_VIEW_DESC*>(desc);
        else
            rec.cbv = *static_cast<const D3D12_CONSTANT_BUFFER_VIEW_DESC*>(desc);
    }
    if (r) {
        const D3D12_RESOURCE_DESC d = real_desc(r);
        rec.w = static_cast<uint32_t>(std::min<UINT64>(d.Width, UINT32_MAX));
        rec.h = d.Height;
        rec.format = d.Format;
        rec.dim = d.Dimension;
        rec.mips = d.MipLevels;
        rec.samples = d.SampleDesc.Count;
    }
    heap->ids[index].store(intern(rec), std::memory_order_relaxed);
    if (heap->visible) heap->origin[index].store(0, std::memory_order_relaxed);
    if (heap->age) heap->age[index].store(view_age_tick(), std::memory_order_relaxed);
}
// A descriptor copy of n descriptors from src to dst (CBV/SRV/UAV heaps): the records follow, and a shader-visible
// slot notes the CPU-heap slot its bytes came from.
void census_copy(SIZE_T dst, SIZE_T src, UINT n, UINT step) {
    if (!recording.load(std::memory_order_relaxed)) return;
    if (maskWatching.load(std::memory_order_relaxed)) mask_watch(dst, dst + static_cast<SIZE_T>(n) * step);
    descCopied.fetch_add(n, std::memory_order_relaxed);
    UINT di = 0, si = 0;
    for (UINT done = 0; done < n;) {
        const std::shared_ptr<HeapRec> d = heap_at_cpu(dst + static_cast<SIZE_T>(done) * step, di);
        const std::shared_ptr<HeapRec> s = heap_at_cpu(src + static_cast<SIZE_T>(done) * step, si);
        if (!d) {  // (a heap we don't follow: the rest of this range not either)
            descUntracked.fetch_add(n - done, std::memory_order_relaxed);
            return;
        }
        const UINT run = std::min({n - done, d->count - di, s ? s->count - si : n - done});
        for (UINT i = 0; i < run; ++i) {
            const uint32_t id = s ? s->ids[si + i].load(std::memory_order_relaxed) : 0;
            d->ids[di + i].store(id, std::memory_order_relaxed);
            // (a copy's view is as old as its source's; from a heap with no stamps, or not followed: not known, 0;
            // viewAgesCopyFresh (the tests' control) a fresh one, as before)
            if (d->age)
                d->age[di + i].store(s && s->age ? s->age[si + i].load(std::memory_order_relaxed)
                                     : viewAgesCopyFresh.load(std::memory_order_relaxed) ? view_age_tick()
                                                                                         : 0u,
                                     std::memory_order_relaxed);
            if (d->visible) {
                SIZE_T from = 0;
                if (s && !s->visible)
                    from = s->cpu + static_cast<SIZE_T>(si + i) * step;
                else if (s)
                    from = s->origin[si + i].load(std::memory_order_relaxed);
                d->origin[di + i].store(from, std::memory_order_relaxed);
            }
        }
        done += run;
    }
}

// Each root signature's descriptor tables (RootShape, d3d12_multiview_logic.h), read as the game makes it.
SRWLOCK rootShapeLock = SRWLOCK_INIT;

void census_root(ID3D12RootSignature* r, const void* blob, SIZE_T size) {
    if (!recording.load(std::memory_order_relaxed) || !r) return;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> de;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&de))) ||
        FAILED(de->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) || !v) {
        AcquireSRWLockExclusive(&rootShapeLock);  // (not read: a released one's shape at its address never taken)
        rootShapes.erase(r);
        ReleaseSRWLockExclusive(&rootShapeLock);
        return;
    }
    auto shape = std::make_shared<RootShape>(root_shape(v->Desc_1_1));
    AcquireSRWLockExclusive(&rootShapeLock);
    rootShapes[r] = std::move(shape);
    ReleaseSRWLockExclusive(&rootShapeLock);
}

// Views of a room texture that name no slice (null desc): one of slice 0, as the game's shaders declare (a Texture2D);
// D3D12's default view of a 2-layer texture would be an array of both. Recorded as made (F1b: our tables remake them).
void STDMETHODCALLTYPE srvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    Room room;
    if (!desc && !ownCalls && room_of(r, &room)) {
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = room.format;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (room.samples > 1) {
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            s.Texture2D.MipLevels = room.mips;
        }
        census_view(h, r, 1, &s);
        return srvOriginal(d, r, &s, h);
    }
    census_view(h, r, 1, desc);
    srvOriginal(d, r, desc, h);
}
void STDMETHODCALLTYPE uavHook(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* counter,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    Room room;
    if (!desc && !ownCalls && room_of(r, &room)) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = room.format;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        census_view(h, r, 2, &u, counter);
        return uavOriginal(d, r, counter, &u, h);
    }
    census_view(h, r, 2, desc, counter);
    uavOriginal(d, r, counter, desc, h);
}
CbvFn cbvOriginal;
void STDMETHODCALLTYPE cbvHook(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    census_view(h, nullptr, 3, desc);
    cbvOriginal(d, desc, h);
}

// Our view heaps, on the device the game makes its first room view on (a game may make its views before its session).
bool view_heaps(ID3D12Device* d) {
    if (rtvHeap && dsvHeap) return true;
    Own own;
    const D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvSlots},
        dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvSlots};
    if (FAILED(d->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtvHeap))) ||
        FAILED(d->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsvHeap)))) {
        rtvHeap.Reset();
        dsvHeap.Reset();
        if (say(kSayView, 4))
            log_line("d3d12 multiview: our view heaps refused: room views left single (no focus views)");
        return false;
    }
    rtvStep = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    dsvStep = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    return true;
}

// The game's render target / depth view of a room texture: ours of both slices and of slice 1, made beside it, only
// when the resource's real desc says two layers (a resource made some way we don't see at a room's old address is not
// one).
void make_views(ID3D12Device* d, ID3D12Resource* r, const Room& room, bool depth, DXGI_FORMAT format, UINT mip,
                D3D12_CPU_DESCRIPTOR_HANDLE game, D3D12_DSV_FLAGS dsvFlags = D3D12_DSV_FLAG_NONE) {
    if (real_desc(r).DepthOrArraySize != 2) {
        if (say(kSayNotLayered, 4))
            logf(
                "d3d12 multiview: a view of %p: our record says room texture, its desc says one layer: no views of "
                "ours",
                static_cast<void*>(r));
        erase_room(r, 0);
        return;
    }
    AcquireSRWLockExclusive(&viewLock);
    if (!view_heaps(d)) {
        ReleaseSRWLockExclusive(&viewLock);
        return;
    }
    auto& slotOf = depth ? dsvSlotOf : rtvSlotOf;
    uint32_t& used = depth ? dsvUsed : rtvUsed;
    uint32_t slot;
    if (const auto it = slotOf.find(game.ptr); it != slotOf.end()) {
        slot = it->second;
    } else if (used + 2 <= (depth ? kDsvSlots : kRtvSlots)) {
        slot = used;
        used += 2;
        slotOf[game.ptr] = slot;
    } else {
        views.erase(game.ptr);
        ReleaseSRWLockExclusive(&viewLock);
        bump(kViewSlotsFull);
        if (say(kSayView, 4))
            logf(
                "d3d12 multiview: our %s view slots are full (%u): a view left single (%llu so far; the summary counts "
                "them)",
                depth ? "depth" : "render target", depth ? kDsvSlots : kRtvSlots,
                static_cast<unsigned long long>(count(kViewSlotsFull)));
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE both = (depth ? dsvHeap : rtvHeap)->GetCPUDescriptorHandleForHeapStart();
    both.ptr += static_cast<SIZE_T>(slot) * (depth ? dsvStep : rtvStep);
    D3D12_CPU_DESCRIPTOR_HANDLE second = both;
    second.ptr += depth ? dsvStep : rtvStep;
    const FocusStore fs = focus_store(r, room);  // (`second`: the focus views alone, where they are stored)
    Own own;
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC v{};
        v.Format = format;
        v.Flags = dsvFlags;
        if (room.samples > 1) {
            v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
            v.Texture2DMSArray = {0, 2};
        } else {
            v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray = {mip, 0, 2};
        }
        dsvOriginal(d, r, &v, both);
        const D3D12_DEPTH_STENCIL_VIEW_DESC f = focus_dsv(fs.layout, format, fs.samples, mip, dsvFlags);
        dsvOriginal(d, fs.resource, &f, second);
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        v.Format = format;
        if (room.samples > 1) {
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
            v.Texture2DMSArray = {0, 2};
        } else {
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray = {mip, 0, 2, 0};
        }
        rtvOriginal(d, r, &v, both);
        const D3D12_RENDER_TARGET_VIEW_DESC f = focus_rtv(fs.layout, format, fs.samples, mip);
        rtvOriginal(d, fs.resource, &f, second);
    }

    views[game.ptr] = {r,
                       both,
                       second,
                       depth,
                       depth && (dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0,
                       format,
                       mip,
                       depth ? dsvFlags : D3D12_DSV_FLAG_NONE};
    ReleaseSRWLockExclusive(&viewLock);
}
SRWLOCK plainLock = SRWLOCK_INIT;
// The game's OpenXR swap chain images (swapchain_images) and the projection views submitted last (submitted): the
// image the headset gets, the final pass's target traced back from it.
SRWLOCK chainLock = SRWLOCK_INIT;
bool swapchain_image(ID3D12Resource* r) {
    AcquireSRWLockShared(&chainLock);
    const bool found = chainOf.count(r) != 0;
    ReleaseSRWLockShared(&chainLock);
    return found;
}
void forget_plain(SIZE_T start, SIZE_T end) {
    AcquireSRWLockExclusive(&plainLock);
    if (end == start + 1) {
        plainRtvs.erase(start);
        aaTargets.erase(start);
        maskRtvs.erase(start);
        anyRtvs.erase(start);
        widthRtvs.erase(start);
    } else {
        for (auto it = widthRtvs.begin(); it != widthRtvs.end();)
            it = it->first >= start && it->first < end ? widthRtvs.erase(it) : std::next(it);
        for (auto it = anyRtvs.begin(); it != anyRtvs.end();)
            it = it->first >= start && it->first < end ? anyRtvs.erase(it) : std::next(it);
        for (auto it = plainRtvs.begin(); it != plainRtvs.end();)
            it = it->first >= start && it->first < end ? plainRtvs.erase(it) : std::next(it);
        for (auto it = maskRtvs.begin(); it != maskRtvs.end();)
            it = it->first >= start && it->first < end ? maskRtvs.erase(it) : std::next(it);
        for (auto it = aaTargets.begin(); it != aaTargets.end();)
            it = it->first >= start && it->first < end ? aaTargets.erase(it) : std::next(it);
    }
    ReleaseSRWLockExclusive(&plainLock);
}
void forget_view(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    AcquireSRWLockExclusive(&viewLock);
    views.erase(h.ptr);
    ReleaseSRWLockExclusive(&viewLock);
    forget_plain(h.ptr, h.ptr + 1);
}
void forget_views(SIZE_T start, SIZE_T end) {  // [start, end): descriptors written over by a copy
    AcquireSRWLockExclusive(&viewLock);
    for (auto it = views.begin(); it != views.end();)
        it = it->first >= start && it->first < end ? views.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&viewLock);
    forget_plain(start, end);
}

void STDMETHODCALLTYPE rtvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    Room room;
    if (ownCalls) return rtvOriginal(d, r, desc, h);
    if (!room_of(r, &room)) {
        forget_view(h);
        rtvOriginal(d, r, desc, h);
        if (r && aa_auto()) {
            AcquireSRWLockExclusive(&plainLock);
            aaTargets[h.ptr] = r;
            ReleaseSRWLockExclusive(&plainLock);
        }
        if (r && opts.widenQuarterStereo) {
            const D3D12_RESOURCE_DESC rd = r->GetDesc();  // (not a room texture: its own desc)
            const UINT mip = !desc                                                       ? 0
                             : desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D      ? desc->Texture2D.MipSlice
                             : desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY ? desc->Texture2DArray.MipSlice
                                                                                         : 0;
            if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && mip < 16) {
                const uint64_t w = std::max<uint64_t>(1, rd.Width >> mip);
                const uint32_t hgt = std::max<uint32_t>(1, rd.Height >> mip);
                AcquireSRWLockExclusive(&plainLock);
                widthRtvs[h.ptr] = {r, rd.Format, w, hgt, rd.SampleDesc.Count};
                ReleaseSRWLockExclusive(&plainLock);
            }
        }
        if (r && opts.screenMasks &&
            (!desc || (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && desc->Texture2D.MipSlice == 0) ||
             (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY && desc->Texture2DArray.MipSlice == 0 &&
              desc->Texture2DArray.FirstArraySlice == 0 && desc->Texture2DArray.ArraySize == 1))) {
            const D3D12_RESOURCE_DESC rd = r->GetDesc();  // (not a room texture: its own desc)
            const DXGI_FORMAT f = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : rd.Format;
            if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.DepthOrArraySize == 1 &&
                rd.SampleDesc.Count == 1) {
                AcquireSRWLockExclusive(&plainLock);
                maskRtvs[h.ptr] = {r, f, rd.Width, rd.Height, rd.SampleDesc.Count};
                ReleaseSRWLockExclusive(&plainLock);
            }
        }
        if (r && (opts.stages & kStagePost) &&
            (!desc || (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && desc->Texture2D.MipSlice == 0) ||
             (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY && desc->Texture2DArray.MipSlice == 0 &&
              desc->Texture2DArray.FirstArraySlice == 0 && desc->Texture2DArray.ArraySize == 1))) {
            const D3D12_RESOURCE_DESC rd = r->GetDesc();  // (not a room texture: its own desc)
            const DXGI_FORMAT f = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : rd.Format;
            if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.DepthOrArraySize == 1 &&
                rd.SampleDesc.Count == 1) {
                AcquireSRWLockExclusive(&plainLock);
                anyRtvs[h.ptr] = {r, f, rd.Width, rd.Height, rd.SampleDesc.Count};
                ReleaseSRWLockExclusive(&plainLock);
            }
        }
        if (r && (opts.stages & kStagePost) &&
            (!desc || (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && desc->Texture2D.MipSlice == 0) ||
             (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY && desc->Texture2DArray.MipSlice == 0 &&
              desc->Texture2DArray.FirstArraySlice == 0 && desc->Texture2DArray.ArraySize == 1)) &&
            swapchain_image(r)) {
            const D3D12_RESOURCE_DESC rd = r->GetDesc();  // (not a room texture: its own desc)
            const DXGI_FORMAT f = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : rd.Format;
            if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.DepthOrArraySize == 1) {
                AcquireSRWLockExclusive(&plainLock);
                plainRtvs[h.ptr] = {r, f, rd.Width, rd.Height, rd.SampleDesc.Count};
                ReleaseSRWLockExclusive(&plainLock);
            }
        }
        return;
    }
    if (opts.screenMasks || opts.widenQuarterStereo)
        forget_plain(h.ptr, h.ptr + 1);  // (a plain target's handle now a room's)
    D3D12_RENDER_TARGET_VIEW_DESC v{};
    if (desc) {
        v = *desc;
    } else {
        v.Format = room.format;
        v.ViewDimension = room.samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
    }
    rtvOriginal(d, r, &v, h);
    const bool single =
        v.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D || v.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS;
    if (single)
        make_views(d, r, room, false, v.Format,
                   v.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ? v.Texture2D.MipSlice : 0, h);
    else
        forget_view(h);
}
void STDMETHODCALLTYPE dsvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    Room room;
    if (ownCalls) return dsvOriginal(d, r, desc, h);
    if (!room_of(r, &room)) {
        forget_view(h);
        dsvOriginal(d, r, desc, h);
        if (r && aa_auto()) {
            AcquireSRWLockExclusive(&plainLock);
            aaTargets[h.ptr] = r;
            ReleaseSRWLockExclusive(&plainLock);
        }
        return;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC v{};
    if (desc) {
        v = *desc;
    } else {
        v.Format = room.format;
        v.ViewDimension = room.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
    }
    dsvOriginal(d, r, &v, h);
    const bool single =
        v.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D || v.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS;
    if (single)  // (read-only depth views too, with their flags)
        make_views(d, r, room, true, v.Format,
                   v.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ? v.Texture2D.MipSlice : 0, h, v.Flags);
    else
        forget_view(h);
}

// A descriptor copy over a game view's handle: the handle now names another view (ours of the old one goes).
void STDMETHODCALLTYPE copyDescriptorsHook(ID3D12Device* d, UINT nDst, const D3D12_CPU_DESCRIPTOR_HANDLE* dst,
                                           const UINT* dstSizes, UINT nSrc, const D3D12_CPU_DESCRIPTOR_HANDLE* src,
                                           const UINT* srcSizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    HookClock clock(kHookViews);
    copyDescriptorsOriginal(d, nDst, dst, dstSizes, nSrc, src, srcSizes, type);
    if (recording.load(std::memory_order_relaxed) && !ownCalls && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        dst && src) {
        // Walk both range lists in step (D3D12's rule: the same total, ranges of any sizes).
        const UINT step = d->GetDescriptorHandleIncrementSize(type);
        UINT di = 0, si = 0, dOff = 0, sOff = 0;
        while (di < nDst && si < nSrc) {
            const UINT dLeft = (dstSizes ? dstSizes[di] : 1) - dOff, sLeft = (srcSizes ? srcSizes[si] : 1) - sOff;
            const UINT n = std::min(dLeft, sLeft);
            census_copy(dst[di].ptr + static_cast<SIZE_T>(dOff) * step, src[si].ptr + static_cast<SIZE_T>(sOff) * step,
                        n, step);
            dOff += n;
            sOff += n;
            if (dOff == (dstSizes ? dstSizes[di] : 1)) ++di, dOff = 0;
            if (sOff == (srcSizes ? srcSizes[si] : 1)) ++si, sOff = 0;
        }
    }
    if (ownCalls || (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) || !dst) return;
    const UINT step = d->GetDescriptorHandleIncrementSize(type);
    for (UINT i = 0; i < nDst; ++i)
        forget_views(dst[i].ptr, dst[i].ptr + static_cast<SIZE_T>(dstSizes ? dstSizes[i] : 1) * step);
}
void STDMETHODCALLTYPE copySimpleHook(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                      D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    HookClock clock(kHookViews);
    copySimpleOriginal(d, n, dst, src, type);
    if (recording.load(std::memory_order_relaxed) && !ownCalls && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        census_copy(dst.ptr, src.ptr, n, d->GetDescriptorHandleIncrementSize(type));
    if (ownCalls || (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV)) return;
    forget_views(dst.ptr, dst.ptr + static_cast<SIZE_T>(n) * d->GetDescriptorHandleIncrementSize(type));
}

}  // namespace impl

void hold_records_lock_for_tests(void* held) {
    AcquireSRWLockExclusive(&impl::liveLock);
    if (held) SetEvent(static_cast<HANDLE>(held));
    for (;;) Sleep(INFINITE);
}

}  // namespace simqvfr::mv12
