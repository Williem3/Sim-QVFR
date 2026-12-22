// Frame generation on a D3D12 session (layer/framegen_d3d12.h): native D3D12 warp on a dedicated DIRECT command
// queue (default, [experiment] framegen_d3d12_native=1) with cross-queue fence sync against quad.queue, or D3D11On12
// fallback (framegen_d3d12_native=0, for A/B).
#include "layer/framegen_d3d12.h"

#include <d3d11on12.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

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
constexpr UINT kNativeDrawsPerFrame = 8;
constexpr UINT kNativeDescsPerDraw = 16;  // 15 SRVs (t0..t14) + 1 UAV (u1)
constexpr UINT kNativeDescsPerFrame = kNativeDrawsPerFrame * kNativeDescsPerDraw;
constexpr UINT kNativeCbStride = 1024;    // >= sizeof(WarpConstants) (720), 256-byte aligned
constexpr UINT kNativeRtvsPerFrame = 8;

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
    ComPtr<ID3DBlob> vsBlob, psBlob, pushPsBlob, lumaPsBlob;
    ComPtr<ID3D12PipelineState> pushPso, lumaPso, warpPso;
    DXGI_FORMAT warpPsoFormat = DXGI_FORMAT_UNKNOWN;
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
    if (n.fenceEvent && SUCCEEDED(n.fence->SetEventOnCompletion(val, n.fenceEvent)))
        WaitForSingleObject(n.fenceEvent, ms);
    done = n.fence->GetCompletedValue();
    return done != UINT64_MAX && done >= val;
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
bool native_compile(const char* entry, const char* profile, ComPtr<ID3DBlob>& out) {
    ComPtr<ID3DBlob> errors;
    if (SUCCEEDED(D3DCompile(kWarpShader, sizeof(kWarpShader) - 1, "framegen-warp-d3d12", nullptr, nullptr, entry,
                             profile, 0, 0, &out, &errors)))
        return true;
    logf("framegen: D3D12 native: shader %s compile failed: %s", entry,
         errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    return false;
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

void native_shutdown(NativeD3D12& n) {
    if (n.fence && n.fenceValue > 0)
        wait_native_fence(n, n.fenceValue, 500);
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

bool native_init(NativeD3D12& n, ID3D12Device* device, ID3D12CommandQueue* gameQueue) {
    n.device = device;
    n.gameQueue = gameQueue;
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
        !native_compile("push_ps", "ps_5_0", n.pushPsBlob) || !native_compile("luma_ps", "ps_5_0", n.lumaPsBlob))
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
                         n.lumaPso)) {
        log_line("framegen: D3D12 native: push/luma PSO creation failed");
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
    ComPtr<ID3DBlob> vs, ps, pushPs, lumaPs;
    const bool shadersOk = native_compile("vs", "vs_5_0", vs) && native_compile("ps", "ps_5_0", ps) &&
                           native_compile("push_ps", "ps_5_0", pushPs) && native_compile("luma_ps", "ps_5_0", lumaPs);
    const bool barriersOk = needs_psr_transition(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
                            needs_psr_transition(D3D12_RESOURCE_STATE_RENDER_TARGET) &&
                            !needs_psr_transition(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) &&
                            !needs_psr_transition(static_cast<D3D12_RESOURCE_STATES>(
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    return shadersOk && barriersOk && sizeof(WarpConstants) <= kNativeCbStride;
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
        for (auto& refs : n.slotRefs)
            refs.clear();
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
