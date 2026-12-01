// Frame generation 2x, phase 2 (layer/framegen.h): the generated frame is real frame N extrapolated half a game frame
// on, from the game's own motion vectors, instead of a plain copy. This header is the warp's math on the CPU, the
// reference the shader (kWarpShader, below) follows and tests/framegen_test.cpp checks:
//
// - The motion map, in the composed output's pixels, made from the OUTER (periphery) view's vectors through the
//   compositor's own mapping: an output pixel's tangents in its eye's frame (the projection view's FOV it is submitted
//   with), then where those tangents fall in the outer view (its tangents, EyeComposition::outerTan). The focus area
//   takes the outer view's vectors under it too, so its edge is never motion. The outer view's vectors (engine/
//   dlss_views.h dlss_framegen_vectors) are in its render pixels (x right, y down) towards the frame before, with the
//   head's own motion taken out (the runtime's reprojection of the generated frame turns it with the head).
// - Half a game frame on: a pixel at p in frame N stands at p + f(p) at N + 1/2, f = -fraction x v (fraction 0.5: the
//   vectors are N-1 -> N, the generated frame sits between N and N+1), each axis scaled from the outer view's pixels to
//   the output's, its length clamped to `motionLimit` (a share of the output view's width).
// - A backward gather: for an output pixel q, the p with p + f(p) = q, by fixed-point iteration from p = q
//   (p <- q - f(p)), kWarpIterations times; the colour of frame N at p. A pixel whose own push is under kWarpStill
//   stays (the gather from it would stay at it).
// - Artifact suppression (0-100, 0 off): where the gather didn't settle (|p + f(p) - q| above a tolerance), or where p's
//   motion and q's disagree and p lies farther than q's surface (q's object moved off what was behind it: disoccluded),
//   the unwarped pixel (frame N at q) instead. Stronger suppression, tighter thresholds.
#pragma once

#include <algorithm>
#include <cmath>

#include "xr.h"

namespace simqvfr::layer {

// [experiment] framegen_mode: what the slot between shows.
enum class FramegenMode {
    Copy,         // frame N again (phase 1)
    Extrapolate,  // frame N pushed half a game frame on along the game's vectors (the default)
};

// [experiment] framegen_* (live: read at launch for now).
struct FramegenWarpSettings {
    FramegenMode mode = FramegenMode::Extrapolate;
    int motionLimitPercent = 10;  // the longest push, percent of the output view's width (1-50)
    int suppression = 90;         // artifact suppression 0-100 (0 off)
    int debug = 0;                // 0 off, 1 tint warped (green) and suppressed (red) pixels, 2 show the motion
    // Automatic 2x (to come): frame generation only while the game can't hold the full rate. The pacing asks
    // `automatic` through framegen_wanted_now; Fixed is always on.
    bool automatic = false;
};

inline constexpr float kWarpFraction = 0.5f;  // half a game frame: the generated frame between N and N+1
inline constexpr int kWarpIterations = 3;
inline constexpr float kWarpStill = 0.05f;  // a push this short: the pixel stays (the gather from q stays at q)

struct Vec2 {
    float x = 0, y = 0;
};

// The mapping from the outer view's vectors to the output's pixels (one eye).
struct WarpGeometry {
    float outTan[4] = {};    // the output view's tangents: left, right, up, down (its projection view's FOV)
    float outerTan[4] = {};  // the outer view's: left, right, up, down (EyeComposition::outerTan)
    float outW = 0, outH = 0;  // the output view's pixels
    float vecW = 0, vecH = 0;  // the outer view's vectors' (its render size)
};

inline void fov_tangents_of(const XrFovf& fov, float (&t)[4]) {
    t[0] = std::tan(fov.angleLeft);
    t[1] = std::tan(fov.angleRight);
    t[2] = std::tan(fov.angleUp);
    t[3] = std::tan(fov.angleDown);
}

// Output pixel (x, y) (its centre at +0.5) -> the outer view's uv (0..1 across it; outside: no vectors there).
inline Vec2 warp_outer_uv(const WarpGeometry& g, float x, float y) {
    const float tx = g.outTan[0] + x / g.outW * (g.outTan[1] - g.outTan[0]);
    const float ty = g.outTan[2] - y / g.outH * (g.outTan[2] - g.outTan[3]);
    return {(tx - g.outerTan[0]) / (g.outerTan[1] - g.outerTan[0]), (g.outerTan[2] - ty) / (g.outerTan[2] - g.outerTan[3])};
}

// An outer view vector (its pixels) -> output pixels: the tangents per pixel of each.
inline Vec2 warp_vector_scale(const WarpGeometry& g) {
    return {((g.outerTan[1] - g.outerTan[0]) / g.vecW) * (g.outW / (g.outTan[1] - g.outTan[0])),
            ((g.outerTan[2] - g.outerTan[3]) / g.vecH) * (g.outH / (g.outTan[2] - g.outTan[3]))};
}

// The push f for a vector v (output pixels, towards the frame before): -fraction v, at most `limitPx` long.
inline Vec2 warp_push(Vec2 v, float limitPx) {
    Vec2 f{-kWarpFraction * v.x, -kWarpFraction * v.y};
    const float len = std::sqrt(f.x * f.x + f.y * f.y);
    if (limitPx > 0 && len > limitPx) {
        f.x *= limitPx / len;
        f.y *= limitPx / len;
    }
    return f;
}

// The thresholds for a suppression strength (0-100; 0: none).
struct WarpThresholds {
    bool on = false;
    float residualPx = 0;  // the gather unsettled by more: suppressed
    float motionPx = 0;    // p's push and q's apart by more ...
    float depthRatio = 0;  // ... with p this many times farther than q: disoccluded, suppressed
};
inline WarpThresholds warp_thresholds(int suppression) {
    WarpThresholds t;
    const float s = static_cast<float>(std::clamp(suppression, 0, 100)) / 100.0f;
    t.on = s > 0;
    t.residualPx = 6.0f + (0.75f - 6.0f) * s;
    t.motionPx = 48.0f + (2.0f - 48.0f) * s;
    t.depthRatio = 3.0f + (1.1f - 3.0f) * s;
    return t;
}

// A reversed depth (1 near) -> distance: depth = terms[0] + terms[1] / distance.
inline float warp_distance(float depth, const float (&terms)[2]) {
    const float den = depth - terms[0];
    return den > 1e-12f ? terms[1] / den : 1e30f;
}

struct WarpSample {
    Vec2 from;            // where frame N is read (the output's pixels)
    bool suppressed = false;
    bool moved = false;   // pushed by more than a tenth of a pixel
    float residual = 0;
};

// The gather for output pixel q (its centre), `push(p)` the push at p (the output's pixels) and `distance(p)` the
// surface's distance there.
template <class Push, class Distance>
WarpSample warp_gather(Vec2 q, const Push& push, const Distance& distance, const WarpThresholds& t) {
    if (const Vec2 f0 = push(q); std::hypot(f0.x, f0.y) < kWarpStill) {  // still (the shader's early way out)
        WarpSample still;
        still.from = q;
        return still;
    }
    Vec2 p = q;
    for (int i = 0; i < kWarpIterations; ++i) {
        const Vec2 f = push(p);
        p = {q.x - f.x, q.y - f.y};
    }
    const Vec2 fp = push(p), fq = push(q);
    WarpSample s;
    s.from = p;
    s.residual = std::hypot(p.x + fp.x - q.x, p.y + fp.y - q.y);
    s.moved = std::hypot(fp.x, fp.y) > 0.1f;
    if (t.on) {
        const bool unsettled = s.residual > t.residualPx;
        const bool disoccluded = !unsettled && std::hypot(fp.x - fq.x, fp.y - fq.y) > t.motionPx &&
                                 distance(p) > distance(q) * t.depthRatio;
        if (unsettled || disoccluded) {
            s.suppressed = true;
            s.from = q;
        }
    }
    return s;
}

// The warp's passes, per eye into the layer's chain:
// - push_ps, at the vectors' own size (the outer view's render): each texel's push in the output's pixels (the vectors
//   scaled, against them, half a frame, clamped to the limit), so the full-size pass below reads it ready-made.
// - ps, over the eye's output: the gather (kWarpIterations steps) on the push map, frame N's composed eye read where it
//   lands. A pixel whose own push is under kWarpStill px is frame N's pixel at once (the gather from q stays at q).
//   The depths are read only where the motions disagree. Every 4th pixel each way counted: sampled, suppressed, moved.
inline constexpr char kWarpShader[] = R"(
cbuffer W : register(b0) {
    float4 outTan;      // the output view's tangents: left, right, up, down
    float4 outerTan;    // the outer view's
    float4 size;        // output width, height; the push map's (the vectors' textures') width, height
    float4 src;         // the eye's top-left in frame N's image; that image's width, height
    float4 dst;         // the eye's top-left in the target; the push's limit (px); the fraction
    float4 thr;         // suppression: residual px, motion px, depth ratio; on
    float4 misc;        // the vectors' scale x, y (to output pixels); debug mode; depth term 0
    float4 misc2;       // depth term 1; the still threshold (px)
    float4 dsz;         // the generated eye's size in the target (smaller than the output: drawn at the native eye's
                        // size, the runtime scales it); its texel counts every 4th each way
};
Texture2D<float4> colorIn : register(t0);
Texture2D<float2> pushIn : register(t1);    // ps: the push map; push_ps: the vectors
Texture2D<float> depthIn : register(t2);
SamplerState linearClamp : register(s0);
RWByteAddressBuffer counts : register(u1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float2 push_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 f = -dst.w * pushIn.Load(int3(int2(pos.xy), 0)) * misc.xy;
    float len = length(f);
    return dst.z > 0 && len > dst.z ? f * (dst.z / len) : f;
}
float2 outer_uv(float2 q) {
    float tx = outTan.x + q.x / size.x * (outTan.y - outTan.x);
    float ty = outTan.z - q.y / size.y * (outTan.z - outTan.w);
    return float2((tx - outerTan.x) / (outerTan.y - outerTan.x), (outerTan.z - ty) / (outerTan.z - outerTan.w));
}
int2 texel(float2 uv) { return clamp(int2(uv * size.zw), int2(0, 0), int2(size.zw) - 1); }
bool inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }
float2 push(float2 q) {
    float2 uv = outer_uv(q);
    return inside(uv) ? pushIn.Load(int3(texel(uv), 0)) : float2(0, 0);
}
float distance_at(float2 q) {
    float2 uv = outer_uv(q);
    if (!inside(uv))
        return 1e30;
    float den = depthIn.Load(int3(texel(uv), 0)) - misc.w;
    return den > 1e-12 ? misc2.x / den : 1e30;
}
void count(float2 qd, bool suppressed, bool moved) {
    int2 iq = int2(qd);
    if (((iq.x | iq.y) & 3) == 0) {
        counts.InterlockedAdd(0, 1);
        if (suppressed)
            counts.InterlockedAdd(4, 1);
        if (moved)
            counts.InterlockedAdd(8, 1);
    }
}
float4 ps(float4 pos : SV_Position) : SV_Target0 {
    float2 qd = pos.xy - dst.xy;              // the target's pixel (its centre)
    float2 q = qd * size.xy / dsz.xy;         // the same place in the output's pixels
    float2 fq = push(q);
    if (length(fq) < misc2.y) {  // still: the gather from q stays at q
        float4 still = colorIn.SampleLevel(linearClamp, (src.xy + q) / src.zw, 0);
        if (misc.z == 2)
            still.rgb = float3(0.5, 0.5, 0);
        count(qd, false, false);
        return still;
    }
    float2 p = q - fq;
    [unroll] for (int i = 1; i < 3; ++i)
        p = q - push(p);
    float2 fp = push(p);
    float residual = length(p + fp - q);
    bool moved = length(fp) > 0.1;
    bool suppressed = false;
    if (thr.w > 0) {
        suppressed = residual > thr.x;
        if (!suppressed && length(fp - fq) > thr.y)
            suppressed = distance_at(p) > distance_at(q) * thr.z;
    }
    float2 from = suppressed ? q : p;
    from = clamp(from, float2(0.5, 0.5), size.xy - 0.5);
    float4 c = colorIn.SampleLevel(linearClamp, (src.xy + from) / src.zw, 0);
    if (misc.z == 1) {
        if (suppressed)
            c.rgb = lerp(c.rgb, float3(1, 0, 0), 0.4);
        else if (moved)
            c.rgb = lerp(c.rgb, float3(0, 1, 0), 0.25);
    } else if (misc.z == 2) {
        c.rgb = float3(0.5 + fq.x / 16, 0.5 + fq.y / 16, suppressed ? 1 : 0);
    }
    count(qd, suppressed, moved);
    return c;
}
)";

}  // namespace simqvfr::layer
