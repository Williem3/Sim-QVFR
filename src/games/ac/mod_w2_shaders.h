// Assetto Corsa's mod: W2's transfer shaders (mod_w2.cpp compiles them).
#pragma once

#include "mod_w2_logic.h"

namespace acmod {

namespace w2_impl {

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

}  // namespace w2_impl

}  // namespace acmod
