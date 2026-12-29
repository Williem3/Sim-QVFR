// The D3D12 paced frame generator's optical flow: see flow.h. The D3D11 engine's flow (layer/framegen_paced/flow.cpp,
// the turned pass of its warp's prepare and the flow_cs pass of its draw) with the same shaders, constants, formats and
// settings; the hand-over to the unit and back by fences, after the SDK's D3D12 interface (nvOpticalFlowD3D12.h).
//
// Ported from AMS2 QVFR (src/proxy/framegen_flow.cpp, src/proxy/framegen_warp.cpp), PolyForm Noncommercial License
// 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "layer/framegen_paced_d3d12/flow.h"

#include <windows.h>

#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "layer/framegen_paced/clocks.h"
#include "layer/framegen_paced/warp_shader.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced_d3d12::flow12 {

namespace {

using framegen_paced::clock_ns;
using Microsoft::WRL::ComPtr;
namespace w11 = framegen_paced::warp;

constexpr UINT kSrvs = 15, kUavs = 2, kTable = kSrvs + kUavs;  // t0-t14, u0-u1 (warp_shader.h)
constexpr UINT kTables = 64;                                   // 3 passes an eye: ~10 frames of two eyes
constexpr UINT kConstantUnit = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT kConstantUnits = 128;       // 32 KB
constexpr uint64_t kPending = UINT64_MAX;  // recorded, not sent yet
constexpr DWORD kReleaseWaitMs = 200;      // for a run that went, at the session's end
constexpr int64_t kRegisterBudgetNs = 500'000'000;  // all of a session's registrations (its fences) together
constexpr int kOnLogs = 4;                 // "optical flow on" lines a process (a size change logs again)

// The entries of warp_shader.h the flow runs: the shared shader, unchanged.
enum Entry { kFull, kTone, kTurned, kFlow, kEntries };
struct Bytecode {
    ComPtr<ID3DBlob> blobs[kEntries];
    bool made = false;
    D3D12_SHADER_BYTECODE of(Entry e) const { return {blobs[e]->GetBufferPointer(), blobs[e]->GetBufferSize()}; }
};
Bytecode compile_all() {
    constexpr struct {
        const char *entry, *profile;
    } kNames[kEntries] = {{"full_vs", "vs_5_0"}, {"tone_ps", "ps_5_0"}, {"turned_ps", "ps_5_0"}, {"flow_cs", "cs_5_0"}};
    Bytecode code;
    const auto from = std::chrono::steady_clock::now();
    for (int e = 0; e < kEntries; ++e) {
        ComPtr<ID3DBlob> errors;
        if (FAILED(D3DCompile(w11::kShader, sizeof(w11::kShader) - 1, "framegen-paced", nullptr, nullptr,
                              kNames[e].entry, kNames[e].profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code.blobs[e],
                              &errors))) {
            logf("framegen paced d3d12: the optical flow's shader %s didn't compile: %s", kNames[e].entry,
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
            return code;
        }
    }
    code.made = true;
    logf("framegen paced d3d12: the optical flow's shaders compiled in %.0f ms (the D3D11 engine's, unchanged)",
         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
    return code;
}
const Bytecode& bytecode() {
    static const Bytecode code = compile_all();
    return code;
}

// Slots handed out in order, each run of them free again once our fence passed the value its list was sent with
// (the warp's ring, warp.cpp).
class Ring {
  public:
    void reset(UINT size) {
        size_ = size;
        head_ = used_ = 0;
        runs_.clear();
    }
    int64_t take(UINT n, uint64_t done) {
        while (!runs_.empty() && runs_.front().value <= done) {
            used_ -= runs_.front().n;
            runs_.pop_front();
        }
        UINT at = head_;
        const UINT tail = at + n > size_ ? size_ - at : 0;
        if (n > size_ || used_ + tail + n > size_) return -1;
        if (tail) {
            runs_.push_back({tail, kPending});
            used_ += tail;
            at = 0;
        }
        runs_.push_back({n, kPending});
        used_ += n;
        head_ = (at + n) % size_;
        return at;
    }
    void submitted(uint64_t value) {
        for (Run& r : runs_)
            if (r.value == kPending) r.value = value;
    }

  private:
    struct Run {
        UINT n;
        uint64_t value;
    };
    std::deque<Run> runs_;
    UINT size_ = 0, head_ = 0, used_ = 0;
};

// The null descriptors' formats by slot, as the shader declares them (t6, t7 uint, t10 int2).
constexpr DXGI_FORMAT kNullSrv[kSrvs] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT,
                                         DXGI_FORMAT_R16G16_FLOAT,   DXGI_FORMAT_R32_FLOAT,    DXGI_FORMAT_R8_UNORM,
                                         DXGI_FORMAT_R32_UINT,       DXGI_FORMAT_R32_UINT,     DXGI_FORMAT_R8_UNORM,
                                         DXGI_FORMAT_R8_UNORM,       DXGI_FORMAT_R16G16_SINT,  DXGI_FORMAT_R16G16_FLOAT,
                                         DXGI_FORMAT_R8_UNORM,       DXGI_FORMAT_R32_FLOAT,    DXGI_FORMAT_R32_FLOAT};
constexpr DXGI_FORMAT kNullUav[kUavs] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R16G16_FLOAT};

struct Map {  // a texture of ours
    ComPtr<ID3D12Resource> tex;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT w = 0, h = 0;
    uint64_t bytes = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    int64_t time = 0;        // a tone: its frame
    void* handle = nullptr;  // registered with the unit
};
struct Read {
    ID3D12Resource* res = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT slice = 0;  // t0 only (a Texture2DArray)
};

UINT half_of(uint32_t v) {
    return (v + 1) / 2;
}
bool valid_tan(const float (&t)[4]) {
    return t[1] > t[0] && t[2] > t[3];
}
D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

// Waits for a fence value on the CPU, `ms` at most.
bool wait_fence(ID3D12Fence* fence, uint64_t value, DWORD ms) {
    if (!fence) return false;
    if (fence->GetCompletedValue() >= value) return true;
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return false;
    const bool set = SUCCEEDED(fence->SetEventOnCompletion(value, event)) &&
                     (fence->GetCompletedValue() >= value || WaitForSingleObject(event, ms) == WAIT_OBJECT_0);
    CloseHandle(event);
    return set && fence->GetCompletedValue() >= value;
}

// The graphics driver's version (its user-mode driver's, as the launcher's report reads it), for the log.
std::string driver_of(ID3D12Device* device) {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    LARGE_INTEGER v{};
    if (!device || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v)))
        return "not known";
    char text[48];
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u", HIWORD(v.HighPart), LOWORD(v.HighPart), HIWORD(v.LowPart),
                  LOWORD(v.LowPart));
    return text;
}

// What a run that never finished was given: never freed (the unit may still write into it).
struct Abandoned {
    std::unique_ptr<Library> library;
    void* session = nullptr;
    std::vector<ComPtr<ID3D12Resource>> textures;
};
std::vector<Abandoned>& abandoned() {
    static auto* kept = new std::vector<Abandoned>;  // never destroyed
    return *kept;
}

int onLogs = 0;
std::atomic<int> settingLogged{-1};  // the value flow_setting_of last logged
std::atomic<bool> unitHung{false};   // a run never finished: the unit is not asked again in this process

}  // namespace

bool flow_setting_of(const wchar_t* ini) {
    const bool on = GetPrivateProfileIntW(L"experiment", L"framegen_flow", 0, ini) != 0;
    if (settingLogged.exchange(on ? 1 : 0) != (on ? 1 : 0))  // once, and again when it changes
        logf("framegen paced d3d12: optical flow %s ([experiment] framegen_flow=%d%s)", on ? "wanted" : "not wanted",
             on ? 1 : 0, on ? "; on where the graphics card has the unit" : ", the default");
    return on;
}

// ---------------------------------------------------------------- the object

struct Flow::Impl {
    struct Eye {
        Map tone[2], turned, vectors, map;
        enum class Run { None, Recorded, Sent, Done } run = Run::None;
        int input = -1;       // the tone the run reads
        int madeTone = -1;    // the tone record() drew into its list (reset when that list isn't sent)
        int64_t time = 0;     // the frame of the run
        int64_t sentNs = 0;   // when it went to the unit
        uint64_t waits = 0;   // our fence's value the run waits for
        int64_t startNs = 0;  // when the CPU first saw our fence there (0: not yet): the 100 ms count from here
        int64_t mapTime = 0;  // the frame flow_cs's map is of
        uint64_t value = 0;   // the flow fence's when the run is through
        bool waited = false, late = false, used = false;
    };

    std::unique_ptr<Library> library;
    bool librarySet = false, loaded = false;
    bool wanted = false, off = false, hung = false, sizesLogged = false;
    // Made on the warp maker's thread (set_made_by_worker): what record() asked for, and whether it is being made (the
    // presenter's calls leave everything alone meanwhile).
    bool byWorker = false;
    std::atomic<bool> due{false}, working{false};
    ComPtr<ID3D12Device> dueDevice;
    UINT dueW = 0, dueH = 0;
    UINT eyeW[2] = {}, eyeH[2] = {};  // each eye's tone size, last asked (kept when the session is made anew)
    Faults faults;
    ComPtr<ID3D12Device> dev;
    bool failed = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> tonePso, turnedPso, flowPso;
    ComPtr<ID3D12DescriptorHeap> tables, rtvs;
    UINT step = 0;
    Ring tableRing, constantRing;
    ComPtr<ID3D12Resource> upload;
    uint8_t* mapped = nullptr;
    ComPtr<ID3D12Fence> flowFence, registerFence, registeredFence, ours;
    uint64_t registeredValue = 0;  // registeredFence: one rising value a registration (the SDK's sample's way)
    int64_t registerUntilNs = 0;   // the session's registrations waited for until then, together (presenter's thread)
    bool removedLogged = false;
    uint64_t flowValue = 0;
    void* session = nullptr;
    UINT sessionW = 0, sessionH = 0;
    uint32_t offered = 0, built = 0;
    Eye eyes[2];
    struct Retired {
        ComPtr<ID3D12Resource> tex;
        uint64_t value;
    };
    std::deque<Retired> retired;
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    std::vector<Map*> touched;  // moved out of COMMON in the list being recorded
    ID3D12GraphicsCommandList* list = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS cbVa = 0;
    FlowInput inputs[2];
    Counts counts, logged;

    uint64_t done() const { return ours ? ours->GetCompletedValue() : 0; }
    // NVIDIA's guide says nothing of unregistering or destroying on a removed device: neither is called then.
    bool removed() const { return dev && dev->GetDeviceRemovedReason() != S_OK; }
    void turn_off(const char* where, int status);
    bool ready(ID3D12Device* device);
    bool make_pipeline(const Bytecode& code);
    bool open(UINT w, UINT h);
    void close_session();
    void retire(Map& m);
    bool make(Map& m, UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, bool registered);
    bool make_eye(Eye& e, UINT w, UINT h);
    void to(Map& m, D3D12_RESOURCE_STATES state);
    void flush();
    void begin(ID3D12GraphicsCommandList* l);
    bool constants(const warp12::WarpCb& k);
    bool table(const Read (&in)[kSrvs], ID3D12Resource* uav, D3D12_GPU_DESCRIPTOR_HANDLE& at);
    bool pass(Map& target, ID3D12PipelineState* pso, UINT first, std::initializer_list<Read> in);
    bool compute(ID3D12PipelineState* pso, Map& out, UINT w, UINT h, UINT first, std::initializer_list<Read> in);
    void poll();
};

void Flow::Impl::turn_off(const char* where, int status) {
    if (off) return;
    off = true;
    const std::string why = session && library ? library->last_error(session) : std::string();
    logf("framegen paced d3d12: optical flow off: %s, %s (%d)%s%s; the picture is made without it for this session",
         where, status_text(status), status, why.empty() ? "" : ": ", why.c_str());
}

bool Flow::Impl::make_pipeline(const Bytecode& code) {
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvs, 0, 0, 0};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kUavs, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[4] = {};
    for (UINT i = 0; i < 2; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[i].Descriptor = {i, 0};
        params[2 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2 + i].DescriptorTable = {1, &ranges[i]};
    }
    D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
    for (UINT i = 0; i < 2; ++i) {
        samplers[i].Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
        samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[i].ShaderRegister = i;
    }
    const D3D12_ROOT_SIGNATURE_DESC rd{4, params, 2, samplers, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, errors;
    HRESULT hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (SUCCEEDED(hr))
        hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTables * kTable,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (SUCCEEDED(hr)) hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&tables));
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (SUCCEEDED(hr)) hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs));
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (UINT64)kConstantUnit * kConstantUnits;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (SUCCEEDED(hr))
        hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&upload));
    const D3D12_RANGE none{0, 0};
    if (SUCCEEDED(hr)) hr = upload->Map(0, &none, reinterpret_cast<void**>(&mapped));
    if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&flowFence));
    if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&registerFence));
    if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&registeredFence));
    if (FAILED(hr)) {
        logf(
            "framegen paced d3d12: the optical flow's root signature, heaps, constants or fences could not be made "
            "(0x%08lX)%s%s",
            (unsigned long)hr, errors ? ": " : "", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
    }
    if (flowFence) flowFence->SetName(L"Sim-QVFR paced frame generation: optical flow");
    step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    tableRing.reset(kTables * kTable);
    constantRing.reset(kConstantUnits);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root.Get();
    d.VS = code.of(kFull);
    for (auto& t : d.BlendState.RenderTarget) t.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = kImageFormat;
    d.SampleDesc.Count = 1;
    d.PS = code.of(kTone);
    hr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&tonePso));
    d.PS = code.of(kTurned);
    if (SUCCEEDED(hr)) hr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&turnedPso));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = code.of(kFlow);
    if (SUCCEEDED(hr)) hr = dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&flowPso));
    if (FAILED(hr)) {
        logf("framegen paced d3d12: the optical flow's pipeline states could not be made (0x%08lX)", (unsigned long)hr);
        return false;
    }
    return true;
}

bool Flow::Impl::ready(ID3D12Device* device) {
    if (failed) return false;
    if (flowPso) return true;
    dev = device;
    failed = true;
    const Bytecode& code = bytecode();
    if (!code.made || !make_pipeline(code)) {
        turn_off("its shaders or pipeline", kGeneric);
        return false;
    }
    failed = false;
    return true;
}

void Flow::Impl::retire(Map& m) {
    if (m.handle && library && !removed()) library->unregister_texture(m.handle);
    counts.bytes -= m.bytes;
    if (m.tex) retired.push_back({std::move(m.tex), kPending});  // a list sent before may still read it
    m = Map{};
}

void Flow::Impl::close_session() {
    for (Eye& e : eyes)
        for (Map* m : {&e.tone[0], &e.tone[1], &e.turned, &e.vectors, &e.map}) retire(*m);
    for (Eye& e : eyes) e = Eye{};
    if (session && library && !removed()) library->destroy(session);
    session = nullptr;
    sessionW = sessionH = 0;
}

// The unit's session for w x h (both eyes; a new size makes it again). Only with no run of either eye going.
bool Flow::Impl::open(UINT w, UINT h) {
    if (session && sessionW == w && sessionH == h) return true;
    for (const Eye& e : eyes)
        if (e.run == Eye::Run::Recorded || e.run == Eye::Run::Sent) return false;
    close_session();
    if (unitHung) {
        turn_off("an earlier session's run never finished (not asked again until the game restarts)", kLate);
        return false;
    }
    if (!librarySet) {
        library = nvidia_library();
        librarySet = true;
    }
    if (!library) {
        turn_off("not in this build (no NVIDIA Optical Flow SDK headers: CMake's NVOF_SDK_DIR)", kNotBuilt);
        return false;
    }
    if (!loaded) {
        const int s = library->load(offered, built);
        if (s != kOk) {
            turn_off(s == kNoLibrary ? "its library (an NVIDIA graphics card's driver has nvofapi64.dll)"
                                     : "its library's D3D12 interface (NvOFAPICreateInstanceD3D12)",
                     s);
            return false;
        }
        loaded = true;
    }
    int s = library->create(dev.Get(), session);
    if (s != kOk) {
        session = nullptr;
        turn_off("its session on the game's device (nvCreateOpticalFlowD3D12)", s);
        return false;
    }
    std::vector<DXGI_FORMAT> in, out;
    if ((s = library->formats(session, Usage::Input, in)) != kOk)
        return turn_off("its input formats (nvOFGetSurfaceFormatD3D12)", s), false;
    if (std::find(in.begin(), in.end(), kImageFormat) == in.end())
        return turn_off("its input formats (no 8-bit grey, DXGI_FORMAT_R8_UNORM)", kNotOffered), false;
    if ((s = library->formats(session, Usage::Output, out)) != kOk)
        return turn_off("its output formats (nvOFGetSurfaceFormatD3D12)", s), false;
    if (std::find(out.begin(), out.end(), kVectorFormat) == out.end())
        return turn_off("its output formats (no DXGI_FORMAT_R16G16_SINT)", kNotOffered), false;
    std::vector<uint32_t> grids, wMin, hMin, wMax, hMax;
    if ((s = library->caps(session, Cap::OutputGridSizes, grids)) != kOk)
        return turn_off("its vector grids (nvOFGetCaps)", s), false;
    if (std::find(grids.begin(), grids.end(), kGrid) == grids.end())
        return turn_off("its vector grids (none of 4 x 4 pixels)", kNotOffered), false;
    if ((s = library->caps(session, Cap::WidthMin, wMin)) != kOk ||
        (s = library->caps(session, Cap::HeightMin, hMin)) != kOk ||
        (s = library->caps(session, Cap::WidthMax, wMax)) != kOk ||
        (s = library->caps(session, Cap::HeightMax, hMax)) != kOk)
        return turn_off("its size range (nvOFGetCaps)", s), false;
    if ((!wMin.empty() && w < wMin[0]) || (!hMin.empty() && h < hMin[0]) || (!wMax.empty() && w > wMax[0]) ||
        (!hMax.empty() && h > hMax[0])) {
        char where[160];
        std::snprintf(where, sizeof(where), "its size range (%u x %u wanted, %u x %u to %u x %u offered)", w, h,
                      wMin.empty() ? 0 : wMin[0], hMin.empty() ? 0 : hMin[0], wMax.empty() ? 0 : wMax[0],
                      hMax.empty() ? 0 : hMax[0]);
        return turn_off(where, kNotOffered), false;
    }
    if ((s = library->init(session, w, h)) != kOk) return turn_off("its settings (nvOFInit)", s), false;
    sessionW = w;
    registerUntilNs = clock_ns() + kRegisterBudgetNs;
    sessionH = h;
    if (onLogs++ < kOnLogs)
        logf(
            "framegen paced d3d12: optical flow on (driver %s, its API %u.%u offered, %u.%u asked; %s; grid %u, %u x "
            "%u of the eye's tone, the fast preset, no temporal hints)",
            driver_of(dev.Get()).c_str(), offered >> 4, offered & 15, built >> 4, built & 15, library->name(), kGrid, w,
            h);
    return true;
}

// A texture of ours, made anew when its size changes; `registered`: handed to the unit (it rests in COMMON).
bool Flow::Impl::make(Map& m, UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, bool registered) {
    if (m.tex && m.w == w && m.h == h) return true;
    retire(m);
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const HRESULT hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                    nullptr, IID_PPV_ARGS(&m.tex));
    if (FAILED(hr)) {
        m = Map{};
        turn_off("a texture of ours (CreateCommittedResource)", hr == E_OUTOFMEMORY ? kOutOfMemory : kGeneric);
        return false;
    }
    m.format = format;
    m.w = w;
    m.h = h;
    m.bytes = dev->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
    counts.bytes += m.bytes;
    if (!registered) return true;
    // Its first use waits for nothing (the register fence stays at 0); the unit sets its own rising value once it has
    // the texture, waited for here on the CPU, bounded (registration only: a session's start or a new size).
    const FencePoint none{registerFence.Get(), 0}, registered{registeredFence.Get(), ++registeredValue};
    const int s = library->register_texture(session, m.tex.Get(), none, registered, m.handle);
    if (s != kOk) {
        m.handle = nullptr;
        turn_off("a texture's registration (nvOFRegisterResourceD3D12)", s);
        return false;
    }
    const int64_t leftNs = registerUntilNs - clock_ns();
    if (leftNs <= 0 || !wait_fence(registeredFence.Get(), registered.value, (DWORD)(leftNs / 1'000'000) + 1)) {
        turn_off("a texture's registration (its fence not reached in 500 ms)", kLate);
        return false;
    }
    return true;
}

bool Flow::Impl::make_eye(Eye& e, UINT w, UINT h) {
    const UINT cw = cells(w), ch = cells(h);
    // Everything the unit is given with unordered access, as NVIDIA's D3D12 sample makes them (it may write any of
    // them); render target too on the three we draw.
    constexpr D3D12_RESOURCE_FLAGS drawn =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return make(e.tone[0], w, h, kImageFormat, drawn, true) && make(e.tone[1], w, h, kImageFormat, drawn, true) &&
           make(e.turned, w, h, kImageFormat, drawn, true) &&
           make(e.vectors, cw, ch, kVectorFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true) &&
           make(e.map, cw, ch, kMapFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, false);
}

void Flow::Impl::to(Map& m, D3D12_RESOURCE_STATES state) {
    if (m.state == state) return;
    barriers.push_back(transition(m.tex.Get(), m.state, state));
    m.state = state;
    if (state != D3D12_RESOURCE_STATE_COMMON && std::find(touched.begin(), touched.end(), &m) == touched.end())
        touched.push_back(&m);
}
void Flow::Impl::flush() {
    if (barriers.empty()) return;
    list->ResourceBarrier((UINT)barriers.size(), barriers.data());
    barriers.clear();
}

void Flow::Impl::begin(ID3D12GraphicsCommandList* l) {
    list = l;
    ID3D12DescriptorHeap* heaps[1] = {tables.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(root.Get());
    list->SetComputeRootSignature(root.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

bool Flow::Impl::constants(const warp12::WarpCb& k) {
    constexpr UINT units = (sizeof(warp12::WarpCb) + kConstantUnit - 1) / kConstantUnit;
    const int64_t at = constantRing.take(units, done());
    if (at < 0) return false;
    std::memcpy(mapped + at * kConstantUnit, &k, sizeof(k));
    cbVa = upload->GetGPUVirtualAddress() + (UINT64)at * kConstantUnit;
    return true;
}

bool Flow::Impl::table(const Read (&in)[kSrvs], ID3D12Resource* uav, D3D12_GPU_DESCRIPTOR_HANDLE& at) {
    const int64_t first = tableRing.take(kTable, done());
    if (first < 0) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = tables->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)first * step;
    at = tables->GetGPUDescriptorHandleForHeapStart();
    at.ptr += (UINT64)first * step;
    for (UINT i = 0; i < kSrvs; ++i, cpu.ptr += step) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = in[i].res ? in[i].format : kNullSrv[i];
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (i == 0) {
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray = {0, 1, in[i].slice, 1, 0, 0};
        } else {
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D = {0, 1, 0, 0};
        }
        dev->CreateShaderResourceView(in[i].res, &d, cpu);
    }
    for (UINT i = 0; i < kUavs; ++i, cpu.ptr += step) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = kNullUav[i];
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(i == 1 ? uav : nullptr, nullptr, &d, cpu);  // flow_cs writes u1
    }
    return true;
}

// One pass over the whole of `target` (a half-size map), `in` from slot `first` on, with the constants set last.
bool Flow::Impl::pass(Map& target, ID3D12PipelineState* pso, UINT first, std::initializer_list<Read> in) {
    Read reads[kSrvs];
    std::copy(in.begin(), in.end(), reads + first);
    D3D12_GPU_DESCRIPTOR_HANDLE at;
    if (!table(reads, nullptr, at)) return ++counts.noDescriptors, false;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = target.format;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(target.tex.Get(), &rd, rtv);
    to(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
    flush();
    const D3D12_VIEWPORT vp{0, 0, (float)target.w, (float)target.h, 0, 1};
    const D3D12_RECT scissor{0, 0, (LONG)target.w, (LONG)target.h};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(1, &rtv, TRUE, nullptr);  // (the descriptor is read here)
    list->SetPipelineState(pso);
    list->SetGraphicsRootConstantBufferView(0, cbVa);
    list->SetGraphicsRootConstantBufferView(1, cbVa);  // b1 is not read by these entries
    list->SetGraphicsRootDescriptorTable(2, at);
    list->SetGraphicsRootDescriptorTable(3, {at.ptr + (UINT64)kSrvs * step});
    list->DrawInstanced(3, 1, 0, 0);
    return true;
}

bool Flow::Impl::compute(ID3D12PipelineState* pso, Map& out, UINT w, UINT h, UINT first,
                         std::initializer_list<Read> in) {
    Read reads[kSrvs];
    std::copy(in.begin(), in.end(), reads + first);
    D3D12_GPU_DESCRIPTOR_HANDLE at;
    if (!table(reads, out.tex.Get(), at)) return ++counts.noDescriptors, false;
    to(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    flush();
    list->SetPipelineState(pso);
    list->SetComputeRootConstantBufferView(0, cbVa);
    list->SetComputeRootConstantBufferView(1, cbVa);
    list->SetComputeRootDescriptorTable(2, at);
    list->SetComputeRootDescriptorTable(3, {at.ptr + (UINT64)kSrvs * step});
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = out.tex.Get();
    barriers.push_back(b);  // flow_cs's writes before the map is read
    return true;
}

// The runs that went, as the CPU sees them now.
void Flow::Impl::poll() {
    if (!flowFence) return;
    // A removed device's fences read as reached: say so once, before anything takes that for a result.
    if (!off && dev) {
        const HRESULT removed = dev->GetDeviceRemovedReason();
        if (removed != S_OK) {
            char where[96];
            std::snprintf(where, sizeof(where), "the game's device was removed (0x%08lX)", (unsigned long)removed);
            turn_off(where, kDeviceGone);
        }
    }
    const uint64_t completed = flowFence->GetCompletedValue();
    const int64_t now = clock_ns();
    for (Eye& e : eyes) {
        if (e.run != Eye::Run::Sent) continue;
        // The unit's 100 ms start when our fence reached what the run waits for (our backlog is not the unit's).
        if (!e.startNs && completed < e.value) {
            if (faults.clockAtSent)
                e.startNs = e.sentNs;
            else if (ours && ours->GetCompletedValue() >= e.waits)
                e.startNs = now;
            else
                continue;
        }
        switch (seen_of(completed, e.value, e.startNs ? e.startNs : now, now, !faults.noLateCheck)) {
            case Seen::Done: {
                e.run = Eye::Run::Done;
                const int64_t took = now - (e.startNs ? e.startNs : e.sentNs);
                ++counts.done;
                counts.doneNs += took;
                counts.longestNs = std::max(counts.longestNs, took);
                break;
            }
            case Seen::Late:
                hung = true;  // stays Sent: release() leaves what it was given alone
                unitHung = true;
                turn_off("its result (not there 100 ms after our queue had what it waits for)", kLate);
                break;
            case Seen::Waiting:
                break;
        }
    }
}

// ---------------------------------------------------------------- Flow

Flow::Flow() : impl_(std::make_unique<Impl>()) {}
Flow::~Flow() {
    release();
}

void Flow::set_library(std::unique_ptr<Library> library) {
    impl_->library = std::move(library);
    impl_->librarySet = true;
    impl_->loaded = false;
}
void Flow::set_wanted(bool on) {
    impl_->wanted = on;
}
void Flow::set_faults(const Faults& f) {
    impl_->faults = f;
}
bool Flow::on() const {
    return impl_->wanted && !impl_->off;
}

bool Flow::record(ID3D12GraphicsCommandList* list, int eye, const warp12::EyeSource& s, DXGI_FORMAT format) {
    Impl& p = *impl_;
    if (!p.wanted || p.off || !list || eye < 0 || eye > 1 || !s.colour || !s.w || !s.h || !valid_tan(s.tan))
        return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
    if (p.dev && p.dev.Get() != device.Get()) release();  // a new device: everything anew
    Impl& q = *impl_;
    if (q.working.load(std::memory_order_acquire)) return false;  // (being made on the warp maker's thread)
    if (!q.byWorker && !q.ready(device.Get())) return false;
    q.poll();
    if (q.off) return false;
    using Run = Impl::Eye::Run;
    Impl::Eye& e = q.eyes[eye];
    if (e.run != Run::None && e.time == s.time) return false;  // this frame's run is there already
    if (e.run == Run::Recorded || e.run == Run::Sent) return ++q.counts.busy, false;
    const D3D12_RESOURCE_DESC cd = s.colour->GetDesc();
    if (cd.Format != format && cd.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS &&
        cd.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS && cd.Format != DXGI_FORMAT_R10G10B10A2_TYPELESS &&
        cd.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS)
        return false;  // the warp draws this eye without its tone too (warp.cpp castable)
    const UINT w = half_of(s.w), h = half_of(s.h);
    q.eyeW[eye] = w;
    q.eyeH[eye] = h;
    // One session for both eyes: while the other eye still asks at the session's size, this one goes without, so two
    // eyes of different sizes never make the session anew each frame (a real size change moves both eyes).
    const int other = 1 - eye;
    if (!q.faults.sizeRuleOff && q.session && (w != q.sessionW || h != q.sessionH) && q.eyeW[other] == q.sessionW &&
        q.eyeH[other] == q.sessionH) {
        if (!std::exchange(q.sizesLogged, true))
            logf(
                "framegen paced d3d12: optical flow: eye %d's tone is %u x %u, eye %d's %u x %u; eye %d goes without "
                "it "
                "(one session, at the size it was made for)",
                eye, w, h, other, q.sessionW, q.sessionH, eye);
        return ++q.counts.otherSize, false;
    }
    if (q.byWorker) {  // the pipeline, the session and this size's textures: the warp maker's to make
        const auto made = [w, h](const Map& m) { return m.tex && m.w == w && m.h == h; };
        if (!q.flowPso || !q.session || q.sessionW != w || q.sessionH != h || !made(e.tone[0]) || !made(e.tone[1]) ||
            !made(e.turned) || !e.vectors.tex || !e.map.tex) {
            if (!q.due.load()) {
                q.dueDevice = device;
                q.dueW = w, q.dueH = h;
                q.due.store(true, std::memory_order_release);
            }
            return false;
        }
    } else {
        if (!q.open(w, h)) return q.off ? false : (++q.counts.busy, false);
        if (!q.make_eye(e, w, h)) return false;
    }
    int now = -1, before = -1;
    for (int k = 0; k < 2; ++k) {
        if (s.beforeTime > 0 && e.tone[k].time == s.beforeTime) before = k;
        if (e.tone[k].time == s.time) now = k;
    }
    q.begin(list);
    const warp12::WarpCb k =
        warp12::warp_constants(s, nullptr, before >= 0, false, w11::kFraction, w11::head_of(s.pose, s.before), true,
                               (uint32_t)cd.Width, cd.Height);
    if (!q.constants(k)) return ++q.counts.noDescriptors, false;
    e.madeTone = -1;
    if (now < 0) {
        now = before == 0 ? 1 : 0;
        Map& tone = e.tone[now];
        tone.time = 0;
        if (s.colourState != warp12::kShaderRead)
            q.barriers.push_back(transition(s.colour, s.colourState, warp12::kShaderRead));
        const bool drawn = q.pass(tone, q.tonePso.Get(), 0, {{s.colour, format, s.slice}});
        if (s.colourState != warp12::kShaderRead)
            q.barriers.push_back(transition(s.colour, warp12::kShaderRead, s.colourState));
        q.to(tone, D3D12_RESOURCE_STATE_COMMON);
        q.flush();
        if (!drawn) return false;
        tone.time = s.time;
        e.madeTone = now;
    }
    if (before < 0) return false;  // the first frame: its tone only
    q.to(e.tone[before], warp12::kShaderRead);
    const bool turned = q.pass(e.turned, q.turnedPso.Get(), 5, {{e.tone[before].tex.Get(), kImageFormat}});
    // Both back in COMMON, where the unit takes them (as the SDK's D3D12 sample keeps its textures).
    q.to(e.tone[before], D3D12_RESOURCE_STATE_COMMON);
    q.to(e.turned, D3D12_RESOURCE_STATE_COMMON);
    q.flush();
    if (!turned) return false;
    e.run = Run::Recorded;
    e.time = s.time;
    e.input = now;
    e.mapTime = 0;
    e.waited = e.late = e.used = false;
    return true;
}

void Flow::sent(ID3D12Fence* ours, uint64_t value) {
    Impl& p = *impl_;
    if (p.working.load(std::memory_order_acquire)) return;  // (nothing of ours in that list: record() made none)
    if (ours) p.ours = ours;
    p.tableRing.submitted(value);
    p.constantRing.submitted(value);
    for (Impl::Retired& r : p.retired)
        if (r.value == kPending) r.value = value;
    const uint64_t done = p.done();
    while (!p.retired.empty() && p.retired.front().value <= done) p.retired.pop_front();
    using Run = Impl::Eye::Run;
    for (Impl::Eye& e : p.eyes) {
        const bool unsent = !value || !ours;
        // A tone drawn in a list that wasn't sent is not there: never the next frame's frame before, with or without a
        // run (the first frame, a turned pass that failed). (The tests' planted defect keeps the old reset.)
        if (unsent && e.madeTone >= 0 && (!p.faults.keepUnsentTone || e.run == Run::Recorded))
            e.tone[e.madeTone].time = 0;
        e.madeTone = -1;
        if (e.run != Run::Recorded) continue;
        if (unsent || p.off) {
            e.run = Run::None;
            continue;
        }
        const FencePoint wait{ours, value}, through{p.flowFence.Get(), p.flowValue + 1};
        const int s =
            p.library->execute(p.session, e.tone[e.input].handle, e.turned.handle, e.vectors.handle, &wait, 1, through);
        if (s != kOk) {
            e.run = Run::None;
            p.turn_off("a run (nvOFExecuteD3D12)", s);
            continue;
        }
        p.flowValue = through.value;
        e.value = through.value;
        e.sentNs = clock_ns();
        e.waits = value;
        e.startNs = 0;
        e.run = Run::Sent;
        ++p.counts.runs;
    }
}

bool Flow::gate(ID3D12CommandQueue* queue, int eye, int64_t time) {
    Impl& p = *impl_;
    if (p.working.load(std::memory_order_acquire)) return false;
    if (!queue || eye < 0 || eye > 1 || !p.flowFence || !p.wanted) return false;  // switched off live: no Wait
    p.poll();
    if (p.off) return false;
    using Run = Impl::Eye::Run;
    Impl::Eye& e = p.eyes[eye];
    if (e.time != time || e.run == Run::None || e.run == Run::Recorded) return false;
    if (e.run == Run::Sent && !p.faults.noLateCheck) {  // not through yet: this picture without it
        if (!e.late) ++p.counts.late;
        e.late = true;
        return false;
    }
    // Through, seen on the CPU: the Wait can't hold our queue up. (The planted defect queues it regardless.)
    if (!e.waited) {
        if (FAILED(queue->Wait(p.flowFence.Get(), e.value))) {
            p.turn_off("our queue's wait for its result (ID3D12CommandQueue::Wait)", kGeneric);
            return false;
        }
        e.waited = true;
    }
    if (!e.used) ++p.counts.used;
    e.used = true;
    return true;
}

const FlowInput* Flow::record_map(ID3D12GraphicsCommandList* list, int eye, const warp12::EyeSource& s) {
    Impl& p = *impl_;
    if (p.working.load(std::memory_order_acquire)) return nullptr;
    if (!list || eye < 0 || eye > 1 || !p.wanted || !p.flowPso) return nullptr;
    Impl::Eye& e = p.eyes[eye];
    if (e.time != s.time || !e.waited || e.input < 0 || !e.vectors.tex) return nullptr;
    if (p.off && !p.faults.noLateCheck) return nullptr;
    p.begin(list);
    if (e.mapTime != s.time) {
        warp12::WarpCb k =
            warp12::warp_constants(s, nullptr, true, true, w11::kFraction, w11::head_of(s.pose, s.before), true, 0, 0);
        if (p.faults.scaleWrong) {
            k.hist[1] = (float)s.w;
            k.hist[2] = (float)s.h;
        }
        if (!p.constants(k)) return ++p.counts.noDescriptors, nullptr;
        p.to(e.vectors, warp12::kShaderRead);
        if (!p.compute(p.flowPso.Get(), e.map, e.vectors.w, e.vectors.h, 10, {{e.vectors.tex.Get(), kVectorFormat}})) {
            p.flush();
            return nullptr;
        }
        e.mapTime = s.time;
    }
    p.to(e.map, warp12::kShaderRead);
    p.to(e.tone[e.input], warp12::kShaderRead);
    p.to(e.turned, warp12::kShaderRead);
    p.flush();
    p.inputs[eye] = {e.map.tex.Get(), e.tone[e.input].tex.Get(), e.turned.tex.Get(), e.map.w, e.map.h};
    return &p.inputs[eye];
}

void Flow::close_list(ID3D12GraphicsCommandList* list) {
    Impl& p = *impl_;
    if (p.working.load(std::memory_order_acquire)) return;
    if (!list || p.touched.empty()) return;
    p.list = list;
    std::vector<Map*> touched;
    touched.swap(p.touched);
    for (Map* m : touched) p.to(*m, D3D12_RESOURCE_STATE_COMMON);
    p.flush();
}

Counts Flow::counts() const {
    return impl_->counts;
}

void Flow::log(double seconds) {
    Impl& p = *impl_;
    const Counts n = p.counts, b = std::exchange(p.logged, p.counts);
    p.counts.longestNs = 0;  // the second's
    p.logged.longestNs = 0;
    if (n.runs == b.runs && n.late == b.late && n.otherSize == b.otherSize) return;
    using U = unsigned long long;
    const uint64_t done = n.done - b.done;
    logf(
        "framegen paced d3d12: flow, %.1f s: runs %llu, used %llu, late %llu (drawn without it), busy %llu (a run "
        "still going: none asked), other eye's size %llu, descriptors none free %llu; a run seen done %.2f ms after it "
        "went on average, "
        "%.2f the longest; %.1f MB",
        seconds, (U)(n.runs - b.runs), (U)(n.used - b.used), (U)(n.late - b.late), (U)(n.busy - b.busy),
        (U)(n.otherSize - b.otherSize), (U)(n.noDescriptors - b.noDescriptors),
        done ? (double)(n.doneNs - b.doneNs) / (double)done / 1e6 : 0.0, (double)n.longestNs / 1e6,
        (double)n.bytes / 1e6);
}

bool Flow::map_for_tests(MapKind kind, int eye, MapView& out) const {
    const Impl& p = *impl_;
    if (eye < 0 || eye > 1) return false;
    const Impl::Eye& e = p.eyes[eye];
    const Map* m = nullptr;
    switch (kind) {
        case MapKind::Tone:
            m = e.tone[0].time >= e.tone[1].time ? &e.tone[0] : &e.tone[1];
            break;
        case MapKind::Turned:
            m = &e.turned;
            break;
        case MapKind::Vectors:
            m = &e.vectors;
            break;
        case MapKind::Map:
            m = &e.map;
            break;
    }
    if (!m || !m->tex) return false;
    out = {m->tex.Get(), m->format, m->w, m->h, m->state};
    return true;
}

ID3D12Fence* Flow::fence_for_tests() const {
    return impl_->flowFence.Get();
}

void Flow::set_made_by_worker(bool on) {
    impl_->byWorker = on;
}

bool Flow::wants_making() const {
    const Impl& p = *impl_;
    return p.byWorker && p.wanted && !p.off && p.due.load(std::memory_order_acquire) &&
           !p.working.load(std::memory_order_acquire);
}

void Flow::make_on_worker() {
    const std::lock_guard whole(workMutex_);  // (first: release() won't let this object's state go meanwhile)
    Impl& p = *impl_;
    if (!p.due.load(std::memory_order_acquire) || p.off) return;
    p.working.store(true, std::memory_order_release);
    const int64_t from = clock_ns();
    const UINT w = p.dueW, h = p.dueH;
    bool made = p.ready(p.dueDevice.Get()) && p.open(w, h);
    for (Impl::Eye& e : p.eyes) made = made && p.make_eye(e, w, h);
    p.dueDevice.Reset();
    p.due.store(false, std::memory_order_release);
    p.working.store(false, std::memory_order_release);
    if (made && onLogs < kOnLogs)
        logf(
            "framegen paced d3d12: optical flow: its pipeline, session and textures of %u x %u made on a thread of its "
            "own in %.0f ms (pictures without the flow meanwhile)",
            w, h, (double)(clock_ns() - from) / 1e6);
}

void Flow::release() {
    const std::lock_guard whole(workMutex_);  // (a make in progress finishes first)
    Impl& p = *impl_;
    const bool removed = p.removed();
    // A run out: waited for a little; one called late is looked at once more (it may have finished since).
    bool going = false;
    if (p.session && !removed)
        for (const Impl::Eye& e : p.eyes)
            if (e.run == Impl::Eye::Run::Sent && !wait_fence(p.flowFence.Get(), e.value, p.hung ? 0 : kReleaseWaitMs))
                going = true;
    if (p.hung && p.session && !removed && !going) {
        unitHung = false;
        log_line(
            "framegen paced d3d12: optical flow: the late run finished after all: its session let go as usual (the "
            "flow stays off for this session only)");
    }
    std::unique_ptr<Library> library = std::move(p.library);
    bool librarySet = p.librarySet, loaded = p.loaded;
    if (p.session && going) {
        // The unit may still write into what it was given: all of it kept, never freed.
        Abandoned a;
        a.session = p.session;
        for (Impl::Eye& e : p.eyes)
            for (Map* m : {&e.tone[0], &e.tone[1], &e.turned, &e.vectors, &e.map})
                if (m->tex) a.textures.push_back(m->tex);
        a.library = std::move(library);
        abandoned().push_back(std::move(a));
        librarySet = loaded = false;
        logf("framegen paced d3d12: optical flow: a run never finished; its session and textures are left as they are");
    } else if (p.session && removed) {
        log_line(
            "framegen paced d3d12: optical flow: the device was removed: the unit's session and textures are not let "
            "go "
            "through it (NVIDIA's guide says nothing of that case)");
    } else if (p.session && library) {
        for (Impl::Eye& e : p.eyes)
            for (Map* m : {&e.tone[0], &e.tone[1], &e.turned, &e.vectors})
                if (m->handle) library->unregister_texture(m->handle), m->handle = nullptr;
        library->destroy(p.session);
    }
    const bool wanted = p.wanted, stuck = going, byWorker = p.byWorker;
    const Faults faults = p.faults;
    Counts counts = p.counts;
    counts.bytes = 0;
    impl_ = std::make_unique<Impl>();
    Impl& n = *impl_;
    n.wanted = wanted;
    n.byWorker = byWorker;
    n.faults = faults;
    n.counts = n.logged = counts;
    if (!stuck) {  // a hung unit stays off (and unitHung for the process): a new session would use the same unit
        n.library = std::move(library);
        n.librarySet = librarySet;
        n.loaded = loaded;
    } else {
        n.off = true;
    }
}

}  // namespace simqvfr::layer::framegen_paced_d3d12::flow12
