// Sharpening's HLSL, one source for every compositor that sharpens the focus view: the core's compose shader
// (compose_shader.h: D3D12 and D3D11) and rFactor 2's own (games/rf2/compositor.h). Each shader joins kCasHlsl to its
// own pieces at compile time (hlsl_join), so it stays one constant string, compiled as before.
//
// HDR switch: a shader whose views hold HDR values (rFactor 2's float scene) has "#define CAS_HDR 1" ahead of this
// source. CAS then works on the values compressed into 0..1 (v / (1 + v)) and expands its result again (t / (1 - t), t
// at most 0.9995). Without it (0, the default) the views' values are read clamped to 0..1, as CAS wants them.
#pragma once

#include <cstddef>

namespace simqvfr {

// A shader's source joined from pieces: `text`, NUL-terminated (sizeof(text) - 1 its length, as a string literal's).
template <std::size_t N>
struct HlslText {
    char text[N];
};

// The string literals (or char arrays) `parts` joined at compile time, one NUL at the end. MSVC takes a string literal
// of at most 16 KB (adjacent ones joined up to 64 KB); a piece here is any of those.
template <std::size_t... N>
constexpr HlslText<(N + ...) - sizeof...(N) + 1> hlsl_join(const char (&... parts)[N]) {
    HlslText<(N + ...) - sizeof...(N) + 1> out{};
    const char* const pieces[] = {parts...};
    const std::size_t lengths[] = {(N - 1)...};
    std::size_t at = 0;
    for (std::size_t p = 0; p < sizeof...(N); ++p)
        for (std::size_t i = 0; i < lengths[p]; ++i)
            out.text[at++] = pieces[p][i];
    out.text[at] = '\0';
    return out;
}

inline constexpr char kCasHlsl[] = R"(
// Sharpening: AMD FidelityFX CAS (Contrast Adaptive Sharpening, ffx_cas.h 1.20190610; Copyright (c) 2017-2019 Advanced
// Micro Devices, Inc., MIT: third_party/fidelityfx-cas/LICENSE.txt) in its scaling form, as the focus view's resampling
// filter in place of bilinear, so it costs no pass of its own. Each of the four texels around the point is sharpened
// against its cross of neighbours by the room its contrast leaves (little at an edge already near full contrast, so no
// halos), then the four are blended as bilinear blends them, thin edges favoured (by green, as CAS). Each channel is
// weighted on its own (CAS_SLOW's form; CAS's default reuses green's weights). One to one (the focus layer) it is CAS's
// plain sharpening filter. CAS wants linear values in 0..1: the views' sRGB formats read linear (CAS_HDR: compressed
// into 0..1 first). The taps stay inside `src` (a region of the texture in texture coordinates; `size` its texels).
// `sharpness` is CAS's own sharpness, as other CAS sharpeners take it: above 0, its lobe from -1/8 to -1/5 (ffx_cas.h's
// -1/lerp(8, 5, sharpness)); 0 off. `fade` scales the lobe (the focus view's feather weight).
#ifndef CAS_HDR
#define CAS_HDR 0
#endif
float cas_peak(float sharpness, float fade) {
    return sharpness > 0 ? -fade / lerp(8.0, 5.0, saturate(sharpness)) : 0;
}
// One texel, its position clamped into `box`; CAS_HDR: its colour compressed into 0..1.
float4 cas_load(Texture2D t, int2 p, int4 box) {
#if CAS_HDR
    const float4 v = t.Load(int3(clamp(p, box.xy, box.zw), 0));
    const float3 c = max(v.rgb, 0);
    return float4(c / (1 + c), v.a);
#else
    return saturate(t.Load(int3(clamp(p, box.xy, box.zw), 0)));
#endif
}
// CAS's scaling filter at `uv`, its lobe `peak` (cas_peak).
float4 cas_sample(Texture2D t, float2 uv, float4 src, float2 size, float peak) {
    const int4 box = int4(int2(floor(src.xy * size + 0.5)), int2(floor((src.xy + src.zw) * size + 0.5)) - 1);
    float2 pp = uv * size - 0.5;
    const float2 fp = floor(pp);
    pp -= fp;
    const int2 sp = int2(fp);
    //    b c
    //  e f g h
    //  i j k l
    //    n o
    const float3 b = cas_load(t, sp + int2(0, -1), box).rgb, c = cas_load(t, sp + int2(1, -1), box).rgb;
    const float3 e = cas_load(t, sp + int2(-1, 0), box).rgb, h = cas_load(t, sp + int2(2, 0), box).rgb;
    const float3 i = cas_load(t, sp + int2(-1, 1), box).rgb, l = cas_load(t, sp + int2(2, 1), box).rgb;
    const float3 n = cas_load(t, sp + int2(0, 2), box).rgb, o = cas_load(t, sp + int2(1, 2), box).rgb;
    const float4 f4 = cas_load(t, sp, box), g4 = cas_load(t, sp + int2(1, 0), box);
    const float4 j4 = cas_load(t, sp + int2(0, 1), box), k4 = cas_load(t, sp + int2(1, 1), box);
    const float3 f = f4.rgb, g = g4.rgb, j = j4.rgb, k = k4.rgb;
    // Each of f, g, j, k: the least and most of its cross.
    const float3 mnf = min(min(min(b, e), min(f, g)), j), mxf = max(max(max(b, e), max(f, g)), j);
    const float3 mng = min(min(min(c, f), min(g, h)), k), mxg = max(max(max(c, f), max(g, h)), k);
    const float3 mnj = min(min(min(f, i), min(j, k)), n), mxj = max(max(max(f, i), max(j, k)), n);
    const float3 mnk = min(min(min(g, j), min(k, l)), o), mxk = max(max(max(g, j), max(k, l)), o);
    // The room to the signal's limits over the largest, shaped: each texel's neighbours' (negative) weight.
    const float3 wf = peak * sqrt(saturate(min(mnf, 1 - mxf) / max(mxf, 1e-5)));
    const float3 wg = peak * sqrt(saturate(min(mng, 1 - mxg) / max(mxg, 1e-5)));
    const float3 wj = peak * sqrt(saturate(min(mnj, 1 - mxj) / max(mxj, 1e-5)));
    const float3 wk = peak * sqrt(saturate(min(mnk, 1 - mxk) / max(mxk, 1e-5)));
    // The bilinear weights, each over its texel's contrast (green): thin lines keep their edges through the blend.
    const float thin = 1.0 / 32;
    const float s = (1 - pp.x) * (1 - pp.y) / (thin + mxf.g - mnf.g), q = pp.x * (1 - pp.y) / (thin + mxg.g - mng.g);
    const float u = (1 - pp.x) * pp.y / (thin + mxj.g - mnj.g), w = pp.x * pp.y / (thin + mxk.g - mnk.g);
    // Every tap's weight: its own texel's (f s, g q, j u, k w) plus its share as a neighbour of the others'.
    const float3 qbe = wf * s, qch = wg * q, qin = wj * u, qlo = wk * w;
    const float3 qf = wg * q + wj * u + s, qg = wf * s + wk * w + q, qj = wf * s + wk * w + u, qk = wg * q + wj * u + w;
    const float3 sum = (b + e) * qbe + (c + h) * qch + (i + n) * qin + (l + o) * qlo + f * qf + g * qg + j * qj + k * qk;
    const float3 weight = 2 * (qbe + qch + qin + qlo) + qf + qg + qj + qk;
    const float alpha = lerp(lerp(f4.a, g4.a, pp.x), lerp(j4.a, k4.a, pp.x), pp.y);
#if CAS_HDR
    const float3 r = min(saturate(sum / weight), 0.9995);
    return float4(r / (1 - r), alpha);
#else
    return float4(saturate(sum / weight), alpha);
#endif
}
)";

}  // namespace simqvfr
