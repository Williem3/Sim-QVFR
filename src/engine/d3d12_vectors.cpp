// Native D3D12 geometric motion vectors + hybrid optical flow (engine/d3d12_vectors.h).
#include "engine/d3d12_vectors.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "engine/d3d12_volumes.h"
#include "log.h"
#include "mod_api/mod.hpp"

#if defined(SIM_QVFR_NVOF_D3D12)
#include <nvOpticalFlowCommon.h>
#include <nvOpticalFlowD3D12.h>
#endif

namespace simqvfr::d3d12_vectors {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kViews = 4;
constexpr int kPurposes = 2;
constexpr UINT kMaxDescsPerCall = 32;
constexpr UINT kDescRingSlots = 64;  // enough for multiple eyes/purposes in flight
constexpr UINT kCbStride = 512;      // >= largest CB, 256-byte aligned

std::atomic<int> gBackend{static_cast<int>(FlowBackend::Auto)};

// Double-precision 4x4 row-major matrix helpers (row vectors: clip = [x y z 1] * M).
void mul4x4(const double a[16], const double b[16], double out[16]) {
    double r[16] = {};
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < 4; ++k) {
            const double aik = a[i * 4 + k];
            for (int j = 0; j < 4; ++j)
                r[i * 4 + j] += aik * b[k * 4 + j];
        }
    std::memcpy(out, r, sizeof(r));
}

bool invert4x4(const double m[16], double inv[16]) {
    double a[4][8] = {};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j)
            a[i][j] = m[i * 4 + j];
        a[i][4 + i] = 1.0;
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        double best = std::fabs(a[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            const double v = std::fabs(a[r][col]);
            if (v > best) {
                best = v;
                piv = r;
            }
        }
        if (best < 1e-18 || !std::isfinite(best))
            return false;
        if (piv != col)
            for (int j = 0; j < 8; ++j)
                std::swap(a[col][j], a[piv][j]);
        const double diag = a[col][col];
        for (int j = 0; j < 8; ++j)
            a[col][j] /= diag;
        for (int r = 0; r < 4; ++r) {
            if (r == col)
                continue;
            const double f = a[r][col];
            if (f != 0.0)
                for (int j = 0; j < 8; ++j)
                    a[r][j] -= f * a[col][j];
        }
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            inv[i * 4 + j] = a[i][4 + j];
    return true;
}

bool all_zero(const double* p, int n) {
    for (int i = 0; i < n; ++i)
        if (p[i] != 0.0)
            return false;
    return true;
}

bool all_finite(const double* p, int n) {
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(p[i]))
            return false;
    return true;
}

void identity4x4(double out[16]) {
    std::memset(out, 0, sizeof(double) * 16);
    out[0] = out[5] = out[10] = out[15] = 1.0;
}

DXGI_FORMAT depth_srv_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT colour_srv_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return f;
    }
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

uint64_t approx_tex_bytes(UINT w, UINT h, DXGI_FORMAT fmt) {
    uint64_t bpp = 4;
    switch (fmt) {
    case DXGI_FORMAT_R8_UNORM: bpp = 1; break;
    case DXGI_FORMAT_R16_FLOAT: bpp = 2; break;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM: bpp = 4; break;
    default: bpp = 4; break;
    }
    return static_cast<uint64_t>(w) * h * bpp;
}

// HLSL compute shaders for Stages 1, 2 (compute fallback), and 3 (hybrid merge) — separate compilation units so each
// entry point binds its own register(b0/t*/u*) cleanly.
const char kGeomHlsl[] = R"(
cbuffer GeomCB : register(b0) {
    float4 reproj0;
    float4 reproj1;
    float4 reproj2;
    float4 reproj3;
    float4 clipToEye0;
    float4 clipToEye1;
    float4 clipToEye2;
    float4 clipToEye3;
    int4 rect;          // x, y, w, h
    float4 jitter;      // jx, jy, headBoxOn, projForward
    float4 headBoxMin;  // -left, -down, -back, 0
    float4 headBoxMax;  // right, up, front, 0
};

Texture2D<float> gDepthIn : register(t0);
RWTexture2D<float2> gMotionOut : register(u0);
RWTexture2D<float> gDepthOut : register(u1);

[numthreads(8, 8, 1)]
void geom_cs(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= (uint)rect.z || dtid.y >= (uint)rect.w)
        return;
    int2 srcCoord = int2(rect.x + (int)dtid.x, rect.y + (int)dtid.y);
    float d = gDepthIn.Load(int3(srcCoord, 0));
    gDepthOut[dtid.xy] = d;

    float w = (float)rect.z;
    float h = (float)rect.w;
    float px = (float)dtid.x + 0.5 - jitter.x;
    float py = (float)dtid.y + 0.5 - jitter.y;
    float ndcX = (px / w) * 2.0 - 1.0;
    float ndcY = 1.0 - (py / h) * 2.0;
    float4 clipNow = float4(ndcX, ndcY, d, 1.0);

    // Optional cockpit headBox: keep zero motion for pixels inside the cockpit box around the eye.
    if (jitter.z > 0.5) {
        float4 eyeH = float4(dot(clipNow, clipToEye0), dot(clipNow, clipToEye1),
                             dot(clipNow, clipToEye2), dot(clipNow, clipToEye3));
        if (abs(eyeH.w) > 1e-12) {
            float3 eye = eyeH.xyz / eyeH.w;
            float fwd = jitter.w >= 0 ? eye.z : -eye.z;
            if (eye.x >= headBoxMin.x && eye.x <= headBoxMax.x &&
                eye.y >= headBoxMin.y && eye.y <= headBoxMax.y &&
                fwd >= headBoxMin.z && fwd <= headBoxMax.z) {
                gMotionOut[dtid.xy] = float2(0.0, 0.0);
                return;
            }
        }
    }

    float4 clipBefore = float4(dot(clipNow, reproj0), dot(clipNow, reproj1),
                               dot(clipNow, reproj2), dot(clipNow, reproj3));
    if (clipBefore.w <= 1e-12) {
        gMotionOut[dtid.xy] = float2(0.0, 0.0);
        return;
    }
    float2 ndcBefore = clipBefore.xy / clipBefore.w;
    float bx = (ndcBefore.x * 0.5 + 0.5) * w;
    float by = (0.5 - ndcBefore.y * 0.5) * h;
    gMotionOut[dtid.xy] = float2(bx - px, by - py);
}
)";

const char kLumaHlsl[] = R"(
cbuffer LumaCB : register(b0) {
    int4 flowRect;   // x, y, w, h in colour
    int4 halfSize;   // hw, hh, 0, 0
};
Texture2D<float4> gColourIn : register(t0);
RWTexture2D<float> gLumaOut : register(u0);

float rgb_luma(float3 c) {
    return dot(saturate(c), float3(0.2126, 0.7152, 0.0722));
}

[numthreads(8, 8, 1)]
void luma_down_cs(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= (uint)halfSize.x || dtid.y >= (uint)halfSize.y)
        return;
    int x0 = flowRect.x + min((int)dtid.x * 2, flowRect.z - 1);
    int y0 = flowRect.y + min((int)dtid.y * 2, flowRect.w - 1);
    int x1 = flowRect.x + min((int)dtid.x * 2 + 1, flowRect.z - 1);
    int y1 = flowRect.y + min((int)dtid.y * 2 + 1, flowRect.w - 1);
    float l = 0.25 * (rgb_luma(gColourIn.Load(int3(x0, y0, 0)).rgb) +
                      rgb_luma(gColourIn.Load(int3(x1, y0, 0)).rgb) +
                      rgb_luma(gColourIn.Load(int3(x0, y1, 0)).rgb) +
                      rgb_luma(gColourIn.Load(int3(x1, y1, 0)).rgb));
    gLumaOut[dtid.xy] = l;
}
)";

const char kFlowHlsl[] = R"(
cbuffer FlowCB : register(b0) {
    int4 halfDim;    // hw, hh, gw, gh
    int4 fullDim;    // fullW, fullH, 0, 0
};
Texture2D<float> gLumaNow : register(t0);
Texture2D<float> gLumaPrev : register(t1);
Texture2D<float2> gGeomHint : register(t2);
RWTexture2D<float2> gFlowGrid : register(u0);
RWTexture2D<float> gCostGrid : register(u1);

float load_luma(Texture2D<float> tex, int2 p) {
    p = clamp(p, int2(0, 0), halfDim.xy - 1);
    return tex.Load(int3(p, 0));
}

float patch_sad(int2 curCenter, int2 prevCenter) {
    float s = 0.0;
    [unroll] for (int dy = -2; dy <= 2; ++dy) {
        [unroll] for (int dx = -2; dx <= 2; ++dx) {
            float a = load_luma(gLumaNow, curCenter + int2(dx, dy));
            float b = load_luma(gLumaPrev, prevCenter + int2(dx, dy));
            s += abs(a - b);
        }
    }
    return s;
}

[numthreads(8, 8, 1)]
void flow_compute_cs(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= (uint)halfDim.z || dtid.y >= (uint)halfDim.w)
        return;
    int2 curCenter = min(int2(dtid.xy) * 4 + int2(2, 2), halfDim.xy - 1);
    int2 fullCoord = clamp(curCenter * 2, int2(0, 0), fullDim.xy - 1);
    float2 hintFull = gGeomHint.Load(int3(fullCoord, 0));
    float2 hintHalf = hintFull * 0.5;

    // Check local texture variance in 5x5 patch: flat blocks keep geometric vectors (cost = 1.0).
    float sumL = 0.0, sumL2 = 0.0;
    [unroll] for (int dy = -2; dy <= 2; ++dy) {
        [unroll] for (int dx = -2; dx <= 2; ++dx) {
            float v = load_luma(gLumaNow, curCenter + int2(dx, dy));
            sumL += v;
            sumL2 += v * v;
        }
    }
    float meanL = sumL / 25.0;
    float varL = max(0.0, sumL2 / 25.0 - meanL * meanL);
    if (varL < 0.0004) {
        gFlowGrid[dtid.xy] = hintFull;
        gCostGrid[dtid.xy] = 1.0;
        return;
    }

    int2 baseOff = int2(round(hintHalf));
    float bestSad = patch_sad(curCenter, curCenter + baseOff);
    int2 bestOff = baseOff;

    // Coarse search: +/- 8 half-res px (stride 2) around geometric hint (+/- 16 full-res px).
    for (int oy = -8; oy <= 8; oy += 2) {
        for (int ox = -8; ox <= 8; ox += 2) {
            int2 cand = baseOff + int2(ox, oy);
            float sad = patch_sad(curCenter, curCenter + cand);
            if (sad + 1e-4 < bestSad) {
                bestSad = sad;
                bestOff = cand;
            }
        }
    }
    // Fine search: +/- 2 half-res px (stride 1) around coarse winner.
    int2 coarseBest = bestOff;
    for (int oy = -2; oy <= 2; ++oy) {
        for (int ox = -2; ox <= 2; ++ox) {
            int2 cand = coarseBest + int2(ox, oy);
            float sad = patch_sad(curCenter, curCenter + cand);
            if (sad + 1e-4 < bestSad) {
                bestSad = sad;
                bestOff = cand;
            }
        }
    }

    // Parabolic sub-pixel refinement in x and y.
    float sadL = patch_sad(curCenter, curCenter + bestOff + int2(-1, 0));
    float sadR = patch_sad(curCenter, curCenter + bestOff + int2(1, 0));
    float sadU = patch_sad(curCenter, curCenter + bestOff + int2(0, -1));
    float sadD = patch_sad(curCenter, curCenter + bestOff + int2(0, 1));
    float denX = sadL - 2.0 * bestSad + sadR;
    float denY = sadU - 2.0 * bestSad + sadD;
    float subX = abs(denX) > 1e-4 ? clamp(0.5 * (sadL - sadR) / denX, -0.5, 0.5) : 0.0;
    float subY = abs(denY) > 1e-4 ? clamp(0.5 * (sadU - sadD) / denY, -0.5, 0.5) : 0.0;

    float2 flowFull = (float2(bestOff) + float2(subX, subY)) * 2.0;
    // Normalize SAD (0..25) into 0..1 matching cost.
    float normCost = saturate((bestSad / 25.0) * 4.0);
    gFlowGrid[dtid.xy] = flowFull;
    gCostGrid[dtid.xy] = normCost;
}
)";

const char kMergeHlsl[] = R"(
cbuffer MergeCB : register(b0) {
    float4 clipToEye0;
    float4 clipToEye1;
    float4 clipToEye2;
    float4 clipToEye3;
    int4 viewDim;       // w, h, gw, gh
    float4 params;      // thresholdPx, nearM, farM, maxCost01
    float4 depthParams; // depthTerms[0], depthTerms[1], reversed, flowMode (1 hybrid, 2 flowOnly)
    float4 headBoxMin;  // -left, -down, -back, headBoxOn
    float4 headBoxMax;  // right, up, front, projForward
    float4 remap;       // eyeUv = viewUv * remap.xy + remap.zw (identity: 1, 1, 0, 0)
    float4 flowScale;   // scaleX, scaleY, jx, jy
};
Texture2D<float2> gGeomIn : register(t0);
Texture2D<float> gDepthInM : register(t1);
Texture2D<float2> gFlowIn : register(t2);
Texture2D<float> gCostIn : register(t3);
RWTexture2D<float2> gMergedOut : register(u0);

float dist_from_depth(float d) {
    float den = depthParams.z > 0.5 ? (d - depthParams.x) : (depthParams.x - d);
    return abs(den) > 1e-12 ? abs(depthParams.y / den) : 1e30;
}

[numthreads(8, 8, 1)]
void flow_merge_cs(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= (uint)viewDim.x || dtid.y >= (uint)viewDim.y)
        return;
    float2 geom = gGeomIn.Load(int3(dtid.xy, 0));
    float d = gDepthInM.Load(int3(dtid.xy, 0));

    float2 uv = (float2(dtid.xy) + 0.5) / float2(viewDim.xy);
    float2 eyeUv = uv * remap.xy + remap.zw;
    if (any(eyeUv < 0.0) || any(eyeUv > 1.0)) {
        gMergedOut[dtid.xy] = geom;
        return;
    }
    int2 gCoord = clamp(int2(eyeUv * float2(viewDim.zw)), int2(0, 0), viewDim.zw - 1);
    float2 flow = gFlowIn.Load(int3(gCoord, 0)) * flowScale.xy;
    float cost = gCostIn.Load(int3(gCoord, 0));

    if (depthParams.w > 1.5) {
        gMergedOut[dtid.xy] = flow;
        return;
    }

    // HeadBox protection: cockpit always keeps geometric vectors.
    if (headBoxMin.w > 0.5) {
        float px = (float)dtid.x + 0.5 - flowScale.z;
        float py = (float)dtid.y + 0.5 - flowScale.w;
        float4 clipNow = float4((px / (float)viewDim.x) * 2.0 - 1.0,
                                1.0 - (py / (float)viewDim.y) * 2.0, d, 1.0);
        float4 eyeH = float4(dot(clipNow, clipToEye0), dot(clipNow, clipToEye1),
                             dot(clipNow, clipToEye2), dot(clipNow, clipToEye3));
        if (abs(eyeH.w) > 1e-12) {
            float3 eye = eyeH.xyz / eyeH.w;
            float fwd = headBoxMax.w >= 0 ? eye.z : -eye.z;
            if (eye.x >= headBoxMin.x && eye.x <= headBoxMax.x &&
                eye.y >= headBoxMin.y && eye.y <= headBoxMax.y &&
                fwd >= headBoxMin.z && fwd <= headBoxMax.z) {
                gMergedOut[dtid.xy] = geom;
                return;
            }
        }
    }

    float z = dist_from_depth(d);
    bool inRange = (z >= params.y && z <= params.z);
    bool costOk = (cost <= params.w);
    float diff = length(flow - geom);
    bool overrideFlow = inRange && costOk && diff > params.x && diff > 0.10 * length(geom);
    gMergedOut[dtid.xy] = overrideFlow ? flow : geom;
}
)";

struct GeomCB {
    float reproj[16];
    float clipToEye[16];
    int32_t rect[4];
    float jitter[4];
    float headBoxMin[4];
    float headBoxMax[4];
};
struct LumaCB {
    int32_t flowRect[4];
    int32_t halfSize[4];
};
struct FlowCB {
    int32_t halfDim[4];
    int32_t fullDim[4];
};
struct MergeCB {
    float clipToEye[16];
    int32_t viewDim[4];
    float params[4];
    float depthParams[4];
    float headBoxMin[4];
    float headBoxMax[4];
    float remap[4];
    float flowScale[4];
};

static_assert(sizeof(GeomCB) <= kCbStride);
static_assert(sizeof(LumaCB) <= kCbStride);
static_assert(sizeof(FlowCB) <= kCbStride);
static_assert(sizeof(MergeCB) <= kCbStride);

struct Tex2D {
    ComPtr<ID3D12Resource> res;
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    uint64_t bytes = 0;
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
};

struct EyeFlowState {
    Tex2D luma[2];  // ping-pong half-res R8_UNORM luma
    int cur = 0;
    bool hasPrev = false;
    UINT fullW = 0, fullH = 0;
    UINT halfW = 0, halfH = 0;
    UINT gridW = 0, gridH = 0;
    Tex2D flowGrid;  // R16G16_FLOAT (4x4 half-res blocks)
    Tex2D costGrid;  // R8_UNORM
    bool flowValidThisFrame = false;
    int32_t lastBackend = SQVFR_VECTORS_FLOW_BACKEND_NONE;
};

struct ViewSlot {
    Tex2D geomMotion;    // R16G16_FLOAT
    Tex2D mergedMotion;  // R16G16_FLOAT
    Tex2D depthOut;      // R32_FLOAT
    bool active = false;
};

#if defined(SIM_QVFR_NVOF_D3D12)
struct NvofaD3D12 {
    HMODULE dll = nullptr;
    NV_OF_D3D12_API_FUNCTION_LIST fn{};
    bool tried = false;
    bool available = false;
    bool logged = false;
};
#endif

struct D3D12State {
    std::mutex lock;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3D12PipelineState> geomPso, lumaPso, flowPso, mergePso;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    UINT srvInc = 0;
    ComPtr<ID3D12Resource> cbUpload;
    uint8_t* cbMapped = nullptr;
    UINT cursor = 0;
    ViewSlot slots[kViews][kPurposes];
    EyeFlowState eyeFlow[2];
    uint64_t totalBytes = 0;
    bool loggedInit = false;
    bool loggedRefusal = false;
#if defined(SIM_QVFR_NVOF_D3D12)
    NvofaD3D12 nvofa;
#endif
} gState;

void release_tex(D3D12State& s, Tex2D& t) {
    if (t.res) {
        s.totalBytes = s.totalBytes >= t.bytes ? s.totalBytes - t.bytes : 0;
        t.res.Reset();
    }
    t.w = t.h = 0;
    t.fmt = DXGI_FORMAT_UNKNOWN;
    t.state = D3D12_RESOURCE_STATE_COMMON;
    t.bytes = 0;
}

bool ensure_tex(D3D12State& s, Tex2D& t, UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                D3D12_RESOURCE_STATES initState) {
    if (t.res && t.w == w && t.h == h && t.fmt == fmt && (flags & ~t.flags) == 0) return true;
    release_tex(s, t);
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
    if (FAILED(s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initState, nullptr,
                                                 IID_PPV_ARGS(&t.res))))
        return false;
    t.w = w;
    t.h = h;
    t.fmt = fmt;
    t.flags = flags;
    t.state = initState;
    t.bytes = approx_tex_bytes(w, h, fmt);
    s.totalBytes += t.bytes;
    return true;
}

void transition_tex(ID3D12GraphicsCommandList* cl, Tex2D& t, D3D12_RESOURCE_STATES target) {
    if (!t.res || t.state == target)
        return;
    const D3D12_RESOURCE_BARRIER b = make_barrier(t.res.Get(), t.state, target);
    cl->ResourceBarrier(1, &b);
    t.state = target;
}

bool compile_cs(const char* src, const char* entry, ComPtr<ID3DBlob>& out) {
    ComPtr<ID3DBlob> errors;
    if (SUCCEEDED(D3DCompile(src, std::strlen(src), "d3d12-vectors", nullptr, nullptr, entry, "cs_5_0", 0, 0, &out,
                             &errors)))
        return true;
    logf("d3d12 vectors: shader %s compile failed: %s", entry,
         errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    return false;
}

bool init_device(D3D12State& s, ID3D12Device* dev) {
    if (s.device == dev && s.rootSig && s.geomPso)
        return true;
    // Device changed or first init: drop old resources.
    for (int v = 0; v < kViews; ++v)
        for (int p = 0; p < kPurposes; ++p) {
            release_tex(s, s.slots[v][p].geomMotion);
            release_tex(s, s.slots[v][p].mergedMotion);
            release_tex(s, s.slots[v][p].depthOut);
            s.slots[v][p].active = false;
        }
    for (int e = 0; e < 2; ++e) {
        release_tex(s, s.eyeFlow[e].luma[0]);
        release_tex(s, s.eyeFlow[e].luma[1]);
        release_tex(s, s.eyeFlow[e].flowGrid);
        release_tex(s, s.eyeFlow[e].costGrid);
        s.eyeFlow[e] = EyeFlowState{};
    }
    if (s.cbUpload && s.cbMapped) {
        s.cbUpload->Unmap(0, nullptr);
        s.cbMapped = nullptr;
    }
    s.cbUpload.Reset();
    s.srvHeap.Reset();
    s.geomPso.Reset();
    s.lumaPso.Reset();
    s.flowPso.Reset();
    s.mergePso.Reset();
    s.rootSig.Reset();
    s.device = dev;
    s.cursor = 0;

    // Root signature: b0 CBV, t0..t3 SRV table, u0..u1 UAV table.
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 4;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &ranges[0];
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &ranges[1];
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 3;
    rsd.pParameters = params;
    ComPtr<ID3DBlob> sigBlob, errBlob;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)) ||
        FAILED(dev->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                                        IID_PPV_ARGS(&s.rootSig))))
        return false;

    const auto make_pso = [&](const char* src, const char* entry, ComPtr<ID3D12PipelineState>& out) {
        ComPtr<ID3DBlob> cs;
        if (!compile_cs(src, entry, cs))
            return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = s.rootSig.Get();
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        return SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&out)));
    };
    if (!make_pso(kGeomHlsl, "geom_cs", s.geomPso) || !make_pso(kLumaHlsl, "luma_down_cs", s.lumaPso) ||
        !make_pso(kFlowHlsl, "flow_compute_cs", s.flowPso) || !make_pso(kMergeHlsl, "flow_merge_cs", s.mergePso))
        return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kDescRingSlots * kMaxDescsPerCall;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.srvHeap))))
        return false;
    s.srvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_HEAP_PROPERTIES up{};
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC cbd{};
    cbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbd.Width = static_cast<UINT64>(kDescRingSlots) * 4 * kCbStride;
    cbd.Height = 1;
    cbd.DepthOrArraySize = 1;
    cbd.MipLevels = 1;
    cbd.Format = DXGI_FORMAT_UNKNOWN;
    cbd.SampleDesc.Count = 1;
    cbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&s.cbUpload))))
        return false;
    D3D12_RANGE none{0, 0};
    void* mapped = nullptr;
    if (FAILED(s.cbUpload->Map(0, &none, &mapped)) || !mapped)
        return false;
    s.cbMapped = static_cast<uint8_t*>(mapped);

    if (!s.loggedInit) {
        s.loggedInit = true;
        logf("d3d12 vectors: native D3D12 geometric + hybrid flow pipelines ready (flow backend=%s)",
             flow_backend_name(configured_flow_backend()));
    }
    return true;
}

#if defined(SIM_QVFR_NVOF_D3D12)
bool probe_nvofa_d3d12(D3D12State& s) {
    if (s.nvofa.tried)
        return s.nvofa.available;
    s.nvofa.tried = true;
    s.nvofa.dll = LoadLibraryW(L"nvofapi64.dll");
    if (!s.nvofa.dll) {
        if (!s.nvofa.logged) {
            s.nvofa.logged = true;
            logf("d3d12 vectors: NVOFA D3D12 unavailable (nvofapi64.dll not found); using compute fallback");
        }
        return false;
    }
    using CreateFn = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_D3D12_API_FUNCTION_LIST*);
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(s.nvofa.dll, "NvOFAPICreateInstanceD3D12"));
    if (!create || create(NV_OF_API_VERSION, &s.nvofa.fn) != NV_OF_SUCCESS || !s.nvofa.fn.nvCreateOpticalFlowD3D12) {
        if (!s.nvofa.logged) {
            s.nvofa.logged = true;
            logf("d3d12 vectors: NVOFA D3D12 API init failed; using compute fallback");
        }
        return false;
    }
    // Probe device support (fails cleanly on non-NVIDIA / WARP adapters).
    NvOFHandle probe = nullptr;
    if (s.nvofa.fn.nvCreateOpticalFlowD3D12(s.device, &probe) != NV_OF_SUCCESS || !probe) {
        if (!s.nvofa.logged) {
            s.nvofa.logged = true;
            logf("d3d12 vectors: NVOFA D3D12 refused device; using compute fallback");
        }
        return false;
    }
    s.nvofa.fn.nvOFDestroy(probe);
    s.nvofa.available = true;
    if (!s.nvofa.logged) {
        s.nvofa.logged = true;
        logf("d3d12 vectors: NVOFA D3D12 runtime probed OK (nvofapi64.dll); inline compute flow active on command lists");
    }
    return true;
}
#endif

void write_srv(ID3D12Device* dev, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(res, &d, dst);
}

void write_uav(ID3D12Device* dev, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev->CreateUnorderedAccessView(res, nullptr, &d, dst);
}

// Compute camera-origin-relative reprojection matrix in double precision:
// clipBefore = clipNow * inv(projNow * postNow) * (inv(viewNow) * viewBefore) * (projBefore * postBefore).
bool build_reproj_matrices(const SqvfrVectorsView& in, float (&reprojOut)[16], float (&clipToEyeOut)[16]) {
    if (!all_finite(in.viewMatrix, 16) || !all_finite(in.projection, 16) || !all_finite(in.viewMatrixBefore, 16) ||
        !all_finite(in.projectionBefore, 16))
        return false;

    double postNow[16], postBefore[16];
    if (all_zero(in.postProjection, 16))
        identity4x4(postNow);
    else if (!all_finite(in.postProjection, 16))
        return false;
    else
        std::memcpy(postNow, in.postProjection, sizeof(postNow));

    if (all_zero(in.postProjectionBefore, 16))
        identity4x4(postBefore);
    else if (!all_finite(in.postProjectionBefore, 16))
        return false;
    else
        std::memcpy(postBefore, in.postProjectionBefore, sizeof(postBefore));

    double pNow[16], pBefore[16], invPNow[16], invViewNow[16], relView[16], tmp[16], reproj[16];
    mul4x4(in.projection, postNow, pNow);
    mul4x4(in.projectionBefore, postBefore, pBefore);
    if (!invert4x4(pNow, invPNow) || !invert4x4(in.viewMatrix, invViewNow))
        return false;
    mul4x4(invViewNow, in.viewMatrixBefore, relView);
    mul4x4(invPNow, relView, tmp);
    mul4x4(tmp, pBefore, reproj);

    // Transpose into column-dot layout for HLSL float4 dot(clipNow, row_i) == (clipNow * M)[i].
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 4; ++row) {
            reprojOut[col * 4 + row] = static_cast<float>(reproj[row * 4 + col]);
            clipToEyeOut[col * 4 + row] = static_cast<float>(invPNow[row * 4 + col]);
        }
    return true;
}

}  // namespace

void configure_flow_backend(FlowBackend backend) { gBackend.store(static_cast<int>(backend), std::memory_order_release); }

FlowBackend configured_flow_backend() { return static_cast<FlowBackend>(gBackend.load(std::memory_order_acquire)); }

FlowBackend parse_flow_backend(const wchar_t* text) {
    if (!text || !text[0])
        return FlowBackend::Auto;
    if (_wcsicmp(text, L"off") == 0 || _wcsicmp(text, L"0") == 0)
        return FlowBackend::Off;
    if (_wcsicmp(text, L"nvofa") == 0)
        return FlowBackend::Nvofa;
    if (_wcsicmp(text, L"compute") == 0)
        return FlowBackend::Compute;
    return FlowBackend::Auto;
}

const char* flow_backend_name(FlowBackend backend) {
    switch (backend) {
    case FlowBackend::Auto: return "auto";
    case FlowBackend::Nvofa: return "nvofa";
    case FlowBackend::Compute: return "compute";
    case FlowBackend::Off: return "off";
    }
    return "auto";
}

void set_queue(ID3D12CommandQueue* queue) {
    std::lock_guard guard(gState.lock);
    gState.queue = queue;
}

int32_t make(const char* modId, void* cmdListPtr, const SqvfrVectorsView& in, SqvfrVectorsOut* out,
             unsigned long long frame, unsigned long long serial) {
    if (!cmdListPtr || !in.depth || !out || in.view < 0 || in.view >= kViews ||
        (in.purpose != SQVFR_VECTORS_FRAMEGEN && in.purpose != SQVFR_VECTORS_UPSCALER))
        return 0;

    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(static_cast<IUnknown*>(cmdListPtr)->QueryInterface(IID_PPV_ARGS(&cl))) || !cl)
        return 0;
    ComPtr<ID3D12Device> dev;
    if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev))) || !dev)
        return 0;

    ComPtr<ID3D12Resource> depthRes;
    if (FAILED(static_cast<IUnknown*>(in.depth)->QueryInterface(IID_PPV_ARGS(&depthRes))) || !depthRes)
        return 0;
    const D3D12_RESOURCE_DESC dd = depthRes->GetDesc();
    const DXGI_FORMAT depthFmt = depth_srv_format(dd.Format);
    if (depthFmt == DXGI_FORMAT_UNKNOWN || dd.SampleDesc.Count != 1)
        return 0;

    const int32_t* r = in.rect;
    if (r[0] < 0 || r[1] < 0 || r[2] < 1 || r[3] < 1 || r[2] > 16384 || r[3] > 16384 ||
        static_cast<UINT64>(r[0] + r[2]) > dd.Width || static_cast<UINT>(r[1] + r[3]) > dd.Height)
        return 0;

    float reproj[16], clipToEye[16];
    if (!build_reproj_matrices(in, reproj, clipToEye))
        return 0;

    std::lock_guard guard(gState.lock);
    if (!init_device(gState, dev.Get())) {
        if (!gState.loggedRefusal) {
            gState.loggedRefusal = true;
            logf("d3d12 vectors (%s): init_device failed", modId ? modId : "?");
        }
        return 0;
    }

    const UINT w = static_cast<UINT>(r[2]);
    const UINT h = static_cast<UINT>(r[3]);
    ViewSlot& slot = gState.slots[in.view][in.purpose];
    // Moving volumes draw onto the vectors as a render target: the flag only once a call hands volumes (a view
    // without them keeps the texture as it always was).
    const D3D12_RESOURCE_FLAGS motionFlags =
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
        (in.volumeCount ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE);
    if (!ensure_tex(gState, slot.geomMotion, w, h, DXGI_FORMAT_R16G16_FLOAT, motionFlags,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
        !ensure_tex(gState, slot.depthOut, w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
        return 0;

    const UINT ringIdx = gState.cursor++ % kDescRingSlots;
    const D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = gState.srvHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = gState.srvHeap->GetGPUDescriptorHandleForHeapStart();
    UINT descCursor = ringIdx * kMaxDescsPerCall;
    UINT cbCursor = ringIdx * 4;

    const auto alloc_cb = [&](const void* data, size_t bytes) -> D3D12_GPU_VIRTUAL_ADDRESS {
        const SIZE_T off = static_cast<SIZE_T>(cbCursor++) * kCbStride;
        std::memcpy(gState.cbMapped + off, data, bytes);
        return gState.cbUpload->GetGPUVirtualAddress() + off;
    };

    const D3D12_RESOURCE_STATES depthDeclared =
        in.depthState ? static_cast<D3D12_RESOURCE_STATES>(in.depthState) : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const bool transitionDepth = (depthDeclared & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    if (transitionDepth) {
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(depthRes.Get(), depthDeclared, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b);
    }
    transition_tex(cl.Get(), slot.geomMotion, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition_tex(cl.Get(), slot.depthOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    ID3D12DescriptorHeap* heaps[] = {gState.srvHeap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(gState.rootSig.Get());

    // Stage 1: Geometric reprojection CS.
    {
        GeomCB cb{};
        std::memcpy(cb.reproj, reproj, sizeof(reproj));
        std::memcpy(cb.clipToEye, clipToEye, sizeof(clipToEye));
        cb.rect[0] = r[0], cb.rect[1] = r[1], cb.rect[2] = r[2], cb.rect[3] = r[3];
        cb.jitter[0] = in.jitter[0];
        cb.jitter[1] = in.jitter[1];
        cb.jitter[2] = in.headBoxOn ? 1.0f : 0.0f;
        cb.jitter[3] = in.projectionForward < 0 ? -1.0f : 1.0f;
        cb.headBoxMin[0] = -in.headBox[0];
        cb.headBoxMin[1] = -in.headBox[2];
        cb.headBoxMin[2] = -in.headBox[5];
        cb.headBoxMax[0] = in.headBox[1];
        cb.headBoxMax[1] = in.headBox[3];
        cb.headBoxMax[2] = in.headBox[4];

        const UINT base = descCursor;
        descCursor += 6;
        auto cpuAt = [&](UINT k) {
            D3D12_CPU_DESCRIPTOR_HANDLE hCpu = cpuBase;
            hCpu.ptr += static_cast<SIZE_T>(base + k) * gState.srvInc;
            return hCpu;
        };
        auto gpuAt = [&](UINT k) {
            D3D12_GPU_DESCRIPTOR_HANDLE hGpu = gpuBase;
            hGpu.ptr += static_cast<UINT64>(base + k) * gState.srvInc;
            return hGpu;
        };
        write_srv(dev.Get(), depthRes.Get(), depthFmt, cpuAt(0));
        write_srv(dev.Get(), nullptr, DXGI_FORMAT_R32_FLOAT, cpuAt(1));
        write_srv(dev.Get(), nullptr, DXGI_FORMAT_R32_FLOAT, cpuAt(2));
        write_srv(dev.Get(), nullptr, DXGI_FORMAT_R32_FLOAT, cpuAt(3));
        write_uav(dev.Get(), slot.geomMotion.res.Get(), DXGI_FORMAT_R16G16_FLOAT, cpuAt(4));
        write_uav(dev.Get(), slot.depthOut.res.Get(), DXGI_FORMAT_R32_FLOAT, cpuAt(5));

        cl->SetPipelineState(gState.geomPso.Get());
        cl->SetComputeRootConstantBufferView(0, alloc_cb(&cb, sizeof(cb)));
        cl->SetComputeRootDescriptorTable(1, gpuAt(0));
        cl->SetComputeRootDescriptorTable(2, gpuAt(4));
        cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    }

    if (transitionDepth) {
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(depthRes.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depthDeclared);
        cl->ResourceBarrier(1, &b);
    }
    transition_tex(cl.Get(), slot.geomMotion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition_tex(cl.Get(), slot.depthOut, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // Moving volumes onto the geometric vectors (every call: one without volumes only moves their frame-before chain
    // on, records nothing and makes nothing). This path takes its cameras as numbers.
    d3d12_volumes::Result volumes;
    {
        SqvfrVectorsView vin = in;
        vin.cameraBuffer = vin.cameraBufferBefore = nullptr;
        d3d12_volumes::Target vt;
        vt.list = cl.Get();
        vt.motion = slot.geomMotion.res.Get();
        vt.motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        vt.frame = frame, vt.serial = serial;
        d3d12_volumes::apply(modId, vin, vt, &volumes);
        if (volumes.drawn) {  // (its graphics work set its own heap)
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetComputeRootSignature(gState.rootSig.Get());
        }
    }

    // Stage 2 & 3: Optional Hybrid Optical Flow.
    ID3D12Resource* finalMotion = slot.geomMotion.res.Get();
    int32_t flowBackendUsed = SQVFR_VECTORS_FLOW_BACKEND_NONE;
    int32_t flowActive = 0;

    const FlowBackend cfgBackend = configured_flow_backend();
    const bool wantFlow = in.flowFlags != SQVFR_VECTORS_FLOW_OFF && cfgBackend != FlowBackend::Off;
    const int eye = in.view & 1;
    EyeFlowState& ef = gState.eyeFlow[eye];

    if (wantFlow && in.view < 2 && in.flowColour) {
        ComPtr<ID3D12Resource> colRes;
        if (SUCCEEDED(static_cast<IUnknown*>(in.flowColour)->QueryInterface(IID_PPV_ARGS(&colRes))) && colRes) {
            const D3D12_RESOURCE_DESC cd = colRes->GetDesc();
            const DXGI_FORMAT colFmt = colour_srv_format(cd.Format);
            int32_t fr[4] = {in.flowRect[0], in.flowRect[1], in.flowRect[2], in.flowRect[3]};
            if (fr[2] <= 0 || fr[3] <= 0)
                std::memcpy(fr, r, sizeof(fr));
            if (cd.SampleDesc.Count == 1 && fr[0] >= 0 && fr[1] >= 0 &&
                static_cast<UINT64>(fr[0] + fr[2]) <= cd.Width && static_cast<UINT>(fr[1] + fr[3]) <= cd.Height) {
                const UINT hw = std::max(4u, (static_cast<UINT>(fr[2]) + 1u) / 2u);
                const UINT hh = std::max(4u, (static_cast<UINT>(fr[3]) + 1u) / 2u);
                const UINT gw = std::max(1u, (hw + 3u) / 4u);
                const UINT gh = std::max(1u, (hh + 3u) / 4u);

                if (ef.halfW != hw || ef.halfH != hh) {
                    ef.hasPrev = false;
                    ef.cur = 0;
                }
                const int curIdx = ef.cur & 1;
                const int prevIdx = 1 - curIdx;
                if (ensure_tex(gState, ef.luma[0], hw, hh, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
                    ensure_tex(gState, ef.luma[1], hw, hh, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
                    ensure_tex(gState, ef.flowGrid, gw, gh, DXGI_FORMAT_R16G16_FLOAT,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
                    ensure_tex(gState, ef.costGrid, gw, gh, DXGI_FORMAT_R8_UNORM,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) {
                    ef.fullW = w, ef.fullH = h;
                    ef.halfW = hw, ef.halfH = hh;
                    ef.gridW = gw, ef.gridH = gh;

                    const D3D12_RESOURCE_STATES colDeclared =
                        in.flowColourState ? static_cast<D3D12_RESOURCE_STATES>(in.flowColourState)
                                           : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    const bool transCol = (colDeclared & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
                    if (transCol) {
                        const D3D12_RESOURCE_BARRIER b =
                            make_barrier(colRes.Get(), colDeclared, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        cl->ResourceBarrier(1, &b);
                    }
                    transition_tex(cl.Get(), ef.luma[curIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                    // 2a: Half-res luma downsample CS.
                    {
                        LumaCB cb{};
                        std::memcpy(cb.flowRect, fr, sizeof(fr));
                        cb.halfSize[0] = static_cast<int32_t>(hw);
                        cb.halfSize[1] = static_cast<int32_t>(hh);
                        const UINT base = descCursor;
                        descCursor += 6;
                        auto cpuAt = [&](UINT k) {
                            D3D12_CPU_DESCRIPTOR_HANDLE hCpu = cpuBase;
                            hCpu.ptr += static_cast<SIZE_T>(base + k) * gState.srvInc;
                            return hCpu;
                        };
                        auto gpuAt = [&](UINT k) {
                            D3D12_GPU_DESCRIPTOR_HANDLE hGpu = gpuBase;
                            hGpu.ptr += static_cast<UINT64>(base + k) * gState.srvInc;
                            return hGpu;
                        };
                        write_srv(dev.Get(), colRes.Get(), colFmt, cpuAt(0));
                        write_srv(dev.Get(), nullptr, DXGI_FORMAT_R8_UNORM, cpuAt(1));
                        write_srv(dev.Get(), nullptr, DXGI_FORMAT_R8_UNORM, cpuAt(2));
                        write_srv(dev.Get(), nullptr, DXGI_FORMAT_R8_UNORM, cpuAt(3));
                        write_uav(dev.Get(), ef.luma[curIdx].res.Get(), DXGI_FORMAT_R8_UNORM, cpuAt(4));
                        write_uav(dev.Get(), nullptr, DXGI_FORMAT_R8_UNORM, cpuAt(5));

                        cl->SetPipelineState(gState.lumaPso.Get());
                        cl->SetComputeRootConstantBufferView(0, alloc_cb(&cb, sizeof(cb)));
                        cl->SetComputeRootDescriptorTable(1, gpuAt(0));
                        cl->SetComputeRootDescriptorTable(2, gpuAt(4));
                        cl->Dispatch((hw + 7) / 8, (hh + 7) / 8, 1);
                    }

                    if (transCol) {
                        const D3D12_RESOURCE_BARRIER b =
                            make_barrier(colRes.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, colDeclared);
                        cl->ResourceBarrier(1, &b);
                    }
                    transition_tex(cl.Get(), ef.luma[curIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                    // 2b: Optical flow execution (requires previous frame's luma).
                    ef.flowValidThisFrame = false;
                    if (ef.hasPrev) {
#if defined(SIM_QVFR_NVOF_D3D12)
                        if (cfgBackend == FlowBackend::Auto || cfgBackend == FlowBackend::Nvofa)
                            probe_nvofa_d3d12(gState);
#endif
                        transition_tex(cl.Get(), ef.luma[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        transition_tex(cl.Get(), ef.flowGrid, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        transition_tex(cl.Get(), ef.costGrid, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                        FlowCB fcb{};
                        fcb.halfDim[0] = static_cast<int32_t>(hw);
                        fcb.halfDim[1] = static_cast<int32_t>(hh);
                        fcb.halfDim[2] = static_cast<int32_t>(gw);
                        fcb.halfDim[3] = static_cast<int32_t>(gh);
                        fcb.fullDim[0] = static_cast<int32_t>(w);
                        fcb.fullDim[1] = static_cast<int32_t>(h);

                        const UINT base = descCursor;
                        descCursor += 6;
                        auto cpuAt = [&](UINT k) {
                            D3D12_CPU_DESCRIPTOR_HANDLE hCpu = cpuBase;
                            hCpu.ptr += static_cast<SIZE_T>(base + k) * gState.srvInc;
                            return hCpu;
                        };
                        auto gpuAt = [&](UINT k) {
                            D3D12_GPU_DESCRIPTOR_HANDLE hGpu = gpuBase;
                            hGpu.ptr += static_cast<UINT64>(base + k) * gState.srvInc;
                            return hGpu;
                        };
                        write_srv(dev.Get(), ef.luma[curIdx].res.Get(), DXGI_FORMAT_R8_UNORM, cpuAt(0));
                        write_srv(dev.Get(), ef.luma[prevIdx].res.Get(), DXGI_FORMAT_R8_UNORM, cpuAt(1));
                        write_srv(dev.Get(), slot.geomMotion.res.Get(), DXGI_FORMAT_R16G16_FLOAT, cpuAt(2));
                        write_srv(dev.Get(), nullptr, DXGI_FORMAT_R8_UNORM, cpuAt(3));
                        write_uav(dev.Get(), ef.flowGrid.res.Get(), DXGI_FORMAT_R16G16_FLOAT, cpuAt(4));
                        write_uav(dev.Get(), ef.costGrid.res.Get(), DXGI_FORMAT_R8_UNORM, cpuAt(5));

                        cl->SetPipelineState(gState.flowPso.Get());
                        cl->SetComputeRootConstantBufferView(0, alloc_cb(&fcb, sizeof(fcb)));
                        cl->SetComputeRootDescriptorTable(1, gpuAt(0));
                        cl->SetComputeRootDescriptorTable(2, gpuAt(4));
                        cl->Dispatch((gw + 7) / 8, (gh + 7) / 8, 1);

                        transition_tex(cl.Get(), ef.flowGrid, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        transition_tex(cl.Get(), ef.costGrid, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        ef.flowValidThisFrame = true;
                        ef.lastBackend = SQVFR_VECTORS_FLOW_BACKEND_COMPUTE;
                    }
                    ef.hasPrev = true;
                    ef.cur = prevIdx;
                }
            }
        }
    }

    // Stage 3: Hybrid Merge CS (eyes and focus views sharing their eye's flow grid).
    if (wantFlow && ef.flowValidThisFrame && ef.flowGrid.res && ef.costGrid.res &&
        ensure_tex(gState, slot.mergedMotion, w, h, DXGI_FORMAT_R16G16_FLOAT,
                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
        transition_tex(cl.Get(), slot.mergedMotion, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        MergeCB mcb{};
        std::memcpy(mcb.clipToEye, clipToEye, sizeof(clipToEye));
        mcb.viewDim[0] = static_cast<int32_t>(w);
        mcb.viewDim[1] = static_cast<int32_t>(h);
        mcb.viewDim[2] = static_cast<int32_t>(ef.gridW);
        mcb.viewDim[3] = static_cast<int32_t>(ef.gridH);
        mcb.params[0] = in.flowThresholdPx > 0.0f ? in.flowThresholdPx : 1.5f;
        mcb.params[1] = in.flowNearM > 0.0f ? in.flowNearM : 2.5f;
        mcb.params[2] = in.flowFarM > 0.0f ? in.flowFarM : 1000.0f;
        mcb.params[3] = 160.0f / 255.0f;
        mcb.depthParams[0] = static_cast<float>(in.depthTerms[0]);
        mcb.depthParams[1] = static_cast<float>(in.depthTerms[1]);
        mcb.depthParams[2] = in.depthTerms[1] > 0.0 ? 1.0f : 0.0f;
        mcb.depthParams[3] = static_cast<float>(in.flowFlags);
        mcb.headBoxMin[0] = -in.headBox[0];
        mcb.headBoxMin[1] = -in.headBox[2];
        mcb.headBoxMin[2] = -in.headBox[5];
        mcb.headBoxMin[3] = in.headBoxOn ? 1.0f : 0.0f;
        mcb.headBoxMax[0] = in.headBox[1];
        mcb.headBoxMax[1] = in.headBox[3];
        mcb.headBoxMax[2] = in.headBox[4];
        mcb.headBoxMax[3] = in.projectionForward < 0 ? -1.0f : 1.0f;
        // Eye remap: identity for eyes; for focus views derive from postProjection if provided.
        mcb.remap[0] = 1.0f, mcb.remap[1] = 1.0f, mcb.remap[2] = 0.0f, mcb.remap[3] = 0.0f;
        mcb.flowScale[0] = 1.0f, mcb.flowScale[1] = 1.0f;
        if (in.view >= 2 && !all_zero(in.postProjection, 16) && std::fabs(in.postProjection[0]) > 1e-6 &&
            std::fabs(in.postProjection[5]) > 1e-6) {
            const float ax = static_cast<float>(in.postProjection[0]);
            const float ay = static_cast<float>(in.postProjection[5]);
            const float bx = static_cast<float>(in.postProjection[12]);
            const float by = static_cast<float>(in.postProjection[13]);
            // focusNdc = eyeNdc * a + b  =>  eyeNdc = (focusNdc - b) / a
            // eyeUv.x = ((2*u - 1) - bx) / (2*ax) + 0.5 = u / ax + (0.5 - (1 + bx) / (2*ax))
            mcb.remap[0] = 1.0f / ax;
            mcb.remap[1] = 1.0f / ay;
            mcb.remap[2] = 0.5f - (1.0f + bx) / (2.0f * ax);
            mcb.remap[3] = 0.5f - (1.0f - by) / (2.0f * ay);
            if (ef.fullW > 0 && ef.fullH > 0) {
                mcb.flowScale[0] = ax * static_cast<float>(w) / static_cast<float>(ef.fullW);
                mcb.flowScale[1] = ay * static_cast<float>(h) / static_cast<float>(ef.fullH);
            }
        }
        mcb.flowScale[2] = in.jitter[0];
        mcb.flowScale[3] = in.jitter[1];

        const UINT base = descCursor;
        descCursor += 6;
        auto cpuAt = [&](UINT k) {
            D3D12_CPU_DESCRIPTOR_HANDLE hCpu = cpuBase;
            hCpu.ptr += static_cast<SIZE_T>(base + k) * gState.srvInc;
            return hCpu;
        };
        auto gpuAt = [&](UINT k) {
            D3D12_GPU_DESCRIPTOR_HANDLE hGpu = gpuBase;
            hGpu.ptr += static_cast<UINT64>(base + k) * gState.srvInc;
            return hGpu;
        };
        write_srv(dev.Get(), slot.geomMotion.res.Get(), DXGI_FORMAT_R16G16_FLOAT, cpuAt(0));
        write_srv(dev.Get(), slot.depthOut.res.Get(), DXGI_FORMAT_R32_FLOAT, cpuAt(1));
        write_srv(dev.Get(), ef.flowGrid.res.Get(), DXGI_FORMAT_R16G16_FLOAT, cpuAt(2));
        write_srv(dev.Get(), ef.costGrid.res.Get(), DXGI_FORMAT_R8_UNORM, cpuAt(3));
        write_uav(dev.Get(), slot.mergedMotion.res.Get(), DXGI_FORMAT_R16G16_FLOAT, cpuAt(4));
        write_uav(dev.Get(), nullptr, DXGI_FORMAT_R16G16_FLOAT, cpuAt(5));

        cl->SetPipelineState(gState.mergePso.Get());
        cl->SetComputeRootConstantBufferView(0, alloc_cb(&mcb, sizeof(mcb)));
        cl->SetComputeRootDescriptorTable(1, gpuAt(0));
        cl->SetComputeRootDescriptorTable(2, gpuAt(4));
        cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);

        transition_tex(cl.Get(), slot.mergedMotion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        finalMotion = slot.mergedMotion.res.Get();
        flowBackendUsed = ef.lastBackend;
        flowActive = 1;
    }

    slot.active = true;
    SqvfrVectorsOut res = sqvfr::sized<SqvfrVectorsOut>();
    res.motion = finalMotion;
    res.depth = slot.depthOut.res.Get();
    res.width = w;
    res.height = h;
    res.viewWidth = w;
    res.viewHeight = h;
    res.depthTerms[0] = in.depthTerms[0];
    res.depthTerms[1] = in.depthTerms[1];
    res.fresh = 1;
    res.headRemoved = 0;  // head motion left in (matching ACE DLAA / framegen_d3d12)
    res.jitter[0] = in.jitter[0];
    res.jitter[1] = in.jitter[1];
    res.headBox = in.headBoxOn ? 1 : 0;
    res.motionTexture = finalMotion;
    res.depthTexture = slot.depthOut.res.Get();
    res.volumesLateCalls = -1;
    if (in.volumeCount) {  // (a call without volumes reports as before: every count 0, the late calls -1)
        res.volumesTaken = volumes.taken, res.volumesSkipped = volumes.skipped,
        res.volumesWithBefore = volumes.withBefore;
        res.volumesPaired = volumes.paired, res.volumesJumped = volumes.jumped, res.volumesUnpaired = volumes.unpaired;
        res.volumesNoInverse = volumes.noInverse, res.volumesLateCalls = volumes.lateCalls;
        res.volumesGeneral = volumes.general, res.volumesThroughParent = volumes.throughParent;
    }
    res.flowBackend = flowBackendUsed;
    res.flowActive = flowActive;
    res.flowReplacedPct = -1;
    sqvfr::write_sized(out, res);
    return 1;
}

uint64_t vram_bytes() {
    const uint64_t volumes = d3d12_volumes::live_bytes();  // (the moving volumes' live objects: what a shed frees)
    std::lock_guard guard(gState.lock);
    return gState.totalBytes + volumes;
}

void shed_memory() {
    d3d12_volumes::shed_memory();
    std::lock_guard guard(gState.lock);
    for (int v = 0; v < kViews; ++v)
        for (int p = 0; p < kPurposes; ++p) {
            release_tex(gState, gState.slots[v][p].geomMotion);
            release_tex(gState, gState.slots[v][p].mergedMotion);
            release_tex(gState, gState.slots[v][p].depthOut);
            gState.slots[v][p].active = false;
        }
    for (int e = 0; e < 2; ++e) {
        release_tex(gState, gState.eyeFlow[e].luma[0]);
        release_tex(gState, gState.eyeFlow[e].luma[1]);
        release_tex(gState, gState.eyeFlow[e].flowGrid);
        release_tex(gState, gState.eyeFlow[e].costGrid);
        gState.eyeFlow[e] = EyeFlowState{};
    }
}

void session_ended() {
    d3d12_volumes::session_ended();
    std::lock_guard guard(gState.lock);
    for (int v = 0; v < kViews; ++v)
        for (int p = 0; p < kPurposes; ++p) {
            release_tex(gState, gState.slots[v][p].geomMotion);
            release_tex(gState, gState.slots[v][p].mergedMotion);
            release_tex(gState, gState.slots[v][p].depthOut);
            gState.slots[v][p].active = false;
        }
    for (int e = 0; e < 2; ++e) {
        release_tex(gState, gState.eyeFlow[e].luma[0]);
        release_tex(gState, gState.eyeFlow[e].luma[1]);
        release_tex(gState, gState.eyeFlow[e].flowGrid);
        release_tex(gState, gState.eyeFlow[e].costGrid);
        gState.eyeFlow[e] = EyeFlowState{};
    }
    if (gState.cbUpload && gState.cbMapped) {
        gState.cbUpload->Unmap(0, nullptr);
        gState.cbMapped = nullptr;
    }
    gState.cbUpload.Reset();
    gState.srvHeap.Reset();
    gState.geomPso.Reset();
    gState.lumaPso.Reset();
    gState.flowPso.Reset();
    gState.mergePso.Reset();
    gState.rootSig.Reset();
    gState.device = nullptr;
    gState.queue = nullptr;
    gState.totalBytes = 0;
#if defined(SIM_QVFR_NVOF_D3D12)
    if (gState.nvofa.dll) {
        FreeLibrary(gState.nvofa.dll);
        gState.nvofa.dll = nullptr;
    }
    gState.nvofa = NvofaD3D12{};
#endif
}

// Offline WARP gate: verifies precision at 10 km, headBox protection, focus remap, and hybrid optical flow on a
// synthetic moving textured car + static background + cockpit headBox.
bool selftest_warp() {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return false;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))))
        return false;
    ComPtr<ID3D12Device> dev;
    if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))))
        return false;

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fv = 0;
    const auto flush_and_wait = [&]() {
        if (FAILED(cl->Close()))
            return false;
        ID3D12CommandList* lists[] = {cl.Get()};
        queue->ExecuteCommandLists(1, lists);
        ++fv;
        if (FAILED(queue->Signal(fence.Get(), fv)))
            return false;
        // Until done (a loaded PC's WARP can take seconds): the allocator is never reset under a list in flight.
        while (fence->GetCompletedValue() < fv) {
            if (dev->GetDeviceRemovedReason() != S_OK) return false;
            fence->SetEventOnCompletion(fv, ev);
            WaitForSingleObject(ev, 5000);
        }
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(cl->Reset(alloc.Get(), nullptr));
    };

    constexpr UINT W = 128, H = 128;
    const auto make_upload = [&](UINT64 bytes, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                      nullptr, IID_PPV_ARGS(&out)));
    };
    const auto make_readback = [&](UINT64 bytes, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, IID_PPV_ARGS(&out)));
    };
    const auto make_tex = [&](DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = W;
        rd.Height = H;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, IID_PPV_ARGS(&out)));
    };

    ComPtr<ID3D12Resource> depthTex, colTex, upDepth, upCol, rbMotion;
    const UINT pitch = 512;  // 128 * 4 bytes, 256-byte aligned
    if (!make_tex(DXGI_FORMAT_R32_FLOAT, depthTex) || !make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, colTex) ||
        !make_upload(static_cast<UINT64>(pitch) * H, upDepth) || !make_upload(static_cast<UINT64>(pitch) * H, upCol) ||
        !make_readback(static_cast<UINT64>(pitch) * H, rbMotion)) {
        CloseHandle(ev);
        return false;
    }

    // Reversed infinite depth: d = 0.1 / z.
    // Cockpit (bottom band y >= 96): z = 0.8 m (inside headBox).
    // Moving car box (x in [40..88], y in [32..80]): z = 30 m.
    // Static background: z = 10000 m (10 km).
    {
        uint8_t* p = nullptr;
        D3D12_RANGE none{0, 0};
        upDepth->Map(0, &none, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < H; ++y) {
            auto* row = reinterpret_cast<float*>(p + y * pitch);
            for (UINT x = 0; x < W; ++x) {
                float z = 10000.0f;
                if (y >= 96)
                    z = 0.8f;
                else if (x >= 40 && x < 88 && y >= 32 && y < 80)
                    z = 30.0f;
                row[x] = 0.1f / z;
            }
        }
        upDepth->Unmap(0, nullptr);
    }

    const auto upload_scene = [&](int carShiftX) {
        uint8_t* p = nullptr;
        D3D12_RANGE none{0, 0};
        upCol->Map(0, &none, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < H; ++y) {
            uint8_t* row = p + y * pitch;
            for (UINT x = 0; x < W; ++x) {
                // High-contrast textured static background (checkerboard).
                uint8_t v = (((x / 8) ^ (y / 8)) & 1) ? 180 : 60;
                // Moving textured car shifted by carShiftX relative to frame 0 (non-periodic unique 2D pattern).
                const int cx = static_cast<int>(x) - carShiftX;
                if (y >= 32 && y < 80 && cx >= 40 && cx < 88) {
                    const float fx = static_cast<float>(cx - 40) / 48.0f;
                    const float fy = static_cast<float>(static_cast<int>(y) - 32) / 48.0f;
                    const float pat = 0.25f + 0.35f * fx + 0.20f * fy +
                                      0.20f * std::sin(fx * 11.0f + fy * 7.0f) * std::cos(fy * 13.0f);
                    v = static_cast<uint8_t>(std::clamp(pat * 255.0f, 10.0f, 245.0f));
                }
                row[x * 4 + 0] = v;
                row[x * 4 + 1] = v;
                row[x * 4 + 2] = v;
                row[x * 4 + 3] = 255;
            }
        }
        upCol->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION dst{colTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{upCol.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, pitch};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    };

    // Upload depth once.
    {
        D3D12_TEXTURE_COPY_LOCATION dst{depthTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{upDepth.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, W, H, 1, pitch};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(depthTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b);
    }

    // Simple +Z forward reversed-infinite projection (fov 90 deg: x/z, y/z, z_clip = 0.1, w = z).
    SqvfrVectorsView view = sqvfr::sized<SqvfrVectorsView>();
    view.api = 1;
    view.view = 0;
    view.purpose = SQVFR_VECTORS_FRAMEGEN;
    view.depth = depthTex.Get();
    view.depthState = static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    view.rect[0] = 0, view.rect[1] = 0, view.rect[2] = W, view.rect[3] = H;
    view.depthTerms[0] = 0.0, view.depthTerms[1] = 0.1;
    identity4x4(view.viewMatrix);
    identity4x4(view.viewMatrixBefore);
    std::memset(view.projection, 0, sizeof(view.projection));
    view.projection[0] = 1.0;
    view.projection[5] = 1.0;
    view.projection[11] = 1.0;   // w = +z
    view.projection[14] = 0.1;   // z_clip = 0.1 -> d = 0.1 / z
    std::memcpy(view.projectionBefore, view.projection, sizeof(view.projection));
    view.projectionForward = 1;
    view.headBoxOn = 1;
    view.headBox[0] = 1.5f, view.headBox[1] = 1.5f;
    view.headBox[2] = 1.5f, view.headBox[3] = 1.5f;
    view.headBox[4] = 1.5f, view.headBox[5] = 1.5f;
    view.flowColour = colTex.Get();
    view.flowColourState = static_cast<int32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    view.flowFlags = SQVFR_VECTORS_FLOW_HYBRID;
    view.flowThresholdPx = 1.5f;
    view.flowNearM = 2.5f;
    view.flowFarM = 1000.0f;

    const FlowBackend prevBackend = configured_flow_backend();
    configure_flow_backend(FlowBackend::Compute);

    // Frame 0: car at shift 0 (populates luma history).
    upload_scene(0);
    {
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(colTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b);
    }
    SqvfrVectorsOut out0 = sqvfr::sized<SqvfrVectorsOut>();
    bool ok = make("selftest", cl.Get(), view, &out0) == 1 && out0.flowActive == 0;
    ok = ok && flush_and_wait();

    // Frame 1: car moved +6 px in X (so before - now = -6 px in X).
    {
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(colTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->ResourceBarrier(1, &b);
    }
    upload_scene(6);
    {
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(colTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b);
    }
    SqvfrVectorsOut out1 = sqvfr::sized<SqvfrVectorsOut>();
    ok = ok && make("selftest", cl.Get(), view, &out1) == 1 && out1.flowActive == 1 &&
         out1.flowBackend == SQVFR_VECTORS_FLOW_BACKEND_COMPUTE;

    // Read back motion texture.
    auto* motRes = static_cast<ID3D12Resource*>(out1.motion);
    if (ok && motRes) {
        const D3D12_RESOURCE_BARRIER b0 =
            make_barrier(motRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->ResourceBarrier(1, &b0);
        D3D12_TEXTURE_COPY_LOCATION src{motRes, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION dst{rbMotion.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16_FLOAT, W, H, 1, pitch};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        const D3D12_RESOURCE_BARRIER b1 =
            make_barrier(motRes, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b1);
        ok = flush_and_wait();
    }

    auto half_to_float = [](uint16_t h) -> float {
        const uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
        uint32_t b = 0;
        if (e == 0)
            b = s;
        else if (e == 31)
            b = s | 0x7f800000u | (m << 13);
        else
            b = s | ((e + 112) << 23) | (m << 13);
        float f = 0;
        std::memcpy(&f, &b, 4);
        return f;
    };

    if (ok) {
        uint8_t* p = nullptr;
        D3D12_RANGE rdRange{0, static_cast<SIZE_T>(pitch) * H};
        rbMotion->Map(0, &rdRange, reinterpret_cast<void**>(&p));
        auto sample_vec = [&](UINT x, UINT y) {
            const auto* h2 = reinterpret_cast<const uint16_t*>(p + y * pitch + x * 4);
            return std::pair<float, float>{half_to_float(h2[0]), half_to_float(h2[1])};
        };
        const auto cockpit = sample_vec(64, 110);  // inside headBox -> must be (0, 0)
        const auto bg = sample_vec(16, 16);        // 10 km static background -> must be (0, 0)
        const auto car = sample_vec(64, 56);       // moving car (+6 px) -> before-now = (-6, 0)
        D3D12_RANGE none{0, 0};
        rbMotion->Unmap(0, &none);

        ok = std::fabs(cockpit.first) < 0.05f && std::fabs(cockpit.second) < 0.05f &&
             std::fabs(bg.first) < 0.05f && std::fabs(bg.second) < 0.05f &&
             std::fabs(car.first - (-6.0f)) < 1.5f && std::fabs(car.second) < 1.5f;
        if (!ok)
            std::fprintf(stderr, "d3d12_vectors selftest_warp: cockpit=(%.2f,%.2f) bg=(%.2f,%.2f) car=(%.2f,%.2f)\n",
                         cockpit.first, cockpit.second, bg.first, bg.second, car.first, car.second);
    }

    configure_flow_backend(prevBackend);
    session_ended();
    CloseHandle(ev);
    return ok;
}

}  // namespace simqvfr::d3d12_vectors
