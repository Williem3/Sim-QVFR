// Frame generation on a D3D12 session (layer/framegen_d3d12.h): native D3D12 warp on a dedicated DIRECT command
// queue (default, [experiment] framegen_d3d12_native=1) with cross-queue fence sync against quad.queue, or D3D11On12
// fallback (framegen_d3d12_native=0, for A/B).
#include "layer/framegen_d3d12.h"

#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "engine/d3d12_multiview.h"
#include "log.h"
#include "layer/layer.h"
#include "quad/dxgi_formats.h"

namespace simqvfr::layer {

namespace {

using Microsoft::WRL::ComPtr;

// An input wrapper unused for this many slots is let go (the mod has moved to other textures).
constexpr uint64_t kIdleSlots = 300;

struct Wrapped {
    ID3D12Resource* resource = nullptr;  // (a reference held by the wrapper)
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11Resource> resource11;
    ComPtr<ID3D11ShaderResourceView> srv;  // inputs: their view
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    bool output = false;  // one of the layer's output chain's images
    int outIndex = -1;
    bool acquired = false;
    uint64_t used = 0;  // the slot it was last read in
};

struct Skip {
    const char* why = nullptr;
    uint64_t count = 0;
    bool logged = false;
};

// Native D3D12 warp state (dedicated DIRECT command queue, fence-synced with quad.queue).
constexpr UINT kNativeFrames = 3;
constexpr UINT kNativeDrawsPerFrame = 12;
constexpr UINT kNativeDescsPerDraw = 16;  // 15 SRVs (t0..t14) + 1 UAV (u1)
constexpr UINT kNativeDescsPerFrame = kNativeDrawsPerFrame * kNativeDescsPerDraw;
constexpr UINT kNativeCbStride = 1024;    // >= sizeof(WarpConstants) (720), 256-byte aligned
constexpr UINT kNativeRtvsPerFrame = 12;

struct NativeTex {
    ComPtr<ID3D12Resource> res;
    unsigned w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct NativeLuma : NativeTex {
    XrTime time = 0;
    float orientation[4] = {0, 0, 0, 1};
};

struct NativeHistFrame {
    NativeTex color;               // single full-res copy (updated in-place after interp_ps to halve VRAM)
    NativeTex dist[2];             // quarter-res linear distance (R16_FLOAT) per eye (updated after interp_ps)
    XrTime realTime = 0;
    float orientation[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    bool valid = false;
};

struct NativeRetired {
    ComPtr<IUnknown> obj;
    UINT64 fence = 0;
};

struct NativeD3D12 {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* gameQueue = nullptr;
    ComPtr<ID3D12CommandQueue> warpQueue;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0;
    UINT64 keptFence = 0;
    UINT64 slotFence[kNativeFrames] = {};
    std::vector<ComPtr<ID3D12Resource>> slotRefs[kNativeFrames];
    ComPtr<ID3D12CommandAllocator> alloc[kNativeFrames];
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3DBlob> vsBlob, psBlob, pushPsBlob, lumaPsBlob, distPsBlob, interpPsBlob;
    ComPtr<ID3D12PipelineState> pushPso, lumaPso, warpPso, distPso, interpPso;
    DXGI_FORMAT warpPsoFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT interpPsoFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    UINT srvInc = 0, rtvInc = 0;
    ComPtr<ID3D12Resource> cbUpload;
    uint8_t* cbMapped = nullptr;
    ComPtr<ID3D12Resource> countsBuf;
    D3D12_RESOURCE_STATES countsState = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> countsZeroUpload;
    ComPtr<ID3D12Resource> countsReadback[kNativeFrames];
    bool countsPending[kNativeFrames] = {};
    uint64_t countsSeq[kNativeFrames] = {};
    ComPtr<ID3D12QueryHeap> tsHeap;
    ComPtr<ID3D12Resource> tsReadback;
    bool tsPending[kNativeFrames] = {};
    UINT64 tsFreq = 0;
    NativeTex push[4];
    NativeLuma luma[2][2];
    NativeHistFrame hist;
    ComPtr<IDXGIAdapter3> adapter;
    bool vramLogged = false;
    uint32_t vramSkipCooldown = 0;
    std::vector<NativeRetired> retired;
    UINT frameCursor = 0;
    double gpuSumMs = 0, lastGpuMs = -1.0;
    uint64_t gpuSamples = 0;
};

bool needs_psr_transition(D3D12_RESOURCE_STATES state) {
    return (state & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0;
}

D3D12_RESOURCE_BARRIER make_barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

bool wait_native_fence(NativeD3D12& n, UINT64 val, DWORD ms) {
    if (!n.fence || val == 0)
        return true;
    UINT64 done = n.fence->GetCompletedValue();
    if (done == UINT64_MAX)
        return false;
    if (done >= val)
        return true;
    if (!n.fenceEvent || FAILED(n.fence->SetEventOnCompletion(val, n.fenceEvent))) return false;
    // To the deadline: the event is shared, and a timed-out wait's value signals it later (a wake for an older value,
    // not this one, ended the next wait at once as a timeout).
    const ULONGLONG deadline = GetTickCount64() + ms;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        WaitForSingleObject(n.fenceEvent, now < deadline ? static_cast<DWORD>(deadline - now) : 0);
        done = n.fence->GetCompletedValue();
        if (done == UINT64_MAX) return false;
        if (done >= val) return true;
        if (GetTickCount64() >= deadline) return false;
    }
}

struct Fg12 {
    std::mutex create;
    std::atomic<bool> wantNative{true};
    std::atomic<bool> tried{false}, ready{false}, nativeReady{false};
    std::atomic<ID3D11Device*> device{nullptr};
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11On12Device> on12;
    NativeD3D12 native;
    // Under fg.mutex (framegen.cpp):
    std::vector<Wrapped> wraps;
    XrSwapchain outChain = XR_NULL_HANDLE;  // the chain the output wrappers are of
    std::unique_lock<std::mutex> quadHold;  // quad.mutex from the acquire of the output's next image to its release
    uint64_t slots = 0;
    bool slotOpen = false;
    bool releasedThisSlot = false;  // the output released (and flushed) in the open slot
    uint64_t flushesSkipped = 0;    // since the stats line: slots whose end needed no second flush (framegen_trim_flush)
    bool loggedImage = false, loggedInput[4] = {}, loggedInputFail = false;
    bool loggedReactive[4] = {}, loggedReactiveFail = false;
    bool loggedGlass[4] = {}, loggedGlassFail = false;
    // Since the stats line.
    uint64_t ranSlots = 0, inPlaceSlots = 0, warped = 0, copied = 0;
    std::vector<Skip> skips;
    const char* acquireFailed = nullptr;  // why framegen_d3d12_acquire gave nothing (framegen_d3d12_skipped(nullptr))
    DWORD slotOwnThread = 0;              // the thread whose slot holds the multi-view service's own scope (0: none)
} fg12;

// D3D11On12's own D3D12 work (its device's objects, its lists and submissions) is ours, not the game's: the D3D12
// multi-view service passes it through untouched (no root signature appended, no heap tail, no room, no submission
// hook's work), as for the compositor. Held from a slot's begin to its end, and around every other call into it.
using OwnScope = mv12::OwnScope;
std::atomic<uint64_t> ownSites[kFg12OwnSites] = {};  // Fg12Own's scopes by site, since the stats line

// A typeless or depth format as its shader resource view reads it.
DXGI_FORMAT srv_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    default: return f;
    }
}

const char* state_name(D3D12_RESOURCE_STATES s) {
    switch (static_cast<unsigned>(s)) {
    case D3D12_RESOURCE_STATE_RENDER_TARGET: return "RENDER_TARGET";
    case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE: return "NON_PIXEL_SHADER_RESOURCE";
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: return "PIXEL_SHADER_RESOURCE";
    case 0xc0: return "ALL_SHADER_RESOURCE";  // NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE
    case D3D12_RESOURCE_STATE_COPY_SOURCE: return "COPY_SOURCE";
    case D3D12_RESOURCE_STATE_COMMON: return "COMMON";
    default: return "other";
    }
}

void acquire(Wrapped& w) {
    if (w.acquired || !fg12.slotOpen)
        return;
    ID3D11Resource* r = w.resource11.Get();
    fg12.on12->AcquireWrappedResources(&r, 1);
    w.acquired = true;
}

// Every acquired wrapper released, the context's work sent to the game's queue.
void release_all_and_flush() {
    std::vector<ID3D11Resource*> out;
    for (Wrapped& w : fg12.wraps)
        if (w.acquired) {
            out.push_back(w.resource11.Get());
            w.acquired = false;
        }
    if (!out.empty())
        fg12.on12->ReleaseWrappedResources(out.data(), static_cast<UINT>(out.size()));
    fg12.context->Flush();
}

// The wrapper of `r` (made at its first use). Null: refused (11on12 checks the flags and state against the resource).
Wrapped* wrap(ID3D12Resource* r, D3D12_RESOURCE_STATES state, bool output, UINT bind) {
    for (Wrapped& w : fg12.wraps)
        if (w.resource == r && w.state == state && w.output == output) {
            w.used = fg12.slots;
            acquire(w);
            return &w;
        }
    Wrapped w;
    w.resource = r;
    w.state = state;
    w.output = output;
    w.used = fg12.slots;
    D3D11_RESOURCE_FLAGS flags{};
    flags.BindFlags = bind;
    const HRESULT hr = fg12.on12->CreateWrappedResource(r, &flags, state, state, IID_PPV_ARGS(&w.texture));
    if (FAILED(hr) || !w.texture) {
        logf("framegen: D3D12: wrapping resource %p (state %s 0x%x, bind 0x%x) failed (0x%08x)", static_cast<void*>(r),
             state_name(state), static_cast<unsigned>(state), bind, static_cast<unsigned>(hr));
        return nullptr;
    }
    w.texture.As(&w.resource11);
    fg12.wraps.push_back(std::move(w));
    Wrapped& made = fg12.wraps.back();
    acquire(made);
    return &made;
}

// The output wrappers let go (the chain changed or goes). An acquired one stays to its release.
void drop_outputs() {
    fg12.wraps.erase(std::remove_if(fg12.wraps.begin(), fg12.wraps.end(),
                                    [](const Wrapped& w) { return w.output && !w.acquired; }),
                     fg12.wraps.end());
}

// The output chain's image `index` wrapped (quad.mutex held by the caller), the wrappers made again for a new chain.
Wrapped* wrap_output(XrSwapchain chain, uint32_t index) {
    if (chain != fg12.outChain) {
        drop_outputs();
        fg12.outChain = chain;
    }
    if (index >= quad.outImages.size())
        return nullptr;
    Wrapped* w = wrap(quad.outImages[index], D3D12_RESOURCE_STATE_RENDER_TARGET, true,
                      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    if (w)
        w->outIndex = static_cast<int>(index);
    if (w && !fg12.loggedImage) {
        fg12.loggedImage = true;
        const D3D12_RESOURCE_DESC d = quad.outImages[index]->GetDesc();
        logf("framegen: D3D12: first output image wrapped: %llux%u, format %d (its views %d), %u images in the chain, "
             "in and out state %s (as the compositor leaves it)",
             static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format), static_cast<int>(quad.format),
             static_cast<unsigned>(quad.outImages.size()), state_name(D3D12_RESOURCE_STATE_RENDER_TARGET));
    }
    return w;
}

// Native D3D12 helpers: shader compilation, PSO creation, texture ring, descriptor setup, and teardown.
bool native_compile_src(const char* src, size_t len, const char* name, const char* entry, const char* profile,
                        ComPtr<ID3DBlob>& out) {
    ComPtr<ID3DBlob> errors;
    if (SUCCEEDED(D3DCompile(src, len, name, nullptr, nullptr, entry, profile, 0, 0, &out, &errors)))
        return true;
    logf("framegen: D3D12 native: shader %s compile failed: %s", entry,
         errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    return false;
}

bool native_compile(const char* entry, const char* profile, ComPtr<ID3DBlob>& out) {
    return native_compile_src(kWarpShader, sizeof(kWarpShader) - 1, "framegen-warp-d3d12", entry, profile, out);
}

bool native_compile_interp(const char* entry, const char* profile, ComPtr<ID3DBlob>& out) {
    return native_compile_src(kInterpShader, sizeof(kInterpShader) - 1, "framegen-interp-d3d12", entry, profile, out);
}

bool native_make_pso(ID3D12Device* device, ID3D12RootSignature* rs, ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rtvFormat,
                     ComPtr<ID3D12PipelineState>& out) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = rs;
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = FALSE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtvFormat;
    d.SampleDesc.Count = 1;
    return SUCCEEDED(device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out)));
}

bool native_ensure_tex(NativeD3D12& n, NativeTex& t, unsigned w, unsigned h, DXGI_FORMAT fmt) {
    if (t.res && t.w == w && t.h == h && t.format == fmt)
        return true;
    if (t.res) {
        n.retired.push_back({t.res, n.fenceValue});
        t.res.Reset();
        t.w = t.h = 0;
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(n.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                 nullptr, IID_PPV_ARGS(&t.res))))
        return false;
    t.w = w;
    t.h = h;
    t.format = fmt;
    t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    return true;
}

UINT64 tex_bytes_per_pixel(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: return 8ull;
    default: return 4ull;
    }
}

bool native_vram_allows(NativeD3D12& n, UINT64 addBytes, UINT64& usedMbOut, UINT64& budgetMbOut) {
    usedMbOut = budgetMbOut = 0;
    if (!n.adapter)
        return true;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(n.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0)
        return true;
    usedMbOut = info.CurrentUsage / (1024ull * 1024ull);
    budgetMbOut = info.Budget / (1024ull * 1024ull);
    // Keep total usage below 82% of the OS budget (below d3d12_multiview's 85% shedding guard) so allocating
    // Picture Perfect's history texture never triggers ring shedding and shuts off frame generation.
    return (info.CurrentUsage + addBytes) * 100ull <= info.Budget * 82ull;
}

bool native_ensure_copy_tex(NativeD3D12& n, NativeTex& t, unsigned w, unsigned h, DXGI_FORMAT fmt) {
    if (t.res && t.w == w && t.h == h && t.format == fmt)
        return true;
    if (n.vramSkipCooldown > 0) {
        --n.vramSkipCooldown;
        return false;
    }
    const UINT64 estBytes = static_cast<UINT64>(w) * h * tex_bytes_per_pixel(fmt);
    UINT64 usedMb = 0, budgetMb = 0;
    if (!native_vram_allows(n, estBytes, usedMb, budgetMb)) {
        n.vramSkipCooldown = 120;
        if (!n.vramLogged) {
            n.vramLogged = true;
            logf("framegen: D3D12 native interp: skipping %ux%u history allocation (%llu MB; VRAM %llu / %llu MB "
                 "would exceed 82%% headroom); falling back to Lowest Latency",
                 w, h, static_cast<unsigned long long>(estBytes / (1024ull * 1024ull)),
                 static_cast<unsigned long long>(usedMb), static_cast<unsigned long long>(budgetMb));
        }
        return false;
    }
    if (t.res) {
        n.retired.push_back({t.res, n.fenceValue});
        t.res.Reset();
        t.w = t.h = 0;
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(n.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&t.res))))
        return false;
    t.w = w;
    t.h = h;
    t.format = fmt;
    t.state = D3D12_RESOURCE_STATE_COPY_DEST;
    return true;
}

void native_retire_collect(NativeD3D12& n) {
    if (!n.fence || n.retired.empty())
        return;
    const UINT64 done = n.fence->GetCompletedValue();
    if (done == UINT64_MAX)
        return;
    n.retired.erase(std::remove_if(n.retired.begin(), n.retired.end(),
                                   [done](const NativeRetired& r) { return r.fence <= done; }),
                    n.retired.end());
}

// The slots' input references let go; those of a list still in flight are retired to its fence instead (freed by
// native_retire_collect once it passes), never freed under the GPU. Returns how many were kept that way.
size_t native_release_slot_refs(NativeD3D12& n) {
    size_t kept = 0;
    const UINT64 done = n.fence ? n.fence->GetCompletedValue() : UINT64_MAX;
    for (UINT s = 0; s < kNativeFrames; ++s) {
        if (done != UINT64_MAX && n.slotFence[s] > done)
            for (ComPtr<ID3D12Resource>& r : n.slotRefs[s]) {
                n.retired.push_back({r, n.slotFence[s]});
                ++kept;
            }
        n.slotRefs[s].clear();
    }
    return kept;
}

void native_free(NativeD3D12& n) {
    if (n.cbUpload && n.cbMapped) {
        n.cbUpload->Unmap(0, nullptr);
        n.cbMapped = nullptr;
    }
    if (n.fenceEvent) {
        CloseHandle(n.fenceEvent);
        n.fenceEvent = nullptr;
    }
    n = NativeD3D12{};
}

// Native states whose work outlived the end-of-session wait: kept whole (queue, lists, heaps, buffers, textures, the
// event the fence still signals), never reused, freed once their fence passes or the device is gone. A new native
// start is refused while kNativeKeptMax are kept, so a GPU that never finishes can't grow it without end. Left to the
// process's end on purpose (never freed at unload, under the loader lock).
constexpr size_t kNativeKeptMax = 4;
std::mutex nativeKeptLock;
std::vector<NativeD3D12*>& nativeKept = *new std::vector<NativeD3D12*>();
constexpr DWORD kNativeShutdownWaitMs = 500;

// Frees the kept states whose work is done (or whose device is removed). Returns how many are still kept.
size_t native_kept_collect() {
    std::lock_guard guard(nativeKeptLock);
    for (auto it = nativeKept.begin(); it != nativeKept.end();) {
        NativeD3D12* k = *it;
        const UINT64 done = k->fence->GetCompletedValue();
        if (done != UINT64_MAX && done < k->fenceValue) {
            ++it;
            continue;
        }
        logf("framegen: D3D12 native: a kept session's warp work %s (fence %llu): freed now (%zu still kept)",
             done == UINT64_MAX ? "ended with its device removed" : "finished",
             static_cast<unsigned long long>(k->fenceValue), nativeKept.size() - 1);
        native_free(*k);
        delete k;
        it = nativeKept.erase(it);
    }
    return nativeKept.size();
}

// keepOnTimeout false: the old rule (free after the wait either way), for the offline gate's control only.
void native_shutdown(NativeD3D12& n, bool keepOnTimeout = true) {
    native_kept_collect();
    if (n.fence && n.fenceValue > 0) {
        if (!wait_native_fence(n, n.fenceValue, kNativeShutdownWaitMs) && keepOnTimeout) {
            const UINT64 done = n.fence->GetCompletedValue();
            if (done != UINT64_MAX && done < n.fenceValue) {
                size_t refs = 0;
                for (const auto& r : n.slotRefs) refs += r.size();
                std::lock_guard guard(nativeKeptLock);
                nativeKept.push_back(new NativeD3D12(std::move(n)));
                logf(
                    "framegen: D3D12 native: session end: the warp queue's work not done after %lu ms (fence %llu of "
                    "%llu): its queue, lists, heaps, buffers, textures, %zu slot references, %zu retired objects and "
                    "fence event kept to the process's end, not freed (%zu states kept)",
                    kNativeShutdownWaitMs, static_cast<unsigned long long>(done),
                    static_cast<unsigned long long>(nativeKept.back()->fenceValue), refs,
                    nativeKept.back()->retired.size(), nativeKept.size());
                n = NativeD3D12{};
                return;
            }
        }
    }
    native_free(n);
}

bool native_init(NativeD3D12& n, ID3D12Device* device, ID3D12CommandQueue* gameQueue) {
    if (const size_t kept = native_kept_collect(); kept >= kNativeKeptMax) {
        logf(
            "framegen: D3D12 native: %zu earlier sessions' warp work still not done on the GPU (kept, at most %zu): "
            "native warp not started again in this process",
            kept, kNativeKeptMax);
        return false;
    }
    n.device = device;
    n.gameQueue = gameQueue;
    {
        ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
            factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&n.adapter));
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&n.warpQueue)))) {
        log_line("framegen: D3D12 native: CreateCommandQueue(DIRECT) failed");
        return false;
    }
    n.warpQueue->GetTimestampFrequency(&n.tsFreq);
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&n.fence)))) {
        log_line("framegen: D3D12 native: CreateFence failed");
        return false;
    }
    n.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (UINT i = 0; i < kNativeFrames; ++i)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&n.alloc[i])))) {
            log_line("framegen: D3D12 native: CreateCommandAllocator failed");
            return false;
        }
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, n.alloc[0].Get(), nullptr,
                                         IID_PPV_ARGS(&n.cmdList)))) {
        log_line("framegen: D3D12 native: CreateCommandList failed");
        return false;
    }
    n.cmdList->Close();
    if (!native_compile("vs", "vs_5_0", n.vsBlob) || !native_compile("ps", "ps_5_0", n.psBlob) ||
        !native_compile("push_ps", "ps_5_0", n.pushPsBlob) || !native_compile("luma_ps", "ps_5_0", n.lumaPsBlob) ||
        !native_compile_interp("dist_ps", "ps_5_0", n.distPsBlob) ||
        !native_compile_interp("interp_ps", "ps_5_0", n.interpPsBlob))
        return false;

    D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 15, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0};
    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor = {0, 0};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &srvRange};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &uavRange};
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsDesc{3, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> rsBlob, rsErr;
    if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr)) ||
        FAILED(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                           IID_PPV_ARGS(&n.rootSig)))) {
        logf("framegen: D3D12 native: CreateRootSignature failed: %s",
             rsErr ? static_cast<const char*>(rsErr->GetBufferPointer()) : "?");
        return false;
    }
    if (!native_make_pso(device, n.rootSig.Get(), n.vsBlob.Get(), n.pushPsBlob.Get(), DXGI_FORMAT_R16G16_FLOAT,
                         n.pushPso) ||
        !native_make_pso(device, n.rootSig.Get(), n.vsBlob.Get(), n.lumaPsBlob.Get(), DXGI_FORMAT_R16_FLOAT,
                         n.lumaPso) ||
        !native_make_pso(device, n.rootSig.Get(), n.vsBlob.Get(), n.distPsBlob.Get(), DXGI_FORMAT_R16_FLOAT,
                         n.distPso)) {
        log_line("framegen: D3D12 native: push/luma/dist PSO creation failed");
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC shd{};
    shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    shd.NumDescriptors = kNativeFrames * kNativeDescsPerFrame;
    shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    D3D12_DESCRIPTOR_HEAP_DESC rhd{};
    rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rhd.NumDescriptors = kNativeFrames * kNativeRtvsPerFrame;
    if (FAILED(device->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&n.srvHeap))) ||
        FAILED(device->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&n.rtvHeap)))) {
        log_line("framegen: D3D12 native: descriptor heap creation failed");
        return false;
    }
    n.srvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    n.rtvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    const auto make_buf = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                              D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };
    const UINT64 cbBytes = static_cast<UINT64>(kNativeFrames) * kNativeDrawsPerFrame * kNativeCbStride;
    const UINT64 countsBytes = static_cast<UINT64>(kWarpCountsTotal) * 4;
    if (!make_buf(D3D12_HEAP_TYPE_UPLOAD, cbBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                  n.cbUpload) ||
        FAILED(n.cbUpload->Map(0, nullptr, reinterpret_cast<void**>(&n.cbMapped))) ||
        !make_buf(D3D12_HEAP_TYPE_DEFAULT, countsBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                  D3D12_RESOURCE_STATE_COMMON, n.countsBuf) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, countsBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                  n.countsZeroUpload)) {
        log_line("framegen: D3D12 native: constant/counts buffer creation failed");
        return false;
    }
    void* z = nullptr;
    if (SUCCEEDED(n.countsZeroUpload->Map(0, nullptr, &z)) && z) {
        std::memset(z, 0, static_cast<size_t>(countsBytes));
        n.countsZeroUpload->Unmap(0, nullptr);
    }
    for (UINT i = 0; i < kNativeFrames; ++i)
        if (!make_buf(D3D12_HEAP_TYPE_READBACK, countsBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                      n.countsReadback[i]))
            return false;
    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = kNativeFrames * 2;
    if (SUCCEEDED(device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&n.tsHeap))))
        make_buf(D3D12_HEAP_TYPE_READBACK, kNativeFrames * 2 * sizeof(UINT64), D3D12_RESOURCE_FLAG_NONE,
                 D3D12_RESOURCE_STATE_COPY_DEST, n.tsReadback);
    return true;
}

void write_srv_2d(ID3D12Device* device, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Texture2D.MipLevels = 1;
    if (res) {
        d.Format = fmt != DXGI_FORMAT_UNKNOWN ? fmt : srv_format(res->GetDesc().Format);
        device->CreateShaderResourceView(res, &d, dst);
    } else {
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        device->CreateShaderResourceView(nullptr, &d, dst);
    }
}

void write_counts_uav(ID3D12Device* device, ID3D12Resource* buf, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    d.Buffer.NumElements = kWarpCountsTotal;
    d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device->CreateUnorderedAccessView(buf, nullptr, &d, dst);
}

}  // namespace

void framegen_d3d12_configure(bool native) { fg12.wantNative.store(native, std::memory_order_release); }

bool framegen_d3d12_native_active() { return fg12.nativeReady.load(std::memory_order_acquire); }

void framegen_d3d12_mark_kept() {
    if (!framegen_d3d12_native_active())
        return;
    const OwnScope own;
    NativeD3D12& n = fg12.native;
    if (!n.gameQueue || !n.fence)
        return;
    const UINT64 v = n.fenceValue + 1;
    if (SUCCEEDED(n.gameQueue->Signal(n.fence.Get(), v))) {
        n.fenceValue = v;
        n.keptFence = v;
    }
}

bool framegen_d3d12_submitted_image12(XrSwapchain chain, ID3D12Resource** image, int64_t* format) {
    if (!framegen_d3d12_native_active() || chain == XR_NULL_HANDLE || !image || !format)
        return false;
    std::lock_guard guard(quad.mutex);
    if (chain != quad.outChain || quad.fgSubmitted >= quad.outImages.size() || quad.fgSubmittedFrame != endFrames)
        return false;
    *image = quad.outImages[quad.fgSubmitted];
    const DXGI_FORMAT f = (*image)->GetDesc().Format;
    *format = static_cast<int64_t>(is_typeless_colour(f) ? quad.format : f);
    return true;
}

bool framegen_d3d12_native_luma_orientation(int eye, XrTime previousRealTime, unsigned lumaW, unsigned lumaH,
                                            float (&orientation)[4]) {
    if (!framegen_d3d12_native_active() || eye < 0 || eye >= 2 || previousRealTime <= 0)
        return false;
    for (const NativeLuma& l : fg12.native.luma[eye])
        if (l.res && l.w == lumaW && l.h == lumaH && l.time == previousRealTime) {
            std::memcpy(orientation, l.orientation, sizeof(orientation));
            return true;
        }
    return false;
}

bool framegen_d3d12_native_hist_orientation(int eye, XrTime previousRealTime, float (&orientation)[4]) {
    if (!framegen_d3d12_native_active() || eye < 0 || eye >= 2 || previousRealTime <= 0)
        return false;
    const NativeHistFrame& prev = fg12.native.hist;
    if (prev.valid && prev.realTime == previousRealTime) {
        std::memcpy(orientation, prev.orientation[eye], sizeof(orientation));
        return true;
    }
    return false;
}

void framegen_d3d12_native_interp_reset() {
    if (!framegen_d3d12_native_active())
        return;
    fg12.native.hist.valid = false;
}

bool framegen_d3d12_native_interp_present(XrSwapchain chain, const NativeD3D12WarpEye* eyes, size_t eyeCount,
                                          bool canPresentInterp, uint32_t* countsOut, uint64_t countsSeqIn,
                                          bool& countsReady, uint64_t& countsSeqOut, double& slotGpuMs,
                                          int& outIndexUsed, int& frameIndexUsed) {
    countsReady = false;
    countsSeqOut = 0;
    slotGpuMs = -1.0;
    outIndexUsed = -1;
    frameIndexUsed = -1;
    if (!framegen_d3d12_native_active() || chain == XR_NULL_HANDLE || !eyes || eyeCount == 0 || eyeCount > 2)
        return false;
    const OwnScope own;
    NativeD3D12& n = fg12.native;
    native_retire_collect(n);

    ID3D12Resource* frameN = eyes[0].frameN;
    if (!frameN)
        return false;
    const D3D12_RESOURCE_DESC frameDesc = frameN->GetDesc();
    const unsigned frameW = static_cast<unsigned>(frameDesc.Width);
    const unsigned frameH = frameDesc.Height;
    const DXGI_FORMAT rtvFmt = static_cast<DXGI_FORMAT>(eyes[0].format);

    // Quarter-res distance per eye (1/4 each axis): keeps VRAM tiny (~6 MB/eye) while staying sharper than outer depth.
    unsigned distW[2] = {}, distH[2] = {};
    for (size_t i = 0; i < eyeCount; ++i) {
        const int ei = eyes[i].eye & 1;
        distW[ei] = std::max(1u, (eyes[i].lumaW + 1) / 2);
        distH[ei] = std::max(1u, (eyes[i].lumaH + 1) / 2);
    }

    bool prevValid = canPresentInterp && n.hist.valid && n.hist.color.res && n.hist.color.w == frameW &&
                     n.hist.color.h == frameH && n.hist.color.format == frameDesc.Format &&
                     eyes[0].previousRealTime > 0 && n.hist.realTime == eyes[0].previousRealTime;
    if (prevValid) {
        for (size_t i = 0; i < eyeCount; ++i) {
            const int ei = eyes[i].eye & 1;
            const NativeTex& pd = n.hist.dist[ei];
            if (!pd.res || pd.w != distW[ei] || pd.h != distH[ei]) {
                prevValid = false;
                break;
            }
        }
    }

    std::unique_lock lock(quad.mutex);
    if (chain != quad.outChain)
        return false;
    const int submittedIdx = quad.fgSubmitted < quad.outImages.size() ? static_cast<int>(quad.fgSubmitted) : -1;

    // Complete all fallible setup (PSO, fence wait, history/push allocations, command list reset) BEFORE acquiring
    // quad.outChain so a VRAM-guard fallback or OOM never acquires and releases an undrawn swapchain image.
    if (prevValid && (!n.interpPso || n.interpPsoFormat != rtvFmt)) {
        ComPtr<ID3D12PipelineState> made;
        if (!native_make_pso(n.device, n.rootSig.Get(), n.vsBlob.Get(), n.interpPsBlob.Get(), rtvFmt, made)) {
            fg12.acquireFailed = "native interp PSO creation failed";
            return false;
        }
        if (n.interpPso)
            n.retired.push_back({n.interpPso, n.fenceValue});
        n.interpPso = std::move(made);
        n.interpPsoFormat = rtvFmt;
    }

    const UINT slot = n.frameCursor % kNativeFrames;
    if (n.slotFence[slot] > 0 && !wait_native_fence(n, n.slotFence[slot], 200)) {
        fg12.acquireFailed = "native interp allocator fence timed out";
        return false;
    }
    n.slotRefs[slot].clear();
    if (n.countsPending[slot]) {
        n.countsPending[slot] = false;
        if (countsOut) {
            void* p = nullptr;
            D3D12_RANGE r{0, static_cast<SIZE_T>(kWarpCountsTotal) * 4};
            if (SUCCEEDED(n.countsReadback[slot]->Map(0, &r, &p)) && p) {
                std::memcpy(countsOut, p, static_cast<size_t>(kWarpCountsTotal) * 4);
                D3D12_RANGE none{0, 0};
                n.countsReadback[slot]->Unmap(0, &none);
                countsReady = true;
                countsSeqOut = n.countsSeq[slot];
            }
        }
    }
    if (n.tsPending[slot] && n.tsReadback && n.tsFreq > 0) {
        n.tsPending[slot] = false;
        void* p = nullptr;
        const SIZE_T off = static_cast<SIZE_T>(slot) * 2 * sizeof(UINT64);
        D3D12_RANGE r{off, off + 2 * sizeof(UINT64)};
        if (SUCCEEDED(n.tsReadback->Map(0, &r, &p)) && p) {
            UINT64 t[2] = {};
            std::memcpy(t, static_cast<const uint8_t*>(p) + off, sizeof(t));
            D3D12_RANGE none{0, 0};
            n.tsReadback->Unmap(0, &none);
            if (t[1] >= t[0]) {
                n.lastGpuMs = static_cast<double>(t[1] - t[0]) * 1000.0 / static_cast<double>(n.tsFreq);
                n.gpuSumMs += n.lastGpuMs;
                ++n.gpuSamples;
                slotGpuMs = n.lastGpuMs;
            }
        }
    }

    // Ensure single history color + quarter-res depth targets (and push maps when interpolating).
    if (!native_ensure_copy_tex(n, n.hist.color, frameW, frameH, frameDesc.Format)) {
        fg12.acquireFailed = "native interp history color allocation failed";
        return false;
    }
    for (size_t i = 0; i < eyeCount; ++i) {
        const int ei = eyes[i].eye & 1;
        if (!native_ensure_tex(n, n.hist.dist[ei], distW[ei], distH[ei], DXGI_FORMAT_R16_FLOAT)) {
            fg12.acquireFailed = "native interp history depth allocation failed";
            return false;
        }
        if (prevValid && !native_ensure_tex(n, n.push[ei], eyes[i].texW, eyes[i].texH, DXGI_FORMAT_R16G16_FLOAT)) {
            fg12.acquireFailed = "native interp outer push allocation failed";
            return false;
        }
    }

    if (FAILED(n.alloc[slot]->Reset()) || FAILED(n.cmdList->Reset(n.alloc[slot].Get(), nullptr))) {
        fg12.acquireFailed = "native interp command list reset failed";
        return false;
    }

    // Now acquire the output chain's next image (all fallible setup above has already succeeded).
    uint32_t outIndex = 0;
    ID3D12Resource* target = nullptr;
    bool acquiredOut = false;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (prevValid) {
        fg12.acquireFailed = nullptr;
        if (!quad.outPending.acquired && quad.outImages.size() >= 2 &&
            acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex,
                         "framegen: D3D12 native interp output wait") == XR_SUCCESS) {
            if (outIndex < quad.outImages.size() && outIndex != quad.fgSubmitted) {
                target = quad.outImages[outIndex];
                acquiredOut = true;
            } else {
                next.ReleaseSwapchainImage(quad.outChain, &release);
                fg12.acquireFailed = "the output's next image was frame N's";
                prevValid = false;
            }
        } else {
            fg12.acquireFailed = "the output's next image not to be had for interpolation";
            prevValid = false;
        }
    }
    const auto abort_out = [&]() {
        if (acquiredOut)
            next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    };

    D3D12_RESOURCE_STATES nextCountsState = n.countsState;
    D3D12_RESOURCE_STATES nextPushState[4] = {n.push[0].state, n.push[1].state, n.push[2].state, n.push[3].state};
    D3D12_RESOURCE_STATES nextHistColorState = n.hist.color.state;
    D3D12_RESOURCE_STATES nextHistDistState[2] = {n.hist.dist[0].state, n.hist.dist[1].state};

    ID3D12GraphicsCommandList* cl = n.cmdList.Get();
    if (n.tsHeap)
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);

    struct Tracked {
        ID3D12Resource* res;
        D3D12_RESOURCE_STATES state;
    };
    std::vector<Tracked> toRestore;
    std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
    std::vector<ComPtr<ID3D12Resource>> slotRefs;
    const auto retain = [&](ID3D12Resource* r) {
        if (!r)
            return;
        for (const ComPtr<ID3D12Resource>& existing : slotRefs)
            if (existing.Get() == r)
                return;
        slotRefs.emplace_back(r);
    };
    retain(frameN);
    retain(n.hist.color.res.Get());
    if (prevValid)
        retain(target);
    const auto add_input_barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES st) {
        if (!r)
            return;
        retain(r);
        if (!needs_psr_transition(st))
            return;
        for (const Tracked& t : toRestore)
            if (t.res == r)
                return;
        toRestore.push_back({r, st});
        preBarriers.push_back(make_barrier(r, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    };

    for (size_t i = 0; i < eyeCount; ++i) {
        const NativeD3D12WarpEye& e = eyes[i];
        add_input_barrier(e.depth, static_cast<D3D12_RESOURCE_STATES>(e.depthState));
        if (e.focus)
            add_input_barrier(e.focusDepth, static_cast<D3D12_RESOURCE_STATES>(e.focusDepthState));
        if (prevValid) {
            add_input_barrier(e.motion, static_cast<D3D12_RESOURCE_STATES>(e.motionState));
            if (e.focus)
                add_input_barrier(e.focusMotion, static_cast<D3D12_RESOURCE_STATES>(e.focusMotionState));
            add_input_barrier(e.reactive, static_cast<D3D12_RESOURCE_STATES>(e.reactiveState));
            add_input_barrier(e.focusReactive, static_cast<D3D12_RESOURCE_STATES>(e.focusReactiveState));
            add_input_barrier(e.glassOpaque, static_cast<D3D12_RESOURCE_STATES>(e.glassState));
            add_input_barrier(e.glassComposed, static_cast<D3D12_RESOURCE_STATES>(e.glassState));
            add_input_barrier(e.focusGlassOpaque, static_cast<D3D12_RESOURCE_STATES>(e.focusGlassState));
            add_input_barrier(e.focusGlassComposed, static_cast<D3D12_RESOURCE_STATES>(e.focusGlassState));
        }
    }
    if (prevValid) {
        preBarriers.push_back(make_barrier(frameN, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
        if (nextHistColorState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
            preBarriers.push_back(
                make_barrier(n.hist.color.res.Get(), nextHistColorState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
            nextHistColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        if (nextCountsState != D3D12_RESOURCE_STATE_COPY_DEST) {
            preBarriers.push_back(make_barrier(n.countsBuf.Get(), nextCountsState, D3D12_RESOURCE_STATE_COPY_DEST));
            nextCountsState = D3D12_RESOURCE_STATE_COPY_DEST;
        }
    }
    if (!preBarriers.empty())
        cl->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());

    if (prevValid) {
        cl->CopyBufferRegion(n.countsBuf.Get(), 0, n.countsZeroUpload.Get(), 0,
                             static_cast<UINT64>(kWarpCountsTotal) * 4);
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(n.countsBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cl->ResourceBarrier(1, &b);
        nextCountsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }

    ID3D12DescriptorHeap* heaps[] = {n.srvHeap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(n.rootSig.Get());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase = n.srvHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase = n.srvHeap->GetGPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase = n.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    UINT drawIdx = 0, rtvIdx = 0;
    bool overflow = false;

    const auto alloc_rtv = [&](ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE& out) {
        if (rtvIdx >= kNativeRtvsPerFrame) {
            overflow = true;
            return false;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvCpuBase;
        h.ptr += static_cast<SIZE_T>(slot * kNativeRtvsPerFrame + rtvIdx++) * n.rtvInc;
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = fmt;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        n.device->CreateRenderTargetView(res, &rd, h);
        out = h;
        return true;
    };
    const auto bind_draw = [&](const WarpConstants& c, ID3D12Resource* const (&srvs)[15],
                               const DXGI_FORMAT (&fmts)[15], bool bindCounts) {
        if (drawIdx >= kNativeDrawsPerFrame) {
            overflow = true;
            return false;
        }
        const UINT cbSlot = slot * kNativeDrawsPerFrame + drawIdx;
        const SIZE_T cbOff = static_cast<SIZE_T>(cbSlot) * kNativeCbStride;
        std::memcpy(n.cbMapped + cbOff, &c, sizeof(c));
        cl->SetGraphicsRootConstantBufferView(0, n.cbUpload->GetGPUVirtualAddress() + cbOff);
        const UINT descBase = slot * kNativeDescsPerFrame + drawIdx * kNativeDescsPerDraw;
        for (UINT s = 0; s < 15; ++s) {
            D3D12_CPU_DESCRIPTOR_HANDLE srvDst = srvCpuBase;
            srvDst.ptr += static_cast<SIZE_T>(descBase + s) * n.srvInc;
            write_srv_2d(n.device, srvs[s], fmts[s], srvDst);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpuBase;
        uavCpu.ptr += static_cast<SIZE_T>(descBase + 15) * n.srvInc;
        write_counts_uav(n.device, bindCounts ? n.countsBuf.Get() : nullptr, uavCpu);
        D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = srvGpuBase;
        srvGpu.ptr += static_cast<UINT64>(descBase) * n.srvInc;
        D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpuBase;
        uavGpu.ptr += static_cast<UINT64>(descBase + 15) * n.srvInc;
        cl->SetGraphicsRootDescriptorTable(1, srvGpu);
        cl->SetGraphicsRootDescriptorTable(2, uavGpu);
        ++drawIdx;
        return true;
    };
    const auto set_vp = [&](float x, float y, float w, float h) {
        D3D12_VIEWPORT vp{x, y, w, h, 0.0f, 1.0f};
        D3D12_RECT sc{static_cast<LONG>(x), static_cast<LONG>(y), static_cast<LONG>(x + w), static_cast<LONG>(y + h)};
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
    };

    // Step 1: When N-1 is in hist, run push + interp_ps reading frameN and hist (N-1) into target (N-0.5).
    D3D12_CPU_DESCRIPTOR_HANDLE outRtv{};
    if (prevValid)
        alloc_rtv(target, rtvFmt, outRtv);

    uint64_t eyesWarped = 0;
    if (prevValid) {
        for (size_t i = 0; i < eyeCount && !overflow; ++i) {
            const NativeD3D12WarpEye& e = eyes[i];
            const int ei = e.eye & 1;

            // Outer push pass
            if (nextPushState[ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(n.push[ei].res.Get(), nextPushState[ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->ResourceBarrier(1, &b);
                nextPushState[ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            {
                D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
                if (!alloc_rtv(n.push[ei].res.Get(), DXGI_FORMAT_R16G16_FLOAT, rtv))
                    break;
                cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                cl->SetPipelineState(n.pushPso.Get());
                set_vp(0, 0, static_cast<float>(e.texW), static_cast<float>(e.texH));
                ID3D12Resource* srvs[15] = {};
                DXGI_FORMAT fmts[15] = {};
                srvs[1] = e.motion;
                srvs[2] = e.depth;
                if (!bind_draw(e.pushOuter, srvs, fmts, false))
                    break;
                cl->DrawInstanced(3, 1, 0, 0);
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(n.push[ei].res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                cl->ResourceBarrier(1, &b);
                nextPushState[ei] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }

            // Focus push pass
            const bool hasFocus = e.focus && e.focusMotion && e.focusTexW && e.focusTexH &&
                                  native_ensure_tex(n, n.push[2 + ei], e.focusTexW, e.focusTexH, DXGI_FORMAT_R16G16_FLOAT);
            if (hasFocus) {
                if (n.push[2 + ei].state == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                    nextPushState[2 + ei] != D3D12_RESOURCE_STATE_RENDER_TARGET)
                    nextPushState[2 + ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
                if (nextPushState[2 + ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                    const D3D12_RESOURCE_BARRIER b =
                        make_barrier(n.push[2 + ei].res.Get(), nextPushState[2 + ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
                    cl->ResourceBarrier(1, &b);
                    nextPushState[2 + ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
                }
                D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
                if (!alloc_rtv(n.push[2 + ei].res.Get(), DXGI_FORMAT_R16G16_FLOAT, rtv))
                    break;
                cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                cl->SetPipelineState(n.pushPso.Get());
                set_vp(0, 0, static_cast<float>(e.focusTexW), static_cast<float>(e.focusTexH));
                ID3D12Resource* srvs[15] = {};
                DXGI_FORMAT fmts[15] = {};
                srvs[1] = e.focusMotion;
                srvs[2] = e.focusDepth;
                if (!bind_draw(e.pushFocus, srvs, fmts, false))
                    break;
                cl->DrawInstanced(3, 1, 0, 0);
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(n.push[2 + ei].res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                cl->ResourceBarrier(1, &b);
                nextPushState[2 + ei] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }

            // Bidirectional interpolation pass into target (N-0.5)
            {
                WarpConstants ic = e.warp;
                ic.hist[1] = static_cast<float>(distW[ei]);
                ic.hist[2] = static_cast<float>(distH[ei]);
                if (!hasFocus) {
                    ic.focus[0] = 0.0f;
                    ic.react[1] = 0.0f;
                    ic.glass[1] = 0.0f;
                }
                cl->OMSetRenderTargets(1, &outRtv, FALSE, nullptr);
                cl->SetPipelineState(n.interpPso.Get());
                set_vp(static_cast<float>(e.dstX), static_cast<float>(e.dstY), static_cast<float>(e.dstW),
                       static_cast<float>(e.dstH));
                ID3D12Resource* srvs[15] = {};
                DXGI_FORMAT fmts[15] = {};
                srvs[0] = e.frameN;
                fmts[0] = rtvFmt;
                srvs[1] = n.push[ei].res.Get();
                srvs[2] = e.depth;
                srvs[3] = hasFocus ? n.push[2 + ei].res.Get() : nullptr;
                srvs[4] = hasFocus ? e.focusDepth : nullptr;
                srvs[7] = e.reactive;
                srvs[8] = hasFocus ? e.focusReactive : nullptr;
                srvs[9] = e.glassOpaque;
                srvs[10] = e.glassComposed;
                srvs[11] = hasFocus ? e.focusGlassOpaque : nullptr;
                srvs[12] = hasFocus ? e.focusGlassComposed : nullptr;
                srvs[13] = n.hist.color.res.Get();
                fmts[13] = rtvFmt;
                srvs[14] = n.hist.dist[ei].res.Get();
                if (!bind_draw(ic, srvs, fmts, true))
                    break;
                cl->DrawInstanced(3, 1, 0, 0);
            }
            ++eyesWarped;
        }
    }

    // Step 2: Update single history color + quarter-res depth in-place with real frame N (used by held slot + next N-1).
    if (!overflow) {
        std::vector<D3D12_RESOURCE_BARRIER> copyPre;
        copyPre.push_back(make_barrier(frameN,
                                       prevValid ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                                                 : D3D12_RESOURCE_STATE_RENDER_TARGET,
                                       D3D12_RESOURCE_STATE_COPY_SOURCE));
        if (nextHistColorState != D3D12_RESOURCE_STATE_COPY_DEST) {
            copyPre.push_back(
                make_barrier(n.hist.color.res.Get(), nextHistColorState, D3D12_RESOURCE_STATE_COPY_DEST));
            nextHistColorState = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        cl->ResourceBarrier(static_cast<UINT>(copyPre.size()), copyPre.data());
        cl->CopyResource(n.hist.color.res.Get(), frameN);
        D3D12_RESOURCE_BARRIER copyPost[2] = {
            make_barrier(n.hist.color.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(frameN, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
        nextHistColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cl->ResourceBarrier(2, copyPost);

        for (size_t i = 0; i < eyeCount && !overflow; ++i) {
            const NativeD3D12WarpEye& e = eyes[i];
            const int ei = e.eye & 1;
            NativeTex& dt = n.hist.dist[ei];
            if (nextHistDistState[ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(dt.res.Get(), nextHistDistState[ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->ResourceBarrier(1, &b);
                nextHistDistState[ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
            if (!alloc_rtv(dt.res.Get(), DXGI_FORMAT_R16_FLOAT, rtv))
                break;
            WarpConstants dc = e.warp;
            dc.hist[1] = static_cast<float>(distW[ei]);
            dc.hist[2] = static_cast<float>(distH[ei]);
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(n.distPso.Get());
            set_vp(0, 0, static_cast<float>(distW[ei]), static_cast<float>(distH[ei]));
            ID3D12Resource* srvs[15] = {};
            DXGI_FORMAT fmts[15] = {};
            srvs[2] = e.depth;
            srvs[4] = e.focus ? e.focusDepth : nullptr;
            if (!bind_draw(dc, srvs, fmts, false))
                break;
            cl->DrawInstanced(3, 1, 0, 0);
            const D3D12_RESOURCE_BARRIER b =
                make_barrier(dt.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
            nextHistDistState[ei] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
    }

    if (overflow) {
        cl->Close();
        fg12.acquireFailed = "native interp draw or RTV descriptor budget exceeded";
        return abort_out();
    }

    std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
    if (prevValid) {
        postBarriers.push_back(
            make_barrier(n.countsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE));
        nextCountsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    for (const Tracked& t : toRestore)
        postBarriers.push_back(make_barrier(t.res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, t.state));
    if (!postBarriers.empty())
        cl->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
    if (prevValid)
        cl->CopyBufferRegion(n.countsReadback[slot].Get(), 0, n.countsBuf.Get(), 0,
                             static_cast<UINT64>(kWarpCountsTotal) * 4);

    if (n.tsHeap && n.tsReadback) {
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        cl->ResolveQueryData(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, n.tsReadback.Get(),
                             static_cast<UINT64>(slot) * 2 * sizeof(UINT64));
    }
    if (FAILED(cl->Close())) {
        fg12.acquireFailed = "native interp command list close failed";
        return abort_out();
    }

    n.countsState = nextCountsState;
    for (int i = 0; i < 4; ++i)
        n.push[i].state = nextPushState[i];
    n.hist.color.state = nextHistColorState;
    n.hist.dist[0].state = nextHistDistState[0];
    n.hist.dist[1].state = nextHistDistState[1];
    n.hist.realTime = eyes[0].realTime;
    for (size_t i = 0; i < eyeCount; ++i)
        std::memcpy(n.hist.orientation[eyes[i].eye & 1], eyes[i].orientation, sizeof(eyes[i].orientation));
    n.hist.valid = true;

    if (prevValid) {
        n.countsPending[slot] = true;
        n.countsSeq[slot] = countsSeqIn;
    }
    if (n.tsHeap && n.tsReadback)
        n.tsPending[slot] = true;
    n.slotRefs[slot] = std::move(slotRefs);
    ++n.frameCursor;

    if (n.keptFence > 0)
        n.warpQueue->Wait(n.fence.Get(), n.keptFence);
    ID3D12CommandList* lists[] = {cl};
    n.warpQueue->ExecuteCommandLists(1, lists);
    const UINT64 doneVal = n.fenceValue + 1;
    if (SUCCEEDED(n.warpQueue->Signal(n.fence.Get(), doneVal))) {
        n.fenceValue = doneVal;
        n.slotFence[slot] = doneVal;
        quad.queue->Wait(n.fence.Get(), doneVal);
    } else {
        n.slotFence[slot] = 0;
    }

    if (prevValid) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.warped += eyesWarped;
        ++fg12.ranSlots;
        ++fg12.inPlaceSlots;
        outIndexUsed = static_cast<int>(outIndex);
        frameIndexUsed = submittedIdx;
        return true;
    }
    return false;
}

bool framegen_d3d12_native_present_held(XrSwapchain chain, double& slotGpuMs, int& outIndexUsed) {
    slotGpuMs = -1.0;
    outIndexUsed = -1;
    if (!framegen_d3d12_native_active() || chain == XR_NULL_HANDLE)
        return false;
    const OwnScope own;
    NativeD3D12& n = fg12.native;
    native_retire_collect(n);

    NativeHistFrame& cur = n.hist;
    if (!cur.valid || !cur.color.res)
        return false;

    std::unique_lock lock(quad.mutex);
    if (chain != quad.outChain || quad.outPending.acquired || quad.outImages.size() < 2)
        return false;
    uint32_t outIndex = 0;
    if (acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex,
                     "framegen: D3D12 native held frame wait") != XR_SUCCESS)
        return false;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (outIndex >= quad.outImages.size()) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }
    ID3D12Resource* target = quad.outImages[outIndex];
    const D3D12_RESOURCE_DESC td = target->GetDesc();
    if (td.Width != cur.color.w || td.Height != cur.color.h || td.Format != cur.color.format) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }

    const UINT slot = n.frameCursor % kNativeFrames;
    if (n.slotFence[slot] > 0 && !wait_native_fence(n, n.slotFence[slot], 200)) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }
    n.slotRefs[slot].clear();
    if (n.tsPending[slot] && n.tsReadback && n.tsFreq > 0) {
        n.tsPending[slot] = false;
        void* p = nullptr;
        const SIZE_T off = static_cast<SIZE_T>(slot) * 2 * sizeof(UINT64);
        D3D12_RANGE r{off, off + 2 * sizeof(UINT64)};
        if (SUCCEEDED(n.tsReadback->Map(0, &r, &p)) && p) {
            UINT64 t[2] = {};
            std::memcpy(t, static_cast<const uint8_t*>(p) + off, sizeof(t));
            D3D12_RANGE none{0, 0};
            n.tsReadback->Unmap(0, &none);
            if (t[1] >= t[0]) {
                n.lastGpuMs = static_cast<double>(t[1] - t[0]) * 1000.0 / static_cast<double>(n.tsFreq);
                n.gpuSumMs += n.lastGpuMs;
                ++n.gpuSamples;
                slotGpuMs = n.lastGpuMs;
            }
        }
    }

    if (FAILED(n.alloc[slot]->Reset()) || FAILED(n.cmdList->Reset(n.alloc[slot].Get(), nullptr))) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }
    ID3D12GraphicsCommandList* cl = n.cmdList.Get();
    if (n.tsHeap)
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);

    D3D12_RESOURCE_BARRIER pre[2] = {};
    UINT preN = 0;
    pre[preN++] = make_barrier(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    if (cur.color.state != D3D12_RESOURCE_STATE_COPY_SOURCE)
        pre[preN++] = make_barrier(cur.color.res.Get(), cur.color.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->ResourceBarrier(preN, pre);

    cl->CopyResource(target, cur.color.res.Get());

    D3D12_RESOURCE_BARRIER post[2] = {
        make_barrier(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
        make_barrier(cur.color.res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
    cl->ResourceBarrier(2, post);

    if (n.tsHeap && n.tsReadback) {
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        cl->ResolveQueryData(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, n.tsReadback.Get(),
                             static_cast<UINT64>(slot) * 2 * sizeof(UINT64));
    }
    if (FAILED(cl->Close())) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }

    cur.color.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (n.tsHeap && n.tsReadback)
        n.tsPending[slot] = true;
    n.slotRefs[slot].emplace_back(target);
    n.slotRefs[slot].emplace_back(cur.color.res.Get());
    ++n.frameCursor;

    ID3D12CommandList* lists[] = {cl};
    n.warpQueue->ExecuteCommandLists(1, lists);
    const UINT64 doneVal = n.fenceValue + 1;
    if (SUCCEEDED(n.warpQueue->Signal(n.fence.Get(), doneVal))) {
        n.fenceValue = doneVal;
        n.slotFence[slot] = doneVal;
        quad.queue->Wait(n.fence.Get(), doneVal);
    } else {
        n.slotFence[slot] = 0;
    }

    next.ReleaseSwapchainImage(quad.outChain, &release);
    ++fg12.copied;
    outIndexUsed = static_cast<int>(outIndex);
    return true;
}

bool framegen_d3d12_native_warp_slot(XrSwapchain chain, const NativeD3D12WarpEye* eyes, size_t eyeCount,
                                     uint32_t* countsOut, uint64_t countsSeqIn, bool& countsReady,
                                     uint64_t& countsSeqOut, double& slotGpuMs, int& outIndexUsed,
                                     int& frameIndexUsed) {
    countsReady = false;
    countsSeqOut = 0;
    slotGpuMs = -1.0;
    outIndexUsed = -1;
    frameIndexUsed = -1;
    if (!framegen_d3d12_native_active() || chain == XR_NULL_HANDLE || !eyes || eyeCount == 0 || eyeCount > 2)
        return false;
    const OwnScope own;
    NativeD3D12& n = fg12.native;
    native_retire_collect(n);

    // Acquire the output chain's next image under quad.mutex (never frame N's own).
    std::unique_lock lock(quad.mutex);
    if (chain != quad.outChain)
        return false;
    fg12.acquireFailed = nullptr;
    if (quad.outPending.acquired || quad.outImages.size() < 2) {
        fg12.acquireFailed = quad.outPending.acquired ? "the output's image left out by a timed-out wait"
                                                      : "an output chain of one image";
        return false;
    }
    uint32_t outIndex = 0;
    if (acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex,
                     "framegen: D3D12 native output image wait") != XR_SUCCESS) {
        fg12.acquireFailed = "the output's next image not to be had (its wait timed out or failed)";
        return false;
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (outIndex >= quad.outImages.size() || outIndex == quad.fgSubmitted) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "the output's next image was frame N's";
        return false;
    }
    ID3D12Resource* target = quad.outImages[outIndex];
    const int submittedIdx = quad.fgSubmitted < quad.outImages.size() ? static_cast<int>(quad.fgSubmitted) : -1;
    const DXGI_FORMAT rtvFmt = static_cast<DXGI_FORMAT>(eyes[0].format);
    if (!n.warpPso || n.warpPsoFormat != rtvFmt) {
        ComPtr<ID3D12PipelineState> made;
        if (!native_make_pso(n.device, n.rootSig.Get(), n.vsBlob.Get(), n.psBlob.Get(), rtvFmt, made)) {
            next.ReleaseSwapchainImage(quad.outChain, &release);
            fg12.acquireFailed = "native warp PSO creation failed";
            return false;
        }
        if (n.warpPso)
            n.retired.push_back({n.warpPso, n.fenceValue});
        n.warpPso = std::move(made);
        n.warpPsoFormat = rtvFmt;
    }

    const UINT slot = n.frameCursor % kNativeFrames;
    if (n.slotFence[slot] > 0 && !wait_native_fence(n, n.slotFence[slot], 200)) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "native warp allocator fence timed out";
        return false;
    }
    // Previous submission on this slot has completed on the GPU: drop its retained resources and read back results.
    n.slotRefs[slot].clear();
    if (n.countsPending[slot]) {
        n.countsPending[slot] = false;
        if (countsOut) {
            void* p = nullptr;
            D3D12_RANGE r{0, static_cast<SIZE_T>(kWarpCountsTotal) * 4};
            if (SUCCEEDED(n.countsReadback[slot]->Map(0, &r, &p)) && p) {
                std::memcpy(countsOut, p, static_cast<size_t>(kWarpCountsTotal) * 4);
                D3D12_RANGE none{0, 0};
                n.countsReadback[slot]->Unmap(0, &none);
                countsReady = true;
                countsSeqOut = n.countsSeq[slot];
            }
        }
    }
    if (n.tsPending[slot] && n.tsReadback && n.tsFreq > 0) {
        n.tsPending[slot] = false;
        void* p = nullptr;
        const SIZE_T off = static_cast<SIZE_T>(slot) * 2 * sizeof(UINT64);
        D3D12_RANGE r{off, off + 2 * sizeof(UINT64)};
        if (SUCCEEDED(n.tsReadback->Map(0, &r, &p)) && p) {
            UINT64 t[2] = {};
            std::memcpy(t, static_cast<const uint8_t*>(p) + off, sizeof(t));
            D3D12_RANGE none{0, 0};
            n.tsReadback->Unmap(0, &none);
            if (t[1] >= t[0]) {
                n.lastGpuMs = static_cast<double>(t[1] - t[0]) * 1000.0 / static_cast<double>(n.tsFreq);
                n.gpuSumMs += n.lastGpuMs;
                ++n.gpuSamples;
                slotGpuMs = n.lastGpuMs;
            }
        }
    }

    // Ensure every eye's outer push map exists before recording any barriers or draws, so an allocation failure
    // aborts the whole slot cleanly instead of leaving partial/stale output in target.
    for (size_t i = 0; i < eyeCount; ++i) {
        const int ei = eyes[i].eye & 1;
        if (!native_ensure_tex(n, n.push[ei], eyes[i].texW, eyes[i].texH, DXGI_FORMAT_R16G16_FLOAT)) {
            next.ReleaseSwapchainImage(quad.outChain, &release);
            fg12.acquireFailed = "native outer push map allocation failed";
            return false;
        }
    }

    if (FAILED(n.alloc[slot]->Reset()) || FAILED(n.cmdList->Reset(n.alloc[slot].Get(), nullptr))) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "native command list reset failed";
        return false;
    }

    // Snapshot mutable CPU state tracking; commit to `n` only after cl->Close() succeeds.
    D3D12_RESOURCE_STATES nextCountsState = n.countsState;
    D3D12_RESOURCE_STATES nextPushState[4] = {n.push[0].state, n.push[1].state, n.push[2].state, n.push[3].state};
    D3D12_RESOURCE_STATES nextLumaState[2][2] = {{n.luma[0][0].state, n.luma[0][1].state},
                                                 {n.luma[1][0].state, n.luma[1][1].state}};
    struct LumaUpdate {
        bool valid = false;
        int idx = 0;
        XrTime time = 0;
        float orientation[4] = {};
    } lumaUpdates[2];

    ID3D12GraphicsCommandList* cl = n.cmdList.Get();
    if (n.tsHeap)
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);

    // Collect deduplicated pre/post barriers for frame N and any game input whose declared state lacks PIXEL_SHADER_RESOURCE.
    struct Tracked {
        ID3D12Resource* res;
        D3D12_RESOURCE_STATES state;
    };
    std::vector<Tracked> toRestore;
    std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
    std::vector<ComPtr<ID3D12Resource>> slotRefs;
    const auto retain = [&](ID3D12Resource* r) {
        if (!r)
            return;
        for (const ComPtr<ID3D12Resource>& existing : slotRefs)
            if (existing.Get() == r)
                return;
        slotRefs.emplace_back(r);
    };
    retain(target);
    const auto add_input_barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES st) {
        if (!r)
            return;
        retain(r);
        if (!needs_psr_transition(st))
            return;
        for (const Tracked& t : toRestore)
            if (t.res == r)
                return;
        toRestore.push_back({r, st});
        preBarriers.push_back(make_barrier(r, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    };
    for (size_t i = 0; i < eyeCount; ++i) {
        const NativeD3D12WarpEye& e = eyes[i];
        add_input_barrier(e.frameN, D3D12_RESOURCE_STATE_RENDER_TARGET);
        add_input_barrier(e.motion, static_cast<D3D12_RESOURCE_STATES>(e.motionState));
        add_input_barrier(e.depth, static_cast<D3D12_RESOURCE_STATES>(e.depthState));
        if (e.focus) {
            add_input_barrier(e.focusMotion, static_cast<D3D12_RESOURCE_STATES>(e.focusMotionState));
            add_input_barrier(e.focusDepth, static_cast<D3D12_RESOURCE_STATES>(e.focusDepthState));
        }
        add_input_barrier(e.reactive, static_cast<D3D12_RESOURCE_STATES>(e.reactiveState));
        add_input_barrier(e.focusReactive, static_cast<D3D12_RESOURCE_STATES>(e.focusReactiveState));
        add_input_barrier(e.glassOpaque, static_cast<D3D12_RESOURCE_STATES>(e.glassState));
        add_input_barrier(e.glassComposed, static_cast<D3D12_RESOURCE_STATES>(e.glassState));
        add_input_barrier(e.focusGlassOpaque, static_cast<D3D12_RESOURCE_STATES>(e.focusGlassState));
        add_input_barrier(e.focusGlassComposed, static_cast<D3D12_RESOURCE_STATES>(e.focusGlassState));
    }
    if (nextCountsState != D3D12_RESOURCE_STATE_COPY_DEST) {
        preBarriers.push_back(make_barrier(n.countsBuf.Get(), nextCountsState, D3D12_RESOURCE_STATE_COPY_DEST));
        nextCountsState = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (!preBarriers.empty())
        cl->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());

    // Zero counts UAV via copy from zeroed upload buffer, then transition to UNORDERED_ACCESS.
    cl->CopyBufferRegion(n.countsBuf.Get(), 0, n.countsZeroUpload.Get(), 0, static_cast<UINT64>(kWarpCountsTotal) * 4);
    {
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(n.countsBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cl->ResourceBarrier(1, &b);
        nextCountsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }

    ID3D12DescriptorHeap* heaps[] = {n.srvHeap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(n.rootSig.Get());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase = n.srvHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase = n.srvHeap->GetGPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase = n.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    UINT drawIdx = 0, rtvIdx = 0;
    bool overflow = false;

    const auto alloc_rtv = [&](ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE& out) {
        if (rtvIdx >= kNativeRtvsPerFrame) {
            overflow = true;
            return false;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvCpuBase;
        h.ptr += static_cast<SIZE_T>(slot * kNativeRtvsPerFrame + rtvIdx++) * n.rtvInc;
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = fmt;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        n.device->CreateRenderTargetView(res, &rd, h);
        out = h;
        return true;
    };
    const auto bind_draw = [&](const WarpConstants& c, ID3D12Resource* const (&srvs)[15],
                               const DXGI_FORMAT (&fmts)[15], bool bindCounts) {
        if (drawIdx >= kNativeDrawsPerFrame) {
            overflow = true;
            return false;
        }
        const UINT cbSlot = slot * kNativeDrawsPerFrame + drawIdx;
        const SIZE_T cbOff = static_cast<SIZE_T>(cbSlot) * kNativeCbStride;
        std::memcpy(n.cbMapped + cbOff, &c, sizeof(c));
        cl->SetGraphicsRootConstantBufferView(0, n.cbUpload->GetGPUVirtualAddress() + cbOff);
        const UINT descBase = slot * kNativeDescsPerFrame + drawIdx * kNativeDescsPerDraw;
        for (UINT s = 0; s < 15; ++s) {
            D3D12_CPU_DESCRIPTOR_HANDLE srvDst = srvCpuBase;
            srvDst.ptr += static_cast<SIZE_T>(descBase + s) * n.srvInc;
            write_srv_2d(n.device, srvs[s], fmts[s], srvDst);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpuBase;
        uavCpu.ptr += static_cast<SIZE_T>(descBase + 15) * n.srvInc;
        write_counts_uav(n.device, bindCounts ? n.countsBuf.Get() : nullptr, uavCpu);
        D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = srvGpuBase;
        srvGpu.ptr += static_cast<UINT64>(descBase) * n.srvInc;
        D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpuBase;
        uavGpu.ptr += static_cast<UINT64>(descBase + 15) * n.srvInc;
        cl->SetGraphicsRootDescriptorTable(1, srvGpu);
        cl->SetGraphicsRootDescriptorTable(2, uavGpu);
        ++drawIdx;
        return true;
    };
    const auto set_vp = [&](float x, float y, float w, float h) {
        D3D12_VIEWPORT vp{x, y, w, h, 0.0f, 1.0f};
        D3D12_RECT sc{static_cast<LONG>(x), static_cast<LONG>(y), static_cast<LONG>(x + w), static_cast<LONG>(y + h)};
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
    };

    D3D12_CPU_DESCRIPTOR_HANDLE outRtv{};
    alloc_rtv(target, rtvFmt, outRtv);

    uint64_t eyesWarped = 0;
    for (size_t i = 0; i < eyeCount && !overflow; ++i) {
        const NativeD3D12WarpEye& e = eyes[i];
        const int ei = e.eye & 1;
        if (nextPushState[ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            const D3D12_RESOURCE_BARRIER b =
                make_barrier(n.push[ei].res.Get(), nextPushState[ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
            cl->ResourceBarrier(1, &b);
            nextPushState[ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        // Outer push pass
        {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
            if (!alloc_rtv(n.push[ei].res.Get(), DXGI_FORMAT_R16G16_FLOAT, rtv))
                break;
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(n.pushPso.Get());
            set_vp(0, 0, static_cast<float>(e.texW), static_cast<float>(e.texH));
            ID3D12Resource* srvs[15] = {};
            DXGI_FORMAT fmts[15] = {};
            srvs[1] = e.motion;
            srvs[2] = e.depth;
            if (!bind_draw(e.pushOuter, srvs, fmts, false))
                break;
            cl->DrawInstanced(3, 1, 0, 0);
            const D3D12_RESOURCE_BARRIER b =
                make_barrier(n.push[ei].res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
            nextPushState[ei] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        // Focus push pass
        const bool hasFocus = e.focus && e.focusMotion && e.focusTexW && e.focusTexH &&
                              native_ensure_tex(n, n.push[2 + ei], e.focusTexW, e.focusTexH, DXGI_FORMAT_R16G16_FLOAT);
        if (hasFocus) {
            // Re-sync local snapshot if native_ensure_tex just created a fresh texture (starts in RENDER_TARGET).
            if (n.push[2 + ei].state == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                nextPushState[2 + ei] != D3D12_RESOURCE_STATE_RENDER_TARGET)
                nextPushState[2 + ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (nextPushState[2 + ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(n.push[2 + ei].res.Get(), nextPushState[2 + ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->ResourceBarrier(1, &b);
                nextPushState[2 + ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
            if (!alloc_rtv(n.push[2 + ei].res.Get(), DXGI_FORMAT_R16G16_FLOAT, rtv))
                break;
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(n.pushPso.Get());
            set_vp(0, 0, static_cast<float>(e.focusTexW), static_cast<float>(e.focusTexH));
            ID3D12Resource* srvs[15] = {};
            DXGI_FORMAT fmts[15] = {};
            srvs[1] = e.focusMotion;
            srvs[2] = e.focusDepth;
            if (!bind_draw(e.pushFocus, srvs, fmts, false))
                break;
            cl->DrawInstanced(3, 1, 0, 0);
            const D3D12_RESOURCE_BARRIER b =
                make_barrier(n.push[2 + ei].res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
            nextPushState[2 + ei] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        // Previous real frame's luma for colour check
        int beforeLuma = -1;
        for (int k = 0; k < 2; ++k) {
            const NativeLuma& l = n.luma[ei][k];
            if (l.res && l.w == e.lumaW && l.h == e.lumaH && e.previousRealTime > 0 && l.time == e.previousRealTime)
                beforeLuma = k;
        }
        // Main warp pass directly into quad.outImages[outIndex]
        {
            cl->OMSetRenderTargets(1, &outRtv, FALSE, nullptr);
            cl->SetPipelineState(n.warpPso.Get());
            set_vp(static_cast<float>(e.dstX), static_cast<float>(e.dstY), static_cast<float>(e.dstW),
                   static_cast<float>(e.dstH));
            ID3D12Resource* srvs[15] = {};
            DXGI_FORMAT fmts[15] = {};
            srvs[0] = e.frameN;
            fmts[0] = rtvFmt;
            srvs[1] = n.push[ei].res.Get();
            srvs[2] = e.depth;
            srvs[3] = hasFocus ? n.push[2 + ei].res.Get() : nullptr;
            srvs[4] = hasFocus ? e.focusDepth : nullptr;
            srvs[5] = beforeLuma >= 0 ? n.luma[ei][beforeLuma].res.Get() : nullptr;
            srvs[7] = e.reactive;
            srvs[8] = hasFocus ? e.focusReactive : nullptr;
            srvs[9] = e.glassOpaque;
            srvs[10] = e.glassComposed;
            srvs[11] = hasFocus ? e.focusGlassOpaque : nullptr;
            srvs[12] = hasFocus ? e.focusGlassComposed : nullptr;
            if (!bind_draw(e.warp, srvs, fmts, true))
                break;
            cl->DrawInstanced(3, 1, 0, 0);
        }
        // Update luma history once per real frame
        bool lumaKept = false;
        for (const NativeLuma& l : n.luma[ei])
            lumaKept = lumaKept || (l.res && l.time == e.realTime && l.w == e.lumaW && l.h == e.lumaH);
        if (!lumaKept && e.realTime > 0 && e.lumaW && e.lumaH) {
            const int lumaIdx = beforeLuma == 0 ? 1 : 0;
            NativeLuma& l = n.luma[ei][lumaIdx];
            if (native_ensure_tex(n, l, e.lumaW, e.lumaH, DXGI_FORMAT_R16_FLOAT)) {
                if (l.state == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                    nextLumaState[ei][lumaIdx] != D3D12_RESOURCE_STATE_RENDER_TARGET)
                    nextLumaState[ei][lumaIdx] = D3D12_RESOURCE_STATE_RENDER_TARGET;
                if (nextLumaState[ei][lumaIdx] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                    const D3D12_RESOURCE_BARRIER b =
                        make_barrier(l.res.Get(), nextLumaState[ei][lumaIdx], D3D12_RESOURCE_STATE_RENDER_TARGET);
                    cl->ResourceBarrier(1, &b);
                    nextLumaState[ei][lumaIdx] = D3D12_RESOURCE_STATE_RENDER_TARGET;
                }
                D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
                if (!alloc_rtv(l.res.Get(), DXGI_FORMAT_R16_FLOAT, rtv))
                    break;
                cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                cl->SetPipelineState(n.lumaPso.Get());
                set_vp(0, 0, static_cast<float>(e.lumaW), static_cast<float>(e.lumaH));
                ID3D12Resource* srvs[15] = {};
                DXGI_FORMAT fmts[15] = {};
                srvs[0] = e.frameN;
                fmts[0] = rtvFmt;
                if (!bind_draw(e.warp, srvs, fmts, false))
                    break;
                cl->DrawInstanced(3, 1, 0, 0);
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(l.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                cl->ResourceBarrier(1, &b);
                nextLumaState[ei][lumaIdx] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                lumaUpdates[ei].valid = true;
                lumaUpdates[ei].idx = lumaIdx;
                lumaUpdates[ei].time = e.realTime;
                std::memcpy(lumaUpdates[ei].orientation, e.orientation, sizeof(e.orientation));
            }
        }
        ++eyesWarped;
    }

    if (overflow) {
        cl->Close();
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "native draw or RTV descriptor budget exceeded";
        return false;
    }

    // Copy counts to readback buffer and restore every transitioned input + frameN.
    std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
    postBarriers.push_back(
        make_barrier(n.countsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE));
    nextCountsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    for (const Tracked& t : toRestore)
        postBarriers.push_back(make_barrier(t.res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, t.state));
    cl->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
    cl->CopyBufferRegion(n.countsReadback[slot].Get(), 0, n.countsBuf.Get(), 0,
                         static_cast<UINT64>(kWarpCountsTotal) * 4);

    if (n.tsHeap && n.tsReadback) {
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        cl->ResolveQueryData(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, n.tsReadback.Get(),
                             static_cast<UINT64>(slot) * 2 * sizeof(UINT64));
    }
    if (FAILED(cl->Close())) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "native command list close failed";
        return false;
    }

    // Commit state tracking and in-flight resource refs only now that the command list is closed and will execute.
    n.countsState = nextCountsState;
    for (int i = 0; i < 4; ++i)
        n.push[i].state = nextPushState[i];
    for (int ei = 0; ei < 2; ++ei) {
        for (int k = 0; k < 2; ++k)
            n.luma[ei][k].state = nextLumaState[ei][k];
        if (lumaUpdates[ei].valid) {
            NativeLuma& l = n.luma[ei][lumaUpdates[ei].idx];
            l.time = lumaUpdates[ei].time;
            std::memcpy(l.orientation, lumaUpdates[ei].orientation, sizeof(l.orientation));
        }
    }
    n.countsPending[slot] = true;
    n.countsSeq[slot] = countsSeqIn;
    if (n.tsHeap && n.tsReadback)
        n.tsPending[slot] = true;
    n.slotRefs[slot] = std::move(slotRefs);
    ++n.frameCursor;

    // Cross-queue fence sync: warpQueue waits for frame N on quad.queue, executes warp, signals done; quad.queue waits
    // before ReleaseSwapchainImage so OpenXR's presenting queue sees the finished generated image with zero hazard.
    if (n.keptFence > 0)
        n.warpQueue->Wait(n.fence.Get(), n.keptFence);
    ID3D12CommandList* lists[] = {cl};
    n.warpQueue->ExecuteCommandLists(1, lists);
    const UINT64 doneVal = n.fenceValue + 1;
    if (SUCCEEDED(n.warpQueue->Signal(n.fence.Get(), doneVal))) {
        n.fenceValue = doneVal;
        n.slotFence[slot] = doneVal;
        quad.queue->Wait(n.fence.Get(), doneVal);
    } else {
        n.slotFence[slot] = 0;
    }

    next.ReleaseSwapchainImage(quad.outChain, &release);
    fg12.warped += eyesWarped;
    ++fg12.ranSlots;
    ++fg12.inPlaceSlots;
    outIndexUsed = static_cast<int>(outIndex);
    frameIndexUsed = submittedIdx;
    return true;
}

bool framegen_d3d12_native_selftest() {
    ComPtr<ID3DBlob> vs, ps, pushPs, lumaPs, distPs, interpPs;
    const bool shadersOk = native_compile("vs", "vs_5_0", vs) && native_compile("ps", "ps_5_0", ps) &&
                           native_compile("push_ps", "ps_5_0", pushPs) && native_compile("luma_ps", "ps_5_0", lumaPs) &&
                           native_compile_interp("dist_ps", "ps_5_0", distPs) &&
                           native_compile_interp("interp_ps", "ps_5_0", interpPs);
    const bool barriersOk = needs_psr_transition(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
                            needs_psr_transition(D3D12_RESOURCE_STATE_RENDER_TARGET) &&
                            !needs_psr_transition(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) &&
                            !needs_psr_transition(static_cast<D3D12_RESOURCE_STATES>(
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    return shadersOk && barriersOk && sizeof(WarpConstants) <= kNativeCbStride;
}

// The WARP self-tests' wait: until the GPU is done with the list, in slices (never on after a timed-out wait: the
// next scene resets the allocator and rewrites the buffers the list still reads, a fault on WARP's own thread).
// False only for a removed device (its work is gone).
namespace {
std::atomic<DWORD> selftestSliceMs{5000};
std::atomic<uint32_t> selftestPastSlice{0};
bool selftest_wait(NativeD3D12& n, ID3D12Device* device, UINT64 val, const char* gate) {
    const ULONGLONG start = GetTickCount64();
    uint32_t slices = 0;
    while (!wait_native_fence(n, val, selftestSliceMs.load())) {
        if (device->GetDeviceRemovedReason() != S_OK) {
            logf("framegen %s WARP gate: the device removed while waiting for fence %llu: stopped", gate,
                 static_cast<unsigned long long>(val));
            return false;
        }
        ++slices;
    }
    if (slices) {
        selftestPastSlice.fetch_add(1);
        logf(
            "framegen %s WARP gate: fence %llu done after %llu ms, past %u wait(s) of %lu ms: waited on, nothing "
            "reused in flight",
            gate, static_cast<unsigned long long>(val), GetTickCount64() - start, slices, selftestSliceMs.load());
    }
    return true;
}
}  // namespace

bool framegen_d3d12_fence_wait_selftest(bool& stale, bool& waited) {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warpAdapter;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))) ||
        FAILED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return false;
    NativeD3D12 n{};
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&n.fence)))) return false;
    n.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // Value 1 timed out, then reached (its late signal left on the event), then value 2 reached 150 ms into its wait.
    const bool first = wait_native_fence(n, 1, 0);
    n.fence->Signal(1);
    stale = WaitForSingleObject(n.fenceEvent, 0) == WAIT_OBJECT_0;
    if (stale) SetEvent(n.fenceEvent);  // (put back: the next wait meets it as a game's frame would)
    ID3D12Fence* f = n.fence.Get();
    std::thread late([f] {
        Sleep(150);
        f->Signal(2);
    });
    waited = wait_native_fence(n, 2, 2000);
    late.join();
    CloseHandle(n.fenceEvent);
    return !first;
}

bool framegen_d3d12_native_shutdown_selftest(bool keepOnTimeout, NativeShutdownSelftest& out) {
    out = {};
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warpAdapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> blocker;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))) ||
        FAILED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&blocker))))
        return false;
    const auto others = [](IUnknown* p) {
        p->AddRef();
        return static_cast<int>(p->Release()) - 1;
    };
    // A session whose last work waits for `blocker`: its end can't see that work done.
    const auto start_held = [&](NativeD3D12& n) {
        if (!native_init(n, device.Get(), nullptr)) return false;
        n.warpQueue->Wait(blocker.Get(), 1);
        if (FAILED(n.warpQueue->Signal(n.fence.Get(), n.fenceValue + 1))) return false;
        ++n.fenceValue;
        return true;
    };
    const size_t kept0 = native_kept_collect();
    NativeD3D12 n{};
    if (!start_held(n)) {
        native_shutdown(n);
        return false;
    }
    const ComPtr<ID3D12CommandQueue> queue = n.warpQueue;
    const ComPtr<ID3D12Fence> fence = n.fence;
    const UINT64 heldValue = n.fenceValue;
    const auto release_held = [&] {
        blocker->Signal(1);
        for (int i = 0; i < 1000 && fence->GetCompletedValue() < heldValue; ++i) Sleep(10);
    };

    // A chain's end with the slot's list in flight: its input stays referenced (retired to the list's fence).
    ComPtr<ID3D12Resource> input;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&input)))) {
            release_held();
            native_shutdown(n);
            return false;
        }
    }
    n.slotRefs[0].push_back(input);
    n.slotFence[0] = heldValue;
    if (keepOnTimeout) {
        out.inputsKept = native_release_slot_refs(n);
        out.inputRefsAfterRelease = others(input.Get());
    }

    native_shutdown(n, keepOnTimeout);
    out.queueRefsAfterEnd = others(queue.Get());
    out.keptAfterEnd = static_cast<int>(native_kept_collect() - kept0);
    if (!keepOnTimeout) {
        release_held();
        return true;
    }

    // The same process starts again: a state of its own, its finished work freed at its end.
    {
        NativeD3D12 r{};
        out.restartFresh = native_init(r, device.Get(), nullptr) && r.warpQueue && r.warpQueue.Get() != queue.Get();
        const ComPtr<ID3D12CommandQueue> rq = r.warpQueue;
        if (rq && SUCCEEDED(rq->Signal(r.fence.Get(), r.fenceValue + 1))) ++r.fenceValue;
        native_shutdown(r);
        out.normalQueueRefsAfterEnd = rq ? others(rq.Get()) : -1;
    }

    // Held ends up to the most kept: the next start is refused (no growth without end).
    for (int i = 0; i < 2 * static_cast<int>(kNativeKeptMax) && native_kept_collect() < kNativeKeptMax; ++i) {
        NativeD3D12 m{};
        start_held(m);
        native_shutdown(m);
    }
    out.keptAtCap = static_cast<int>(native_kept_collect());
    {
        NativeD3D12 c{};
        out.capRefused = !native_init(c, device.Get(), nullptr);
        native_shutdown(c);
    }

    release_held();
    size_t left = native_kept_collect();
    for (int i = 0; i < 500 && left > kept0; ++i) {
        Sleep(10);
        left = native_kept_collect();
    }
    out.keptAfterDone = static_cast<int>(left - kept0);
    out.queueRefsAfterDone = others(queue.Get());
    out.inputRefsAfterDone = others(input.Get());
    return true;
}

void framegen_d3d12_selftest_slice_ms(unsigned long ms) {
    selftestSliceMs = ms;
}
uint32_t framegen_d3d12_selftest_past_slice() {
    return selftestPastSlice.load();
}

bool framegen_d3d12_native_interp_warp_selftest() {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return false;
    ComPtr<IDXGIAdapter> warpAdapter;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))))
        return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return false;

    NativeD3D12 n{};
    if (!native_init(n, device.Get(), nullptr)) {
        native_shutdown(n);
        return false;
    }
    if (!native_make_pso(device.Get(), n.rootSig.Get(), n.vsBlob.Get(), n.interpPsBlob.Get(),
                         DXGI_FORMAT_R8G8B8A8_UNORM, n.interpPso)) {
        native_shutdown(n);
        return false;
    }

    constexpr unsigned kW = 256, kH = 128;
    constexpr unsigned kDistW = kW / 4, kDistH = kH / 4;
    const auto make_tex = [&](unsigned w, unsigned h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                              D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };
    const auto make_buf = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state,
                              ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };

    ComPtr<ID3D12Resource> colorPrev, colorNow, depthPrev, depthNow, motionNow, pushTex, prevDistTex, outTex;
    if (!make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, colorPrev) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, colorNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, depthPrev) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, depthNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, motionNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, pushTex) ||
        !make_tex(kDistW, kDistH, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, prevDistTex) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, outTex)) {
        native_shutdown(n);
        return false;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpRgba{}, fpR32{}, fpRg32{};
    UINT64 szRgba = 0, szR32 = 0, szRg32 = 0;
    const D3D12_RESOURCE_DESC dRgba = colorNow->GetDesc(), dR32 = depthNow->GetDesc(), dRg32 = motionNow->GetDesc();
    device->GetCopyableFootprints(&dRgba, 0, 1, 0, &fpRgba, nullptr, nullptr, &szRgba);
    device->GetCopyableFootprints(&dR32, 0, 1, 0, &fpR32, nullptr, nullptr, &szR32);
    device->GetCopyableFootprints(&dRg32, 0, 1, 0, &fpRg32, nullptr, nullptr, &szRg32);

    ComPtr<ID3D12Resource> upColorPrev, upColorNow, upDepthPrev, upDepthNow, upMotionNow, rbOut;
    if (!make_buf(D3D12_HEAP_TYPE_UPLOAD, szRgba, D3D12_RESOURCE_STATE_GENERIC_READ, upColorPrev) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szRgba, D3D12_RESOURCE_STATE_GENERIC_READ, upColorNow) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szR32, D3D12_RESOURCE_STATE_GENERIC_READ, upDepthPrev) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szR32, D3D12_RESOURCE_STATE_GENERIC_READ, upDepthNow) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szRg32, D3D12_RESOURCE_STATE_GENERIC_READ, upMotionNow) ||
        !make_buf(D3D12_HEAP_TYPE_READBACK, szRgba, D3D12_RESOURCE_STATE_COPY_DEST, rbOut)) {
        native_shutdown(n);
        return false;
    }

    struct Scene {
        const char* name;
        int prevX0, prevY0, carW, carH;
        int dx, dy;          // car motion from N-1 to N (pixels)
        int roadDx, roadDy;  // background/road motion from N-1 to N (pixels, e.g. own car moving / spinning)
        float velGradX;      // optional horizontal velocity gradient across car (curved panel test)
        float headYawRad;    // optional head yaw rotation between N-1 and N (non-identity hrot test)
    };
    const Scene scenes[] = {
        {"slow_4px", 80, 32, 60, 64, 4, 0, 0, 0, 0.0f, 0.0f},
        {"med_16px", 60, 32, 60, 64, 16, 0, 0, 0, 0.0f, 0.0f},
        {"fast_60px_left_to_right", 40, 32, 60, 64, 60, 0, 0, 0, 0.0f, 0.0f},
        {"fast_60px_right_to_left", 150, 32, 60, 64, -60, 0, 0, 0, 0.0f, 0.0f},
        {"oversteer_left_slide", 60, 32, 60, 64, 30, 0, 36, 0, 0.0f, 0.0f},
        {"oversteer_right_slide", 136, 32, 60, 64, -30, 0, -36, 0, 0.0f, 0.0f},
        {"spin_opposing_car_lr", 130, 32, 60, 64, -24, 0, 48, 0, 0.0f, 0.0f},
        {"spin_opposing_car_rl", 66, 32, 60, 64, 24, 0, -48, 0, 0.0f, 0.0f},
        {"diag_36x20px", 50, 20, 60, 56, 36, 20, 0, 0, 0.0f, 0.0f},
        {"diag_pass_moving_road", 50, 20, 60, 56, 40, 16, -10, 4, 0.0f, 0.0f},
        {"diag_reverse_moving_road", 146, 52, 60, 56, -40, -16, 10, -4, 0.0f, 0.0f},
        {"curved_grad_20px", 60, 32, 60, 64, 20, 0, 0, 0, 0.08f, 0.0f},
        {"head_yaw_turn_3deg", 80, 32, 60, 64, 16, 0, 0, 0, 0.0f, 0.05236f},
    };

    bool firstScene = true;
    bool allPassed = true;
    for (const Scene& sc : scenes) {
        const int nowX0 = sc.prevX0 + sc.dx, nowY0 = sc.prevY0 + sc.dy;
        const int midX0 = sc.prevX0 + sc.dx / 2, midY0 = sc.prevY0 + sc.dy / 2;

        // Fill upload buffers: road = dark blue (20, 40, 200) at 100 m; car = bright red (230, 30, 20) at 10 m.
        const auto fill_frame = [&](ID3D12Resource* upC, ID3D12Resource* upD, ID3D12Resource* upM, int cx0, int cy0,
                                    bool writeMotion) {
            uint8_t *pC = nullptr, *pD = nullptr, *pM = nullptr;
            upC->Map(0, nullptr, reinterpret_cast<void**>(&pC));
            upD->Map(0, nullptr, reinterpret_cast<void**>(&pD));
            if (writeMotion)
                upM->Map(0, nullptr, reinterpret_cast<void**>(&pM));
            for (unsigned y = 0; y < kH; ++y) {
                uint8_t* rowC = pC + static_cast<size_t>(y) * fpRgba.Footprint.RowPitch;
                float* rowD = reinterpret_cast<float*>(pD + static_cast<size_t>(y) * fpR32.Footprint.RowPitch);
                float* rowM = writeMotion ? reinterpret_cast<float*>(pM + static_cast<size_t>(y) * fpRg32.Footprint.RowPitch)
                                          : nullptr;
                for (unsigned x = 0; x < kW; ++x) {
                    const bool inCar = static_cast<int>(x) >= cx0 && static_cast<int>(x) < cx0 + sc.carW &&
                                       static_cast<int>(y) >= cy0 && static_cast<int>(y) < cy0 + sc.carH;
                    if (inCar) {
                        rowC[x * 4 + 0] = 230;
                        rowC[x * 4 + 1] = 30;
                        rowC[x * 4 + 2] = 20;
                        rowC[x * 4 + 3] = 255;
                        rowD[x] = 0.1f / 10.0f;  // reversed-Z: depth = 0.1 / distance
                        if (rowM) {
                            const float relX = static_cast<float>(static_cast<int>(x) - cx0) - sc.carW * 0.5f;
                            // Motion vector points from N toward N-1: -(dx, dy)
                            rowM[x * 2 + 0] = -(static_cast<float>(sc.dx) + sc.velGradX * relX);
                            rowM[x * 2 + 1] = -static_cast<float>(sc.dy);
                        }
                    } else {
                        rowC[x * 4 + 0] = 20;
                        rowC[x * 4 + 1] = 40;
                        rowC[x * 4 + 2] = 200;
                        rowC[x * 4 + 3] = 255;
                        rowD[x] = 0.1f / 100.0f;
                        if (rowM) {
                            rowM[x * 2 + 0] = -static_cast<float>(sc.roadDx);
                            rowM[x * 2 + 1] = -static_cast<float>(sc.roadDy);
                        }
                    }
                }
            }
            upC->Unmap(0, nullptr);
            upD->Unmap(0, nullptr);
            if (writeMotion)
                upM->Unmap(0, nullptr);
        };
        const int headShiftPx = static_cast<int>(std::lround(-std::tan(sc.headYawRad) * (kW * 0.5f)));
        fill_frame(upColorPrev.Get(), upDepthPrev.Get(), nullptr, sc.prevX0 + headShiftPx, sc.prevY0, false);
        fill_frame(upColorNow.Get(), upDepthNow.Get(), upMotionNow.Get(), nowX0, nowY0, true);

        n.alloc[0]->Reset();
        n.cmdList->Reset(n.alloc[0].Get(), nullptr);
        ID3D12GraphicsCommandList* cl = n.cmdList.Get();

        if (!firstScene) {
            D3D12_RESOURCE_BARRIER prep[8] = {
                make_barrier(colorPrev.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(colorNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(depthPrev.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(depthNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(motionNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(pushTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                make_barrier(prevDistTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                make_barrier(outTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(8, prep);
        }
        firstScene = false;

        const auto copy_up = [&](ID3D12Resource* dst, ID3D12Resource* src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
            D3D12_TEXTURE_COPY_LOCATION dl{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION sl{src, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            sl.PlacedFootprint = fp;
            cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        };
        copy_up(colorPrev.Get(), upColorPrev.Get(), fpRgba);
        copy_up(colorNow.Get(), upColorNow.Get(), fpRgba);
        copy_up(depthPrev.Get(), upDepthPrev.Get(), fpR32);
        copy_up(depthNow.Get(), upDepthNow.Get(), fpR32);
        copy_up(motionNow.Get(), upMotionNow.Get(), fpRg32);

        D3D12_RESOURCE_BARRIER toPsr[5] = {
            make_barrier(colorPrev.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(colorNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(depthPrev.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(depthNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(motionNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        };
        cl->ResourceBarrier(5, toPsr);

        ID3D12DescriptorHeap* heaps[] = {n.srvHeap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetGraphicsRootSignature(n.rootSig.Get());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase = n.srvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase = n.srvHeap->GetGPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase = n.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        UINT drawIdx = 0, rtvIdx = 0;

        const auto make_rtv = [&](ID3D12Resource* res, DXGI_FORMAT fmt) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = rtvCpuBase;
            h.ptr += static_cast<SIZE_T>(rtvIdx++) * n.rtvInc;
            D3D12_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = fmt;
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(res, &rd, h);
            return h;
        };
        const auto draw_pass = [&](ID3D12PipelineState* pso, ID3D12Resource* rt, DXGI_FORMAT rtFmt, unsigned vw,
                                   unsigned vh, const WarpConstants& c, ID3D12Resource* const (&srvs)[15]) {
            const D3D12_CPU_DESCRIPTOR_HANDLE rtv = make_rtv(rt, rtFmt);
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(pso);
            D3D12_VIEWPORT vp{0, 0, static_cast<float>(vw), static_cast<float>(vh), 0, 1};
            D3D12_RECT sr{0, 0, static_cast<LONG>(vw), static_cast<LONG>(vh)};
            cl->RSSetViewports(1, &vp);
            cl->RSSetScissorRects(1, &sr);
            const SIZE_T cbOff = static_cast<SIZE_T>(drawIdx) * kNativeCbStride;
            std::memcpy(n.cbMapped + cbOff, &c, sizeof(c));
            cl->SetGraphicsRootConstantBufferView(0, n.cbUpload->GetGPUVirtualAddress() + cbOff);
            const UINT base = drawIdx * kNativeDescsPerDraw;
            for (UINT s = 0; s < 15; ++s) {
                D3D12_CPU_DESCRIPTOR_HANDLE dst = srvCpuBase;
                dst.ptr += static_cast<SIZE_T>(base + s) * n.srvInc;
                write_srv_2d(device.Get(), srvs[s], DXGI_FORMAT_UNKNOWN, dst);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpuBase;
            uavCpu.ptr += static_cast<SIZE_T>(base + 15) * n.srvInc;
            write_counts_uav(device.Get(), n.countsBuf.Get(), uavCpu);
            D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = srvGpuBase;
            srvGpu.ptr += static_cast<UINT64>(base) * n.srvInc;
            D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpuBase;
            uavGpu.ptr += static_cast<UINT64>(base + 15) * n.srvInc;
            cl->SetGraphicsRootDescriptorTable(1, srvGpu);
            cl->SetGraphicsRootDescriptorTable(2, uavGpu);
            ++drawIdx;
            cl->DrawInstanced(3, 1, 0, 0);
        };

        const WarpThresholds thr = warp_thresholds(90);
        WarpConstants c{};
        c.outTan[0] = -1, c.outTan[1] = 1, c.outTan[2] = 1, c.outTan[3] = -1;
        c.outerTan[0] = -1, c.outerTan[1] = 1, c.outerTan[2] = 1, c.outerTan[3] = -1;
        c.size[0] = kW, c.size[1] = kH, c.size[2] = kW, c.size[3] = kH;
        c.src[0] = 0, c.src[1] = 0, c.src[2] = kW, c.src[3] = kH;
        c.dst[0] = 0, c.dst[1] = 0, c.dst[2] = kW * 0.4f, c.dst[3] = 0.5f;
        c.dsz[0] = kW, c.dsz[1] = kH;
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio, c.thr[3] = 1.0f;
        c.misc[0] = 1.0f, c.misc[1] = 1.0f, c.misc[2] = 0.0f, c.misc[3] = 0.0f;
        c.misc2[0] = 0.1f, c.misc2[1] = kWarpStill, c.misc2[2] = 1.0f;  // reversed-Z: 0.1 / distance
        c.hrot0[0] = std::cos(sc.headYawRad);
        c.hrot0[2] = std::sin(sc.headYawRad);
        c.hrot1[1] = 1.0f;
        c.hrot2[0] = -std::sin(sc.headYawRad);
        c.hrot2[2] = std::cos(sc.headYawRad);
        c.hist[0] = 1, c.hist[1] = kDistW, c.hist[2] = kDistH;

        // Pass 1: dist_ps on N-1 depth -> prevDistTex
        {
            ID3D12Resource* srvs[15] = {};
            srvs[2] = depthPrev.Get();
            draw_pass(n.distPso.Get(), prevDistTex.Get(), DXGI_FORMAT_R16_FLOAT, kDistW, kDistH, c, srvs);
            const D3D12_RESOURCE_BARRIER b = make_barrier(prevDistTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
        }
        // Pass 2: push_ps on N motion + depth -> pushTex
        {
            ID3D12Resource* srvs[15] = {};
            srvs[1] = motionNow.Get();
            srvs[2] = depthNow.Get();
            draw_pass(n.pushPso.Get(), pushTex.Get(), DXGI_FORMAT_R16G16_FLOAT, kW, kH, c, srvs);
            const D3D12_RESOURCE_BARRIER b = make_barrier(pushTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
        }
        // Pass 3: interp_ps -> outTex
        {
            ID3D12Resource* srvs[15] = {};
            srvs[0] = colorNow.Get();
            srvs[1] = pushTex.Get();
            srvs[2] = depthNow.Get();
            srvs[13] = colorPrev.Get();
            srvs[14] = prevDistTex.Get();
            draw_pass(n.interpPso.Get(), outTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, c, srvs);
        }

        const D3D12_RESOURCE_BARRIER toCopy =
            make_barrier(outTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->ResourceBarrier(1, &toCopy);
        D3D12_TEXTURE_COPY_LOCATION dl{rbOut.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dl.PlacedFootprint = fpRgba;
        D3D12_TEXTURE_COPY_LOCATION sl{outTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        cl->Close();

        ID3D12CommandList* lists[] = {cl};
        n.warpQueue->ExecuteCommandLists(1, lists);
        const UINT64 fv = ++n.fenceValue;
        n.warpQueue->Signal(n.fence.Get(), fv);
        if (!selftest_wait(n, device.Get(), fv, "interp")) {
            native_shutdown(n);
            return false;
        }

        uint8_t* pOut = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(szRgba)};
        rbOut->Map(0, &rr, reinterpret_cast<void**>(&pOut));
        int badInterior = 0, badRoad = 0, totalInterior = 0, totalRoad = 0;
        // Check every pixel outside a 2-pixel anti-aliasing margin around the exact midpoint car box.
        for (unsigned y = 0; y < kH; ++y) {
            const uint8_t* row = pOut + static_cast<size_t>(y) * fpRgba.Footprint.RowPitch;
            for (unsigned x = 0; x < kW; ++x) {
                const int ix = static_cast<int>(x), iy = static_cast<int>(y);
                const bool strictlyCar =
                    ix >= midX0 + 2 && ix < midX0 + sc.carW - 2 && iy >= midY0 + 2 && iy < midY0 + sc.carH - 2;
                const bool strictlyRoad =
                    ix < midX0 - 2 || ix >= midX0 + sc.carW + 2 || iy < midY0 - 2 || iy >= midY0 + sc.carH + 2;
                const int r = row[x * 4 + 0], b = row[x * 4 + 2];
                if (strictlyCar) {
                    ++totalInterior;
                    if (r < 200 || b > 50)
                        ++badInterior;
                } else if (strictlyRoad) {
                    ++totalRoad;
                    if (b < 170 || r > 50)
                        ++badRoad;
                }
            }
        }
        D3D12_RANGE none{0, 0};
        rbOut->Unmap(0, &none);
        const bool ok = badInterior == 0 && badRoad == 0;
        std::printf("     interp WARP [%s]: badCar=%d/%d badRoad=%d/%d -> %s\n", sc.name, badInterior, totalInterior,
                    badRoad, totalRoad, ok ? "PASS" : "FAIL");
        logf("framegen interp WARP gate [%s]: badCar=%d/%d badRoad=%d/%d -> %s", sc.name, badInterior, totalInterior,
             badRoad, totalRoad, ok ? "PASS" : "FAIL");
        allPassed = allPassed && ok;
    }

    native_shutdown(n);
    return allPassed;
}

bool framegen_d3d12_native_extrap_warp_selftest() {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return false;
    ComPtr<IDXGIAdapter> warpAdapter;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))))
        return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return false;

    NativeD3D12 n{};
    if (!native_init(n, device.Get(), nullptr)) {
        native_shutdown(n);
        return false;
    }
    if (!native_make_pso(device.Get(), n.rootSig.Get(), n.vsBlob.Get(), n.psBlob.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
                         n.warpPso)) {
        native_shutdown(n);
        return false;
    }

    constexpr unsigned kW = 256, kH = 128;
    const auto make_tex = [&](unsigned w, unsigned h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                              D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };
    const auto make_buf = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state,
                              ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };

    ComPtr<ID3D12Resource> colorNow, depthNow, motionNow, pushTex, outTex;
    if (!make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, colorNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, depthNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, motionNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, pushTex) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, outTex)) {
        native_shutdown(n);
        return false;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpRgba{}, fpR32{}, fpRg32{};
    UINT64 szRgba = 0, szR32 = 0, szRg32 = 0;
    const D3D12_RESOURCE_DESC dRgba = colorNow->GetDesc(), dR32 = depthNow->GetDesc(), dRg32 = motionNow->GetDesc();
    device->GetCopyableFootprints(&dRgba, 0, 1, 0, &fpRgba, nullptr, nullptr, &szRgba);
    device->GetCopyableFootprints(&dR32, 0, 1, 0, &fpR32, nullptr, nullptr, &szR32);
    device->GetCopyableFootprints(&dRg32, 0, 1, 0, &fpRg32, nullptr, nullptr, &szRg32);

    ComPtr<ID3D12Resource> upColorNow, upDepthNow, upMotionNow, rbOut;
    if (!make_buf(D3D12_HEAP_TYPE_UPLOAD, szRgba, D3D12_RESOURCE_STATE_GENERIC_READ, upColorNow) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szR32, D3D12_RESOURCE_STATE_GENERIC_READ, upDepthNow) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szRg32, D3D12_RESOURCE_STATE_GENERIC_READ, upMotionNow) ||
        !make_buf(D3D12_HEAP_TYPE_READBACK, szRgba, D3D12_RESOURCE_STATE_COPY_DEST, rbOut)) {
        native_shutdown(n);
        return false;
    }

    struct Scene {
        const char* name;
        int nowX0, nowY0, carW, carH;
        int dx, dy;          // car motion per real frame (N-1 -> N); extrapolated N+0.5 sits at now + (dx/2, dy/2)
        int roadDx, roadDy;  // background/road motion per real frame
        float velGradX;
    };
    const Scene scenes[] = {
        {"slow_4px", 80, 32, 60, 64, 4, 0, 0, 0, 0.0f},
        {"med_16px", 76, 32, 60, 64, 16, 0, 0, 0, 0.0f},
        {"fast_40px_left_to_right", 70, 32, 60, 64, 40, 0, 0, 0, 0.0f},
        {"fast_40px_right_to_left", 120, 32, 60, 64, -40, 0, 0, 0, 0.0f},
        {"oversteer_left_slide", 70, 32, 60, 64, 30, 0, 36, 0, 0.0f},
        {"oversteer_right_slide", 126, 32, 60, 64, -30, 0, -36, 0, 0.0f},
        {"spin_opposing_car_lr", 110, 32, 60, 64, -24, 0, 48, 0, 0.0f},
        {"spin_opposing_car_rl", 86, 32, 60, 64, 24, 0, -48, 0, 0.0f},
        {"diag_pass_moving_road", 76, 28, 60, 56, 32, 16, -10, 4, 0.0f},
        {"diag_reverse_moving_road", 120, 44, 60, 56, -32, -16, 10, -4, 0.0f},
        {"curved_grad_20px", 76, 32, 60, 64, 20, 0, 0, 0, 0.08f},
    };

    bool firstScene = true;
    bool allPassed = true;
    for (const Scene& sc : scenes) {
        const int extX0 = sc.nowX0 + sc.dx / 2, extY0 = sc.nowY0 + sc.dy / 2;
        uint8_t *pC = nullptr, *pD = nullptr, *pM = nullptr;
        upColorNow->Map(0, nullptr, reinterpret_cast<void**>(&pC));
        upDepthNow->Map(0, nullptr, reinterpret_cast<void**>(&pD));
        upMotionNow->Map(0, nullptr, reinterpret_cast<void**>(&pM));
        for (unsigned y = 0; y < kH; ++y) {
            uint8_t* rowC = pC + static_cast<size_t>(y) * fpRgba.Footprint.RowPitch;
            float* rowD = reinterpret_cast<float*>(pD + static_cast<size_t>(y) * fpR32.Footprint.RowPitch);
            float* rowM = reinterpret_cast<float*>(pM + static_cast<size_t>(y) * fpRg32.Footprint.RowPitch);
            for (unsigned x = 0; x < kW; ++x) {
                const bool inCar = static_cast<int>(x) >= sc.nowX0 && static_cast<int>(x) < sc.nowX0 + sc.carW &&
                                   static_cast<int>(y) >= sc.nowY0 && static_cast<int>(y) < sc.nowY0 + sc.carH;
                if (inCar) {
                    rowC[x * 4 + 0] = 230;
                    rowC[x * 4 + 1] = 30;
                    rowC[x * 4 + 2] = 20;
                    rowC[x * 4 + 3] = 255;
                    rowD[x] = 0.1f / 10.0f;
                    const float relX = static_cast<float>(static_cast<int>(x) - sc.nowX0) - sc.carW * 0.5f;
                    rowM[x * 2 + 0] = -(static_cast<float>(sc.dx) + sc.velGradX * relX);
                    rowM[x * 2 + 1] = -static_cast<float>(sc.dy);
                } else {
                    rowC[x * 4 + 0] = 20;
                    rowC[x * 4 + 1] = 40;
                    rowC[x * 4 + 2] = 200;
                    rowC[x * 4 + 3] = 255;
                    rowD[x] = 0.1f / 100.0f;
                    rowM[x * 2 + 0] = -static_cast<float>(sc.roadDx);
                    rowM[x * 2 + 1] = -static_cast<float>(sc.roadDy);
                }
            }
        }
        upColorNow->Unmap(0, nullptr);
        upDepthNow->Unmap(0, nullptr);
        upMotionNow->Unmap(0, nullptr);

        n.alloc[0]->Reset();
        n.cmdList->Reset(n.alloc[0].Get(), nullptr);
        ID3D12GraphicsCommandList* cl = n.cmdList.Get();

        if (!firstScene) {
            D3D12_RESOURCE_BARRIER prep[5] = {
                make_barrier(colorNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(depthNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(motionNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(pushTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                make_barrier(outTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(5, prep);
        }
        firstScene = false;

        const auto copy_up = [&](ID3D12Resource* dst, ID3D12Resource* src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
            D3D12_TEXTURE_COPY_LOCATION dl{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION sl{src, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            sl.PlacedFootprint = fp;
            cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        };
        copy_up(colorNow.Get(), upColorNow.Get(), fpRgba);
        copy_up(depthNow.Get(), upDepthNow.Get(), fpR32);
        copy_up(motionNow.Get(), upMotionNow.Get(), fpRg32);

        D3D12_RESOURCE_BARRIER toPsr[3] = {
            make_barrier(colorNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(depthNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(motionNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        };
        cl->ResourceBarrier(3, toPsr);

        ID3D12DescriptorHeap* heaps[] = {n.srvHeap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetGraphicsRootSignature(n.rootSig.Get());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase = n.srvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase = n.srvHeap->GetGPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase = n.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        UINT drawIdx = 0, rtvIdx = 0;

        const auto draw_pass = [&](ID3D12PipelineState* pso, ID3D12Resource* rt, DXGI_FORMAT rtFmt, unsigned vw,
                                   unsigned vh, const WarpConstants& c, ID3D12Resource* const (&srvs)[15]) {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvCpuBase;
            rtv.ptr += static_cast<SIZE_T>(rtvIdx++) * n.rtvInc;
            D3D12_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = rtFmt;
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(rt, &rd, rtv);
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(pso);
            D3D12_VIEWPORT vp{0, 0, static_cast<float>(vw), static_cast<float>(vh), 0, 1};
            D3D12_RECT sr{0, 0, static_cast<LONG>(vw), static_cast<LONG>(vh)};
            cl->RSSetViewports(1, &vp);
            cl->RSSetScissorRects(1, &sr);
            const SIZE_T cbOff = static_cast<SIZE_T>(drawIdx) * kNativeCbStride;
            std::memcpy(n.cbMapped + cbOff, &c, sizeof(c));
            cl->SetGraphicsRootConstantBufferView(0, n.cbUpload->GetGPUVirtualAddress() + cbOff);
            const UINT base = drawIdx * kNativeDescsPerDraw;
            for (UINT s = 0; s < 15; ++s) {
                D3D12_CPU_DESCRIPTOR_HANDLE dst = srvCpuBase;
                dst.ptr += static_cast<SIZE_T>(base + s) * n.srvInc;
                write_srv_2d(device.Get(), srvs[s], DXGI_FORMAT_UNKNOWN, dst);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpuBase;
            uavCpu.ptr += static_cast<SIZE_T>(base + 15) * n.srvInc;
            write_counts_uav(device.Get(), n.countsBuf.Get(), uavCpu);
            D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = srvGpuBase;
            srvGpu.ptr += static_cast<UINT64>(base) * n.srvInc;
            D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpuBase;
            uavGpu.ptr += static_cast<UINT64>(base + 15) * n.srvInc;
            cl->SetGraphicsRootDescriptorTable(1, srvGpu);
            cl->SetGraphicsRootDescriptorTable(2, uavGpu);
            ++drawIdx;
            cl->DrawInstanced(3, 1, 0, 0);
        };

        const WarpThresholds thr = warp_thresholds(90);
        WarpConstants c{};
        c.outTan[0] = -1, c.outTan[1] = 1, c.outTan[2] = 1, c.outTan[3] = -1;
        c.outerTan[0] = -1, c.outerTan[1] = 1, c.outerTan[2] = 1, c.outerTan[3] = -1;
        c.size[0] = kW, c.size[1] = kH, c.size[2] = kW, c.size[3] = kH;
        c.src[0] = 0, c.src[1] = 0, c.src[2] = kW, c.src[3] = kH;
        c.dst[0] = 0, c.dst[1] = 0, c.dst[2] = kW * 0.4f, c.dst[3] = 0.5f;
        c.dsz[0] = kW, c.dsz[1] = kH;
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio, c.thr[3] = 1.0f;
        c.misc[0] = 1.0f, c.misc[1] = 1.0f, c.misc[2] = 0.0f, c.misc[3] = 0.0f;
        c.misc2[0] = 0.1f, c.misc2[1] = kWarpStill, c.misc2[2] = 1.0f;
        c.cnt[1] = 1.0f;  // disocclusion_bg = 1 (default)

        {
            ID3D12Resource* srvs[15] = {};
            srvs[1] = motionNow.Get();
            srvs[2] = depthNow.Get();
            draw_pass(n.pushPso.Get(), pushTex.Get(), DXGI_FORMAT_R16G16_FLOAT, kW, kH, c, srvs);
            const D3D12_RESOURCE_BARRIER b = make_barrier(pushTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
        }
        {
            ID3D12Resource* srvs[15] = {};
            srvs[0] = colorNow.Get();
            srvs[1] = pushTex.Get();
            srvs[2] = depthNow.Get();
            draw_pass(n.warpPso.Get(), outTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, c, srvs);
        }

        const D3D12_RESOURCE_BARRIER toCopy =
            make_barrier(outTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->ResourceBarrier(1, &toCopy);
        D3D12_TEXTURE_COPY_LOCATION dl{rbOut.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dl.PlacedFootprint = fpRgba;
        D3D12_TEXTURE_COPY_LOCATION sl{outTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        cl->Close();

        ID3D12CommandList* lists[] = {cl};
        n.warpQueue->ExecuteCommandLists(1, lists);
        const UINT64 fv = ++n.fenceValue;
        n.warpQueue->Signal(n.fence.Get(), fv);
        if (!selftest_wait(n, device.Get(), fv, "extrap")) {
            native_shutdown(n);
            return false;
        }

        uint8_t* pOut = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(szRgba)};
        rbOut->Map(0, &rr, reinterpret_cast<void**>(&pOut));
        int badCar = 0, badRoad = 0, totalCar = 0, totalRoad = 0;
        for (unsigned y = 0; y < kH; ++y) {
            const uint8_t* row = pOut + static_cast<size_t>(y) * fpRgba.Footprint.RowPitch;
            for (unsigned x = 0; x < kW; ++x) {
                const int ix = static_cast<int>(x), iy = static_cast<int>(y);
                const bool strictlyCar =
                    ix >= extX0 + 2 && ix < extX0 + sc.carW - 2 && iy >= extY0 + 2 && iy < extY0 + sc.carH - 2;
                const bool strictlyRoad =
                    ix < extX0 - 2 || ix >= extX0 + sc.carW + 2 || iy < extY0 - 2 || iy >= extY0 + sc.carH + 2;
                const int r = row[x * 4 + 0], b = row[x * 4 + 2];
                if (strictlyCar) {
                    ++totalCar;
                    if (r < 200 || b > 50)
                        ++badCar;
                } else if (strictlyRoad) {
                    ++totalRoad;
                    if (b < 170 || r > 50)
                        ++badRoad;
                }
            }
        }
        D3D12_RANGE none{0, 0};
        rbOut->Unmap(0, &none);
        const bool ok = badCar == 0 && badRoad == 0;
        std::printf("     extrap WARP [%s]: badCar=%d/%d badRoad=%d/%d -> %s\n", sc.name, badCar, totalCar, badRoad,
                    totalRoad, ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        logf("framegen extrap WARP gate [%s]: badCar=%d/%d badRoad=%d/%d -> %s", sc.name, badCar, totalCar, badRoad,
             totalRoad, ok ? "PASS" : "FAIL");
        allPassed = allPassed && ok;
    }

    native_shutdown(n);
    return allPassed;
}

bool framegen_d3d12_composited() {
    if (!experiment.replayCompose)
        return false;
    if (fg12.ready.load(std::memory_order_acquire))
        return true;
    if (fg12.tried.load(std::memory_order_acquire))
        return false;
    std::lock_guard guard(fg12.create);
    if (fg12.tried.load())
        return fg12.ready.load();
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    {
        std::lock_guard q(quad.mutex);
        device = quad.device;
        queue = quad.queue;
    }
    if (!device || !queue)
        return false;  // not a D3D12 session (yet): asked again at the next wait
    fg12.tried = true;
    if (fg12.wantNative.load(std::memory_order_acquire)) {
        if (native_init(fg12.native, device, queue)) {
            fg12.nativeReady = true;
            fg12.ready = true;
            logf("framegen: D3D12 backend: native D3D12 warp on a dedicated DIRECT queue %p (device %p, fence-synced "
                 "with game queue %p; no D3D11On12)",
                 static_cast<void*>(fg12.native.warpQueue.Get()), static_cast<void*>(device),
                 static_cast<void*>(queue));
            return true;
        }
        native_shutdown(fg12.native);
        log_line("framegen: D3D12 backend: native D3D12 init failed: falling back to D3D11On12");
    }
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    const auto create = d3d11 ? reinterpret_cast<PFN_D3D11ON12_CREATE_DEVICE>(GetProcAddress(d3d11, "D3D11On12CreateDevice"))
                              : nullptr;
    if (!create) {
        log_line("framegen: D3D12 backend: no D3D11On12CreateDevice in d3d11.dll: frame generation stays off on this D3D12 "
                 "session");
        return false;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    IUnknown* queues[] = {queue};
    D3D_FEATURE_LEVEL got{};
    const OwnScope own;
    const HRESULT hr = create(device, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, queues, 1, 0, &fg12.device11,
                              &fg12.context, &got);
    if (FAILED(hr) || !fg12.device11 || FAILED(fg12.device11.As(&fg12.on12))) {
        logf("framegen: D3D12 backend: D3D11On12CreateDevice on the game's device %p failed (0x%08x): frame generation "
             "stays off on this D3D12 session",
             static_cast<void*>(device), static_cast<unsigned>(hr));
        fg12.device11.Reset();
        fg12.context.Reset();
        return false;
    }
    fg12.device = fg12.device11.Get();
    fg12.ready = true;
    logf("framegen: D3D12 backend: a D3D11On12 device (feature level 0x%x) on the game's device %p and its queue %p: the "
         "warp runs on the game's queue, after the frame it reads",
         static_cast<unsigned>(got), static_cast<void*>(device), static_cast<void*>(queue));
    return true;
}

const char* framegen_d3d12_log_line() {
    return fg12.nativeReady.load(std::memory_order_acquire)
               ? "framegen: on, a D3D12 session (ACE's replay compose): native D3D12 warp on a dedicated DIRECT queue "
                 "(fence-synced with the game's queue), the generated eyes into the layer's D3D12 output chain"
               : "framegen: on, a D3D12 session (ACE's replay compose): the warp through D3D11On12 on the game's queue, "
                 "the generated eyes into the layer's D3D12 output chain";
}

ID3D11Device* framegen_d3d12_device() { return fg12.device.load(std::memory_order_acquire); }

bool framegen_d3d12_active() { return fg12.ready.load(std::memory_order_acquire); }

bool framegen_d3d12_submitted_image(XrSwapchain chain, ID3D11Texture2D** image, int64_t* format) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12 || chain == XR_NULL_HANDLE)
        return false;
    const OwnScope own;
    std::lock_guard guard(quad.mutex);
    if (chain != quad.outChain || quad.fgSubmitted >= quad.outImages.size() || quad.fgSubmittedFrame != endFrames)
        return false;
    Wrapped* w = wrap_output(chain, quad.fgSubmitted);
    if (!w)
        return false;
    *image = w->texture.Get();
    const DXGI_FORMAT f = quad.outImages[quad.fgSubmitted]->GetDesc().Format;
    // A typeless image's views take the chain's format (the compositor's view format).
    *format = static_cast<int64_t>(is_typeless_colour(f) ? quad.format : f);
    return true;
}

bool framegen_d3d12_composed_eyes(XrSwapchain chain, ComposedEyes& eyes) {
    if (!framegen_d3d12_active() || chain == XR_NULL_HANDLE)
        return false;
    std::lock_guard guard(quad.mutex);
    if (chain != quad.outChain || quad.fgSubmittedFrame != endFrames || quad.fgSubmitted >= quad.fgEyes.size())
        return false;
    const Quad::FgEyes& r = quad.fgEyes[quad.fgSubmitted];
    std::memcpy(eyes.outerTan, r.outerTan, sizeof(eyes.outerTan));
    std::memcpy(eyes.focusTan, r.focusTan, sizeof(eyes.focusTan));
    std::memcpy(eyes.rotation, r.rotation, sizeof(eyes.rotation));
    eyes.feather = r.feather;
    eyes.focus = r.focus;
    eyes.uiMask = nullptr;  // (ACE: no UI mask)
    return true;
}

ID3D11Texture2D* framegen_d3d12_acquire(XrSwapchain chain) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12 || chain == XR_NULL_HANDLE ||
        fg12.quadHold.owns_lock())
        return nullptr;
    const OwnScope own;
    std::unique_lock lock(quad.mutex);
    if (chain != quad.outChain)
        return nullptr;
    fg12.acquireFailed = nullptr;
    if (quad.outPending.acquired || quad.outImages.size() < 2) {
        fg12.acquireFailed = quad.outPending.acquired ? "the output's image left out by a timed-out wait"
                                                      : "an output chain of one image";
        return nullptr;
    }
    uint32_t index = 0;
    if (acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, index,
                     "framegen: D3D12 output image wait") != XR_SUCCESS) {
        fg12.acquireFailed = "the output's next image not to be had (its wait timed out or failed)";
        return nullptr;
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (index >= quad.outImages.size() || index == quad.fgSubmitted) {  // (frame N's own: never in a round robin)
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "the output's next image was frame N's";
        return nullptr;
    }
    Wrapped* w = wrap_output(chain, index);
    if (!w) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "the output's next image couldn't be wrapped";
        return nullptr;
    }
    fg12.quadHold = std::move(lock);
    return w->texture.Get();
}

void framegen_d3d12_release(XrSwapchain chain) {
    if (!fg12.quadHold.owns_lock() || chain != quad.outChain)
        return;
    const OwnScope own;
    release_all_and_flush();  // the warp on the game's queue before the runtime may read the image
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    next.ReleaseSwapchainImage(quad.outChain, &release);
    fg12.quadHold.unlock();
    ++fg12.inPlaceSlots;
    fg12.releasedThisSlot = fg12.slotOpen;
}

Fg12Own::Fg12Own(Fg12OwnSite site) {
    if (!framegen_d3d12_active())
        return;
    mv12::own_begin();
    on_ = true;
    ownSites[site].fetch_add(1, std::memory_order_relaxed);
}

Fg12Own::~Fg12Own() {
    if (on_)
        mv12::own_end();
}

int framegen_d3d12_out_index(ID3D11Texture2D* image) {
    for (const Wrapped& w : fg12.wraps)
        if (w.output && w.texture.Get() == image)
            return w.outIndex;
    return -1;
}

bool framegen_d3d12_inputs(int view, games::FramegenView& fv, ComPtr<ID3D11ShaderResourceView>& motion,
                           ComPtr<ID3D11ShaderResourceView>& depth, ComPtr<ID3D11ShaderResourceView>* reactive,
                           ComPtr<ID3D11ShaderResourceView>* glassOpaque, ComPtr<ID3D11ShaderResourceView>* glassComposed) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12 || !fg12.device11 || !fv.motion12)
        return false;
    const OwnScope own;
    const auto view_of = [](ID3D12Resource* r, int state, ComPtr<ID3D11ShaderResourceView>& out) {
        Wrapped* w = wrap(r, static_cast<D3D12_RESOURCE_STATES>(state), false, D3D11_BIND_SHADER_RESOURCE);
        if (!w)
            return false;
        if (!w->srv) {
            D3D11_TEXTURE2D_DESC d{};
            w->texture->GetDesc(&d);
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = srv_format(d.Format);
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MipLevels = 1;
            if (FAILED(fg12.device11->CreateShaderResourceView(w->texture.Get(), &sv, &w->srv)))
                return false;
        }
        out = w->srv;
        return true;
    };
    const bool ok = view_of(fv.motion12, fv.motionState, motion) && (!fv.depth12 || view_of(fv.depth12, fv.depthState, depth));
    if (!ok) {
        if (!fg12.loggedInputFail) {
            fg12.loggedInputFail = true;
            logf("framegen: D3D12: view %d's vectors couldn't be wrapped: its slots copy frame N", view);
        }
        return false;
    }
    fv.motion = motion.Get();
    fv.depth = depth.Get();
    // The reactive mask, if the game gave one: wrapped the same way; one that can't be is left out (logged once), the
    // vectors used without it.
    fv.reactive = nullptr;
    if (fv.reactive12 && reactive) {
        if (view_of(fv.reactive12, fv.reactiveState, *reactive)) {
            fv.reactive = reactive->Get();
            if (view >= 0 && view < 4 && !fg12.loggedReactive[view]) {
                fg12.loggedReactive[view] = true;
                const D3D12_RESOURCE_DESC r = fv.reactive12->GetDesc();
                D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
                fv.reactive->GetDesc(&sv);
                logf("framegen: D3D12: view %d's reactive mask wrapped: %llux%u format %d (read as %d), %s", view,
                     static_cast<unsigned long long>(r.Width), r.Height, static_cast<int>(r.Format),
                     static_cast<int>(sv.Format), state_name(static_cast<D3D12_RESOURCE_STATES>(fv.reactiveState)));
            }
        } else if (!fg12.loggedReactiveFail) {
            fg12.loggedReactiveFail = true;
            logf("framegen: D3D12: view %d's reactive mask couldn't be wrapped: warped without it", view);
        }
    }
    // The glass inputs (the scene before and after its translucent layers), if given: wrapped the same way; a pair that
    // can't be is left out (logged once), the view warped without its glass mask.
    fv.glassOpaque = fv.glassComposed = nullptr;
    if (fv.glassOpaque12 && fv.glassComposed12 && glassOpaque && glassComposed) {
        if (view_of(fv.glassOpaque12, fv.glassState, *glassOpaque) && view_of(fv.glassComposed12, fv.glassState, *glassComposed)) {
            fv.glassOpaque = glassOpaque->Get();
            fv.glassComposed = glassComposed->Get();
            if (view >= 0 && view < 4 && !fg12.loggedGlass[view]) {
                fg12.loggedGlass[view] = true;
                const D3D12_RESOURCE_DESC o = fv.glassOpaque12->GetDesc(), c = fv.glassComposed12->GetDesc();
                D3D11_SHADER_RESOURCE_VIEW_DESC so{}, sc{};
                fv.glassOpaque->GetDesc(&so);
                fv.glassComposed->GetDesc(&sc);
                logf("framegen: D3D12: view %d's glass inputs wrapped: before its translucent layers %llux%u format %d (read "
                     "as %d), after them %llux%u format %d (read as %d), %s",
                     view, static_cast<unsigned long long>(o.Width), o.Height, static_cast<int>(o.Format),
                     static_cast<int>(so.Format), static_cast<unsigned long long>(c.Width), c.Height,
                     static_cast<int>(c.Format), static_cast<int>(sc.Format),
                     state_name(static_cast<D3D12_RESOURCE_STATES>(fv.glassState)));
            }
        } else if (!fg12.loggedGlassFail) {
            fg12.loggedGlassFail = true;
            logf("framegen: D3D12: view %d's glass inputs couldn't be wrapped: warped without its glass mask", view);
        }
    }
    if (view >= 0 && view < 4 && !fg12.loggedInput[view]) {
        fg12.loggedInput[view] = true;
        const D3D12_RESOURCE_DESC m = fv.motion12->GetDesc();
        const D3D12_RESOURCE_DESC d = fv.depth12 ? fv.depth12->GetDesc() : D3D12_RESOURCE_DESC{};
        logf("framegen: D3D12: view %d's inputs wrapped: vectors %llux%u format %d (%s), depth %s %llux%u format %d (%s); "
             "over a %ux%u render, jitter %.3f,%.3f texels, depth terms %.6g + %.6g / distance, head %s",
             view, static_cast<unsigned long long>(m.Width), m.Height, static_cast<int>(m.Format),
             state_name(static_cast<D3D12_RESOURCE_STATES>(fv.motionState)), fv.depth12 ? "" : "(none)",
             static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
             state_name(static_cast<D3D12_RESOURCE_STATES>(fv.depthState)), fv.viewWidth, fv.viewHeight, fv.jitter[0],
             fv.jitter[1], fv.depthTerms[0], fv.depthTerms[1],
             fv.headRemoved ? "removed by the game's mod" : "in the vectors (the warp takes it out)");
    }
    return true;
}

void framegen_d3d12_slot_begin(const std::vector<ID3D11Resource*>& used) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12)
        return;
    if (!fg12.slotOwnThread) {  // (the slot's D3D11 work, up to slot_end on this thread, is ours)
        mv12::own_begin();
        fg12.slotOwnThread = GetCurrentThreadId();
    }
    ++fg12.slots;
    ++fg12.ranSlots;
    fg12.slotOpen = true;
    for (Wrapped& w : fg12.wraps)
        if (std::find(used.begin(), used.end(), w.resource11.Get()) != used.end()) {
            w.used = fg12.slots;
            acquire(w);
        }
}

void framegen_d3d12_slot_end(bool skipEmptyFlush) {
    if (!framegen_d3d12_active() || framegen_d3d12_native_active() || !fg12.on12 || !fg12.slotOpen)
        return;
    const OwnScope own;
    bool anyAcquired = false;
    for (const Wrapped& w : fg12.wraps)
        anyAcquired |= w.acquired;
    if (skipEmptyFlush && !anyAcquired && fg12.releasedThisSlot)
        ++fg12.flushesSkipped;  // framegen_trim_flush: the release's flush carried the slot's last commands
    else
        release_all_and_flush();
    fg12.slotOpen = false;
    fg12.releasedThisSlot = false;
    fg12.wraps.erase(std::remove_if(fg12.wraps.begin(), fg12.wraps.end(),
                                    [](const Wrapped& w) {
                                        return !w.output && !w.acquired && w.used + kIdleSlots < fg12.slots;
                                    }),
                     fg12.wraps.end());
    if (fg12.slotOwnThread == GetCurrentThreadId()) {
        mv12::own_end();
        fg12.slotOwnThread = 0;
    }
}

void framegen_d3d12_flush() {
    if (framegen_d3d12_active() && !framegen_d3d12_native_active() && fg12.context && !fg12.slotOpen) {
        const OwnScope own;
        fg12.context->Flush();
    }
}

void framegen_d3d12_skipped(const char* why, uint64_t views) {
    if (!why)
        why = fg12.acquireFailed ? fg12.acquireFailed : "the output's next image not acquired";
    for (Skip& s : fg12.skips)
        if (s.why == why) {
            s.count += views;
            return;
        }
    fg12.skips.push_back({why, views, true});
    logf("framegen: D3D12: %llu views of a slot skipped, first time for this reason (%s): the runtime shows frame N's "
         "image again there",
         static_cast<unsigned long long>(views), why);
}

void framegen_d3d12_in_place(bool warped) { ++(warped ? fg12.warped : fg12.copied); }

void framegen_d3d12_log_stats() {
    if (!fg12.ranSlots)
        return;
    std::string skipped;
    uint64_t skippedViews = 0;
    for (Skip& s : fg12.skips) {
        if (!s.count)
            continue;
        skippedViews += s.count;
        skipped += (skipped.empty() ? "" : "; ") + std::to_string(s.count) + " " + s.why;
        s.count = 0;
    }
    if (fg12.nativeReady.load(std::memory_order_acquire)) {
        const double avgGpu = fg12.native.gpuSamples ? fg12.native.gpuSumMs / static_cast<double>(fg12.native.gpuSamples) : 0.0;
        logf("framegen: D3D12 native: %llu slots, %llu drawn into the output chain's next image (%llu eyes warped); %llu "
             "views skipped (frame N shown again)%s%s; dedicated DIRECT queue GPU %.3f ms/slot (%llu samples)",
             static_cast<unsigned long long>(fg12.ranSlots), static_cast<unsigned long long>(fg12.inPlaceSlots),
             static_cast<unsigned long long>(fg12.warped), static_cast<unsigned long long>(skippedViews),
             skipped.empty() ? "" : ": ", skipped.c_str(), avgGpu,
             static_cast<unsigned long long>(fg12.native.gpuSamples));
        fg12.native.gpuSumMs = 0;
        fg12.native.gpuSamples = 0;
    } else {
        logf("framegen: D3D12: %llu slots, %llu drawn into the output chain's next image (%llu eyes warped, %llu copied); %llu "
             "views skipped (frame N shown again)%s%s; D3D11On12 flushes: %llu slots with one (the release's), %llu with a "
             "second at the slot's end",
             static_cast<unsigned long long>(fg12.ranSlots), static_cast<unsigned long long>(fg12.inPlaceSlots),
             static_cast<unsigned long long>(fg12.warped), static_cast<unsigned long long>(fg12.copied),
             static_cast<unsigned long long>(skippedViews), skipped.empty() ? "" : ": ", skipped.c_str(),
             static_cast<unsigned long long>(fg12.flushesSkipped),
             static_cast<unsigned long long>(fg12.ranSlots - std::min(fg12.ranSlots, fg12.flushesSkipped)));
        logf("framegen: D3D12: outside slots, inside the multi-view service's own scope: %llu frame GPU marks, %llu cost "
             "timer starts, %llu dumps",
             static_cast<unsigned long long>(ownSites[kFg12OwnGpuMark].exchange(0)),
             static_cast<unsigned long long>(ownSites[kFg12OwnCost].exchange(0)),
             static_cast<unsigned long long>(ownSites[kFg12OwnDump].exchange(0)));
    }
    fg12.ranSlots = fg12.inPlaceSlots = fg12.warped = fg12.copied = 0;
    fg12.flushesSkipped = 0;
}

XrSwapchain framegen_d3d12_output_of(XrSwapchain chain) {
    std::lock_guard guard(quad.mutex);
    return chain != XR_NULL_HANDLE && chain == quad.appChain ? quad.outChain : XR_NULL_HANDLE;
}

void framegen_d3d12_chain_destroyed(XrSwapchain chain) {
    if (framegen_d3d12_native_active() && chain != XR_NULL_HANDLE) {
        NativeD3D12& n = fg12.native;
        if (n.fence && n.fenceValue > 0)
            wait_native_fence(n, n.fenceValue, 500);
        if (const size_t kept = native_release_slot_refs(n))
            logf(
                "framegen: D3D12 native: chain %p destroyed with the warp queue's work not done after 500 ms (fence "
                "%llu of %llu): %zu input references kept until it is, not freed",
                static_cast<void*>(chain), static_cast<unsigned long long>(n.fence->GetCompletedValue()),
                static_cast<unsigned long long>(n.fenceValue), kept);
        n.hist.valid = false;
        native_retire_collect(n);
    }
    if (chain != XR_NULL_HANDLE && chain == fg12.outChain) {
        drop_outputs();
        fg12.outChain = XR_NULL_HANDLE;
    }
}

void framegen_d3d12_session_destroyed() {
    const OwnScope own;
    if (fg12.slotOwnThread == GetCurrentThreadId()) {  // (a slot left open: its scope closed on its own thread)
        mv12::own_end();
        fg12.slotOwnThread = 0;
    }
    if (fg12.quadHold.owns_lock())
        fg12.quadHold.unlock();
    if (fg12.context && fg12.slotOpen)
        release_all_and_flush();
    fg12.slotOpen = false;
    fg12.wraps.clear();
    fg12.outChain = XR_NULL_HANDLE;
    fg12.skips.clear();
    fg12.ranSlots = fg12.inPlaceSlots = fg12.warped = fg12.copied = 0;
    fg12.loggedImage = fg12.loggedInputFail = false;
    std::memset(fg12.loggedInput, 0, sizeof(fg12.loggedInput));
    std::lock_guard guard(fg12.create);
    fg12.nativeReady.store(false, std::memory_order_release);
    fg12.ready.store(false, std::memory_order_release);
    fg12.device.store(nullptr, std::memory_order_release);
    fg12.tried.store(false, std::memory_order_release);
    native_shutdown(fg12.native);
    if (fg12.context) {
        fg12.context->ClearState();
        fg12.context->Flush();
    }
    fg12.on12.Reset();
    fg12.context.Reset();
    fg12.device11.Reset();
}

}  // namespace simqvfr::layer
