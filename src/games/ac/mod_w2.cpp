// Assetto Corsa's mod: W2 (mod_w2_logic.h), the focus view drawn into the room beside each eye by W1's doubling with the
// focus view's camera, its final picture made by a colour transfer of the eye's own post, and the four views handed to
// the core's compositor (qvfr_views_atlas_rects + qvfr_take_frame). Built with the SDK alone.
//
// The frame, on the game's render thread:
//  - the frame's start (w2_frame_begin): each tracker eye's geometry: the view it is (the eye order seen in
//    OpenComposite's copies of the eyes' finals into its swapchain images), that view's edges (qvfr_note_views), the
//    focus box's (fixed on the view axis, or the core's centre with ac_w2_follow), the focus picture's rectangle on the
//    eye, the focus viewport in the room, the twins' remap and the pixel-position remap;
//  - each eye's start (its depth clear): the remap and the pixel remap written to W2's constant buffers, bound by W1's
//    doubled draws (w1_before) with the focus viewport as viewport 1 and the game's scissor mapped onto it;
//  - each eye's scene end (its post's first draw): the room's scene colour resolved into a texture of the focus view's
//    size, and the eye's own scene colour over the focus rectangle into one of its size (the transfer's "before"); the
//    self-check of the room against the eye before any post on the check frames;
//  - xrEndFrame (the core's compose, on the same thread): the record (qvfr_take_frame), then the atlas
//    (qvfr_views_atlas_rects): each eye's submitted image copied in, the transfer fitted between the eye's "before" and its
//    final over the focus rectangle (a compute pass of 64 log2 bins a channel, the curve, a 16 x 16 residual), applied to
//    the room's resolved colour into the focus picture, copied in; the self-check of the focus picture against the eye's
//    final on the check frames; ac_save's pictures on the ac_probe_at frames.
// All of W2's own GPU work is recorded on W0's deferred context and executed with the game's state restored.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "mod.hpp"
#include "mod_multi_view.hpp"

namespace acmod {

namespace {

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

constexpr size_t kW2Sources = 8;  // the submitted images whose source W2 keeps (a swapchain of 3 or 4 per eye)

double w2_ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

constexpr const char* kFocusTag[2] = {"ac W2 focus picture vs the eye's final, view 0",
                                      "ac W2 focus picture vs the eye's final, view 1"};
constexpr const char* kSceneTag[2] = {"ac W2 room vs the eye's scene colour, eye 0",
                                      "ac W2 room vs the eye's scene colour, eye 1"};
// The fit's words: the mean fit's sums (3 x 64) and counts (3 x 64) at the start; the low-quantile fit's
// (mod_w2_logic.h w2_accumulate's layout) over the whole buffer.
constexpr uint32_t kAccWords = kW2QAccWords;
static_assert(kAccWords >= 384, "the mean fit's words");
// The shaders' constants for the low-quantile fit (QUANT, POSTL, PRES, PREBASE below).
static_assert(kW2Quantile == 0.25f && kW2PostLevels == 64 && kW2PreSubs == 16 && kW2QPreBase == 24576 && kW2Bins == 64,
              "kW2Shaders' low-quantile constants");

// The transfer's shaders (the bins and the fill as mod_w2_logic.h's reference: Fit/Curve its mean fit, FitQ/CurveQ its
// low-quantile fit).
constexpr char kW2Shaders[] = R"(
#define LMIN (-14.0)
#define LMAX (8.0)
#define BINS 64
cbuffer K : register(b0) {
    int4 src;     // Resolve: the source pixel offset; Fit/Residual: the eye's final's offset in the atlas
    int4 region;  // Fit/Residual: the focus rectangle's size on the eye (the "before" at 0,0); Apply: the focus size
    float4 grid;  // Apply: a focus pixel's grid coordinate = p * grid.xy + grid.zw (the residual's cells)
    float4 misc;  // Apply: x the residual's strength; Curve/CurveQ: y 1 the curves made non-decreasing (ac_w2_monotone);
                  // Upscale: the destination's x, y, width, height
};
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
// The scene colour's samples averaged at the pixel moved by src.xy.
Texture2DMS<float4> ms : register(t0);
float4 Resolve(float4 p : SV_Position) : SV_Target {
    uint w, h, n;
    ms.GetDimensions(w, h, n);
    int2 q = int2(p.xy) + src.xy;
    float4 c = 0;
    for (uint s = 0; s < n; ++s)
        c += ms.Load(q, s);
    return c / max(n, 1u);
}
uint BinOf(float v) {
    float t = (log2(max(v, 1e-7)) - LMIN) / (LMAX - LMIN) * BINS;
    return (uint)clamp(floor(t), 0, BINS - 1);
}
Texture2D<float4> pre : register(t0);
Texture2D<float4> post : register(t1);
RWByteAddressBuffer acc : register(u0);
groupshared uint gs[384];
[numthreads(16, 16, 1)]
void Fit(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    for (uint i = gi; i < 384; i += 256)
        gs[i] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < (uint)region.x && id.y < (uint)region.y) {
        float3 c = pre.Load(int3(id.xy, 0)).rgb;
        float3 o = saturate(post.Load(int3(int2(id.xy) + src.xy, 0)).rgb);
        [unroll] for (uint ch = 0; ch < 3; ++ch) {
            uint b = BinOf(c[ch]), was;
            InterlockedAdd(gs[ch * BINS + b], (uint)(o[ch] * 1024.0 + 0.5), was);
            InterlockedAdd(gs[192 + ch * BINS + b], 1, was);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint j = gi; j < 384; j += 256)
        if (gs[j]) {
            uint was;
            acc.InterlockedAdd(j * 4, gs[j], was);
        }
}
ByteAddressBuffer sums : register(t0);
RWBuffer<float> curveOut : register(u0);
groupshared float gy[BINS];
groupshared uint gok[BINS];
[numthreads(64, 1, 1)]
void Curve(uint3 gid : SV_GroupID, uint b : SV_GroupIndex) {
    uint ch = gid.x;
    uint s = sums.Load((ch * BINS + b) * 4), n = sums.Load((192 + ch * BINS + b) * 4);
    gok[b] = n >= 4 ? 1 : 0;
    gy[b] = n >= 4 ? (float)s / ((float)n * 1024.0) : 0;
    GroupMemoryBarrierWithGroupSync();
    float y = gy[b];
    if (!gok[b]) {
        int l = (int)b - 1, r = (int)b + 1;
        while (l >= 0 && !gok[l]) --l;
        while (r < BINS && !gok[r]) ++r;
        if (l >= 0 && r < BINS) y = gy[l] + (gy[r] - gy[l]) * (float)((int)b - l) / (float)(r - l);
        else if (l >= 0) y = gy[l];
        else if (r < BINS) y = gy[r];
        else y = saturate(exp2(LMIN + (b + 0.5) * (LMAX - LMIN) / BINS));
    }
    gv[b] = y;
    GroupMemoryBarrierWithGroupSync();
    if (b == 0 && misc.y > 0.5)
        Isotonic();
    GroupMemoryBarrierWithGroupSync();
    curveOut[ch * BINS + b] = gv[b];
}
// The low-quantile fit (ac_w2_fit 1): per channel, bin and level of 4 8-bit steps a count and the sum of the values'
// offsets in the level; per channel, bin and sixteenth of the bin a count. A group: 64 x 64 pixels (each thread 16,
// keyed once: bin, sixteenth and 8-bit value a channel), one channel at a time in groupshared (a count of at most 4096
// in the low 16 bits, the offsets' sum, at most 12288, in the high 16): the clear and the flush shared by 4096 pixels.
#define QUANT 0.25
#define POSTL 64
#define PRES 16
#define PREBASE 24576
groupshared uint gq[BINS * POSTL + BINS * PRES];
[numthreads(16, 16, 1)]
void FitQ(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    uint key[48];  // pixel k, channel ch at k * 3 + ch: bin | sixteenth << 6 | value << 10; ~0: outside
    [unroll] for (uint k = 0; k < 16; ++k) {
        int2 p = int2(gid.xy * 64 + gt.xy + 16 * uint2(k & 3, k >> 2));
        bool inside = p.x < region.x && p.y < region.y;
        float3 c = inside ? pre.Load(int3(p, 0)).rgb : 0;
        uint3 o = inside ? (uint3)(saturate(post.Load(int3(p + src.xy, 0)).rgb) * 255.0 + 0.5) : 0;
        [unroll] for (uint ch = 0; ch < 3; ++ch) {
            float t = (log2(max(c[ch], 1e-7)) - LMIN) / (LMAX - LMIN) * BINS;
            uint b = (uint)clamp(floor(t), 0, BINS - 1);
            uint s = (uint)clamp(floor((t - b) * PRES), 0, PRES - 1);
            key[k * 3 + ch] = inside ? (b | (s << 6) | (o[ch] << 10)) : 0xffffffff;
        }
    }
    [unroll] for (uint ch = 0; ch < 3; ++ch) {
        for (uint i = gi; i < BINS * (POSTL + PRES); i += 256)
            gq[i] = 0;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint j = 0; j < 16; ++j) {
            uint e = key[j * 3 + ch], was;
            if (e != 0xffffffff) {
                uint b = e & 63, s = (e >> 6) & 15, q = e >> 10;
                InterlockedAdd(gq[b * POSTL + (q >> 2)], 1 + ((q & 3) << 16), was);
                InterlockedAdd(gq[BINS * POSTL + b * PRES + s], 1, was);
            }
        }
        GroupMemoryBarrierWithGroupSync();
        for (uint m = gi; m < BINS * (POSTL + PRES); m += 256) {
            uint v = gq[m], was;
            if (!v)
                continue;
            if (m < BINS * POSTL) {
                uint at = (ch * BINS * POSTL + m) * 2;
                acc.InterlockedAdd(at * 4, v & 0xffff, was);
                if (v >> 16)
                    acc.InterlockedAdd((at + 1) * 4, v >> 16, was);
            } else {
                acc.InterlockedAdd((PREBASE + ch * BINS * PRES + (m - BINS * POSTL)) * 4, v, was);
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
}
// The value (8-bit steps) at share f of level l's pixels (mod_w2_logic.h w2_in_level).
float InLevel(uint l, float meanOff, float f, bool spread) {
    float m = 4.0 * l + meanOff;
    if (spread) {
        float h = min(m - (4.0 * l - 0.5), (4.0 * l + 3.5) - m);
        return m - h + 2 * h * f;
    }
    float lo = floor(m), wLo = 1 - (m - lo);
    return f < wLo ? lo - 0.5 + f / wLo : lo + 0.5 + (f - wLo) / (1 - wLo);
}
groupshared float gx[BINS];
[numthreads(64, 1, 1)]
void CurveQ(uint3 gid : SV_GroupID, uint b : SV_GroupIndex) {
    uint ch = gid.x;
    uint base = (ch * BINS + b) * POSTL * 2;
    uint n = 0;
    for (uint l = 0; l < POSTL; ++l)
        n += sums.Load((base + l * 2) * 4);
    bool ok = n >= 4;
    float x = b + 0.5, y = 0;
    if (ok) {
        float target = QUANT * n, cum = 0;
        for (uint l = 0; l < POSTL; ++l) {
            float k = (float)sums.Load((base + l * 2) * 4);
            if (k == 0)
                continue;
            if (cum + k > target) {
                bool spread = (l > 0 && sums.Load((base + (l - 1) * 2) * 4) != 0) ||
                              (l + 1 < POSTL && sums.Load((base + (l + 1) * 2) * 4) != 0);
                y = InLevel(l, (float)sums.Load((base + l * 2 + 1) * 4) / k, (target - cum) / k, spread) / 255.0;
                break;
            }
            cum += k;
        }
        uint pb = PREBASE + (ch * BINS + b) * PRES;
        cum = 0;
        for (uint s = 0; s < PRES; ++s) {
            float k = (float)sums.Load((pb + s) * 4);
            if (k == 0)
                continue;
            if (cum + k > target) {
                x = b + (s + (target - cum) / k) / PRES;
                break;
            }
            cum += k;
        }
    }
    gx[b] = x;
    gy[b] = y;
    gok[b] = ok ? 1 : 0;
    GroupMemoryBarrierWithGroupSync();
    float centre = b + 0.5;
    int lo = -1, hi = -1;
    if (ok) {
        if (x <= centre) lo = (int)b;
        else hi = (int)b;
    }
    for (int i = (int)b - 1; lo < 0 && i >= 0; --i)
        if (gok[i]) lo = i;
    for (int j = (int)b + 1; hi < 0 && j < BINS; ++j)
        if (gok[j]) hi = j;
    float v;
    if (lo >= 0 && hi >= 0) v = gy[lo] + (gy[hi] - gy[lo]) * (centre - gx[lo]) / (gx[hi] - gx[lo]);
    else if (lo >= 0) v = gy[lo];
    else if (hi >= 0) v = gy[hi];
    else v = saturate(exp2(LMIN + centre * (LMAX - LMIN) / BINS));
    gv[b] = v;
    GroupMemoryBarrierWithGroupSync();
    if (b == 0 && misc.y > 0.5)
        Isotonic();
    GroupMemoryBarrierWithGroupSync();
    curveOut[ch * BINS + b] = gv[b];
}
Buffer<float> curve : register(t2);
float CurveAt(uint ch, float v) {
    float t = (log2(max(v, 1e-7)) - LMIN) / (LMAX - LMIN) * BINS - 0.5;
    t = clamp(t, 0, BINS - 1);
    uint i0 = min((uint)floor(t), BINS - 2);
    float f = t - i0;
    return lerp(curve[ch * BINS + i0], curve[ch * BINS + i0 + 1], f);
}
float3 Curve3(float3 c) { return float3(CurveAt(0, c.r), CurveAt(1, c.g), CurveAt(2, c.b)); }
RWBuffer<float4> residOut : register(u0);
groupshared float4 gsum[256];
[numthreads(256, 1, 1)]
void Residual(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    uint x0 = gid.x * (uint)region.x / 16, x1 = (gid.x + 1) * (uint)region.x / 16;
    uint y0 = gid.y * (uint)region.y / 16, y1 = (gid.y + 1) * (uint)region.y / 16;
    uint cw = max(x1 - x0, 1u), n = (x1 - x0) * (y1 - y0);
    float4 a = 0;
    for (uint k = gi; k < n; k += 256) {
        int2 p = int2(x0 + k % cw, y0 + k / cw);
        float3 c = pre.Load(int3(p, 0)).rgb;
        float3 o = saturate(post.Load(int3(p + src.xy, 0)).rgb);
        a += float4(o - Curve3(c), 1);
    }
    gsum[gi] = a;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128; s > 0; s >>= 1) {
        if (gi < s)
            gsum[gi] += gsum[gi + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0)
        residOut[gid.y * 16 + gid.x] = gsum[0].w > 0 ? float4(gsum[0].xyz / gsum[0].w, 1) : float4(0, 0, 0, 0);
}
Texture2D<float4> focusPre : register(t0);
Buffer<float4> resid : register(t3);
float4 Apply(float4 p : SV_Position) : SV_Target {
    float3 y = Curve3(focusPre.Load(int3(int2(p.xy), 0)).rgb);
    float2 g = clamp(p.xy * grid.xy + grid.zw, 0, 15);
    int2 i0 = min(int2(floor(g)), 14);
    float2 f = g - i0;
    float3 r00 = resid[i0.y * 16 + i0.x].rgb, r10 = resid[i0.y * 16 + i0.x + 1].rgb;
    float3 r01 = resid[(i0.y + 1) * 16 + i0.x].rgb, r11 = resid[(i0.y + 1) * 16 + i0.x + 1].rgb;
    float3 r = lerp(lerp(r00, r10, f.x), lerp(r01, r11, f.x), f.y);
    return float4(saturate(y + r * misc.x), 1);
}
Texture2D<float4> crop : register(t0);
SamplerState lin : register(s0);
float4 Upscale(float4 p : SV_Position) : SV_Target {
    float2 uv = (p.xy - misc.xy) / misc.zw;
    return float4(crop.SampleLevel(lin, uv, 0).rgb, 1);
}
)";

// W3's measure (mod_w3_logic.h W3Cell): each grid cell, kW3Cell x kW3Cell eye pixels, A the eye's picture averaged there,
// B the focus picture's over the same part of the screen (bilinear taps, `taps` a side), each as displayed (8-bit
// pictures as stored; HDR scene colour tone mapped x / (1 + x) and sRGB-encoded after the average); A at x, B at gw + x.
constexpr char kW3Shaders[] = R"(
cbuffer M : register(b0) {
    int4 grid;     // the grid's origin on the eye (pixels), its width and height in cells
    int4 amap;     // A's texel = eye pixel + amap.xy; amap.z the cell's size; amap.w 1: tone map (HDR)
    int4 abounds;  // A valid over eye pixels x0, y0, x1, y1
    float4 f;      // the focus rectangle on the eye: x, y, width, height
    float4 taps;   // x: B's taps a side; yz: B's uv shift (0.9.13: the scene compare's jitter difference)
};
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
SamplerState lin : register(s0);
RWTexture2D<float4> outGrid : register(u0);
// Each tap in linear light (0.9.0): an 8-bit picture's stored values decoded (sRGB), the HDR scene colour as it is;
// averaged; then encoded for the cell (the 8-bit pictures sRGB again; the HDR x / (1 + x), sRGB).
float3 Dec(float3 c) {
    if (amap.w != 0) return c;
    c = saturate(c);
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}
float3 Enc(float3 c) {
    c = max(c, 0);
    if (amap.w != 0) c = c / (1 + c);
    c = saturate(c);
    return saturate(c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055);
}
[numthreads(8, 8, 1)]
void Measure(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.z || id.y >= (uint)grid.w) return;
    int L = amap.z;
    int2 p0 = grid.xy + int2(id.xy) * L;
    bool av = all(p0 >= abounds.xy) && all(p0 + L <= abounds.zw);
    float3 a = 0;
    if (av) {
        for (int y = 0; y < L; ++y)
            for (int x = 0; x < L; ++x)
                a += Dec(A.Load(int3(p0 + int2(x, y) + amap.xy, 0)).rgb);
        a = Enc(a / (L * L));
    }
    float2 e0 = p0, e1 = p0 + L;
    bool bv = all(e0 >= f.xy - 1e-3) && all(e1 <= f.xy + f.zw + 1e-3);
    float3 b = 0;
    if (bv) {
        int n = (int)taps.x;
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                float2 e = e0 + (float2(i, j) + 0.5) / n * L;
                b += Dec(B.SampleLevel(lin, (e - f.xy) / f.zw + taps.yz, 0).rgb);
            }
        b = Enc(b / (n * n));
    }
    outGrid[id.xy] = float4(a, av ? 1 : 0);
    outGrid[uint2(id.x + grid.z, id.y)] = float4(b, bv ? 1 : 0);
}
)";

struct W3K {
    int32_t grid[4];
    int32_t amap[4];
    int32_t abounds[4];
    float f[4];
    float taps[4];
};
static_assert(sizeof(W3K) == 80, "five rows");

constexpr int32_t kW3Margin = 16;  // eye pixels round the focus rectangle the focus measure's grid takes in (the seam)

struct W2K {
    int32_t src[4];
    int32_t region[4];
    float grid[4];
    float misc[4];
};
static_assert(sizeof(W2K) == 64, "four rows");

bool w2_compile(const char* entry, const char* profile, ID3DBlob** out) {
    ID3DBlob* errors = nullptr;
    static const std::string source = std::string(kW2IsotonicHlsl) + kW2Shaders;  // (Curve's and CurveQ's Isotonic)
    const HRESULT hr =
        D3DCompile(source.data(), source.size(), "ac_w2", nullptr, nullptr, entry, profile, 0, 0, out, &errors);
    drop(errors);
    return SUCCEEDED(hr) && *out;
}

// The eye images' family: their typeless format and the UNORM view W2 reads and writes them with (raw stored values:
// the transfer maps into whatever encoding the game's final has). Unknown: DXGI_FORMAT_UNKNOWN.
void eye_family(DXGI_FORMAT f, DXGI_FORMAT& typeless, DXGI_FORMAT& unorm) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            typeless = DXGI_FORMAT_R8G8B8A8_TYPELESS;
            unorm = DXGI_FORMAT_R8G8B8A8_UNORM;
            return;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            typeless = DXGI_FORMAT_B8G8R8A8_TYPELESS;
            unorm = DXGI_FORMAT_B8G8R8A8_UNORM;
            return;
        default: typeless = unorm = DXGI_FORMAT_UNKNOWN;
    }
}

// A colour texture's shader-readable format (a typeless one's float or UNORM view).
DXGI_FORMAT colour_read_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        default: return f;
    }
}

uint64_t w2_service_count(const SqvfrHost* h, int32_t what) {
    return h && h->size >= offsetof(SqvfrHost, multi_view_shaders_count) + sizeof(void*) && h->multi_view_shaders_count
               ? h->multi_view_shaders_count(what)
               : 0;
}

}  // namespace

// ---- From the core's threads ----

void W0::w2_start(double fx, double fy) {
    std::lock_guard<std::mutex> guard(w2Mutex_);
    w2Fx_ = fx > 0 ? fx : 0;
    w2Fy_ = fy > 0 ? fy : w2Fx_;
}

void W0::w2_note_views(const SqvfrView* views, uint32_t count) {
    if (!w2Settings_.on || !views || count < 2)
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    for (uint32_t v = 0; v < 2; ++v) {
        const float* a = views[v].fov;
        const float tan[4] = {std::tan(a[0]), std::tan(a[1]), std::tan(a[2]), std::tan(a[3])};
        std::memcpy(w2ViewTan_[v], tan, sizeof(tan));
    }
    w2ViewsKnown_ = true;
}

void W0::w2_set_gaze(const float (&tan)[2][2], const int32_t (&valid)[2], bool sample) {
    if (!w2Settings_.on)
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    for (int e = 0; e < 2; ++e)
        if (valid[e] && std::isfinite(tan[e][0]) && std::isfinite(tan[e][1])) {
            w2Gaze_[e][0] = tan[e][0];
            w2Gaze_[e][1] = tan[e][1];
            w2GazeValid_[e] = true;
        }
    w2GazeSample_ = sample;
    ++w3GazeSeq_;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    w3LocateQpc_ = now.QuadPart;  // (0.8.1: the box's latency)
}

void W0::w3_set_box(double fx, double fy) {
    if (!w2Settings_.on || !w3Settings_.on || !(fx > 0))
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    w2Fx_ = fx;
    w2Fy_ = fy > 0 ? fy : fx;
}

void W0::w3_set_focus_scales(double focus, double focusHeight) {
    if (!w2Settings_.on || !w3Settings_.on || !(focus > 0))
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    w3Focus_ = focus;
    w3FocusH_ = focusHeight > 0 ? focusHeight : focus;
}

void W0::w3_set_live_switches(int follow, long long residualPercent) {
    std::lock_guard<std::mutex> guard(w2Mutex_);
    if (follow >= 0)
        w3Follow_ = follow != 0;
    if (residualPercent >= 0)
        w3Residual_ = static_cast<uint32_t>(std::min<long long>(residualPercent, W2Settings::kMaxResidualPercent));
}

void W0::w2_set_aim(const float (&tan)[2], bool valid) {
    if (!w2Settings_.on)
        return;
    std::lock_guard<std::mutex> guard(w2Mutex_);
    w2Aim_[0] = tan[0];
    w2Aim_[1] = tan[1];
    w2AimValid_ = valid;
}

double W0::w2_fixation_m() {
    if (!w2Settings_.on)
        return 0.0;
    bool follow = w2Settings_.follow;
    if (w3Settings_.on) {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        follow = w3Follow_;
    }
    return follow ? w2Fixation_.metres() : 0.0;
}

int32_t W0::w2_multi_view() const {
    if (!w2Settings_.on || !w2c_.composed)
        return SQVFR_MULTI_VIEW_NONE;
    return w1Nvidia_ ? SQVFR_MULTI_VIEW_NVIDIA : SQVFR_MULTI_VIEW_SOFTWARE;
}

// ---- The session ----

void W0::w2_session_start() {
    w2c_ = W2Counts();
    w2Focus_ = w2Scene_ = W2Compares();
    w2VerdictSaid_ = w2ThreadSaid_ = w2OrderSaid_ = w2FormatSaid_ = w2FitSaid_ = w2GeometrySaid_ = false;
    w2ProjectionSaid_ = false;
    w2ProjectionMatch_ = 0;
    w2CropKept_ = w2CropApart_ = 0;
    w2CropKeepSaid_ = false;
    w2CropCheck_ = 0;
    w2CropCheckW_ = w2CropCheckH_ = w2CropCheckOx_ = w2CropCheckOy_ = 0;
    w2ViewOfEye_[0] = 0;
    w2ViewOfEye_[1] = 1;
    w2OrderSeen_ = false;
    w2Known_.clear();
    w2FinalOf_[0] = w2FinalOf_[1] = nullptr;
    w2_sources_clear();
    w2HeldMode_ = w2Settings_.eyeSource == 2;
    w2EyeSourceSaid_ = 0;
    for (W2Snap& s : w2Snap_)
        s = W2Snap();
    for (W2Eye& g : w2Frame_)
        g = W2Eye();
    w2Pending_ = w2Reuse_ = w2HaveRecord_ = false;
    w2ComposedFrame_ = UINT64_MAX;
    w2Refused_.clear();
    w2Census_ = W2Census();
    w2CensusSince_ = W2Census();
    w2Pass_ = W2Pass();
    w2PassesSaid_.clear();
    if (!w2Settings_.on)
        w4_session_start();  // (says nothing with ac_w4 off; with it on, that W2 is off)
    w3c_ = W3Counts();
    w3FocusC_ = w3SceneC_ = W3Compares();
    w3HavePrev_ = w3HavePrevFrame_ = false;
    w3GazeSeqAtFrame_ = UINT64_MAX;
    w3Latency_ = W3Latency();
    w3SeqAtTake_ = 0;
    w3SeqAtEye0_ = w3SeqAtEye1_ = w3EyeFrame_ = UINT64_MAX;
    w3TakeQpc_ = w3BoxLocateQpc_ = 0;
    w3Size_ = W3Focus();
    w3LastW_ = w3LastH_ = 0;
    w3ClampSaid_.clear();
    w3LiveSaid_ = false;
    w3DrawnValid_[0] = w3DrawnValid_[1] = false;
    if (!w2Settings_.on)
        return;
    if (w3Settings_.on) {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        if (!(w3Focus_ > 0) && layoutKnown_) {  // the launch's until the menu changes it
            w3Focus_ = layout_.focus;
            w3FocusH_ = layout_.focusHeight > 0 ? layout_.focusHeight : layout_.focus;
        }
    }
    D3D_FEATURE_LEVEL level = device_ ? device_->GetFeatureLevel() : D3D_FEATURE_LEVEL_10_0;
    w2Capable_ = level >= D3D_FEATURE_LEVEL_11_0;
    const W2Rect fv = w2_focus_viewport(offeredW_.load(), room_.focusW, room_.focusH);
    log(printf_string(
        "W2 on (ac_w2 1, session %u): W1's second view of every scene draw now draws the FOCUS VIEW (the eye's camera, its "
        "projection narrowed to the focus box by the twins' remap) into the room: viewport %g,%g %gx%g (the focus view "
        "%ux%u: ceil(the native eye x focus_percent x focus_density), from the launch's layout; the room %u wide, %u taller; "
        "the box %.3f x %.3f of each eye's tangents, %s); its final picture a colour transfer of the eye's own post (64 "
        "log2 bins a channel fitted on the focus rectangle each frame, %s, a 16 x 16 residual at %u%%); the four views "
        "handed "
        "to the core's compositor (an atlas of the mod's own and the record of the tangents drawn with); %s; A/B frames "
        "without the focus view %s",
        sessions_, fv.x, fv.y, fv.w, fv.h, room_.focusW, room_.focusH, room_.width, room_.height, w2Fx_, w2Fy_,
        w2Settings_.follow ? "where the core puts it (ac_w2_follow 1: converged by the scene depth; on the gaze with eye "
                             "tracking)"
                           : "centred on each eye's view axis (fixed, parallel: ac_w2_follow 0)",
        (std::string(w2Settings_.lowQuantile ? "the curve each bin's 25th percentile (ac_w2_fit 1: glow-robust)"
                                             : "the curve each bin's mean (ac_w2_fit 0)") +
         (w2Settings_.monotone ? ", each channel's curve made non-decreasing (ac_w2_monotone 1: a brighter colour never "
                                 "comes out darker)"
                               : ", the curves as fitted (ac_w2_monotone 0)"))
            .c_str(),
        w2Settings_.residualPercent,
        w2Capable_ ? "compute shaders available (feature level 11+)"
                   : "NO compute shaders (feature level under 11): nothing composed, the eyes as stock",
        w2Settings_.ab ? "every 600th frame (its focus picture the frame before's)" : "none (ac_w2_ab 0)"));
    if ((w2Settings_.follow || w3Settings_.on) && device_)
        w2Fixation_.start(host_, device_, "ac fixation");
    if (w3Settings_.on) {
        bool follow;
        uint32_t residual;
        double focus, focusH;
        {
            std::lock_guard<std::mutex> guard(w2Mutex_);
            follow = w3Follow_;
            residual = w3Residual_;
            focus = w3Focus_;
            focusH = w3FocusH_;
        }
        log(printf_string(
            "W3 on (ac_w3 1, session %u): the box taken once a frame before the first eye's scene part (the core's latest "
            "xrLocateViews: the gaze with eye tracking, else its centre; converged by the scene depth through the SDK's "
            "fixation reader) and used for both eyes and the frame's record; ac_w3_follow %d (live), ac_w2_residual %u%% "
            "(live); the focus view's size live from the headset menu (now %.3f x %.3f of the native eye) inside the room "
            "%ux%u (up to %ux%u); W3's compares every %u scene frames (%ux%u-pixel cells at the eye's density, 8-bit "
            "steps; focus picture mean <= %.1f and 95th percentile <= %.1f beyond detail, seam <= %.1f, rim offset <= %.1f; scene "
            "colour mean <= %.1f, 95th percentile <= %.1f), W2's numbers kept for reference",
            sessions_, follow ? 1 : 0, residual, focus, focusH, room_.width, room_.height, w3Room_.maxFocusW,
            w3Room_.maxFocusH, w2Settings_.compareEvery, kW3Cell, kW3Cell, kW3FocusMean, kW3FocusP95, kW3Seam,
            kW3RimOffset, kW3SceneMean, kW3SceneP95));
    }
    w4_session_start();
}

void W0::w2_release() {
    w2Fixation_.stop();
    drop(w2RemapCb_);
    drop(w2RemapDrawCb_);
    drop(w2PixelCb_);
    drop(w2Vs_);
    drop(w2ResolvePs_);
    drop(w2ApplyPs_);
    drop(w2UpscalePs_);
    drop(w2FitCs_);
    drop(w2CurveCs_);
    drop(w2FitQCs_);
    drop(w2CurveQCs_);
    drop(w2ResidualCs_);
    drop(w2K_);
    drop(w2Sampler_);
    drop(w2Acc_);
    drop(w2AccUav_);
    drop(w2AccSrv_);
    drop(w2Curve_);
    drop(w2CurveUav_);
    drop(w2CurveSrv_);
    drop(w2Resid_);
    drop(w2ResidUav_);
    drop(w2ResidSrv_);
    drop(w2SceneSrv_);
    w2SceneSrvOf_ = nullptr;
    for (int i = 0; i < 2; ++i) {
        for (W2Tex* t : {&w2FocusPre_[i], &w2EyePre_[i], &w2FocusFinal_[i], &w2EyeCrop_[i]}) {
            drop(t->srv);
            drop(t->rtv);
            drop(t->tex);
            *t = W2Tex();
        }
    }
    for (W2Tex* t : {&w2Composite_, &w2EyeFull_}) {
        drop(t->srv);
        drop(t->rtv);
        drop(t->tex);
        *t = W2Tex();
    }
    drop(w2AtlasPostSrv_);
    drop(w2Atlas_);
    w2_sources_clear();
    w2AtlasDesc_ = W2Atlas();
    w2AtlasCell_[0] = w2AtlasCell_[1] = 0;
    w2AtlasFormat_ = 0;
    w2ToolsTried_ = w2ToolsOk_ = false;
    w2Pending_ = w2Reuse_ = false;
    drop(w3MeasureCs_);
    drop(w3K_);
    w4_release();  // (before W3's reads: it drops their saves' copies)
    for (W3Read& r : w3Reads_) {
        drop(r.out);
        drop(r.staging);
    }
    w3Reads_.clear();
    w3ToolsTried_ = w3ToolsOk_ = false;
}

void W0::w2_session_end() {
    if (!w2Settings_.on)
        return;
    w2_pass_done();
    if (w2c_.frames && settings_.checks)
        log(w2_census_text(w2Census_, w2c_.frames, "the session"));
    if (settings_.checks && w2c_.frames && (w2c_.composed || w2c_.notComposed)) {
        bool pass = false;
        log((w3Settings_.on ? w3_verdict(w3_tally(), pass) : w2_verdict(w2_tally(), pass)) + " [at the session's end]");
    }
    if (w3Settings_.on && w2c_.frames)
        log("W3: " + w3_latency_text(w3Latency_) + " [at the session's end]");
    if (w2c_.frames && w2_crop_on())
        log(printf_string("crop (session %u): the launch's crop keeping %.3f x %.3f of the eye; focus boxes kept inside "
                          "the cropped view in %llu of %llu frames (%llu with the eyes moved apart); the last crop check "
                          "%s [at the session's end]",
                          sessions_, layout_.cropWidth, layout_.cropHeight, static_cast<unsigned long long>(w2CropKept_),
                          static_cast<unsigned long long>(w2c_.frames), static_cast<unsigned long long>(w2CropApart_),
                          w2CropCheck_ == 1 ? "PASS" : w2CropCheck_ == 2 ? "FAIL" : "not made (ac_checks 0, or no cbCamera read)"));
    w4_session_end();
    w2_release();
}

// ---- The frame ----

void W0::w2_frame_begin(ID3D11DeviceContext* context) {
    if (!w2Settings_.on)
        return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    w2_pass_done();
    if (!quiet_)
        w2_collect(context);
    w4_frame_begin();
    if (w2Settings_.follow || w3Settings_.on)
        w2Fixation_.frame_end();
    ++w2c_.frames;
    ++w2Since_.frames;
    if (w3Settings_.on)
        if (!quiet_)
            w3_read(context, false);
    w2_take_box(false);
    w2_projection_check();
    w2_crop_check();
    const double ms = w2_ms_since(t0);
    w2c_.cpuMs += ms;
    w2Since_.cpuMs += ms;
}

// The frame's box (W3: the core's latest locate) and each tracker eye's geometry from it: at the frame's start, and with
// ac_w3_box_at_eye again at the first eye's scene start when a newer locate came (`again`: the frame's counters as at
// the first take; nothing drawn with the first take yet).
void W0::w2_take_box(bool again) {
    float tan[2][4] = {}, centre[2][2] = {};
    int64_t locateQpc = 0;
    bool known, follow = w2Settings_.follow, sample = false, centred = false;
    double fx, fy, focus = 0, focusH = 0;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        if (w3Settings_.on)
            follow = w3Follow_;
        known = w2ViewsKnown_;
        std::memcpy(tan, w2ViewTan_, sizeof(tan));
        for (int e = 0; e < 2; ++e)
            if (follow && w2GazeValid_[e]) {
                centre[e][0] = w2Gaze_[e][0];
                centre[e][1] = w2Gaze_[e][1];
                centred = true;
            }
        sample = w2GazeSample_;
        fx = w2Fx_;
        fy = w2Fy_;
        focus = w3Focus_;
        focusH = w3FocusH_;
        seq = w3GazeSeq_;
        locateQpc = w3LocateQpc_;
    }
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    uint32_t fw = room_.focusW, fh = room_.focusH;
    if (w3Settings_.on && w3RoomSet_ && focus > 0) {
        // The focus view's size live: the native eye x the menu's focus scales, inside the room.
        const W3Focus s = w3_focus_size(w3Room_.nativeW, w3Room_.nativeH, focus, focusH, w3Room_.maxFocusW,
                                        w3Room_.maxFocusH);
        fw = s.w;
        fh = s.h;
        if (s.w != w3LastW_ || s.h != w3LastH_) {
            if (w3LastW_)
                ++w3c_.sizeChanges;
            log(printf_string("W3 (session %u, frame %llu): the focus view %ux%u%s (asked %ux%u: %.3f x %.3f of the native "
                              "eye %.0fx%.0f)",
                              sessions_, static_cast<unsigned long long>(current_), s.w, s.h,
                              w3LastW_ ? printf_string(", was %ux%u (a live size change)", w3LastW_, w3LastH_).c_str() : "",
                              s.wantW, s.wantH, focus, focusH, w3Room_.nativeW, w3Room_.nativeH));
            w3LastW_ = s.w;
            w3LastH_ = s.h;
        }
        if (s.clamped) {
            ++w3c_.clamps;
            const std::string key = printf_string("%ux%u", s.wantW, s.wantH);
            if (std::find(w3ClampSaid_.begin(), w3ClampSaid_.end(), key) == w3ClampSaid_.end() && w3ClampSaid_.size() < 16) {
                w3ClampSaid_.push_back(key);
                log(printf_string(
                    "W3 clamp (session %u): the focus view asked %ux%u doesn't fit the room (it holds %ux%u): drawn %ux%u, "
                    "the box kept, the density %.0f%% of the asked; for more: %s",
                    sessions_, s.wantW, s.wantH, w3Room_.maxFocusW, w3Room_.maxFocusH, s.w, s.h, s.scale * 100,
                    s.wantH > w3Room_.maxFocusH
                        ? printf_string("a focus view %u high needs a taller room: start the next race with these "
                                        "settings (the room is then sized for them)%s",
                                        s.wantH, s.wantW > w3Room_.maxFocusW ? ", and a wider one (a larger ac_w3_room_mb)" : "")
                              .c_str()
                        : printf_string("a room %u wider: a larger VRAM cap (ac_w3_room_mb, now %.0f MiB) at the next "
                                        "race start, or a lower focus density or box",
                                        s.wantW - w3Room_.maxFocusW, w3Room_.capMiB)
                              .c_str()));
            }
        }
        w3Size_ = s;
        // The gaze: a new xrLocateViews since the frame before, or the box of the frame before's.
        if (!again) {
            if (seq == w3GazeSeqAtFrame_)
                ++w3c_.staleGaze;
            if (centred) {
                ++w3c_.followFrames;
                w3c_.gazeFrames += sample ? 1 : 0;
            }
        }
        w3GazeSeqAtFrame_ = seq;
    }
    // 0.9.2, the FOV crop on: each box kept inside its cropped eye (nothing moves without a crop: as before).
    if (known && fx > 0 && w2_crop_on()) {
        const W2BoxKeep k = w2_keep_boxes_inside(tan, fx, fy, centre);
        if (k.moved && !again) {
            ++w2CropKept_;
            w2CropApart_ += k.together ? 0 : 1;
            if (!w2CropKeepSaid_) {
                w2CropKeepSaid_ = true;
                log(printf_string("crop (session %u, frame %llu): the focus boxes kept inside the cropped view, moved by "
                                  "%.4f, %.4f (view 0) and %.4f, %.4f (view 1) tangents%s (said once; counted at the "
                                  "session's end)",
                                  sessions_, static_cast<unsigned long long>(current_), k.dx[0], k.dy[0], k.dx[1], k.dy[1],
                                  k.together ? ", both by the same shift (the convergence kept)"
                                             : ", each on its own (no one shift fits both)"));
            }
        }
    }
    const W2Rect fv = w2_focus_viewport(W, fw, fh);
    const uint32_t realW = sceneWide_.widened ? sceneWide_.w : W + room_.width,
                   realH = sceneWide_.widened ? sceneWide_.h : H + room_.height;
    w2Fits_ = w2_fits(fv, realW, realH);
    for (int e = 0; e < 2; ++e) {
        W2Eye& g = w2Frame_[e];
        g = W2Eye();
        g.view = w2ViewOfEye_[e];
        if (!known || !(fx > 0) || !w2Fits_ || !W || !H || !w2Capable_)
            continue;
        std::memcpy(g.eyeTan, tan[g.view], sizeof(g.eyeTan));
        g.fw = fw;
        g.fh = fh;
        g.centre[0] = centre[g.view][0];
        g.centre[1] = centre[g.view][1];
        w2_focus_tan(g.eyeTan, centre[g.view][0], centre[g.view][1], fx, fy, g.focusTan);
        g.f = w2_on_eye(g.eyeTan, g.focusTan, static_cast<float>(W), static_cast<float>(H));
        g.fv = fv;
        // 0.9.11: a focus view the upscaler enlarges is drawn at its render size in the same place (even sizes).
        if (upFocusScale_[e] < 1)
            g.fv = w2_focus_viewport(W, up_render_size(fw, upFocusScale_[e]), up_render_size(fh, upFocusScale_[e]));
        const W2Rect full = {0, 0, static_cast<float>(W), static_cast<float>(H)};
        if (!w2_remap(full, g.f, g.remap))
            continue;
        std::memcpy(g.remap0, g.remap, sizeof(g.remap0));
        sqvfr::MultiViewPixelRemap r;
        const float vp[4] = {g.fv.x, g.fv.y, g.fv.w, g.fv.h}, onEye[4] = {g.f.x, g.f.y, g.f.w, g.f.h};
        sqvfr::multi_view_pixel_remap(r, 0, vp, onEye);
        static_assert(sizeof(r) == sizeof(g.pixel), "the pixel remap's four rows");
        std::memcpy(g.pixel, &r, sizeof(r));
        g.fitOk = w2_fit_rect(g.f, W, H, g.fit);
        g.valid = true;
        // (W4 0.8.0: a chain found by structure waits for a replay check to be shown: one every 30 frames until then;
        // 0.9.0: that replay check alone, the self-checks' compares only with ac_checks)
        g.compare = w1CompareFrame_;
        g.proof = !g.compare && !quiet_ && w4_wants_check();
        g.save = w1SaveFrame_;
    }
    if (!again && w2Frame_[0].valid)
        gateSweep_.frame(w2Frame_[0].fw, w2Frame_[0].fh);  // (0.9.5: the sizes the session drew, for the gate's sweep)
    if (again) {  // (the move measured from the frame before's box again, not from this frame's first take)
        std::memcpy(w3PrevCentre_, w3PrevCentreFrame_, sizeof(w3PrevCentre_));
        w3HavePrev_ = w3HavePrevFrame_;
    } else {
        std::memcpy(w3PrevCentreFrame_, w3PrevCentre_, sizeof(w3PrevCentre_));
        w3HavePrevFrame_ = w3HavePrev_;
    }
    if (w3Settings_.on && w2Frame_[0].valid && w2Frame_[1].valid) {  // the largest move of a box between two frames
        float now[2][2];
        for (int e = 0; e < 2; ++e) {
            const int v = w2Frame_[e].view;
            if (v >= 0 && v <= 1) {
                now[v][0] = w2Frame_[e].centre[0];
                now[v][1] = w2Frame_[e].centre[1];
            }
        }
        if (w3HavePrev_)
            for (int v = 0; v < 2; ++v)
                w3c_.maxMoveDeg = std::max(w3c_.maxMoveDeg, w3_angle_deg(w3PrevCentre_[v], now[v]));
        std::memcpy(w3PrevCentre_, now, sizeof(now));
        w3HavePrev_ = true;
    }
    if (!w2GeometrySaid_ && w2Frame_[0].valid) {
        w2GeometrySaid_ = true;
        const W2Eye& g = w2Frame_[0];
        log(printf_string("W2 geometry (session %u, eye 0 = view %d): the eye's edges %.4f %.4f %.4f %.4f (tangents), the "
                          "focus box %.4f %.4f %.4f %.4f; its picture on the eye %.1f,%.1f %.1fx%.1f of %ux%u, drawn at "
                          "%g,%g %gx%g in the room (%.3fx the eye's density across, %.3fx down); the twins' remap a %.5f b "
                          "%.5f c %.5f d %.5f; the fit's rectangle %u,%u %ux%u",
                          sessions_, g.view, g.eyeTan[0], g.eyeTan[1], g.eyeTan[2], g.eyeTan[3], g.focusTan[0],
                          g.focusTan[1], g.focusTan[2], g.focusTan[3], g.f.x, g.f.y, g.f.w, g.f.h, W, H, g.fv.x, g.fv.y,
                          g.fv.w, g.fv.h, g.fv.w / g.f.w, g.fv.h / g.f.h, g.remap[0], g.remap[1], g.remap[2],
                          g.remap[3], g.fit[0], g.fit[1], g.fit[2], g.fit[3]));
    }
    if (!w2Fits_ && !w2FitSaid_) {
        w2FitSaid_ = true;
        log(printf_string("W2 (session %u): the focus view %ux%u at %g,%g doesn't fit the widened targets (%ux%u): nothing "
                          "drawn into the room, the eyes as stock",
                          sessions_, fw, fh, fv.x, fv.y, realW, realH));
    }
    if (w3Settings_.on) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        w3TakeQpc_ = now.QuadPart;
        w3BoxLocateQpc_ = locateQpc;
        if (!again && w3SeqAtEye1_ != UINT64_MAX && seq >= w3SeqAtEye1_)
            w3Latency_.afterEye1 += seq - w3SeqAtEye1_;
        if (!again)
            w3SeqAtEye1_ = UINT64_MAX;
        w3SeqAtTake_ = seq;
    }
}

// The game's projection (cbCamera's +64.., read at eye 0's first scene draw) against the edges W2 records for that eye:
// the record says where the compositor puts the eye's picture; it must be the frustum the game drew.
void W0::w2_projection_check() {
    if (w2ProjectionSaid_ || !cameraProjRead_ || !w2Frame_[0].valid || !w2OrderSeen_)
        return;
    w2ProjectionSaid_ = true;
    const float* e = w2Frame_[0].eyeTan;
    const double p00 = 2.0 / (e[1] - e[0]), p11 = 2.0 / (e[2] - e[3]);
    const double ox = (e[1] + e[0]) / (e[1] - e[0]), oy = (e[2] + e[3]) / (e[2] - e[3]);
    const auto near_ = [](double a, double b) { return std::fabs(std::fabs(a) - std::fabs(b)) <= 0.02 * std::fabs(b) + 1e-3; };
    const bool match = near_(cameraProj_[0], p00) && near_(cameraProj_[5], p11) && near_(cameraProj_[2], ox) &&
                       near_(cameraProj_[6], oy);
    w2ProjectionMatch_ = match ? 1 : 2;
    log(printf_string("W2 projection check (eye 0 = view %d): cbCamera +64 %.5f, +72 %.5f, +84 %.5f, +88 %.5f against the "
                      "view's edges' 2/(R-L) %.5f, (R+L)/(R-L) %.5f, 2/(U-D) %.5f, (U+D)/(U-D) %.5f (sizes, sign aside) "
                      "-> %s",
                      w2Frame_[0].view, cameraProj_[0], cameraProj_[2], cameraProj_[5], cameraProj_[6], p00, ox, p11, oy,
                      match ? "MATCH (the record's eye edges are the frustum the game drew)"
                            : "MISMATCH (the compositor would place the eye's picture off what the game drew: CHECK)"));
}

bool W0::w2_crop_on() const {
    return ac_crop_on(layout_, layoutKnown_);
}

// 0.9.2, the self-check's crop line (ac_checks: cbCamera is read then): the frustum the game drew with against the cropped
// eye the layer located, at the first read and again whenever the verdict or the located eye changes (a crop the game
// didn't take, or one changed under it).
void W0::w2_crop_check() {
    if (!settings_.checks || !cameraProjRead_ || !w2Frame_[0].valid || !w2OrderSeen_)
        return;
    const double kw = layoutKnown_ ? layout_.cropWidth : 1.0, kh = layoutKnown_ ? layout_.cropHeight : 1.0;
    const W2CropCheck c = acmod::w2_crop_check(cameraProj_, w2Frame_[0].eyeTan, kw, kh);
    const int verdict = c.pass ? 1 : 2;
    // (0.9.3: its centre too, so a crop moved from one side to the other, its size kept, is checked again: with the
    // core's development-only ac_crop_live_probe the crop is live, and this line says whether the game follows it.)
    const bool changed = std::fabs(c.eyeW - w2CropCheckW_) > 1e-4 || std::fabs(c.eyeH - w2CropCheckH_) > 1e-4 ||
                         std::fabs(c.eyeOx - w2CropCheckOx_) > 1e-4 || std::fabs(c.eyeOy - w2CropCheckOy_) > 1e-4;
    if (verdict == w2CropCheck_ && !changed)
        return;
    w2CropCheck_ = verdict;
    w2CropCheckW_ = c.eyeW;
    w2CropCheckH_ = c.eyeH;
    w2CropCheckOx_ = c.eyeOx;
    w2CropCheckOy_ = c.eyeOy;
    log(printf_string("crop check (session %u, frame %llu, eye 0 = view %d, crop %s): ", sessions_,
                      static_cast<unsigned long long>(current_), w2Frame_[0].view, w2_crop_on() ? "on" : "off") +
        w2_crop_check_text(c, kw, kh));
}

bool W0::w2_buffers() {
    if (!device_)
        return false;
    D3D11_BUFFER_DESC rb = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (!w2RemapCb_ && FAILED(device_->CreateBuffer(&rb, nullptr, &w2RemapCb_)))
        w2RemapCb_ = nullptr;
    if (!w2RemapDrawCb_ && FAILED(device_->CreateBuffer(&rb, nullptr, &w2RemapDrawCb_)))
        w2RemapDrawCb_ = nullptr;
    D3D11_BUFFER_DESC pb = {sizeof(sqvfr::MultiViewPixelRemap), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (!w2PixelCb_ && FAILED(device_->CreateBuffer(&pb, nullptr, &w2PixelCb_)))
        w2PixelCb_ = nullptr;
    return w2RemapCb_ && w2RemapDrawCb_ && w2PixelCb_;
}

// 0.8.1: the box's latency at each eye's scene start (w3_latency_text), and with ac_w3_box_at_eye the box taken again at
// the first eye's start when a newer locate came since the frame's take (nothing drawn with it yet; both eyes then draw
// with that one box and the record is the box drawn).
void W0::w3_eye_latency(int e) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    uint64_t seq;
    int64_t latest;
    {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        seq = w3GazeSeq_;
        latest = w3LocateQpc_;
    }
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const auto ms = [&](int64_t from, int64_t to) {
        return static_cast<double>(to - from) * 1000.0 / static_cast<double>(freq.QuadPart);
    };
    if (e == 0) {
        if (w3EyeFrame_ == current_)
            return;  // (once a frame)
        w3EyeFrame_ = current_;
        ++w3Latency_.frames;
        w3Latency_.boxToEye0 += seq >= w3SeqAtTake_ ? seq - w3SeqAtTake_ : 0;
        const bool newer = seq != w3SeqAtTake_;
        if (newer)
            ++w3Latency_.newerAtEye0;
        if (w3BoxLocateQpc_ && latest && w3TakeQpc_) {
            ++w3Latency_.timed;
            w3Latency_.boxAgeMs += ms(w3BoxLocateQpc_, now.QuadPart);
            w3Latency_.latestAgeMs += ms(latest, now.QuadPart);
            w3Latency_.takeToEye0Ms += ms(w3TakeQpc_, now.QuadPart);
        }
        if (newer && w3Settings_.boxAtEye) {
            w2_take_box(true);
            ++w3Latency_.retaken;
        }
        w3SeqAtEye0_ = seq;
    } else if (w3SeqAtEye0_ != UINT64_MAX && w3SeqAtEye1_ == UINT64_MAX) {
        w3Latency_.eye0ToEye1 += seq >= w3SeqAtEye0_ ? seq - w3SeqAtEye0_ : 0;
        w3SeqAtEye1_ = seq;
        w3SeqAtEye0_ = UINT64_MAX;
    }
}

void W0::w2_eye_start(ID3D11DeviceContext* context) {
    if (!w2Settings_.on)
        return;
    const int e = tracker_.eye();
    if (w3Settings_.on && (e == 0 || e == 1))
        w3_eye_latency(e);
    if (e < 0 || e > 1 || !w2Frame_[e].valid || !w2_buffers())
        return;
    up_eye_start(e);  // (0.9.11: the upscaler's jitter: the focus remap shifted to the focus view's own jitter)
    const W2Eye& g = w2Frame_[e];
    context->UpdateSubresource(w2RemapCb_, 0, nullptr, g.remap, 0, 0);
    context->UpdateSubresource(w2PixelCb_, 0, nullptr, g.pixel, 0, 0);
    w2Snap_[e].done = false;  // this eye's snapshot is redrawn this frame
    if (w3Settings_.on) {
        // The box this eye draws with: the focus edges its remap was made from (the record is checked against them).
        const W2Rect full = {0, 0, static_cast<float>(offeredW_.load()), static_cast<float>(offeredH_.load())};
        const W2Rect onEye = w2_on_eye(g.eyeTan, g.focusTan, full.w, full.h);
        float back[4];
        if (w2_remap(full, onEye, back) && std::fabs(back[0] - g.remap0[0]) < 1e-4f &&
            std::fabs(back[1] - g.remap0[1]) < 1e-4f && std::fabs(back[2] - g.remap0[2]) < 1e-4f &&
            std::fabs(back[3] - g.remap0[3]) < 1e-4f) {
            std::memcpy(w3Drawn_[e], g.focusTan, sizeof(w3Drawn_[e]));
            w3DrawnValid_[e] = true;
        } else {
            w3DrawnValid_[e] = false;  // (a remap not made from these edges: the record check counts it a mismatch)
        }
        w3DrawnFrame_[e] = current_;
        if (e == 1) {  // a newer gaze since the frame's box was taken: kept for the next frame (the box held)
            std::lock_guard<std::mutex> guard(w2Mutex_);
            if (w3GazeSeq_ != w3GazeSeqAtFrame_)
                ++w3c_.lateGaze;
        }
    }
}

// W1's doubled draw, W2's part: the focus viewport, the remap for the draw's viewport, the scissor mapped (w1_before).
bool W0::w2_draw(ID3D11DeviceContext* context, const float (&vp)[6], D3D11_VIEWPORT (&two)[2], uint32_t scissors,
                 const long (&scissor0)[4], long (&scissor1)[4]) {
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || !w2Frame_[e].valid || !w2_buffers())
        return false;
    const W2Eye& g = w2Frame_[e];
    two[1].TopLeftX = g.fv.x;
    two[1].TopLeftY = g.fv.y;
    two[1].Width = g.fv.w;
    two[1].Height = g.fv.h;
    const float W = static_cast<float>(offeredW_.load()), H = static_cast<float>(offeredH_.load());
    ID3D11Buffer* remap = w2RemapCb_;
    if (vp[0] != 0 || vp[1] != 0 || vp[2] != W || vp[3] != H) {
        float abcd[4];
        if (!w2_remap({vp[0], vp[1], vp[2], vp[3]}, g.f, abcd))
            return false;
        // 0.9.11: the upscaler's jitter: this remap's own scale takes the eye's clip shift (mod_upscale_logic.h).
        const int fv = 2 + (g.view & 1);
        if (up_on() && upView_[fv].frame == current_) {
            const float plain[4] = {abcd[0], abcd[1], abcd[2], abcd[3]};
            up_focus_remap(plain, upView_[fv].clip[0], upView_[fv].clip[1], upView_[fv].j[0], upView_[fv].j[1],
                           upView_[fv].rw, upView_[fv].rh, abcd);
        }
        context->UpdateSubresource(w2RemapDrawCb_, 0, nullptr, abcd, 0, 0);
        remap = w2RemapDrawCb_;
        ++w2c_.otherViewportDraws;
    }
    context->VSSetConstantBuffers(8, 1, &remap);  // (mod_main.cpp's kVertexRemapSlot)
    if (scissors)
        w2_scissor(scissor0, g.f, g.fv, scissor1);
    return true;
}

// ---- An eye's scene end: the snapshots ----

bool W0::w2_texture(W2Tex& t, uint32_t w, uint32_t h, DXGI_FORMAT format, bool rtv) {
    if (t.tex && t.w == w && t.h == h && t.format == format)
        return true;
    drop(t.srv);
    drop(t.rtv);
    drop(t.tex);
    t = W2Tex();
    D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE | (rtv ? D3D11_BIND_RENDER_TARGET : 0u), 0, 0};
    if (!w || !h || FAILED(device_->CreateTexture2D(&td, nullptr, &t.tex)) ||
        FAILED(device_->CreateShaderResourceView(t.tex, nullptr, &t.srv)) ||
        (rtv && FAILED(device_->CreateRenderTargetView(t.tex, nullptr, &t.rtv)))) {
        drop(t.srv);
        drop(t.rtv);
        drop(t.tex);
        t = W2Tex();
        return false;
    }
    t.w = w;
    t.h = h;
    t.format = format;
    return true;
}

bool W0::w2_tools() {
    if (w2ToolsTried_)
        return w2ToolsOk_;
    w2ToolsTried_ = true;
    if (!device_ || !make_check_tools())
        return false;
    ID3DBlob *vs = nullptr, *resolve = nullptr, *apply = nullptr, *upscale = nullptr, *fit = nullptr, *curve = nullptr,
             *residual = nullptr, *fitQ = nullptr, *curveQ = nullptr;
    bool ok = w2_compile("VS", "vs_5_0", &vs) && w2_compile("Resolve", "ps_5_0", &resolve) &&
              w2_compile("Apply", "ps_5_0", &apply) && w2_compile("Upscale", "ps_5_0", &upscale) &&
              w2_compile("Fit", "cs_5_0", &fit) && w2_compile("Curve", "cs_5_0", &curve) &&
              w2_compile("Residual", "cs_5_0", &residual);
    // The low-quantile fit's own: without them the mean fit (W2 stays on).
    w2QuantileOk_ = w2_compile("FitQ", "cs_5_0", &fitQ) && w2_compile("CurveQ", "cs_5_0", &curveQ) &&
                    SUCCEEDED(device_->CreateComputeShader(fitQ->GetBufferPointer(), fitQ->GetBufferSize(), nullptr,
                                                           &w2FitQCs_)) &&
                    SUCCEEDED(device_->CreateComputeShader(curveQ->GetBufferPointer(), curveQ->GetBufferSize(), nullptr,
                                                           &w2CurveQCs_));
    if (!w2QuantileOk_ && w2Settings_.lowQuantile)
        log("W2: the low-quantile fit's shaders couldn't be made: the curve each bin's mean (ac_w2_fit 0's fit) "
            "instead");
    ok = ok && SUCCEEDED(device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &w2Vs_)) &&
         SUCCEEDED(device_->CreatePixelShader(resolve->GetBufferPointer(), resolve->GetBufferSize(), nullptr, &w2ResolvePs_)) &&
         SUCCEEDED(device_->CreatePixelShader(apply->GetBufferPointer(), apply->GetBufferSize(), nullptr, &w2ApplyPs_)) &&
         SUCCEEDED(device_->CreatePixelShader(upscale->GetBufferPointer(), upscale->GetBufferSize(), nullptr, &w2UpscalePs_)) &&
         SUCCEEDED(device_->CreateComputeShader(fit->GetBufferPointer(), fit->GetBufferSize(), nullptr, &w2FitCs_)) &&
         SUCCEEDED(device_->CreateComputeShader(curve->GetBufferPointer(), curve->GetBufferSize(), nullptr, &w2CurveCs_)) &&
         SUCCEEDED(device_->CreateComputeShader(residual->GetBufferPointer(), residual->GetBufferSize(), nullptr,
                                                &w2ResidualCs_));
    for (ID3DBlob* b : {vs, resolve, apply, upscale, fit, curve, residual, fitQ, curveQ})
        if (b)
            b->Release();
    if (ok) {
        D3D11_BUFFER_DESC kd = {sizeof(W2K), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_BUFFER_DESC ad = {kAccWords * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                                0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC au = {};
        au.Format = DXGI_FORMAT_R32_TYPELESS;
        au.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        au.Buffer.NumElements = kAccWords;
        au.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        D3D11_SHADER_RESOURCE_VIEW_DESC as = {};
        as.Format = DXGI_FORMAT_R32_TYPELESS;
        as.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        as.BufferEx.NumElements = kAccWords;
        as.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        D3D11_BUFFER_DESC cd = {3 * kW2Bins * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                                0, 0, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC cu = {};
        cu.Format = DXGI_FORMAT_R32_FLOAT;
        cu.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        cu.Buffer.NumElements = 3 * kW2Bins;
        D3D11_SHADER_RESOURCE_VIEW_DESC cs = {};
        cs.Format = DXGI_FORMAT_R32_FLOAT;
        cs.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        cs.Buffer.NumElements = 3 * kW2Bins;
        D3D11_BUFFER_DESC rd = {kW2Grid * kW2Grid * 16, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC ru = {};
        ru.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        ru.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ru.Buffer.NumElements = kW2Grid * kW2Grid;
        D3D11_SHADER_RESOURCE_VIEW_DESC rs = {};
        rs.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        rs.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        rs.Buffer.NumElements = kW2Grid * kW2Grid;
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok = SUCCEEDED(device_->CreateBuffer(&kd, nullptr, &w2K_)) &&
             SUCCEEDED(device_->CreateBuffer(&ad, nullptr, &w2Acc_)) &&
             SUCCEEDED(device_->CreateUnorderedAccessView(w2Acc_, &au, &w2AccUav_)) &&
             SUCCEEDED(device_->CreateShaderResourceView(w2Acc_, &as, &w2AccSrv_)) &&
             SUCCEEDED(device_->CreateBuffer(&cd, nullptr, &w2Curve_)) &&
             SUCCEEDED(device_->CreateUnorderedAccessView(w2Curve_, &cu, &w2CurveUav_)) &&
             SUCCEEDED(device_->CreateShaderResourceView(w2Curve_, &cs, &w2CurveSrv_)) &&
             SUCCEEDED(device_->CreateBuffer(&rd, nullptr, &w2Resid_)) &&
             SUCCEEDED(device_->CreateUnorderedAccessView(w2Resid_, &ru, &w2ResidUav_)) &&
             SUCCEEDED(device_->CreateShaderResourceView(w2Resid_, &rs, &w2ResidSrv_)) &&
             SUCCEEDED(device_->CreateSamplerState(&sd, &w2Sampler_));
    }
    w2ToolsOk_ = ok;
    if (!ok)
        log("W2: its shaders, buffers or deferred context couldn't be made: nothing composed (the eyes as stock)");
    return ok;
}

ID3D11ShaderResourceView* W0::w2_scene_view() {
    if (w2SceneSrvOf_ != sceneResource_) {
        drop(w2SceneSrv_);
        w2SceneSrvOf_ = sceneResource_;
        auto* res = static_cast<ID3D11Resource*>(sceneResource_);
        ID3D11Texture2D* t = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
            D3D11_TEXTURE2D_DESC d = {};
            t->GetDesc(&d);
            t->Release();
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = colour_read_format(d.Format);
            sd.ViewDimension = d.SampleDesc.Count > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
            if (d.SampleDesc.Count < 2 || !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
                FAILED(device_->CreateShaderResourceView(res, &sd, &w2SceneSrv_))) {
                w2SceneSrv_ = nullptr;
                log(printf_string("W2: the eye's scene colour (format %u x%u, bind 0x%x) can't be read by W2's resolve: "
                                  "nothing composed",
                                  static_cast<unsigned>(d.Format), d.SampleDesc.Count, d.BindFlags));
            }
        }
    }
    return w2SceneSrv_;
}

void W0::w2_snapshot(ID3D11DeviceContext* context, int e) {
    if (!w2Settings_.on || e < 0 || e > 1)
        return;
    W2Snap& s = w2Snap_[e];
    s.done = false;
    if (w1OffFrame_ || !sceneWide_.widened || !sceneResource_ || !w2Frame_[e].valid || !w2Frame_[e].fitOk)
        return;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    const W2Eye& g = w2Frame_[e];
    ID3D11ShaderResourceView* scene = w2_tools() ? w2_scene_view() : nullptr;
    // The room's focus view as drawn (0.9.12: drawn smaller for the upscaler, its render size; else the focus view's).
    const uint32_t fw = static_cast<uint32_t>(g.fv.w), fh = static_cast<uint32_t>(g.fv.h);
    if (!scene || !w2_texture(w2FocusPre_[e], fw, fh, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
        !w2_texture(w2EyePre_[e], g.fit[2], g.fit[3], DXGI_FORMAT_R16G16B16A16_FLOAT, true))
        return;
    w1_stamp(context, 4 + 2 * e);
    ID3D11DeviceContext* d = deferred_;
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->VSSetShader(w2Vs_, nullptr, 0);
    d->PSSetShader(w2ResolvePs_, nullptr, 0);
    d->PSSetShaderResources(0, 1, &scene);
    d->PSSetConstantBuffers(0, 1, &w2K_);
    const struct {
        W2Tex* t;
        int32_t x, y;
    } parts[2] = {{&w2FocusPre_[e], static_cast<int32_t>(g.fv.x), static_cast<int32_t>(g.fv.y)},
                  {&w2EyePre_[e], static_cast<int32_t>(g.fit[0]), static_cast<int32_t>(g.fit[1])}};
    for (const auto& p : parts) {
        W2K k = {};
        k.src[0] = p.x;
        k.src[1] = p.y;
        d->UpdateSubresource(w2K_, 0, nullptr, &k, 0, 0);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(p.t->w), static_cast<float>(p.t->h), 0, 1};
        d->RSSetViewports(1, &vp);
        d->OMSetRenderTargets(1, &p.t->rtv, nullptr);
        d->Draw(3, 0);
    }
    d->OMSetRenderTargets(0, nullptr, nullptr);
    if (w3Settings_.on && g.compare) {
        // W3's scene compare: the eye's resolved scene colour over the fit's rectangle (A, at 0,0 of its texture) against
        // the room's (B, the focus view whole), both tone mapped as displayed-ish, at the eye's density.
        const int32_t shift[2] = {-static_cast<int32_t>(g.fit[0]), -static_cast<int32_t>(g.fit[1])};
        const int32_t bounds[4] = {static_cast<int32_t>(g.fit[0]), static_cast<int32_t>(g.fit[1]),
                                   static_cast<int32_t>(g.fit[0] + g.fit[2]), static_cast<int32_t>(g.fit[1] + g.fit[3])};
        const int32_t region[4] = {static_cast<int32_t>(g.fit[0]), static_cast<int32_t>(g.fit[1]),
                                   static_cast<int32_t>(g.fit[2]), static_cast<int32_t>(g.fit[3])};
        float jitterShift[2] = {};  // (0.9.13: the two views' jitters taken out of the comparison)
        up_scene_shift(e, jitterShift);
        w3_measure(d, false, e, w2EyePre_[e].srv, shift, bounds, w2FocusPre_[e].srv, g, region, -1, jitterShift);
    }
    ID3D11CommandList* list = nullptr;
    if (SUCCEEDED(d->FinishCommandList(FALSE, &list)) && list) {
        context->ExecuteCommandList(list, TRUE);
        list->Release();
        s.frame = current_;
        s.done = true;
        s.g = g;
    }
    w1_stamp(context, 5 + 2 * e);
    // The room against the eye before any post, over the focus rectangle (A the eye's part, B the room's matching part).
    if (s.done && g.compare) {
        const float sx = g.fv.w / g.f.w;
        int32_t a[4], b[4];
        if (w2_compare_rects(g.f, g.fv, offeredW_.load(), offeredH_.load(), g.fv.x, g.fv.y, a, b) &&
            sqvfr::compare_regions(host_, context, sceneResource_, a, sceneResource_, b, kSceneTag[e]))
            log(printf_string("W2 compare queued (session scene frame %llu, eye %d): the room's scene colour (x %d..%d, the "
                              "focus camera) against the eye's over the same rectangle (%d,%d %dx%d), resolved, before any "
                              "post: the same scene at %.2fx the density (expected brightness and cell median 1.00 within "
                              "%.2f, differing cells at most %.0f%%, alignment 0,0)",
                              static_cast<unsigned long long>(counts_.sceneFrames + 1), e, b[0], b[0] + b[2], a[0], a[1],
                              a[2], a[3], sx, kW2SceneBrightness, kW2SceneDiffering));
    }
    // Convergence: the left eye's depth read where the aim is (ac_w2_follow).
    if (s.done && (w2Settings_.follow || w3Settings_.on) && g.view == 0 && depthResource_ && cameraRead_ && cameraNearFar_[0] > 0 &&
        cameraNearFar_[1] > cameraNearFar_[0]) {
        float aim[2] = {0, 0};
        bool aimed;
        {
            std::lock_guard<std::mutex> guard(w2Mutex_);
            aimed = w2AimValid_;
            aim[0] = w2Aim_[0];
            aim[1] = w2Aim_[1];
        }
        if (!aimed) {
            aim[0] = 0.5f * (g.focusTan[0] + g.focusTan[1]);
            aim[1] = 0.5f * (g.focusTan[2] + g.focusTan[3]);
        }
        const uint32_t W = offeredW_.load(), H = offeredH_.load();
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        const float* et = g.eyeTan;
        const int32_t px = std::clamp(static_cast<int32_t>((aim[0] - et[0]) / (et[1] - et[0]) * W), 0,
                                      static_cast<int32_t>(W) - 1);
        const int32_t py = std::clamp(static_cast<int32_t>((et[2] - aim[1]) / (et[2] - et[3]) * H), 0,
                                      static_cast<int32_t>(H) - 1);
        const double n = cameraNearFar_[0], f = cameraNearFar_[1];
        // AC's depth: d = f / (f - n) - n f / ((f - n) z), so a = f / (f - n), b = -n f / (f - n).
        w2Fixation_.request(depthResource_, rect, px, py, std::max<int32_t>(2, static_cast<int32_t>(W) / 150), aim[0],
                            aim[1], f / (f - n), -n * f / (f - n));
    }
    const double ms = w2_ms_since(t0);
    w2c_.cpuMs += ms;
    w2Since_.cpuMs += ms;
}

// ---- The eye order: OpenComposite's copies of the eyes' finals into its swapchain images ----

void W0::w2_note_final(void* resource) {
    const int e = tracker_.eye();
    if (w2Settings_.on && e >= 0 && e <= 1 && resource)
        w2FinalOf_[e] = resource;
}

void W0::w2_note_copy(ID3D11DeviceContext* context, const SqvfrCopyCall& call) {
    void *src = call.src, *dst = call.dst;
    if (!w2Settings_.on || !src || !dst || src == dst)
        return;
    int e = -1;
    if (src == w2FinalOf_[0])
        e = 0;
    else if (src == w2FinalOf_[1])
        e = 1;
    else
        for (const W2Known& k : w2Known_)
            if (k.texture == src && k.frame + 2 >= current_)
                e = k.eye;
    if (e < 0)
        return;
    if (src == w2FinalOf_[e]) {
        // The game's own eye image and where it went: the atlas reads it there at xrEndFrame (w2_eye_read).
        W2Source* s = nullptr;
        for (W2Source& x : w2Sources_)
            if (x.dst == dst) s = &x;
        if (!s) {
            if (w2Sources_.size() >= kW2Sources) {
                drop(w2Sources_.front().src);
                w2Sources_.erase(w2Sources_.begin());
            }
            w2Sources_.push_back(W2Source());
            s = &w2Sources_.back();
            s->dst = dst;
        }
        ID3D11Texture2D* t = nullptr;
        if (FAILED(static_cast<ID3D11Resource*>(src)->QueryInterface(__uuidof(ID3D11Texture2D),
                                                                     reinterpret_cast<void**>(&t))))
            t = nullptr;
        drop(s->src);
        s->src = t;  // (the reference QueryInterface took)
        D3D11_TEXTURE2D_DESC td = {};
        if (t) t->GetDesc(&td);
        s->eye = e;
        s->entry = call.entry;
        s->srcW = td.Width;
        s->srcH = td.Height;
        s->srcFormat = static_cast<uint32_t>(td.Format);
        s->srcSamples = td.SampleDesc.Count;
        const auto* box = call.entry == SQVFR_D3D11_COPY_RESOURCE ? nullptr : static_cast<const D3D11_BOX*>(call.box);
        s->copy = W2EyeCopy();
        s->copy.whole = box == nullptr;
        if (box) {
            s->copy.box[0] = box->left;
            s->copy.box[1] = box->top;
            s->copy.box[2] = box->right;
            s->copy.box[3] = box->bottom;
        }
        if (call.entry != SQVFR_D3D11_COPY_RESOURCE) {
            s->copy.dstX = call.dstX;
            s->copy.dstY = call.dstY;
            s->copy.srcSub = call.srcSub;
            s->copy.dstSub = call.dstSub;
        }
        s->epoch = w2Epoch_;
        s->frame = current_;
        s->rewritten = false;
        s->held = w2HeldMode_ && w2Settings_.eyeSource != 1 && w2_hold(context, *s, box);
    }
    for (W2Known& k : w2Known_)
        if (k.texture == dst) {
            k.eye = e;
            k.frame = current_;
            return;
        }
    if (w2Known_.size() >= 16)
        w2Known_.erase(w2Known_.begin());
    w2Known_.push_back({dst, e, current_});
}

int W0::w2_eye_of(void* image) const {
    for (const W2Known& k : w2Known_)
        if (k.texture == image && k.frame + 4 >= current_)
            return k.eye;
    return -1;
}

// ---- The eyes' source: the game's own eye images (mod_w2_logic.h w2_eye_source) ----

// A game eye image copied since the last xrEndFrame and not yet written again.
bool W0::w2_sources_open() const {
    for (const W2Source& s : w2Sources_)
        if (s.src && s.epoch == w2Epoch_ && !s.rewritten) return true;
    return false;
}

void W0::w2_sources_clear() {
    for (W2Source& s : w2Sources_) drop(s.src);
    w2Sources_.clear();
    for (ID3D11Texture2D*& t : w2Held_) drop(t);
}

// The game wrote `resource` (drawn, cleared, copied or resolved into): a copy of it into a submitted image no longer
// matches it.
void W0::w2_note_written(void* resource) {
    if (!resource) return;
    for (W2Source& s : w2Sources_)
        if (s.src == resource && s.epoch == w2Epoch_) s.rewritten = true;
}

void W0::w2_note_targets(uint32_t count, void* const* rtvs) {
    if (!rtvs || !w2_sources_open()) return;
    for (uint32_t i = 0; i < count && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (!rtvs[i]) continue;
        ID3D11Resource* r = nullptr;
        static_cast<ID3D11View*>(rtvs[i])->GetResource(&r);
        w2_note_written(r);
        drop(r);
    }
}

// The final copied into a texture of the mod's at OpenComposite's copy, at the same place (inside an observer: our copy
// goes straight to D3D11, the final as OpenComposite copies it).
bool W0::w2_hold(ID3D11DeviceContext* context, W2Source& s, const D3D11_BOX* box) {
    if (!device_ || !context || !s.src || s.eye < 0 || s.eye > 1 || s.copy.srcSub || s.srcSamples != 1) return false;
    ID3D11Texture2D*& held = w2Held_[s.eye];
    D3D11_TEXTURE2D_DESC hd = {};
    if (held) held->GetDesc(&hd);
    if (!held || hd.Width != s.srcW || hd.Height != s.srcH || static_cast<uint32_t>(hd.Format) != s.srcFormat) {
        drop(held);
        const D3D11_TEXTURE2D_DESC td = {
            s.srcW, s.srcH, 1, 1, static_cast<DXGI_FORMAT>(s.srcFormat), {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &held))) {
            held = nullptr;
            return false;
        }
    }
    context->CopySubresourceRegion(held, 0, box ? box->left : 0, box ? box->top : 0, 0, s.src, 0, box);
    return true;
}

// Where the atlas reads view `v`'s eye this frame, and the one line a session for each kind of read.
W2EyeSource W0::w2_eye_read(int v, void* image, const int32_t (&rect)[4], uint64_t epoch, DXGI_FORMAT typeless,
                            ID3D11Resource*& resource, UINT& sub, D3D11_BOX& box) {
    W2EyeSourceFacts f;
    f.setting = w2Settings_.eyeSource;
    f.heldMode = w2HeldMode_;
    const W2Source* s = nullptr;
    for (const W2Source& x : w2Sources_)
        if (x.dst == image && x.src && x.epoch == epoch && x.frame + 2 >= current_) s = &x;
    uint32_t b[4] = {};
    if (s) {
        f.copySeen = true;
        f.mapped = w2_eye_copy_box(s->copy, s->srcW, s->srcH, rect, b);
        DXGI_FORMAT t = DXGI_FORMAT_UNKNOWN, u = DXGI_FORMAT_UNKNOWN;
        eye_family(static_cast<DXGI_FORMAT>(s->srcFormat), t, u);
        f.formatOk = s->srcSamples == 1 && t != DXGI_FORMAT_UNKNOWN && t == typeless;
        f.rewritten = s->rewritten;
        f.heldReady = s->held && w2Held_[s->eye];
    }
    const W2EyeSourceChoice c = w2_eye_source(f);
    if (s && f.rewritten && f.setting == 0 && !w2HeldMode_) {
        w2HeldMode_ = true;
        log(
            printf_string("W2 (session %u, frame %llu): the game's eye %d image was written after OpenComposite copied "
                          "it, before xrEndFrame: from the next frame the atlas reads a copy of it held at "
                          "OpenComposite's copy (this frame the swapchain image)",
                          sessions_, static_cast<unsigned long long>(current_), s->eye));
    }
    resource = static_cast<ID3D11Resource*>(image);
    sub = 0;
    box = {static_cast<UINT>(rect[0]),           static_cast<UINT>(rect[1]),           0,
           static_cast<UINT>(rect[0] + rect[2]), static_cast<UINT>(rect[1] + rect[3]), 1};
    if (c.source != W2EyeSource::Swapchain) {
        resource = c.source == W2EyeSource::Held ? w2Held_[s->eye] : s->src;
        box = {b[0], b[1], 0, b[2], b[3], 1};
    }
    ++w2c_.eyeReads[static_cast<int>(c.source)];
    ++w2Since_.eyeReads[static_cast<int>(c.source)];
    const uint32_t bit = 1u << static_cast<int>(c.source);
    if (!(w2EyeSourceSaid_ & bit)) {
        w2EyeSourceSaid_ |= bit;
        if (c.source == W2EyeSource::Swapchain)
            log(printf_string("W2: the atlas copied from the swapchain images (%s%s); session %u, frame %llu, view %d",
                              f.setting == 1 ? "" : "the game's eye images not known: ", c.why, sessions_,
                              static_cast<unsigned long long>(current_), v));
        else
            log(printf_string(
                "W2: the atlas copied from the game's own eye images (not the released swapchain images): %s (%s; "
                "OpenComposite's copy: %s of the game's %ux%u format %u%s into %u,%u; read %u,%u %ux%u); session %u, "
                "frame %llu, view %d = the game's eye %d",
                w2_eye_source_name(c.source), c.why,
                s->entry == SQVFR_D3D11_COPY_RESOURCE             ? "CopyResource"
                : s->entry == SQVFR_D3D11_COPY_SUBRESOURCE_REGION ? "CopySubresourceRegion"
                                                                  : "CopySubresourceRegion1",
                s->srcW, s->srcH, s->srcFormat,
                s->copy.whole ? " (whole)"
                              : printf_string(" (box %u,%u-%u,%u)", s->copy.box[0], s->copy.box[1], s->copy.box[2],
                                              s->copy.box[3])
                                    .c_str(),
                s->copy.dstX, s->copy.dstY, b[0], b[1], b[2] - b[0], b[3] - b[1], sessions_,
                static_cast<unsigned long long>(current_), v, s->eye));
    }
    return c.source;
}

// ---- xrEndFrame: the record and the atlas ----

bool W0::w2_on_render_thread() {
    if (GetCurrentThreadId() == renderThread_.load())
        return true;
    if (!w2ThreadSaid_) {
        w2ThreadSaid_ = true;
        log(printf_string("W2 (session %u): xrEndFrame comes on thread %lu, not the one the game draws on (%lu): nothing "
                          "composed (W2 works on the game's context only on its own thread)",
                          sessions_, GetCurrentThreadId(), static_cast<unsigned long>(renderThread_.load())));
    }
    return false;
}

void W0::w2_refuse(const char* why) {
    ++w2c_.notComposed;
    ++w2Since_.notComposed;
    if (std::find(w2Refused_.begin(), w2Refused_.end(), std::string(why)) == w2Refused_.end() && w2Refused_.size() < 16) {
        w2Refused_.push_back(why);
        log(printf_string("W2 (session %u, frame %llu): not composed: %s (said once; the headset shows the eyes as "
                          "drawn this frame)",
                          sessions_, static_cast<unsigned long long>(current_), why));
    }
}

bool W0::w2_take_frame(SqvfrViews4Frame& f, bool take) {
    if (!w2Settings_.on || !device_ || gaveUp_.load())
        return false;
    if (!take) {
        if (!w2HaveRecord_)
            return false;
        const uint32_t size = f.size;
        f = w2Record_;
        f.size = size;
        return true;
    }
    w2Pending_ = w2Reuse_ = false;
    if (!w2_on_render_thread())
        return false;
    const W2Snap &s0 = w2Snap_[0], &s1 = w2Snap_[1];
    const bool fresh = s0.done && s1.done && s0.frame == s1.frame && s0.frame + 1 >= current_ &&
                       s0.frame != w2ComposedFrame_;
    if (!fresh) {
        // An A/B frame (no second view): the focus picture of the frame before, with its record.
        if (w1OffFrame_ && w2HaveRecord_ && w2Atlas_ && w2ComposedFrame_ != UINT64_MAX) {
            w2Reuse_ = true;
            const uint32_t size = f.size;
            f = w2Record_;
            f.size = size;
            return true;
        }
        return false;
    }
    SqvfrViews4Frame r = sqvfr::sized<SqvfrViews4Frame>();
    for (int e = 0; e < 2; ++e) {
        const W2Eye& g = w2Snap_[e].g;
        const int v = g.view;
        if (v < 0 || v > 1 || w2Snap_[1 - e].g.view == v)
            return false;
        std::memcpy(r.outerTan[v], g.eyeTan, sizeof(r.outerTan[v]));
        std::memcpy(r.focusTan[v], g.focusTan, sizeof(r.focusTan[v]));
        r.turn[v][3] = 1;
    }
    if (w3Settings_.on) {
        // The record against the box each eye drew with (its remap's edges, this frame's).
        bool same = true;
        for (int e = 0; e < 2; ++e) {
            const int v = w2Snap_[e].g.view;
            same = same && w3DrawnValid_[e] && w3DrawnFrame_[e] == w2Snap_[e].frame;
            for (int i = 0; i < 4 && same; ++i)
                same = std::fabs(w3Drawn_[e][i] - r.focusTan[v][i]) <= 1e-6f;
        }
        ++w3c_.recordChecks;
        if (!same && ++w3c_.recordMismatch <= 4)
            log(printf_string("W3 (session %u, frame %llu): the record's focus box is NOT the box an eye drew with (a "
                              "mismatch: the compositor would place the focus picture off what was drawn)",
                              sessions_, static_cast<unsigned long long>(current_)));
    }
    w2Record_ = r;
    w2HaveRecord_ = true;
    w2Pending_ = true;
    const uint32_t size = f.size;
    f = r;
    f.size = size;
    return true;
}

void* W0::w2_atlas(void* const (&eyes)[2], const int32_t (&rects)[2][4], float (&uv)[4][4]) {
    uiAtlasAt_ = UINT64_MAX;  // (0.9.9: the UI mask's layout: set below for a fresh frame)
    const uint64_t epoch = w2Epoch_++;                  // (the eyes' copies since the last xrEndFrame are this frame's)
    if (!w2Settings_.on || !device_ || gaveUp_.load())  // (0.9.0: given up: the eyes as drawn)
        return nullptr;
    const bool reuse = w2Reuse_;
    if (!w2Pending_ && !reuse) {
        if (sceneWide_.widened && w2Capable_ && w2Fits_)
            w2_refuse("no record this frame (an eye's scene part not seen whole, or xrEndFrame for a frame already "
                      "composed)");
        return nullptr;
    }
    w2Pending_ = w2Reuse_ = false;
    if (!w2_on_render_thread())
        return nullptr;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    auto* context = context_;
    w1_views_off(context);
    if (!eyes[0] || !eyes[1] || !w2_tools()) {
        w2_refuse("no eye images, or W2's tools couldn't be made");
        return nullptr;
    }
    // The eye order: which of the game's eyes each submitted image is.
    const int seen[2] = {w2_eye_of(eyes[0]), w2_eye_of(eyes[1])};
    if (seen[0] >= 0 && seen[1] >= 0 && seen[0] != seen[1]) {
        const bool changed = w2ViewOfEye_[seen[0]] != 0 || !w2OrderSeen_;
        if (changed || !w2OrderSaid_) {
            w2OrderSaid_ = true;
            log(printf_string("W2 (session %u): the eye order seen in OpenComposite's copies of the eyes' finals: view 0 "
                              "(left) is the game's eye %d (drawn %s), view 1 its eye %d%s",
                              sessions_, seen[0], seen[0] == 0 ? "first" : "second", seen[1],
                              w2ViewOfEye_[seen[0]] != 0 ? " (it was assumed the other way: this frame refused, the next "
                                                           "drawn with it)"
                                                         : ""));
        }
        w2OrderSeen_ = true;
        if (w2ViewOfEye_[seen[0]] != 0) {
            w2ViewOfEye_[seen[0]] = 0;
            w2ViewOfEye_[seen[1]] = 1;
            w2_refuse("the eye order learned this frame differs from the one the frame was drawn with");
            return nullptr;
        }
    } else if (!w2OrderSeen_ && !w2OrderSaid_) {
        w2OrderSaid_ = true;
        log(printf_string("W2 (session %u): no copy of an eye's final into the submitted images seen yet: the eye order "
                          "ASSUMED (the game's first eye the left view) until one is",
                          sessions_));
    }
    int eyeOf[2];
    for (int e = 0; e < 2; ++e)
        eyeOf[w2Snap_[e].g.view] = e;
    if (!reuse && (w2Snap_[eyeOf[0]].g.view != 0 || w2Snap_[eyeOf[1]].g.view != 1)) {
        w2_refuse("the snapshots don't name both views");
        return nullptr;
    }
    // The atlas: the eye images' family.
    D3D11_TEXTURE2D_DESC ed[2] = {};
    static_cast<ID3D11Texture2D*>(eyes[0])->GetDesc(&ed[0]);
    static_cast<ID3D11Texture2D*>(eyes[1])->GetDesc(&ed[1]);
    DXGI_FORMAT typeless, unorm, t1, u1;
    eye_family(ed[0].Format, typeless, unorm);
    eye_family(ed[1].Format, t1, u1);
    if (typeless == DXGI_FORMAT_UNKNOWN || t1 != typeless || ed[0].SampleDesc.Count != 1 || ed[1].SampleDesc.Count != 1) {
        if (!w2FormatSaid_) {
            w2FormatSaid_ = true;
            log(printf_string("W2: the submitted eye images are format %u / %u x%u: W2 handles the 8-bit RGBA and BGRA "
                              "families only",
                              static_cast<unsigned>(ed[0].Format), static_cast<unsigned>(ed[1].Format),
                              ed[0].SampleDesc.Count));
        }
        w2_refuse("the eye images' format isn't one W2 handles");
        return nullptr;
    }
    const uint32_t eyeW[2] = {static_cast<uint32_t>(rects[0][2]), static_cast<uint32_t>(rects[1][2])},
                   eyeH[2] = {static_cast<uint32_t>(rects[0][3]), static_cast<uint32_t>(rects[1][3])};
    // The focus pictures' size: the frame's (both eyes drew at one size; a reused A/B frame keeps the atlas it had).
    const uint32_t fw = reuse && w2AtlasDesc_.w ? w2FocusFinal_[0].w : w2Snap_[0].g.fw,
                   fh = reuse && w2AtlasDesc_.w ? w2FocusFinal_[0].h : w2Snap_[0].g.fh;
    // The cell held at the largest focus view the launch can draw (0.9.1): one atlas size for the session, whatever the
    // live focus size (the core's focus_layer sizes its swapchain from it, qvfr_target_sizes). Within 8192 a cell.
    const uint32_t cellW = std::min<uint32_t>(w3Settings_.on ? w3Room_.maxFocusW : room_.focusW, 8192),
                   cellH = std::min<uint32_t>(w3Settings_.on ? w3Room_.maxFocusH : room_.focusH, 8192);
    const W2Atlas layout = w2_atlas_layout(eyeW, eyeH, fw, fh, cellW, cellH);
    if (!w2Atlas_ || w2AtlasDesc_.w != layout.w || w2AtlasDesc_.h != layout.h || w2AtlasFormat_ != static_cast<uint32_t>(typeless)) {
        drop(w2AtlasPostSrv_);
        drop(w2Atlas_);
        D3D11_TEXTURE2D_DESC td = {layout.w, layout.h, 1, 1, typeless, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = unorm;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &w2Atlas_)) ||
            FAILED(device_->CreateShaderResourceView(w2Atlas_, &sd, &w2AtlasPostSrv_))) {
            drop(w2AtlasPostSrv_);
            drop(w2Atlas_);
            w2_refuse("the atlas couldn't be made");
            return nullptr;
        }
        w2AtlasDesc_ = layout;
        w2AtlasCell_[0] = static_cast<int32_t>(layout.cw);
        w2AtlasCell_[1] = static_cast<int32_t>(layout.ch);
        w2AtlasFormat_ = static_cast<uint32_t>(typeless);
        log(printf_string("W2: the core composes from an atlas of W2's %ux%u (format %u): the eyes %ux%u / %ux%u on its "
                          "top row, their focus pictures %ux%u under them",
                          layout.w, layout.h, static_cast<unsigned>(typeless), eyeW[0], eyeH[0], eyeW[1], eyeH[1], fw, fh));
    }
    if (!reuse)
        for (int v = 0; v < 2; ++v)
            if (!w2_texture(w2FocusFinal_[v], fw, fh, unorm, true)) {
                w2_refuse("the focus pictures' textures couldn't be made");
                return nullptr;
            }
    w1_stamp(context, 8);
    ID3D11DeviceContext* d = deferred_;
    for (int v = 0; v < 2; ++v) {
        // Each eye from the game's own image: the submitted one is already released (Varjo's reads back black).
        ID3D11Resource* from = nullptr;
        UINT sub = 0;
        D3D11_BOX box = {};
        w2_eye_read(v, eyes[v], rects[v], epoch, typeless, from, sub, box);
        d->CopySubresourceRegion(w2Atlas_, 0, v * layout.cw, 0, 0, from, sub, &box);
    }
    bool compare = false, save = false;
    if (!reuse) {
        const UINT zeros[4] = {0, 0, 0, 0};
        uint32_t residual = w2Settings_.residualPercent;
        if (w3Settings_.on) {
            std::lock_guard<std::mutex> guard(w2Mutex_);
            residual = w3Residual_;
        }
        const float strength = static_cast<float>(residual) / 100.0f;
        for (int v = 0; v < 2; ++v) {
            const int e = eyeOf[v];
            const W2Eye& g = w2Snap_[e].g;
            compare = compare || g.compare;
            save = save || g.save;
            W2K k = {};
            k.src[0] = static_cast<int32_t>(v * layout.cw + g.fit[0]);
            k.src[1] = static_cast<int32_t>(g.fit[1]);
            k.region[0] = static_cast<int32_t>(g.fit[2]);
            k.region[1] = static_cast<int32_t>(g.fit[3]);
            // A focus pixel p: on the eye at f.xy + p * f.wh / (fw, fh) (0.9.12: the focus picture's size, not the
            // room's drawn one, which is smaller for the upscaler); its grid coordinate over the fit's rectangle.
            k.grid[0] = g.f.w / static_cast<float>(g.fw) / static_cast<float>(g.fit[2]) * kW2Grid;
            k.grid[1] = g.f.h / static_cast<float>(g.fh) / static_cast<float>(g.fit[3]) * kW2Grid;
            k.grid[2] = (g.f.x - static_cast<float>(g.fit[0])) / static_cast<float>(g.fit[2]) * kW2Grid - 0.5f;
            k.grid[3] = (g.f.y - static_cast<float>(g.fit[1])) / static_cast<float>(g.fit[3]) * kW2Grid - 0.5f;
            k.misc[0] = strength;
            k.misc[1] = w2Settings_.monotone ? 1.0f : 0.0f;
            // W4: the focus picture by the game's own post, replayed in the eye's post this frame (else the transfer).
            const bool replayed = w4_compose(d, v, e, g);
            ID3D11ShaderResourceView* none[4] = {};
            ID3D11UnorderedAccessView* noUav = nullptr;
            if (!replayed) {
            d->UpdateSubresource(w2K_, 0, nullptr, &k, 0, 0);
            // The fit: the eye's "before" against its final over the focus rectangle.
            d->ClearUnorderedAccessViewUint(w2AccUav_, zeros);
            const bool quantile = w2Settings_.lowQuantile && w2QuantileOk_;
            d->CSSetShader(quantile ? w2FitQCs_ : w2FitCs_, nullptr, 0);
            d->CSSetConstantBuffers(0, 1, &w2K_);
            ID3D11ShaderResourceView* fitIn[2] = {w2EyePre_[e].srv, w2AtlasPostSrv_};
            d->CSSetShaderResources(0, 2, fitIn);
            d->CSSetUnorderedAccessViews(0, 1, &w2AccUav_, nullptr);
            if (quantile)  // (64 x 64 pixels a group)
                d->Dispatch((g.fit[2] + 63) / 64, (g.fit[3] + 63) / 64, 1);
            else
                d->Dispatch((g.fit[2] + 15) / 16, (g.fit[3] + 15) / 16, 1);
            d->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            d->CSSetShaderResources(0, 4, none);
            // The curve.
            d->CSSetShader(quantile ? w2CurveQCs_ : w2CurveCs_, nullptr, 0);
            d->CSSetShaderResources(0, 1, &w2AccSrv_);
            d->CSSetUnorderedAccessViews(0, 1, &w2CurveUav_, nullptr);
            d->Dispatch(3, 1, 1);
            d->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            d->CSSetShaderResources(0, 4, none);
            // The residual.
            d->CSSetShader(w2ResidualCs_, nullptr, 0);
            ID3D11ShaderResourceView* resIn[3] = {w2EyePre_[e].srv, w2AtlasPostSrv_, w2CurveSrv_};
            d->CSSetShaderResources(0, 3, resIn);
            d->CSSetUnorderedAccessViews(0, 1, &w2ResidUav_, nullptr);
            d->Dispatch(kW2Grid, kW2Grid, 1);
            d->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            d->CSSetShaderResources(0, 4, none);
            d->CSSetShader(nullptr, nullptr, 0);
            // The focus picture: the room's colour through the curve and the residual.
            k.region[0] = static_cast<int32_t>(fw);
            k.region[1] = static_cast<int32_t>(fh);
            d->UpdateSubresource(w2K_, 0, nullptr, &k, 0, 0);
            d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            d->VSSetShader(w2Vs_, nullptr, 0);
            d->PSSetShader(w2ApplyPs_, nullptr, 0);
            d->PSSetConstantBuffers(0, 1, &w2K_);
            // (0.9.12: the focus colour the upscaler made at the eye's resolve, the one W4 reads too)
            ID3D11ShaderResourceView* focusIn = up_focus_picture(d, e, fw, fh, w2Snap_[e].frame);
            ID3D11ShaderResourceView* applyIn[4] = {focusIn ? focusIn : w2FocusPre_[e].srv, nullptr, w2CurveSrv_,
                                                    w2ResidSrv_};
            d->PSSetShaderResources(0, 4, applyIn);
            const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(fw), static_cast<float>(fh), 0, 1};
            d->RSSetViewports(1, &vp);
            d->OMSetRenderTargets(1, &w2FocusFinal_[v].rtv, nullptr);
            d->Draw(3, 0);
            d->OMSetRenderTargets(0, nullptr, nullptr);
            d->PSSetShaderResources(0, 4, none);
            }
            fence_focus_marker(d, v, e, fw, fh);  // (0.9.17: the fence cycle's marker, before the atlas takes it)
            d->CopySubresourceRegion(w2Atlas_, 0, v * layout.cw, layout.ch, 0, w2FocusFinal_[v].tex, 0, nullptr);
            // The eye's final over the focus rectangle, for the check and the pictures.
            if ((g.compare || g.save) && w2_texture(w2EyeCrop_[v], g.fit[2], g.fit[3], unorm, false)) {
                const D3D11_BOX box = {static_cast<UINT>(v * layout.cw + g.fit[0]), g.fit[1], 0,
                                       static_cast<UINT>(v * layout.cw + g.fit[0] + g.fit[2]), g.fit[1] + g.fit[3], 1};
                d->CopySubresourceRegion(w2EyeCrop_[v].tex, 0, 0, 0, 0, w2Atlas_, 0, &box);
            }
            if (w3Settings_.on && g.compare) {
                // W3's focus compare: the eye's final (A, in the atlas's cell v) against the focus picture (B) over the
                // focus rectangle and kW3Margin eye pixels round it (the seam).
                const int32_t shift[2] = {static_cast<int32_t>(v * layout.cw), 0};
                const int32_t bounds[4] = {0, 0, static_cast<int32_t>(eyeW[v]), static_cast<int32_t>(eyeH[v])};
                const int32_t x0 = static_cast<int32_t>(std::floor(g.f.x)) - kW3Margin,
                              y0 = static_cast<int32_t>(std::floor(g.f.y)) - kW3Margin;
                const int32_t region[4] = {x0, y0, static_cast<int32_t>(std::ceil(g.f.w)) + 2 * kW3Margin + 1,
                                           static_cast<int32_t>(std::ceil(g.f.h)) + 2 * kW3Margin + 1};
                if (W3Read* r = w3_measure(d, true, v, w2AtlasPostSrv_, shift, bounds, w2FocusFinal_[v].srv, g, region))
                    r->eye = e;
            }
            // W4's replay check: the post replayed on the eye's own scene over the focus rectangle vs its final (with the
            // self-checks, or alone to prove a chain found by structure).
            if (w3Settings_.on && (g.compare || g.proof))
                w4_check_measure(d, v, e, g, w2AtlasPostSrv_, v * layout.cw);
        }
    }
    ID3D11CommandList* list = nullptr;
    if (FAILED(d->FinishCommandList(FALSE, &list)) || !list) {
        w2_refuse("W2's command list couldn't be made");
        return nullptr;
    }
    context->ExecuteCommandList(list, TRUE);
    list->Release();
    w1_stamp(context, 9);
    if (!reuse && fenceOn_)  // (0.9.17: eye 0's focus picture into the fence measure)
        fence_focus_final(context, w2Snap_[0].g.view, w2Snap_[0].frame);
    if (!reuse) {
        w2ComposedFrame_ = w2Snap_[0].frame;
        for (int v = 0; v < 2 && compare; ++v) {
            const W2Eye& g = w2Snap_[eyeOf[v]].g;
            if (!g.compare || !w2EyeCrop_[v].tex)
                continue;
            // A: the eye's final over the fit's rectangle; B: the focus picture's matching part.
            // A: the eye's final's whole pixels inside the focus rectangle (in the crop of the fit's rectangle); B: the
            // focus picture's matching part.
            int32_t a[4], b[4];
            if (!w2_compare_rects(g.f, g.fv, offeredW_.load(), offeredH_.load(), 0, 0, a, b))
                continue;
            a[0] -= static_cast<int32_t>(g.fit[0]);
            a[1] -= static_cast<int32_t>(g.fit[1]);
            if (sqvfr::compare_regions(host_, context, w2EyeCrop_[v].tex, a, w2FocusFinal_[v].tex, b, kFocusTag[v]))
                log(printf_string("W2 compare queued (frame %llu, view %d = the game's eye %d): the focus picture (the "
                                  "transfer of the room) against the eye's final over the focus rectangle (%u,%u %ux%u): "
                                  "expected brightness and cell median 1.00 within %.2f, differing cells at most %.0f%%, "
                                  "alignment 0,0",
                                  static_cast<unsigned long long>(current_), v, eyeOf[v], g.fit[0], g.fit[1], g.fit[2],
                                  g.fit[3], kW2FocusBrightness, kW2FocusDiffering));
        }
        if (save)
            w2_save(context, eyeOf, layout);
    } else {
        ++w2c_.reused;
        ++w2Since_.reused;
    }
    std::memcpy(uv, layout.uv, sizeof(layout.uv));
    if (!reuse) {  // (0.9.9: the UI mask laid out as this atlas)
        uiAtlas_ = layout;
        uiAtlasEyeOf_[0] = eyeOf[0];
        uiAtlasEyeOf_[1] = eyeOf[1];
        uiAtlasAt_ = current_;
    }
    ++w2c_.composed;
    ++w2Since_.composed;
    if (w2c_.composed == 1)
        log(printf_string("W2 (session %u, frame %llu): the first four views handed to the core's compositor (views 0-1 "
                          "the eyes as submitted, 2-3 W2's focus pictures)",
                          sessions_, static_cast<unsigned long long>(current_)));
    const double ms = w2_ms_since(t0);
    w2c_.cpuMs += ms;
    w2Since_.cpuMs += ms;
    return w2Atlas_;
}

// ac_save on the ac_probe_at frames: view 0's eye final whole, its focus picture, and the focus picture beside the eye's
// final over the focus rectangle upscaled to the focus picture's size.
void W0::w2_save(ID3D11DeviceContext* context, const int (&eyeOf)[2], const W2Atlas& layout) {
    const W2Eye& g = w2Snap_[eyeOf[0]].g;
    const uint32_t fw = g.fw, fh = g.fh;
    const DXGI_FORMAT unorm = w2FocusFinal_[0].format;
    const auto n = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    if (!w2EyeCrop_[0].tex || !w2_texture(w2Composite_, 2 * fw, fh, unorm, true) ||
        !w2_texture(w2EyeFull_, layout.cw, layout.ch, unorm, false))
        return;
    ID3D11DeviceContext* d = deferred_;
    const D3D11_BOX eyeBox = {0, 0, 0, layout.cw, layout.ch, 1};
    d->CopySubresourceRegion(w2EyeFull_.tex, 0, 0, 0, 0, w2Atlas_, 0, &eyeBox);
    d->CopySubresourceRegion(w2Composite_.tex, 0, 0, 0, 0, w2FocusFinal_[0].tex, 0, nullptr);
    W2K k = {};
    k.misc[0] = static_cast<float>(fw);
    k.misc[1] = 0;
    k.misc[2] = static_cast<float>(fw);
    k.misc[3] = static_cast<float>(fh);
    d->UpdateSubresource(w2K_, 0, nullptr, &k, 0, 0);
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->VSSetShader(w2Vs_, nullptr, 0);
    d->PSSetShader(w2UpscalePs_, nullptr, 0);
    d->PSSetConstantBuffers(0, 1, &w2K_);
    d->PSSetShaderResources(0, 1, &w2EyeCrop_[0].srv);
    d->PSSetSamplers(0, 1, &w2Sampler_);
    const D3D11_VIEWPORT vp = {static_cast<float>(fw), 0, static_cast<float>(fw), static_cast<float>(fh), 0, 1};
    d->RSSetViewports(1, &vp);
    d->OMSetRenderTargets(1, &w2Composite_.rtv, nullptr);
    d->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    if (FAILED(d->FinishCommandList(FALSE, &list)) || !list)
        return;
    context->ExecuteCommandList(list, TRUE);
    list->Release();
    const int32_t eyeRect[4] = {0, 0, static_cast<int32_t>(offeredW_.load()), static_cast<int32_t>(offeredH_.load())};
    const int32_t focusRect[4] = {0, 0, static_cast<int32_t>(fw), static_cast<int32_t>(fh)};
    const int32_t pairRect[4] = {0, 0, static_cast<int32_t>(2 * fw), static_cast<int32_t>(fh)};
    // (the side-by-side first: at most 4 saves wait at once)
    const bool c = sqvfr::save_region(
        host_, context, w2Composite_.tex, pairRect,
        printf_string("ac-W2-focus-final-and-eye-crop-upscaled-view0-scene-frame%llu", n).c_str());
    const bool b = sqvfr::save_region(host_, context, w2FocusFinal_[0].tex, focusRect,
                                      printf_string("ac-W2-focus-final-view0-scene-frame%llu", n).c_str());
    const bool a = sqvfr::save_region(host_, context, w2EyeFull_.tex, eyeRect,
                                      printf_string("ac-W2-eye-final-view0-scene-frame%llu", n).c_str());
    log(printf_string("ac_save (scene frame %llu): view 0's eye final %s, its focus picture %s, and the focus picture "
                      "(left) beside the eye's final over the focus rectangle %u,%u %ux%u upscaled to %ux%u (right) %s "
                      "(the \"save\" lines name the files)",
                      n, a ? "queued" : "NOT queued", b ? "queued" : "NOT queued", g.fit[0], g.fit[1], g.fit[2], g.fit[3],
                      fw, fh, c ? "queued" : "NOT queued"));
}

// ---- The compares' results, the census, the verdict ----

void W0::w2_collect(ID3D11DeviceContext* context) {
    for (int i = 0; i < 2; ++i)
        for (int kind = 0; kind < 2; ++kind) {
            const char* tag = kind ? kSceneTag[i] : kFocusTag[i];
            SqvfrCompareResult r;
            while (sqvfr::compare_result(host_, context, tag, r)) {
                const bool focus = kind == 0;
                const bool ok = w2_compare_pass(focus, r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy);
                (focus ? w2Focus_ : w2Scene_).add(r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy, ok);
                log(printf_string("W2 compare result (%s %d, %s): B / A: brightness %.5f, cell median %.5f, differing "
                                  "%.2f%% of the cells, best alignment %d,%d; luminance means A %.4f / B %.4f -> %s",
                                  focus ? "view" : "eye", i,
                                  focus ? "the focus picture vs the eye's final" : "the room vs the eye's scene colour",
                                  r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy, r.meanA, r.meanB,
                                  ok ? (focus ? "PASS (the focus picture looks like the eye's final there)"
                                              : "PASS (the focus camera shows the eye's scene there)")
                                     : (focus ? "FAIL (the focus picture's look is off the eye's final)"
                                              : "FAIL (the focus camera isn't showing the eye's scene there)")) +
                    (w3Settings_.on ? " [W2's rule: for reference only with W3; W3's own compare decides]" : ""));
            }
        }
}

// The census of the draws outside the doubled scene parts (what the transfer has to stand in for), by pass.
void W0::w2_census_draw() {
    if (w2Settings_.on && w2Pass_.open)
        ++w2Pass_.draws;
}

void W0::w2_pass_start() {
    if (!w2Settings_.on)
        return;
    w2_pass_done();
    w2Pass_.frame = current_;
    w2Pass_.eye = tracker_.eye();
    w2Pass_.phase = tracker_.phase();
    w2Pass_.kind = boundKind_;
    w2Pass_.format = boundFormat_;
    w2Pass_.w = boundW_;
    w2Pass_.h = boundH_;
    w2Pass_.draws = 0;
    w2Pass_.open = true;
}

void W0::w2_pass_done() {
    if (!w2Pass_.open)
        return;
    w2Pass_.open = false;
    const W2Pass& p = w2Pass_;
    W2Census* cs[2] = {&w2Census_, &w2CensusSince_};
    const bool scene = p.phase == Phase::Scene && (p.kind == BindKind::Scene || p.kind == BindKind::SceneLike);
    for (W2Census* c : cs) {
        if (p.eye < 0) {
            c->outsideDraws += p.draws;
            ++c->outsidePasses;
        } else if (scene) {
            c->sceneDraws += p.draws;
        } else if (p.phase == Phase::Scene) {
            c->sideDraws += p.draws;
            ++c->sidePasses;
        } else {
            c->postDraws += p.draws;
            ++c->postPasses;
            if (p.draws > 1)
                c->postMultiDraws += p.draws;
            if (p.kind == BindKind::Final8)
                ++c->final8Passes;
        }
    }
    if (p.eye >= 0 && !scene && p.draws > 1 && w2PassesSaid_.size() < 12) {
        const std::string id = printf_string("%s eye %d: %llu draws into %s %ux%u%s", p.phase == Phase::Post ? "post" : "side",
                                             p.eye, static_cast<unsigned long long>(p.draws),
                                             format_name(p.format).c_str(), p.w, p.h,
                                             p.kind == BindKind::Final8 ? " (the eye's 8-bit final)" : "");
        const std::string key = printf_string("%d/%u/%u/%u/%d", static_cast<int>(p.phase), p.format, p.w, p.h, p.eye);
        if (std::find(w2PassesSaid_.begin(), w2PassesSaid_.end(), key) == w2PassesSaid_.end()) {
            w2PassesSaid_.push_back(key);
            log(printf_string("W2 census (session %u, frame %llu): a pass outside the doubled scene part with more than one "
                              "draw: %s (in the eye only: not in the focus picture unless the transfer carries it)",
                              sessions_, static_cast<unsigned long long>(p.frame), id.c_str()));
        }
    }
}

std::string W0::w2_census_text(const W2Census& c, uint64_t frames, const char* over) const {
    const double f = frames ? static_cast<double>(frames) : 1.0;
    return printf_string(
        "W2 census (%s, %llu frames): draws a frame: the doubled scene parts %.1f (drawn into the focus view too); OUTSIDE "
        "them, in the eye only: side passes %.1f draws in %.1f passes, the posts %.1f draws in %.1f passes (%.1f draws in "
        "passes of more than one draw; %.2f eye-size 8-bit passes), outside the eyes %.1f draws in %.1f passes (shadows, "
        "the mirror, the cube map, the UI's own targets: shared, or composited into the eye by a post pass)",
        over, static_cast<unsigned long long>(frames), static_cast<double>(c.sceneDraws) / f,
        static_cast<double>(c.sideDraws) / f, static_cast<double>(c.sidePasses) / f, static_cast<double>(c.postDraws) / f,
        static_cast<double>(c.postPasses) / f, static_cast<double>(c.postMultiDraws) / f,
        static_cast<double>(c.final8Passes) / f, static_cast<double>(c.outsideDraws) / f,
        static_cast<double>(c.outsidePasses) / f);
}

W2Tally W0::w2_tally() const {
    W2Tally t;
    t.sceneFrames = counts_.sceneFrames;
    t.composed = w2c_.composed;
    t.notComposed = w2c_.notComposed;
    t.reused = w2c_.reused;
    t.eyeOrderSeen = w2OrderSeen_;
    t.eyeOrderAssumed = !w2OrderSeen_;
    t.fits = w2Fits_;
    t.focusW = w2Frame_[0].fw ? w2Frame_[0].fw : room_.focusW;
    t.focusH = w2Frame_[0].fh ? w2Frame_[0].fh : room_.focusH;
    t.roomW = room_.width;
    t.density = w2Frame_[0].valid && w2Frame_[0].f.w > 0 ? w2Frame_[0].fv.w / w2Frame_[0].f.w : 0;
    t.focus = w2Focus_;
    t.scene = w2Scene_;
    const double frames = w2c_.frames ? static_cast<double>(w2c_.frames) : 1.0;
    t.cpuMs = w2c_.cpuMs / frames;
    t.gpuTransferFrames = w2c_.gpuTransferFrames;
    t.gpuTransferMs = w2c_.gpuTransferFrames ? w2c_.gpuTransfer / static_cast<double>(w2c_.gpuTransferFrames) : 0;
    const W1Tally w1 = w1_tally();
    t.coverage = w1.sceneDraws ? 100.0 * static_cast<double>(w1.doubled) / static_cast<double>(w1.sceneDraws) : 0;
    t.gpuOn = w1.gpuOn;
    t.gpuOff = w1.gpuOff;
    t.gpuOnFrames = w1.gpuOnFrames;
    t.gpuOffFrames = w1.gpuOffFrames;
    t.positionNoTwin = w1.positionNoTwin;
    t.projection = w2ProjectionMatch_;
    return t;
}

void W0::w2_summary(uint64_t frames) {
    if (!w2Settings_.on)
        return;
    const W2Counts& s = w2Since_;
    const double f = frames ? static_cast<double>(frames) : 1.0;
    log(printf_string("summary frame %llu: W2: composed %llu frames (%llu with the frame before's focus picture), refused "
                      "%llu; draws with another viewport than the eye's (their own remap) %llu; W2's own CPU time %.3f ms a "
                      "frame; the snapshots and the transfer on the GPU %s; compares so far: %s, %s",
                      static_cast<unsigned long long>(current_), static_cast<unsigned long long>(s.composed),
                      static_cast<unsigned long long>(s.reused), static_cast<unsigned long long>(s.notComposed),
                      static_cast<unsigned long long>(w2c_.otherViewportDraws), s.cpuMs / f,
                      s.gpuTransferFrames
                          ? printf_string("%.3f ms a frame (%llu timed)", s.gpuTransfer / static_cast<double>(s.gpuTransferFrames),
                                          static_cast<unsigned long long>(s.gpuTransferFrames))
                                .c_str()
                          : "not timed yet",
                      w2Focus_.text("focus picture").c_str(), w2Scene_.text("room vs eye").c_str()));
    log(printf_string(
        "summary frame %llu: W2: the atlas's eyes read from the game's own images %llu times (direct %llu, "
        "held copy %llu), from the swapchain images %llu (ac_w2_eye_source %u)",
        static_cast<unsigned long long>(current_), static_cast<unsigned long long>(s.eyeReads[1] + s.eyeReads[2]),
        static_cast<unsigned long long>(s.eyeReads[1]), static_cast<unsigned long long>(s.eyeReads[2]),
        static_cast<unsigned long long>(s.eyeReads[0]), w2Settings_.eyeSource));
    log(w2_census_text(w2CensusSince_, frames, "since the last summary"));
    w4_summary(frames);
    if (w3Settings_.on)
        log(printf_string("summary frame %llu: W3: the focus view %ux%u, %llu frames following (%llu from a gaze sample), "
                          "largest move in a frame %.2f deg, stale %llu, late %llu, live size changes %llu, clamped frames "
                          "%llu, record checks %llu (%llu mismatched); %s; %s",
                          static_cast<unsigned long long>(current_), w3LastW_, w3LastH_,
                          static_cast<unsigned long long>(w3c_.followFrames), static_cast<unsigned long long>(w3c_.gazeFrames),
                          w3c_.maxMoveDeg, static_cast<unsigned long long>(w3c_.staleGaze),
                          static_cast<unsigned long long>(w3c_.lateGaze), static_cast<unsigned long long>(w3c_.sizeChanges),
                          static_cast<unsigned long long>(w3c_.clamps), static_cast<unsigned long long>(w3c_.recordChecks),
                          static_cast<unsigned long long>(w3c_.recordMismatch),
                          w3FocusC_.text("W3 focus picture", true).c_str(), w3SceneC_.text("W3 scene colour", false).c_str()));
    if (w3Settings_.on)
        log(printf_string("summary frame %llu: W3: %s", static_cast<unsigned long long>(current_),
                          w3_latency_text(w3Latency_).c_str()));
    w2Since_ = W2Counts();
    w2CensusSince_ = W2Census();
}

void W0::w2_verdict_now() {
    if (!w2Settings_.on || w2VerdictSaid_ || !settings_.checks)
        return;
    w2VerdictSaid_ = true;
    log(w2_census_text(w2Census_, w2c_.frames, "the session so far"));
    bool pass = false;
    log(w3Settings_.on ? w3_verdict(w3_tally(), pass) : w2_verdict(w2_tally(), pass));
    if (w4Settings_.on) {
        bool w4Pass = false;
        log(w4_verdict(w4_tally(), w4Pass));
    }
    if (w5Settings_.on && w1Settings_.on) {
        bool w5Pass = false;
        log(w5_verdict(w5_tally(), w5Pass));
    }
}

// ---- W3: the measure, its reads, the tally ----

bool W0::w3_tools() {
    if (w3ToolsTried_)
        return w3ToolsOk_;
    w3ToolsTried_ = true;
    ID3DBlob *cs = nullptr, *errors = nullptr;
    bool ok = SUCCEEDED(D3DCompile(kW3Shaders, sizeof(kW3Shaders) - 1, "ac_w3", nullptr, nullptr, "Measure", "cs_5_0", 0, 0,
                                   &cs, &errors)) &&
              cs && device_ &&
              SUCCEEDED(device_->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &w3MeasureCs_));
    drop(cs);
    drop(errors);
    D3D11_BUFFER_DESC kd = {sizeof(W3K), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ok = ok && SUCCEEDED(device_->CreateBuffer(&kd, nullptr, &w3K_));
    w3ToolsOk_ = ok && w2Sampler_;
    if (!w3ToolsOk_)
        log("W3: its measure's shader or buffer couldn't be made: W3's compares not measured");
    return w3ToolsOk_;
}

W0::W3Read* W0::w3_measure(ID3D11DeviceContext* d, bool focus, int view, ID3D11ShaderResourceView* a,
                           const int32_t (&aShift)[2], const int32_t (&aBounds)[4], ID3D11ShaderResourceView* b,
                           const W2Eye& g, const int32_t (&region)[4], int kind, const float* bShift) {
    // (0.9.14: W4's pass checks, kind 3, have their own room: two eyes' chains, so the compares keep theirs)
    const bool passCheck = kind == 3;
    const auto inFlight =
        std::count_if(w3Reads_.begin(), w3Reads_.end(), [&](const W3Read& q) { return (q.kind == 3) == passCheck; });
    if (!a || !b || !w3_tools() || inFlight >= (passCheck ? 2 * (kW4Roles + kW4MaxExtra) : 8) || region[2] < 16 ||
        region[3] < 16)
        return nullptr;
    const uint32_t gw = static_cast<uint32_t>(region[2]) / kW3Cell, gh = static_cast<uint32_t>(region[3]) / kW3Cell;
    W3Read r;
    r.gw = gw;
    r.gh = gh;
    r.frame = current_;
    r.focus = focus;
    r.view = view;
    r.kind = kind >= 0 ? kind : focus ? 1 : 0;
    // 0.9.5: where the grid lies, and the room's compares (the scene colour, the focus picture) over the shape alone
    // while the mask was drawn for this view this frame (or the one before: the atlas comes at the frame's end).
    r.origin[0] = region[0];
    r.origin[1] = region[1];
    r.f[0] = g.f.x;
    r.f[1] = g.f.y;
    r.f[2] = g.f.w;
    r.f[3] = g.f.h;
    r.fw = g.fw;
    r.fh = g.fh;
    if (r.kind != 2 && view >= 0 && view <= 1 && maskDrawnView_[view] != UINT64_MAX && maskDrawnView_[view] + 1 >= current_)
        r.maskOutside = maskOutside_;
    D3D11_TEXTURE2D_DESC td = {2 * gw, gh, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    ID3D11UnorderedAccessView* uav = nullptr;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &r.out)) ||
        FAILED(device_->CreateUnorderedAccessView(r.out, nullptr, &uav))) {
        drop(r.out);
        return nullptr;
    }
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &r.staging))) {
        drop(uav);
        drop(r.out);
        return nullptr;
    }
    // B's taps a side: one per focus texel of the cell (0.9.0: each tap decoded to linear light before the average, so a
    // tap blending texels in stored values stays small), 2 to 16.
    const float sx = g.f.w > 0 ? static_cast<float>(g.fw) / g.f.w : 1.0f;
    const int taps = std::clamp(static_cast<int>(std::ceil(kW3Cell * sx)), 2, 16);
    W3K k = {};
    k.grid[0] = region[0];
    k.grid[1] = region[1];
    k.grid[2] = static_cast<int32_t>(gw);
    k.grid[3] = static_cast<int32_t>(gh);
    k.amap[0] = aShift[0];
    k.amap[1] = aShift[1];
    k.amap[2] = static_cast<int32_t>(kW3Cell);
    k.amap[3] = focus ? 0 : 1;
    std::memcpy(k.abounds, aBounds, sizeof(k.abounds));
    k.f[0] = g.f.x;
    k.f[1] = g.f.y;
    k.f[2] = g.f.w;
    k.f[3] = g.f.h;
    k.taps[0] = static_cast<float>(taps);
    if (bShift) {
        k.taps[1] = r.bShift[0] = bShift[0];
        k.taps[2] = r.bShift[1] = bShift[1];
    }
    d->UpdateSubresource(w3K_, 0, nullptr, &k, 0, 0);
    d->CSSetShader(w3MeasureCs_, nullptr, 0);
    d->CSSetConstantBuffers(0, 1, &w3K_);
    ID3D11ShaderResourceView* in[2] = {a, b};
    d->CSSetShaderResources(0, 2, in);
    d->CSSetSamplers(0, 1, &w2Sampler_);
    d->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    d->Dispatch((gw + 7) / 8, (gh + 7) / 8, 1);
    ID3D11UnorderedAccessView* noUav = nullptr;
    ID3D11ShaderResourceView* none[2] = {};
    d->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    d->CSSetShaderResources(0, 2, none);
    d->CSSetShader(nullptr, nullptr, 0);
    d->CopyResource(r.staging, r.out);
    drop(uav);
    // W4 with ac_save: the pair this measure compares (A over its region, B whole), kept until its result, saved if it
    // fails (kW4SaveFailMax a session).
    if (w4Settings_.on && settings_.save && (r.kind == 1 || r.kind == 2) && w4SavedFails_ < 3)
        w3_keep_pair(d, r, a, aShift, aBounds, b, region);
    w3Reads_.push_back(r);
    return &w3Reads_.back();
}

void W0::w3_keep_pair(ID3D11DeviceContext* d, W3Read& r, ID3D11ShaderResourceView* a, const int32_t (&aShift)[2],
                      const int32_t (&aBounds)[4], ID3D11ShaderResourceView* b, const int32_t (&region)[4]) {
    const auto copy_of = [&](ID3D11ShaderResourceView* v, const int32_t (&box)[4], ID3D11Texture2D*& out) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        v->GetDesc(&sd);
        ID3D11Resource* res = nullptr;
        v->GetResource(&res);
        const bool ok8 = sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM || sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
        if (res && ok8 && box[2] > 0 && box[3] > 0) {
            D3D11_TEXTURE2D_DESC td = {static_cast<UINT>(box[2]), static_cast<UINT>(box[3]), 1, 1, sd.Format, {1, 0},
                                       D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
            if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &out))) {
                const D3D11_BOX bx = {static_cast<UINT>(box[0]), static_cast<UINT>(box[1]), 0,
                                      static_cast<UINT>(box[0] + box[2]), static_cast<UINT>(box[1] + box[3]), 1};
                d->CopySubresourceRegion(out, 0, 0, 0, 0, res, 0, &bx);
            }
        }
        drop(res);
    };
    // A: the region (eye pixels) inside A's bounds, at its texels (+ the shift).
    const int32_t x0 = std::max(region[0], aBounds[0]), y0 = std::max(region[1], aBounds[1]);
    const int32_t x1 = std::min(region[0] + region[2], aBounds[2]), y1 = std::min(region[1] + region[3], aBounds[3]);
    const int32_t abox[4] = {x0 + aShift[0], y0 + aShift[1], x1 - x0, y1 - y0};
    copy_of(a, abox, r.saveA);
    r.saveARect[0] = r.saveARect[1] = 0;
    r.saveARect[2] = abox[2];
    r.saveARect[3] = abox[3];
    ID3D11Resource* bres = nullptr;
    b->GetResource(&bres);
    ID3D11Texture2D* bt = nullptr;
    if (bres && SUCCEEDED(bres->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bt))) && bt) {
        D3D11_TEXTURE2D_DESC bd = {};
        bt->GetDesc(&bd);
        const int32_t bbox[4] = {0, 0, static_cast<int32_t>(bd.Width), static_cast<int32_t>(bd.Height)};
        copy_of(b, bbox, r.saveB);
        r.saveBRect[2] = bbox[2];
        r.saveBRect[3] = bbox[3];
        bt->Release();
    }
    drop(bres);
}

// The measures that came back (never waiting on the GPU; `all` false): their numbers, the verdict on each, a line.
void W0::w3_read(ID3D11DeviceContext* context, bool all) {
    for (auto it = w3Reads_.begin(); it != w3Reads_.end();) {
        W3Read& r = *it;
        if (!all && current_ < r.frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(r.staging, 0, D3D11_MAP_READ, all ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < r.frame + 300) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            std::vector<W3Cell> cells(static_cast<size_t>(r.gw) * r.gh);
            for (uint32_t y = 0; y < r.gh; ++y) {
                const auto* row = reinterpret_cast<const float*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
                for (uint32_t x = 0; x < r.gw; ++x) {
                    W3Cell& c = cells[static_cast<size_t>(y) * r.gw + x];
                    std::memcpy(c.a, row + 4 * x, 3 * sizeof(float));
                    c.av = row[4 * x + 3];
                    std::memcpy(c.b, row + 4 * (r.gw + x), 3 * sizeof(float));
                    c.bv = row[4 * (r.gw + x) + 3];
                }
            }
            context->Unmap(r.staging, 0);
            const uint64_t cut = r.maskOutside ? mask_restrict_cells(cells.data(), r.gw, r.gh, r.origin, kW3Cell, r.f,
                                                                     *r.maskOutside)
                                               : 0;
            const W3Measure ms = acmod::w3_measure(cells.data(), r.gw, r.gh, r.focus);
            std::string why;
            if (r.kind == 3) {  // 0.9.14: W4's pass check (log only)
                const std::string pass = r.passSlot < kW4Roles
                                             ? std::string(w4_role_name(static_cast<W4Role>(r.passSlot)))
                                             : printf_string("extra %d", r.passSlot - kW4Roles + 1);
                log(printf_string(
                    "W4 pass check (session %u, frame %llu, view %d, chain %016llx): %s %s (pixel shader, "
                    "%s): mean %.2f, 95th percentile %.2f, worst %.1f 8-bit steps (%s); pass %d of %d, the "
                    "game's output at its draw vs the replay check's, %zu cells, the game's eye %d",
                    sessions_, static_cast<unsigned long long>(r.frame), r.view, static_cast<unsigned long long>(r.sig),
                    pass.c_str(), w4_name_of(r.passHash).c_str(), w4_by_name(r.passBy), ms.mean, ms.p95, ms.worst,
                    r.passHdr ? "tone mapped" : "as stored", r.passIndex, r.passOf, ms.cells, r.eye));
            } else if (r.kind == 2) {  // W4's replay check: its own rule
                const bool ok = w4_check_pass(ms, &why, r.extras);
                w4Check_.add(ms, ok);
                w4_prove(r.sig, r.known, ok, ms, r.frame);
                log(printf_string(
                    "W4 replay check (frame %llu, view %d = the game's eye %d, the post replayed on the eye's "
                    "own scene%s over the focus rectangle vs the eye's final): %s -> %s",
                    static_cast<unsigned long long>(r.frame), r.view, r.eye,
                    r.upEye ? " as its post read it (upscaled in place)" : "", w3_measure_text(true, ms).c_str(),
                    ok ? "PASS" : ("FAIL (" + why + ")").c_str()));
                w4_result(r, ms, ok);
                if (!ok)
                    w3_save_pair(context, r, "W4-replay-check");
            } else {
            const bool ok = w3_measure_pass(r.focus, ms, &why);
            (r.focus ? w3FocusC_ : w3SceneC_).add(ms, ok);
            w5_compare(r.frame, ok);  // (W5: per backend)
            gateSweep_.compare(r.fw, r.fh, ok);  // (0.9.5: per live size)
            if (r.maskOutside)
                (ok ? maskT_.comparesPass : maskT_.comparesFail) += 1;
            log(printf_string("W3 compare (frame %llu, %s %d, %s%s%s): %s -> %s",
                              static_cast<unsigned long long>(r.frame), r.focus ? "view" : "eye", r.view,
                              r.focus ? "the focus picture vs the eye's final, as displayed"
                                      : "the room vs the eye's scene colour, tone mapped",
                              !r.focus && (r.bShift[0] != 0 || r.bShift[1] != 0)
                                  ? printf_string(", the views' jitter difference taken out (the room read %+.5f,%+.5f "
                                                  "of the box)",
                                                  r.bShift[0], r.bShift[1])
                                        .c_str()
                                  : "",
                              r.maskOutside
                                  ? printf_string(", masked: the shape's cells only, %llu outside it left out",
                                                  static_cast<unsigned long long>(cut))
                                        .c_str()
                                  : "",
                              w3_measure_text(r.focus, ms).c_str(), ok ? "PASS" : ("FAIL (" + why + ")").c_str()));
            w4_result(r, ms, ok);
            if (!ok && r.focus)
                w3_save_pair(context, r, "focus-picture");
            }
        } else {
            log(printf_string("W3 compare (frame %llu): couldn't be read back", static_cast<unsigned long long>(r.frame)));
        }
        drop(r.staging);
        drop(r.out);
        drop(r.saveA);
        drop(r.saveB);
        const bool passCheck = r.kind == 3;
        it = w3Reads_.erase(it);
        // (the pass checks' copies kept only while a measure may still read them)
        if (passCheck && std::none_of(w3Reads_.begin(), w3Reads_.end(), [](const W3Read& q) { return q.kind == 3; }))
            w4_drop_snaps();
    }
}

W3Tally W0::w3_tally() const {
    W3Tally t;
    t.w2 = w2_tally();
    t.room = w3Room_;
    t.follow = w3Follow_;
    t.followFrames = w3c_.followFrames;
    t.gazeFrames = w3c_.gazeFrames;
    t.maxMoveDeg = w3c_.maxMoveDeg;
    t.staleGaze = w3c_.staleGaze;
    t.lateGaze = w3c_.lateGaze;
    t.sizeChanges = w3c_.sizeChanges;
    t.clamps = w3c_.clamps;
    t.focusW = t.w2.focusW;
    t.focusH = t.w2.focusH;
    t.recordChecks = w3c_.recordChecks;
    t.drawnRecordMismatch = w3c_.recordMismatch;
    t.focus = w3FocusC_;
    t.scene = w3SceneC_;
    t.vramMiB = static_cast<double>(w2_service_count(host_, SQVFR_MVS_COUNT_WIDENED_EXTRA_BYTES)) / 1048576.0;
    return t;
}

}  // namespace acmod
