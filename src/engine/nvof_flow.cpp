// NVIDIA's optical flow engine for DLSS's motion vectors (nvof_flow.h).
#include "nvof_flow.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "d3d11_kit.h"
#include "nvof_flow_shaders.h"

#ifdef SIM_QVFR_NVOF
#include <nvOpticalFlowCommon.h>
#include <nvOpticalFlowD3D11.h>
#endif

using Microsoft::WRL::ComPtr;

namespace simqvfr::flow {
namespace {

Config cfg;

}  // namespace

void configure(const Config& c) {
    cfg = c;
    cfg.mode = std::clamp(cfg.mode, 0, 2);
    cfg.downscale = cfg.downscale >= 4 ? 4 : cfg.downscale >= 2 ? 2 : 1;
    cfg.perf = std::clamp(cfg.perf, 0, 2);
    cfg.grid = cfg.grid <= 1 ? 1 : cfg.grid <= 2 ? 2 : 4;
    cfg.maxCost = std::clamp(cfg.maxCost, 0, 255);
}

int mode() { return cfg.mode; }

#ifndef SIM_QVFR_NVOF

// A build without the Optical Flow SDK's headers: nothing runs (the adapter keeps the cars' tracking).
bool built_in() { return false; }
bool wanted() { return false; }
void begin_pass(int) {}
bool run_eye(ID3D11DeviceContext*, const EyeFrame&) { return false; }
bool merge(ID3D11DeviceContext*, const Merge&) { return false; }
void frame_end(unsigned long long) {}
void release_views() {}
void shutdown() {}

#else

namespace {

// A texture NVOFA reads or writes, registered with it. `work` is the one our passes bind: the same texture, or (where
// NVOFA refused it with our bind flags) one beside it, copied to or from `nv` around the execution.
struct NvTex {
    ComPtr<ID3D11Texture2D> nv, work;
    NvOFGPUBufferHandle handle = nullptr;
    bool copied = false;
};

// GPU time between two points on the context, read a frame or more later without a stall (one in flight at a time).
struct GpuTimer {
    ComPtr<ID3D11Query> disjoint, begin, end;
    bool pending = false;
};

struct Eye {
    NvOFHandle of = nullptr;
    unsigned w = 0, h = 0;    // the eye as drawn
    unsigned lw = 0, lh = 0;  // the flow's input (w / n, h / n)
    unsigned gw = 0, gh = 0;  // its output grid
    unsigned hw = 0, hh = 0;  // its hint grid (8 input pixels a hint)
    int n = 2, grid = 4;
    bool hints = false, cost = false, refused = false;
    DXGI_FORMAT colourFormat = DXGI_FORMAT_UNKNOWN;
    // The luma pass's source: the scene itself where it is a single-sample shader resource of a format it can sample
    // (`direct`, held while it is the scene: its view and size), else the eye's region copied into `colour` (made then).
    ComPtr<ID3D11Resource> direct;
    ComPtr<ID3D11ShaderResourceView> directSrv;
    unsigned directW = 0, directH = 0;
    ID3D11Resource* refusedScene = nullptr;  // the last scene found unusable directly (compared only, not held)
    int sourceSaid = -1;                // the source last logged: 1 the scene, 0 the copy
    ComPtr<ID3D11Texture2D> colour;
    ComPtr<ID3D11ShaderResourceView> colourSrv;
    NvTex luma[2], hint, out, costBuf;
    ComPtr<ID3D11RenderTargetView> lumaRtv[2], hintRtv;
    ComPtr<ID3D11ShaderResourceView> outSrv, costSrv;
    ComPtr<ID3D11Texture2D> mv;  // the decoded flow (kDecodePs), RGBA16F at the grid's size
    ComPtr<ID3D11RenderTargetView> mvRtv;
    ComPtr<ID3D11ShaderResourceView> mvSrv;
    int at = 0;               // luma[at] is this frame's
    bool haveBefore = false;  // luma[1 - at] holds the frame before's
    bool temporalStale = true;  // NVOFA's own temporal hints are from before a gap: off for the next execution
    bool ready = false;       // mv is this frame's (begin_pass clears it)
    bool outUint = false, hintUint = false, rgba = false;
    GpuTimer timer;  // the flow's work, the luma to the decode
};

struct Scratch {  // a view's merged vectors before they go back into its own (merge)
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> rtv;
    unsigned w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    GpuTimer timer;  // the view's merge pass and its copy back
};

struct State {
    bool off = false;
    bool loaded = false, apiMissing = false;
    HMODULE dll = nullptr;
    NV_OF_D3D11_API_FUNCTION_LIST api{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;  // the one NVOFA's sessions were made on
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> lumaR, lumaRgba, hintS, hintU, decodeS, decodeU, mergePs;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11SamplerState> linearClamp;
    Eye eyes[2];
    Scratch scratch[6];
    bool shadersReady = false;
    // Since the last log line.
    unsigned long long flows = 0, merges = 0, failures = 0, firstFrames = 0;
    double cpuMs = 0, gpuMs = 0;
    // cpuMs split (the rest: the API's load, the sessions' checks, the timer's reads): the colour's copy and the luma
    // pass, the hints' pass, NvOFExecute's call alone, the decode (with NVOFA's output copies), the views' merges.
    double cpuLuma = 0, cpuHints = 0, cpuExecute = 0, cpuDecode = 0, cpuMerge = 0;
    unsigned long long gpuSamples = 0;
    double mergeGpuMs = 0;  // the views' merges (each its pass and the copy back into the view's vectors)
    // Config::diag: this block's ordering (a Flush right before NvOFExecute or not), and per ordering since the last
    // line: the Flush's and the call's wall time (ms) and the thread's own cycles in them; the event query ended before
    // the call, done before it and done right after it.
    struct Diag {
        double flushMs = 0, execMs = 0;
        unsigned long long flushCycles = 0, execCycles = 0, calls = 0, doneBefore = 0, doneAfter = 0;
    } diag;
    bool diagFlush = false;
    ComPtr<ID3D11Query> diagEvent;
    unsigned long long diagTsc0 = 0;  // the TSC and the clock at the block's start: the TSC's rate (cycles per ms)
    double diagMs0 = 0;
    unsigned long long mergeGpuSamples = 0;
    unsigned long long nextLog = 900;
    bool firstSaid = false;
} st;

struct alignas(16) Constants {
    float v[11][4];  // the merge's rows 6-9: its reprojection, row 10: the frame before's shift and its depth's test
};

void say(const char* format, ...) {
    va_list args;
    va_start(args, format);
    log_tagged_v(cfg.tag ? cfg.tag : "dlss flow", format, args);
    va_end(args);
}

void give_up(const char* why) { give_up_once(st.off, cfg.tag ? cfg.tag : "dlss flow", why); }

double now_ms() {
    static double perMs = 0;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    if (perMs == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        perMs = static_cast<double>(f.QuadPart) / 1000.0;
    }
    return static_cast<double>(t.QuadPart) / perMs;
}

const char* status_name(NV_OF_STATUS s) {
    switch (s) {
        case NV_OF_SUCCESS: return "success";
        case NV_OF_ERR_OF_NOT_AVAILABLE: return "no optical flow engine on this GPU";
        case NV_OF_ERR_UNSUPPORTED_DEVICE: return "device not supported";
        case NV_OF_ERR_DEVICE_DOES_NOT_EXIST: return "device lost";
        case NV_OF_ERR_INVALID_PTR: return "invalid pointer";
        case NV_OF_ERR_INVALID_PARAM: return "invalid parameter";
        case NV_OF_ERR_INVALID_CALL: return "invalid call";
        case NV_OF_ERR_INVALID_VERSION: return "API version not supported by the driver";
        case NV_OF_ERR_OUT_OF_MEMORY: return "out of memory";
        case NV_OF_ERR_NOT_INITIALIZED: return "not initialized";
        case NV_OF_ERR_UNSUPPORTED_FEATURE: return "unsupported feature";
        default: return "generic error";
    }
}

// What NVOFA says of its last failure on `of`, after the status.
void say_failure(NvOFHandle of, const char* what, NV_OF_STATUS s) {
    char text[MIN_ERROR_STRING_SIZE * 4] = "";
    uint32_t size = sizeof(text);
    if (of && st.api.nvOFGetLastError)
        st.api.nvOFGetLastError(of, text, &size);
    say("%s failed: %s (%d)%s%s", what, status_name(s), static_cast<int>(s), text[0] ? ": " : "", text);
}

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* profile, const D3D_SHADER_MACRO* macros) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), "nvof", macros, nullptr, entry, profile, 0, 0, &code, &errors))) {
        say("shader %s: %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

bool make_ps(const char* source, const D3D_SHADER_MACRO* macros, ComPtr<ID3D11PixelShader>& ps) {
    const auto code = compile(source, "ps", "ps_5_0", macros);
    return code && SUCCEEDED(st.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps));
}

bool make_shaders() {
    if (st.shadersReady)
        return true;
    const D3D_SHADER_MACRO rgba[] = {{"RGBA", "1"}, {nullptr, nullptr}};
    const D3D_SHADER_MACRO hintU[] = {{"HINT_UINT", "1"}, {nullptr, nullptr}};
    const D3D_SHADER_MACRO flowU[] = {{"FLOW_UINT", "1"}, {nullptr, nullptr}};
    const auto vs = compile(kFlowVs, "vs", "vs_5_0", nullptr);
    if (!vs || FAILED(st.device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &st.vs)) ||
        !make_ps(kLumaPs, nullptr, st.lumaR) || !make_ps(kLumaPs, rgba, st.lumaRgba) ||
        !make_ps(kHintPs, nullptr, st.hintS) || !make_ps(kHintPs, hintU, st.hintU) ||
        !make_ps(kDecodePs, nullptr, st.decodeS) || !make_ps(kDecodePs, flowU, st.decodeU) ||
        !make_ps(kMergePs, nullptr, st.mergePs) || !make_constant_buffer(st.device.Get(), sizeof(Constants), st.constants) ||
        !make_linear_clamp_sampler(st.device.Get(), st.linearClamp))
        return false;
    st.shadersReady = true;
    return true;
}

// The driver's nvofapi64.dll (System32 only), its D3D11 function list.
bool load_api() {
    if (st.loaded)
        return true;
    if (st.apiMissing)
        return false;
    st.dll = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!st.dll) {
        st.apiMissing = true;
        give_up("the driver has no nvofapi64.dll (not an NVIDIA driver, or too old)");
        return false;
    }
    using CreateFn = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_D3D11_API_FUNCTION_LIST*);
    using MaxFn = NV_OF_STATUS(NVOFAPI*)(uint32_t*);
    const auto create = reinterpret_cast<CreateFn>(GetProcAddress(st.dll, "NvOFAPICreateInstanceD3D11"));
    const auto maxVersion = reinterpret_cast<MaxFn>(GetProcAddress(st.dll, "NvOFGetMaxSupportedApiVersion"));
    uint32_t driverVersion = 0;
    if (maxVersion)
        maxVersion(&driverVersion);
    NV_OF_STATUS s = create ? create(NV_OF_API_VERSION, &st.api) : NV_OF_ERR_GENERIC;
    if (s != NV_OF_SUCCESS || !st.api.nvCreateOpticalFlowD3D11 || !st.api.nvOFInit || !st.api.nvOFExecute) {
        st.apiMissing = true;
        char why[192];
        std::snprintf(why, sizeof(why), "nvofapi64.dll's D3D11 interface: %s (built for API %u.%u, the driver offers %u.%u)",
                      create ? status_name(s) : "NvOFAPICreateInstanceD3D11 not exported", NV_OF_API_MAJOR_VERSION,
                      NV_OF_API_MINOR_VERSION, driverVersion >> 4, driverVersion & 15);
        give_up(why);
        return false;
    }
    st.loaded = true;
    say("NVIDIA's optical flow API loaded (built for %u.%u, the driver offers %u.%u)", NV_OF_API_MAJOR_VERSION,
        NV_OF_API_MINOR_VERSION, driverVersion >> 4, driverVersion & 15);
    return true;
}

std::vector<uint32_t> caps(NvOFHandle of, NV_OF_CAPS which) {
    uint32_t size = 0;
    std::vector<uint32_t> values;
    if (st.api.nvOFGetCaps(of, which, nullptr, &size) != NV_OF_SUCCESS || !size)
        return values;
    values.resize(size);
    if (st.api.nvOFGetCaps(of, which, values.data(), &size) != NV_OF_SUCCESS)
        values.clear();
    values.resize((std::min)(static_cast<size_t>(size), values.size()));
    return values;
}

bool has(const std::vector<uint32_t>& list, uint32_t value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

// The DXGI formats NVOFA takes for `usage`; the first of `wanted` it offers (UNKNOWN: none).
DXGI_FORMAT pick_format(NvOFHandle of, NV_OF_BUFFER_USAGE usage, std::initializer_list<DXGI_FORMAT> wanted) {
    uint32_t count = 0;
    if (st.api.nvOFGetSurfaceFormatCountD3D11(of, usage, NV_OF_MODE_OPTICALFLOW, &count) != NV_OF_SUCCESS || !count)
        return DXGI_FORMAT_UNKNOWN;
    std::vector<DXGI_FORMAT> offered(count);
    if (st.api.nvOFGetSurfaceFormatD3D11(of, usage, NV_OF_MODE_OPTICALFLOW, offered.data()) != NV_OF_SUCCESS)
        return DXGI_FORMAT_UNKNOWN;
    for (DXGI_FORMAT f : wanted)
        if (std::find(offered.begin(), offered.end(), f) != offered.end())
            return f;
    return DXGI_FORMAT_UNKNOWN;
}

// A texture for NVOFA, registered: with `bind` if NVOFA takes it so, else a plain one for NVOFA and a bound one beside it.
bool make_nv(NvOFHandle of, NvTex& t, unsigned w, unsigned h, DXGI_FORMAT format, UINT bind) {
    t = NvTex{};
    if (make_texture2d(st.device.Get(), t.nv, w, h, format, bind) &&
        st.api.nvOFRegisterResourceD3D11(of, t.nv.Get(), &t.handle) == NV_OF_SUCCESS) {
        t.work = t.nv;
        return true;
    }
    t.handle = nullptr;
    if (!make_texture2d(st.device.Get(), t.nv, w, h, format, 0) ||
        st.api.nvOFRegisterResourceD3D11(of, t.nv.Get(), &t.handle) != NV_OF_SUCCESS) {
        t = NvTex{};
        return false;
    }
    t.copied = true;
    return make_texture2d(st.device.Get(), t.work, w, h, format, bind);
}

void release_nv(NvTex& t) {
    if (t.handle && st.api.nvOFUnregisterResourceD3D11)
        st.api.nvOFUnregisterResourceD3D11(t.handle);
    t = NvTex{};
}

void release_eye(Eye& e) {
    for (NvTex* t : {&e.luma[0], &e.luma[1], &e.hint, &e.out, &e.costBuf})
        release_nv(*t);
    if (e.of && st.api.nvOFDestroy)
        st.api.nvOFDestroy(e.of);
    e = Eye{};
}

// Eye `index`'s session at the eye's size (made again when it changes). False: none (refused at this size: not tried
// again until the size changes).
bool ensure_eye(int index, unsigned w, unsigned h, DXGI_FORMAT colourFormat) {
    Eye& e = st.eyes[index];
    const int n = cfg.downscale;
    if (e.w == w && e.h == h && e.n == n && e.colourFormat == colourFormat && (e.of || e.refused))
        return e.of != nullptr;
    release_eye(e);
    e.w = w, e.h = h, e.n = n, e.colourFormat = colourFormat;
    const auto refuse = [&](const char* what) {
        say("eye %d's flow at %ux%u (input %ux%u): %s; the vectors stay the reprojection's", index, w, h, w / n, h / n, what);
        NvOFHandle of = e.of;
        e.of = nullptr;
        for (NvTex* t : {&e.luma[0], &e.luma[1], &e.hint, &e.out, &e.costBuf})
            release_nv(*t);
        if (of)
            st.api.nvOFDestroy(of);
        e.refused = true;
        ++st.failures;
        return false;
    };
    e.lw = (std::max)(1u, w / n);
    e.lh = (std::max)(1u, h / n);
    NV_OF_STATUS s = st.api.nvCreateOpticalFlowD3D11(st.device.Get(), st.context.Get(), &e.of);
    if (s != NV_OF_SUCCESS || !e.of) {
        e.of = nullptr;
        say_failure(nullptr, "NvCreateOpticalFlowD3D11", s);
        // No engine on this GPU, or a device it doesn't take: nothing will change in this session.
        if (s == NV_OF_ERR_OF_NOT_AVAILABLE || s == NV_OF_ERR_UNSUPPORTED_DEVICE)
            give_up(status_name(s));
        return refuse("no session");
    }
    const auto widthMin = caps(e.of, NV_OF_CAPS_WIDTH_MIN), heightMin = caps(e.of, NV_OF_CAPS_HEIGHT_MIN);
    const auto widthMax = caps(e.of, NV_OF_CAPS_WIDTH_MAX), heightMax = caps(e.of, NV_OF_CAPS_HEIGHT_MAX);
    if ((!widthMin.empty() && e.lw < widthMin[0]) || (!heightMin.empty() && e.lh < heightMin[0]) ||
        (!widthMax.empty() && e.lw > widthMax[0]) || (!heightMax.empty() && e.lh > heightMax[0]))
        return refuse("the input's size is outside what NVOFA takes (lmu_dlss_flow_downscale)");
    const auto grids = caps(e.of, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES);
    e.grid = cfg.grid;
    if (!grids.empty() && !has(grids, static_cast<uint32_t>(e.grid))) {
        say("an output grid of %d isn't offered on this GPU: 4", e.grid);
        e.grid = 4;
    }
    const auto hintGrids = caps(e.of, NV_OF_CAPS_SUPPORTED_HINT_GRID_SIZES);
    const auto hintOk = caps(e.of, NV_OF_CAPS_SUPPORT_HINT_WITH_OF_MODE);
    e.hints = cfg.hints && (hintOk.empty() || hintOk[0] != 0) && (hintGrids.empty() || has(hintGrids, 8));
    NV_OF_INIT_PARAMS init{};
    init.width = e.lw;
    init.height = e.lh;
    init.outGridSize = static_cast<NV_OF_OUTPUT_VECTOR_GRID_SIZE>(e.grid);
    init.hintGridSize = e.hints ? NV_OF_HINT_VECTOR_GRID_SIZE_8 : NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
    init.mode = NV_OF_MODE_OPTICALFLOW;
    init.perfLevel = cfg.perf == 0 ? NV_OF_PERF_LEVEL_SLOW : cfg.perf == 1 ? NV_OF_PERF_LEVEL_MEDIUM : NV_OF_PERF_LEVEL_FAST;
    init.enableExternalHints = e.hints ? NV_OF_TRUE : NV_OF_FALSE;
    init.hPrivData = nullptr;
    init.disparityRange = NV_OF_STEREO_DISPARITY_RANGE_UNDEFINED;
    init.enableRoi = NV_OF_FALSE;
#if NV_OF_API_MAJOR_VERSION >= 5
    init.predDirection = NV_OF_PRED_DIRECTION_FORWARD;  // this frame -> the last only (both ways would cost double)
    init.enableGlobalFlow = NV_OF_FALSE;
#endif
    // The input: grey first, else RGBA (the grey in each channel). SDK 5's sessions fix the input's format at their
    // start (inputBufferFormat), so each try is a session of its own; the texture's format must be one NVOFA lists for it.
    const NV_OF_BUFFER_FORMAT inputs[] = {NV_OF_BUFFER_FORMAT_GRAYSCALE8, NV_OF_BUFFER_FORMAT_ABGR8};
    DXGI_FORMAT in = DXGI_FORMAT_UNKNOWN;
    for (size_t k = 0; k < std::size(inputs) && in == DXGI_FORMAT_UNKNOWN; ++k) {
        if (!e.of) {
            s = st.api.nvCreateOpticalFlowD3D11(st.device.Get(), st.context.Get(), &e.of);
            if (s != NV_OF_SUCCESS || !e.of) {
                e.of = nullptr;
                say_failure(nullptr, "NvCreateOpticalFlowD3D11", s);
                return refuse("no session");
            }
        }
#if NV_OF_API_MAJOR_VERSION >= 5
        init.inputBufferFormat = inputs[k];
#endif
        init.enableOutputCost = cfg.mode == 1 && cfg.maxCost < 255 ? NV_OF_TRUE : NV_OF_FALSE;
        s = st.api.nvOFInit(e.of, &init);
        if (s != NV_OF_SUCCESS && init.enableOutputCost) {  // Turing: no hardware cost
            init.enableOutputCost = NV_OF_FALSE;
            s = st.api.nvOFInit(e.of, &init);
        }
        if (s == NV_OF_SUCCESS) {
#if NV_OF_API_MAJOR_VERSION >= 5
            in = k == 0 ? pick_format(e.of, NV_OF_BUFFER_USAGE_INPUT, {DXGI_FORMAT_R8_UNORM})
                        : pick_format(e.of, NV_OF_BUFFER_USAGE_INPUT, {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM});
#else  // older SDKs: the format is the texture's alone
            in = pick_format(e.of, NV_OF_BUFFER_USAGE_INPUT,
                             {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM});
#endif
            if (in != DXGI_FORMAT_UNKNOWN)
                break;
            say("eye %d: NVOFA started with a %s input but lists no texture format for it", index, k == 0 ? "grey" : "RGBA");
        } else {
            say_failure(e.of, k == 0 ? "NvOFInit (grey input)" : "NvOFInit (RGBA input)", s);
        }
        st.api.nvOFDestroy(e.of);  // the next try is a new session
        e.of = nullptr;
    }
    if (in == DXGI_FORMAT_UNKNOWN)
        return refuse("not initialized with either input format");
    e.cost = init.enableOutputCost == NV_OF_TRUE;
    e.gw = (e.lw + e.grid - 1) / e.grid;
    e.gh = (e.lh + e.grid - 1) / e.grid;
    e.hw = (e.lw + 7) / 8;
    e.hh = (e.lh + 7) / 8;
    // The vectors signed (else unsigned, sign-extended in the decode).
    const DXGI_FORMAT out = pick_format(e.of, NV_OF_BUFFER_USAGE_OUTPUT, {DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_UINT});
    const DXGI_FORMAT hint =
        e.hints ? pick_format(e.of, NV_OF_BUFFER_USAGE_HINT, {DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_UINT})
                : DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT cost = e.cost ? pick_format(e.of, NV_OF_BUFFER_USAGE_COST, {DXGI_FORMAT_R8_UINT}) : DXGI_FORMAT_UNKNOWN;
    if (out == DXGI_FORMAT_UNKNOWN)
        return refuse("NVOFA offers no output format we can read");
    if (e.hints && hint == DXGI_FORMAT_UNKNOWN)
        return refuse("NVOFA offers no hint format we can draw (lmu_dlss_flow_hints=0 runs it without)");
    e.cost = e.cost && cost != DXGI_FORMAT_UNKNOWN;  // a 32-bit cost only: no cost test
    e.rgba = in != DXGI_FORMAT_R8_UNORM;
    e.outUint = out == DXGI_FORMAT_R16G16_UINT;
    e.hintUint = hint == DXGI_FORMAT_R16G16_UINT;
    const UINT drawn = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    bool ok = make_nv(e.of, e.luma[0], e.lw, e.lh, in, D3D11_BIND_RENDER_TARGET) &&
              make_nv(e.of, e.luma[1], e.lw, e.lh, in, D3D11_BIND_RENDER_TARGET) &&
              make_nv(e.of, e.out, e.gw, e.gh, out, D3D11_BIND_SHADER_RESOURCE) &&
              (!e.hints || make_nv(e.of, e.hint, e.hw, e.hh, hint, D3D11_BIND_RENDER_TARGET)) &&
              (!e.cost || make_nv(e.of, e.costBuf, e.gw, e.gh, cost, D3D11_BIND_SHADER_RESOURCE));
    ok = ok && SUCCEEDED(st.device->CreateRenderTargetView(e.luma[0].work.Get(), nullptr, &e.lumaRtv[0])) &&
         SUCCEEDED(st.device->CreateRenderTargetView(e.luma[1].work.Get(), nullptr, &e.lumaRtv[1])) &&
         SUCCEEDED(st.device->CreateShaderResourceView(e.out.work.Get(), nullptr, &e.outSrv)) &&
         (!e.hints || SUCCEEDED(st.device->CreateRenderTargetView(e.hint.work.Get(), nullptr, &e.hintRtv))) &&
         (!e.cost || SUCCEEDED(st.device->CreateShaderResourceView(e.costBuf.work.Get(), nullptr, &e.costSrv)));
    ok = ok && make_texture2d(st.device.Get(), e.mv, e.gw, e.gh, DXGI_FORMAT_R16G16B16A16_FLOAT, drawn) &&
         SUCCEEDED(st.device->CreateRenderTargetView(e.mv.Get(), nullptr, &e.mvRtv)) &&
         SUCCEEDED(st.device->CreateShaderResourceView(e.mv.Get(), nullptr, &e.mvSrv));
    if (!ok)
        return refuse("its textures couldn't be made or registered");
    const bool copies = e.luma[0].copied || e.out.copied || e.hint.copied || e.costBuf.copied;
    say("eye %d's flow made: %ux%u from %ux%u (1/%d), grid %d (%ux%u vectors), %s, hints %s, cost %s, input %s%s", index,
        e.lw, e.lh, w, h, n, e.grid, e.gw, e.gh, cfg.perf == 0 ? "slow" : cfg.perf == 1 ? "medium" : "fast",
        e.hints ? "from the reprojection" : "off", e.cost ? "on" : "off", e.rgba ? "RGBA" : "grey",
        copies ? " (copied beside NVOFA's own textures)" : "");
    return true;
}

void draw(ID3D11DeviceContext* context, ID3D11PixelShader* ps, unsigned w, unsigned h, const Constants& c) {
    context->UpdateSubresource(st.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
    context->RSSetViewports(1, &vp);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(st.vs.Get(), nullptr, 0);
    context->PSSetShader(ps, nullptr, 0);
    context->PSSetConstantBuffers(0, 1, st.constants.GetAddressOf());
    context->PSSetSamplers(0, 1, st.linearClamp.GetAddressOf());
    context->Draw(3, 0);
}

void unbind(ID3D11DeviceContext* context) {
    ID3D11ShaderResourceView* none[4] = {};
    context->OMSetRenderTargets(0, nullptr, nullptr);
    context->PSSetShaderResources(0, 4, none);
}

// The timer's last measure, when it's in (no wait): added to `ms`, `samples` counted.
void timer_read(ID3D11DeviceContext* context, GpuTimer& t, double& ms, unsigned long long& samples) {
    if (!t.pending)
        return;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    UINT64 t0 = 0, t1 = 0;
    if (context->GetData(t.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        context->GetData(t.begin.Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        context->GetData(t.end.Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return;
    t.pending = false;
    if (!dj.Disjoint && dj.Frequency && t1 >= t0) {
        ms += 1000.0 * static_cast<double>(t1 - t0) / static_cast<double>(dj.Frequency);
        ++samples;
    }
}

// Starts a measure (its queries made the first time): false while the last is still in flight, or without queries.
bool timer_start(ID3D11DeviceContext* context, GpuTimer& t, double& ms, unsigned long long& samples) {
    timer_read(context, t, ms, samples);
    if (t.pending)
        return false;
    if (!t.disjoint) {
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        st.device->CreateQuery(&qd, &t.disjoint);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        st.device->CreateQuery(&qd, &t.begin);
        st.device->CreateQuery(&qd, &t.end);
    }
    if (!t.disjoint || !t.begin || !t.end)
        return false;
    context->Begin(t.disjoint.Get());
    context->End(t.begin.Get());
    return true;
}

void timer_stop(ID3D11DeviceContext* context, GpuTimer& t) {
    context->End(t.end.Get());
    context->End(t.disjoint.Get());
    t.pending = true;
}

}  // namespace

// The scene as the luma pass's source, without a copy: a single-sample 2D texture (one slice) bound as a shader
// resource, of a format the GPU samples. False: the copy (said once each way, per eye).
bool direct_source(Eye& e, int eye, ID3D11Resource* scene) {
    if (e.direct.Get() == scene && e.directSrv)
        return true;
    e.direct.Reset();
    e.directSrv.Reset();
    bool ok = false;
    const char* why = "not a 2D texture";
    if (scene != e.refusedScene) {
        ComPtr<ID3D11Texture2D> texture;
        D3D11_TEXTURE2D_DESC td{};
        UINT support = 0;
        if (SUCCEEDED(scene->QueryInterface(IID_PPV_ARGS(&texture)))) {
            texture->GetDesc(&td);
            why = !(td.BindFlags & D3D11_BIND_SHADER_RESOURCE) ? "not bound as a shader resource"
                  : td.SampleDesc.Count != 1                   ? "multisampled"
                  : td.ArraySize != 1                          ? "an array"
                  : FAILED(st.device->CheckFormatSupport(td.Format, &support)) ||
                          !(support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)
                      ? "a format that can't be sampled (typeless?)"
                      : nullptr;
            if (!why) {
                ok = SUCCEEDED(st.device->CreateShaderResourceView(scene, nullptr, &e.directSrv));
                why = ok ? nullptr : "its shader resource view was refused";
            }
        }
        if (ok) {
            e.direct = scene;
            e.directW = td.Width;
            e.directH = td.Height;
        } else {
            e.directSrv.Reset();
            e.refusedScene = scene;
        }
    }
    if (e.sourceSaid != (ok ? 1 : 0)) {
        e.sourceSaid = ok ? 1 : 0;
        if (ok)
            say("eye %d's flow reads the scene directly (no copy of the eye)", eye);
        else
            say("eye %d's flow copies the eye from the scene first (the scene is %s)", eye,
                why ? why : "the one found unusable before");
    }
    return ok;
}

bool built_in() { return true; }
bool wanted() { return cfg.mode > 0 && !st.off; }

void begin_pass(int eye) {
    if (eye >= 0 && eye < 2)
        st.eyes[eye].ready = false;
}

bool run_eye(ID3D11DeviceContext* context, const EyeFrame& f) {
    if (!wanted() || !context || f.eye < 0 || f.eye > 1 || !f.scene || !f.vectors || !f.w || !f.h)
        return false;
    const double t0 = now_ms();
    if (!st.device) {
        context->GetDevice(&st.device);
        st.context = context;
    }
    if (context != st.context.Get())  // NVOFA's sessions belong to the context they were made on
        return false;
    if (!load_api() || !make_shaders()) {
        if (!st.off)
            give_up("its shaders couldn't be made");
        return false;
    }
    Eye& e = st.eyes[f.eye];
    e.ready = false;
    if (!ensure_eye(f.eye, f.w, f.h, f.format))
        return false;
    const bool timing = timer_start(context, e.timer, st.gpuMs, st.gpuSamples);
    // This frame's input: the eye's colour, as grey, at the flow's size.
    if (!f.history) {
        e.haveBefore = false;
        e.temporalStale = true;
    }
    e.at = 1 - e.at;
    double t = now_ms();  // the split's clock (State::cpuLuma...)
    const auto lap = [&t](double& total) {
        const double n = now_ms();
        total += n - t;
        t = n;
    };
    Constants c{};
    c.v[0][0] = static_cast<float>(e.n);
    ID3D11ShaderResourceView* source = nullptr;
    if (direct_source(e, f.eye, f.scene)) {  // the eye where it is in the scene
        source = e.directSrv.Get();
        c.v[0][1] = static_cast<float>(e.directW);
        c.v[0][2] = static_cast<float>(e.directH);
        c.v[1][0] = static_cast<float>(f.x);
        c.v[1][1] = static_cast<float>(f.y);
    } else {  // the eye's region copied first
        if (!e.colour &&
            (!make_texture2d(st.device.Get(), e.colour, e.w, e.h, e.colourFormat, D3D11_BIND_SHADER_RESOURCE) ||
             FAILED(st.device->CreateShaderResourceView(e.colour.Get(), nullptr, &e.colourSrv)))) {
            e.colour.Reset();
            e.colourSrv.Reset();
            if (st.failures < 5)
                say("eye %d's copy of the scene (%ux%u) couldn't be made", f.eye, e.w, e.h);
            ++st.failures;
            if (timing)
                timer_stop(context, e.timer);
            e.at = 1 - e.at;  // this frame's luma wasn't made: the last frame's stays the reference
            return false;
        }
        const D3D11_BOX box{f.x, f.y, 0, f.x + f.w, f.y + f.h, 1};
        context->CopySubresourceRegion(e.colour.Get(), 0, 0, 0, 0, f.scene, 0, &box);
        source = e.colourSrv.Get();
        c.v[0][1] = static_cast<float>(f.w);
        c.v[0][2] = static_cast<float>(f.h);
    }
    context->OMSetRenderTargets(1, e.lumaRtv[e.at].GetAddressOf(), nullptr);
    context->PSSetShaderResources(0, 1, &source);
    draw(context, e.rgba ? st.lumaRgba.Get() : st.lumaR.Get(), e.lw, e.lh, c);
    unbind(context);
    if (e.luma[e.at].copied)
        context->CopyResource(e.luma[e.at].nv.Get(), e.luma[e.at].work.Get());
    lap(st.cpuLuma);
    const float shiftX = static_cast<float>(f.jitterBefore[0] - f.jitterNow[0]);
    const float shiftY = static_cast<float>(f.jitterBefore[1] - f.jitterNow[1]);
    bool done = false;
    if (e.haveBefore) {
        if (e.hints) {  // the reprojection as NVOFA's hints
            Constants hc{};
            hc.v[0][0] = static_cast<float>(8 * e.n);
            hc.v[0][1] = 1.0f / static_cast<float>(e.n);
            hc.v[0][2] = static_cast<float>(f.w);
            hc.v[0][3] = static_cast<float>(f.h);
            hc.v[1][0] = shiftX;
            hc.v[1][1] = shiftY;
            context->OMSetRenderTargets(1, e.hintRtv.GetAddressOf(), nullptr);
            context->PSSetShaderResources(0, 1, &f.vectors);
            draw(context, e.hintUint ? st.hintU.Get() : st.hintS.Get(), e.hw, e.hh, hc);
            unbind(context);
            if (e.hint.copied)
                context->CopyResource(e.hint.nv.Get(), e.hint.work.Get());
            lap(st.cpuHints);
        }
        NV_OF_EXECUTE_INPUT_PARAMS in{};
        in.inputFrame = e.luma[e.at].handle;          // this frame
        in.referenceFrame = e.luma[1 - e.at].handle;  // the last: the flow is where each block was
        in.externalHints = e.hints ? e.hint.handle : nullptr;
        in.disableTemporalHints = e.temporalStale ? NV_OF_TRUE : NV_OF_FALSE;
        e.temporalStale = false;
        NV_OF_EXECUTE_OUTPUT_PARAMS out{};
        out.outputBuffer = e.out.handle;
        out.outputCostBuffer = e.cost ? e.costBuf.handle : nullptr;
        NV_OF_STATUS s;
        if (cfg.diag) {  // Config::diag: what the call's CPU time is (timed apart from the split's clock)
            const HANDLE thread = GetCurrentThread();
            if (st.diagMs0 <= 0) {  // the TSC rate's first block starts here
                st.diagTsc0 = __rdtsc();
                st.diagMs0 = now_ms();
            }
            ULONG64 c0 = 0, c1 = 0, c2 = 0;
            if (!st.diagEvent) {
                D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
                st.device->CreateQuery(&qd, &st.diagEvent);
            }
            if (st.diagEvent)
                context->End(st.diagEvent.Get());
            const double w0 = now_ms();
            QueryThreadCycleTime(thread, &c0);
            if (st.diagFlush)
                context->Flush();
            const double w1 = now_ms();
            QueryThreadCycleTime(thread, &c1);
            BOOL eventDone = FALSE;
            const bool before = st.diagEvent && context->GetData(st.diagEvent.Get(), &eventDone, sizeof(eventDone),
                                                                 D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
            const double w2 = now_ms();
            s = st.api.nvOFExecute(e.of, &in, &out);
            const double w3 = now_ms();
            QueryThreadCycleTime(thread, &c2);
            const bool after = st.diagEvent && context->GetData(st.diagEvent.Get(), &eventDone, sizeof(eventDone),
                                                                D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
            st.diag.flushMs += w1 - w0;
            st.diag.flushCycles += c1 - c0;
            st.diag.execMs += w3 - w2;
            st.diag.execCycles += c2 - c1;  // the event's first look (a few microseconds) included
            ++st.diag.calls;
            st.diag.doneBefore += before ? 1 : 0;
            st.diag.doneAfter += after ? 1 : 0;
            t = now_ms();  // the split's clock: the call alone, as without the diagnostic
            st.cpuExecute += w3 - w2;
        } else {
            s = st.api.nvOFExecute(e.of, &in, &out);
            lap(st.cpuExecute);
        }
        if (s != NV_OF_SUCCESS) {
            if (st.failures < 5)
                say_failure(e.of, "NvOFExecute", s);
            ++st.failures;
        } else {
            if (e.out.copied)
                context->CopyResource(e.out.work.Get(), e.out.nv.Get());
            if (e.cost && e.costBuf.copied)
                context->CopyResource(e.costBuf.work.Get(), e.costBuf.nv.Get());
            Constants dc{};
            dc.v[0][0] = static_cast<float>(e.n);
            dc.v[0][1] = static_cast<float>((std::max)(2.0, 2 * cfg.thresholdPx));
            dc.v[0][2] = e.cost ? 1.0f : 0.0f;
            dc.v[1][0] = shiftX;
            dc.v[1][1] = shiftY;
            dc.v[1][2] = static_cast<float>(e.gw);
            dc.v[1][3] = static_cast<float>(e.gh);
            context->OMSetRenderTargets(1, e.mvRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* inputs[2] = {e.outSrv.Get(), e.cost ? e.costSrv.Get() : nullptr};
            context->PSSetShaderResources(0, 2, inputs);
            draw(context, e.outUint ? st.decodeU.Get() : st.decodeS.Get(), e.gw, e.gh, dc);
            unbind(context);
            lap(st.cpuDecode);
            done = true;
            ++st.flows;
        }
    } else {
        ++st.firstFrames;
    }
    if (timing)
        timer_stop(context, e.timer);
    e.haveBefore = true;
    e.ready = done;
    st.cpuMs += now_ms() - t0;
    return done;
}

bool merge(ID3D11DeviceContext* context, const Merge& m) {
    if (!wanted() || !context || m.eye < 0 || m.eye > 1 || m.index < 0 || m.index >= 6 || !m.vectors || !m.vectorsSrv ||
        !m.depth || !m.w || !m.h || std::fabs(m.remap[0]) < 1e-9 || std::fabs(m.remap[2]) < 1e-9)
        return false;
    Eye& e = st.eyes[m.eye];
    if (!e.ready || !e.mvSrv || !st.shadersReady)
        return false;
    const double t0 = now_ms();
    D3D11_TEXTURE2D_DESC vd;
    m.vectors->GetDesc(&vd);
    Scratch& sc = st.scratch[m.index];
    if (sc.w != vd.Width || sc.h != vd.Height || sc.format != vd.Format || !sc.rtv) {
        sc = Scratch{};
        if (!make_texture2d(st.device.Get(), sc.texture, vd.Width, vd.Height, vd.Format, D3D11_BIND_RENDER_TARGET) ||
            FAILED(st.device->CreateRenderTargetView(sc.texture.Get(), nullptr, &sc.rtv))) {
            sc = Scratch{};
            if (st.failures < 5)
                say("view %d's merge target (%ux%u, format %d) couldn't be made", m.index, vd.Width, vd.Height,
                    static_cast<int>(vd.Format));
            ++st.failures;
            return false;
        }
        sc.w = vd.Width, sc.h = vd.Height, sc.format = vd.Format;
    }
    const unsigned viewW = m.viewWidth ? m.viewWidth : m.w;
    const unsigned viewH = m.viewHeight ? m.viewHeight : m.h;
    Constants c{};
    c.v[0][0] = static_cast<float>(viewW);
    c.v[0][1] = static_cast<float>(m.viewHeight ? m.bandTop : 0);
    c.v[0][2] = static_cast<float>(m.viewHeight);
    c.v[0][3] = static_cast<float>(m.h);
    for (int i = 0; i < 4; ++i)
        c.v[1][i] = static_cast<float>(m.remap[i]);
    c.v[2][0] = static_cast<float>(e.w);
    c.v[2][1] = static_cast<float>(e.h);
    c.v[2][2] = static_cast<float>(e.grid * e.n);
    c.v[3][0] = static_cast<float>(e.gw);
    c.v[3][1] = static_cast<float>(e.gh);
    // The view's pixels per eye pixel: its clip scale over the eye's, times its pixels per clip unit over the eye's.
    c.v[3][2] = static_cast<float>(m.remap[0] * viewW / e.w);
    c.v[3][3] = static_cast<float>(m.remap[2] * viewH / e.h);
    c.v[4][0] = static_cast<float>(cfg.mode);
    c.v[4][1] = static_cast<float>(cfg.nearM);
    c.v[4][2] = static_cast<float>(cfg.thresholdPx);
    c.v[4][3] = cfg.maxCost >= 255 ? 2.0f : static_cast<float>(cfg.maxCost / 255.0);
    c.v[5][0] = static_cast<float>(m.depthTerms[0]);
    c.v[5][1] = static_cast<float>(m.depthTerms[1]);
    c.v[5][2] = static_cast<float>(cfg.farM);
    c.v[5][3] = m.viewHeight ? m.bandMove : 0.0f;
    std::memcpy(c.v[6], m.reprojection, sizeof(m.reprojection));
    c.v[10][0] = static_cast<float>(m.beforeShift[0]);
    c.v[10][1] = static_cast<float>(m.beforeShift[1]);
    c.v[10][2] = m.depthBefore ? 1.0f : 0.0f;
    const bool timing = timer_start(context, sc.timer, st.mergeGpuMs, st.mergeGpuSamples);
    context->OMSetRenderTargets(1, sc.rtv.GetAddressOf(), nullptr);
    ID3D11ShaderResourceView* inputs[4] = {m.vectorsSrv, m.depth, e.mvSrv.Get(), m.depthBefore};
    context->PSSetShaderResources(0, 4, inputs);
    draw(context, st.mergePs.Get(), m.w, m.h, c);
    unbind(context);
    context->CopyResource(m.vectors, sc.texture.Get());
    if (timing)
        timer_stop(context, sc.timer);
    ++st.merges;
    const double spent = now_ms() - t0;
    st.cpuMs += spent;
    st.cpuMerge += spent;
    if (!st.firstSaid) {
        st.firstSaid = true;
        say("first vectors merged with the flow (%s; view %d, %ux%u)",
            cfg.mode == 2 ? "the flow alone" : m.depthBefore ? "hybrid, only where the depth says something moved"
                                                               : "hybrid, without the depth's test this frame",
            m.index, m.w, m.h);
    }
    return true;
}

void frame_end(unsigned long long frame) {
    if (!wanted() || frame < st.nextLog)
        return;
    st.nextLog = frame + 900;
    if (!st.flows && !st.merges && !st.failures)
        return;
    const double flowGpu = st.gpuSamples ? st.gpuMs / st.gpuSamples : 0.0;
    const double mergeGpu = st.mergeGpuSamples ? st.mergeGpuMs / st.mergeGpuSamples : 0.0;
    const double rest = (std::max)(0.0, st.cpuMs - st.cpuLuma - st.cpuHints - st.cpuExecute - st.cpuDecode - st.cpuMerge);
    say("over 900 frames: %llu eye flows, %llu views merged, %llu failures; CPU %.3f ms a frame (ours: draws and "
        "NVOFA's submission; copy+luma %.3f, hints %.3f, NvOFExecute %.3f, decode %.3f, merge %.3f, rest %.3f), GPU "
        "%.3f ms an eye flow (luma to decode, NVOFA's wait included; %llu measured), %.3f ms a view's merge (its pass "
        "and copy back; %llu measured): about %.3f ms a frame with both",
        st.flows, st.merges, st.failures, st.cpuMs / 900.0, st.cpuLuma / 900.0, st.cpuHints / 900.0,
        st.cpuExecute / 900.0, st.cpuDecode / 900.0, st.cpuMerge / 900.0, rest / 900.0, flowGpu, st.gpuSamples,
        mergeGpu, st.mergeGpuSamples, (flowGpu * st.flows + mergeGpu * st.merges) / 900.0);
    st.flows = st.merges = st.failures = st.firstFrames = st.gpuSamples = st.mergeGpuSamples = 0;
    st.cpuMs = st.gpuMs = st.mergeGpuMs = 0;
    st.cpuLuma = st.cpuHints = st.cpuExecute = st.cpuDecode = st.cpuMerge = 0;
    if (cfg.diag) {  // this block's diagnostic (Config::diag), then the next block the other ordering
        const unsigned long long tsc = __rdtsc();
        const double ms = now_ms();
        const double perMs = st.diagMs0 > 0 && ms > st.diagMs0 ? static_cast<double>(tsc - st.diagTsc0) / (ms - st.diagMs0)
                                                                 : 0.0;
        const auto& g = st.diag;
        if (g.calls && perMs > 0) {
            const double n = static_cast<double>(g.calls);
            const auto busy = [perMs](unsigned long long cycles, double wall) {
                return wall > 0 ? 100.0 * static_cast<double>(cycles) / perMs / wall : 0.0;
            };
            say("diag, %s: %llu NvOFExecute calls; Flush %.3f ms a call (thread busy %.0f%%), NvOFExecute %.3f ms a call "
                "(thread busy %.0f%%: near 100 working or spinning, near 0 asleep or waiting); our work before the call "
                "done on the GPU: %.0f%% of calls before it, %.0f%% right after it (the TSC at %.0f cycles a ms)",
                st.diagFlush ? "a Flush first" : "no Flush", g.calls, g.flushMs / n, busy(g.flushCycles, g.flushMs),
                g.execMs / n, busy(g.execCycles, g.execMs), 100.0 * g.doneBefore / n, 100.0 * g.doneAfter / n, perMs);
        }
        st.diag = {};
        st.diagFlush = !st.diagFlush;
        st.diagTsc0 = tsc;
        st.diagMs0 = ms;
    }
}

void release_views() {
    for (Eye& e : st.eyes)
        release_eye(e);
    for (Scratch& sc : st.scratch)
        sc = Scratch{};
}

void shutdown() {
    release_views();
    st.vs.Reset();
    st.lumaR.Reset();
    st.lumaRgba.Reset();
    st.hintS.Reset();
    st.hintU.Reset();
    st.decodeS.Reset();
    st.decodeU.Reset();
    st.mergePs.Reset();
    st.constants.Reset();
    st.linearClamp.Reset();
    st.diagEvent.Reset();
    st.shadersReady = false;
    st.context.Reset();
    st.device.Reset();
    st.firstSaid = false;
    // The DLL stays loaded (the driver's; its function list is still good for the next session).
}

#endif  // SIM_QVFR_NVOF

}  // namespace simqvfr::flow
