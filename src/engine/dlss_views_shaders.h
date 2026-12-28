// The HLSL of dlss_views/: the motion vectors, the gate and the stretch (compiled at runtime, macro MS).
#pragma once

namespace simqvfr {

// One full-screen triangle; the pixel shader resolves the view's depth (sample 0 of the scene's multisample depth, or
// the texel of a single-sample one) and writes its motion vector: the pixel reprojected into the frame before.
inline constexpr char kVectorsShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R;    // this frame's clip (as rendered) -> the frame before's (without its jitter): the world
    row_major float4x4 R2;   // the same for what is fixed to the player's seat (the head's motion alone)
    float4 js;               // this frame's clip shift x, y; the view's width, height
    float4 origin;           // the view's top-left in the depth texture; the projection's depth terms
    float4 extra;            // x: 1 with the car's box on
    row_major float4x4 T;    // this frame's clip -> the tracking space (through the head's view)
    float4 head;             // the eye's position in the tracking space
    float4 boxMin;           // the car's box about it: x right, y up, z back
    float4 boxMax;
    row_major float4x4 Inv;  // moving objects: this frame's clip (as rendered) -> the world
    row_major float4x4 B;    // the world -> the frame before's clip (without its jitter)
    float4 objects;          // x: how many object slots (0: none)
    float4 band;             // a band of the view's rows (DlssPass::focusBandTop): x its top row, y the view's height
                             // (0: no band), z the band's move since the frame before (rows, its vectors' y); w the
                             // view's pixels per texel each way (0: 1; 2: frame generation's vectors alone at half size)
};
// DEPTH_MS: the depth multisample (its first sample read); MS: the object slots too. MS alone: the depth is our copy
// (dlss_depth_copy_list, single-sample) while the scene and its slots are multisample.
#ifdef DEPTH_MS
Texture2DMS<float> depthIn : register(t0);
#else
Texture2D<float> depthIn : register(t0);
#endif
// Moving objects (DlssPass::objectSlots, objectMotion): the surface's object slot + 1 (0: the world), each object's
// motion in the world (rows: a point [x y z 1] times it is where it was the frame before).
#ifdef MS
Texture2DMS<uint> slotsIn : register(t1);  // multisample with the scene: its first sample, as the depth's
#else
Texture2D<uint> slotsIn : register(t1);
#endif
struct Motion {
    float3 r0, r1, r2, r3;
};
StructuredBuffer<Motion> motionIn : register(t2);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
bool in_car(float2 ndc, float d) {
    if (extra.x <= 0)
        return false;
    float4 q = mul(float4(ndc, d, 1), T);
    if (abs(q.w) < 1e-9)
        return false;
    float3 rel = q.xyz / q.w - head.xyz;
    return all(rel > boxMin.xyz) && all(rel < boxMax.xyz);
}
struct Out {
    float depth : SV_Target0;
    float2 motion : SV_Target1;
};
Out ps(float4 pos : SV_Position) {
    // At half size (vectors only), the view pixel this texel stands for is the nearest surface of its 2x2 block, so a
    // small or distant car keeps its own vector rather than the world's behind it (band.w 2: depth reversed, 1 near;
    // -2: 0 near).
    float texelSize = abs(band.w) > 0 ? abs(band.w) : 1;
    if (texelSize > 1) {
        int2 base = int2(floor(pos.xy)) * int(texelSize);
        int2 last = int2(js.zw) - 1;
        int2 best = base;
        float bestD = band.w > 0 ? -1e30 : 1e30;
        [unroll] for (int j = 0; j < 2; ++j) {
            [unroll] for (int i = 0; i < 2; ++i) {
                int2 q = min(base + int2(i, j), last) + int2(origin.xy);
#ifdef DEPTH_MS
                float dq = depthIn.Load(q, 0);
#else
                float dq = depthIn.Load(int3(q, 0));
#endif
                bool nearer = band.w > 0 ? dq > bestD : dq < bestD;
                if (nearer) {
                    bestD = dq;
                    best = q - int2(origin.xy);
                }
            }
        }
        pos.xy = float2(best) + 0.5;
    }
    int2 p = int2(pos.xy) + int2(origin.xy);
#ifdef DEPTH_MS
    float d = depthIn.Load(p, 0);
    // Vectors only (extra.w: 1 depth reversed, -1 0 near): the nearest of the pixel's samples, so a thin silhouette
    // (a wiper, a mirror) is the object's wherever any sample covers it, not sample 0's alone.
    if (extra.w != 0) {
        uint dw, dh, ns;
        depthIn.GetDimensions(dw, dh, ns);
        for (uint si = 1; si < ns; ++si) {
            float ds = depthIn.Load(p, si);
            d = extra.w > 0 ? max(d, ds) : min(d, ds);
        }
    }
#else
    float d = depthIn.Load(int3(p, 0));
#endif
    // In a band of the view's rows: the pixel's place in the whole view (the reprojection's clip is the view's).
    float2 size = band.y > 0 ? float2(js.z, band.y) : js.zw;
    float2 at = pos.xy + float2(0, band.x);
    float2 ndc = float2(at.x / size.x * 2 - 1, 1 - at.y / size.y * 2);
    bool car = in_car(ndc, d);
    float4 before = car ? mul(float4(ndc, d, 1), R2) : mul(float4(ndc, d, 1), R);
    if (!car && objects.x > 0) {  // a moving object's surface: its point moved back with it, then into the frame before
#ifdef MS
        uint word = slotsIn.Load(p, 0);
#else
        uint word = slotsIn.Load(int3(p, 0));
#endif
        word &= 0x7fff;  // (the top bit: a screen's change mark, engine/screen_changes.h kSlotWordMark)
        if (word > 0 && word <= (uint)objects.x) {
            float4 w = mul(float4(ndc, d, 1), Inv);
            if (abs(w.w) > 1e-20) {
                float3 at = w.xyz / w.w;
                Motion m = motionIn[word - 1];
                float3 was = at.x * m.r0 + at.y * m.r1 + at.z * m.r2 + m.r3;
                before = mul(float4(was, 1), B);
            }
        }
    }
    Out o;
    o.depth = d;
    // Where it was, in the band as it was (its move added: the frame before's band rows start band.z rows higher).
    o.motion = (before.w > 1e-6 ? (before.xy / before.w - (ndc - js.xy)) * float2(0.5 * size.x, -0.5 * size.y) : float2(0, 0)) +
               float2(0, band.z);
    return o;
}
)";

// Frame generation's vectors (DlssRun::framegenVectors): the view's vectors as made (the world's, the car's box, moving
// objects, the optical flow's) less the head's own motion between the frames, which the runtime's reprojection of a
// generated frame already makes: what moves in the head's frame (the car's travel past the world, other cars), in the
// view's render pixels, towards the frame before (as the vectors). The cockpit comes out still. Its constants are the
// vectors' (their first five, the same layout); extra.x 0 (no eye pose: no head view) leaves the vectors as they are.
inline constexpr char kFramegenVectorsShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R;
    row_major float4x4 R2;   // this frame's clip -> the frame before's, through the head's view (its motion alone)
    float4 js;               // this frame's clip shift x, y; the view's width, height
    float4 origin;
    float4 extra;            // x: 1 with the head's view (the eye's pose)
    row_major float4x4 T;
    float4 head, boxMin, boxMax;
    row_major float4x4 Inv;
    row_major float4x4 B;
    float4 objects;
    float4 band;             // w: the view's pixels per texel (0: 1; negative: depth 0 near)
};
Texture2D<float2> vectorsIn : register(t0);
Texture2D<float> depthIn : register(t1);
float2 ps(float4 pos : SV_Position) : SV_Target0 {
    int2 p = int2(pos.xy);
    float2 v = vectorsIn.Load(int3(p, 0));
    if (extra.x <= 0)
        return v;
    float d = depthIn.Load(int3(p, 0));
    float texelSize = abs(band.w) > 0 ? abs(band.w) : 1;
    float2 at = floor(pos.xy) * texelSize + 0.5 * texelSize;  // the block's middle (its vector the block's nearest's)
    float2 ndc = float2(at.x / js.z * 2 - 1, 1 - at.y / js.w * 2);
    float4 before = mul(float4(ndc, d, 1), R2);
    float2 head = before.w > 1e-6 ? (before.xy / before.w - (ndc - js.xy)) * float2(0.5 * js.z, -0.5 * js.w) : float2(0, 0);
    return v - head;
}
)";

// The gate: over a 64x64 grid, 16 points a cell, apart for the world (first target) and what is taken for the player's
// car (in its box, its vector the head's motion alone; with the box off: nearer than 8 m, the world's vectors; second
// target), each point looked up in the frame before at its own jitter (that frame was rendered with it). Its colour,
// both frames after the same small blur (a 3x3 tent: four bilinear taps half a texel off): how much the frame differs
// from the one before where the point stood (x), where its vector says it was (y), a pixel off that (z, four ways); the
// points counted (w). Its depth (third and fourth targets), which detail finer than a pixel doesn't scramble as it does
// the colour: whether the frame before's depth where the vector says the point was is the depth the reprojection
// predicts for it (within 2%), and whether it is this frame's where the point stood; for points within 1 km. Third
// target: the world's summed vector length in pixels, its points whose depth agrees along the vectors, standing; the
// car's summed length. Fourth: the car's agreeing along the vectors, standing; the points depth judged, the world's and
// the car's.
inline constexpr char kCheckShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R;
    row_major float4x4 R2;
    float4 js;
    float4 origin;           // z, w: the projection's depth terms (depth = z + w / distance)
    float4 extra;            // x: 1 with the car's box on; y, z: the frame before's clip shift (its jitter as rendered)
    row_major float4x4 T;    // this frame's clip -> the tracking space (through the head's view)
    float4 head;             // the eye's position in the tracking space
    float4 boxMin;           // the car's box about it: x right, y up, z back
    float4 boxMax;
};
Texture2D<float4> nowIn : register(t0);
Texture2D<float4> beforeIn : register(t1);
Texture2D<float> depthIn : register(t2);
Texture2D<float> depthBeforeIn : register(t3);
#ifdef VEC
Texture2D<float2> vecIn : register(t4);  // the view's vectors as given (DlssPass::vectorsScene), render pixels
#endif
SamplerState linearClamp : register(s0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float lum(float3 c) { return log2(1 + dot(max(c, 0), float3(0.2126, 0.7152, 0.0722))); }
// Whether `predicted` lies within the depths about uv (the four texels a bilinear lookup there would blend), 2% wider:
// a point between texels on a slope (the road far ahead changes depth faster than 2% a pixel in a small view) and an
// edge the jitter moved (the point's own side among them) both agree.
bool agrees(float2 uv, float predicted) {
    float4 seen = depthBeforeIn.GatherRed(linearClamp, uv);
    float lo = min(min(seen.x, seen.y), min(seen.z, seen.w)), hi = max(max(seen.x, seen.y), max(seen.z, seen.w));
    float slack = 0.02 * max(abs(predicted), 1e-7);
    return predicted >= lo - slack && predicted <= hi + slack;
}
float tent(Texture2D<float4> t, float2 uv) {
    float2 h = 0.5 / js.zw;
    float3 c = t.SampleLevel(linearClamp, uv + float2(-h.x, -h.y), 0).rgb + t.SampleLevel(linearClamp, uv + float2(h.x, -h.y), 0).rgb +
               t.SampleLevel(linearClamp, uv + float2(-h.x, h.y), 0).rgb + t.SampleLevel(linearClamp, uv + h, 0).rgb;
    return lum(0.25 * c);
}
float around(Texture2D<float4> t, float2 uv, float v) {
    float2 px = 1 / js.zw;
    return 0.25 * (abs(v - tent(t, uv + float2(px.x, 0))) + abs(v - tent(t, uv - float2(px.x, 0))) +
                   abs(v - tent(t, uv + float2(0, px.y))) + abs(v - tent(t, uv - float2(0, px.y))));
}
bool where(float2 ndc, float d, float4x4 m, out float2 uv, out float predicted) {
    float4 b = mul(float4(ndc, d, 1), m);
    uv = float2(0, 0);
    predicted = 0;
    if (b.w <= 1e-6)
        return false;
    float2 n = b.xy / b.w + extra.yz;
    uv = float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5);
    predicted = b.z / b.w;
    return all(abs(n) < 1);
}
bool in_car(float2 ndc, float d) {
    if (extra.x <= 0)
        return false;
    float4 q = mul(float4(ndc, d, 1), T);
    if (abs(q.w) < 1e-9)
        return false;
    float3 rel = q.xyz / q.w - head.xyz;
    return all(rel > boxMin.xyz) && all(rel < boxMax.xyz);
}
struct Out {
    float4 world : SV_Target0;
    float4 car : SV_Target1;
    float4 more : SV_Target2;
    float4 carDepth : SV_Target3;
};
Out ps(float4 pos : SV_Position) {
    Out o;
    o.world = 0;
    o.car = 0;
    o.more = 0;
    o.carDepth = 0;
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i) {
            float2 at = (floor(pos.xy) + (float2(i, j) + 0.5) / 4) / 64;
            int2 p = int2(at * js.zw);
            float2 c = (float2(p) + 0.5) / js.zw;
            float2 ndc = float2(c.x * 2 - 1, 1 - c.y * 2);
            float d = depthIn.Load(int3(p, 0));
            float2 a;
            float away = d - origin.z;
            float metres = abs(away) > 1e-9 ? origin.w / away : 1e9;
            bool car = extra.x > 0 ? in_car(ndc, d) : metres > 0 && metres < 8;
            bool on;
            float predicted;
#ifdef VEC
            // The game's side's vectors (DlssPass::vectorsScene): where they say the point was, the frame before's
            // colour at its own jitter; its depth taken as unchanged (a small move).
            float2 v = vecIn.Load(int3(p, 0));
            a = c + v / js.zw + float2(0.5 * extra.y, -0.5 * extra.z);
            predicted = d;
            on = all(a > 0) && all(a < 1);
#else
            if (car && extra.x > 0)
                on = where(ndc, d, R2, a, predicted);
            else
                on = where(ndc, d, R, a, predicted);
#endif
            if (!on)
                continue;
            float now = tent(nowIn, c);
            float4 pt = float4(abs(now - tent(beforeIn, c)), abs(now - tent(beforeIn, a)), around(beforeIn, a, now), 1);
            float len = length((a - c) * js.zw);
            // Depth judges points within 1 km: farther (the sky at the far plane, depth 0) nothing moves with the
            // car's travel, and a reversed depth that near 0 is below what a 2% tolerance can tell from rounding.
            float judged = metres > 0 && metres < 1000 ? 1 : 0;
            float alongOk = judged * (agrees(a, predicted) ? 1 : 0);
            float stillOk = judged * (agrees(c, d) ? 1 : 0);
            if (car) {
                o.car += pt;
                o.more.w += len;
                o.carDepth.xyw += float3(alongOk, stillOk, judged);
            } else {
                o.world += pt;
                o.more.xyz += float3(len, alongOk, stillOk);
                o.carDepth.z += judged;
            }
        }
    return o;
}
)";

// A focus view drawn smaller that DLSS didn't upscale this frame: its render stretched over its region (bilinear).
inline constexpr char kStretchShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R;
    row_major float4x4 R2;
    float4 js;               // z, w: the region's width, height
};
Texture2D<float4> src : register(t0);
SamplerState linearClamp : register(s0);
float4 ps(float4 pos : SV_Position) : SV_Target { return src.SampleLevel(linearClamp, pos.xy / js.zw, 0); }
)";

// Bright lights (DlssRun::lightGlow kLightGlowBrightLights; PR 41, fabz011): the upscaler's output with the drawn
// view's brightest texels put back where it averaged them down. js: the drawn view's width, height (xy) and the
// output's (zw); extra: the floor, the ratio, the strength. The drawn texel is the output's own at native AA, the
// nearest at super resolution; its 3x3 brightest is taken (the jitter moves a light's peak by up to half a texel). Hue
// as drawn (each channel's max), alpha the upscaler's.
inline constexpr char kHighlightShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R;
    row_major float4x4 R2;
    float4 js;
    float4 origin;
    float4 extra;
};
Texture2D<float4> dlssOut : register(t0);
Texture2D<float4> drawn : register(t1);
float luma(float3 c) { return dot(max(c, 0), float3(0.2126, 0.7152, 0.0722)); }
float4 ps(float4 pos : SV_Position) : SV_Target {
    const int2 p = int2(pos.xy);
    const float4 o = dlssOut.Load(int3(p, 0));
    const int2 q = int2(pos.xy * js.xy / js.zw);
    const int2 last = int2(js.xy) - 1;
    float peakL = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
            peakL = max(peakL, luma(drawn.Load(int3(clamp(q + int2(x, y), int2(0, 0), last), 0)).rgb));
    const float3 r = drawn.Load(int3(q, 0)).rgb;  // this texel as drawn: what comes back
    const float rL = luma(r);
    const float oL = luma(o.rgb);
    // Only a light's peak: bright in itself and well above what the upscaler left, and the texel the neighbourhood's
    // peak (or near it), not the dark side of an edge.
    float w = saturate((rL - extra.x) / max(extra.x, 1e-4));
    w *= saturate((rL - extra.y * oL) / max(extra.y * oL, 1e-4));
    w *= saturate(rL / max(peakL, 1e-6) * 2 - 1);
    w *= extra.z;
    if (!(w > 0))  // NaN-safe
        return o;
    return float4(lerp(o.rgb, max(o.rgb, r), w), o.a);
}
)";

// The focus view after DLSS where the game drew only part of it (DlssPass::focusKeep, focusBandTop): what isn't kept
// takes the eye's image as DLSS made it, through the focus view's clip remap (unjittered both), bilinear from our copy
// of the eye's region under the focus view; alpha the eye's share (blended over the focus view), kept texels discarded.
inline constexpr char kBandOutsideShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R;    // [0]: the focus view's left in the target, the band's top row, its height (0: none), the
                             // feather; [1]: the keep texture's width, height, 1 with it, 1 with the stamps; [2].x: the
                             // stamp (its bits), [2].y: 1 the eye's image tinted (the coverage shown)
    row_major float4x4 R2;
    float4 js;               // the eye's width, height; the focus view's width, height
    float4 origin;           // the copied region's top-left in the eye (pixels); its width, height
    float4 extra;            // the remap without jitter: focus clip x = a eye x + b, y = c eye y + d
};
Texture2D<float4> src : register(t0);
Texture2D<float> keepIn : register(t1);
Texture2D<uint> stampsIn : register(t2);
SamplerState linearClamp : register(s0);
float4 ps(float4 pos : SV_Position) : SV_Target {
    float2 fp = pos.xy - float2(R[0].x, 0);  // the focus view's pixel
    float keep = 1;
    if (R[0].z > 0 && (fp.y < R[0].y || fp.y >= R[0].y + R[0].z)) {
        keep = 0;  // outside the band DLAA ran over
    } else {
        if (R[1].z > 0) {
            int2 at = min(int2(fp / js.zw * R[1].xy), int2(R[1].xy) - 1);
            float m = keepIn.Load(int3(at, 0));
            keep = R[0].w > 0 ? saturate(m / R[0].w) : (m > 0 ? 1 : 0);
        }
        if (R[1].w > 0 && stampsIn.Load(int3(int2(fp), 0)) == asuint(R[2].x))
            keep = 0;
    }
    if (keep >= 1)
        discard;
    float2 f = float2(fp.x / js.z * 2 - 1, 1 - fp.y / js.w * 2);
    float2 e = float2((f.x - extra.y) / extra.x, (f.y - extra.w) / extra.z);
    float2 px = float2((e.x + 1) * 0.5 * js.x, (1 - e.y) * 0.5 * js.y);
    float3 rgb = src.SampleLevel(linearClamp, (px - origin.xy) / origin.zw, 0).rgb;
    if (R[2].y > 0)
        rgb *= float3(0.25, 0.4, 1.0);  // the coverage shown: the eye's image tinted where it stands in
    return float4(rgb, 1 - keep);
}
)";

// The scene's depth as it stands mid-pass (dlss_depth_copy_list), before transparents that write depth (a car's glass):
// its first sample per pixel into our single-sample copy (macro MS: the depth is multisample).
inline constexpr char kDepthCopyShader[] = R"(
#ifdef MS
Texture2DMS<float> depthIn : register(t0);
#else
Texture2D<float> depthIn : register(t0);
#endif
float ps(float4 pos : SV_Position) : SV_Target {
#ifdef MS
    return depthIn.Load(int2(pos.xy), 0);
#else
    return depthIn.Load(int3(pos.xy, 0));
#endif
}
)";

// The copy kept only where the transparents drawn after it are near (DlssRun::depthCopyNear): where the depth at the
// pass's end lies at or beyond the distance (its depth value at most extra.w, reversed depth), that depth is written
// over the copy; nearer, the copy stays (discard). The depth test only lets a transparent nearer, so the end's depth is
// never farther than the copy's.
inline constexpr char kDepthKeepFarShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R;
    row_major float4x4 R2;
    float4 js;
    float4 origin;
    float4 extra;  // w: the depth value at the distance
};
#ifdef MS
Texture2DMS<float> depthIn : register(t0);
#else
Texture2D<float> depthIn : register(t0);
#endif
float ps(float4 pos : SV_Position) : SV_Target {
#ifdef MS
    float d = depthIn.Load(int2(pos.xy), 0);
#else
    float d = depthIn.Load(int3(pos.xy, 0));
#endif
    if (d > extra.w)
        discard;
    return d;
}
)";

// The measurement (DlssRun::depthMeasure): every 8th texel each way, the copy's depth (before the transparents) and
// the scene's at the pass's end (after them), read back and compared on the CPU.
inline constexpr char kDepthMeasureShader[] = R"(
Texture2D<float> before : register(t0);
#ifdef MS
Texture2DMS<float> after : register(t1);
#else
Texture2D<float> after : register(t1);
#endif
float2 ps(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy) * 8 + 4;
#ifdef MS
    float a = after.Load(p, 0);
#else
    float a = after.Load(int3(p, 0));
#endif
    return float2(before.Load(int3(p, 0)), a);
}
)";

// The lights' glow's highlight knee (DlssRun::kneeLevel): each texel's brightest channel above the knee (extra.x) compressed
// (extra.z 0: before DLSS) or expanded back (1: after it), log-like with strength extra.y (1: K (1 + ln(m / K))), its
// hue kept. Below the knee nothing changes, so DLSS sees the scene at its own exposure and only the lights squeezed.
inline constexpr char kKneeShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R, R2;
    float4 js, origin, extra;
};
Texture2D<float4> src : register(t0);
float4 ps(float4 pos : SV_Position) : SV_Target {
    float4 c = src.Load(int3(pos.xy, 0));
    float m = max(c.r, max(c.g, c.b));
    float K = extra.x, s = max(extra.y, 1e-3);
    if (K > 0 && m > K) {
        float n = extra.z < 0.5 ? K * (1 + log(1 + s * (m / K - 1)) / s)
                                : K * (1 + (exp(min(s * (m / K - 1), 20)) - 1) / s);
        c.rgb *= min(n, 60000) / m;
    }
    return c;
}
)";

// The glow cycle's mask (DlssRun::glowTrailCycle, for its measure): 1 on a texel of the world (no object slot)
// that another car covered in the frame before, near where its vector says it was (extra.x texels about it), and not a
// light (its brightest channel under extra.y); the car coverage now beside it (for the next frame). extra.z: the frame
// before's coverage is there. origin.xy: the view's top-left in the slots' texture; js.zw the view's size. MS: the
// slots multisample (their first sample).
inline constexpr char kTrailMaskShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R, R2;
    float4 js, origin, extra;
};
#ifdef MS
Texture2DMS<uint> slotsIn : register(t0);
#else
Texture2D<uint> slotsIn : register(t0);
#endif
Texture2D<float2> vectorsIn : register(t1);
Texture2D<float> coverBefore : register(t2);
Texture2D<float4> colourIn : register(t3);
struct Out {
    float mask : SV_Target0;
    float cover : SV_Target1;
};
Out ps(float4 pos : SV_Position) {
    int2 p = int2(pos.xy);
    int2 sp = p + int2(origin.xy);
#ifdef MS
    uint word = slotsIn.Load(sp, 0);
#else
    uint word = slotsIn.Load(int3(sp, 0));
#endif
    word &= 0x7fff;  // (a screen's change mark aside)
    Out o;
    o.cover = word > 0 ? 1 : 0;
    o.mask = 0;
    if (word == 0 && extra.z > 0) {
        float2 v = vectorsIn.Load(int3(p, 0));
        int2 q = int2(floor(pos.xy + v));
        int r = (int)extra.x;
        int2 hi = int2(js.zw) - 1;
        float was = 0;
        [loop] for (int dy = -3; dy <= 3; ++dy)
            [loop] for (int dx = -3; dx <= 3; ++dx)
                if (abs(dx) <= r && abs(dy) <= r)
                    was = max(was, coverBefore.Load(int3(clamp(q + int2(dx, dy), int2(0, 0), hi), 0)));
        float4 c = colourIn.Load(int3(p, 0));
        if (was > 0 && max(c.r, max(c.g, c.b)) < extra.y)
            o.mask = 1;
    }
    return o;
}
)";

// The glow trail's measure (DlssRun::glowTrailCycle): the final image against the view as drawn, summed into the view's
// eight words at extra.x bytes. On the mask's texels (road another car uncovered): [0] texels, [1] where the final is no
// light (its brightest channel under extra.y) the error (|final - drawn| over |drawn| + 0.1, at most 4) x 256, [2] where
// it is a light the view didn't draw there (a lamp's smear). On other cars' texels (the coverage now, t3), no lights:
// [3] texels, [4] their error x 256 (ghosting on the cars themselves). extra.z > 0 (the eyes): the bloom, every texel's
// brightest channel above extra.z (at most 1,000 over), x 4, summed into u1's words 2 (as drawn) and 3 (the output).
inline constexpr char kTrailMeasureShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R, R2;
    float4 js, origin, extra;
};
Texture2D<float> maskIn : register(t0);
Texture2D<float4> drawnIn : register(t1);
Texture2D<float4> finalIn : register(t2);
Texture2D<float> coverIn : register(t3);
RWByteAddressBuffer sums : register(u0);
RWByteAddressBuffer meter : register(u1);
void ps(float4 pos : SV_Position) {
    int3 p = int3(pos.xy, 0);
    float3 a = drawnIn.Load(p).rgb, b = finalIn.Load(p).rgb;
    uint was;
    if (extra.z > 0) {
        float da = max(a.r, max(a.g, a.b)) - extra.z, db = max(b.r, max(b.g, b.b)) - extra.z;
        if (da > 0)
            meter.InterlockedAdd(8, (uint)(min(da, 1000) * 4), was);
        if (db > 0)
            meter.InterlockedAdd(12, (uint)(min(db, 1000) * 4), was);
    }
    bool road = maskIn.Load(p) >= 0.5, car = coverIn.Load(p) >= 0.5;
    if (!road && !car)
        return;
    bool light = max(b.r, max(b.g, b.b)) >= extra.y;
    float e = min(length(b - a) / (length(a) + 0.1), 4);
    uint base = (uint)extra.x;
    if (road) {
        sums.InterlockedAdd(base, 1, was);
        if (light)
            sums.InterlockedAdd(base + 8, 1, was);
        else
            sums.InterlockedAdd(base + 4, (uint)(e * 256), was);
    } else if (!light && max(a.r, max(a.g, a.b)) < extra.y) {
        sums.InterlockedAdd(base + 12, 1, was);
        sums.InterlockedAdd(base + 16, (uint)(e * 256), was);
    }
}
)";

// The lights' glow's meter: every extra.x-th texel of the view as drawn (each way), but those brighter than the knee
// (extra.y: the lights, so a car's headlights passing don't move it), its log2 luminance (+24, x 64, 0..48) and a count
// summed into two words: the scene's brightness for Low / High.
inline constexpr char kSceneMeterShader[] = R"(
cbuffer C : register(b0) {
    row_major float4x4 R, R2;
    float4 js, origin, extra;
};
Texture2D<float4> drawnIn : register(t0);
RWByteAddressBuffer sums : register(u0);
void ps(float4 pos : SV_Position) {
    int step = max(1, (int)extra.x);
    float3 c = drawnIn.Load(int3(int2(pos.xy) * step + step / 2, 0)).rgb;
    if (extra.y > 0 && max(c.r, max(c.g, c.b)) > extra.y)
        return;
    float l = dot(max(c, 0), float3(0.2126, 0.7152, 0.0722));
    float v = clamp(log2(max(l, 1e-7)) + 24, 0, 48);
    uint was;
    sums.InterlockedAdd(0, (uint)(v * 64), was);
    sums.InterlockedAdd(4, 1, was);
}
)";

}  // namespace simqvfr
