// The hooks' own time on the game's threads, the original entries of every hook, and object lifetimes (the sentinel).
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/msaa_vectors.h"
#include "engine/multiview/core.h"
#include "engine/multiview/sky_eye.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- our hooks' own time on the game's threads, until the first frame (the launch: the game makes its pipelines) ----
HookStats hookStats[kHookKinds];
std::atomic<bool> timingAlways{false};
thread_local uint32_t timedKinds = 0;  // the kinds this thread was counted in (threads per kind)

bool ensure_constants(ID3D12Device* d) {
    if (constantsVa.load(std::memory_order_acquire)) return true;
    AcquireSRWLockExclusive(&constantsLock);
    if (!constants && d) {
        Own own;
        const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC cd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     kFrames * kViewsPerFrame * kCbvBytes,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_NONE};
        uint8_t* mapped = nullptr;
        ComPtr<ID3D12Resource> made;
        HRESULT hr = d->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&made));
        if (SUCCEEDED(hr)) hr = made->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        if (SUCCEEDED(hr)) {
            std::memset(
                mapped, 0,
                kFrames * kViewsPerFrame * kCbvBytes);  // every slot flag 0, no remap: the twin draws as the game
            constants = made;
            constantsMapped = mapped;
            constantsVa.store(made->GetGPUVirtualAddress(), std::memory_order_release);
        } else {
            logf("d3d12 multiview: our constants buffer refused (0x%08lx): twins never bound",
                 static_cast<unsigned long>(hr));
        }
    }
    ReleaseSRWLockExclusive(&constantsLock);
    return constantsVa.load(std::memory_order_acquire) != 0;
}

// ---- the original entries ----

CommittedFn committedOriginal;
Committed1Fn committed1Original;
Committed2Fn committed2Original;
Committed3Fn committed3Original;
PlacedFn placedOriginal;
RootFn rootOriginal;
GfxPsoFn gfxPsoOriginal;
ComputePsoFn computePsoOriginal;
StreamPsoFn streamPsoOriginal;
LibGfxFn libGfxOriginal;
LibComputeFn libComputeOriginal;
LibStreamFn libStreamOriginal;
RtvFn rtvOriginal;
DsvFn dsvOriginal;
SrvFn srvOriginal;
UavFn uavOriginal;
CopyDescriptorsFn copyDescriptorsOriginal;
CopySimpleFn copySimpleOriginal;
CreateListFn createListOriginal;
CreateList1Fn createList1Original;
ResetFn resetOriginal;
CloseFn closeOriginal;
PsoFn psoOriginal;
RootSigFn rootSigOriginal;
ViewportsFn viewportsOriginal;
ScissorsFn scissorsOriginal;
OmFn omOriginal;
ClearRtvFn clearRtvOriginal;
ClearDsvFn clearDsvOriginal;
DrawFn drawOriginal;
DrawIndexedFn drawIndexedOriginal;
IndirectFn indirectOriginal;
CopyResourceFn copyResourceOriginal;
DispatchFn dispatchOriginal;
RootSigFn computeRootSigOriginal;
TableFn gfxTableOriginal, computeTableOriginal;
CopyRegionFn copyRegionOriginal;
HeapFn heapOriginal;
BarrierFn barrierOriginal;
EnhancedBarrierFn enhancedBarrierOriginal;
RenderPassFn renderPassOriginal;

// ---- object lifetimes: a sentinel in the object's private data, released with it ----

// {6c1f0f6e-3b9a-4f1e-9c62-0d4b7a8e2f51}
constexpr GUID kSentinelGuid = {0x6c1f0f6e, 0x3b9a, 0x4f1e, {0x9c, 0x62, 0x0d, 0x4b, 0x7a, 0x8e, 0x2f, 0x51}};

class Sentinel final : public IUnknown {
  public:
    Sentinel(int kind, void* key, uint64_t generation) : kind_(kind), key_(key), generation_(generation) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = refs_.fetch_sub(1) - 1;
        if (!left) {
            dropped(kind_, key_, generation_);
            delete this;
        }
        return left;
    }

  private:
    std::atomic<ULONG> refs_{1};
    int kind_;
    void* key_;
    uint64_t generation_;
};
// {c27f9b14-6a0d-4d3e-8b51-e4a2f7c91d36}: a buffer live eyes keep the GPU range of (forgotten with it)
constexpr GUID kLiveBufGuid = {0xc27f9b14, 0x6a0d, 0x4d3e, {0x8b, 0x51, 0xe4, 0xa2, 0xf7, 0xc9, 0x1d, 0x36}};
// {8d4e2a71-5c3b-4e9f-a1d6-3f7b9c0e2d84}: a pipeline live eyes noted (its record dropped with it)
constexpr GUID kLivePipeGuid = {0x8d4e2a71, 0x5c3b, 0x4e9f, {0xa1, 0xd6, 0x3f, 0x7b, 0x9c, 0x0e, 0x2d, 0x84}};
// {5e0a7c3d-41b2-4f86-8d19-c7a2e6f03b44}: a full-screen pipeline whose pixel shader the focus textures' guard keeps
constexpr GUID kCompPsGuid = {0x5e0a7c3d, 0x41b2, 0x4f86, {0x8d, 0x19, 0xc7, 0xa2, 0xe6, 0xf0, 0x3b, 0x44}};

// {2b8f4c1a-7d3e-4a59-b6e0-9f1c2d3e4a5b}: a resource's liveness (F1b's remade views), beside a room texture's own
constexpr GUID kLiveGuid = {0x2b8f4c1a, 0x7d3e, 0x4a59, {0xb6, 0xe0, 0x9f, 0x1c, 0x2d, 0x3e, 0x4a, 0x5b}};
constexpr GUID kFogGuid = {0xe4400552, 0x06b4, 0x412f, {0xbd, 0x06, 0x61, 0x58, 0x89, 0xf9, 0x13, 0x62}};
bool attach_sentinel(ID3D12Object* object, int kind, uint64_t generation) {
    auto* s = new Sentinel(kind, object, generation);
    // (it holds the sentinel from here)
    const bool ok = SUCCEEDED(object->SetPrivateDataInterface(kind == kKindFogList    ? kFogGuid
                                                              : kind == kKindLive     ? kLiveGuid
                                                              : kind == kKindCompPs   ? kCompPsGuid
                                                              : kind == kKindLivePipe ? kLivePipeGuid
                                                              : kind == kKindLiveBuf  ? kLiveBufGuid
                                                                                      : kSentinelGuid,
                                                              s));
    s->Release();
    return ok;
}

void erase_twin(ID3D12PipelineState* pso, uint64_t generation /* 0: any */) {
    std::shared_ptr<Twin> gone;
    AcquireSRWLockExclusive(&twinLock);
    if (const auto it = twins.find(pso);
        it != twins.end() && (!generation || (it->second && it->second->generation == generation))) {
        gone = std::move(it->second);
        twins.erase(it);
    }
    ReleaseSRWLockExclusive(&twinLock);
    if (gone) {
        if (ID3D12PipelineState* t = gone->pso.exchange(nullptr)) {
            t->Release();  // (the game released its own: the lists that used both are done with them)
            bump(kTwinsDropped);
        }
        if (ID3D12PipelineState* t = gone->flagPso.exchange(nullptr)) t->Release();
    }
}
void erase_room(ID3D12Resource* r, uint64_t generation /* 0: any */) {
    bool erased = false;
    AcquireSRWLockExclusive(&roomLock);
    if (const auto it = rooms.find(r); it != rooms.end() && (!generation || it->second.generation == generation)) {
        roomBytes.fetch_sub(it->second.bytes);
        roomSliceBytes.fetch_sub(it->second.slice);
        roomsLive.fetch_sub(1);
        rooms.erase(it);
        erased = true;
    }
    ReleaseSRWLockExclusive(&roomLock);
    if (!erased) return;
    AcquireSRWLockExclusive(&viewLock);
    for (auto it = views.begin(); it != views.end();) it = it->second.resource == r ? views.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&viewLock);
    forget_closed(r);
    if (mvv_on()) mvv_room_released(r);  // ([experiment] framegen_msaa_vectors)
    forget_freshness(r);
    forget_stereo_write(r);
    forget_flags_room(r);
    forget_records(r, "released (a room texture)");
    bump(kRoomsDropped);
}
// While the process ends (log.h module_ending: from the first module's detach in ExitProcess, or our DllMain's) a
// sentinel can still fire: another module's teardown, or a global's destructor letting go of a game texture's last
// reference (maskProduced). Other threads may have been killed holding the locks of the tables it would clear, and the
// tables may be destroyed: nothing touched, nothing locked; once a kind, a line says so. Every sentinel comes through
// here, so forget_records and the other records need no check of their own. (recon: ace/multiview-exit-crash)
constexpr const char* kKindNames[] = {"pipeline",      "room texture",     "descriptor heap",
                                      "resource",      "per-eye pipeline", "compose pipeline",
                                      "live pipeline", "live buffer",      "volume recording"};
static_assert(std::size(kKindNames) == kKindFogList + 1, "a name per sentinel kind");
static_assert(std::size(kKindNames) <= 32, "a bit per sentinel kind");
std::atomic<uint32_t> exitIgnoredSaid{0};  // a bit per kind
bool exit_ignored(int kind, const void* key) {
    if (!module_ending()) return false;
    if (kind < 0 || kind >= static_cast<int>(std::size(kKindNames))) return true;  // (no such kind: left alone, unsaid)
    const uint32_t bit = 1u << kind;
    if (!(exitIgnoredSaid.fetch_or(bit) & bit)) {
        char text[256];
        std::snprintf(text, sizeof(text),
                      "d3d12 multiview: at exit: a %s (%p) released after the process began to end: ignored, as every "
                      "later one of its kind (our records of it may be destroyed already)",
                      kKindNames[kind], key);
        log_at_exit(text);
    }
    return true;
}
void dropped(int kind, void* key, uint64_t generation) {
    if (exit_ignored(kind, key)) return;
    if (kind == kKindFogList)
        fog_disposed(generation);
    else if (kind == kKindPipeline)
        erase_twin(static_cast<ID3D12PipelineState*>(key), generation);
    else if (kind == kKindRoom)
        erase_room(static_cast<ID3D12Resource*>(key), generation);
    else if (kind == kKindHeap)
        forget_heap(static_cast<ID3D12DescriptorHeap*>(key), generation);
    else if (kind == kKindPerEye)
        erase_per_eye(static_cast<ID3D12PipelineState*>(key), generation);
    else if (kind == kKindCompPs)
        comp_ps_forget(key);
    else if (kind == kKindLivePipe)
        live_pipe_forget(key, generation);
    else if (kind == kKindLiveBuf)
        live_buffer_forget(key, generation);
    else
        forget_live(static_cast<ID3D12Resource*>(key));
}

}  // namespace impl

void drop_for_tests(ID3D12Resource* r) {
    impl::dropped(impl::kKindLive, r, 0);
}
void set_exit_unreleased_for_tests(bool on) {
    exitUnreleased.store(on);
}

}  // namespace simqvfr::mv12
