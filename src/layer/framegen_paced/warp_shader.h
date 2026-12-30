// The paced frame generator's shaders (warp.h): a composed eye of frame N moved on along the game's motion vectors.
//
// Ported from AMS2 QVFR (src/proxy/shaders/framegen_warp.hlsl), itself from this repository's kWarpShader
// (layer/framegen_warp.h), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

namespace simqvfr::layer::framegen_paced::warp {

// In pieces: a string literal ends at 16 KB.
inline constexpr char kShader[] =
    R"hlsl(
// Tangents are in order left, right, up, down. A push is how far a pixel moves on, in the eye's pixels (x right, y
// down). Positions in a view's textures have the view's jitter added: the depth and the vectors hold a point there.

cbuffer Warp : register(b0) {
    float4 outTan;        // the eye's tangents
    float4 outerTan;      // the outer view's
    float4 focusTan;      // the focus view's window
    float4 size;          // xy the eye's pixels, zw the outer view's texels
    float4 focus;         // x 1 with the focus view's own vectors, y its soft edge (share of the window), zw its texels
    float4 jit;           // the outer view's jitter, the focus view's (texels)
    float4 thr;           // suppression: residual px, motion px, depth ratio, 1 on
    float4 pushInfo;      // x the fraction, y the longest push (px), zw depth = z + w / distance
    float4 hist;          // the colour check: x 1 on, yz the size of the luma before, w where the mismatch starts
    float4 hrot0, hrot1, hrot2;  // frame N's eye -> the frame before's (rows)
    float4 drift;         // xyz how far the eye moved on since frame N, in its own frame (m), w 1 on
    float4 look;          // x 1: the pixels read sharp
    float4 area;          // xy the eye's corner in its texture (px), zw 1 / the texture's size
    float4 fturn0, fturn1, fturn2;  // the eye's frame -> the focus view's (rows)
#ifdef SQVFR_PACED_D3D12
    float4 thin;  // x: bit 2 on (the D3D12 engine's framegen_paced_d3d12_thin; 1 was F1, taken out); y z: mismatch()'s
                  // floor and least change, w 1: its values encoded (framegen_paced_d3d12_dark)
    float4 react;       // the reactive mask: x outer on, y focus on, z threshold, w bits (-1: by its value)
    float4 beforeArea;  // the frame before's eye kept (Picture Perfect): xy its corner, zw 1 / its size (0: none)
    float4 vecUnit;     // xy the outer view's vectors' texels per its pixel; z 1: the planted defect (the push alone);
                        // w 1: its vectors have the head's motion taken out (hrot's w: the head's move, m)
#endif
};
// push_ps, one view.
cbuffer Push : register(b1) {
    float4 scale;         // xy the view's pixels -> the eye's, zw the view's jitter
    float4 viewTan;       // the view's tangents, the frame before's
    float4 prevTan;
    float4 viewSize;      // xy its pixels, z 1 when the vectors hold the head's motion, w 1: the push with the eye's drift
    float4 hm0, hm1, hm2; // the view's frame -> the frame before's (rows), w: its place in it (m)
    float4 unit;          // xy the view's texels per pixel its vectors count in
    float4 vturn0, vturn1, vturn2;  // the eye's frame -> the view's (rows)
};

Texture2DArray<float4> colorIn : register(t0);  // one slice
Texture2D<float2> pushIn : register(t1);       // push_ps: the view's vectors; warp_ps: the outer view's push
Texture2D<float> depthIn : register(t2);       // the view's depth; the outer view's
Texture2D<float2> focusPushIn : register(t3);
Texture2D<float> focusDepthIn : register(t4);
Texture2D<float> histIn : register(t5);        // the frame before's tone at half size
Texture2D<uint> landIn : register(t6);         // land_cs's map of the outer view, of the focus view
Texture2D<uint> focusLandIn : register(t7);
Texture2D<float> toneIn : register(t8);        // frame N's tone at half size
Texture2D<float> turnedIn : register(t9);      // the frame before's, turned to frame N's head pose
Texture2D<int2> vectorsIn : register(t10);     // the optical flow's vectors
Texture2D<float2> flowIn : register(t11);      // flow_cs's map: the push over the whole span, the eye's pixels
Texture2D<float> wantIn : register(t12);       // want_ps's map
Texture2D<float> gameDepthIn : register(t13);  // warp_ps: the outer view's as the game drew it, without the flow's
Texture2D<float> gameFocusDepthIn : register(t14);
#ifdef SQVFR_PACED_D3D12
Texture2D<float> reactiveIn : register(t15);       // the outer view's reactive mask, over its vectors' texels
Texture2D<float> focusReactiveIn : register(t16);  // the focus view's
Texture2DArray<float4> beforeIn : register(t17);   // the frame before's eye, as the warp kept it
Texture2D<float2> rawIn : register(t18);           // the outer view's vectors as the game drew them
#endif
RWTexture2D<uint> landOut : register(u0);
RWTexture2D<float2> flowOut : register(u1);
SamplerState linearClamp : register(s0);
SamplerState pointClamp : register(s1);

static const float kStill = 0.01;  // px

float4 full_vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float distance_of(float d) {
    float den = d - pushInfo.z;
    return den > 1e-12 ? pushInfo.w / den : 1e30;
}

// ---------------------------------------------------------------- the push map of a view

// Where a still point drawn at `texel` stood in the frame before's view, as a vector in the view's pixels.
float2 head_vector(float2 texel) {
    float2 x = texel - scale.zw;
    float3 d = float3(viewTan.x + x.x / viewSize.x * (viewTan.y - viewTan.x),
                      viewTan.z - x.y / viewSize.y * (viewTan.z - viewTan.w), -1);
    float3 r = float3(dot(hm0.xyz, d), dot(hm1.xyz, d), dot(hm2.xyz, d));
    float z = distance_of(depthIn.Load(int3(int2(texel), 0)));
    if (z < 1e29) r += float3(hm0.w, hm1.w, hm2.w) / z;
    if (r.z > -1e-6) return float2(0, 0);
    float2 t = r.xy / -r.z;
    float2 p = float2((t.x - prevTan.x) / (prevTan.y - prevTan.x) * viewSize.x,
                      (prevTan.z - t.y) / (prevTan.z - prevTan.w) * viewSize.y);
    return p - x;
}

// How far a point at tangents t and that distance seems to move when the eye does: the runtime turns a frame with the
// head, but only a frame drawn from the eye's new place has the near things where they are then. In tangents.
float2 drift_at(float2 t, float metres) {
    if (drift.w <= 0 || metres >= 1e29) return float2(0, 0);
    float3 r = float3(t, -1) - drift.xyz / max(metres, 0.1);
    return r.z > -1e-3 ? float2(0, 0) : r.xy / -r.z - t;
}
// The eye's tangents of a texel of the view in b1.
float2 eye_tangents(float2 texel) {
    float2 x = texel - scale.zw;
    float3 d = float3(viewTan.x + x.x / viewSize.x * (viewTan.y - viewTan.x),
                      viewTan.z - x.y / viewSize.y * (viewTan.z - viewTan.w), -1);
    d = d.x * vturn0.xyz + d.y * vturn1.xyz + d.z * vturn2.xyz;
    return d.xy / max(-d.z, 1e-6);
}
// ... a view's texel in b1, in the eye's pixels.
float2 drift_of(float2 texel, float metres) {
    float2 t = drift_at(eye_tangents(texel), metres);
    return float2(t.x / (outTan.y - outTan.x), -t.y / (outTan.z - outTan.w)) * size.xy;
}

float2 push_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 v = pushIn.Load(int3(int2(pos.xy), 0)) * unit.xy;
    if (viewSize.z > 0) v -= head_vector(pos.xy);
    float2 f = -pushInfo.x * v * scale.xy;
    float len = length(f);
    if (pushInfo.y > 0 && len > pushInfo.y) f *= pushInfo.y / len;
    if (viewSize.w > 0) f += drift_of(pos.xy, distance_of(depthIn.Load(int3(int2(pos.xy), 0))));
    return f;
}

// ---------------------------------------------------------------- a view denser than the eye

// The view's vectors and depth at the size its maps are made at (viewSize.xy in b1): the texel under each map texel's
// centre, its vector in the map's texels.
struct Reduced {
    float2 motion : SV_Target0;
    float depth : SV_Target1;
};
Reduced reduce_ps(float4 pos : SV_Position) {
    uint2 full;
    pushIn.GetDimensions(full.x, full.y);
    float2 k = float2(full) / viewSize.xy;
    int3 at = int3(min(int2(pos.xy * k), int2(full) - 1), 0);
    Reduced o;
    o.motion = pushIn.Load(at) * unit.xy / k;
    o.depth = depthIn.Load(at);
    return o;
}

// ---------------------------------------------------------------- where the texels land

// Per texel of a view the nearest content that stands there in the generated frame: 12 bits of its distance (log), then
// how far it came, 10 bits per axis in texels. The gather alone never finds a car that drives over a background, since
// it starts from the background's push, and shows the car at its old place where it uncovered the background.
static const uint kNowhere = 0xffffffff;
static const float kFarKey = 4094;

float key_of(float d) { return clamp((log2(max(d, 1e-3)) + 4) / 18, 0, 1) * kFarKey; }
float key_distance(uint v) { return exp2((v >> 20) / kFarKey * 18 - 4); }

[numthreads(8, 8, 1)]
void land_cs(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= (uint2)viewSize.xy)) return;
    float2 f = pushIn.Load(int3(id.xy, 0)) / scale.xy;
    int2 to = int2(floor(float2(id.xy) + 0.5 + f));
    int2 by = to - int2(id.xy);
    if (any(to < 0) || any(to >= int2(viewSize.xy)) || any(abs(by) > 511)) return;
    uint key = (uint)key_of(distance_of(depthIn.Load(int3(id.xy, 0))));
    InterlockedMin(landOut[to], key << 20 | (uint)(by.x + 512) << 10 | (uint)(by.y + 512));
}
)hlsl"
    R"hlsl(// ---------------------------------------------------------------- the eye

float2 tangents(float2 q) {
    return float2(outTan.x + q.x / size.x * (outTan.y - outTan.x), outTan.z - q.y / size.y * (outTan.z - outTan.w));
}
float2 pixel_of(float2 t) {
    return float2((t.x - outTan.x) / (outTan.y - outTan.x) * size.x, (outTan.z - t.y) / (outTan.z - outTan.w) * size.y);
}
float2 uv_in(float4 v, float2 t) { return float2((t.x - v.x) / (v.y - v.x), (v.z - t.y) / (v.z - v.w)); }
bool inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }

// The focus view's uv at the eye's tangents t, outside 0..1 behind it.
float2 focus_uv(float2 t) {
    float3 d = float3(t, -1);
    float3 r = float3(dot(fturn0.xyz, d), dot(fturn1.xyz, d), dot(fturn2.xyz, d));
    return r.z < -1e-6 ? uv_in(focusTan, r.xy / -r.z) : float2(-1, -1);
}
// The focus view's share at tangents t (0 outside its window, ramped over the soft edge) and its uv there.
float focus_weight(float2 t, out float2 fuv) {
    fuv = float2(0, 0);
    if (focus.x <= 0) return 0;
    fuv = focus_uv(t);
    float edge = min(min(fuv.x, 1 - fuv.x), min(fuv.y, 1 - fuv.y));
    if (edge <= 0) return 0;
    return focus.y > 1e-4 ? saturate(edge / focus.y) : 1;
}

// A push map at texel position tp: bilinear within a surface; across a depth edge (its four texels 15% apart) the
// nearest texel's alone, so no pixel takes a push between two surfaces'.
float2 push_at(Texture2D<float2> pm, Texture2D<float> dm, float2 tp, float2 tsize) {
    float2 uv = tp / tsize;
    float4 g = dm.GatherRed(linearClamp, uv);
    float4 dist = float4(distance_of(g.x), distance_of(g.y), distance_of(g.z), distance_of(g.w));
    float lo = min(min(dist.x, dist.y), min(dist.z, dist.w)), hi = max(max(dist.x, dist.y), max(dist.z, dist.w));
    if (lo < 1e29 && hi > lo * 1.15) return pm.Load(int3(clamp(int2(floor(tp)), int2(0, 0), int2(tsize) - 1), 0));
    return pm.SampleLevel(linearClamp, uv, 0);
}
float2 push(float2 q) {
    float2 t = tangents(q);
    float2 fuv;
    float w = focus_weight(t, fuv);
    float2 f = float2(0, 0);
    [branch] if (w < 1) {
        float2 uv = uv_in(outerTan, t);
        if (inside(uv)) f = push_at(pushIn, depthIn, uv * size.zw + jit.xy, size.zw);
    }
    [branch] if (w > 0) f = lerp(f, push_at(focusPushIn, focusDepthIn, fuv * focus.zw + jit.zw, focus.zw), w);
    return f;
}
float distance_at(float2 q) {
    float2 t = tangents(q), fuv;
    float d;
    [branch] if (focus_weight(t, fuv) >= 0.5) {
        d = focusDepthIn.Load(int3(clamp(int2(fuv * focus.zw + jit.zw), int2(0, 0), int2(focus.zw) - 1), 0));
    } else {
        float2 uv = uv_in(outerTan, t);
        if (!inside(uv)) return 1e30;
        d = depthIn.Load(int3(clamp(int2(uv * size.zw + jit.xy), int2(0, 0), int2(size.zw) - 1), 0));
    }
    return distance_of(d);
}
// The eye's image at pixel `at` of the eye, kept inside it by the caller.
float4 colour_at(float2 at) { return colorIn.SampleLevel(linearClamp, float3((at + area.xy) * area.zw, 0), 0); }
float4 read(float2 at) { return colour_at(clamp(at, float2(0.5, 0.5), size.xy - 0.5)); }
#ifdef SQVFR_PACED_D3D12
// The frame before's eye at its pixel `at` (Picture Perfect: what frame N uncovered stood there one frame earlier).
float4 read_before(float2 at) {
    return beforeIn.SampleLevel(linearClamp, float3((clamp(at, 0.5, size.xy - 0.5) + beforeArea.xy) * beforeArea.zw, 0), 0);
}
bool has_before() { return beforeArea.z > 0 && pushInfo.x < 0; }
// Where frame N's pixel s stood in the frame before's picture: s plus its own vector as the game drew it (the head's
// turn and move and the content's motion in it; the push has the head taken out and the eye's drift in, so it can't
// say). Outside the picture: the vector at its edge.
float2 raw_eye(float2 x) {  // the game's own vector at the eye's pixel x, in the eye's pixels
    float2 uv = uv_in(outerTan, tangents(clamp(x, 0.5, size.xy - 0.5)));
    int2 a = clamp(int2(floor(uv * size.zw + jit.xy)), int2(0, 0), int2(size.zw) - 1);
    float2 v = rawIn.Load(int3(a, 0)) * vecUnit.xy;  // the view's pixels
    float2 k = float2((outerTan.y - outerTan.x) / (outTan.y - outTan.x) * size.x / size.z,
                      (outerTan.z - outerTan.w) / (outTan.z - outTan.w) * size.y / size.w);  // eye px a view pixel
    return v * k;
}
// Vectors with the head's motion taken out (vecUnit.w 1) say where it stood as frame N's pose saw it: the head's turn
// and move then carry it into the frame before's picture, as push_ps's head_vector (its distance `metres`).
float2 head_eye(float2 x, float metres) {
    float3 d = float3(tangents(x), -1);
    float3 r = float3(dot(hrot0.xyz, d), dot(hrot1.xyz, d), dot(hrot2.xyz, d));
    if (metres < 1e29) r += float3(hrot0.w, hrot1.w, hrot2.w) / metres;
    return r.z < -1e-6 ? uv_in(outTan, r.xy / -r.z) * size.xy : x;
}
// Frame N's pixel xN in the frame before's picture, its vector and distance read at `at`.
float2 before_of(float2 xN, float2 at) {
    float2 b = xN + raw_eye(at);
    [branch] if (vecUnit.w > 0) b = head_eye(b, distance_at(at));
    return b;
}
float2 before_at(float2 s) { return before_of(s, s); }
// The reactive mask's hold at the eye's pixel x, as the core engine's warp (flags_at): its flags (react.w 1-255, each
// texel held fully where its byte has one, a one-texel bilinear feather), or its value over the threshold (react.w -1).
uint mask_byte(Texture2D<float> m, int2 t, int2 last) { return uint(round(saturate(m.Load(int3(clamp(t, 0, last), 0))) * 255)); }
float bits_hold(Texture2D<float> m, float2 tp, uint bits) {  // (tp in the mask's own texels)
    uint2 dims;
    m.GetDimensions(dims.x, dims.y);
    int2 last = int2(dims) - 1, i = int2(floor(tp - 0.5));
    float2 f = tp - 0.5 - floor(tp - 0.5);
    float h00 = (mask_byte(m, i, last) & bits) ? 1 : 0, h10 = (mask_byte(m, i + int2(1, 0), last) & bits) ? 1 : 0;
    float h01 = (mask_byte(m, i + int2(0, 1), last) & bits) ? 1 : 0, h11 = (mask_byte(m, i + int2(1, 1), last) & bits) ? 1 : 0;
    return lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y);
}
float flags_at(float2 x) {
    if (react.x <= 0 || react.w == 0) return 0;
    float2 t = tangents(x), uv = uv_in(outerTan, t), fuv;
    float fw = react.y > 0 ? focus_weight(t, fuv) : 0;
    uint2 fd;
    focusReactiveIn.GetDimensions(fd.x, fd.y);
    float2 ftp = fuv * float2(fd) + jit.zw * float2(fd) / max(focus.zw, 1);  // (its own size: the focus maps may be reduced)
    if (react.w > 0) {
        uint bits = uint(react.w);
        uint2 od;  // (the mask's own size, as the focus one's below)
        reactiveIn.GetDimensions(od.x, od.y);
        float h = inside(uv) ? bits_hold(reactiveIn, uv * float2(od) + jit.xy * float2(od) / size.zw, bits) : 0;
        return fw > 0 ? lerp(h, bits_hold(focusReactiveIn, ftp, bits), fw) : h;
    }
    float r = inside(uv) ? reactiveIn.SampleLevel(linearClamp, (uv * size.zw + jit.xy) / size.zw, 0) : 0;
    if (fw > 0) r = lerp(r, focusReactiveIn.SampleLevel(linearClamp, ftp / float2(fd), 0), fw);
    return r > react.z ? saturate(r) : 0;
}
#endif
// Catmull-Rom in five bilinear reads, held to the four pixels around: a bilinear read between two pixels blurs them, and
// every other frame blurred shows as a flicker of the detail.
float4 read_sharp(float2 at) {
    float2 b = floor(at - 0.5) + 0.5, f = at - b;
    if (look.x <= 0 || any(at < 2) || any(at > size.xy - 2) || all(min(f, 1 - f) < 0.02)) return read(at);
    float2 w0 = f * (-0.5 + f * (1 - 0.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    float2 w1 = 1 + f * f * (-2.5 + 1.5 * f), w2 = 1 - w0 - w1 - w3, w12 = w1 + w2;
    float2 t0 = b - 1, t3 = b + 2, t12 = b + w2 / w12;
    float4 c = colour_at(t12) * (w12.x * w12.y);
    c += colour_at(float2(t12.x, t0.y)) * (w12.x * w0.y);
    c += colour_at(float2(t0.x, t12.y)) * (w0.x * w12.y);
    c += colour_at(float2(t3.x, t12.y)) * (w3.x * w12.y);
    c += colour_at(float2(t12.x, t3.y)) * (w12.x * w3.y);
    c /= w12.x * w12.y + w12.x * (w0.y + w3.y) + w12.y * (w0.x + w3.x);
    int4 i = int4(int2(b) + int2(area.xy), 0, 0);
    float4 p0 = colorIn.Load(i), p1 = colorIn.Load(i, int2(1, 0));
    float4 p2 = colorIn.Load(i, int2(0, 1)), p3 = colorIn.Load(i, int2(1, 1));
    return clamp(c, min(min(p0, p1), min(p2, p3)), max(max(p0, p1), max(p2, p3)));
}

// A view's four bilinear taps about texel position tp: their pushes, distances and weights.
struct Taps {
    float2 f[4];
    float d[4];
    float w[4];
};
Taps taps_of(Texture2D<float2> pm, Texture2D<float> dm, float2 tp, float2 tsize) {
    Taps t;
    float2 b = tp - 0.5;
    float2 fl = floor(b);
    float2 fr = b - fl;
    int2 last = int2(tsize) - 1;
    [unroll] for (int k = 0; k < 4; ++k) {
        int2 o = int2(k & 1, k >> 1);
        int2 c = clamp(int2(fl) + o, int2(0, 0), last);
        t.f[k] = pm.Load(int3(c, 0));
        t.d[k] = distance_of(dm.Load(int3(c, 0)));
        t.w[k] = (o.x ? fr.x : 1 - fr.x) * (o.y ? fr.y : 1 - fr.y);
    }
    return t;
}
// Eye pixel q's texel position in view `view` (0 outer, 1 focus). False: outside it.
bool view_texel(int view, float2 q, out float2 tp) {
    float2 t = tangents(q);
    if (view == 0) {
        float2 uv = uv_in(outerTan, t);
        tp = uv * size.zw + jit.xy;
        return inside(uv);
    }
    float2 fuv = focus_uv(t);
    tp = fuv * focus.zw + jit.zw;
    return inside(fuv);
}
Taps view_taps(int view, float2 tp) {
    if (view == 0) return taps_of(pushIn, depthIn, tp, size.zw);
    return taps_of(focusPushIn, focusDepthIn, tp, focus.zw);
}

// The nearer surface's share of the eye's pixel at x (tp its texel position in the outer view, s the taps there) by its
// colour, between the nearer taps' and the farther taps': an outer texel covers many pixels of the eye, so the taps'
// bilinear share (prior) would show a thin post half at its new place and half at its old one. The prior where the two
// surfaces look alike.
float colour_cover(float2 x, float2 tp, Taps s, float split, float prior) {
    float2 fl = floor(tp - 0.5);
    float3 cn = float3(0, 0, 0), cf = float3(0, 0, 0);
    float wn = 0, wf = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        float2 uv = (fl + float2(k & 1, k >> 1) + 0.5 - jit.xy) / size.zw;
        float2 t = float2(outerTan.x + uv.x * (outerTan.y - outerTan.x), outerTan.z - uv.y * (outerTan.z - outerTan.w));
        float3 c = read(pixel_of(t)).rgb;
        if (s.d[k] < split) {
            cn += c;
            wn += 1;
        } else {
            cf += c;
            wf += 1;
        }
    }
    if (wn < 0.5 || wf < 0.5) return prior;
    cn /= wn;
    cf /= wf;
    float3 e = cn - cf;
    float ee = dot(e, e);
    if (ee < 1e-8) return prior;
    float t = saturate(dot(read(x).rgb - cf, e) / ee);
    return lerp(prior, t, saturate(sqrt(ee) / 0.1));
}

// The nearest of the four texels around q in the view that shows it, 0 outside the eye: what a read at q can have in it.
float nearest_at(float2 q) {
    float2 t = tangents(q), fuv;
    float4 g;
    [branch] if (focus_weight(t, fuv) > 0) {
        g = gameFocusDepthIn.GatherRed(linearClamp, fuv + jit.zw / focus.zw);
    } else {
        float2 uv = uv_in(outerTan, t);
        if (!inside(uv)) return 0;
        g = gameDepthIn.GatherRed(linearClamp, uv + jit.xy / size.zw);
    }
    return distance_of(max(max(g.x, g.y), max(g.z, g.w)));
}
// The background at q, at distance d with the push f, where the nearer surface with the push n stood or comes to stand:
// moved on; where that reads the nearer one, its neighbour behind that one's way, or as far along as it reads the
// background. Frame N has nothing that shows it there.
float4 background(float2 q, float2 f, float2 n, float d) {
#ifdef SQVFR_PACED_D3D12
    // Picture Perfect: the background moved back from frame N stood in the frame before where its whole vector says;
    // what frame N's nearer surface hid there, the frame before showed.
    [branch] if (has_before()) {
        // (the background's own vector and push where frame N shows it, as background() below finds it: at q - f
        // frame N may show the nearer surface, whose vector isn't the background's)
        float2 w = n - f, pb = q - f;
        float2 c[5] = {q - f, q - f - w, q - f - w * 1.35, q - f * 0.66, q - f * 0.33};
        bool seen = false;
        [unroll] for (int j = 0; j < 5; ++j) {
            [branch] if (!seen && nearest_at(c[j]) * thr.z > d) {
                pb = c[j];
                seen = true;
            }
        }
        // (none found: q - f may lie on the nearer surface, its vector not the background's; frame N alone then)
        float2 b = vecUnit.z > 0 ? q - f + f / -pushInfo.x : before_of(q - push(pb), pb);
        if ((seen || vecUnit.z > 0) && all(b >= 0.5) && all(b <= size.xy - 0.5)) return read_before(b);
    }
#endif
    float2 way = n - f;
    float2 p[5] = {q - f, q - f - way, q - f - way * 1.35, q - f * 0.66, q - f * 0.33};
    [unroll] for (int k = 0; k < 5; ++k) {
        [branch] if (nearest_at(p[k]) * thr.z > d) return read(p[k]);
    }
    return read(q - f);
}

)hlsl"
    R"hlsl(// Where the generated frame's surfaces at q are not just frame N's moved on together: a nearer one drives over q, stands
// beside a farther one there, or q's own went away and uncovered what is behind. False: one surface.
bool layered(int view, float2 q, out float4 c) {
    c = float4(0, 0, 0, 0);
    float2 tp;
    if (thr.z <= 1 || !view_texel(view, q, tp)) return false;
    // Most pixels: one surface in the texels around q, and the same one lands there.
    float4 g;
    uint4 v4;
    if (view == 0) {
        g = depthIn.GatherRed(pointClamp, tp / size.zw);
        v4 = landIn.GatherRed(pointClamp, tp / size.zw);
    } else {
        g = focusDepthIn.GatherRed(pointClamp, tp / focus.zw);
        v4 = focusLandIn.GatherRed(pointClamp, tp / focus.zw);
    }
    float nearest = distance_of(max(max(g.x, g.y), max(g.z, g.w)));
    float farthest = distance_of(min(min(g.x, g.y), min(g.z, g.w)));
#ifdef SQVFR_PACED_D3D12
    // F2: a view coarser than the eye: a nearer surface's soft edge reaches pixels up to two texels from it whose own
    // texels are all farther. Where such a surface went away (its push apart from here), the pixel's share of its colour
    // (against the colour one texel beyond, on the far side) is what stays behind: there, what stands behind instead.
    // A pixel holding less than a tenth of the two colours' difference keeps its own; the two must differ by 5% at all.
    // Not where the nearer surface lands now (the land map within a texel: a thin one moving a pixel or two). Cost: nine
    // gathers for every pixel with one surface in its four texels; the 25 loads and the rest only near an edge.
    [branch] if (((uint)thin.x & 2) != 0 && view == 0 && size.z < size.x * 0.9 && farthest <= nearest * thr.z) {
        float2 own = pushIn.Load(int3(clamp(int2(floor(tp)), int2(0, 0), int2(size.zw) - 1), 0));
        float2 sp;
        [branch] if (view_texel(0, q - own, sp)) {
            int2 last = int2(size.zw) - 1, a0 = clamp(int2(floor(sp)), int2(0, 0), last);
            float dHere = distance_of(depthIn.Load(int3(a0, 0)));
            // (first the nearest of the 6 x 6 texels around, in nine gathers: only edge pixels go on)
            float2 guv = (float2(a0) + 0.5) / size.zw;
            float nearDepth = 0;
            [unroll] for (int gy = -2; gy <= 2; gy += 2)
                [unroll] for (int gx = -2; gx <= 2; gx += 2) {
                    float4 g4 = depthIn.GatherRed(pointClamp, guv, int2(gx, gy));
                    nearDepth = max(nearDepth, max(max(g4.x, g4.y), max(g4.z, g4.w)));
                }
            [branch] if (distance_of(nearDepth) * thr.z < dHere) {
                int2 na = a0;
                float dNear = dHere;
                [unroll] for (int k = 0; k < 25; ++k) {
                    int2 a = clamp(a0 + int2(k % 5 - 2, k / 5 - 2), int2(0, 0), last);
                    float dk = distance_of(depthIn.Load(int3(a, 0)));
                    if (dk < dNear) {
                        dNear = dk;
                        na = a;
                    }
                }
                // (an edge, not a slope: the push jumps by over a pixel right where the nearer surface ends, and
                // the texel past it moves with this pixel's surface within a pixel)
                int2 away = int2(sign(float2(a0 - na)));
                int2 nb = clamp(na + away, int2(0, 0), last), fa = clamp(a0 + away, int2(0, 0), last);
                float2 nPush = pushIn.Load(int3(na, 0)), bPush = pushIn.Load(int3(nb, 0));
                bool lands = false;  // (the nearer surface lands within a texel of q: its pixels, not its remains)
                int2 at = clamp(int2(floor(tp)), int2(0, 0), last);
                [unroll] for (int j = 0; j < 9; ++j) {
                    uint lv = landIn.Load(int3(clamp(at + int2(j % 3 - 1, j / 3 - 1), int2(0, 0), last), 0));
                    lands = lands || (lv != kNowhere && float(lv >> 20) <= key_of(dNear * thr.z) + 1);
                }
                [branch] if (!lands && dNear * thr.z < dHere && length(nPush - bPush) > 1 && length(bPush - own) < 1 &&
                             distance_of(depthIn.Load(int3(fa, 0))) * thr.z >= dHere) {
                    float2 un = (float2(na) + 0.5 - jit.xy) / size.zw, uf = (float2(fa) + 0.5 - jit.xy) / size.zw;
                    float3 cn = read(pixel_of(float2(outerTan.x + un.x * (outerTan.y - outerTan.x),
                                                     outerTan.z - un.y * (outerTan.z - outerTan.w)))).rgb;
                    float3 cf = read(pixel_of(float2(outerTan.x + uf.x * (outerTan.y - outerTan.x),
                                                     outerTan.z - uf.y * (outerTan.z - outerTan.w)))).rgb;
                    float3 e = cn - cf;
                    float ee = dot(e, e);
                    [branch] if (ee > 0.0025 && dot(read(q - own).rgb - cf, e) / ee > 0.1) {
                        // (what stands behind: as far past this pixel as the far texel is past its own, away from the
                        // nearer surface; depth alone would call this very pixel background)
                        float2 ua = (float2(a0) + 0.5 - jit.xy) / size.zw;
                        float2 pa = pixel_of(float2(outerTan.x + ua.x * (outerTan.y - outerTan.x),
                                                    outerTan.z - ua.y * (outerTan.z - outerTan.w)));
                        float2 pf = pixel_of(float2(outerTan.x + uf.x * (outerTan.y - outerTan.x),
                                                    outerTan.z - uf.y * (outerTan.z - outerTan.w)));
                        c = read(q - own + (pf - pa));
                        return true;
                    }
                }
            }
        }
    }
#endif
    float4 keys = float4(v4 >> 20);
    if (farthest <= nearest * thr.z && all(keys >= key_of(nearest / thr.z)) &&
        any(keys <= key_of(nearest * thr.z) + 1))
        return false;
    Taps t = view_taps(view, tp);
    float dmin = 1e30, dmax = 0;
    float2 fNear = float2(0, 0), fFar = float2(0, 0);
    int k;
    [unroll] for (k = 0; k < 4; ++k) {
        if (t.d[k] < dmin) {
            dmin = t.d[k];
            fNear = t.f[k];
        }
        if (t.d[k] > dmax) {
            dmax = t.d[k];
            fFar = t.f[k];
        }
    }
    // What lands within a texel of q: the nearest, and whether q's own surface is among it.
    int2 size2 = view == 0 ? int2(size.zw) : int2(focus.zw);
    int2 at = clamp(int2(floor(tp)), int2(0, 0), size2 - 1);
    uint best = kNowhere;
    int2 bestAt = at;
    bool stays = false;
    float lo = key_of(dmin / thr.z), hi = key_of(dmin * thr.z) + 1;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x) {
            int2 a = clamp(at + int2(x, y), int2(0, 0), size2 - 1);
            uint v = view == 0 ? landIn.Load(int3(a, 0)) : focusLandIn.Load(int3(a, 0));
            if (v < best) {
                best = v;
                bestAt = a;
            }
            float key = v >> 20;
            stays = stays || (v != kNowhere && key >= lo && key <= hi);
        }
    float dn = best == kNowhere ? 1e30 : key_distance(best);
    bool edge = dmax > dmin * thr.z;
    if (dn * thr.z < dmax) {  // two surfaces: the nearer one by its coverage where it comes from
        int2 from = bestAt - (int2((best >> 10) & 1023, best & 1023) - 512);
        float2 f = view == 0 ? pushIn.Load(int3(from, 0)) : focusPushIn.Load(int3(from, 0));
        if (!edge && dn * thr.z > dmin) return false;
        float split = sqrt(dn * min(dmax, dn * 1e4)), cover = 0;
        float2 sp, own = float2(0, 0);
        if (view_texel(view, q - f, sp)) {
            Taps s = view_taps(view, sp);
            [unroll] for (k = 0; k < 4; ++k) {
                if (s.d[k] >= split) continue;
                cover += s.w[k];
                own += s.f[k] * s.w[k];
            }
            if (cover > 1e-3) f = own / cover;
            if (view == 0 && cover > 0.02 && cover < 0.98) cover = colour_cover(q - f, sp, s, split, cover);
        }
        float4 back = float4(0, 0, 0, 0);
        [branch] if (cover < 1) {
            // q's own surface may be the one that went away: then what stands behind it.
            bool left = dmax <= split;
            back = left ? read(q - fNear) : background(q, fFar, f, dmax);
        }
        c = lerp(back, read(q - f), cover);
        return true;
    }
    if (edge && !stays) {
        c = background(q, fFar, fNear, dmax);
        return true;
    }
    if (stays || edge || length(fNear) < kStill) return false;
    // Nothing of q's surface stays. Its push reads something farther: uncovered. Something nearer: it comes out from
    // behind that one.
    float2 p = q - fNear;
    if (!inside(uv_in(outTan, tangents(p)))) return false;
    float d = distance_at(p);
    if (d > dmin * thr.z) {
        c = background(q, float2(0, 0), fNear, d);
        return true;
    }
    if (d * thr.z < dmin) {
        c = background(q, fNear, float2(0, 0), dmin);
        return true;
    }
    return false;
}

float luma(float4 c) { return dot(c.rgb, float3(0.2126, 0.7152, 0.0722)); }

// The tone, the square root of the luma: 8 bits hold it.
// At half the eye's size: frame N's (each texel its 2x2 pixels), the next frame's frame before.
float tone_ps(float4 pos : SV_Position) : SV_Target0 { return sqrt(saturate(luma(read(floor(pos.xy) * 2 + 1)))); }

// Where the frame before has what stood at the eye's pixel x then: its uv. The head's turn alone, as the runtime's.
float2 before_uv(float2 x) {
    float3 d = float3(tangents(x), -1);
    float3 r = float3(dot(hrot0.xyz, d), dot(hrot1.xyz, d), dot(hrot2.xyz, d));
    return r.z < -1e-6 ? uv_in(outTan, r.xy / -r.z) : float2(-1, -1);
}
// The frame before's tone as frame N's head pose sees it.
float turned_ps(float4 pos : SV_Position) : SV_Target0 {
    return histIn.SampleLevel(linearClamp, before_uv(pos.xy / hist.yz * size.xy), 0);
}

// The colour check: 1 where frame N's content at x (its push f) does not look as it did where its vector says it stood
// in the frame before: a shadow that keeps pace with its car, a reflection, a light changed. The luma before is taken
// as its range over a texel each way, so detail that shimmers or moved by under a texel passes.
#ifdef SQVFR_PACED_D3D12
#define mismatch mismatch_d3d11  // (the D3D12 engine's own follows: its dark floor from the constants)
#endif
float mismatch(float2 x, float2 f) {
    if (hist.x <= 0) return 0;
    [branch] if (drift.w > 0) {
        float2 t = drift_at(tangents(x), distance_at(x));
        f -= float2(t.x / (outTan.y - outTan.x), -t.y / (outTan.z - outTan.w)) * size.xy;
    }
    float lf = length(f);
    if (lf < 0.5) return 0;
    float2 uv = before_uv(x - f / (pushInfo.x < 0 ? min(pushInfo.x, -0.2) : max(pushInfo.x, 0.2)));
    if (!inside(uv)) return 0;
    float2 ht = 1.0 / hist.yz;
    float b0 = histIn.SampleLevel(linearClamp, uv, 0);
    float b1 = histIn.SampleLevel(linearClamp, uv + float2(ht.x, 0), 0);
    float b2 = histIn.SampleLevel(linearClamp, uv - float2(ht.x, 0), 0);
    float b3 = histIn.SampleLevel(linearClamp, uv + float2(0, ht.y), 0);
    float b4 = histIn.SampleLevel(linearClamp, uv - float2(0, ht.y), 0);
    float lo = min(b0, min(min(b1, b2), min(b3, b4))), hi = max(b0, max(max(b1, b2), max(b3, b4)));
    lo *= lo;
    hi *= hi;
    float now = 0.25 * (luma(read(x + float2(-0.5, -0.5))) + luma(read(x + float2(0.5, -0.5))) +
                        luma(read(x + float2(-0.5, 0.5))) + luma(read(x + float2(0.5, 0.5))));
    float m = max(0, max(lo - now, now - hi)) / (max(now, hi) + 0.02);
    return smoothstep(hist.w, hist.w * 2, m) * smoothstep(0.5, 1.5, lf);
}
#ifdef SQVFR_PACED_D3D12
#undef mismatch
// The check in a perceptual scale whatever the eye's view (thin.w 1: the view hands linear light, an _SRGB or float
// format, encoded by sRGB's curve, which keeps rising above 1 for HDR; 0: its values as they are, a gamma UNORM view or
// the switch off), with the D3D12 engine's floor under its ratio (thin.y; the D3D11 warp's 0.02) and the least change it
// counts (thin.z): a dark shadow that keeps pace with its car over a road that moves held as frame N drew it, a dark
// picture's noise not. (recon: framegen/paced-d3d12-thin)
float perceptual(float l) { return thin.w > 0 ? (l <= 0.0031308 ? l * 12.92 : 1.055 * pow(l, 1 / 2.4) - 0.055) : l; }
float mismatch(float2 x, float2 f) {
    if (hist.x <= 0) return 0;
    [branch] if (drift.w > 0) {
        float2 t = drift_at(tangents(x), distance_at(x));
        f -= float2(t.x / (outTan.y - outTan.x), -t.y / (outTan.z - outTan.w)) * size.xy;
    }
    float lf = length(f);
    if (lf < 0.5) return 0;
    float2 uv = before_uv(x - f / (pushInfo.x < 0 ? min(pushInfo.x, -0.2) : max(pushInfo.x, 0.2)));
    if (!inside(uv)) return 0;
    float2 ht = 1.0 / hist.yz;
    float b0 = histIn.SampleLevel(linearClamp, uv, 0);
    float b1 = histIn.SampleLevel(linearClamp, uv + float2(ht.x, 0), 0);
    float b2 = histIn.SampleLevel(linearClamp, uv - float2(ht.x, 0), 0);
    float b3 = histIn.SampleLevel(linearClamp, uv + float2(0, ht.y), 0);
    float b4 = histIn.SampleLevel(linearClamp, uv - float2(0, ht.y), 0);
    float lo = min(b0, min(min(b1, b2), min(b3, b4))), hi = max(b0, max(max(b1, b2), max(b3, b4)));
    lo = perceptual(lo * lo);
    hi = perceptual(hi * hi);
    float now = perceptual(0.25 * (luma(read(x + float2(-0.5, -0.5))) + luma(read(x + float2(0.5, -0.5))) +
                                   luma(read(x + float2(-0.5, 0.5))) + luma(read(x + float2(0.5, 0.5)))));
    float d = max(0, max(lo - now, now - hi));
    float m = d > thin.z ? d / (max(now, hi) + thin.y) : 0;
    return smoothstep(hist.w, hist.w * 2, m) * smoothstep(0.5, 1.5, lf);
}
#endif
)hlsl"
    R"hlsl(// ---------------------------------------------------------------- the pixels' own motion

// What the game blends over the scene (a fence's mesh and cables, a banner on the windscreen) has no vectors or depth of
// its own: it carries those of what is behind it. There the optical flow's vectors take over, texel by texel of a view,
// where they explain the image clearly better than the game's.

float2 vector_at(int2 a, int2 last) { return float2(vectorsIn.Load(int3(clamp(a, int2(0, 0), last), 0))); }
void order(inout float2 a, inout float2 b) {
    float2 t = min(a, b);
    b = max(a, b);
    a = t;
}
// The vectors as pushes, each the median of nine: every other cell around.
[numthreads(8, 8, 1)]
void flow_cs(uint3 id : SV_DispatchThreadID) {
    uint2 cells;
    vectorsIn.GetDimensions(cells.x, cells.y);
    if (any(id.xy >= cells)) return;
    float2 v[9];
    [unroll] for (uint k = 0; k < 9; ++k)
        v[k] = vector_at(int2(id.xy) + 2 * int2(k % 3, k / 3) - 2, int2(cells) - 1);
    order(v[1], v[2]); order(v[4], v[5]); order(v[7], v[8]);
    order(v[0], v[1]); order(v[3], v[4]); order(v[6], v[7]);
    order(v[1], v[2]); order(v[4], v[5]); order(v[7], v[8]);
    order(v[0], v[3]); order(v[5], v[8]); order(v[4], v[7]);
    order(v[3], v[6]); order(v[1], v[4]); order(v[2], v[5]);
    order(v[4], v[7]); order(v[4], v[2]); order(v[6], v[4]);
    order(v[4], v[2]);
    flowOut[id.xy] = -v[4] / 32 * (size.xy / hist.yz);
}

float2 eye_pixel(float2 texel) { return pixel_of(eye_tangents(texel)); }  // of the view in b1
float2 flow_at(float2 q) {
    uint2 cells;
    flowIn.GetDimensions(cells.x, cells.y);
    int2 a = int2(q / size.xy * hist.yz / 4);  // flow::kGrid
    return flowIn.Load(int3(clamp(a, int2(0, 0), int2(cells) - 1), 0));
}

// 1 where a view's texel looks better explained by the flow; pushIn and depthIn are the view's.
float want_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 q = eye_pixel(pos.xy);
    if (any(q < 0) || any(q >= size.xy)) return 0;
    float2 own = pushIn.Load(int3(int2(pos.xy), 0)) / pushInfo.x, flow = flow_at(q);
    [branch] if (length(flow - own) < 2) return 0;
    float offOwn = 0, offFlow = 0;
    [unroll] for (uint k = 0; k < 13; ++k) {  // a checkerboard of 5 x 5, 5 pixels apart
        float2 x = q + 5 * (float2((2 * k) % 5, (2 * k) / 5) - 2);
        float now = toneIn.SampleLevel(linearClamp, x / size.xy, 0);
        offOwn += abs(now - turnedIn.SampleLevel(linearClamp, (x - own) / size.xy, 0));
        offFlow += abs(now - turnedIn.SampleLevel(linearClamp, (x - flow) / size.xy, 0));
    }
    return offOwn > 13 * 0.01 && offFlow < offOwn * 0.75 ? 1 : 0;
}

// The view's push and depth with the flow in where enough texels around want it.
struct Chosen {
    float2 push : SV_Target0;
    float depth : SV_Target1;
};
Chosen choose_ps(float4 pos : SV_Position) {
    Chosen o;
    o.push = pushIn.Load(int3(int2(pos.xy), 0));
    o.depth = depthIn.Load(int3(int2(pos.xy), 0));
    float want = 0;  // of 5 x 5 texels, in nine reads of 2 x 2, 2 x 1, 1 x 2 and 1
    [unroll] for (uint k = 0; k < 9; ++k) {
        float2 c = float2(k % 3, k / 3) - 1;
        want += wantIn.SampleLevel(linearClamp, (pos.xy + c * 1.5) / viewSize.xy, 0) * (c.x ? 2 : 1) * (c.y ? 2 : 1);
    }
    [branch] if (want >= 9) {
        float2 flow = flow_at(eye_pixel(pos.xy)), own = o.push / pushInfo.x, f = flow * pushInfo.x;
        float len = length(f);
        o.push = pushInfo.y > 0 && len > pushInfo.y ? f * (pushInfo.y / len) : f;
        // It stands where a surface near by does that moves like it.
        float least = length(flow - own) < 3 ? 0 : 5;
        [loop] for (uint n = 0; n < 40 && least > 0; ++n) {
            float reach = 6 * exp2(n / 8);
            float a = (n % 8 + (n / 8 & 1) * 0.5) * 0.785398;
            int2 t = int2(pos.xy + reach * float2(cos(a), sin(a)) / abs(scale.xy));
            if (any(t < 0) || any(t >= int2(viewSize.xy))) continue;
            float off = length(pushIn.Load(int3(t, 0)) / pushInfo.x - flow) + reach * 0.02;
            if (off >= least || wantIn.Load(int3(t, 0)) > 0) continue;
            least = off;
            o.depth = depthIn.Load(int3(t, 0));
        }
    }
    o.push += drift_of(pos.xy, distance_of(o.depth));
    return o;
}

float4 warp_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 q = pos.xy - area.xy;
    float2 fuv;
    int view = focus_weight(tangents(q), fuv) >= 0.5 ? 1 : 0;
    float4 edge;
#ifdef SQVFR_PACED_D3D12
    float rq = flags_at(q);  // (the reactive mask: held fully, frame N's own pixel)
    if (rq >= 1) return read(q);
#endif
    if (layered(view, q, edge)) return edge;
    float2 fq = push(q);
    if (length(fq) < kStill) return read(q);
    float2 p = q - fq;
#ifdef SQVFR_PACED_D3D12
    // Picture Perfect: content from outside frame N's picture (its first step leaves the eye) was inside the frame
    // before's, a whole vector on.
    [branch] if (has_before() && (any(p < 0) || any(p > size.xy))) {
        float2 b = vecUnit.z > 0 ? p + fq / -pushInfo.x : before_at(p);
        if (all(b >= 0.5) && all(b <= size.xy - 0.5)) return read_before(b);
    }
#endif
    float2 fp = push(p);
    float off = length(p + fp - q);
    [branch] if (off > 0.2) {
        [unroll] for (int i = 1; i < 3; ++i) {  // kIterations
            p = q - fp;
            fp = push(p);
        }
        off = length(p + fp - q);
    } else {
        p = q - fp;  // settled: the push hardly changes over the rest
    }
    float blend = 0;
    [branch] if (thr.w > 0 && off > 0.2) {
        float unsettled = smoothstep(thr.x * 0.5, thr.x * 1.5, off);
        float apart = smoothstep(thr.y * 0.5, thr.y * 1.5, length(fp - fq));
        float farther = 0;
        if (apart > 0)
            farther = smoothstep(1 + (thr.z - 1) * 0.5, 1 + (thr.z - 1) * 1.5, distance_at(p) / max(distance_at(q), 1e-6));
        blend = max(unsettled, apart * farther);
    }
    blend = max(blend, max(mismatch(q, fq), mismatch(p, fp)));
#ifdef SQVFR_PACED_D3D12
    blend = max(blend, max(rq, flags_at(p)));  // (the reactive mask here or where the pixel came from: frame N's own)
#endif
    float4 c = blend < 1 ? read_sharp(p) : read(q);
    if (blend > 0 && blend < 1) c = lerp(c, read(q), blend);
    return c;
}
#ifdef SQVFR_PACED_D3D12
// Frame N's eye kept as it is, for the next frame's Picture Perfect.
float4 keep_ps(float4 pos : SV_Position) : SV_Target0 { return read(pos.xy); }
#endif
)hlsl";

}  // namespace simqvfr::layer::framegen_paced::warp
