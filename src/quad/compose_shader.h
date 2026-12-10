// The quad-view compose shader, shared by the D3D12 compositor (compositor.h) and the D3D11 one
// (d3d11_compositor.h): a full-screen triangle per eye, the outer view upscaled over the eye's tangents
// with the focus view blended into the focus box (it resampled by CAS with sharpening on: focus_sample),
// and the helmet overlay. Its constants, cbuffer b0:
// kComposeConstants floats, compose_constants filling all but the helmet's (40-59), helmet_constants those; 60-62 the
// colour correction (color_grade.h), 63 padding (the D3D11 buffer's 16-byte size; the D3D12 root takes 63 constants, its
// limit with the descriptor table).
// Sources: t0 the outer view's texture, t1 the focus view's (the same texture when one image holds both),
// t2 the helmet's light, t3-t5 its pieces (helmet_pieces.h); s0 a linear clamp sampler.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "cas_hlsl.h"
#include "color_grade_hlsl.h"
#include "compositor.h"

namespace simqvfr {

inline constexpr unsigned kComposeConstants = 64;
inline constexpr unsigned kComposeRootConstants = 63;  // the shader's cbuffer: 63 floats (the D3D12 root's 64 DWORDs)

// EyeComposition `c` for eye `eye` as the shader's cbuffer, but for the helmet's constants (40-59: 0).
inline void compose_constants(const EyeComposition& c, int eye, float (&constants)[kComposeConstants]) {
    for (int i = 0; i < 4; ++i) {
        constants[i] = c.outerTan[i];
        constants[4 + i] = c.focusTan[i];
        constants[20 + i] = c.outerSource[i];
        constants[24 + i] = c.focusSource[i];
    }
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col)
            constants[8 + row * 4 + col] = c.rotation[row * 3 + col];
    constants[19] = std::clamp(c.sharpness, 0.0f, 1.0f);  // the shader's rot2.w
    constants[28] = c.feather;
    constants[29] = c.border;
    constants[30] = c.cornerRadius;
    constants[31] = static_cast<float>(eye);
    // The free-form outline's words (focus_shape.h): the shader's rot0.w, rot1.w and shapeWords (33-35).
    const int slot[5] = {11, 15, 33, 34, 35};
    for (int word = 0; word < 5; ++word)
        std::memcpy(&constants[slot[word]], &c.shape.w[word], sizeof(uint32_t));
    // The outline's colour, a byte per channel (RGBA, the shader's borderRgba).
    uint32_t rgba = 0;
    for (int i = 0; i < 4; ++i)
        rgba |= static_cast<uint32_t>(std::lround(std::clamp(c.borderColor[i], 0.0f, 1.0f) * 255)) << (8 * i);
    std::memcpy(&constants[32], &rgba, sizeof(rgba));
    for (int i = 0; i < 4; ++i)
        constants[36 + i] = c.viewTan[i];
    for (int i = 0; i < 3; ++i)
        constants[60 + i] = c.color[i];
}

// The helmet's constants (40-59) for eye `c`, with the compositor's loaded pieces (`pieceMask`, 1 << HelmetPiece)
// and its visor drawn as a tint or not (HelmetPieceSet::visor_tints, visor_white_point). Without pieces the pieces'
// look falls back to the built-in one; with them, the light diagnostic keeps their shapes.
inline void helmet_constants(const EyeComposition& c, unsigned pieceMask, bool visorTint, double visorWhitePoint,
                             float (&constants)[kComposeConstants]) {
    for (int i = 0; i < 4; ++i)
        constants[40 + i] = c.helmetOpening[i];
    const int look = c.helmet == 2 && !pieceMask ? 1 : c.helmet == 3 && pieceMask ? 4 : c.helmet;
    const bool pieceLook = look == 2 || look == 4;
    constants[44] = pieceLook ? static_cast<float>(pieceMask | (visorTint ? 8u : 0u)) : c.helmetRim;
    constants[45] = pieceLook ? static_cast<float>(visorWhitePoint) : c.helmetRadius;
    if (pieceLook) {  // the pieces' looks: the depth shift in place of the opening
        constants[40] = c.helmetShift[0];
        constants[41] = c.helmetShift[1];
    }
    constants[46] = c.helmetLight;
    constants[47] = static_cast<float>(look);
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col)
            constants[48 + row * 4 + col] = c.helmetRotation[row * 3 + col];
    constants[51] = c.helmetTanHalf[0];
    constants[55] = c.helmetTanHalf[1];
    constants[59] = c.visorOffset;
}

// HelmetLayerPS's constants for the helmet's own layer `d`, with the loaded pieces (as helmet_constants).
inline void helmet_layer_constants(const HelmetLayerDraw& d, unsigned pieceMask, bool visorTint, double visorWhitePoint,
                                   float (&constants)[kComposeConstants]) {
    constants[0] = d.coverTan[0];
    constants[1] = d.coverTan[1];
    constants[2] = d.imageTan[0];
    constants[3] = d.imageTan[1];
    constants[4] = d.visorOffset;
    constants[44] = static_cast<float>(pieceMask | (visorTint ? 8u : 0u));
    constants[45] = static_cast<float>(visorWhitePoint);
    constants[46] = d.light;
    constants[47] = d.checkLight ? 4.0f : 2.0f;
}

// HelmetLookPS's constants for eye `eye` of `c` (focus_layer: the built-in look as the helmet's own layer): the
// composed picture's (compose_constants: outerTan, params.w the eye) and its look's (helmet_constants, no pieces).
inline void helmet_look_constants(const EyeComposition& c, int eye, float (&constants)[kComposeConstants]) {
    compose_constants(c, eye, constants);
    helmet_constants(c, 0, false, 0, constants);
}

// LightPS's constants: each eye's outer view in the image it samples (eye 0's as outerSrc, eye 1's as focusSrc).
inline void light_constants(const float (&source0)[4], const float (&source1)[4], float (&constants)[kComposeConstants]) {
    std::memcpy(&constants[20], source0, sizeof(source0));
    std::memcpy(&constants[24], source1, sizeof(source1));
}

// The helmet's light texture: one texel per eye side (4 x 2), blended over composed frames by kLightBlend
// (it settles within about half a second).
inline constexpr DXGI_FORMAT kLightFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
inline constexpr float kLightBlend = 0.08f;

// IEEE half to float (the light texture is R16G16B16A16_FLOAT, for read_light).
inline float half_to_float(uint16_t h) {
    const uint32_t sign = (h & 0x8000u) << 16, exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ffu;
    uint32_t bits;
    if (exponent == 0)
        return (sign ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mantissa), -24);
    if (exponent == 31)
        bits = sign | 0x7f800000u | (mantissa << 13);
    else
        bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

// The source in pieces (hlsl_join): MSVC takes a string literal of at most 16 KB, adjacent ones joined.
inline constexpr auto kComposeShaderText = hlsl_join(R"(
cbuffer Eye : register(b0) {
    float4 outerTan;  // left, right, up, down
    float4 focusTan;
    // Rows, A eye frame -> B eye frame. rot0.w, rot1.w (as uints): the focus area's free-form outline's words 0 and 1
    // (focus_shape.h FocusShapeWords; shapeWords the other three). All 0: the box. rot2.w: the sharpening
    // (EyeComposition::sharpness; 0 off, cas_peak).
    float4 rot0, rot1, rot2;
    float4 outerSrc, focusSrc;
    float4 params;  // feather, border, corner radius
    uint borderRgba;   // the outline's colour, a byte per channel (border_color)
    uint3 shapeWords;  // the outline's words 2-4
    float4 viewTan;        // the output's tangents (all 0: outerTan)
    float4 helmetOpening;  // the visor opening's tangents / looks 2 and 4: xy the eye's shift of the images' tangents (depth)
    // x: rim (tangents) / looks 2 and 4: the loaded pieces (1 visor, 2 bottom, 4 top, 8 the visor as a tint);
    // y: corner radius (tangents) / the visor's white point (linear); z: light (0..1); w: the look (EyeComposition)
    float4 helmet;
    // Look 2: rows taking a direction in the eye's frame into the images'; w: tangent half extents across and
    // up/down, the visor's slide in image heights.
    float4 helmetRot0, helmetRot1, helmetRot2;
    // Colour correction (color_grade.h color_grade_constants): x the exposure's scale (0: off), y the brightness's
    // power, z the contrast's curve exponent in thousandths + 2048 x the saturation's scale in thousandths (a whole
    // number, exact in a float).
    float3 grade;
};
Texture2D outerTex : register(t0);
Texture2D focusTex : register(t1);
Texture2D lightTex : register(t2);   // the frame's light per eye side (LightPS)
Texture2D visorTex : register(t3);   // look 2: the pieces
Texture2D bottomTex : register(t4);
Texture2D topTex : register(t5);
SamplerState linearClamp : register(s0);
struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
V VS(uint id : SV_VertexID) {
    V v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.position = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return v;
}
// Keeps bilinear taps inside a source region (half a texel in from its edges): the views abut each
// other in ACE's target, and a shorter pair has unused rows below it.
float2 inside(float2 uv, float4 src, float2 size) {
    const float2 h = 0.5 / size;
    return clamp(uv, src.xy + h, src.xy + src.zw - h);
}
)",
    kColorGradeHlsl,  // colour correction: color_grade (color_grade_hlsl.h; the same in ATS/ETS2's corner)
    kCasHlsl,  // sharpening: cas_peak, cas_sample (cas_hlsl.h; AMD FidelityFX CAS)
    R"(// Only the focus view is sharpened: the periphery is upscaled past CAS's scaling limit (4x area) and seen by
// peripheral vision, where sharpening adds shimmer more than detail; it is one bilinear tap. The focus view's sharpening
// fades out across the feather with the blend (`fade`, its weight), so its edge blends in sharpness as in colour. rot2.w
// (`sharpness`) is CAS's own sharpness (cas_peak); 0 off.
// A view's colour at `uv` (inside its region `src` of a texture `size` texels): one bilinear tap (the periphery).
float4 bilinear(Texture2D t, float2 uv, float4 src, float2 size) {
    return t.SampleLevel(linearClamp, inside(uv, src, size), 0);
}
// The focus view's colour at `uv`: CAS with sharpening on (rot2.w) and `fade` (its feather weight) above 0, else one
// bilinear tap.
float4 focus_sample(Texture2D t, float2 uv, float4 src, float2 size, float fade) {
    if (rot2.w > 0 && fade > 0)
        return cas_sample(t, uv, src, size, cas_peak(rot2.w, fade));
    return bilinear(t, uv, src, size);
}
// A supersampled view (several texels per display pixel) averaged over one display pixel's footprint at `uv`: four
// bilinear taps a quarter of the footprint's axes `dx`, `dy` (texture coordinates) in from its centre.
float4 footprint(Texture2D t, float2 uv, float2 dx, float2 dy, float4 src, float2 size) {
    return 0.25 * (t.SampleLevel(linearClamp, inside(uv + 0.25 * (dx + dy), src, size), 0) +
                   t.SampleLevel(linearClamp, inside(uv + 0.25 * (dx - dy), src, size), 0) +
                   t.SampleLevel(linearClamp, inside(uv - 0.25 * (dx - dy), src, size), 0) +
                   t.SampleLevel(linearClamp, inside(uv - 0.25 * (dx + dy), src, size), 0));
}
// CAS's plain filter (no scaling) on a centre `e` and its cross b (up), d (left), f (right), h (down), linear 0..1, its
// lobe `peak` (cas_peak).
float3 cas_cross(float3 e, float3 b, float3 d, float3 f, float3 h, float peak) {
    e = saturate(e);
    b = saturate(b);
    d = saturate(d);
    f = saturate(f);
    h = saturate(h);
    const float3 mn = min(min(min(b, d), min(e, f)), h), mx = max(max(max(b, d), max(e, f)), h);
    const float3 w = peak * sqrt(saturate(min(mn, 1 - mx) / max(mx, 1e-5)));
    return saturate((e + w * (b + d + f + h)) / (1 + 4 * w));
}
// A supersampled focus view sharpened at the display's pixel scale: the footprint's average at `uv`, sharpened (rot2.w,
// faded by `fade` as focus_sample) against the averages one display pixel up, left, right and down. CAS on the view's
// own texels would act on detail finer than a display pixel, which the average then takes out again (at 200% density,
// 40% of the change was left).
float4 footprint_sharpened(Texture2D t, float2 uv, float2 dx, float2 dy, float4 src, float2 size, float fade,
                           out float4 e) {
    e = footprint(t, uv, dx, dy, src, size);
    if (rot2.w <= 0 || fade <= 0)
        return e;
    const float3 b = footprint(t, uv - dy, dx, dy, src, size).rgb, h = footprint(t, uv + dy, dx, dy, src, size).rgb;
    const float3 d = footprint(t, uv - dx, dx, dy, src, size).rgb, f = footprint(t, uv + dx, dx, dy, src, size).rgb;
    return float4(cas_cross(e.rgb, b, d, f, h, cas_peak(rot2.w, fade)), e.a);
}
// The outline's colour (borderRgba, a byte per channel).
float4 border_color() {
    return float4(borderRgba & 0xff, (borderRgba >> 8) & 0xff, (borderRgba >> 16) & 0xff, borderRgba >> 24) / 255.0;
}
// How far inside the free-form outline (focus_shape.h FocusShapeWords: up to 10 points, two per word, 7 bits across
// and 7 down in percent of the box, the count in word 0's top 4 bits) a point is, measured as the square box is (in
// shares of each axis, so the box's own corners give the box). Concave is fine. Negative outside.
float inside_poly(float2 f, uint w0, uint w1) {
    const uint words[5] = {w0, w1, shapeWords.x, shapeWords.y, shapeWords.z};
    const int n = min((int)(w0 >> 28), 10);
    float2 c[10];
    [unroll] for (int i = 0; i < 10; ++i) {
        const uint p = (words[i / 2] >> (14 * (i & 1))) & 0x3fff;
        c[i] = float2(p & 0x7f, p >> 7) / 100;
    }
    // The distance to the nearest edge, its sign from the crossings of a ray to the right (even: outside).
    float d = 1e9;
    bool outside = true;
    [unroll] for (int j = 0; j < 10; ++j) {
        if (j < n) {
            const float2 a = c[j], e = (j + 1 < n ? c[min(j + 1, 9)] : c[0]) - a, w = f - a;
            const float2 b = w - e * saturate(dot(w, e) / max(dot(e, e), 1e-12));
            d = min(d, dot(b, b));
            if ((a.y > f.y) != (a.y + e.y > f.y) && f.x < a.x + e.x * (f.y - a.y) / e.y)
                outside = !outside;
        }
    }
    return outside ? -sqrt(d) : sqrt(d);
}
// How far inside the focus box a point is (f: 0..1 across it), as a share of the box. Square corners:
// the nearer edge's share of its own axis. Rounded corners (params.z: the radius as a share of half
// the shorter side): the distance to the rounded edge over the shorter side, measured in the box's
// tangent proportions so the corners are circular. A free-form outline: inside_poly. Negative outside.
float inside_box(float2 f) {
    const uint2 words = uint2(asuint(rot0.w), asuint(rot1.w));
    if (words.x >> 28)
        return inside_poly(f, words.x, words.y);
    if (params.z <= 0) {
        const float2 e = min(f, 1 - f);
        return min(e.x, e.y);
    }
    const float2 size = abs(float2(focusTan.y - focusTan.x, focusTan.z - focusTan.w));
    const float2 hs = 0.5 * size;
    const float r = params.z * min(hs.x, hs.y);
    const float2 q = abs((f - 0.5) * size) - hs + r;
    const float d = length(max(q, 0)) + min(max(q.x, q.y), 0) - r;
    return -d / min(size.x, size.y);
}
)"
    R"(// The helmet over a point `a` (tangents) at `p` (0..1 across the eye's output): the visor opening is a
// rounded rectangle; the lip reaches helmet.x into it, soft (out of focus), lit by the frame's light
// at the nearest sides and brightest where light comes in; a dark seal runs along the opening's edge,
// and deeper in the shell takes less light. The lining is a mid grey, so the frame's light (a tunnel,
// a bright sky) shows plainly. Look 3 (the light diagnostic) shows the frame's light itself.
// The frame's light at `p` (0..1 across the eye's view), this eye's (params.w) four sides weighted by nearness.
float3 helmet_frame(float2 p) {
    float4 w = float4((1 - p.x) * (1 - p.x), p.x * p.x, (1 - p.y) * (1 - p.y), p.y * p.y);
    w /= dot(w, float4(1, 1, 1, 1));
    const int row = (int)params.w;  // the eye
    return w.x * lightTex.Load(int3(0, row, 0)).rgb + w.y * lightTex.Load(int3(1, row, 0)).rgb +
           w.z * lightTex.Load(int3(2, row, 0)).rgb + w.w * lightTex.Load(int3(3, row, 0)).rgb;
}
// The built-in look (1) or the light diagnostic (3) at `a` (tangents) / `p`: the lining's colour, `alpha` how much of
// the scene it covers. Shared by the composed picture (helmet_apply) and the look's own layer (HelmetLookPS).
float3 helmet_look(float2 a, float2 p, out float alpha) {
    const float2 c = 0.5 * float2(helmetOpening.x + helmetOpening.y, helmetOpening.z + helmetOpening.w);
    const float2 hs = 0.5 * float2(helmetOpening.y - helmetOpening.x, helmetOpening.z - helmetOpening.w);
    const float r = min(helmet.y, min(hs.x, hs.y));
    const float2 q = abs(a - c) - hs + r;
    const float d = length(max(q, 0)) + min(max(q.x, q.y), 0) - r;  // > 0 outside the opening
    const float rim = max(helmet.x, 1e-4);
    const float3 frame = helmet_frame(p);
    alpha = smoothstep(-rim, -0.4 * rim, d);
    if (helmet.w > 2.5 && helmet.w < 3.5)
        return frame;
    const float3 light = lerp(0.3, frame, helmet.z);
    const float lip = exp(-max(d + rim, 0) / (1.2 * rim));
    const float seal = 1 - 0.55 * exp(-(d * d) / (0.02 * rim * rim));
    return 0.30 * (0.35 + 1.4 * lip) * seal * light;
}
float3 helmet_apply(float3 scene, float2 a, float2 p) {
    if (helmet.w > 1.5 && !(helmet.w > 2.5 && helmet.w < 3.5)) {
        const float3 frame = helmet_frame(p);
        // The pieces, fixed to the head: this eye's direction in the images' frame, then over each other.
        const float3 a3 = float3(a, -1);
        const float3 d = float3(dot(helmetRot0.xyz, a3), dot(helmetRot1.xyz, a3), dot(helmetRot2.xyz, a3));
        const float2 t = d.xy / max(-d.z, 1e-3) + helmetOpening.xy;  // + the parallax of the images' depth
        const float2 uv = float2(0.5 + t.x / (2 * helmetRot0.w), 0.5 - t.y / (2 * helmetRot1.w));
        const float3 lit = lerp(1.0, 2.5 * frame, helmet.z);
        const uint pieces = (uint)helmet.x;
        const bool check = helmet.w > 3.5;  // the light diagnostic: the pieces' shapes in the frame's light
        float3 color = scene;  // the pieces over it, back to front (premultiplied, as they are loaded)
        const float2 vu = uv + float2(0, helmetRot2.w);
        if ((pieces & 1) && vu.y >= 0 && vu.y <= 1) {  // no visor above or below its image (open clears the view)
            const float4 v = visorTex.SampleLevel(linearClamp, vu, 0);
            if (pieces & 8) {
                // Glass: it passes the scene filtered by its colour (the image's brightest part is clear) and
                // reflects a little of the frame's light.
                const float3 through = saturate(v.rgb / max(v.a, 1e-4) / max(helmet.y, 1e-3));
                if (!check)
                    color = color * lerp(1.0, through, v.a) + 0.05 * helmet.z * frame * v.a;
            } else {
                color = (check ? frame * v.a : v.rgb * lit) + color * (1 - v.a);
            }
        }
        if (pieces & 2) {
            const float4 v = bottomTex.SampleLevel(linearClamp, uv, 0);
            color = (check ? frame * v.a : v.rgb * lit) + color * (1 - v.a);
        }
        if (pieces & 4) {
            const float4 v = topTex.SampleLevel(linearClamp, uv, 0);
            color = (check ? frame * v.a : v.rgb * lit) + color * (1 - v.a);
        }
        return color;
    }
    float alpha;
    const float3 lining = helmet_look(a, p, alpha);
    return lerp(scene, lining, alpha);
}
)"
    R"(float4 PS(V v) : SV_Target {
    float2 outerSize;
    outerTex.GetDimensions(outerSize.x, outerSize.y);
    const float4 vt = viewTan.y > viewTan.x ? viewTan : outerTan;
    const float3 a = float3(lerp(vt.x, vt.y, v.uv.x), lerp(vt.z, vt.w, v.uv.y), -1);
    // Where the point is in the rendered outer view (v.uv itself when the output covers just it).
    const float2 o = viewTan.y > viewTan.x
                         ? float2((a.x - outerTan.x) / (outerTan.y - outerTan.x), (outerTan.z - a.y) / (outerTan.z - outerTan.w))
                         : v.uv;
    const bool rendered = all(o >= 0) && all(o <= 1);
    const float3 b = float3(dot(rot0.xyz, a), dot(rot1.xyz, a), dot(rot2.xyz, a));
    const float2 t = b.xy / max(-b.z, 1e-6);
    const float2 f = float2((t.x - focusTan.x) / (focusTan.y - focusTan.x), (focusTan.z - t.y) / (focusTan.z - focusTan.w));
    // Derivatives before any branch (they are undefined inside divergent flow).
    const float2 uv = focusSrc.xy + f * focusSrc.zw;
    const float2 dx = ddx(uv), dy = ddy(uv);
    const float e = b.z < 0 && all(f >= 0) && all(f <= 1) ? inside_box(f) : -1;
    float w = 0;  // the focus view's blend weight
    if (e >= 0) {
        w = saturate(e / max(params.x, 1e-4));
        w = w * w * (3 - 2 * w);
    }
    // The outer view (not where the focus view covers it whole).
    float4 color = float4(0, 0, 0, 1);
    if (rendered && w < 1) {
        color = bilinear(outerTex, outerSrc.xy + o * outerSrc.zw, outerSrc, outerSize);
        color.rgb = color_grade(color.rgb);  // colour correction: each view where it was rendered, then blended
    }
    if (e >= 0) {
        // A supersampled focus view has several texels per output pixel: average four taps spread over the
        // pixel's footprint instead of sampling it once (which would alias), sharpened at the output's pixel scale.
        float2 size;
        focusTex.GetDimensions(size.x, size.y);
        float4 focus;
        if (max(length(dx * size), length(dy * size)) > 1.25) {
            float4 average;
            focus = footprint_sharpened(focusTex, uv, dx, dy, focusSrc, size, w, average);
        } else {
            focus = focus_sample(focusTex, uv, focusSrc, size, w);
        }
        focus.rgb = color_grade(focus.rgb);
        color = lerp(color, focus, w);
    }
    if (e >= 0 && e < params.y)
        color = border_color();
    if (helmet.w > 0)
        color.rgb = helmet_apply(color.rgb, a.xy, v.uv);
    return color;
}
// The focus view as a layer of its own (focus_layer): its target covers exactly the focus view (focusTan), texel for
// texel its region of the views' image (focusSrc), so nothing is resampled; alpha is the feather weight PS blends
// with, colour premultiplied by it, the runtime blending it over the periphery's layer. The outline as in PS.
// viewTan.x 1 (native quad views, the runtime blending views 2-3 into the eyes itself): opaque, the outer view blended
// into the focus view's edge by the feather (the runtime's blend on top of it), the outline viewTan.y in from the edge
// (the runtime fades the outermost texels). Sharpening (rot2.w) with viewTan.z > 1.25, the focus view's texels per
// display pixel (the runtime shows it supersampled): CAS's change at the display's pixel scale (footprint_sharpened),
// added to the view's own texel, so the runtime's averaging keeps it.
// Native quad views over the runtime's focus view (helmetOpening's slot, unused here as the helmet is off: its
// tangents in the eye's frame, left right up down, right > left): the target covers that region instead of the box,
// the focus view inside the box (texel for texel where the region image's grid is the box's: native_quad.h
// focus_region_image), the outer view around it, black past what the eye rendered.
float4 FocusLayerPS(V v) : SV_Target {
    float2 size;
    focusTex.GetDimensions(size.x, size.y);
    const bool region = viewTan.x > 0.5 && helmetOpening.y > helmetOpening.x;
    // f: where this texel lies in the box (0..1 inside); a: its direction in the eye's frame (native quad views).
    float2 f = v.uv;
    float3 a;
    if (region) {
        // Across the region in the eye's frame, then in the focus view's (rot: eye -> focus), where it lies in the box.
        a = float3(lerp(helmetOpening.x, helmetOpening.y, v.uv.x), lerp(helmetOpening.z, helmetOpening.w, v.uv.y), -1);
        const float3 b = float3(dot(rot0.xyz, a), dot(rot1.xyz, a), dot(rot2.xyz, a));
        const float2 t = b.xy / max(-b.z, 1e-6);
        f = b.z < 0 ? float2((t.x - focusTan.x) / (focusTan.y - focusTan.x), (focusTan.z - t.y) / (focusTan.z - focusTan.w))
                    : float2(-1, -1);
    } else {
        // Across the box in the focus view's frame, in the eye's (rot's transpose).
        const float3 b = float3(lerp(focusTan.x, focusTan.y, f.x), lerp(focusTan.z, focusTan.w, f.y), -1);
        a = rot0.xyz * b.x + rot1.xyz * b.y + rot2.xyz * b.z;
    }
    const float e = inside_box(f);
    // focus_layer's faded edge (viewTan.w, the box's share): the feather starts inside it.
    const float mode = viewTan.x > 0.5 ? floor(viewTan.w / 10 + 0.01) : 0;  // focus_layer_alpha
    const float m = viewTan.x > 0.5 ? viewTan.w - 10 * mode : 0;
    float w = saturate((e - m) / max(params.x, 1e-4));
    w = w * w * (3 - 2 * w);
    const float2 uv = focusSrc.xy + f * focusSrc.zw;
    float4 color;
    if (rot2.w > 0 && viewTan.z > 1.25) {
        float4 average;
        const float4 sharpened = footprint_sharpened(focusTex, uv, float2(viewTan.z / size.x, 0),
                                                     float2(0, viewTan.z / size.y), focusSrc, size, w, average);
        color = bilinear(focusTex, uv, focusSrc, size);
        color.rgb = saturate(color.rgb + sharpened.rgb - average.rgb);
    } else {
        color = focus_sample(focusTex, uv, focusSrc, size, w);
    }
    color.rgb = color_grade(color.rgb);  // only with the periphery graded too (the layer zeroes it otherwise)
    // focus_layer_alpha 7: no copy of the periphery at all. The focus picture alone, the feather purely in alpha,
    // premultiplied in sRGB-encoded values (the runtime's blend, run 7): the runtime cross-fades it over its own
    // periphery, so no filter or lens-fringe difference between two copies of the periphery can show, and the edge
    // reaches alpha 0.
    // 8: the same premultiplied in linear light (a runtime that blends as OpenXR says: SteamVR).
    if (mode > 6.5) {
        float aw = saturate(e / max(params.x, 1e-4));
        aw = aw * aw * (3 - 2 * aw);
        float3 c = saturate(color.rgb);
        if (e >= 0 && e < params.y) {
            c = saturate(border_color().rgb);
            aw = 1;
        }
        if (mode > 7.5)
            return float4(c * aw, aw);
        const float3 p = aw * (c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1 / 2.4) - 0.055);
        return float4(p <= 0.04045 ? p / 12.92 : pow((p + 0.055) / 1.055, 2.4), aw);
    }
    if (viewTan.x > 0.5) {
        // Where this texel lies in the outer view.
        const float2 t = a.xy / max(-a.z, 1e-6);
        const float2 o = float2((t.x - outerTan.x) / (outerTan.y - outerTan.x), (outerTan.z - t.y) / (outerTan.z - outerTan.w));
        float2 outerSize;
        outerTex.GetDimensions(outerSize.x, outerSize.y);
        float4 outer = bilinear(outerTex, outerSrc.xy + saturate(o) * outerSrc.zw, outerSrc, outerSize);
        if (region && (any(o < 0) || any(o > 1)))
            outer = float4(0, 0, 0, 1);  // black past what the eye rendered, as the pad's clear: never graded
        else
            outer.rgb = color_grade(outer.rgb);  // as GradePS grades the periphery's copy
        // focus_layer_alpha diagnostics: 3 the whole box our copy of the periphery, opaque (brighter than around it:
        // our copy is off); 4 nothing (alpha 0: the box should vanish, the periphery layer alone).
        // 5/6: the whole box our periphery copy at a constant alpha 0.5, premultiplied in linear light (5) or in
        // sRGB-encoded values (6): the one where the box vanishes is the runtime's blend space.
        if (mode > 5.5) {
            const float3 c = saturate(outer.rgb);
            const float3 p = 0.5 * (c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1 / 2.4) - 0.055);
            return float4(p <= 0.04045 ? p / 12.92 : pow((p + 0.055) / 1.055, 2.4), 0.5);
        }
        if (mode > 4.5)
            return float4(outer.rgb * 0.5, 0.5);
        if (mode > 3.5)
            return float4(0, 0, 0, 0);
        if (mode > 2.5)
            return float4(outer.rgb, 1);
        color = lerp(outer, color, w);
        if (e >= viewTan.y && e < viewTan.y + params.y)
            color = border_color();
        // The faded edge: alpha 0 at the box's edge to 1 at m in (unpremultiplied: the colour stays the periphery's).
        const float alpha = m > 0 ? saturate(e / m) : 1;
        if (mode > 1.5) {
            // Premultiplied in sRGB-encoded values: the target (sRGB) stores encode(c) * alpha.
            const float3 c = saturate(color.rgb);
            const float3 enc = c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1 / 2.4) - 0.055;
            const float3 p = enc * alpha;
            return float4(p <= 0.04045 ? p / 12.92 : pow((p + 0.055) / 1.055, 2.4), alpha);
        }
        return float4(mode > 0.5 ? color.rgb * alpha : color.rgb, alpha);
    }
    if (e >= 0 && e < params.y) {  // outside the box (a rounded corner's, e < 0) stays clear, as in PS
        color = border_color();
        w = 1;
    }
    return float4(color.rgb * w, w);
}
// The periphery's copy graded (native quad views with colour correction: the runtime shows the game's eyes as they are
// otherwise): texel for texel from outerTex, outerSrc.xy the source's texel at the viewport's origin outerSrc.zw.
float4 GradePS(V v) : SV_Target {
    const int2 p = int2(v.position.xy - outerSrc.zw) + int2(outerSrc.xy);
    float4 c = outerTex.Load(int3(p, 0));
    c.rgb = color_grade(c.rgb);
    return c;
}
// focus_layer's periphery enlarged (focus_layer_periphery_upscale, or at 1x for colour correction): outerSrc the eye's
// region of outerTex (u0, v0, du, dv), Catmull-Rom in nine bilinear taps (kept inside the region), opaque, graded
// (grade: colour correction, off when 0).
float4 UpscalePS(V v) : SV_Target {
    float2 size;
    outerTex.GetDimensions(size.x, size.y);
    const float2 p = (outerSrc.xy + v.uv * outerSrc.zw) * size - 0.5, f0 = floor(p), f = p - f0;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;
    const float2 t0 = (f0 - 0.5) / size, t3 = (f0 + 2.5) / size, t12 = (f0 + 0.5 + w2 / w12) / size;
    const float2 xs[3] = {float2(t0.x, w0.x), float2(t12.x, w12.x), float2(t3.x, w3.x)};
    const float2 ys[3] = {float2(t0.y, w0.y), float2(t12.y, w12.y), float2(t3.y, w3.y)};
    float4 c = 0;
    [unroll] for (int j = 0; j < 3; ++j)
        [unroll] for (int i = 0; i < 3; ++i)
            c += outerTex.SampleLevel(linearClamp, inside(float2(xs[i].x, ys[j].x), outerSrc, size), 0) * (xs[i].y * ys[j].y);
    return float4(color_grade(max(c.rgb, 0)), 1);
}
)"
    R"(// The helmet as its own layer: the quad spans tangents +-outerTan.xy of the images' plane, the images
// +-outerTan.zw; focusTan.x is the visor's slide; helmet as in helmet_apply's looks 2 and 4. Premultiplied
// colour, alpha how much of the scene the pieces hide (a glass visor: its transmission's brightness).
float4 HelmetLayerPS(V v) : SV_Target {
    const float2 t = float2((v.uv.x - 0.5) * 2 * outerTan.x, (0.5 - v.uv.y) * 2 * outerTan.y);
    const float2 uv = float2(0.5 + t.x / (2 * outerTan.z), 0.5 - t.y / (2 * outerTan.w));
    // The frame's light at this side of the view, both eyes'.
    const float2 p = v.uv;
    float4 w = float4((1 - p.x) * (1 - p.x), p.x * p.x, (1 - p.y) * (1 - p.y), p.y * p.y);
    w /= dot(w, float4(1, 1, 1, 1));
    float3 frame = 0;
    for (int row = 0; row < 2; ++row)
        frame += 0.5 * (w.x * lightTex.Load(int3(0, row, 0)).rgb + w.y * lightTex.Load(int3(1, row, 0)).rgb +
                        w.z * lightTex.Load(int3(2, row, 0)).rgb + w.w * lightTex.Load(int3(3, row, 0)).rgb);
    const float3 lit = lerp(1.0, 2.5 * frame, helmet.z);
    const uint pieces = (uint)helmet.x;
    const bool check = helmet.w > 3.5;
    float3 color = 0;     // premultiplied, back to front
    float through = 1;    // how much of the scene shows through
    const float2 vu = uv + float2(0, focusTan.x);
    if ((pieces & 1) && vu.y >= 0 && vu.y <= 1) {
        const float4 v4 = visorTex.SampleLevel(linearClamp, vu, 0);
        if (pieces & 8) {  // glass: the scene through it at the brightness of its transmission, and a faint reflection
            const float3 glass = saturate(v4.rgb / max(v4.a, 1e-4) / max(helmet.y, 1e-3));
            through = lerp(1.0, dot(glass, float3(0.2126, 0.7152, 0.0722)), v4.a);
            color = check ? 0 : 0.05 * helmet.z * frame * v4.a;
        } else {
            color = check ? frame * v4.a : v4.rgb * lit;
            through = 1 - v4.a;
        }
    }
    if (pieces & 2) {
        const float4 v4 = bottomTex.SampleLevel(linearClamp, uv, 0);
        color = (check ? frame * v4.a : v4.rgb * lit) + color * (1 - v4.a);
        through *= 1 - v4.a;
    }
    if (pieces & 4) {
        const float4 v4 = topTex.SampleLevel(linearClamp, uv, 0);
        color = (check ? frame * v4.a : v4.rgb * lit) + color * (1 - v4.a);
        through *= 1 - v4.a;
    }
    return float4(color, 1 - through);
}
// The built-in look (or the light diagnostic) as the helmet's own layer with focus_layer: a quad per eye covering the
// eye's rendered view (outerTan), texel for texel the look the composed picture draws (helmet_look), premultiplied,
// alpha how much of the scene the lining hides. params.w the eye (its row of the light).
float4 HelmetLookPS(V v) : SV_Target {
    const float2 a = float2(lerp(outerTan.x, outerTan.y, v.uv.x), lerp(outerTan.z, outerTan.w, v.uv.y));
    float alpha;
    const float3 lining = helmet_look(a, v.uv, alpha);
    return float4(lining * alpha, alpha);
}
// The helmet's light: one texel per eye side (x: left, right, top, bottom; y: the eye), from a band 30%
// deep along that side of the rendered outer view (eye 0's region in outerSrc, eye 1's in focusSrc),
// weighted by brightness so the sky or the sun through a window counts more than the dark cockpit
// around it, blended into the last frames' by the pipeline's blend factor.
float4 LightPS(V v) : SV_Target {
    const int side = (int)v.position.x, eye = (int)v.position.y;
    const float4 src = eye == 0 ? outerSrc : focusSrc;
    float2 size;
    outerTex.GetDimensions(size.x, size.y);
    float3 sum = 0;
    float weights = 0;
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 6; ++j) {
            const float along = (i + 0.5) / 8, across = (j + 0.5) / 6 * 0.30;
            const float2 f = side == 0 ? float2(across, along) : side == 1 ? float2(1 - across, along)
                           : side == 2 ? float2(along, across) : float2(along, 1 - across);
            const float3 c = outerTex.SampleLevel(linearClamp, inside(src.xy + f * src.zw, src, size), 0).rgb;
            const float lum = dot(c, float3(0.2126, 0.7152, 0.0722));
            const float w = lum * lum + 1e-4;
            sum += c * w;
            weights += w;
        }
    return float4(sum / weights, 1);
}
)");
inline constexpr const auto& kComposeShader = kComposeShaderText.text;

}  // namespace simqvfr
