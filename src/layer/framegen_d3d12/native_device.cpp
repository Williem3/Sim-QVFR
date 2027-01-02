// Frame generation on a D3D12 session: the native D3D12 warp's device side (shaders, pipeline states, texture ring,
// descriptors, fence waits, start and teardown, and the states kept past a session's end).
#include "layer/framegen_d3d12.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <mutex>

#include "log.h"
#include "layer/layer.h"
#include "layer/framegen_d3d12/state.h"
#include "quad/dxgi_formats.h"

namespace simqvfr::layer {

namespace framegen_d3d12_impl {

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

namespace {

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
}  // namespace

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

namespace {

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
}  // namespace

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

namespace {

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
std::mutex nativeKeptLock;
std::vector<NativeD3D12*>& nativeKept = *new std::vector<NativeD3D12*>();
constexpr DWORD kNativeShutdownWaitMs = 500;
}  // namespace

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
void native_shutdown(NativeD3D12& n, bool keepOnTimeout) {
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

bool native_init(NativeD3D12& n, ID3D12Device* device, ID3D12CommandQueue* gameQueue, const SelftestShaders* shaders) {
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
    if (shaders) {
        n.vsBlob = shaders->vs;
        n.psBlob = shaders->ps;
        n.pushPsBlob = shaders->push;
        n.lumaPsBlob = shaders->luma;
        n.distPsBlob = shaders->dist;
        n.interpPsBlob = shaders->interp;
    } else if (!native_compile("vs", "vs_5_0", n.vsBlob) || !native_compile("ps", "ps_5_0", n.psBlob) ||
               !native_compile("push_ps", "ps_5_0", n.pushPsBlob) ||
               !native_compile("luma_ps", "ps_5_0", n.lumaPsBlob) ||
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

}  // namespace framegen_d3d12_impl

using namespace framegen_d3d12_impl;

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

}  // namespace simqvfr::layer
