// The D3D12 multi-view service (d3d12_multiview.h).
#include "engine/d3d12_multiview.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <intrin.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "engine/code_patch.h"
#include "engine/dxil_rewrite.h"
#include "engine/object_vtable.h"
#include "engine/texture_widen.h"
#include "log.h"

using Microsoft::WRL::ComPtr;

extern "C" {
size_t simqvfr_slot_CreateCommittedResource(void);
size_t simqvfr_slot_CreateCommittedResource1(void);
size_t simqvfr_slot_CreateCommittedResource2(void);
size_t simqvfr_slot_CreateCommittedResource3(void);
size_t simqvfr_slot_CreatePlacedResource(void);
size_t simqvfr_slot_CreateRootSignature(void);
size_t simqvfr_slot_CreateGraphicsPipelineState(void);
size_t simqvfr_slot_CreatePipelineState(void);
size_t simqvfr_slot_LoadGraphicsPipeline(void);
size_t simqvfr_slot_LoadPipeline(void);
size_t simqvfr_slot_CreateRenderTargetView(void);
size_t simqvfr_slot_CreateDepthStencilView(void);
size_t simqvfr_slot_CreateShaderResourceView(void);
size_t simqvfr_slot_CreateUnorderedAccessView(void);
size_t simqvfr_slot_Reset(void);
size_t simqvfr_slot_SetPipelineState(void);
size_t simqvfr_slot_SetGraphicsRootSignature(void);
size_t simqvfr_slot_RSSetViewports(void);
size_t simqvfr_slot_RSSetScissorRects(void);
size_t simqvfr_slot_OMSetRenderTargets(void);
size_t simqvfr_slot_ClearRenderTargetView(void);
size_t simqvfr_slot_ClearDepthStencilView(void);
size_t simqvfr_slot_DrawInstanced(void);
size_t simqvfr_slot_DrawIndexedInstanced(void);
size_t simqvfr_slot_ExecuteIndirect(void);
size_t simqvfr_slot_CopyResource(void);
size_t simqvfr_slot_ResourceBarrier(void);
size_t simqvfr_slot_ResourceGetDesc(void);
size_t simqvfr_slot_ResourceGetDesc1(void);
size_t simqvfr_slot_ResourceSlots(void);
}

namespace simqvfr::mv12 {
namespace {

using List = ID3D12GraphicsCommandList;

// ---- state ----

Options opts;
std::atomic<bool> hooked{false};
std::atomic<uint64_t> counts[kCounts] = {};
void bump(Count c, uint64_t n = 1) {
    counts[c].fetch_add(n, std::memory_order_relaxed);
}

thread_local int ownCalls = 0;  // our own creations on this thread: passed through as asked
struct Own {
    Own() { ++ownCalls; }
    ~Own() { --ownCalls; }
};

struct Room {
    DXGI_FORMAT format;
    uint32_t mips, samples;
};
SRWLOCK roomLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, Room> rooms;  // (no reference held; an address made again is erased at creation)

bool room_of(ID3D12Resource* r, Room* out = nullptr) {
    if (!r) return false;
    AcquireSRWLockShared(&roomLock);
    const auto it = rooms.find(r);
    const bool found = it != rooms.end();
    if (found && out) *out = it->second;
    ReleaseSRWLockShared(&roomLock);
    return found;
}

SRWLOCK rootLock = SRWLOCK_INIT;
std::unordered_map<ID3D12RootSignature*, uint32_t> roots;  // our parameter's index

struct Twin {
    std::atomic<ID3D12PipelineState*> pso{nullptr};  // ours (one reference)
    uint64_t generation = 0;
    bool stereo = true;
};
SRWLOCK twinLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, std::shared_ptr<Twin>> twins;
std::atomic<uint64_t> twinGeneration{0};

// Our views of a room texture, by the game's view's CPU handle: both slices (bound in its place) and slice 1 (cleared).
struct View {
    ID3D12Resource* resource = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE both{}, second{};
    bool depth = false;
};
SRWLOCK viewLock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, View> views;
ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
UINT rtvStep = 0, dsvStep = 0;
uint32_t rtvUsed = 0, dsvUsed = 0;
constexpr uint32_t kRtvSlots = 4096, kDsvSlots = 1024;
std::unordered_map<SIZE_T, uint32_t> rtvSlotOf, dsvSlotOf;  // the game's handle -> our first slot (2 a view)

// ---- the per-frame constants: an upload ring, two views a frame (the eye pass, flag 0; the focus pass, flag 1) ----

constexpr uint32_t kFrames = 8;
ComPtr<ID3D12Resource> constants;
uint8_t* constantsMapped = nullptr;
std::atomic<uint32_t> frameSlot{0};
std::atomic<bool> geometryKnown{false};
SRWLOCK geometryLock = SRWLOCK_INIT;
Geometry geometry;  // under geometryLock

D3D12_GPU_VIRTUAL_ADDRESS cbv(bool focus) {
    return constants ? constants->GetGPUVirtualAddress() +
                           (frameSlot.load(std::memory_order_acquire) * 2 + (focus ? 1 : 0)) * kCbvBytes
                     : 0;
}

// ---- the original entries ----

using CommittedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                const D3D12_CLEAR_VALUE*, REFIID, void**);
using Committed1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID,
                                                 void**);
using Committed2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID,
                                                 void**);
using Committed3Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32,
                                                 const DXGI_FORMAT*, REFIID, void**);
using PlacedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
                                             D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using RootFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using GfxPsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using StreamPsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID,
                                                void**);
using LibGfxFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*,
                                             REFIID, void**);
using LibStreamFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary1*, LPCWSTR,
                                                const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using RtvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using DsvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using SrvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using UavFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*,
                                       const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(List*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using PsoFn = void(STDMETHODCALLTYPE*)(List*, ID3D12PipelineState*);
using RootSigFn = void(STDMETHODCALLTYPE*)(List*, ID3D12RootSignature*);
using ViewportsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_VIEWPORT*);
using ScissorsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RECT*);
using OmFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE*);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT,
                                            const D3D12_RECT*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT,
                                            const D3D12_RECT*);
using DrawFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, UINT);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, INT, UINT);
using IndirectFn = void(STDMETHODCALLTYPE*)(List*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64,
                                            ID3D12Resource*, UINT64);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, ID3D12Resource*);
using BarrierFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RESOURCE_BARRIER*);
using GetDescFn = D3D12_RESOURCE_DESC*(STDMETHODCALLTYPE*)(ID3D12Resource*, D3D12_RESOURCE_DESC*);
using GetDesc1Fn = D3D12_RESOURCE_DESC1*(STDMETHODCALLTYPE*)(ID3D12Resource2*, D3D12_RESOURCE_DESC1*);

CommittedFn committedOriginal;
Committed1Fn committed1Original;
Committed2Fn committed2Original;
Committed3Fn committed3Original;
PlacedFn placedOriginal;
RootFn rootOriginal;
GfxPsoFn gfxPsoOriginal;
StreamPsoFn streamPsoOriginal;
LibGfxFn libGfxOriginal;
LibStreamFn libStreamOriginal;
RtvFn rtvOriginal;
DsvFn dsvOriginal;
SrvFn srvOriginal;
UavFn uavOriginal;
ResetFn resetOriginal;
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
BarrierFn barrierOriginal;
GetDescFn getDescOriginal;
GetDesc1Fn getDesc1Original;

// ---- logging: the first lines of each kind, then counts ----

std::atomic<int> said[32] = {};
bool say(int kind, int most = 16) {
    return said[kind].fetch_add(1, std::memory_order_relaxed) < most;
}
enum Said {
    kSayRoom,
    kSayRoomFail,
    kSayPlaced,
    kSayRoot,
    kSayRootRefused,
    kSayTwin,
    kSayTwinRefused,
    kSayDoubled,
    kSayNoTwin,
    kSayMixed,
    kSayCopy,
    kSayPerEye,
    kSayDebug,
    kSayGetDesc,
    kSayView,
    kSayIndirect
};

// ---- GetDesc on a room texture: one slice, as the game asked ----

ObjectVtable descVtables[4];
SRWLOCK descLock = SRWLOCK_INIT;

// The D3D12 runtime reads a resource's desc through its vtable too (WARP, 2026-12-15: a one-layer answer to it made
// our slice-1 views invalid and removed the device): its own modules get the real desc, every other caller (the game,
// NGX) one layer. Each other module is logged once.
SRWLOCK callerLock = SRWLOCK_INIT;
std::unordered_map<HMODULE, bool> callerIsRuntime;  // under callerLock
bool runtime_caller(void* ret) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(ret), &m))
        return false;
    AcquireSRWLockShared(&callerLock);
    const auto it = callerIsRuntime.find(m);
    const int known = it == callerIsRuntime.end() ? -1 : it->second ? 1 : 0;
    ReleaseSRWLockShared(&callerLock);
    if (known >= 0) return known == 1;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    const bool runtime = _wcsicmp(name, L"d3d12.dll") == 0 || _wcsicmp(name, L"D3D12Core.dll") == 0 ||
                         _wcsicmp(name, L"d3d12SDKLayers.dll") == 0 || _wcsicmp(name, L"dxgi.dll") == 0;
    AcquireSRWLockExclusive(&callerLock);
    callerIsRuntime[m] = runtime;
    ReleaseSRWLockExclusive(&callerLock);
    logf("d3d12 multiview: GetDesc of a room texture asked by %ls: %s", name,
         runtime ? "the runtime's own: its real two layers" : "answered one layer, as the game made it");
    return runtime;
}

D3D12_RESOURCE_DESC* STDMETHODCALLTYPE getDescHook(ID3D12Resource* self, D3D12_RESOURCE_DESC* out) {
    D3D12_RESOURCE_DESC* r = getDescOriginal(self, out);
    if (r && room_of(self) && !runtime_caller(_ReturnAddress())) r->DepthOrArraySize = 1;
    return r;
}
D3D12_RESOURCE_DESC1* STDMETHODCALLTYPE getDesc1Hook(ID3D12Resource2* self, D3D12_RESOURCE_DESC1* out) {
    D3D12_RESOURCE_DESC1* r = getDesc1Original(self, out);
    if (r && room_of(static_cast<ID3D12Resource*>(self)) && !runtime_caller(_ReturnAddress())) r->DepthOrArraySize = 1;
    return r;
}

void report_one_slice(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&descLock);
    bool done = false;
    for (ObjectVtable& v : descVtables)
        if (v.own() && v.adopt(r)) {
            done = true;
            break;
        }
    if (!done) {
        for (ObjectVtable& v : descVtables) {
            if (v.own()) continue;
            ComPtr<ID3D12Resource2> r2;
            const bool two = SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&r2))) && r2.Get() == static_cast<void*>(r);
            void* d0 = nullptr;
            void* d1 = nullptr;
            done = two ? v.install(r, simqvfr_slot_ResourceSlots(),
                                   {{simqvfr_slot_ResourceGetDesc(), reinterpret_cast<void*>(&getDescHook), &d0},
                                    {simqvfr_slot_ResourceGetDesc1(), reinterpret_cast<void*>(&getDesc1Hook), &d1}})
                       : v.install(r, simqvfr_slot_ResourceGetDesc() + 1,
                                   {{simqvfr_slot_ResourceGetDesc(), reinterpret_cast<void*>(&getDescHook), &d0}});
            if (done) {
                if (!getDescOriginal) getDescOriginal = reinterpret_cast<GetDescFn>(d0);
                if (d1 && !getDesc1Original) getDesc1Original = reinterpret_cast<GetDesc1Fn>(d1);
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&descLock);
    if (!done && say(kSayGetDesc, 4))
        logf(
            "d3d12 multiview: room texture %p: its GetDesc not narrowed to one slice (a fifth resource class, or its "
            "vtable "
            "unreadable): it answers 2 layers",
            static_cast<void*>(r));
}

// ---- the room: creations ----

// One eye of the atlas: the size the mod gave, else the size the core last offered the game.
void eye_size(uint32_t& w, uint32_t& h) {
    w = opts.eyeW;
    h = opts.eyeH;
    if (!w || !h) widen::offered(w, h);
}

template <typename Desc>
bool room_wanted(const Desc* desc) {
    if (!hooked.load(std::memory_order_relaxed) || ownCalls || !desc) return false;
    uint32_t w, h;
    eye_size(w, h);
    return w && room_verdict(*reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), 2 * w, h) == RoomVerdict::kRoom;
}

void forget_address(void* out) {  // a resource made at an address a room texture had
    if (!out) return;
    AcquireSRWLockExclusive(&roomLock);
    rooms.erase(static_cast<ID3D12Resource*>(out));
    ReleaseSRWLockExclusive(&roomLock);
}

void note_room(void* object, const D3D12_RESOURCE_DESC& d, const char* how) {
    auto* r = static_cast<ID3D12Resource*>(object);
    AcquireSRWLockExclusive(&roomLock);
    rooms[r] = {d.Format, d.MipLevels ? d.MipLevels : 1u, d.SampleDesc.Count};
    ReleaseSRWLockExclusive(&roomLock);
    report_one_slice(r);
    bump(kRoomTextures);
    if (say(kSayRoom, 32))
        logf(
            "d3d12 multiview: room texture %p (%s) %llux%u fmt %d samples %u: made with a second array slice for the "
            "focus "
            "views",
            object, how, static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
            d.SampleDesc.Count);
}

template <typename Desc, typename Make>
HRESULT make_resource(const Desc* desc, void** out, const char* how, Make make) {
    if (!room_wanted(desc)) {
        const HRESULT hr = make(desc);
        if (SUCCEEDED(hr) && out) forget_address(*out);
        return hr;
    }
    Desc wide = *desc;
    wide.DepthOrArraySize = 2;
    HRESULT hr = make(&wide);
    if (SUCCEEDED(hr) && out && *out) {
        note_room(*out, *reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), how);
        return hr;
    }
    if (say(kSayRoomFail, 8))
        logf(
            "d3d12 multiview: a room texture %llux%u fmt %d refused by D3D12 (0x%08lx): made as asked, its passes get "
            "no focus views",
            static_cast<unsigned long long>(desc->Width), desc->Height, static_cast<int>(desc->Format),
            static_cast<unsigned long>(hr));
    hr = make(desc);
    if (SUCCEEDED(hr) && out) forget_address(*out);
    return hr;
}

HRESULT STDMETHODCALLTYPE committedHook(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                        const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                        const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    return make_resource(desc, out, "committed", [&](const D3D12_RESOURCE_DESC* x) {
        return committedOriginal(d, hp, hf, x, s, cv, riid, out);
    });
}
HRESULT STDMETHODCALLTYPE committed1Hook(ID3D12Device4* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out) {
    return make_resource(desc, out, "committed1", [&](const D3D12_RESOURCE_DESC* x) {
        return committed1Original(d, hp, hf, x, s, cv, ps, riid, out);
    });
}
HRESULT STDMETHODCALLTYPE committed2Hook(ID3D12Device8* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out) {
    return make_resource(desc, out, "committed2", [&](const D3D12_RESOURCE_DESC1* x) {
        return committed2Original(d, hp, hf, x, s, cv, ps, riid, out);
    });
}
HRESULT STDMETHODCALLTYPE committed3Hook(ID3D12Device10* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nf,
                                         const DXGI_FORMAT* formats, REFIID riid, void** out) {
    return make_resource(desc, out, "committed3", [&](const D3D12_RESOURCE_DESC1* x) {
        return committed3Original(d, hp, hf, x, layout, cv, ps, nf, formats, riid, out);
    });
}
HRESULT STDMETHODCALLTYPE placedHook(ID3D12Device* d, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
                                     D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    const HRESULT hr = placedOriginal(d, heap, offset, desc, s, cv, riid, out);
    if (SUCCEEDED(hr) && out) forget_address(*out);
    if (SUCCEEDED(hr) && room_wanted(desc) && say(kSayPlaced, 8))  // (the census found none: committed only)
        logf(
            "d3d12 multiview: an eye-atlas texture placed in a heap (%llux%u fmt %d): left as made (no room), its "
            "passes "
            "get no focus views",
            static_cast<unsigned long long>(desc->Width), desc->Height, static_cast<int>(desc->Format));
    return hr;
}

// Views of a room texture that name no slice (null desc): one of slice 0, as the game's shaders declare (a Texture2D);
// D3D12's default view of a 2-layer texture would be an array of both.
D3D12_SHADER_RESOURCE_VIEW_DESC slice0_srv(const Room& r) {
    D3D12_SHADER_RESOURCE_VIEW_DESC s{};
    s.Format = r.format;
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (r.samples > 1) {
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    } else {
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Texture2D.MipLevels = r.mips;
    }
    return s;
}
void STDMETHODCALLTYPE srvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    Room room;
    if (!desc && room_of(r, &room)) {
        const D3D12_SHADER_RESOURCE_VIEW_DESC s = slice0_srv(room);
        return srvOriginal(d, r, &s, h);
    }
    srvOriginal(d, r, desc, h);
}
void STDMETHODCALLTYPE uavHook(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* counter,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    Room room;
    if (!desc && room_of(r, &room)) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = room.format;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        return uavOriginal(d, r, counter, &u, h);
    }
    uavOriginal(d, r, counter, desc, h);
}

// The game's render target / depth view of a room texture: ours of both slices and of slice 1, made beside it.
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

void make_views(ID3D12Device* d, ID3D12Resource* r, const Room& room, bool depth, DXGI_FORMAT format, UINT mip,
                D3D12_CPU_DESCRIPTOR_HANDLE game, D3D12_DSV_FLAGS dsvFlags = D3D12_DSV_FLAG_NONE) {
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
        ReleaseSRWLockExclusive(&viewLock);
        if (say(kSayView, 4))
            log_line("d3d12 multiview: our render target / depth view slots are full: a view left single");
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE both = (depth ? dsvHeap : rtvHeap)->GetCPUDescriptorHandleForHeapStart();
    both.ptr += static_cast<SIZE_T>(slot) * (depth ? dsvStep : rtvStep);
    D3D12_CPU_DESCRIPTOR_HANDLE second = both;
    second.ptr += depth ? dsvStep : rtvStep;
    Own own;
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC v{};
        v.Format = format;
        v.Flags = dsvFlags;
        if (room.samples > 1) {
            v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
            v.Texture2DMSArray = {0, 2};
            dsvOriginal(d, r, &v, both);
            v.Texture2DMSArray = {1, 1};
        } else {
            v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray = {mip, 0, 2};
            dsvOriginal(d, r, &v, both);
            v.Texture2DArray = {mip, 1, 1};
        }
        dsvOriginal(d, r, &v, second);
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        v.Format = format;
        if (room.samples > 1) {
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
            v.Texture2DMSArray = {0, 2};
            rtvOriginal(d, r, &v, both);
            v.Texture2DMSArray = {1, 1};
        } else {
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray = {mip, 0, 2, 0};
            rtvOriginal(d, r, &v, both);
            v.Texture2DArray = {mip, 1, 1, 0};
        }
        rtvOriginal(d, r, &v, second);
    }
    views[game.ptr] = {r, both, second, depth};
    ReleaseSRWLockExclusive(&viewLock);
}
void forget_view(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    AcquireSRWLockExclusive(&viewLock);
    views.erase(h.ptr);
    ReleaseSRWLockExclusive(&viewLock);
}
bool view_of(D3D12_CPU_DESCRIPTOR_HANDLE h, View& out) {
    AcquireSRWLockShared(&viewLock);
    const auto it = views.find(h.ptr);
    const bool found = it != views.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&viewLock);
    return found;
}

void STDMETHODCALLTYPE rtvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    Room room;
    if (ownCalls || !room_of(r, &room)) {
        if (!ownCalls) forget_view(h);
        return rtvOriginal(d, r, desc, h);
    }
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
    Room room;
    if (ownCalls || !room_of(r, &room)) {
        if (!ownCalls) forget_view(h);
        return dsvOriginal(d, r, desc, h);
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
    if (single)  // (read-only depth views too: a stereo pass may test against slice 1 without writing it)
        make_views(d, r, room, true, v.Format,
                   v.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ? v.Texture2D.MipSlice : 0, h, v.Flags);
    else
        forget_view(h);
}

// ---- root signatures ----

HRESULT STDMETHODCALLTYPE rootHook(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out) {
    if (ownCalls || !hooked.load(std::memory_order_relaxed)) return rootOriginal(d, node, blob, size, riid, out);
    std::vector<uint8_t> appended;
    uint32_t index = 0;
    std::string why;
    if (!append_root_cbv(blob, size, opts.reg, opts.space, appended, index, why)) {
        bump(kRootsRefused);
        if (say(kSayRootRefused, 16))
            logf("d3d12 multiview: a root signature left as made (%s): its pipelines get no twin", why.c_str());
        return rootOriginal(d, node, blob, size, riid, out);
    }
    HRESULT hr = rootOriginal(d, node, appended.data(), appended.size(), riid, out);
    if (FAILED(hr)) {
        bump(kRootsRefused);
        if (say(kSayRootRefused, 16))
            logf("d3d12 multiview: a root signature with our parameter refused by D3D12 (0x%08lx): made as asked",
                 static_cast<unsigned long>(hr));
        return rootOriginal(d, node, blob, size, riid, out);
    }
    if (out && *out) {
        AcquireSRWLockExclusive(&rootLock);
        roots[static_cast<ID3D12RootSignature*>(*out)] = index;
        ReleaseSRWLockExclusive(&rootLock);
    }
    bump(kRootsAppended);
    if (say(kSayRoot, 4))
        logf("d3d12 multiview: root signature %p: our constants appended as parameter %u (b%u space%u)",
             out ? *out : nullptr, index, opts.reg, opts.space);
    return hr;
}
bool root_index(ID3D12RootSignature* r, uint32_t& index) {
    if (!r) return false;
    AcquireSRWLockShared(&rootLock);
    const auto it = roots.find(r);
    const bool found = it != roots.end();
    if (found) index = it->second;
    ReleaseSRWLockShared(&rootLock);
    return found;
}

// ---- twins: made on our worker ----

struct Job {
    ID3D12PipelineState* game = nullptr;  // (identity only)
    std::shared_ptr<Twin> twin;
    uint64_t generation = 0;
    StreamCopy stream;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12Device2> device;
    std::vector<uint8_t> vs, ps;  // the game's containers (copied)
};
std::mutex jobMutex;
std::condition_variable jobWake;
std::deque<Job> jobs;
std::thread worker;
std::atomic<bool> workerOn{false};

std::wstring cache_dir() {
    return log_directory() + L"\\dxil-cache";
}

void make_twin(Job& job) {
    const D3D12_SHADER_BYTECODE vs{job.vs.data(), job.vs.size()}, ps{job.ps.data(), job.ps.size()};
    const TwinShaders s = twin_shaders(vs, ps, opts.space, opts.reg, cache_dir());
    if (!s.why.empty()) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: %s", static_cast<void*>(job.game), s.why.c_str());
        return;
    }
    set_stream_shader(job.stream, job.stream.vsAt, s.vs);
    set_stream_shader(job.stream, job.stream.psAt, s.ps.empty() ? job.ps : s.ps);  // (the game's desc memory is gone)
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{job.stream.bytes.size(), job.stream.bytes.data()};
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr;
    {
        Own own;
        hr = streamPsoOriginal(job.device.Get(), &desc, IID_PPV_ARGS(&pso));
    }
    if (FAILED(hr) || !pso) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: its twin refused by D3D12 (0x%08lx)", static_cast<void*>(job.game),
                 static_cast<unsigned long>(hr));
        return;
    }
    if (job.twin->generation != job.generation) {  // the game made another pipeline at that address meanwhile
        pso->Release();
        return;
    }
    job.twin->pso.store(pso, std::memory_order_release);
    bump(kTwinsMade);
    if (s.fromCache) bump(kTwinsFromCache);
    if (say(kSayTwin, 24))
        logf("d3d12 multiview: pipeline %p: twin %p ready (%s; pixel shader %s)", static_cast<void*>(job.game),
             static_cast<void*>(pso), s.fromCache ? "from the disk cache" : "rewritten",
             s.ps.empty() ? "the game's" : "rewritten");
}

void worker_loop() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(jobMutex);
            jobWake.wait(lock, [] { return !jobs.empty(); });
            job = std::move(jobs.front());
            jobs.pop_front();
        }
        make_twin(job);
    }
}

std::vector<uint8_t> copy_shader(const D3D12_SHADER_BYTECODE& b) {
    if (!b.pShaderBytecode || !b.BytecodeLength) return {};
    const auto* p = static_cast<const uint8_t*>(b.pShaderBytecode);
    return std::vector<uint8_t>(p, p + b.BytecodeLength);
}

// A pipeline the game made or loaded: if its vertex shader is a stereo one, a twin job (the stream copied now: the
// game's desc is only valid during its call).
void note_pipeline(ID3D12Device* device, void* object, const void* stream, size_t size) {
    if (!object || !hooked.load(std::memory_order_relaxed) || ownCalls) return;
    auto* pso = static_cast<ID3D12PipelineState*>(object);
    auto twin = std::make_shared<Twin>();
    twin->generation = twinGeneration.fetch_add(1) + 1;
    {
        AcquireSRWLockExclusive(&twinLock);
        auto& slot = twins[pso];
        if (slot) {
            if (ID3D12PipelineState* old = slot->pso.exchange(nullptr)) old->Release();  // (made again at this address)
        }
        slot = nullptr;
        ReleaseSRWLockExclusive(&twinLock);
    }
    Job job;
    if (!copy_stream(stream, size, job.stream))
        return;  // (graphics with an unknown subobject: no twin, nothing logged per pipeline)
    const D3D12_SHADER_BYTECODE vs = stream_shader(job.stream, job.stream.vsAt);
    if (!is_stereo_vs(vs)) return;
    if (job.stream.rootAt == SIZE_MAX) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: no root signature in its desc", object);
        return;
    }
    ID3D12RootSignature* root = nullptr;
    std::memcpy(&root, job.stream.bytes.data() + job.stream.rootAt, sizeof(root));
    uint32_t index;
    if (!root_index(root, index)) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: its root signature %p has no parameter of ours", object,
                 static_cast<void*>(root));
        return;
    }
    job.root = root;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&job.device)))) return;
    job.vs = copy_shader(vs);
    job.ps = copy_shader(stream_shader(job.stream, job.stream.psAt));
    job.game = pso;
    job.twin = twin;
    job.generation = twin->generation;
    {
        AcquireSRWLockExclusive(&twinLock);
        twins[pso] = twin;
        ReleaseSRWLockExclusive(&twinLock);
    }
    {
        std::lock_guard<std::mutex> lock(jobMutex);
        jobs.push_back(std::move(job));
        if (!workerOn.exchange(true)) {
            worker = std::thread(worker_loop);
            worker.detach();
        }
    }
    jobWake.notify_one();
}

HRESULT STDMETHODCALLTYPE gfxPsoHook(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid,
                                     void** out) {
    const HRESULT hr = gfxPsoOriginal(d, desc, riid, out);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        const std::vector<uint8_t> s = stream_of_desc(*desc);
        note_pipeline(d, *out, s.data(), s.size());
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE streamPsoHook(ID3D12Device2* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid,
                                        void** out) {
    const HRESULT hr = streamPsoOriginal(d, desc, riid, out);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState))
        note_pipeline(d, *out, desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
    return hr;
}
HRESULT STDMETHODCALLTYPE libGfxHook(ID3D12PipelineLibrary* lib, LPCWSTR name,
                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    const HRESULT hr = libGfxOriginal(lib, name, desc, riid, out);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        ComPtr<ID3D12Device> d;
        if (SUCCEEDED(lib->GetDevice(IID_PPV_ARGS(&d)))) {
            const std::vector<uint8_t> s = stream_of_desc(*desc);
            note_pipeline(d.Get(), *out, s.data(), s.size());
        }
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE libStreamHook(ID3D12PipelineLibrary1* lib, LPCWSTR name,
                                        const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out) {
    const HRESULT hr = libStreamOriginal(lib, name, desc, riid, out);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        ComPtr<ID3D12Device> d;
        if (SUCCEEDED(lib->GetDevice(IID_PPV_ARGS(&d))))
            note_pipeline(d.Get(), *out, desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
    }
    return hr;
}

// 0: not a stereo game pipeline (or not known); 1: stereo, no twin yet; 2: its twin ready (in `twin`).
int twin_of(ID3D12PipelineState* pso, ID3D12PipelineState*& twin) {
    twin = nullptr;
    if (!pso) return 0;
    AcquireSRWLockShared(&twinLock);
    const auto it = twins.find(pso);
    int state = 0;
    if (it != twins.end() && it->second) {
        twin = it->second->pso.load(std::memory_order_acquire);
        state = twin ? 2 : 1;
    }
    ReleaseSRWLockShared(&twinLock);
    return state;
}

// ---- command lists ----

struct ListState {
    int pipeline = 0;  // twin_of's answer for the pipeline bound
    uint32_t rootIndex = UINT32_MAX;
    bool stereo = false;       // the last viewports were a stereo pass's (made four)
    bool roomTargets = false;  // its targets are bound through views of both slices
    D3D12_VIEWPORT eyes[2] = {};
    D3D12_RECT eyeRects[2] = {};
    bool eyeRectsSet = false;
    ID3D12Resource* debugTarget = nullptr;  // the first render target of a twinned pass (the debug compose's)
    bool twinnedSinceTarget = false;
};
SRWLOCK listLock = SRWLOCK_INIT;
std::unordered_map<List*, std::unique_ptr<ListState>> lists;
thread_local List* lastList = nullptr;
thread_local ListState* lastState = nullptr;

ListState& state_of(List* l) {
    if (l == lastList && lastState) return *lastState;
    AcquireSRWLockShared(&listLock);
    auto it = lists.find(l);
    ListState* s = it != lists.end() ? it->second.get() : nullptr;
    ReleaseSRWLockShared(&listLock);
    if (!s) {
        AcquireSRWLockExclusive(&listLock);
        auto& slot = lists[l];
        if (!slot) slot = std::make_unique<ListState>();
        s = slot.get();
        ReleaseSRWLockExclusive(&listLock);
    }
    lastList = l;
    lastState = s;
    return *s;
}

HRESULT STDMETHODCALLTYPE resetHook(List* l, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    if (!ownCalls) state_of(l) = ListState{};
    ID3D12PipelineState* twin = nullptr;
    if (!ownCalls && twin_of(p, twin) == 2) {
        state_of(l).pipeline = 2;
        return resetOriginal(l, a, twin);
    }
    if (!ownCalls) state_of(l).pipeline = twin_of(p, twin);
    return resetOriginal(l, a, p);
}

void STDMETHODCALLTYPE psoHook(List* l, ID3D12PipelineState* p) {
    if (ownCalls) return psoOriginal(l, p);
    ID3D12PipelineState* twin = nullptr;
    ListState& s = state_of(l);
    s.pipeline = twin_of(p, twin);
    psoOriginal(l, s.pipeline == 2 ? twin : p);
}

void STDMETHODCALLTYPE rootSigHook(List* l, ID3D12RootSignature* r) {
    rootSigOriginal(l, r);
    if (ownCalls) return;
    ListState& s = state_of(l);
    s.rootIndex = UINT32_MAX;
    uint32_t index;
    if (root_index(r, index) && geometryKnown.load(std::memory_order_acquire) && constants) {
        s.rootIndex = index;
        l->SetGraphicsRootConstantBufferView(index, cbv(false));
    }
}

bool geometry_now(Geometry& g) {
    if (!geometryKnown.load(std::memory_order_acquire)) return false;
    AcquireSRWLockShared(&geometryLock);
    g = geometry;
    ReleaseSRWLockShared(&geometryLock);
    return g.focusW && g.focusH;
}

void set_four(List* l, ListState& s) {
    Geometry g;
    if (!geometry_now(g)) return;
    D3D12_VIEWPORT four[4];
    D3D12_RECT rects[4];
    four_views(g, s.eyes, four, rects, s.eyeRectsSet ? s.eyeRects : nullptr);
    viewportsOriginal(l, 4, four);
    scissorsOriginal(l, 4, rects);
}

void STDMETHODCALLTYPE viewportsHook(List* l, UINT n, const D3D12_VIEWPORT* v) {
    if (ownCalls) return viewportsOriginal(l, n, v);
    ListState& s = state_of(l);
    s.stereo = stereo_viewports(n, v);
    if (!s.stereo || !geometryKnown.load(std::memory_order_acquire)) {
        s.stereo = false;
        return viewportsOriginal(l, n, v);
    }
    s.eyes[0] = v[0];
    s.eyes[1] = v[1];
    bump(kStereoPasses);
    set_four(l, s);
}

void STDMETHODCALLTYPE scissorsHook(List* l, UINT n, const D3D12_RECT* r) {
    if (ownCalls) return scissorsOriginal(l, n, r);
    ListState& s = state_of(l);
    if (n == 2 && r) {
        s.eyeRects[0] = r[0];
        s.eyeRects[1] = r[1];
        s.eyeRectsSet = true;
        if (s.stereo) return set_four(l, s);
    } else {
        s.eyeRectsSet = false;
    }
    scissorsOriginal(l, n, r);
}

void STDMETHODCALLTYPE omHook(List* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                              const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    if (ownCalls) return omOriginal(l, n, rts, single, ds);
    ListState& s = state_of(l);
    s.roomTargets = false;
    s.debugTarget = nullptr;
    s.twinnedSinceTarget = false;
    if (n > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (!n && !ds)) return omOriginal(l, n, rts, single, ds);
    D3D12_CPU_DESCRIPTOR_HANDLE ours[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
    int room = 0, other = 0;
    ID3D12Resource* first = nullptr;
    for (UINT i = 0; i < n; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i];
        if (single) h.ptr += static_cast<SIZE_T>(i) * rtvStep;
        View v;
        if (view_of(h, v) && !v.depth) {
            ours[i] = v.both;
            if (!first) first = v.resource;
            ++room;
        } else {
            ours[i] = h;
            ++other;
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE oursDepth{};
    bool depthRoom = false;
    if (ds) {
        View v;
        if (view_of(*ds, v) && v.depth) {
            oursDepth = v.both;
            depthRoom = true;
            ++room;
        } else {
            ++other;
        }
    }
    if (!room) return omOriginal(l, n, rts, single, ds);
    if (other) {  // all or none: render targets of one array size (D3D12 takes the array index for all of them)
        if (say(kSayMixed, 8))
            logf("d3d12 multiview: a pass binds %d room target(s) and %d other(s): left as bound, no focus views in it",
                 room, other);
        return omOriginal(l, n, rts, single, ds);
    }
    s.roomTargets = true;
    s.debugTarget = first;
    omOriginal(l, n, ours, FALSE, ds ? (depthRoom ? &oursDepth : ds) : nullptr);
}

void STDMETHODCALLTYPE clearRtvHook(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT n,
                                    const D3D12_RECT* r) {
    clearRtvOriginal(l, h, c, n, r);
    View v;
    if (!ownCalls && view_of(h, v) && !v.depth) {
        clearRtvOriginal(l, v.second, c, 0, nullptr);
        bump(kSliceClears);
    }
}
void STDMETHODCALLTYPE clearDsvHook(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT depth,
                                    UINT8 stencil, UINT n, const D3D12_RECT* r) {
    clearDsvOriginal(l, h, f, depth, stencil, n, r);
    View v;
    if (!ownCalls && view_of(h, v) && v.depth) {
        clearDsvOriginal(l, v.second, f, depth, stencil, 0, nullptr);
        bump(kSliceClears);
    }
}

// The draw again for the focus views: the twin bound, a stereo pass into room targets, our constants bound.
bool doubled(List* l, ListState& s) {
    if (ownCalls) return false;
    if (!s.stereo) {
        if (s.roomTargets) bump(kPerEyeDraws);
        return false;
    }
    if (!s.roomTargets) return false;
    if (s.pipeline != 2) {
        if (s.pipeline == 1) bump(kStereoDrawsNoTwin);
        return false;
    }
    if (s.rootIndex == UINT32_MAX) return false;
    l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv(true));
    s.twinnedSinceTarget = true;
    return true;
}
void undo(List* l, const ListState& s) {
    l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv(false));
}

void STDMETHODCALLTYPE drawHook(List* l, UINT v, UINT i, UINT sv, UINT si) {
    drawOriginal(l, v, i, sv, si);
    ListState& s = state_of(l);
    if (doubled(l, s)) {
        drawOriginal(l, v, i, sv, si);
        undo(l, s);
        bump(kDoubledDraws);
        if (say(kSayDoubled, 2))
            log_line("d3d12 multiview: first stereo draw made twice (its focus pass into slice 1)");
    }
}
void STDMETHODCALLTYPE drawIndexedHook(List* l, UINT c, UINT i, UINT si, INT bv, UINT sinst) {
    drawIndexedOriginal(l, c, i, si, bv, sinst);
    ListState& s = state_of(l);
    if (doubled(l, s)) {
        drawIndexedOriginal(l, c, i, si, bv, sinst);
        undo(l, s);
        bump(kDoubledDraws);
        if (say(kSayDoubled, 2))
            log_line("d3d12 multiview: first stereo indexed draw made twice (its focus pass into slice 1)");
    }
}
void STDMETHODCALLTYPE indirectHook(List* l, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args,
                                    UINT64 argOffset, ID3D12Resource* count, UINT64 countOffset) {
    indirectOriginal(l, sig, max, args, argOffset, count, countOffset);
    ListState& s = state_of(l);
    if (doubled(l, s)) {
        // The same commands again with the focus flag: a signature's own root arguments are set again per command, ours
        // is a parameter no signature names (appended after the game's).
        indirectOriginal(l, sig, max, args, argOffset, count, countOffset);
        undo(l, s);
        bump(kDoubledIndirect);
        if (say(kSayIndirect, 2))
            log_line("d3d12 multiview: first stereo ExecuteIndirect made twice (its focus pass into slice 1)");
    }
}

void STDMETHODCALLTYPE copyResourceHook(List* l, ID3D12Resource* dst, ID3D12Resource* src) {
    if (ownCalls) return copyResourceOriginal(l, dst, src);
    const bool a = room_of(dst), b = room_of(src);
    if (a == b) return copyResourceOriginal(l, dst, src);
    // One has two slices, the other one: the game's slice (subresource 0 of each; room textures have one mip and no
    // plane beyond what room_verdict allowed).
    const D3D12_TEXTURE_COPY_LOCATION to{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    bump(kCopiesNarrowed);
    if (say(kSayCopy, 4))
        logf("d3d12 multiview: CopyResource %p -> %p (one of them a room texture): copied slice 0 only",
             static_cast<void*>(src), static_cast<void*>(dst));
}

// ---- the debug compose ----

struct Debug {
    ComPtr<ID3D12Resource> raw;    // slice 1's focus views, copied from the game's target (its format)
    ComPtr<ID3D12Resource> image;  // tonemapped, R8G8B8A8_UNORM (the focus image)
    DXGI_FORMAT rawFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0;
    std::atomic<uint64_t> copies{0};
    uint64_t composed = 0;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandAllocator> allocators[3];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    std::mutex lock;
};
Debug debug;
ComPtr<ID3D12Device> device;
ComPtr<ID3D12CommandQueue> queue;

DXGI_FORMAT readable(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        default:
            return f;
    }
}

void STDMETHODCALLTYPE barrierHook(List* l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    barrierOriginal(l, n, b);
    if (ownCalls || !opts.debugImage || !b) return;
    ListState& s = state_of(l);
    if (!s.debugTarget || !s.twinnedSinceTarget) return;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || x.Transition.pResource != s.debugTarget ||
            x.Transition.StateBefore != D3D12_RESOURCE_STATE_RENDER_TARGET ||
            (x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && x.Transition.Subresource != 0))
            continue;
        Room room;
        Geometry g;
        if (!room_of(s.debugTarget, &room) || room.samples > 1 || !geometry_now(g) || !device) return;
        std::lock_guard<std::mutex> lock(debug.lock);
        if (!debug.raw || debug.rawFormat != room.format) {
            Own own;
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                        0,
                                        2ull * g.eyeW,
                                        g.eyeH,
                                        1,
                                        1,
                                        room.format,
                                        {1, 0},
                                        D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_NONE};
            debug.raw.Reset();
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&debug.raw))))
                return;
            debug.rawFormat = room.format;
        }
        const UINT second = room.mips;  // subresource of mip 0, slice 1
        D3D12_RESOURCE_BARRIER to{}, back{};
        to.Transition = {s.debugTarget, second, x.Transition.StateAfter, D3D12_RESOURCE_STATE_COPY_SOURCE};
        back.Transition = {s.debugTarget, second, D3D12_RESOURCE_STATE_COPY_SOURCE, x.Transition.StateAfter};
        const bool move = x.Transition.StateAfter != D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (move) barrierOriginal(l, 1, &to);
        const D3D12_TEXTURE_COPY_LOCATION dst{debug.raw.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{s.debugTarget, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        src.SubresourceIndex = second;
        const D3D12_BOX box{0, 0, 0, 2 * g.focusW, g.focusH, 1};
        {
            Own own;
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
        if (move) barrierOriginal(l, 1, &back);
        debug.w = 2 * g.focusW;
        debug.h = g.focusH;
        debug.copies.fetch_add(1);
        s.twinnedSinceTarget = false;
        if (say(kSayDebug, 2))
            logf(
                "d3d12 multiview: debug: the focus views copied from %p's slice 1 (%ux%u, fmt %d) as it left the "
                "render target state",
                static_cast<void*>(s.debugTarget), 2 * g.focusW, g.focusH, static_cast<int>(room.format));
        return;
    }
}

constexpr char kTonemap[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
    float3 c = max(src[p].rgb, 0);
    dst[p] = float4(sqrt(c / (1 + c)), 1);  // Reinhard, then about gamma 2 (a debug view: the game's post isn't run)
})";

bool debug_setup() {
    if (debug.pso) return true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kTonemap, sizeof(kTonemap) - 1, "mv12_tonemap", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &code, &errors)))
        return false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p.DescriptorTable = {2, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rd{1, &p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(
            rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&debug.root))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = debug.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&debug.pso))) ||
        FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&debug.heap))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&debug.fence))))
        return false;
    for (auto& a : debug.allocators)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, debug.allocators[0].Get(), nullptr,
                                         IID_PPV_ARGS(&debug.list))))
        return false;
    debug.list->Close();
    return true;
}

}  // namespace

// ---- the pieces ----

bool append_root_cbv(const void* blob, size_t size, uint32_t reg, uint32_t space, std::vector<uint8_t>& out,
                     uint32_t& index, std::string& why) {
    ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
    if (!blob || !size || FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&des)))) {
        why = "not a root signature D3D12 reads";
        return false;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (FAILED(des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) || !v) {
        why = "its 1.1 form unavailable";
        return false;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& d = v->Desc_1_1;
    if (d.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) {
        why = "a local root signature";
        return false;
    }
    uint32_t dwords = 0;
    for (UINT i = 0; i < d.NumParameters; ++i) {
        const D3D12_ROOT_PARAMETER1& p = d.pParameters[i];
        switch (p.ParameterType) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                dwords += 1;
                for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r)
                    if (p.DescriptorTable.pDescriptorRanges[r].RegisterSpace == space) {
                        why = "register space " + std::to_string(space) + " already used";
                        return false;
                    }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                dwords += p.Constants.Num32BitValues;
                if (p.Constants.RegisterSpace == space) {
                    why = "register space " + std::to_string(space) + " already used";
                    return false;
                }
                break;
            default:
                dwords += 2;
                if (p.Descriptor.RegisterSpace == space) {
                    why = "register space " + std::to_string(space) + " already used";
                    return false;
                }
                break;
        }
    }
    for (UINT i = 0; i < d.NumStaticSamplers; ++i)
        if (d.pStaticSamplers[i].RegisterSpace == space) {
            why = "register space " + std::to_string(space) + " already used (a static sampler)";
            return false;
        }
    if (dwords + 2 > 64) {
        why = "its 64-DWORD budget full (" + std::to_string(dwords) + " used)";
        return false;
    }
    std::vector<D3D12_ROOT_PARAMETER1> params(d.pParameters, d.pParameters + d.NumParameters);
    D3D12_ROOT_PARAMETER1 ours{};
    ours.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    ours.Descriptor = {reg, space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
    ours.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params.push_back(ours);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy{};
    copy.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    copy.Desc_1_1 = d;
    copy.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
    copy.Desc_1_1.pParameters = params.data();
    ComPtr<ID3DBlob> serialized, errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&copy, &serialized, &errors))) {
        why = errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize())
                     : "serializing failed";
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(serialized->GetBufferPointer());
    out.assign(p, p + serialized->GetBufferSize());
    index = d.NumParameters;
    return true;
}

bool is_stereo_vs(const D3D12_SHADER_BYTECODE& vs) {
    if (!vs.pShaderBytecode || vs.BytecodeLength < 64) return false;
    const auto* p = static_cast<const char*>(vs.pShaderBytecode);
    auto has = [&](const char* name) {
        const size_t n = std::strlen(name);
        for (size_t i = 0; i + n < vs.BytecodeLength; ++i)
            if (p[i] == name[0] && std::memcmp(p + i, name, n) == 0 && p[i + n] == 0) return true;
        return false;
    };
    return std::memcmp(p, "DXBC", 4) == 0 && has("SV_InstanceID") && has("SV_ViewportArrayIndex");
}

namespace {
std::string hash_name(const D3D12_SHADER_BYTECODE& b) {
    if (!b.pShaderBytecode || b.BytecodeLength < 20) return "none";
    const auto* p = static_cast<const uint8_t*>(b.pShaderBytecode);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < b.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
    char t[24];
    std::snprintf(t, sizeof(t), "%016llx", static_cast<unsigned long long>(h));
    return t;
}
bool read_file(const std::filesystem::path& f, std::vector<uint8_t>& out) {
    std::ifstream in(f, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), {});
    return true;
}
}  // namespace

TwinShaders twin_shaders(const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps, uint32_t space, uint32_t reg,
                         const std::wstring& cacheDir) {
    TwinShaders t;
    // The cache key: both containers and this transform's version (a change of the rewrite names new files).
    const std::string key =
        hash_name(vs) + "-" + hash_name(ps) + "-mv12v2-s" + std::to_string(space) + "r" + std::to_string(reg);
    const std::filesystem::path dir(cacheDir);
    if (!cacheDir.empty()) {
        std::vector<uint8_t> v, p;
        if (read_file(dir / (key + ".vs.dxil"), v) && read_file(dir / (key + ".ps.dxil"), p) &&
            dxil::is_dxil_container(v.data(), v.size())) {
            t.vs = std::move(v);
            t.ps = std::move(p);
            t.fromCache = true;
            return t;
        }
    }
    const dxil::DxcStatus& dxc = dxil::dxc_load();
    if (!dxc.compiler) {
        t.why = "no dxcompiler.dll (" + dxc.error + ")";
        return t;
    }
    dxil::Options o;
    o.transform = dxil::Transform::kStereoToQuad;
    o.focusFromFlag = true;
    o.arrayIndex = true;
    o.viewOutput = true;  // the view on a row free in both the VS's outputs and the PS's inputs
    int vsIn = 0, vsOut = 0, psIn = 0, psOut = 0;
    dxil::signature_free_rows(static_cast<const uint8_t*>(vs.pShaderBytecode), vs.BytecodeLength, vsIn, vsOut);
    if (ps.pShaderBytecode && ps.BytecodeLength)
        dxil::signature_free_rows(static_cast<const uint8_t*>(ps.pShaderBytecode), ps.BytecodeLength, psIn, psOut);
    o.viewRow = std::max(vsOut, psIn);
    o.space = space;
    o.reg = reg;
    o.hash = dxc.validator ? dxil::Hash::kValidator : dxil::Hash::kBypass;
    const dxil::Result v = dxil::rewrite(static_cast<const uint8_t*>(vs.pShaderBytecode), vs.BytecodeLength, o);
    if (!v.error.empty()) {
        t.why = "vertex shader: " + v.error;
        return t;
    }
    t.vs = v.container;
    if (ps.pShaderBytecode && ps.BytecodeLength) {
        dxil::Options po = o;
        po.transform = dxil::Transform::kPixelFocusToEye;
        po.firstFocusViewport = 2;
        po.linkedVs = t.vs.data();
        po.linkedVsSize = t.vs.size();
        const dxil::Result p = dxil::rewrite(static_cast<const uint8_t*>(ps.pShaderBytecode), ps.BytecodeLength, po);
        if (!p.error.empty()) {
            t.why = "pixel shader: " + p.error;
            t.vs.clear();
            return t;
        }
        if (p.changed) t.ps = p.container;
    }
    if (!cacheDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::ofstream(dir / (key + ".vs.dxil"), std::ios::binary)
            .write(reinterpret_cast<const char*>(t.vs.data()), t.vs.size());
        std::ofstream(dir / (key + ".ps.dxil"), std::ios::binary)
            .write(reinterpret_cast<const char*>(t.ps.data()), t.ps.size());
    }
    return t;
}

// ---- start, session, frames ----

bool early(const Options& o) {
    if (hooked.load()) return true;
    opts = o;
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12) d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto create = d3d12 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> d;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)))) {
        log_line("d3d12 multiview: no D3D12 device of our own to reach the runtime's tables: off");
        return false;
    }
    ComPtr<ID3D12Device2> d2;
    ComPtr<ID3D12Device1> d1;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    ComPtr<ID3D12PipelineLibrary> lib;
    if (FAILED(d.As(&d2)) || FAILED(d.As(&d1)) ||
        FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))) ||
        FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l)))) {
        log_line("d3d12 multiview: this D3D12 lacks ID3D12Device2 or a command list: off");
        return false;
    }
    void** dev = *reinterpret_cast<void***>(d.Get());
    void** list = *reinterpret_cast<void***>(l.Get());
    bool ok = vtable_hook(dev, simqvfr_slot_CreateCommittedResource(), &committedHook, &committedOriginal) &&
              vtable_hook(dev, simqvfr_slot_CreatePlacedResource(), &placedHook, &placedOriginal) &&
              vtable_hook(dev, simqvfr_slot_CreateRootSignature(), &rootHook, &rootOriginal) &&
              vtable_hook(dev, simqvfr_slot_CreateGraphicsPipelineState(), &gfxPsoHook, &gfxPsoOriginal) &&
              vtable_hook(dev, simqvfr_slot_CreatePipelineState(), &streamPsoHook, &streamPsoOriginal) &&
              vtable_hook(dev, simqvfr_slot_CreateRenderTargetView(), &rtvHook, &rtvOriginal) &&
              vtable_hook(dev, simqvfr_slot_CreateDepthStencilView(), &dsvHook, &dsvOriginal) &&
              vtable_hook(dev, simqvfr_slot_CreateShaderResourceView(), &srvHook, &srvOriginal) &&
              vtable_hook(dev, simqvfr_slot_CreateUnorderedAccessView(), &uavHook, &uavOriginal) &&
              vtable_hook(list, simqvfr_slot_Reset(), &resetHook, &resetOriginal) &&
              vtable_hook(list, simqvfr_slot_SetPipelineState(), &psoHook, &psoOriginal) &&
              vtable_hook(list, simqvfr_slot_SetGraphicsRootSignature(), &rootSigHook, &rootSigOriginal) &&
              vtable_hook(list, simqvfr_slot_RSSetViewports(), &viewportsHook, &viewportsOriginal) &&
              vtable_hook(list, simqvfr_slot_RSSetScissorRects(), &scissorsHook, &scissorsOriginal) &&
              vtable_hook(list, simqvfr_slot_OMSetRenderTargets(), &omHook, &omOriginal) &&
              vtable_hook(list, simqvfr_slot_ClearRenderTargetView(), &clearRtvHook, &clearRtvOriginal) &&
              vtable_hook(list, simqvfr_slot_ClearDepthStencilView(), &clearDsvHook, &clearDsvOriginal) &&
              vtable_hook(list, simqvfr_slot_DrawInstanced(), &drawHook, &drawOriginal) &&
              vtable_hook(list, simqvfr_slot_DrawIndexedInstanced(), &drawIndexedHook, &drawIndexedOriginal) &&
              vtable_hook(list, simqvfr_slot_ExecuteIndirect(), &indirectHook, &indirectOriginal) &&
              vtable_hook(list, simqvfr_slot_CopyResource(), &copyResourceHook, &copyResourceOriginal) &&
              vtable_hook(list, simqvfr_slot_ResourceBarrier(), &barrierHook, &barrierOriginal);
    // Newer creation entries on the same object (their methods extend the device's one vtable), and the pipeline
    // library's loads (twins of the pipelines the game loads from its cache).
    ComPtr<ID3D12Device4> d4;
    ComPtr<ID3D12Device8> d8;
    ComPtr<ID3D12Device10> d10;
    if (ok && SUCCEEDED(d.As(&d4)))
        ok = vtable_hook(*reinterpret_cast<void***>(d4.Get()), simqvfr_slot_CreateCommittedResource1(), &committed1Hook,
                         &committed1Original);
    if (ok && SUCCEEDED(d.As(&d8)))
        ok = vtable_hook(*reinterpret_cast<void***>(d8.Get()), simqvfr_slot_CreateCommittedResource2(), &committed2Hook,
                         &committed2Original);
    if (ok && SUCCEEDED(d.As(&d10)))
        ok = vtable_hook(*reinterpret_cast<void***>(d10.Get()), simqvfr_slot_CreateCommittedResource3(),
                         &committed3Hook, &committed3Original);
    if (ok && SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib)))) {
        ok = vtable_hook(*reinterpret_cast<void***>(lib.Get()), simqvfr_slot_LoadGraphicsPipeline(), &libGfxHook,
                         &libGfxOriginal);
        ComPtr<ID3D12PipelineLibrary1> lib1;
        if (ok && SUCCEEDED(lib.As(&lib1)))
            ok = vtable_hook(*reinterpret_cast<void***>(lib1.Get()), simqvfr_slot_LoadPipeline(), &libStreamHook,
                             &libStreamOriginal);
    }
    if (!ok) {
        log_line(
            "d3d12 multiview: a hook refused at instance creation: off (what was hooked passes everything through)");
        return false;
    }
    hooked.store(true);
    if (opts.eyeW)
        logf(
            "d3d12 multiview: on: the eye atlas %ux%u gets a second slice; root CBV b%u space%u; twins on a worker "
            "(cache %ls); "
            "debug image %s",
            2 * opts.eyeW, opts.eyeH, opts.reg, opts.space, cache_dir().c_str(), opts.debugImage ? "on" : "off");
    else
        logf(
            "d3d12 multiview: on: the eye atlas (2 x the eye size offered) gets a second slice; root CBV b%u space%u; "
            "twins on a "
            "worker (cache %ls); debug image %s",
            opts.reg, opts.space, cache_dir().c_str(), opts.debugImage ? "on" : "off");
    return true;
}

bool session(ID3D12Device* d, ID3D12CommandQueue* q) {
    if (!hooked.load() || !d) return false;
    device = d;
    queue = q;
    Own own;
    const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC cd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 kFrames * 2 * kCbvBytes,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    AcquireSRWLockExclusive(&viewLock);
    const bool heaps = view_heaps(d);
    ReleaseSRWLockExclusive(&viewLock);
    if (!heaps) return false;
    HRESULT hr = S_OK;
    if (!constants &&
        (FAILED(hr = d->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&constants))) ||
         FAILED(hr = constants->Map(0, nullptr, reinterpret_cast<void**>(&constantsMapped))))) {
        logf("d3d12 multiview: our constants buffer refused (0x%08lx): off for this session",
             static_cast<unsigned long>(hr));
        constants.Reset();
        return false;
    }
    logf(
        "d3d12 multiview: session: %llu room texture(s), %llu root signature(s) with our constants, %llu twin(s) so "
        "far",
        static_cast<unsigned long long>(count(kRoomTextures)), static_cast<unsigned long long>(count(kRootsAppended)),
        static_cast<unsigned long long>(count(kTwinsMade)));
    return true;
}

void frame(const Geometry& g) {
    if (!constantsMapped) return;
    const uint32_t next = (frameSlot.load() + 1) % kFrames;
    float rows[kRows * 4];
    for (int focus = 0; focus < 2; ++focus) {
        remap_rows(g, focus != 0, rows);
        std::memcpy(constantsMapped + (next * 2 + focus) * kCbvBytes, rows, sizeof(rows));
    }
    AcquireSRWLockExclusive(&geometryLock);
    const bool changed = geometry.focusW != g.focusW || geometry.focusH != g.focusH || geometry.capped != g.capped;
    geometry = g;
    ReleaseSRWLockExclusive(&geometryLock);
    frameSlot.store(next, std::memory_order_release);
    geometryKnown.store(true, std::memory_order_release);
    if (changed)
        logf("d3d12 multiview: focus views %ux%u each in slice 1 (box %.0f%% x %.0f%% of the eye%s)", g.focusW,
             g.focusH, g.box * 100, (g.boxY > 0 ? g.boxY : g.box) * 100,
             g.capped ? "; the asked density didn't fit the room: scaled down to fit" : "");
    static uint64_t last[kCounts] = {};
    static ULONGLONG lastTick = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - lastTick >= 1000) {
        lastTick = now;
        uint64_t c[kCounts];
        for (uint32_t i = 0; i < kCounts; ++i) {
            const uint64_t v = count(static_cast<Count>(i));
            c[i] = v - last[i];
            last[i] = v;
        }
        logf(
            "d3d12 multiview: last second: %llu stereo pass(es), %llu draws + %llu indirect made twice, %llu stereo "
            "draws without "
            "a twin yet, %llu per-eye draws into room targets (eye only), %llu slice-1 clears, %llu narrowed copies; "
            "twins %llu made "
            "(%llu from cache) %llu refused in all; debug copies %llu",
            static_cast<unsigned long long>(c[kStereoPasses]), static_cast<unsigned long long>(c[kDoubledDraws]),
            static_cast<unsigned long long>(c[kDoubledIndirect]),
            static_cast<unsigned long long>(c[kStereoDrawsNoTwin]), static_cast<unsigned long long>(c[kPerEyeDraws]),
            static_cast<unsigned long long>(c[kSliceClears]), static_cast<unsigned long long>(c[kCopiesNarrowed]),
            static_cast<unsigned long long>(count(kTwinsMade)), static_cast<unsigned long long>(count(kTwinsFromCache)),
            static_cast<unsigned long long>(count(kTwinsRefused)),
            static_cast<unsigned long long>(debug.copies.load()));
    }
}

bool debug_image(ID3D12Resource*& image, D3D12_RESOURCE_STATES& state) {
    if (!opts.debugImage || !device || !queue || !debug.copies.load()) return false;
    std::lock_guard<std::mutex> lock(debug.lock);
    if (!debug.raw || !debug.w || !debug_setup()) return false;
    Own own;
    if (debug.image && (debug.image->GetDesc().Width != debug.w || debug.image->GetDesc().Height != debug.h)) {
        // (a size change: the old image may still be read by work in flight; wait for ours, then let it go)
        if (debug.fence->GetCompletedValue() < debug.fenceValue)
            debug.fence->SetEventOnCompletion(debug.fenceValue, nullptr);
        debug.image.Reset();
    }
    if (!debug.image) {
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    debug.w,
                                    debug.h,
                                    1,
                                    1,
                                    DXGI_FORMAT_R8G8B8A8_UNORM,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                   IID_PPV_ARGS(&debug.image))))
            return false;
        log_line(
            "d3d12 multiview: debug: composing the focus views from the game's scene colour (slice 1, before its post; "
            "tonemapped by us)");
    }
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE h = debug.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC s{};
    s.Format = readable(debug.rawFormat);
    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.Texture2D.MipLevels = 1;
    srvOriginal(device.Get(), debug.raw.Get(), &s, h);
    h.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uavOriginal(device.Get(), debug.image.Get(), nullptr, &u, h);
    // The allocator of three frames ago: wait for its work (it is long done at any frame rate).
    const uint64_t n = debug.fenceValue;
    if (n >= 3 && debug.fence->GetCompletedValue() < n - 2) debug.fence->SetEventOnCompletion(n - 2, nullptr);
    ID3D12CommandAllocator* a = debug.allocators[n % 3].Get();
    a->Reset();
    debug.list->Reset(a, debug.pso.Get());
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = {debug.raw.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    b[1].Transition = {debug.image.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(debug.list.Get(), 2, b);
    ID3D12DescriptorHeap* heaps[] = {debug.heap.Get()};
    debug.list->SetDescriptorHeaps(1, heaps);
    debug.list->SetComputeRootSignature(debug.root.Get());
    debug.list->SetComputeRootDescriptorTable(0, debug.heap->GetGPUDescriptorHandleForHeapStart());
    debug.list->Dispatch((debug.w + 7) / 8, (debug.h + 7) / 8, 1);
    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    barrierOriginal(debug.list.Get(), 2, b);
    debug.list->Close();
    ID3D12CommandList* run[] = {debug.list.Get()};
    queue->ExecuteCommandLists(1, run);
    queue->Signal(debug.fence.Get(), ++debug.fenceValue);
    image = debug.image.Get();
    state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (++debug.composed == 1) logf("d3d12 multiview: debug: first focus image composed (%ux%u)", debug.w, debug.h);
    return true;
}

void frame_from(Geometry g, double scale, double scaleY) {
    eye_size(g.eyeW, g.eyeH);
    if (!g.eyeW || !g.eyeH) return;
    focus_size(g, scale, scaleY);
    frame(g);
}

bool running() {
    return hooked.load();
}
uint64_t count(Count which) {
    return which < kCounts ? counts[which].load(std::memory_order_relaxed) : 0;
}

}  // namespace simqvfr::mv12
