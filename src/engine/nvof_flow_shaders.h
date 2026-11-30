// The HLSL of nvof_flow.cpp (compiled at runtime): the flow's input, its hints, its decoding and the merge.
#pragma once

namespace simqvfr::flow {

// One full-screen triangle (every pass here).
inline constexpr char kFlowVs[] = R"(
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
)";

// The flow's input: the eye's HDR colour as a log luminance on a fixed scale (the same mapping every frame: NVOFA
// matches brightness, and an adaptive one would move with the exposure), each output pixel the mean of n x n view
// pixels (2 x 2 bilinear taps a quarter of them). The source is the scene itself (the eye at o.xy in it) or the eye's
// copy (o.xy 0); the taps fall between two texels of the eye, never beside it. Macro RGBA: NVOFA takes four channels
// (the grey in each).
inline constexpr char kLumaPs[] = R"(
cbuffer L : register(b0) {
    float4 a;  // x: n (1, 2, 4); y, z: the source's width, height
    float4 o;  // x, y: the eye's top left in the source
};
Texture2D<float4> src : register(t0);
SamplerState lin : register(s0);
float grey(float3 c) {
    float l = dot(max(c, 0), float3(0.2126, 0.7152, 0.0722));
    return saturate((log2(l + 1.0 / 1024) + 10) / 16);  // 2^-10 .. 2^6 over 0 .. 1
}
#ifdef RGBA
float4 ps(float4 pos : SV_Position) : SV_Target {
#else
float ps(float4 pos : SV_Position) : SV_Target {
#endif
    float n = a.x;
    float2 base = floor(pos.xy) * n + o.xy;
    float g;
    if (n < 1.5) {
        g = grey(src.Load(int3(base, 0)).rgb);
    } else {
        float3 sum = 0;
        float k = 0;
        for (float j = 1; j < n; j += 2)
            for (float i = 1; i < n; i += 2) {
                sum += src.SampleLevel(lin, (base + float2(i, j)) / a.yz, 0).rgb;
                k += 1;
            }
        g = grey(sum / k);
    }
#ifdef RGBA
    return float4(g, g, g, 1);
#else
    return g;
#endif
}
)";

// NVOFA's external hints: per 8 x 8 block of its input, the reprojection's vector at the block's centre, as a flow
// between the two jittered images (input: this frame, reference: the last; S10.5 fixed point, in input pixels).
// The reprojection's vector is where the point was minus where it is, both without jitter; the images carry it, so the
// flow between them is that plus the jitter's move: + (before - now). Macro HINT_UINT: the hint texture is unsigned.
inline constexpr char kHintPs[] = R"(
cbuffer H : register(b0) {
    float4 a;  // x: a hint block in view pixels (8 n); y: 1 / n; z, w: the view's width, height
    float4 b;  // x, y: the jitter's image shift, the frame before's minus this frame's (view pixels)
};
Texture2D<float2> vec : register(t0);
#ifdef HINT_UINT
uint2 ps(float4 pos : SV_Position) : SV_Target {
#else
int2 ps(float4 pos : SV_Position) : SV_Target {
#endif
    int2 p = min(int2((floor(pos.xy) + 0.5) * a.x), int2(a.zw) - 1);
    float2 flow = (vec.Load(int3(p, 0)) + b.xy) * a.y;
    int2 v = int2(clamp(round(flow * 32), -32768, 32767));
#ifdef HINT_UINT
    return uint2(v) & 0xffff;
#else
    return v;
#endif
}
)";

// NVOFA's output decoded, per grid cell: x, y the vector in view pixels as DLSS takes it (where it was minus where it
// is, the jitter's move taken off), z the cell's matching cost (0..1; 0 without a cost buffer), w 1 where at least two
// of its eight neighbours agree with it within the threshold (a cell alone is the flow's noise, not a car: a car spans
// many cells). Macro FLOW_UINT: the flow texture is unsigned (its 16-bit values sign-extended here).
inline constexpr char kDecodePs[] = R"(
cbuffer D : register(b0) {
    float4 a;  // x: view pixels per input pixel (n); y: the agreement threshold (view pixels); z: 1 with the cost
    float4 b;  // x, y: the jitter's image shift, before minus now (view pixels); z, w: the grid's width, height
};
#ifdef FLOW_UINT
Texture2D<uint2> flowIn : register(t0);
#else
Texture2D<int2> flowIn : register(t0);
#endif
Texture2D<uint> costIn : register(t1);
float2 at(int2 c) {
    c = clamp(c, int2(0, 0), int2(b.zw) - 1);
#ifdef FLOW_UINT
    int2 v = asint(flowIn.Load(int3(c, 0)) << 16) >> 16;
#else
    int2 v = flowIn.Load(int3(c, 0));
#endif
    return float2(v) / 32 * a.x - b.xy;
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    int2 c = int2(pos.xy);
    float2 f = at(c);
    int agree = 0;
    for (int j = -1; j <= 1; ++j)
        for (int i = -1; i <= 1; ++i)
            if (i != 0 || j != 0)
                agree += length(at(c + int2(i, j)) - f) < a.y ? 1 : 0;
    float cost = a.z > 0 ? costIn.Load(int3(c, 0)) / 255.0 : 0;
    return float4(f, cost, agree >= 2 ? 1 : 0);
}
)";

// A view's vectors with its eye's flow: the view's pixel through its remap into the eye (an eye: itself), the eye's
// cell there, its vector scaled into the view's pixels. Hybrid (rule.x 1): the flow only where the reprojection can't
// know. First the depth: the pixel reprojected into the frame before (R, as the vectors' shader does) lands where the
// frame before's depth is the depth the reprojection predicts (within 2%, the gate's test): it stood still in the
// world (the road, the kerbs, the barriers), its vector is the reprojection's whatever the flow says. Only where the
// depth disagrees (something moved on its own: another car; or what it uncovered) may the flow's vector take its place,
// where its cell agreed with its neighbours, beyond the cockpit and short of the sky, its cost low, and it differs from
// the reprojection by more than the threshold and 10% of the reprojection's length. Flow alone (rule.x 2): the flow
// wherever its cell agreed.
inline constexpr char kMergePs[] = R"(
cbuffer M : register(b0) {
    float4 view;   // the view's width, the band's top row, the whole view's height (0: no band), the view's height
    float4 remap;  // the view's clip from the eye's: x = r.x x_eye + r.y, y = r.z y_eye + r.w
    float4 eye;    // the eye's width, height; a flow cell in eye pixels; 0
    float4 cells;  // the flow's width, height (cells); the view's pixels per eye pixel, x and y
    float4 rule;   // the mode; the cockpit's distance (m); the threshold (view pixels); the most cost (0..1)
    float4 depth;  // depth = x + y / distance; z the sky's distance (m); w the band's move (rows, added to y)
    row_major float4x4 R;  // this frame's clip (as rendered) -> the frame before's (without its jitter): the world
    float4 before;  // x, y: the frame before's clip shift (its jitter as rendered); z: 1 with its depth (the test on)
};
Texture2D<float2> vecIn : register(t0);
Texture2D<float> depthIn : register(t1);
Texture2D<float4> flowIn : register(t2);
Texture2D<float> depthBeforeIn : register(t3);  // the view's depth the frame before (its own texels: a band's too)
SamplerState lin : register(s0);
// Did this point stand still in the world? The frame before's depth where the reprojection puts it is the depth it
// predicts there (the four texels a bilinear lookup blends, 2% wider: a slope, an edge the jitter moved).
bool stood_still(float2 ndc, float d, float height) {
    float4 b = mul(float4(ndc, d, 1), R);
    if (b.w <= 1e-6)
        return false;
    float2 n = b.xy / b.w + before.xy;
    if (any(abs(n) >= 1))
        return false;
    // The whole view's pixel the frame before, then the band's (its top then view.y - its move).
    float2 px = float2((n.x + 1) * 0.5 * view.x, (1 - n.y) * 0.5 * height) - float2(0, view.y - depth.w);
    float2 uv = px / float2(view.x, view.w);
    if (any(uv < 0) || any(uv > 1))
        return false;
    float predicted = b.z / b.w;
    float4 seen = depthBeforeIn.GatherRed(lin, uv);
    float lo = min(min(seen.x, seen.y), min(seen.z, seen.w)), hi = max(max(seen.x, seen.y), max(seen.z, seen.w));
    float slack = 0.02 * max(abs(predicted), 1e-7);
    return predicted >= lo - slack && predicted <= hi + slack;
}
float2 ps(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float2 r = vecIn.Load(int3(p, 0));
    float height = view.z > 0 ? view.z : view.w;
    float2 at = pos.xy + float2(0, view.y);
    float2 ndc = float2(at.x / view.x * 2 - 1, 1 - at.y / height * 2);
    float2 e = float2((ndc.x - remap.y) / remap.x, (ndc.y - remap.w) / remap.z);
    if (any(abs(e) > 1))
        return r;
    float2 epx = float2((e.x + 1) * 0.5 * eye.x, (1 - e.y) * 0.5 * eye.y);
    int2 cell = min(int2(epx / eye.z), int2(cells.xy) - 1);
    float4 f = flowIn.Load(int3(cell, 0));
    if (f.w < 0.5)
        return r;
    float2 fv = f.xy * cells.zw + float2(0, depth.w);
    if (rule.x > 1.5)
        return fv;
    float d = depthIn.Load(int3(p, 0));
    float away = d - depth.x;
    float metres = abs(away) > 1e-9 ? depth.y / away : 1e9;
    if (!(metres > rule.y && metres < depth.z))
        return r;
    if (before.z > 0 && stood_still(ndc, d, height))
        return r;
    if (f.z > rule.w)
        return r;
    if (length(fv - r) < max(rule.z, 0.1 * length(r)))
        return r;
    return fv;
}
)";

}  // namespace simqvfr::flow
