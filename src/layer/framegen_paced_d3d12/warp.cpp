// The D3D12 paced frame generator's warp: see warp.h. Pass for pass the D3D11 warp's draw (layer/framegen_paced/warp.cpp)
// with the optical flow left for stage 3: the same shaders, constants, maps and their formats.
//
// Ported from AMS2 QVFR (src/proxy/framegen_warp.cpp), itself from this repository's push_map and warp_draw
// (layer/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "layer/framegen_paced_d3d12/warp.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <utility>
#include <vector>

#include "layer/framegen_paced/flow.h"
#include "engine/multiview/framegen_live.h"
#include "layer/framegen_paced/warp_shader.h"
#include "layer/framegen_paced_d3d12/flow.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced_d3d12::warp12 {

namespace {

using Microsoft::WRL::ComPtr;
namespace w11 = framegen_paced::warp;

std::atomic<bool> beforeByPushForTests{false};   // (the tests' planted defect: set_before_by_push_for_tests)
std::atomic<bool> beforeHeadOffForTests{false};  // (... set_before_head_term_off_for_tests)
std::atomic<bool> darkOn{false}, darkEncodeOffForTests{false};
std::atomic<float> darkFloorForTests{-1}, darkLeastForTests{-1};
// The colour check's floor under its ratio and the least change it counts, off and on (framegen_paced_d3d12_dark), on a
// 0-1 perceptual luma scale when on (sRGB's curve: a gamma UNORM view as it is): off the D3D11 warp's.
constexpr float kDarkFloorOff = 0.02f, kDarkLeastOff = 0, kDarkFloorOn = 0.005f, kDarkLeastOn = 0.012f;
// A view whose values the shader reads as linear light: sRGB-encoded or floating-point.
bool linear_view(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
            return true;
        default:
            return false;
    }
}
// t0-t14, u0-u1 (warp_shader.h); t15-t17 the D3D12 block's: the reactive masks, the frame before's eye
constexpr UINT kSrvs = 19, kUavs = 2, kTable = kSrvs + kUavs;  // (t18: the outer view's vectors, raw)
constexpr UINT kTables = 512;                                  // ~36 frames of two eyes with a focus view each
constexpr UINT kConstantUnit = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT kConstantUnits = 1024;  // 256 KB
constexpr UINT kRtvs = 2;
constexpr uint64_t kPending = UINT64_MAX;  // recorded, not sent yet
constexpr int kFailLogs = 4;

// The entries of warp_shader.h; turned, want, choose and flow wait for stage 3.
enum Entry { kFull, kPush, kReduce, kTone, kTurned, kWant, kChoose, kWarp, kLand, kFlow, kKeep, kEntries };
struct Bytecode {
    ComPtr<ID3DBlob> blobs[kEntries];
    bool made = false;
    D3D12_SHADER_BYTECODE of(Entry e) const { return {blobs[e]->GetBufferPointer(), blobs[e]->GetBufferSize()}; }
};
Bytecode compile_all() {
    constexpr struct {
        const char *entry, *profile;
    } kNames[kEntries] = {{"full_vs", "vs_5_0"},   {"push_ps", "ps_5_0"},   {"reduce_ps", "ps_5_0"},
                          {"tone_ps", "ps_5_0"},   {"turned_ps", "ps_5_0"}, {"want_ps", "ps_5_0"},
                          {"choose_ps", "ps_5_0"}, {"warp_ps", "ps_5_0"},   {"land_cs", "cs_5_0"},
                          {"flow_cs", "cs_5_0"},   {"keep_ps", "ps_5_0"}};
    Bytecode code;
    const auto from = std::chrono::steady_clock::now();
    // (the D3D12 engine's own block of the shared shader; the D3D11 warp compiles it without, as before)
    const D3D_SHADER_MACRO defines[] = {{"SQVFR_PACED_D3D12", "1"}, {nullptr, nullptr}};
    for (int e = 0; e < kEntries; ++e) {
        ComPtr<ID3DBlob> errors;
        if (FAILED(D3DCompile(w11::kShader, sizeof(w11::kShader) - 1, "framegen-paced", defines, nullptr,
                              kNames[e].entry, kNames[e].profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code.blobs[e],
                              &errors))) {
            logf("framegen paced d3d12: the warp's shader %s didn't compile: %s", kNames[e].entry,
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
            return code;
        }
    }
    code.made = true;
    logf("framegen paced d3d12: the warp's shaders compiled in %.0f ms (the D3D11 warp's, with its D3D12 block)",
         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
    return code;
}
const Bytecode& bytecode() {
    static const Bytecode code = compile_all();
    return code;
}

// Slots of a heap or buffer handed out in order, each run free again once our fence passed the value it was sent with.
class Ring {
  public:
    void reset(UINT size) {
        size_ = size;
        head_ = used_ = 0;
        runs_.clear();
    }
    // The first of `n` slots in a row; -1: not that many free.
    int64_t take(UINT n, uint64_t done) {
        while (!runs_.empty() && runs_.front().value <= done) {
            used_ -= runs_.front().n;
            runs_.pop_front();
        }
        UINT at = head_;
        const UINT tail = at + n > size_ ? size_ - at : 0;  // the end of the ring left unused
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

struct Map {  // a texture of ours
    ComPtr<ID3D12Resource> tex;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT w = 0, h = 0;
    uint64_t bytes = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    int64_t time = 0;  // tone: its frame
};

// An SRV slot of a pass: a texture of ours or the caller's, read at mip 0; null: the slot's null descriptor.
struct Read {
    ID3D12Resource* res = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT slice = 0;  // t0 only (a Texture2DArray)
};

// The null descriptors' formats by slot, as the shader declares them (t6, t7 uint, t10 int2).
constexpr DXGI_FORMAT kNullSrv[kSrvs] = {
    DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT,   DXGI_FORMAT_R32_FLOAT,   DXGI_FORMAT_R16G16_FLOAT,
    DXGI_FORMAT_R32_FLOAT,      DXGI_FORMAT_R8_UNORM,       DXGI_FORMAT_R32_UINT,    DXGI_FORMAT_R32_UINT,
    DXGI_FORMAT_R8_UNORM,       DXGI_FORMAT_R8_UNORM,       DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_FLOAT,
    DXGI_FORMAT_R8_UNORM,       DXGI_FORMAT_R32_FLOAT,      DXGI_FORMAT_R32_FLOAT,   DXGI_FORMAT_R8_UNORM,
    DXGI_FORMAT_R8_UNORM,       DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT};
constexpr DXGI_FORMAT kNullUav[kUavs] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R16G16_FLOAT};

// The typeless family of a format, to tell whether a view of `view` fits a texture of `texture`.
DXGI_FORMAT family_of(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8X8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return DXGI_FORMAT_R32G32B32A32_TYPELESS;
        default:
            return f;
    }
}
bool castable(DXGI_FORMAT texture, DXGI_FORMAT view) {
    return texture == view || (family_of(texture) == texture && family_of(view) == texture);
}
// The format a shader reads a texture of the caller's in (its vectors, its depth); UNKNOWN: none.
DXGI_FORMAT read_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_UNORM:
            return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R16_FLOAT:
            return DXGI_FORMAT_R16_FLOAT;
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
            return DXGI_FORMAT_R8_UNORM;  // (a reactive mask's)
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
            return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
            return DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

w11::Geometry geometry_of(const EyeSource& s, const ViewSource& v) {
    w11::Geometry g;
    std::memcpy(g.outTan, s.tan, sizeof(g.outTan));
    std::memcpy(g.viewTan, v.tan, sizeof(g.viewTan));
    g.outW = (float)s.w;
    g.outH = (float)s.h;
    g.viewW = (float)v.w;
    g.viewH = (float)v.h;
    return g;
}
void rows(const float (&m)[9], float (&to)[3][4]) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) to[r][c] = m[r * 3 + c];
}
bool valid_tan(const float (&t)[4]) {
    return t[1] > t[0] && t[2] > t[3];
}
bool usable(const ViewSource& v) {
    return v.motion && v.depth && v.w && v.h && valid_tan(v.tan) && valid_tan(v.prevTan);
}
UINT half_of(uint32_t v) {
    return (v + 1) / 2;
}
D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

}  // namespace

DXGI_FORMAT read_format_of(DXGI_FORMAT f) {
    return read_format(f);
}

WarpCb warp_constants(const EyeSource& s, const ViewSource* focus, bool before, bool flow, float fraction,
                      const Head& head, bool sharp, uint32_t colourW, uint32_t colourH) {
    const w11::Thresholds t = w11::thresholds_of(w11::kSuppression);
    WarpCb k{};
    std::memcpy(k.outTan, s.tan, sizeof(k.outTan));
    std::memcpy(k.outerTan, s.outer.tan, sizeof(k.outerTan));
    k.size[0] = (float)s.w;
    k.size[1] = (float)s.h;
    k.size[2] = (float)s.outer.w;
    k.size[3] = (float)s.outer.h;
    k.jit[0] = s.outer.jitter[0];
    k.jit[1] = s.outer.jitter[1];
    if (focus) {
        std::memcpy(k.focusTan, focus->tan, sizeof(k.focusTan));
        k.focus[0] = 1;
        k.focus[1] = s.feather;
        k.focus[2] = (float)focus->w;
        k.focus[3] = (float)focus->h;
        k.jit[2] = focus->jitter[0];
        k.jit[3] = focus->jitter[1];
        rows(focus->turn, k.focusTurn);
    }
    k.thr[0] = t.residualPx;
    k.thr[1] = t.motionPx;
    k.thr[2] = t.depthRatio;
    k.thr[3] = t.on ? 1.0f : 0.0f;
    k.pushInfo[0] = fraction;
    k.pushInfo[1] = (float)s.w * w11::kMotionLimit;
    k.pushInfo[2] = s.outer.depthTerms[0];
    k.pushInfo[3] = s.outer.depthTerms[1];
    k.hist[0] = before && !flow ? 1.0f : 0.0f;
    k.hist[1] = (float)half_of(s.w);
    k.hist[2] = (float)half_of(s.h);
    k.hist[3] = w11::kColourMismatch;
    rows(head.turn, k.hrot);
    for (int r = 0; r < 3; ++r) k.hrot[r][3] = head.move[r];  // (read by the frame-before read only)
    std::memcpy(k.drift, s.drift, sizeof(s.drift));
    k.drift[3] = s.drift[0] || s.drift[1] || s.drift[2] ? 1.0f : 0.0f;
    k.look[0] = sharp ? 1.0f : 0.0f;
    k.area[0] = (float)s.x;
    k.area[1] = (float)s.y;
    k.area[2] = colourW ? 1.0f / (float)colourW : 0.0f;
    k.area[3] = colourH ? 1.0f / (float)colourH : 0.0f;
    k.thin[0] = (float)thin_parts();
    const bool dark = darkOn.load(std::memory_order_relaxed);
    const float floorT = darkFloorForTests.load(std::memory_order_relaxed),
                leastT = darkLeastForTests.load(std::memory_order_relaxed);
    k.thin[1] = floorT >= 0 ? floorT : dark ? kDarkFloorOn : kDarkFloorOff;
    k.thin[2] = leastT >= 0 ? leastT : dark ? kDarkLeastOn : kDarkLeastOff;
    // The reactive mask where the view has one, a format the warp reads, and bits that hold anything.
    const int bits = s.outer.reactiveBits;
    const auto readable = [](ID3D12Resource* r) {
        return r && read_format(r->GetDesc().Format) != DXGI_FORMAT_UNKNOWN;
    };
    if (reactive_on() && bits != 0 && readable(s.outer.reactive)) {
        k.react[0] = 1;
        k.react[1] = focus && readable(focus->reactive) ? 1.0f : 0.0f;
        k.react[2] = s.reactiveThreshold;
        k.react[3] = (float)bits;
    }
    if (s.beforeImage && s.beforeW && s.beforeH) {
        k.beforeArea[2] = 1.0f / (float)s.beforeW;
        k.beforeArea[3] = 1.0f / (float)s.beforeH;
    }
    k.vecUnit[0] = s.outer.unit[0];
    k.vecUnit[1] = s.outer.unit[1];
    k.vecUnit[2] = beforeByPushForTests.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
    k.vecUnit[3] = !s.outer.headInVectors && !beforeHeadOffForTests.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
    return k;
}

namespace {
std::atomic<bool> thinOn{true};
}
void set_thin(bool on) {
    if (thinOn.exchange(on) != on)
        logf("framegen paced d3d12: the warp's thin surfaces fix %s (framegen_paced_d3d12_thin=%d)",
             on ? "on: no remains where a thin surface stood, its soft edge not left behind"
                : "off: the D3D11 warp's picture (for comparison)",
             on ? 1 : 0);
}
bool thin_on() {
    return thinOn.load(std::memory_order_relaxed);
}
namespace {
std::atomic<int> thinPartsForTests{-1};
std::atomic<bool> reactiveOn{true}, fromBeforeOn{true};
}  // namespace
void set_before_by_push_for_tests(bool on) {
    beforeByPushForTests.store(on);
}
void set_before_head_term_off_for_tests(bool on) {
    beforeHeadOffForTests.store(on);
}
void set_reactive(bool on) {
    if (reactiveOn.exchange(on) != on)
        logf("framegen paced d3d12: the warp's reactive mask %s (framegen_paced_d3d12_reactive=%d)",
             on ? "on: the mod's mask holds frame N's own pixels (its flags or its value, as the core engine's warp)"
                : "off: every pixel moved on",
             on ? 1 : 0);
}
bool reactive_on() {
    return reactiveOn.load(std::memory_order_relaxed);
}
void set_from_before(bool on) {
    if (fromBeforeOn.exchange(on) != on)
        logf("framegen paced d3d12: Picture Perfect's uncovered pixels %s (framegen_paced_d3d12_from_before=%d)",
             on ? "from the frame before (each eye kept a frame)" : "from frame N alone, as before", on ? 1 : 0);
}
bool from_before_on() {
    return fromBeforeOn.load(std::memory_order_relaxed);
}
void set_dark(bool on) {
    if (darkOn.exchange(on) != on)
        logf("framegen paced d3d12: the colour check in the dark %s (framegen_paced_d3d12_dark=%d)",
             on ? "on: on a perceptual scale whatever the eye's format, floor 0.005, a change counted from 0.012 (0-1 "
                  "luma): a dark shadow that keeps pace with its car held as frame N drew it"
                : "off: the D3D11 warp's check (floor 0.02 on the view's own values)",
             on ? 1 : 0);
}
bool dark_on() {
    return darkOn.load(std::memory_order_relaxed);
}
void set_dark_for_tests(float floor, float least) {
    darkFloorForTests.store(floor);
    darkLeastForTests.store(least);
}
void set_dark_encode_off_for_tests(bool off) {
    darkEncodeOffForTests.store(off);
}
int thin_parts() {
    const int t = thinPartsForTests.load(std::memory_order_relaxed);
    return t >= 0 ? t : thin_on() ? 2 : 0;
}
void set_thin_parts_for_tests(int parts) {
    thinPartsForTests.store(parts);
}

PushCb push_constants(const EyeSource& s, const ViewSource& v, const Head& head, bool drift) {
    PushCb k{};
    const Vec2 scale = w11::vector_scale(geometry_of(s, v));
    k.scale[0] = scale.x;
    k.scale[1] = scale.y;
    k.scale[2] = v.jitter[0];
    k.scale[3] = v.jitter[1];
    std::memcpy(k.viewTan, v.tan, sizeof(k.viewTan));
    std::memcpy(k.prevTan, v.prevTan, sizeof(k.prevTan));
    k.viewSize[0] = (float)v.w;
    k.viewSize[1] = (float)v.h;
    k.viewSize[2] = v.headInVectors ? 1.0f : 0.0f;
    k.viewSize[3] = drift ? 1.0f : 0.0f;
    k.unit[0] = v.unit[0];
    k.unit[1] = v.unit[1];
    rows(v.turn, k.turn);
    rows(head.turn, k.hm);
    for (int r = 0; r < 3; ++r) k.hm[r][3] = head.move[r];
    return k;
}

PushCb reduce_constants(const ViewSource& v, uint32_t w, uint32_t h) {
    PushCb k{};
    k.viewSize[0] = (float)w;
    k.viewSize[1] = (float)h;
    k.unit[0] = v.unit[0];
    k.unit[1] = v.unit[1];
    return k;
}

bool reduced_size(const EyeSource& s, const ViewSource& v, uint32_t keepW, uint32_t keepH, uint32_t& w, uint32_t& h) {
    const double px = (double)s.w * (v.tan[1] - v.tan[0]) / (s.tan[1] - s.tan[0]);
    const double py = (double)s.h * (v.tan[2] - v.tan[3]) / (s.tan[2] - s.tan[3]);
    if (v.w <= px * 1.1 && v.h <= py * 1.1) return false;
    w = (uint32_t)std::clamp(std::ceil(px), 1.0, (double)v.w);
    h = (uint32_t)std::clamp(std::ceil(py), 1.0, (double)v.h);
    if (keepW && std::abs((int)keepW - (int)w) <= 2 && std::abs((int)keepH - (int)h) <= 2) w = keepW, h = keepH;
    return true;
}

// ---------------------------------------------------------------- the object

struct Warp::Impl {
    ComPtr<ID3D12Device> dev;
    bool failed = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> push, reduce, tone, land, want, choose;
    struct WarpPso {
        DXGI_FORMAT format;
        ComPtr<ID3D12PipelineState> pso;
    };
    std::vector<WarpPso> warps;                         // warp_ps by the target's format
    ComPtr<ID3D12DescriptorHeap> tables, rtvs, clears;  // shader-visible; the render targets'; the clears' CPU side
    UINT step = 0, rtvStep = 0;
    Ring tableRing, constantRing;
    ComPtr<ID3D12Resource> upload;  // the constants
    uint8_t* mapped = nullptr;
    // Kept between frames, per eye: frame N's tone and the one's before. Per view (outer, focus) within a draw.
    Map toneMap[2][2], pushMap[2], landMap[2], reducedMotion, reducedDepth;
    Map toldMap[2], depthMap[2], wantMap[2];  // with the flow, per view: the game's push, the chosen depth, want_ps's
    struct Retired {
        ComPtr<ID3D12Resource> tex;
        uint64_t value;
    };
    std::deque<Retired> retired;
    // Maps of a new size made on the warp maker's thread (set_sizes_by_worker): a pair a slot (the outer view's push
    // and land maps, the focus view's, the reduced focus inputs).
    // Slots: 0-1 the views' push and land maps, 2 the reduced focus inputs, 3-4 the views' flow maps (told, depth,
    // want; made only with the optical flow).
    static constexpr int kSlotMaps = 3;
    struct SizeSlot {
        mv12::SizePlan plan;
        mv12::SizeKey making;  // (with formats, uav, made, due, done, ok: under sizesLock)
        int n = 0;             // maps in the slot
        DXGI_FORMAT formats[kSlotMaps] = {};
        bool uav[kSlotMaps] = {};
        Map made[kSlotMaps];
        bool due = false, done = false, ok = false;
        std::vector<ID3D12Resource*> old;  // (identity) the pair let go: read no more once it left `retired`
        bool failSaid = false;
        uint64_t retryAtMs = 0, retryMs = 5000;  // a pair that couldn't be made: asked again then (doubling)
    } slots[7];                                  // 0-1 push and land, 2 reduced, 3-4 flow, 5-6 the eyes' kept frames
    mutable std::mutex sizesLock;
    bool byWorker = false;
    ComPtr<ID3D12Fence> fence;
    bool sharp = true;
    Faults faults;
    Stats counts;
    int failLogs = 0;

    // A draw's recording.
    ID3D12GraphicsCommandList* list = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS warpVa = 0, pushVa = 0;
    std::vector<D3D12_RESOURCE_BARRIER> barriers, back;

    uint64_t done() const { return fence ? fence->GetCompletedValue() : 0; }
    bool fail(const char* why, Failure kind);
    Failure last = Failure::None;
    const char* lastWhy = "";
    bool make_pipeline(const Bytecode& code);
    ComPtr<ID3D12PipelineState> graphics_pso(Entry ps, std::initializer_list<DXGI_FORMAT> targets);
    ID3D12PipelineState* warp_pso(DXGI_FORMAT format);
    ID3D12PipelineState* keep_pso(DXGI_FORMAT format);  // keep_ps by the eye's format
    std::vector<WarpPso> keeps;
    Map keepMap[2][2];  // each eye's frame kept (Picture Perfect, framegen_paced_d3d12_from_before), by its time
    bool keepBefore = false, keepFailSaid = false;
    bool make_map(Map& m, UINT w, UINT h, DXGI_FORMAT format, bool uav);
    // Both maps of slot `slot` at w x h: true when in place; false: being made (or not to be made) on the warp maker's.
    bool sized(int slot, Map& a, Map& b, UINT w, UINT h, DXGI_FORMAT fa, bool ua, DXGI_FORMAT fb, bool ub);
    // The same for `n` maps (at most kSlotMaps) of one size.
    bool sized_n(int slot, Map* const* maps, const DXGI_FORMAT* formats, const bool* uav, int n, UINT w, UINT h);
    void to(Map& m, D3D12_RESOURCE_STATES state);
    void flush();
    bool constants(const void* data, UINT bytes, D3D12_GPU_VIRTUAL_ADDRESS& va);
    bool table(const Read (&in)[kSrvs], ID3D12Resource* uav, D3D12_GPU_DESCRIPTOR_HANDLE& at);
    bool pass(std::initializer_list<const Map*> targets, ID3D12Resource* target, UINT targetSlice,
              DXGI_FORMAT targetFormat, UINT w, UINT h, ID3D12PipelineState* pso, UINT first,
              std::initializer_list<Read> in, UINT x = 0, UINT y = 0);
    bool compute(ID3D12PipelineState* pso, UINT w, UINT h, Map& out, UINT first, std::initializer_list<Read> in);
    bool clear_land(Map& m);
    bool begin(ID3D12GraphicsCommandList* l);  // false: the constant ring is full
    void find_tones(int eye, const EyeSource& s, int& now, int& before) const;
    bool tone_of(int eye, const EyeSource& s, DXGI_FORMAT format, int before, int& now);
};

bool Warp::Impl::fail(const char* why, Failure kind) {
    ++counts.failed;
    last = kind;
    lastWhy = why;
    if (failLogs++ < kFailLogs) logf("framegen paced d3d12: an eye not drawn: %s", why);
    return false;
}

bool Warp::Impl::make_pipeline(const Bytecode& code) {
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
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (SUCCEEDED(hr)) hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&clears));
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvs, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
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
    if (FAILED(hr)) {
        logf("framegen paced d3d12: the warp's root signature, heaps or constants could not be made (0x%08lX)%s%s",
             (unsigned long)hr, errors ? ": " : "", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
    }
    step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    tableRing.reset(kTables * kTable);
    constantRing.reset(kConstantUnits);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = code.of(kLand);
    push = graphics_pso(kPush, {DXGI_FORMAT_R16G16_FLOAT});
    reduce = graphics_pso(kReduce, {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT});
    tone = graphics_pso(kTone, {framegen_paced::flow::kImageFormat});
    want = graphics_pso(kWant, {DXGI_FORMAT_R8_UNORM});
    choose = graphics_pso(kChoose, {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT});
    if (FAILED(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&land))) || !push || !reduce || !tone || !want ||
        !choose) {
        logf("framegen paced d3d12: the warp's pipeline states could not be made");
        return false;
    }
    return true;
}

ComPtr<ID3D12PipelineState> Warp::Impl::graphics_pso(Entry ps, std::initializer_list<DXGI_FORMAT> targets) {
    const Bytecode& code = bytecode();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root.Get();
    d.VS = code.of(kFull);
    d.PS = code.of(ps);
    for (auto& t : d.BlendState.RenderTarget) t.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = (UINT)targets.size();
    std::copy(targets.begin(), targets.end(), d.RTVFormats);
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso;
}

ID3D12PipelineState* Warp::Impl::warp_pso(DXGI_FORMAT format) {
    for (const WarpPso& w : warps)
        if (w.format == format) return w.pso.Get();
    const ComPtr<ID3D12PipelineState> pso = graphics_pso(kWarp, {format});
    if (!pso) return nullptr;
    warps.push_back({format, pso});
    return pso.Get();
}
ID3D12PipelineState* Warp::Impl::keep_pso(DXGI_FORMAT format) {
    for (const WarpPso& w : keeps)
        if (w.format == format) return w.pso.Get();
    const ComPtr<ID3D12PipelineState> pso = graphics_pso(kKeep, {format});
    if (!pso) return nullptr;
    keeps.push_back({format, pso});
    return pso.Get();
}

// A map of ours, w x h, on `dev`: any thread.
static bool create_map(ID3D12Device* dev, Map& m, UINT w, UINT h, DXGI_FORMAT format, bool uav) {
    m = Map{};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_RESOURCE_STATES state =
        uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    if (!dev ||
        FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&m.tex)))) {
        m = Map{};
        return false;
    }
    m.tex->SetName(L"Sim-QVFR paced frame generation: a map of the warp's");
    m.format = format;
    m.w = w;
    m.h = h;
    m.state = state;
    m.bytes = dev->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
    return true;
}

bool Warp::Impl::make_map(Map& m, UINT w, UINT h, DXGI_FORMAT format, bool uav) {
    if (m.tex && m.w == w && m.h == h && m.format == format) return true;
    counts.bytes -= m.bytes;
    if (m.tex) retired.push_back({std::move(m.tex), kPending});  // a list sent before may still use it
    if (!create_map(dev.Get(), m, w, h, format, uav)) return false;
    counts.bytes += m.bytes;
    return true;
}

bool Warp::Impl::sized(int slot, Map& a, Map& b, UINT w, UINT h, DXGI_FORMAT fa, bool ua, DXGI_FORMAT fb, bool ub) {
    Map* const maps[2] = {&a, &b};
    const DXGI_FORMAT formats[2] = {fa, fb};
    const bool uavs[2] = {ua, ub};
    return sized_n(slot, maps, formats, uavs, 2, w, h);
}

bool Warp::Impl::sized_n(int slot, Map* const* maps, const DXGI_FORMAT* formats, const bool* uav, int n, UINT w,
                         UINT h) {
    if (!byWorker) {
        bool ok = true;
        for (int i = 0; i < n && ok; ++i) ok = make_map(*maps[i], w, h, formats[i], uav[i]);
        return ok;
    }
    SizeSlot& sl = slots[slot];
    sl.plan.rule = !faults.sizeRuleOff;
    uint32_t kind = 0;
    for (int i = 0; i < n; ++i) kind = kind * 131 + (uint32_t)formats[i] * 2 + (uav[i] ? 1u : 0u);
    const mv12::SizeKey key{w, h, kind};
    const auto ask_for = [&] {  // (under sizesLock)
        sl.n = n;
        for (int i = 0; i < n; ++i) sl.formats[i] = formats[i], sl.uav[i] = uav[i];
        sl.due = true;
    };
    {
        std::lock_guard lock(sizesLock);
        if (sl.done) {  // a set made: in place, the one before let go behind the lists that may read it
            sl.done = false;
            if (sl.ok) {
                for (int i = 0; i < n; ++i) {
                    Map& m = *maps[i];
                    if (m.tex) {
                        sl.old.push_back(m.tex.Get());
                        counts.bytes -= m.bytes;
                        retired.push_back({std::move(m.tex), kPending});
                    }
                    m = std::move(sl.made[i]);
                    counts.bytes += m.bytes;
                    sl.made[i] = Map{};
                }
                sl.retryMs = 5000;
            } else {
                sl.retryAtMs = GetTickCount64() + sl.retryMs;
                sl.retryMs = std::min<uint64_t>(sl.retryMs * 2, 80000);
            }
            if (sl.plan.made(sl.making, sl.ok)) {
                sl.making = sl.plan.to_make();
                ask_for();
            }
        }
    }
    if (sl.plan.failed() && sl.retryAtMs && GetTickCount64() >= sl.retryAtMs) {  // (a failed size asked again)
        sl.plan.forget_failed();
        sl.failSaid = false;
        sl.retryAtMs = 0;
    }
    if (sl.plan.letting_go()) {
        bool read = false;
        for (const Retired& r : retired)
            for (const ID3D12Resource* o : sl.old) read = read || r.tex.Get() == o;
        if (!read) {
            sl.plan.freed();
            sl.old.clear();
        }
    }
    switch (sl.plan.ask(key)) {
        case mv12::SizePlan::Ask::Use: {
            bool all = true;
            for (int i = 0; i < n; ++i) all = all && maps[i]->tex;
            return all;
        }
        case mv12::SizePlan::Ask::Start: {
            std::lock_guard lock(sizesLock);
            sl.making = sl.plan.to_make();
            ask_for();
            return false;
        }
        case mv12::SizePlan::Ask::Making:
            return false;
        case mv12::SizePlan::Ask::Failed:
            if (!std::exchange(sl.failSaid, true))
                logf(
                    "framegen paced d3d12: the warp's maps of %u x %u couldn't be made (video memory short): its "
                    "frames are shown twice (or without the flow) until another size is asked (never a lower density)",
                    w, h);
            return false;
    }
    return false;
}

void Warp::Impl::to(Map& m, D3D12_RESOURCE_STATES state) {
    if (m.state == state) return;
    barriers.push_back(transition(m.tex.Get(), m.state, state));
    m.state = state;
}
void Warp::Impl::flush() {
    if (barriers.empty()) return;
    list->ResourceBarrier((UINT)barriers.size(), barriers.data());
    barriers.clear();
}

bool Warp::Impl::constants(const void* data, UINT bytes, D3D12_GPU_VIRTUAL_ADDRESS& va) {
    const UINT units = (bytes + kConstantUnit - 1) / kConstantUnit;
    const int64_t at = constantRing.take(units, done());
    if (at < 0) return false;
    std::memcpy(mapped + at * kConstantUnit, data, bytes);
    va = upload->GetGPUVirtualAddress() + (UINT64)at * kConstantUnit;
    return true;
}

bool Warp::Impl::table(const Read (&in)[kSrvs], ID3D12Resource* uav, D3D12_GPU_DESCRIPTOR_HANDLE& at) {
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
        if (i == 0 || i == 17) {  // (the eye's image, the frame before's: Texture2DArray)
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
        dev->CreateUnorderedAccessView(i == 0 ? uav : nullptr, nullptr, &d, cpu);
    }
    return true;
}

bool Warp::Impl::begin(ID3D12GraphicsCommandList* l) {
    list = l;
    if (!warpVa) {  // the first pass binds both cbuffers: a zeroed one until a pass sets its own
        const WarpCb zero{};
        if (!constants(&zero, sizeof(zero), warpVa)) return false;
        pushVa = warpVa;
    }
    ID3D12DescriptorHeap* heaps[1] = {tables.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(root.Get());
    list->SetComputeRootSignature(root.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    return true;
}

// One pass over w x h pixels at `x`, `y`, into our maps or into the caller's `target`; `in` from slot `first` on.
bool Warp::Impl::pass(std::initializer_list<const Map*> targets, ID3D12Resource* target, UINT targetSlice,
                      DXGI_FORMAT targetFormat, UINT w, UINT h, ID3D12PipelineState* pso, UINT first,
                      std::initializer_list<Read> in, UINT x, UINT y) {
    Read reads[kSrvs];
    std::copy(in.begin(), in.end(), reads + first);
    D3D12_GPU_DESCRIPTOR_HANDLE at;
    if (!pso || !table(reads, nullptr, at)) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    UINT n = 0;
    for (const Map* m : targets) {
        D3D12_RENDER_TARGET_VIEW_DESC d{};
        d.Format = m->format;
        d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(m->tex.Get(), &d, {rtv.ptr + (SIZE_T)n++ * rtvStep});
    }
    if (target) {
        D3D12_RENDER_TARGET_VIEW_DESC d{};
        d.Format = targetFormat;
        d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {0, targetSlice, 1, 0};
        dev->CreateRenderTargetView(target, &d, {rtv.ptr + (SIZE_T)n++ * rtvStep});
    }
    flush();
    const D3D12_VIEWPORT vp{(float)x, (float)y, (float)w, (float)h, 0, 1};
    const D3D12_RECT scissor{(LONG)x, (LONG)y, (LONG)(x + w), (LONG)(y + h)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(n, &rtv, TRUE, nullptr);  // (render target descriptors are read here)
    list->SetPipelineState(pso);
    list->SetGraphicsRootConstantBufferView(0, warpVa);
    list->SetGraphicsRootConstantBufferView(1, pushVa);
    list->SetGraphicsRootDescriptorTable(2, at);
    list->SetGraphicsRootDescriptorTable(3, {at.ptr + (UINT64)kSrvs * step});
    list->DrawInstanced(3, 1, 0, 0);
    return true;
}

bool Warp::Impl::compute(ID3D12PipelineState* pso, UINT w, UINT h, Map& out, UINT first,
                         std::initializer_list<Read> in) {
    Read reads[kSrvs];
    std::copy(in.begin(), in.end(), reads + first);
    D3D12_GPU_DESCRIPTOR_HANDLE at;
    if (!table(reads, out.tex.Get(), at)) return false;
    flush();
    list->SetPipelineState(pso);
    list->SetComputeRootConstantBufferView(0, warpVa);
    list->SetComputeRootConstantBufferView(1, pushVa);
    list->SetComputeRootDescriptorTable(2, at);
    list->SetComputeRootDescriptorTable(3, {at.ptr + (UINT64)kSrvs * step});
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    return true;
}

// The landing map back to "nowhere". The clear needs the UAV in a shader-visible heap and in a CPU one.
bool Warp::Impl::clear_land(Map& m) {
    const int64_t first = tableRing.take(1, done());
    if (first < 0) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_UINT;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE gpuSide = tables->GetCPUDescriptorHandleForHeapStart();
    gpuSide.ptr += (SIZE_T)first * step;
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu = clears->GetCPUDescriptorHandleForHeapStart();
    dev->CreateUnorderedAccessView(m.tex.Get(), nullptr, &d, gpuSide);
    dev->CreateUnorderedAccessView(m.tex.Get(), nullptr, &d, cpu);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = tables->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += (UINT64)first * step;
    to(m, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    flush();
    const UINT nowhere[4] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
    list->ClearUnorderedAccessViewUint(gpu, cpu, m.tex.Get(), nowhere, 0, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = m.tex.Get();
    barriers.push_back(b);  // the clear before land_cs's InterlockedMin
    return true;
}

void Warp::Impl::find_tones(int eye, const EyeSource& s, int& now, int& before) const {
    now = before = -1;
    for (int k = 0; k < 2; ++k) {
        const Map& m = toneMap[eye][k];
        if (!m.tex || m.w != half_of(s.w) || m.h != half_of(s.h)) continue;
        if (s.beforeTime > 0 && m.time == s.beforeTime) before = k;
        if (m.time == s.time) now = k;
    }
}

// Frame N's tone at half size, for the next frame's colour check (the D3D11 warp's prepare without the flow).
bool Warp::Impl::tone_of(int eye, const EyeSource& s, DXGI_FORMAT format, int before, int& now) {
    now = before == 0 ? 1 : 0;
    Map& m = toneMap[eye][now];
    m.time = 0;
    const UINT w = half_of(s.w), h = half_of(s.h);
    if (!make_map(m, w, h, framegen_paced::flow::kImageFormat, false)) return false;
    const D3D12_RESOURCE_DESC cd = s.colour->GetDesc();
    const WarpCb k = warp_constants(s, nullptr, before >= 0, false, w11::kFraction, w11::head_of(s.pose, s.before),
                                    sharp, (uint32_t)cd.Width, cd.Height);
    if (!constants(&k, sizeof(k), warpVa)) return false;
    to(m, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!pass({&m}, nullptr, 0, DXGI_FORMAT_UNKNOWN, w, h, tone.Get(), 0, {{s.colour, format, s.slice}})) return false;
    to(m, kShaderRead);
    m.time = s.time;
    return true;
}

// ---------------------------------------------------------------- Warp

Warp::Warp() : impl_(std::make_unique<Impl>()) {}
Warp::~Warp() = default;

bool Warp::ready(ID3D12Device* device) {
    if (!device) return false;
    if (device != impl_->dev.Get()) {
        release();
        impl_->dev = device;
    }
    Impl& p = *impl_;
    if (p.failed) return false;
    if (p.land) return true;
    p.failed = true;
    const Bytecode& code = bytecode();
    if (!code.made || !p.make_pipeline(code)) return false;
    p.failed = false;
    return true;
}

ID3D12PipelineState* Warp::existing_unorm_pso_for_tests() const {
    // Draw counts survive pipeline recreation and cannot identify a specific command list.
    if (impl_->failed || !impl_->counts.drawn || impl_->warps.size() != 1) return nullptr;
    const auto& entry = impl_->warps.front();
    return entry.format == DXGI_FORMAT_R8G8B8A8_UNORM ? entry.pso.Get() : nullptr;
}

void Warp::use_sharp(bool on) {
    impl_->sharp = on;
}
void Warp::keep_before(bool on) {
    Impl& p = *impl_;
    if (p.keepBefore == on) return;
    p.keepBefore = on;
    p.keepFailSaid = false;  // (said again after the next switching on)
    if (on) return;
    for (auto& eye : p.keepMap)  // (let go once the lists sent before are done)
        for (Map& m : eye) {
            p.counts.bytes -= m.bytes;
            if (m.tex) p.retired.push_back({std::move(m.tex), kPending});
            m = Map{};
        }
}
void Warp::set_faults(const Faults& f) {
    impl_->faults = f;
}

bool Warp::prepare(ID3D12GraphicsCommandList* list, int eye, const EyeSource& s, DXGI_FORMAT format) {
    if (!list || eye < 0 || eye > 1 || !s.colour || !s.w || !s.h || !valid_tan(s.tan) || !ready_for(list)) return false;
    Impl& p = *impl_;  // (after ready_for: a new device makes it anew)
    if (!castable(s.colour->GetDesc().Format, format)) return false;
    int now, before;
    p.find_tones(eye, s, now, before);
    // (Picture Perfect: this frame's eye kept too, once, whether or not its tone was made before)
    const bool keep = p.keepBefore && s.time && p.keepMap[eye][0].time != s.time && p.keepMap[eye][1].time != s.time;
    if (now >= 0 && !keep) return true;  // (stage 3: the flow's work for frame N goes here)
    if (!p.begin(list)) return false;
    if (s.colourState != kShaderRead) p.barriers.push_back(transition(s.colour, s.colourState, kShaderRead));
    bool made = now >= 0 || p.tone_of(eye, s, format, before, now);
    if (made && keep && now >= 0 &&
        p.toneMap[eye][now].time == s.time) {  // (the tone was there: its constants not set)
        const D3D12_RESOURCE_DESC cd = s.colour->GetDesc();
        const WarpCb k = warp_constants(s, nullptr, false, false, w11::kFraction, w11::head_of(s.pose, s.before),
                                        p.sharp, (uint32_t)cd.Width, cd.Height);
        made = p.constants(&k, sizeof(k), p.warpVa);
    }
    // Picture Perfect: this frame's eye kept for the next frame's uncovered pixels (in a map not holding the frame
    // before's, which this frame's own draw reads).
    if (made && keep) {
        Map& k = p.keepMap[eye][p.keepMap[eye][0].time == s.beforeTime && s.beforeTime ? 1 : 0];
        ID3D12PipelineState* pso = p.keep_pso(format);
        // (both of the eye's maps on the warp maker's thread like the others: frame N alone until they are there)
        Map* const maps[2] = {&p.keepMap[eye][0], &p.keepMap[eye][1]};
        const DXGI_FORMAT formats[2] = {format, format};
        constexpr bool kNoUav[2] = {false, false};
        k.time = 0;
        const bool madeKeep = pso && p.sized_n(5 + eye, maps, formats, kNoUav, 2, s.w, s.h);
        if (madeKeep) {
            p.to(k, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (p.pass({&k}, nullptr, 0, DXGI_FORMAT_UNKNOWN, s.w, s.h, pso, 0, {{s.colour, format, s.slice}})) {
                p.to(k, kShaderRead);
                k.time = s.time;
            }
        } else if (!(p.byWorker && pso) && !std::exchange(p.keepFailSaid, true)) {  // (frame N alone, as before)
            const bool removed = p.dev && p.dev->GetDeviceRemovedReason() != S_OK;
            logf(
                "framegen paced d3d12: Picture Perfect's frame before not kept (%s, %ux%u an eye): its uncovered "
                "pixels from frame N alone",
                !pso      ? "no pipeline for the eye's format"
                : removed ? "the device was removed"
                          : "no memory for its copy",
                s.w, s.h);
        }
    }
    p.barriers.push_back(transition(s.colour, kShaderRead, s.colourState));
    if (s.colourState == kShaderRead) p.barriers.pop_back();
    p.flush();
    return made;
}

bool Warp::draw(ID3D12GraphicsCommandList* list, int eye, const EyeSource& source, ID3D12Resource* target,
                DXGI_FORMAT format, float fraction, const flow12::FlowInput* fin) {
    if (eye < 0 || eye > 1 || !source.colour || !target || !list || !source.w || !source.h || source.colour == target)
        return impl_->fail("no image", Failure::Passing);
    EyeSource s = source;
    if (impl_->faults.jitterTurned)
        for (ViewSource* v : {&s.outer, &s.focus}) v->jitter[0] = -v->jitter[0], v->jitter[1] = -v->jitter[1];
    if (impl_->faults.focusDropped) s.hasFocus = false;
    if (impl_->faults.focusPrevIsNow) std::memcpy(s.focus.prevTan, s.focus.tan, sizeof(s.focus.prevTan));
    if (!usable(s.outer) || !valid_tan(s.tan)) return impl_->fail("no vectors or field of view", Failure::Passing);
    if (!ready_for(list)) return impl_->fail("no shaders", Failure::Fault);
    Impl& p = *impl_;  // (after ready_for: a new device makes it anew)
    const D3D12_RESOURCE_DESC cd = s.colour->GetDesc(), td = target->GetDesc();
    if (!castable(cd.Format, format) || !castable(td.Format, format) || s.slice >= cd.DepthOrArraySize ||
        s.slice >= td.DepthOrArraySize || s.x + s.w > cd.Width || s.y + s.h > cd.Height || s.x + s.w > td.Width ||
        s.y + s.h > td.Height)
        return p.fail("no view of the eye's image or of the target in its format", Failure::Fault);
    const ViewSource* given[2] = {&s.outer, &s.focus};
    const int count = s.hasFocus && usable(s.focus) ? 2 : 1;
    DXGI_FORMAT motionFormat[2] = {}, depthFormat[2] = {};
    for (int v = 0; v < count; ++v) {
        motionFormat[v] = read_format(given[v]->motion->GetDesc().Format);
        depthFormat[v] = read_format(given[v]->depth->GetDesc().Format);
        if (!motionFormat[v] || !depthFormat[v])
            return p.fail("vectors or depth in a format the warp can't read", Failure::Fault);
    }
    if (!p.begin(list)) return ++p.counts.noDescriptors, p.fail("the constant ring is full", Failure::Passing);
    // The caller's textures read by the shaders, each moved once and back at the end (also when not drawn).
    p.back.clear();
    auto read = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES rest) {
        if (!r || rest == kShaderRead) return;
        for (const D3D12_RESOURCE_BARRIER& b : p.back)
            if (b.Transition.pResource == r) return;
        p.barriers.push_back(transition(r, rest, kShaderRead));
        p.back.push_back(transition(r, kShaderRead, rest));
    };
    read(s.colour, s.colourState);
    for (int v = 0; v < count; ++v) {
        read(given[v]->motion, given[v]->motionState);
        read(given[v]->depth, given[v]->depthState);
        if (reactive_on()) read(given[v]->reactive, given[v]->reactiveState);
    }
    // The frame before's eye kept (Picture Perfect), when it is that frame's: its uncovered pixels and the border's.
    s.beforeImage = nullptr;
    if (fraction < 0 && from_before_on())
        for (const Map& k : p.keepMap[eye])
            if (k.tex && k.time && k.time == s.beforeTime && k.w == s.w && k.h == s.h && k.format == format)
                s.beforeImage = k.tex.Get(), s.beforeW = k.w, s.beforeH = k.h;
    struct Restore {
        Impl& p;
        ~Restore() {
            p.barriers.insert(p.barriers.end(), p.back.begin(), p.back.end());
            p.back.clear();
            p.flush();
        }
    } restore{p};

    int now, before;
    p.find_tones(eye, s, now, before);
    if (now < 0 && !p.tone_of(eye, s, format, before, now))
        return p.fail("no tone of the eye (a texture or ring)", Failure::Passing);

    ViewSource focus = s.focus;
    const ViewSource* views[2] = {&s.outer, &focus};
    uint32_t rw = 0, rh = 0;
    const bool reduce = count == 2 && reduced_size(s, s.focus, p.reducedMotion.w, p.reducedMotion.h, rw, rh);
    const bool reduced = reduce && p.sized(2, p.reducedMotion, p.reducedDepth, rw, rh, DXGI_FORMAT_R16G16_FLOAT, false,
                                           DXGI_FORMAT_R32_FLOAT, false);
    if (reduce && !reduced && p.byWorker)
        return p.fail("the warp's maps of the new size are being made on a thread of its own", Failure::Passing);
    if (reduced) {
        focus.jitter[0] *= (float)p.reducedMotion.w / (float)focus.w;
        focus.jitter[1] *= (float)p.reducedMotion.h / (float)focus.h;
        focus.unit[0] = focus.unit[1] = 1;
        focus.motion = p.reducedMotion.tex.Get();
        focus.depth = p.reducedDepth.tex.Get();
        focus.w = p.reducedMotion.w;
        focus.h = p.reducedMotion.h;
        motionFormat[1] = DXGI_FORMAT_R16G16_FLOAT;
        depthFormat[1] = DXGI_FORMAT_R32_FLOAT;
    }
    bool made = true;
    for (int v = 0; v < count && made; ++v)
        made = p.sized(v, p.pushMap[v], p.landMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R16G16_FLOAT, false,
                       DXGI_FORMAT_R32_UINT, true);
    if (!made)
        return p.fail(p.byWorker ? "the warp's maps of the new size are being made on a thread of its own"
                                 : "no texture for the push",
                      Failure::Passing);
    // The optical flow's map (the D3D11 warp's draw with flow): the game's push into `told`, want_ps and choose_ps make
    // the push and the depth from it. Not without the frame before's tone, as there.
    // Their maps of a new size made on the warp maker like the push maps: meanwhile drawn without the flow.
    bool flow = fin && fin->map && fin->tone && fin->turned && before >= 0;
    for (int v = 0; v < count && flow; ++v) {
        Map* const maps[3] = {&p.toldMap[v], &p.depthMap[v], &p.wantMap[v]};
        constexpr DXGI_FORMAT kFlowFormats[3] = {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8_UNORM};
        constexpr bool kNoUav[3] = {false, false, false};
        flow = p.sized_n(3 + v, maps, kFlowFormats, kNoUav, 3, views[v]->w, views[v]->h);
    }

    const Head head = w11::head_of(s.pose, s.before);
    if (reduced) {
        const PushCb k = reduce_constants(s.focus, p.reducedMotion.w, p.reducedMotion.h);
        p.to(p.reducedMotion, D3D12_RESOURCE_STATE_RENDER_TARGET);
        p.to(p.reducedDepth, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!p.constants(&k, sizeof(k), p.pushVa) ||
            !p.pass({&p.reducedMotion, &p.reducedDepth}, nullptr, 0, DXGI_FORMAT_UNKNOWN, p.reducedMotion.w,
                    p.reducedMotion.h, p.reduce.Get(), 1,
                    {{s.focus.motion, read_format(s.focus.motion->GetDesc().Format)},
                     {s.focus.depth, read_format(s.focus.depth->GetDesc().Format)}}))
            return p.fail("descriptors or constants still in use by the GPU", Failure::Passing);
        p.to(p.reducedMotion, kShaderRead);
        p.to(p.reducedDepth, kShaderRead);
    }
    WarpCb wk = warp_constants(s, count == 2 ? &focus : nullptr, before >= 0, flow, fraction, head, p.sharp,
                               (uint32_t)cd.Width, cd.Height);
    // (framegen_paced_d3d12_dark: the colour check on a perceptual scale; a linear view's values encoded)
    wk.thin[3] =
        dark_on() && linear_view(format) && !darkEncodeOffForTests.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
    if (!p.constants(&wk, sizeof(wk), p.warpVa))
        return ++p.counts.noDescriptors, p.fail("the constant ring is full", Failure::Passing);
    Read depthOf[2] = {{views[0]->depth, depthFormat[0]}, count == 2 ? Read{views[1]->depth, depthFormat[1]} : Read{}};
    for (int v = 0; v < count; ++v) {
        Map &push = p.pushMap[v], &landing = p.landMap[v];
        const PushCb k =
            push_constants(s, *views[v], w11::head_in_view(head, views[v]->turn, views[v]->prevTurn), !flow);
        Map& pushed = flow ? p.toldMap[v] : push;  // with the flow, choose_ps adds the eye's own move
        p.to(pushed, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!p.constants(&k, sizeof(k), p.pushVa) ||
            !p.pass({&pushed}, nullptr, 0, DXGI_FORMAT_UNKNOWN, views[v]->w, views[v]->h, p.push.Get(), 1,
                    {{views[v]->motion, motionFormat[v]}, depthOf[v]}))
            return ++p.counts.noDescriptors, p.fail("descriptors or constants still in use by the GPU", Failure::Passing);
        p.to(pushed, kShaderRead);
        if (flow) {
            Map &told = p.toldMap[v], &want = p.wantMap[v], &depth = p.depthMap[v];
            const Read map{fin->map, DXGI_FORMAT_R16G16_FLOAT};
            p.to(want, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (!p.pass({&want}, nullptr, 0, DXGI_FORMAT_UNKNOWN, views[v]->w, views[v]->h, p.want.Get(), 1,
                        {{told.tex.Get(), told.format}, {}, {}, {}, {}, {}, {},
                         {fin->tone, DXGI_FORMAT_R8_UNORM}, {fin->turned, DXGI_FORMAT_R8_UNORM}, {}, map}))
                return ++p.counts.noDescriptors, p.fail("descriptors still in use by the GPU", Failure::Passing);
            p.to(want, kShaderRead);
            p.to(push, D3D12_RESOURCE_STATE_RENDER_TARGET);
            p.to(depth, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (!p.pass({&push, &depth}, nullptr, 0, DXGI_FORMAT_UNKNOWN, views[v]->w, views[v]->h, p.choose.Get(), 1,
                        {{told.tex.Get(), told.format}, depthOf[v], {}, {}, {}, {}, {}, {}, {}, {}, map,
                         {want.tex.Get(), want.format}}))
                return ++p.counts.noDescriptors, p.fail("descriptors still in use by the GPU", Failure::Passing);
            p.to(push, kShaderRead);
            p.to(depth, kShaderRead);
            depthOf[v] = {depth.tex.Get(), depth.format};
        }
        if (!p.clear_land(landing) ||
            !p.compute(p.land.Get(), views[v]->w, views[v]->h, landing, 1, {{push.tex.Get(), push.format}, depthOf[v]}))
            return ++p.counts.noDescriptors, p.fail("descriptors still in use by the GPU", Failure::Passing);
        if (p.faults.landBarrierLeftOut)
            landing.state = kShaderRead;  // the planted defect: tracked as moved, never moved
        else
            p.to(landing, kShaderRead);
    }
    const Map* tone = before >= 0 ? &p.toneMap[eye][before] : nullptr;
    ID3D12PipelineState* warp = p.warp_pso(format);
    const bool two = count == 2;
    if (!warp) return p.fail("no pipeline for the target's format", Failure::Fault);
    if (!p.pass({}, target, s.slice, format, s.w, s.h, warp, 0,
                {{s.colour, format, s.slice},
                 {p.pushMap[0].tex.Get(), DXGI_FORMAT_R16G16_FLOAT},
                 depthOf[0],
                 two ? Read{p.pushMap[1].tex.Get(), DXGI_FORMAT_R16G16_FLOAT} : Read{},
                 two ? depthOf[1] : Read{},
                 tone ? Read{tone->tex.Get(), tone->format} : Read{},
                 {p.landMap[0].tex.Get(), DXGI_FORMAT_R32_UINT},
                 two ? Read{p.landMap[1].tex.Get(), DXGI_FORMAT_R32_UINT} : Read{},
                 {},
                 {},
                 {},
                 {},
                 {},
                 {s.outer.depth, read_format(s.outer.depth->GetDesc().Format)},
                 two ? Read{s.focus.depth, read_format(s.focus.depth->GetDesc().Format)} : Read{},
                 wk.react[0] > 0 ? Read{s.outer.reactive, read_format(s.outer.reactive->GetDesc().Format)} : Read{},
                 wk.react[1] > 0 ? Read{s.focus.reactive, read_format(s.focus.reactive->GetDesc().Format)} : Read{},
                 s.beforeImage ? Read{s.beforeImage, format, 0} : Read{},
                 s.beforeImage ? Read{s.outer.motion, motionFormat[0]} : Read{}},
                s.x, s.y))
        return ++p.counts.noDescriptors, p.fail("descriptors still in use by the GPU", Failure::Passing);
    p.last = Failure::None;
    p.lastWhy = "";
    ++p.counts.drawn;
    p.counts.withFocus += two;
    p.counts.checked += before >= 0;
    p.counts.focusReduced += reduced;
    p.counts.withFlow += flow;
    return true;
}

void Warp::submitted(ID3D12Fence* fence, uint64_t value) {
    Impl& p = *impl_;
    if (fence) p.fence = fence;
    p.tableRing.submitted(value);
    p.constantRing.submitted(value);
    for (Impl::Retired& r : p.retired)
        if (r.value == kPending) r.value = value;
    const uint64_t done = p.done();
    while (!p.retired.empty() && p.retired.front().value <= done) p.retired.pop_front();
}

Stats Warp::stats() const {
    return impl_->counts;
}

Failure Warp::last_failure() const {
    return impl_->last;
}
const char* Warp::last_reason() const {
    return impl_->lastWhy;
}

bool Warp::map_for_tests(MapKind kind, int index, MapView& out) const {
    const Impl& p = *impl_;
    const Map* m = nullptr;
    if (index < 0 || index > 1) return false;
    switch (kind) {
        case MapKind::Push:
            m = &p.pushMap[index];
            break;
        case MapKind::Land:
            m = &p.landMap[index];
            break;
        case MapKind::Tone: {
            const Map* t = p.toneMap[index];
            m = t[0].time >= t[1].time ? &t[0] : &t[1];
            break;
        }
        case MapKind::ReducedMotion:
            m = &p.reducedMotion;
            break;
        case MapKind::ReducedDepth:
            m = &p.reducedDepth;
            break;
    }
    if (!m || !m->tex) return false;
    out = {m->tex.Get(), m->format, m->w, m->h, m->state};
    return true;
}

bool Warp::ready_for(ID3D12GraphicsCommandList* list) {
    ComPtr<ID3D12Device> device;
    return SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) && ready(device.Get());
}

void Warp::set_sizes_by_worker(bool on) {
    impl_->byWorker = on;
}

bool Warp::sizes_wanted() const {
    std::lock_guard lock(impl_->sizesLock);
    for (const Impl::SizeSlot& sl : impl_->slots)
        if (sl.due && !sl.done) return true;
    return false;
}

void Warp::make_sizes() {
    const std::lock_guard whole(sizesMutex_);  // (first: then this object's state, which release() won't swap meanwhile)
    Impl& p = *impl_;
    for (Impl::SizeSlot& sl : p.slots) {
        mv12::SizeKey key;
        int n = 0;
        DXGI_FORMAT f[Impl::kSlotMaps];
        bool uav[Impl::kSlotMaps];
        {
            std::lock_guard lock(p.sizesLock);
            if (!sl.due || sl.done) continue;
            key = sl.making;
            n = sl.n;
            for (int i = 0; i < n; ++i) f[i] = sl.formats[i], uav[i] = sl.uav[i];
        }
        Map made[Impl::kSlotMaps];
        bool ok = true;
        for (int i = 0; i < n && ok; ++i) ok = create_map(p.dev.Get(), made[i], key.w, key.h, f[i], uav[i]);
        std::lock_guard lock(p.sizesLock);
        for (int i = 0; i < Impl::kSlotMaps; ++i) sl.made[i] = ok ? std::move(made[i]) : Map{};
        sl.ok = ok;
        sl.due = false;
        sl.done = true;
    }
}

int Warp::sizes_alive_for_tests() const {
    int n = 0;
    for (const Impl::SizeSlot& sl : impl_->slots) n = std::max(n, sl.plan.alive());
    return n;
}

void Warp::release() {
    const std::lock_guard whole(sizesMutex_);  // (a make in progress finishes first, a few textures)
    const bool byWorker = impl_->byWorker;
    const bool sharp = impl_->sharp;
    const Faults faults = impl_->faults;
    Stats counts = impl_->counts;
    counts.bytes = 0;
    impl_ = std::make_unique<Impl>();
    impl_->sharp = sharp;
    impl_->faults = faults;
    impl_->counts = counts;
    impl_->byWorker = byWorker;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12::warp12
