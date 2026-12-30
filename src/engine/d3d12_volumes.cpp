// The vector helper's moving volumes on D3D12 (engine/d3d12_volumes.h): D3D11's passes (vectors_service/volumes.cpp and
// vectors_service.cpp) with the same shader text and bytecode, the same CPU checks and log text (vectors_volumes.h),
// recorded into a D3D12 command list. What D3D12 changes: no state getters (the caller sets its own again), no fence
// on the caller's list (data the GPU reads later lives in buffers kept for several frames; late counts are read from
// a readback buffer once its sentinels are gone), resource states handed by the caller and put back.
#include "engine/d3d12_volumes.h"

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "engine/dlss_math.h"
#include "engine/vectors_service/shaders.h"
#include "engine/vectors_volumes.h"
#include "log.h"
#include "mod_api/mod.hpp"

namespace simqvfr::d3d12_volumes {

namespace {

using Microsoft::WRL::ComPtr;
using vectors::VolumeInputBase;
using vectors::VolumeRecord;
using vectors::vectors_impl::kMaxVolumes;
using vectors::vectors_impl::kPrepHeight;
using vectors::vectors_impl::kPrepWidth;
using vectors::vectors_impl::VolConstants;
namespace dlss = simqvfr::dlss;

constexpr unsigned kCameraBytes = 16384;            // the GPU cameras' cbuffers as the shader declares them
constexpr unsigned kTableSize = 7;                  // t0-t6
constexpr unsigned kSrvRing = 4096;                 // descriptors, reused in turn (a call uses at most 8 tables)
constexpr unsigned kCbSlot = 1024, kCbSlots = 512;  // constants, reused in turn (a call uses at most 8)
constexpr unsigned kRtvRing = 32, kDsvRing = 8;     // CPU descriptors, read when recorded
constexpr unsigned long long kReuseFrames = 8;      // frames before a set's buffers may be written again
constexpr unsigned long long kProbeGiveUp = 120;    // frames before a probe whose copy never ran is let go

struct Tex {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    UINT w = 0, h = 0;
};

struct VolumeSet;

// One set paired with its frame before (VolumeSet's, as D3D11's Pairing): the textures are written on `list`.
struct Pairing {
    const VolumeSet* before = nullptr;
    unsigned long long beforeGeneration = 0;
    int mode = 0;
    bool nearest = false;
    float maxMove = 0;
    ID3D12GraphicsCommandList* list = nullptr;
    unsigned long long frame = 0;
    Tex texture, spare;
};

// One call's volumes as the shaders take them: shapes and numbers in an upload buffer the GPU reads (written once, by
// the CPU, never read back), or the mod's buffer copied into a default buffer on the list.
struct VolumeSet {
    unsigned long long generation = 0, frame = 0, serial = 0, lastUsed = 0;
    ID3D12GraphicsCommandList* list = nullptr;
    uint64_t sig = 0;
    unsigned count = 0, matrixCount = 0;
    int maxDepth = 0;
    std::vector<VolumeRecord> records;
    float layout[4] = {};
    ComPtr<ID3D12Resource> upload, matrices, handed;
    UINT64 uploadBytes = 0, gpuBytes = 0;
    uint8_t* mapped = nullptr;
    UINT64 shapesAt = 0, matricesAt = 0, handedAt = 0;  // in `upload` (numbers)
    UINT64 matrixBytes = 0;
    bool numbers = false, beforeHanded = false;
    std::vector<Pairing> pairings;
};

struct Slot {
    Tex prep;
    ComPtr<ID3D12Resource> readback;  // 2 x 4096 bytes: the pairing row, this view's validity row
    bool volPending = false;
    unsigned long long volCopiedAt = 0, volCopiedFrame = 0, calls = 0;
    unsigned volProbeCount = 0;
    float volProbeMaxMove = 0;
    uint32_t volProbeGroups[8] = {};
    std::vector<char> volProbeParent;
    std::map<std::string, unsigned long long> volSaid;
    std::string volForm, volProbeKey, volProbeForm;
    int latePaired = -1, lateJumped = -1, lateUnpaired = -1, lateNoInverse = -1, lateGeneral = -1, lateParent = -1;
    unsigned long long lateAt = 0, volLoggedAt = 0;
    std::shared_ptr<VolumeSet> volNow, volBefore;
    uint64_t volSig = 0;
    bool called = false;
    unsigned long long frame = 0, serial = 0;
    ComPtr<ID3D12Resource> cameras[4];  // GPU cameras: the core's copies (as D3D11's Slot::cameras)
    int cameraNow = -1, cameraBefore = -1;
};

struct Blobs {
    ComPtr<ID3DBlob> fullVs, pair, prep, prepGpu, proxyVs, proxyPs, selftest;
    std::string errors;
    unsigned long long ms = 0;
};

struct Depth {
    UINT w = 0, h = 0;
    unsigned long long used = 0;
    ComPtr<ID3D12Resource> res;
};

struct State {
    std::mutex mutex, compileMutex;
    std::shared_future<Blobs> blobs;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pairPso, prepPso, prepGpuPso, proxyPso, selfPso;
    bool failed = false, stateSaid = false;
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap, dsvHeap;
    UINT srvInc = 0, rtvInc = 0, dsvInc = 0, srvCursor = 0, rtvCursor = 0, dsvCursor = 0;
    ComPtr<ID3D12Resource> cbRing;
    uint8_t* cbMapped = nullptr;
    UINT cbCursor = 0;
    std::vector<Depth> depths;
    std::vector<std::shared_ptr<VolumeSet>> pool, current;
    unsigned long long currentFrame = ~0ull, currentSerial = 0, generations = 0, depthUses = 0;
    ID3D12GraphicsCommandList* currentList = nullptr;
    Slot slots[4][2];
    Tex selfTarget;
    ComPtr<ID3D12Resource> selfRead;
    int selfState = 0;  // 0 not run, 1 drawn (read back later), 2 said
    unsigned long long selfFrame = 0;
    uint64_t bytes = 0;
};

State& st() {
    static State s;
    return s;
}

const char* purpose_text(int purpose) {
    return purpose == SQVFR_VECTORS_FRAMEGEN   ? "frame generation"
           : purpose == SQVFR_VECTORS_UPSCALER ? "upscaler"
                                               : "?";
}

// As D3D11's volume_note: each reason once per view and purpose, then every 1000th time.
void note(const char* mod, int view, int purpose, Slot& slot, const std::string& key, const std::string& text) {
    const unsigned long long n = ++slot.volSaid[key];
    if (n != 1 && n % 1000 != 0) return;
    logf("vectors: %s: view %d (%s): volumes: %s (%llu so far)", mod, view, purpose_text(purpose), text.c_str(), n);
}

std::shared_future<Blobs> blobs(State& s) {
    std::lock_guard guard(s.compileMutex);
    if (!s.blobs.valid())
        s.blobs = std::async(std::launch::async, [] {
                      Blobs b;
                      const unsigned long long start = GetTickCount64();
                      ComPtr<ID3DBlob> errors;
                      const D3D_SHADER_MACRO gpu[] = {{"GPU_CAMERA", "1"}, {nullptr, nullptr}};
                      const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
                      using vectors::vectors_impl::kShader;
                      using vectors::vectors_impl::kVolumeShader;
                      const auto compile = [&](const char* text, size_t n, const D3D_SHADER_MACRO* defines,
                                               const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
                          return SUCCEEDED(D3DCompile(text, n, "vectors_volumes", defines, nullptr, entry, target,
                                                      flags, 0, &out, &errors));
                      };
                      const size_t nv = sizeof(kVolumeShader) - 1;
                      if (!compile(kShader, sizeof(kShader) - 1, nullptr, "vs", "vs_5_0", b.fullVs) ||
                          !compile(kVolumeShader, nv, nullptr, "pair", "ps_5_0", b.pair) ||
                          !compile(kVolumeShader, nv, nullptr, "prep", "ps_5_0", b.prep) ||
                          !compile(kVolumeShader, nv, gpu, "prep", "ps_5_0", b.prepGpu) ||
                          !compile(kVolumeShader, nv, nullptr, "proxy_vs", "vs_5_0", b.proxyVs) ||
                          !compile(kVolumeShader, nv, nullptr, "proxy_ps", "ps_5_0", b.proxyPs) ||
                          !compile(kVolumeShader, nv, nullptr, "selftest", "ps_5_0", b.selftest)) {
                          b = Blobs{};
                          b.errors = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "";
                      }
                      b.ms = GetTickCount64() - start;
                      return b;
                  }).share();
    return s.blobs;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    return br;
}
void to_state(ID3D12GraphicsCommandList* cl, Tex& t, D3D12_RESOURCE_STATES s) {
    if (!t.res || t.state == s) return;
    const D3D12_RESOURCE_BARRIER b = transition(t.res.Get(), t.state, s);
    cl->ResourceBarrier(1, &b);
    t.state = s;
}

ComPtr<ID3D12Resource> make_buffer(State& s, D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes, rd.Height = 1, rd.DepthOrArraySize = 1, rd.MipLevels = 1, rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    if (FAILED(s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    s.bytes += bytes;
    return r;
}
bool make_tex(State& s, Tex& t, UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
              D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear = nullptr) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w, rd.Height = h, rd.DepthOrArraySize = 1, rd.MipLevels = 1, rd.Format = fmt, rd.SampleDesc.Count = 1;
    rd.Flags = flags;
    if (FAILED(s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, clear, IID_PPV_ARGS(&t.res))))
        return false;
    t.state = state, t.w = w, t.h = h;
    s.bytes += static_cast<uint64_t>(w) * h * (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ? 16 : 4);
    return true;
}

void reset(State& s) {
    for (auto& row : s.slots)
        for (Slot& slot : row) slot = Slot{};
    if (s.cbRing && s.cbMapped) s.cbRing->Unmap(0, nullptr);
    s.cbMapped = nullptr;
    s.cbRing.Reset();
    s.pool.clear(), s.current.clear(), s.depths.clear();
    s.currentFrame = ~0ull, s.currentSerial = 0, s.currentList = nullptr;
    s.root.Reset(), s.pairPso.Reset(), s.prepPso.Reset(), s.prepGpuPso.Reset(), s.proxyPso.Reset(), s.selfPso.Reset();
    s.srvHeap.Reset(), s.rtvHeap.Reset(), s.dsvHeap.Reset();
    s.selfTarget = Tex{}, s.selfRead.Reset(), s.selfState = 0;
    s.failed = false, s.stateSaid = false;
    s.device.Reset();
    s.bytes = 0;
}

// The device objects: 1 made, 0 the shaders still being compiled, -1 can't be made (said once).
int ensure_device(State& s, ID3D12Device* dev) {
    if (s.device.Get() != dev) reset(s), s.device = dev;
    if (s.proxyPso) return 1;
    if (s.failed) return -1;
    const std::shared_future<Blobs> f = blobs(s);
    if (f.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    const Blobs& b = f.get();
    const auto fail = [&](const char* what) {
        s.failed = true;
        logf("d3d12 vectors: the volume shaders couldn't be made on this device (%s)%s%s", what,
             b.errors.empty() ? "" : ": ", b.errors.c_str());
        return -1;
    };
    if (!b.proxyPs) return fail("compile");
    // b0 the constants, t0-t6 a table, b1-b2 the GPU cameras' copies.
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV, range.NumDescriptors = kTableSize;
    D3D12_ROOT_PARAMETER params[4] = {};
    for (int i : {0, 2, 3}) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[i].Descriptor.ShaderRegister = i == 0 ? 0 : i - 1;
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 4, rsd.pParameters = params;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&s.root))))
        return fail("root signature");
    const auto pso = [&](const ComPtr<ID3DBlob>& vs, const ComPtr<ID3DBlob>& ps, DXGI_FORMAT rt, bool depth,
                         ComPtr<ID3D12PipelineState>& out) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = s.root.Get();
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;  // (as D3D11's rasterizer state)
        d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthEnable = depth ? TRUE : FALSE;
        d.DepthStencilState.DepthWriteMask = depth ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = rt;
        d.DSVFormat = depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
        d.SampleDesc.Count = 1;
        return SUCCEEDED(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out)));
    };
    const DXGI_FORMAT f4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
    if (!pso(b.fullVs, b.pair, f4, false, s.pairPso) || !pso(b.fullVs, b.prep, f4, false, s.prepPso) ||
        !pso(b.fullVs, b.prepGpu, f4, false, s.prepGpuPso) || !pso(b.fullVs, b.selftest, f4, false, s.selfPso) ||
        !pso(b.proxyVs, b.proxyPs, DXGI_FORMAT_R16G16_FLOAT, true, s.proxyPso))
        return fail("pipelines");
    const auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n, bool visible, ComPtr<ID3D12DescriptorHeap>& out) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = type, hd.NumDescriptors = n;
        hd.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        return SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out)));
    };
    if (!heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvRing, true, s.srvHeap) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvRing, false, s.rtvHeap) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvRing, false, s.dsvHeap))
        return fail("descriptor heaps");
    s.srvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s.rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    s.dsvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    s.cbRing = make_buffer(s, D3D12_HEAP_TYPE_UPLOAD, static_cast<UINT64>(kCbSlot) * kCbSlots,
                           D3D12_RESOURCE_STATE_GENERIC_READ);
    void* p = nullptr;
    const D3D12_RANGE none{0, 0};
    if (!s.cbRing || FAILED(s.cbRing->Map(0, &none, &p))) return fail("constants");
    s.cbMapped = static_cast<uint8_t*>(p);
    D3D12_CLEAR_VALUE c{};
    c.Format = f4;
    if (!make_tex(s, s.selfTarget, 4, 1, f4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_RENDER_TARGET) ||
        !(s.selfRead = make_buffer(s, D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST)))
        return fail("the self-test's target");
    logf("d3d12 vectors: the volume shaders made on this device (compiled in %llu ms on a thread of their own)", b.ms);
    return 1;
}

// The constants into the ring (write-only memory): their GPU address.
D3D12_GPU_VIRTUAL_ADDRESS constants(State& s, const VolConstants& k) {
    const UINT64 off = static_cast<UINT64>(s.cbCursor++ % kCbSlots) * kCbSlot;
    std::memcpy(s.cbMapped + off, &k, sizeof(k));
    return s.cbRing->GetGPUVirtualAddress() + off;
}

// What a table slot holds: a texture (with its format), a float4 buffer range, or nothing.
struct Srv {
    ID3D12Resource* res = nullptr;
    DXGI_FORMAT fmt = DXGI_FORMAT_R32G32B32A32_FLOAT;
    bool buffer = false;
    UINT64 first = 0;  // float4s
    UINT count = 0;
};
Srv tex_srv(ID3D12Resource* r, DXGI_FORMAT f) {
    Srv v;
    v.res = r, v.fmt = f;
    return v;
}
Srv buf_srv(ID3D12Resource* r, UINT64 offsetBytes, UINT64 bytes) {
    Srv v;
    v.res = r, v.buffer = true, v.first = offsetBytes / 16, v.count = static_cast<UINT>(bytes / 16);
    return v;
}
// t0-t6 written into the ring: the table's GPU handle. t0, t1, t6 are Texture2Ds, t2-t5 Buffer<float4>s.
D3D12_GPU_DESCRIPTOR_HANDLE table(State& s, const Srv (&in)[kTableSize]) {
    if (s.srvCursor + kTableSize > kSrvRing) s.srvCursor = 0;
    const UINT base = s.srvCursor;
    s.srvCursor += kTableSize;
    for (UINT i = 0; i < kTableSize; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = s.srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(base + i) * s.srvInc;
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        const bool buffer = i >= 2 && i <= 5;
        if (buffer) {
            d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Buffer.FirstElement = in[i].res ? in[i].first : 0;
            d.Buffer.NumElements = in[i].res ? in[i].count : 1;
        } else {
            d.Format = in[i].res ? in[i].fmt : (i == 0 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT);
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipLevels = 1;
        }
        s.device->CreateShaderResourceView(in[i].res, &d, h);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE g = s.srvHeap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += static_cast<UINT64>(base) * s.srvInc;
    return g;
}
D3D12_CPU_DESCRIPTOR_HANDLE rtv(State& s, ID3D12Resource* r, DXGI_FORMAT f) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = s.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(s.rtvCursor++ % kRtvRing) * s.rtvInc;
    D3D12_RENDER_TARGET_VIEW_DESC d{};
    d.Format = f, d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    s.device->CreateRenderTargetView(r, &d, h);
    return h;
}
// The proxy pass's depth, one per view size (as D3D11's: a few kept, the least recently used let go).
D3D12_CPU_DESCRIPTOR_HANDLE depth_target(State& s, UINT w, UINT h, bool& ok) {
    ++s.depthUses;
    Depth* use = nullptr;
    for (Depth& d : s.depths)
        if (d.w == w && d.h == h) use = &d;
    if (!use) {
        Depth made;
        Tex t;
        D3D12_CLEAR_VALUE c{};
        c.Format = DXGI_FORMAT_D32_FLOAT, c.DepthStencil.Depth = 1.0f;
        if (!make_tex(s, t, w, h, DXGI_FORMAT_D32_FLOAT,
                      D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE,
                      D3D12_RESOURCE_STATE_DEPTH_WRITE, &c)) {
            ok = false;
            return {};
        }
        made.w = w, made.h = h, made.res = t.res;
        if (s.depths.size() >= 4)
            s.depths.erase(std::min_element(s.depths.begin(), s.depths.end(),
                                            [](const Depth& a, const Depth& b) { return a.used < b.used; }));
        s.depths.push_back(made);
        use = &s.depths.back();
    }
    use->used = s.depthUses;
    D3D12_CPU_DESCRIPTOR_HANDLE hd = s.dsvHeap->GetCPUDescriptorHandleForHeapStart();
    hd.ptr += static_cast<SIZE_T>(s.dsvCursor++ % kDsvRing) * s.dsvInc;
    D3D12_DEPTH_STENCIL_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_D32_FLOAT, d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    s.device->CreateDepthStencilView(use->res.Get(), &d, hd);
    ok = true;
    return hd;
}

void viewport(ID3D12GraphicsCommandList* cl, UINT w, UINT h) {
    const D3D12_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
    const D3D12_RECT sc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
}

bool upload_heap(ID3D12Resource* r) {
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    return SUCCEEDED(r->GetHeapProperties(&hp, &hf)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD;
}
// A copy from the caller's buffer in `state`: into COPY_SOURCE and back (none for an upload heap, or a state that
// already allows copying from it).
struct CopyFrom {
    ID3D12GraphicsCommandList* cl;
    ID3D12Resource* r;
    D3D12_RESOURCE_STATES state;
    bool barrier;
    CopyFrom(ID3D12GraphicsCommandList* l, ID3D12Resource* res, int32_t handed)
        : cl(l), r(res), state(static_cast<D3D12_RESOURCE_STATES>(handed)) {
        barrier = !upload_heap(r) && !(state & D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (barrier) {
            const D3D12_RESOURCE_BARRIER b = transition(r, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cl->ResourceBarrier(1, &b);
        }
    }
    ~CopyFrom() {
        if (barrier) {
            const D3D12_RESOURCE_BARRIER b = transition(r, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
            cl->ResourceBarrier(1, &b);
        }
    }
};
// A copy into one of our buffers (they rest in COMMON; reads promote them).
void copy_into(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src, UINT64 at, UINT64 bytes,
               int32_t srcState) {
    D3D12_RESOURCE_BARRIER b = transition(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->ResourceBarrier(1, &b);
    {
        CopyFrom from(cl, src, srcState);
        cl->CopyBufferRegion(dst, 0, src, at, bytes);
    }
    b = transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    cl->ResourceBarrier(1, &b);
}

// A D3D12 volume buffer as the core takes it, or why not (D3D11's volume_buffer_problem's checks and words).
std::string buffer_problem(void* p, const char* which, const SqvfrVectorsView& in, unsigned count, ID3D12Device* device,
                           ComPtr<ID3D12Resource>& out, unsigned& region, std::string& key) {
    char why[256];
    if (FAILED(static_cast<IUnknown*>(p)->QueryInterface(IID_PPV_ARGS(&out)))) {
        key = std::string(which) + ": not a buffer";
        std::snprintf(why, sizeof(why), "the %s isn't an ID3D12Resource", which);
        return why;
    }
    const D3D12_RESOURCE_DESC desc = out->GetDesc();
    ComPtr<ID3D12Device> d;
    out->GetDevice(IID_PPV_ARGS(&d));
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (SUCCEEDED(out->GetHeapProperties(&hp, &hf)) && hp.Type == D3D12_HEAP_TYPE_READBACK)) {
        key = std::string(which) + ": not a buffer";
        std::snprintf(why, sizeof(why),
                      "the %s isn't a buffer the core can copy from (a texture, or a readback heap's)", which);
        return why;
    }
    if (d.Get() != device) {
        key = std::string(which) + ": another device";
        std::snprintf(why, sizeof(why), "the %s belongs to another device than the context's", which);
        return why;
    }
    if (in.volumeOffset % 16 || in.volumeStride % 16 || in.volumeStride < 64) {
        key = std::string(which) + ": offset or stride";
        std::snprintf(why, sizeof(why),
                      "the %s's offset %u or stride %u isn't usable (multiples of 16, the stride at least 64)", which,
                      in.volumeOffset, in.volumeStride);
        return why;
    }
    const unsigned long long bytes = static_cast<unsigned long long>(count - 1) * in.volumeStride + 64;
    if (bytes > vectors::kVolumeBufferMax) {
        key = std::string(which) + ": over the copy cap";
        std::snprintf(why, sizeof(why),
                      "the %s's %u matrices every %u bytes span %llu bytes (the core copies at most %u: copy just the "
                      "matrices into a compact buffer of your own)",
                      which, count, in.volumeStride, bytes, vectors::kVolumeBufferMax);
        return why;
    }
    if (in.volumeOffset + bytes > desc.Width) {
        key = std::string(which) + ": past the end";
        std::snprintf(why, sizeof(why), "the %s is %llu bytes: %u matrices from byte %u every %u bytes don't fit",
                      which, static_cast<unsigned long long>(desc.Width), count, in.volumeOffset, in.volumeStride);
        return why;
    }
    region = static_cast<unsigned>(bytes);
    return "";
}

struct Input : VolumeInputBase {
    ComPtr<ID3D12Resource> buffer, bufferBefore;
};

std::shared_ptr<VolumeSet> acquire_set(State& s, unsigned long long frame) {
    for (const std::shared_ptr<VolumeSet>& p : s.pool)
        if (p.use_count() == 1 && (p->lastUsed == 0 || frame >= p->lastUsed + kReuseFrames)) return p;
    if (s.pool.size() >= 64) return nullptr;
    s.pool.push_back(std::make_shared<VolumeSet>());
    return s.pool.back();
}

UINT64 align256(UINT64 v) {
    return (v + 255) / 256 * 256;
}

// This call's set: the one made earlier on this list in this frame and pose sample for the same input, or one made
// now (D3D11's volume_set).
std::shared_ptr<VolumeSet> volume_set(State& s, ID3D12GraphicsCommandList* cl, Input& vi, unsigned long long frame,
                                      unsigned long long serial, int32_t state, int32_t stateBefore,
                                      UINT64 offsetBefore) {
    if (frame != s.currentFrame || serial != s.currentSerial || cl != s.currentList) s.current.clear();
    s.currentFrame = frame, s.currentSerial = serial, s.currentList = cl;
    for (const std::shared_ptr<VolumeSet>& p : s.current)
        if (p->sig == vi.sig) {
            p->lastUsed = frame;
            return p;
        }
    std::shared_ptr<VolumeSet> set = acquire_set(s, frame);
    if (!set) return nullptr;
    VolumeSet& v = *set;
    v.generation = ++s.generations;
    for (Pairing& p : v.pairings) p.before = nullptr;
    const unsigned n = static_cast<unsigned>(vi.records.size());
    std::vector<float> shapes;
    vectors::shape_floats(vi.records, shapes);
    const UINT64 shapeBytes = shapes.size() * sizeof(float);
    const UINT64 bytes = vi.numbers ? static_cast<UINT64>(vi.matrixCount) * 128 : vi.region;
    const UINT64 need = align256(shapeBytes) + (vi.numbers ? align256(bytes) * (vi.beforeHanded ? 2 : 1) : 0);
    if (v.uploadBytes < need) {
        if (v.upload) s.bytes -= (std::min)(s.bytes, v.uploadBytes);
        v.upload.Reset(), v.mapped = nullptr, v.uploadBytes = 0;
        const UINT64 size = (std::max)(need, static_cast<UINT64>(65536));
        v.upload = make_buffer(s, D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* p = nullptr;
        const D3D12_RANGE none{0, 0};
        if (!v.upload || FAILED(v.upload->Map(0, &none, &p))) return v.upload.Reset(), nullptr;
        v.mapped = static_cast<uint8_t*>(p), v.uploadBytes = size;
    }
    if (!vi.numbers && v.gpuBytes < bytes) {
        if (v.matrices) s.bytes -= (std::min)(s.bytes, v.gpuBytes * 2);
        const UINT64 size = (std::max)(bytes, static_cast<UINT64>(16384));
        v.matrices = make_buffer(s, D3D12_HEAP_TYPE_DEFAULT, size, D3D12_RESOURCE_STATE_COMMON);
        v.handed = make_buffer(s, D3D12_HEAP_TYPE_DEFAULT, size, D3D12_RESOURCE_STATE_COMMON);
        if (!v.matrices || !v.handed) return v.gpuBytes = 0, nullptr;
        v.gpuBytes = size;
    }
    v.count = n, v.matrixCount = vi.matrixCount, v.records = vi.records, v.sig = vi.sig, v.maxDepth = vi.maxDepth;
    v.frame = frame, v.serial = serial, v.lastUsed = frame, v.list = cl;
    v.numbers = vi.numbers, v.beforeHanded = vi.beforeHanded, v.matrixBytes = bytes;
    // (write-only: the upload memory is never read on the CPU)
    v.shapesAt = 0;
    std::memcpy(v.mapped, shapes.data(), shapeBytes);
    if (vi.numbers) {
        v.matricesAt = align256(shapeBytes);
        std::memcpy(v.mapped + v.matricesAt, vi.now.data(), bytes);
        v.handedAt = v.matricesAt + align256(bytes);
        if (vi.beforeHanded) std::memcpy(v.mapped + v.handedAt, vi.before.data(), bytes);
        v.layout[0] = 8, v.layout[1] = 1, v.layout[2] = 0;
    } else {  // the range from the first matrix on: matrix i at i x stride in the copy
        copy_into(cl, v.matrices.Get(), vi.buffer.Get(), vi.offset, vi.region, state);
        if (vi.beforeHanded) copy_into(cl, v.handed.Get(), vi.bufferBefore.Get(), offsetBefore, vi.region, stateBefore);
        v.layout[0] = static_cast<float>(vi.stride / 16), v.layout[1] = 0;
        v.layout[2] = vi.columnMajor ? 1.0f : 0.0f;
    }
    v.layout[3] = 0;
    s.current.push_back(set);
    return set;
}

Srv matrices_srv(const VolumeSet& v, bool handed) {
    if (v.numbers)
        return buf_srv(v.upload.Get(), handed ? v.handedAt : v.matricesAt, (std::max)(v.matrixBytes, UINT64(16)));
    return buf_srv(handed ? v.handed.Get() : v.matrices.Get(), 0, v.gpuBytes);
}
Srv shapes_srv(const VolumeSet& v) {
    return buf_srv(v.upload.Get(), v.shapesAt, static_cast<UINT64>(v.count) * 80);
}

// The pairing of `now` with its frame before (D3D11's volume_pairing), on this list.
Pairing* volume_pairing(State& s, ID3D12GraphicsCommandList* cl, VolumeSet& now, const VolumeSet* before, int mode,
                        bool nearest, float maxMove, unsigned long long frame) {
    const VolumeSet* key = mode == 2 ? before : &now;
    const unsigned long long generation = key->generation;
    nearest = nearest && mode == 2;  // (a frame before handed pairs by index)
    Pairing* use = nullptr;
    for (Pairing& p : now.pairings)
        if (p.before == key && p.beforeGeneration == generation && p.mode == mode && p.nearest == nearest &&
            p.maxMove == maxMove && p.list == cl && p.frame == frame)
            return &p;
    for (Pairing& p : now.pairings)
        if (!p.before) use = &p;
    if (!use) {
        if (now.pairings.size() >= 4) now.pairings.erase(now.pairings.begin());
        now.pairings.emplace_back();
        use = &now.pairings.back();
    }
    const int passes = nearest ? now.maxDepth + 1 : 1;
    const DXGI_FORMAT f4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
    if ((!use->texture.res && !make_tex(s, use->texture, kMaxVolumes, 1, f4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET)) ||
        (passes > 1 && !use->spare.res &&
         !make_tex(s, use->spare, kMaxVolumes, 1, f4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_RENDER_TARGET)))
        return nullptr;
    use->before = key, use->beforeGeneration = generation, use->mode = mode, use->nearest = nearest;
    use->maxMove = maxMove, use->list = cl, use->frame = frame;
    const VolumeSet& b = mode == 2 ? *before : now;
    VolConstants k{};
    k.counts[0] = static_cast<float>(now.count);
    k.counts[1] = mode == 0 ? 0.0f : static_cast<float>(b.count);
    k.counts[2] = nearest ? 1.0f : 0.0f, k.counts[3] = maxMove;
    std::memcpy(k.nowLayout, now.layout, sizeof(k.nowLayout));
    k.nowLayout[3] = vectors::kDefaultMoveRadii;
    std::memcpy(k.beforeLayout, b.layout, sizeof(k.beforeLayout));
    cl->SetPipelineState(s.pairPso.Get());
    viewport(cl, kMaxVolumes, 1);
    for (int pass = 0; pass < passes; ++pass) {  // the last pass writes `texture`
        const bool toMain = (passes - 1 - pass) % 2 == 0;
        Tex& target = toMain ? use->texture : use->spare;
        Tex* last = pass == 0 ? nullptr : toMain ? &use->spare : &use->texture;
        k.beforeLayout[3] = static_cast<float>(pass);
        to_state(cl, target, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (last) to_state(cl, *last, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const Srv t[kTableSize] = {{},
                                   {},
                                   shapes_srv(now),
                                   shapes_srv(b),
                                   matrices_srv(now, false),
                                   mode == 1 ? matrices_srv(now, true) : matrices_srv(b, false),
                                   last ? tex_srv(last->res.Get(), f4) : Srv{}};
        cl->SetGraphicsRootConstantBufferView(0, constants(s, k));
        cl->SetGraphicsRootDescriptorTable(1, table(s, t));
        const D3D12_CPU_DESCRIPTOR_HANDLE h = rtv(s, target.res.Get(), f4);
        cl->OMSetRenderTargets(1, &h, FALSE, nullptr);
        cl->DrawInstanced(3, 1, 0, 0);
    }
    to_state(cl, use->texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return use;
}

void fill_nan(ID3D12Resource* r, UINT64 bytes) {
    void* p = nullptr;
    const D3D12_RANGE none{0, 0};
    if (FAILED(r->Map(0, &none, &p))) return;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (UINT64 i = 0; i < bytes / 4; ++i) static_cast<float*>(p)[i] = nan;
    const D3D12_RANGE all{0, static_cast<SIZE_T>(bytes)};
    r->Unmap(0, &all);
}
// A readback buffer's floats, once every one of them was written (no NaN sentinel left); false: not yet.
bool read_done(ID3D12Resource* r, float* out, size_t n) {
    void* p = nullptr;
    const D3D12_RANGE all{0, n * sizeof(float)};
    if (FAILED(r->Map(0, &all, &p))) return false;
    std::memcpy(out, p, n * sizeof(float));
    const D3D12_RANGE none{0, 0};
    r->Unmap(0, &none);
    for (size_t i = 0; i < n; ++i)
        if (out[i] != out[i]) return false;
    return true;
}

void self_test_draw(State& s, ID3D12GraphicsCommandList* cl, unsigned long long frame) {
    VolConstants k{};
    const vectors::SelfTest t = vectors::self_test();
    std::memcpy(&k, t.in, sizeof(t.in));
    fill_nan(s.selfRead.Get(), 64);
    cl->SetPipelineState(s.selfPso.Get());
    to_state(cl, s.selfTarget, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const Srv none[kTableSize] = {};
    cl->SetGraphicsRootConstantBufferView(0, constants(s, k));
    cl->SetGraphicsRootDescriptorTable(1, table(s, none));
    const D3D12_CPU_DESCRIPTOR_HANDLE h = rtv(s, s.selfTarget.res.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
    cl->OMSetRenderTargets(1, &h, FALSE, nullptr);
    viewport(cl, 4, 1);
    cl->DrawInstanced(3, 1, 0, 0);
    to_state(cl, s.selfTarget, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{s.selfTarget.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION dst{s.selfRead.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 1, 1, 256};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    s.selfState = 1, s.selfFrame = frame;
}
void self_test_read(State& s, unsigned long long frame) {
    if (s.selfState != 1) return;
    float got[16];
    if (!read_done(s.selfRead.Get(), got, 16)) {
        if (frame > s.selfFrame + kProbeGiveUp) s.selfState = 0;  // (its list never ran: drawn again)
        return;
    }
    s.selfState = 2;
    double worst = 0;
    if (vectors::self_test_holds(got, vectors::self_test(), worst))
        logf(
            "d3d12 vectors: the volume shaders' precise arithmetic holds on this device (10 km from the origin: %.2g "
            "units off)",
            worst);
    else
        logf(
            "d3d12 vectors: the volume shaders' precise arithmetic does not hold on this device: object vectors far "
            "from the origin lose precision (about %.2f px at 10 km for an object 10 units away in a 2600-pixel eye; "
            "%.2g units off; an error-free sum's error gave %g, wanted 1)",
            worst / 10.0 * 1500.0, worst, got[1]);
}

// The late probe (D3D11's volume_read_late): what the GPU made of a call some frames ago, never waited for.
void read_late(State& s, const char* mod, int view, int purpose, Slot& slot, unsigned long long frame) {
    if (!slot.volPending || frame < slot.volCopiedFrame + 1) return;
    std::vector<float> both(kMaxVolumes * 8);
    if (!read_done(slot.readback.Get(), both.data(), both.size())) {
        if (frame > slot.volCopiedFrame + kProbeGiveUp) slot.volPending = false;
        return;
    }
    slot.volPending = false;
    const float* pairing = both.data();
    const float* info = both.data() + kMaxVolumes * 4;
    const vectors::LateCounts c = vectors::late_counts(pairing, info, slot.volProbeCount, slot.volProbeParent);
    slot.latePaired = c.paired, slot.lateJumped = c.jumped, slot.lateUnpaired = c.unpaired;
    slot.lateNoInverse = c.noInverse, slot.lateGeneral = c.general, slot.lateParent = c.throughParent;
    slot.lateAt = slot.volCopiedAt;
    const std::string key = vectors::late_key(slot.volProbeForm, c);
    if (key == slot.volProbeKey) return;
    slot.volProbeKey = key;
    slot.volLoggedAt = slot.calls;
    std::string limit;
    const std::string each =
        vectors::late_details(pairing, info, slot.volProbeCount, slot.volProbeGroups, slot.volProbeMaxMove, limit);
    (void)s;
    logf(
        "vectors: %s: view %d (%s): volumes (read back %llu calls late): %u in the set, %d paired (%d through a "
        "parent, %d through the "
        "general inverse), %d moved further than %s a frame, %d without a pair, %d with a matrix that can't be used%s",
        mod, view, purpose_text(purpose), slot.calls - slot.volCopiedAt, slot.volProbeCount, c.paired, c.throughParent,
        c.general, c.jumped, limit.c_str(), c.unpaired, c.noInverse, each.c_str());
}

void to_floats(const dlss::M4& m, float (&out)[16]) {
    for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(m[i]);
}
dlss::M4 m4(const double* m) {
    dlss::M4 r;
    for (int i = 0; i < 16; ++i) r[i] = m[i];
    return r;
}
dlss::M4 post_of(const double (&m)[16]) {
    for (double v : m)
        if (v != 0) return m4(m);
    return dlss::identity();
}

// A GPU camera buffer as the volumes take it (D3D11's camera checks, for an ID3D12Resource), or why not.
std::string camera_problem(void* p, const char* which, const SqvfrVectorsView& in, ID3D12Device* device,
                           ComPtr<ID3D12Resource>& out) {
    char why[256];
    if (FAILED(static_cast<IUnknown*>(p)->QueryInterface(IID_PPV_ARGS(&out))) ||
        out->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        std::snprintf(why, sizeof(why), "the %s isn't an ID3D12Resource buffer", which);
        return why;
    }
    ComPtr<ID3D12Device> d;
    out->GetDevice(IID_PPV_ARGS(&d));
    if (d.Get() != device) {
        std::snprintf(why, sizeof(why), "the %s belongs to another device than the list's", which);
        return why;
    }
    const UINT64 bytes = (std::min)(out->GetDesc().Width, static_cast<UINT64>(kCameraBytes));
    if (in.viewOffset % 16 || in.projectionOffset % 16 || in.viewOffset + 64ull > bytes ||
        in.projectionOffset + 64ull > bytes || (in.cameraLayout & ~1u)) {
        std::snprintf(why, sizeof(why),
                      "the %s's view offset %u or projection offset %u isn't inside its first %llu bytes (each a "
                      "64-byte matrix at a multiple of 16), or a layout bit the core doesn't know",
                      which, in.viewOffset, in.projectionOffset, static_cast<unsigned long long>(bytes));
        return why;
    }
    return "";
}

}  // namespace

bool apply(const char* mod, const SqvfrVectorsView& in, const Target& t, Result* r) {
    Result res;
    if (r) *r = res;
    if (!mod || !*mod) mod = "a mod";
    const int view = in.view, purpose = in.purpose;
    if (!t.list || !t.motion || !in.depth || view < 0 || view > 3 ||
        (purpose != SQVFR_VECTORS_FRAMEGEN && purpose != SQVFR_VECTORS_UPSCALER))
        return false;
    ID3D12GraphicsCommandList* cl = t.list;
    ComPtr<ID3D12Device> dev;
    if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return false;
    State& s = st();
    std::lock_guard guard(s.mutex);
    Slot& slot = s.slots[view][purpose];
    const unsigned long long frame = t.frame, serial = t.serial;

    Input vi;
    // (the frame before's matrices may sit at another offset: checked there)
    SqvfrVectorsView inBefore = in;
    if (t.volumeOffsetBefore != Target::kNone) inBefore.volumeOffset = t.volumeOffsetBefore;
    vectors::volume_input_common(
        in, vi, [&](void* p, bool before, unsigned count, unsigned& region, std::string& key, void*& iface) {
            ComPtr<ID3D12Resource>& out = before ? vi.bufferBefore : vi.buffer;
            const std::string problem = buffer_problem(p, before ? "frame before's volume buffer" : "volume buffer",
                                                       before ? inBefore : in, count, dev.Get(), out, region, key);
            if (before && !problem.empty()) out.Reset();
            iface = out.Get();
            return problem;
        });
    if (t.volumeOffsetBefore != Target::kNone) vi.sig = vectors::fnv(&t.volumeOffsetBefore, 4, vi.sig);
    for (const auto& issue : vi.issues) note(mod, view, purpose, slot, issue.first, issue.second);
    const auto setAside = [&](const char* key, const std::string& why) {
        note(mod, view, purpose, slot, key, why);
        vi.skipped += vi.taken, vi.taken = 0, vi.active = false;
    };
    const int shaders = vi.active ? ensure_device(s, dev.Get()) : s.proxyPso && s.device.Get() == dev.Get() ? 1 : -1;
    if (vi.active) {
        if (shaders < 0)
            setAside("shaders failed", "the volume shaders couldn't be made on this device: none taken");
        else if (shaders == 0)
            setAside("shaders being made",
                     "the volume shaders are being made (on a thread of their own, at the first call that hands "
                     "volumes): none taken this frame");
    }
    if (shaders == 1) self_test_read(s, frame);
    if (shaders == 1) read_late(s, mod, view, purpose, slot, frame);

    // The frame before's rules (D3D11's make_locked).
    const bool next = slot.called && frame == slot.frame + 1;
    const bool same = slot.called && frame == slot.frame && serial == slot.serial;
    const bool outOfStep = slot.called && frame == slot.frame && serial != slot.serial;

    // Cameras on the GPU: the core's copies (as D3D11's), the frame before's from the call before.
    const bool gpu = in.cameraBuffer != nullptr;
    ComPtr<ID3D12Resource> camNow, camBefore;
    int beforeCopy = -1, copyTo = 0;
    bool sitOut = false;
    if (vi.active && gpu) {
        std::string problem = camera_problem(in.cameraBuffer, "camera buffer", in, dev.Get(), camNow);
        SqvfrVectorsView camIn = in;  // the frame before's offsets (its own buffer, or this frame's at other offsets)
        if (t.viewOffsetBefore != Target::kNone) camIn.viewOffset = t.viewOffsetBefore;
        if (t.projectionOffsetBefore != Target::kNone) camIn.projectionOffset = t.projectionOffsetBefore;
        void* beforeBuffer = in.cameraBufferBefore;
        if (!beforeBuffer && (t.viewOffsetBefore != Target::kNone || t.projectionOffsetBefore != Target::kNone))
            beforeBuffer = in.cameraBuffer;
        if (problem.empty() && beforeBuffer)
            problem = camera_problem(beforeBuffer, "frame before's camera buffer", camIn, dev.Get(), camBefore);
        bool made = problem.empty();
        for (auto& c : slot.cameras)
            if (made && !c)
                made =
                    (c = make_buffer(s, D3D12_HEAP_TYPE_DEFAULT, kCameraBytes, D3D12_RESOURCE_STATE_COMMON)) != nullptr;
        if (!problem.empty())
            setAside("camera buffer", problem + ": none taken");
        else if (!made)
            setAside("textures", "the volumes' textures couldn't be made: none taken");
        if (!camBefore) {
            if (next && slot.cameraNow >= 0)
                beforeCopy = slot.cameraNow;
            else if (same && slot.cameraBefore >= 0)
                beforeCopy = slot.cameraBefore;
        }
        while (copyTo == beforeCopy || (next && copyTo == slot.cameraNow)) ++copyTo;
        if (vi.active && !camBefore && beforeCopy < 0) {
            note(mod, view, purpose, slot, "no camera before",
                 "no camera for the frame before (cameras on the GPU: the first call, after a gap or out of step, and "
                 "no cameraBufferBefore): the world's vectors are zero this frame, the volumes sit it out (kept as the "
                 "next frame's frame before)");
            sitOut = true;
        }
    }
    std::shared_ptr<VolumeSet> volumeBefore;
    if (vi.active && !vi.beforeHanded && slot.volNow) {
        if (next)
            volumeBefore = slot.volNow;
        else if (same && slot.volSig == vi.sig)
            volumeBefore = slot.volBefore;
        else if (same)
            note(mod, view, purpose, slot, "second input",
                 "a second, different volume input for this view and purpose in one frame (the next frame's, made "
                 "before the core's xrEndFrame of this one?): no frame before for it");
        else if (outOfStep)
            note(mod, view, purpose, slot, "out of step",
                 "out of step: a new eye pose since this view and purpose's last call with no xrEndFrame between (call "
                 "vectors_make before your xrEndFrame of the frame its views were located for): no frame before for "
                 "it");
    }

    const UINT w = static_cast<UINT>((std::max)(in.rect[2], 0)), h = static_cast<UINT>((std::max)(in.rect[3], 0));
    std::shared_ptr<VolumeSet> volumeSet;
    int withBefore = 0;
    bool drawn = false;
    if (vi.active) {
        ComPtr<ID3D12Resource> depth;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
        bool dsvOk = false;
        if (FAILED(static_cast<IUnknown*>(in.depth)->QueryInterface(IID_PPV_ARGS(&depth))) || !w || !h ||
            (!slot.prep.res &&
             !make_tex(s, slot.prep, kPrepWidth, kPrepHeight, DXGI_FORMAT_R32G32B32A32_FLOAT,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET)) ||
            (!slot.readback && !(slot.readback = make_buffer(s, D3D12_HEAP_TYPE_READBACK, kMaxVolumes * 32,
                                                             D3D12_RESOURCE_STATE_COPY_DEST))) ||
            (dsv = depth_target(s, w, h, dsvOk), !dsvOk)) {
            setAside("textures", "the volumes' textures couldn't be made: none taken");
        } else {
            if (!s.stateSaid) {
                s.stateSaid = true;
                logf(
                    "d3d12 vectors: %s: moving volumes are recorded on the caller's list: after the call its graphics "
                    "root signature, pipeline state, primitive topology, viewports, scissor rects, render targets and "
                    "shader-visible CBV/SRV/UAV heap are the core's (set yours again); every resource handed is back "
                    "in the state it was handed in (said once)",
                    mod);
            }
            ID3D12DescriptorHeap* heaps[] = {s.srvHeap.Get()};
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetGraphicsRootSignature(s.root.Get());
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            if (s.selfState == 0) self_test_draw(s, cl, frame);
            // The GPU cameras' copies (on the list, never read back).
            if (gpu) {
                const UINT64 nowBytes = (std::min)(camNow->GetDesc().Width, static_cast<UINT64>(kCameraBytes));
                copy_into(cl, slot.cameras[copyTo].Get(), camNow.Get(), 0, nowBytes, t.cameraState);
                if (camBefore) {
                    const UINT64 bb = (std::min)(camBefore->GetDesc().Width, static_cast<UINT64>(kCameraBytes));
                    copy_into(cl, slot.cameras[3].Get(), camBefore.Get(), 0, bb, t.cameraBeforeState);
                }
            }
            if (!vi.numbers) {  // the states the mod's buffers are copied from (each form said once)
                const auto how = [](ID3D12Resource* r, int32_t st) {
                    return upload_heap(r)                            ? "an upload heap's: no barrier"
                           : (st & D3D12_RESOURCE_STATE_COPY_SOURCE) ? "no barrier"
                                                                     : "a barrier into COPY_SOURCE and back";
                };
                char text[360], more[160] = "";
                if (vi.beforeHanded)
                    std::snprintf(more, sizeof(more), "; the frame before's in state 0x%x (%s), from byte %u",
                                  static_cast<unsigned>(in.volumeBufferBeforeState),
                                  how(vi.bufferBefore.Get(), in.volumeBufferBeforeState), inBefore.volumeOffset);
                std::snprintf(text, sizeof(text),
                              "D3D12: the matrices copied on the list from the volume buffer in state 0x%x (%s)%s",
                              static_cast<unsigned>(in.volumeBufferState), how(vi.buffer.Get(), in.volumeBufferState),
                              more);
                note(mod, view, purpose, slot, text, text);
            }
            volumeSet = volume_set(s, cl, vi, frame, serial, in.volumeBufferState, in.volumeBufferBeforeState,
                                   inBefore.volumeOffset);
            Pairing* pairing = nullptr;
            if (volumeSet && !sitOut) {
                pairing = volume_pairing(s, cl, *volumeSet, volumeBefore.get(),
                                         vi.beforeHanded ? 1
                                         : volumeBefore  ? 2
                                                         : 0,
                                         vi.nearest, vi.maxMove, frame);
            }
            if (!volumeSet || (!sitOut && !pairing)) {
                setAside("set", "the volume set or its pairing couldn't be made (64 sets in use?): none taken");
                volumeSet.reset();
            }
            if (volumeSet && !sitOut) {
                const VolumeSet* fb = vi.beforeHanded ? volumeSet.get() : volumeBefore.get();
                for (unsigned i = 0; fb && i < volumeSet->count; ++i) {
                    if (!volumeSet->records[i].ok) continue;
                    bool has = vi.beforeHanded || (!vi.nearest && i < fb->count && fb->records[i].ok);
                    if (!has && vi.nearest && !vi.beforeHanded)
                        for (const VolumeRecord& rec : fb->records)
                            has = has || (rec.ok && rec.group == volumeSet->records[i].group);
                    withBefore += has ? 1 : 0;
                }
                if (volumeBefore) volumeBefore->lastUsed = frame;
                // The constants as D3D11's for this view: the head's path, the cameras, the box.
                VolConstants k{};
                const dlss::M4 postNow = post_of(in.postProjection), postBefore = post_of(in.postProjectionBefore);
                const bool headOut = t.headRel && t.headInv;
                to_floats(t.headRel ? m4(t.headRel) : dlss::identity(), k.headRel);
                to_floats(t.headInv ? m4(t.headInv) : dlss::identity(), k.headInv);
                if (gpu) {
                    to_floats(postNow, k.post);
                    to_floats(postBefore, k.postBefore);
                    k.cam[0] = static_cast<float>(in.viewOffset / 16),
                    k.cam[1] = static_cast<float>(in.projectionOffset / 16);
                    k.cam[2] =
                        t.viewOffsetBefore != Target::kNone ? static_cast<float>(t.viewOffsetBefore / 16) : k.cam[0];
                    k.cam[3] = t.projectionOffsetBefore != Target::kNone
                                   ? static_cast<float>(t.projectionOffsetBefore / 16)
                                   : k.cam[1];
                    k.camFlags[0] = (in.cameraLayout & 1u) ? 1.0f : 0.0f;
                } else {
                    to_floats(dlss::identity(), k.post);
                    to_floats(dlss::identity(), k.postBefore);
                    for (int i = 0; i < 16; ++i) {
                        vectors::split(in.viewMatrix[i], k.vHi[i], k.vLo[i]);
                        vectors::split(in.viewMatrixBefore[i], k.vbHi[i], k.vbLo[i]);
                    }
                    to_floats(dlss::mul(m4(in.projection), postNow), k.pNow);
                    to_floats(dlss::mul(m4(in.projectionBefore), postBefore), k.pBefore);
                }
                double cx = 0, cy = 0;
                dlss::clip_shift_for(in.jitter[0], in.jitter[1], w, h, cx, cy);
                k.js[0] = static_cast<float>(cx), k.js[1] = static_cast<float>(cy);
                k.js[2] = static_cast<float>(w), k.js[3] = static_cast<float>(h);
                k.origin[0] = static_cast<float>(in.rect[0]), k.origin[1] = static_cast<float>(in.rect[1]);
                k.origin[2] = in.headBoxOn ? 1.0f : 0.0f;
                k.origin[3] = headOut ? 1.0f : 0.0f;
                const float* box = in.headBox;
                if (t.headInv) {  // the tracking space's axes: x right, y up, z back (D3D11's)
                    for (int i = 0; i < 3; ++i) k.head[i] = static_cast<float>(t.headPos[i]);
                    k.boxMin[0] = -box[0], k.boxMax[0] = box[1];
                    k.boxMin[1] = -box[2], k.boxMax[1] = box[3];
                    k.boxMin[2] = -box[4], k.boxMax[2] = box[5];
                } else {  // the view space about the eye, forward by projectionForward (d3d12_vectors's world pass)
                    k.boxMin[0] = -box[0], k.boxMax[0] = box[1];
                    k.boxMin[1] = -box[2], k.boxMax[1] = box[3];
                    if (in.projectionForward < 0)
                        k.boxMin[2] = -box[4], k.boxMax[2] = box[5];
                    else
                        k.boxMin[2] = -box[5], k.boxMax[2] = box[4];
                }
                const bool handed = vi.beforeHanded || !volumeBefore;
                const VolumeSet& b = handed ? *volumeSet : *volumeBefore;
                k.counts[0] = static_cast<float>(volumeSet->count);
                k.counts[1] = static_cast<float>(b.count);
                k.counts[3] = vi.maxMove;
                std::memcpy(k.nowLayout, volumeSet->layout, sizeof(k.nowLayout));
                std::memcpy(k.beforeLayout, b.layout, sizeof(k.beforeLayout));
                const D3D12_GPU_VIRTUAL_ADDRESS kAt = constants(s, k);
                const DXGI_FORMAT f4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
                // Prep: per volume K, C, R and its validity; column 256 the view's head path.
                to_state(cl, slot.prep, D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->SetPipelineState(gpu ? s.prepGpuPso.Get() : s.prepPso.Get());
                const Srv prepIn[kTableSize] = {
                    {},
                    {},
                    shapes_srv(*volumeSet),
                    shapes_srv(b),
                    matrices_srv(*volumeSet, false),
                    vi.beforeHanded ? matrices_srv(*volumeSet, true) : matrices_srv(b, false),
                    tex_srv(pairing->texture.res.Get(), f4)};
                cl->SetGraphicsRootConstantBufferView(0, kAt);
                cl->SetGraphicsRootDescriptorTable(1, table(s, prepIn));
                if (gpu) {
                    cl->SetGraphicsRootConstantBufferView(2, slot.cameras[copyTo]->GetGPUVirtualAddress());
                    ID3D12Resource* before = camBefore         ? slot.cameras[3].Get()
                                             : beforeCopy >= 0 ? slot.cameras[beforeCopy].Get()
                                                               : slot.cameras[copyTo].Get();
                    cl->SetGraphicsRootConstantBufferView(3, before->GetGPUVirtualAddress());
                }
                D3D12_CPU_DESCRIPTOR_HANDLE h12 = rtv(s, slot.prep.res.Get(), f4);
                cl->OMSetRenderTargets(1, &h12, FALSE, nullptr);
                viewport(cl, kPrepWidth, kPrepHeight);
                cl->DrawInstanced(3, 1, 0, 0);
                to_state(cl, slot.prep,
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                // The proxies: each volume's rectangle onto the vectors, the smallest volume kept by the depth test.
                const D3D12_RESOURCE_STATES depthHanded = in.depthState
                                                              ? static_cast<D3D12_RESOURCE_STATES>(in.depthState)
                                                              : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                const bool depthBarrier = !(depthHanded & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                const D3D12_RESOURCE_STATES depthRead = depthHanded | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                const D3D12_RESOURCE_STATES motionHanded = static_cast<D3D12_RESOURCE_STATES>(t.motionState);
                D3D12_RESOURCE_BARRIER in2[2];
                UINT nIn = 0;
                if (depthBarrier) in2[nIn++] = transition(depth.Get(), depthHanded, depthRead);
                if (motionHanded != D3D12_RESOURCE_STATE_RENDER_TARGET)
                    in2[nIn++] = transition(t.motion, motionHanded, D3D12_RESOURCE_STATE_RENDER_TARGET);
                if (nIn) cl->ResourceBarrier(nIn, in2);
                cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                const D3D12_CPU_DESCRIPTOR_HANDLE mh = rtv(s, t.motion, DXGI_FORMAT_R16G16_FLOAT);
                cl->OMSetRenderTargets(1, &mh, FALSE, &dsv);
                cl->SetPipelineState(s.proxyPso.Get());
                const DXGI_FORMAT depthFmt = [&] {
                    switch (depth->GetDesc().Format) {
                        case DXGI_FORMAT_R24G8_TYPELESS:
                        case DXGI_FORMAT_D24_UNORM_S8_UINT:
                            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                        case DXGI_FORMAT_R32G8X24_TYPELESS:
                        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
                        case DXGI_FORMAT_R16_TYPELESS:
                        case DXGI_FORMAT_R16_UNORM:
                        case DXGI_FORMAT_D16_UNORM:
                            return DXGI_FORMAT_R16_UNORM;
                        default:
                            return DXGI_FORMAT_R32_FLOAT;
                    }
                }();
                const Srv proxyIn[kTableSize] = {tex_srv(depth.Get(), depthFmt), tex_srv(slot.prep.res.Get(), f4),
                                                 shapes_srv(*volumeSet)};
                cl->SetGraphicsRootConstantBufferView(0, kAt);
                cl->SetGraphicsRootDescriptorTable(1, table(s, proxyIn));
                cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                viewport(cl, w, h);
                cl->DrawInstanced(4, volumeSet->count, 0, 0);
                drawn = true;
                D3D12_RESOURCE_BARRIER out2[2];
                UINT nOut = 0;
                if (depthBarrier) out2[nOut++] = transition(depth.Get(), depthRead, depthHanded);
                if (motionHanded != D3D12_RESOURCE_STATE_RENDER_TARGET)
                    out2[nOut++] = transition(t.motion, D3D12_RESOURCE_STATE_RENDER_TARGET, motionHanded);
                if (nOut) cl->ResourceBarrier(nOut, out2);
                if (!slot.volPending) {  // the late probe: the frame's pairing row and this view's validity row
                    fill_nan(slot.readback.Get(), kMaxVolumes * 32);
                    to_state(cl, pairing->texture, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    to_state(cl, slot.prep, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    const D3D12_BOX pairRow{0, 0, 0, kMaxVolumes, 1, 1}, infoRow{0, 12, 0, kMaxVolumes, 13, 1};
                    D3D12_TEXTURE_COPY_LOCATION dst{slot.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    dst.PlacedFootprint.Footprint = {f4, kMaxVolumes, 1, 1, kMaxVolumes * 16};
                    D3D12_TEXTURE_COPY_LOCATION src{
                        pairing->texture.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &pairRow);
                    dst.PlacedFootprint.Offset = kMaxVolumes * 16;
                    src.pResource = slot.prep.res.Get();
                    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &infoRow);
                    to_state(cl, pairing->texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    slot.volPending = true;
                    slot.volCopiedAt = slot.calls, slot.volCopiedFrame = frame;
                    slot.volProbeCount = volumeSet->count;
                    slot.volProbeMaxMove = vi.maxMove;
                    for (unsigned i = 0; i < 8; ++i)
                        slot.volProbeGroups[i] = i < volumeSet->records.size() ? volumeSet->records[i].group : 0;
                    slot.volProbeParent.assign(volumeSet->records.size(), 0);
                    for (size_t i = 0; i < volumeSet->records.size(); ++i)
                        slot.volProbeParent[i] =
                            vi.nearest && !vi.beforeHanded && volumeSet->records[i].parent >= 0 ? 1 : 0;
                }
            }
        }
    }
    // The chain moves on (D3D11's): this call's set is the next frame's frame before; the GPU cameras' copies too.
    if (gpu && vi.active) {
        if (next)
            slot.cameraBefore = slot.cameraNow;
        else if (!same)
            slot.cameraBefore = -1;
        slot.cameraNow = copyTo;
    } else {
        slot.cameraNow = slot.cameraBefore = -1;
    }
    if (volumeSet) {
        if (!same || slot.volSig != vi.sig) slot.volBefore = volumeBefore;
        slot.volNow = volumeSet;
        slot.volSig = vi.sig;
    } else {
        slot.volNow.reset(), slot.volBefore.reset();
        slot.volSig = 0;
    }
    slot.called = true, slot.frame = frame, slot.serial = serial;
    ++slot.calls;

    if (in.volumeCount && (!volumeSet || sitOut) && vi.active) vi.skipped += vi.taken, vi.taken = 0;
    res.taken = volumeSet && !sitOut ? static_cast<int32_t>(vi.taken) : 0;
    res.skipped = static_cast<int32_t>(vi.skipped);
    res.withBefore = volumeSet && !sitOut ? withBefore : 0;
    res.paired = slot.latePaired, res.jumped = slot.lateJumped, res.unpaired = slot.lateUnpaired;
    res.noInverse = slot.lateNoInverse, res.general = slot.lateGeneral, res.throughParent = slot.lateParent;
    res.lateCalls = slot.latePaired < 0 ? -1 : static_cast<int32_t>(slot.calls - slot.lateAt);
    res.drawn = drawn;
    if (in.volumeCount) {
        const std::string key = vectors::volume_form_key(vi, vi.buffer != nullptr);
        slot.volProbeForm = key;
        if (key != slot.volForm) {
            slot.volForm = key;
            logf("vectors: %s: view %d (%s): volumes: %u handed, %u taken, %u skipped (%u matrices); %s", mod, view,
                 purpose_text(purpose), vi.handed, volumeSet ? vi.taken : 0u, vi.skipped, vi.matrixCount, key.c_str());
        }
    }
    if (r) *r = res;
    return true;
}

bool shaders_wait(unsigned ms) {
    return blobs(st()).wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready;
}

uint64_t vram_bytes() {
    State& s = st();
    std::lock_guard guard(s.mutex);
    return s.bytes;
}

void session_ended() {
    State& s = st();
    std::lock_guard guard(s.mutex);
    reset(s);
}

}  // namespace simqvfr::d3d12_volumes
