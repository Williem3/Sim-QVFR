// Frame generation's warp shader (layer/framegen_warp.h): kWarpShader, the HLSL of vs, push_ps, ps, luma_ps,
// copy_ps and diag_ps, compiled by framegen.cpp (D3D11) and framegen_d3d12.cpp. Its constant buffer is WarpConstants.
#pragma once

namespace simqvfr::layer {

// The warp's passes, per eye into the layer's chain:
// - push_ps, at the vectors' own size (one per view: the outer view's, and the focus view's): each texel's push in the
//   output's pixels (the vectors scaled, against them, by this slot's fraction, clamped to the limit). No dilation: a
//   nearer surface's push spread over its neighbours froze a strip of the world beside the cockpit's frame in the
//   generated frames (windscreen and door window edges pulsing at the game's rate).
// - ps, over the eye's output. Where the view's four taps hold two surfaces (an edge: the farthest over the nearest by
//   the suppression's depth ratio), each moves with its own push: the farther surface read where it came from, the
//   nearer over it by its coverage where it came from (a still cockpit keeps its edge, the world beside it moves on in
//   full; a moving car's leading edge covers the road, its trailing edge shows the road). The focus view's taps inside
//   its box (over half its share), the outer view's elsewhere. Otherwise the push read bilinear from the outer view's
//   map, and inside the focus box from the focus view's own (blended over the box's feather, as the compositor blends
//   the views); the gather (kWarpIterations steps); frame N's composed eye read where it lands, blended softly with the
//   unwarped pixel where the gather is unsettled or disoccluded (warp_blend). A pixel whose own push is under
//   kWarpStill px is frame N's at once. The colour check: where frame N's content at the pixel, or where the gather
//   came from, doesn't look as it did where its vector says it was in the real frame before (the head's turn put back;
//   its luma at half size, kept by luma_ps), frame N's own pixel is held (soft): what depth's vectors can't move, a
//   car's shadow over the road above all. Every 4th pixel each way counted: sampled, suppressed (blend over a half),
//   moved, at an edge, held by the colour check.
inline constexpr char kWarpShader[] = R"(
cbuffer W : register(b0) {
    float4 outTan;      // the output view's tangents: left, right, up, down
    float4 outerTan;    // the outer view's
    float4 size;        // output width, height; the outer push map's (the vectors' textures') width, height
    float4 src;         // the eye's top-left in frame N's image; that image's width, height
    float4 dst;         // the eye's top-left in the target; the push's limit (px); the fraction
    float4 thr;         // suppression: residual px, motion px, depth ratio; on
    float4 misc;        // push_ps: the vectors' scale x, y (to output pixels); ps: debug mode in z; w depth term 0
    float4 misc2;       // depth term 1; the still threshold (px); push_ps: 1 depth reversed (1 near), else 0 near
    float4 dsz;         // the generated eye's size in the target
    float4 focusTan;    // the focus view's tangents in its own frame
    float4 rot0, rot1, rot2;  // the eye's frame -> the focus view's (rows)
    float4 focus;       // x: on; y: the feather (share of the box); z, w: the focus push map's width, height
    float4 jit;         // the jitter the outer view (xy) and the focus view (zw) were drawn at, their texels (DLSS)
    float4 hist;        // the colour check: x on; y, z the last real frame's luma's size; w the mismatch's start
    float4 hrot0, hrot1, hrot2;  // frame N's eye -> the last real frame's (rows): the head's turn between them
    float4 ui;          // the game's UI mask: x on; y: this slot a late-frame cover (debug 2 tints it)
    float4 uiOuter;     // the outer view's region in it (u0, v0, du, dv)
    float4 uiFocus;     // the focus view's
    float4 hrel0, hrel1, hrel2;  // the generated slot's eye -> frame N's (rows): the head's turn to the slot
    float4 head;        // xyz: the slot's eye position in frame N's eye frame (m); w: on
    float4 snap;        // copy_ps: the part of the eye copied (u0, v0, du, dv of its uv)
    // push_ps, a game whose vectors carry the head's own motion (WarpHead, warp_head_vector): the view's frame -> the
    // frame before's (rows xyz; w: its position in the frame before's frame), the view's tangents and the frame before's,
    // render pixels per vector texel (xy) and the render's size (zw), x: on, yz: the view's jitter (texels).
    float4 hm0, hm1, hm2;
    float4 hmTan, hmPrev, hmSize, hmMisc;
    float4 react;       // the reactive mask (warp_reactive_weight): x the outer view's on, y the focus view's, z threshold,
                        // w its bits (reactiveBits: -1 the threshold, 0 off, 1-255 flags held fully)
    float4 react2;      // x: framegen_debug_reactive (the flags tinted; the glass mask cyan)
    float4 glass;       // the glass mask (warp_glass_value): x the outer view's inputs, y the focus view's, z the threshold,
                        // w the mode run (warp_glass_mode_run: 0 warped, 1 held)
    float4 hmVar;       // push_ps: head_vector's factor on x, y (framegen_head_removal); z: 1 subtracted, 0 not (off)
    float4 diag;        // diag_ps: x the image (0 the game's vectors, 1 head_vector, 2 the push), y the view (0 outer,
                        // 1 focus: only where its share is over a half)
    float4 cnt;         // x: the counted pixels' mask on x | y (0: 3, every 4th each way; trimCounts 15: every 16th);
                        // y: framegen_disocclusion_bg (1: keep background read(p) on disocclusion; 0: blend to read(q))
};
Texture2D<float4> colorIn : register(t0);
Texture2D<float2> pushIn : register(t1);    // ps: the outer push map; push_ps: the view's vectors
Texture2D<float> depthIn : register(t2);    // the outer view's depth (push_ps: the view's)
Texture2D<float2> focusPushIn : register(t3);
Texture2D<float> focusDepthIn : register(t4);
Texture2D<float> histIn : register(t5);     // the real frame before N: its composed eye's luma at half size
Texture2D<float> uiIn : register(t6);       // the game's UI mask: 1 - its coverage, laid out as the views' atlas
Texture2D<float> reactiveIn : register(t7);       // the outer view's reactive mask, over its vectors' texels
Texture2D<float> focusReactiveIn : register(t8);  // the focus view's (none: the outer view's in the box too)
Texture2D<float4> glassOpaqueIn : register(t9);      // the outer view's scene before its translucent layers
Texture2D<float4> glassComposedIn : register(t10);   // and after them (over its vectors' texels)
Texture2D<float4> focusGlassOpaqueIn : register(t11);  // the focus view's (none: the outer view's in the box)
Texture2D<float4> focusGlassComposedIn : register(t12);
Texture2D<float2> vecOuterIn : register(t13);  // diag_ps: the outer view's vectors as the game made them
Texture2D<float2> vecFocusIn : register(t14);  // and the focus view's
SamplerState linearClamp : register(s0);
RWByteAddressBuffer counts : register(u1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float distance_of(float d) {
    float den = misc2.z > 0 ? d - misc.w : misc.w - d;
    return abs(den) > 1e-12 ? abs(misc2.x / den) : 1e30;
}
// The head's own motion at vector texel `texel` (its centre), in render pixels towards the frame before: where a still
// world point drawn there stood in the frame before's view (warp_head_vector).
float2 head_vector_in(Texture2D<float> dm, float2 texel) {
    float2 x = (texel - hmMisc.yz) * hmSize.xy;
    float3 d = float3(hmTan.x + x.x / hmSize.z * (hmTan.y - hmTan.x), hmTan.z - x.y / hmSize.w * (hmTan.z - hmTan.w), -1);
    float3 r = float3(dot(hm0.xyz, d), dot(hm1.xyz, d), dot(hm2.xyz, d));
    float z = distance_of(dm.Load(int3(int2(texel), 0)));
    if (z < 1e29)
        r += float3(hm0.w, hm1.w, hm2.w) / z;
    if (r.z > -1e-6)
        return float2(0, 0);
    float2 t = r.xy / -r.z;
    float2 p = float2((t.x - hmPrev.x) / (hmPrev.y - hmPrev.x) * hmSize.z, (hmPrev.z - t.y) / (hmPrev.z - hmPrev.w) * hmSize.w);
    return p - x;
}
float2 head_vector(float2 texel) { return head_vector_in(depthIn, texel); }
float2 push_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 v = pushIn.Load(int3(int2(pos.xy), 0));
    if (hmMisc.x > 0 && hmVar.z > 0)  // the head's own motion taken out: the world's alone pushed (its convention: hmVar)
        v -= head_vector(pos.xy) * hmVar.xy;
    float2 f = -dst.w * v * misc.xy;
    float len = length(f);
    return dst.z > 0 && len > dst.z ? f * (dst.z / len) : f;
}
float2 tangents(float2 q) {
    return float2(outTan.x + q.x / size.x * (outTan.y - outTan.x), outTan.z - q.y / size.y * (outTan.z - outTan.w));
}
float2 outer_uv(float2 t) {
    return float2((t.x - outerTan.x) / (outerTan.y - outerTan.x), (outerTan.z - t.y) / (outerTan.z - outerTan.w));
}
bool inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }
// The focus view's share at tangents t (0 outside its box, ramped over the feather inside its edge) and its uv there.
float focus_weight(float2 t, out float2 fuv) {
    fuv = float2(0, 0);
    if (focus.x <= 0)
        return 0;
    float3 d = float3(t, -1);
    float3 r = float3(dot(rot0.xyz, d), dot(rot1.xyz, d), dot(rot2.xyz, d));
    float z = r.z < -1e-6 ? -r.z : 1e-6;
    float2 ft = r.xy / z;
    fuv = float2((ft.x - focusTan.x) / (focusTan.y - focusTan.x), (focusTan.z - ft.y) / (focusTan.z - focusTan.w));
    float edge = min(min(fuv.x, 1 - fuv.x), min(fuv.y, 1 - fuv.y));
    if (edge <= 0)
        return 0;
    return focus.y > 1e-4 ? saturate(edge / focus.y) : 1;
}
)"
R"(// A push map read at texel position tp: bilinear within a surface; across a depth edge (its four texels 15% apart) the
// nearest texel's alone, so no pixel takes a push between a car's and the road's (the gather then found a sliver of the
// car's edge pushed out past it: the framegen11 run, the cars' quarter panels).
float2 push_at(Texture2D<float2> pm, Texture2D<float> dm, float2 tp, float2 tsize) {
    float2 uv = tp / tsize;
    float4 g = dm.GatherRed(linearClamp, uv);
    float4 dist = float4(distance_of(g.x), distance_of(g.y), distance_of(g.z), distance_of(g.w));
    float lo = min(min(dist.x, dist.y), min(dist.z, dist.w)), hi = max(max(dist.x, dist.y), max(dist.z, dist.w));
    if (lo < 1e29 && hi > lo * 1.15)
        return pm.Load(int3(clamp(int2(floor(tp)), int2(0, 0), int2(tsize) - 1), 0));
    return pm.SampleLevel(linearClamp, uv, 0);
}
float2 push(float2 q) {
    float2 t = tangents(q);
    float2 uv = outer_uv(t);
    float2 f = inside(uv) ? push_at(pushIn, depthIn, uv * size.zw + jit.xy, size.zw) : float2(0, 0);
    float2 fuv;
    float w = focus_weight(t, fuv);
    if (w > 0)  // the focus view's own push (its vectors at its own, finer resolution)
        f = lerp(f, push_at(focusPushIn, focusDepthIn, fuv * focus.zw + jit.zw, focus.zw), w);
    return f;
}
float distance_at(float2 q) {
    float2 t = tangents(q);
    if (focus.x > 0) {
        float2 fuv;
        if (focus_weight(t, fuv) >= 0.5) {
            int2 ftexel = clamp(int2(fuv * focus.zw + jit.zw), int2(0, 0), int2(focus.zw) - 1);
            return distance_of(focusDepthIn.Load(int3(ftexel, 0)));
        }
    }
    float2 uv = outer_uv(t);
    if (!inside(uv))
        return 1e30;
    int2 texel = clamp(int2(uv * size.zw + jit.xy), int2(0, 0), int2(size.zw) - 1);
    return distance_of(depthIn.Load(int3(texel, 0)));
}
// A counted pixel (the statistics' sample): x | y under the mask (cnt.x; 0 the default 3).
bool counted(float2 qd) {
    int2 iq = int2(qd);
    int m = cnt.x > 0 ? int(cnt.x) : 3;
    return ((iq.x | iq.y) & m) == 0;
}
void count(float2 qd, bool suppressed, bool moved, bool edge) {
    if (counted(qd)) {
        counts.InterlockedAdd(0, 1);
        if (suppressed)
            counts.InterlockedAdd(4, 1);
        if (moved)
            counts.InterlockedAdd(8, 1);
        if (edge)
            counts.InterlockedAdd(12, 1);
    }
}
float4 read(float2 at) {
    at = clamp(at, float2(0.5, 0.5), size.xy - 0.5);
    return colorIn.SampleLevel(linearClamp, (src.xy + at) / src.zw, 0);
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
// Output point q in view `view` (0 the outer, 1 the focus view): its texel position (the jitter added). False: outside.
bool view_texel(int view, float2 q, out float2 tp) {
    float2 t = tangents(q);
    if (view == 0) {
        float2 uv = outer_uv(t);
        tp = uv * size.zw + jit.xy;
        return inside(uv);
    }
    float2 fuv;
    focus_weight(t, fuv);
    tp = fuv * focus.zw + jit.zw;
    return inside(fuv);
}
Taps view_taps(int view, float2 tp) {
    if (view == 0)
        return taps_of(pushIn, depthIn, tp, size.zw);
    return taps_of(focusPushIn, focusDepthIn, tp, focus.zw);
}
// The nearer surface's share of frame N's pixel at x (output pixels; tp its texel position in the outer view, s the taps
// there), by its colour: between the nearer taps' colour and the farther taps' (each read at its texel's middle). A
// periphery texel is about 5x5 output pixels: the taps' bilinear share (prior) put a thin post half at its new place and
// half at its old one (the magenta doubling on fences and trees of the 2026-12-01 runs). The prior where the two surfaces
// look alike.
float colour_cover(float2 x, float2 tp, Taps s, float split, float prior) {
    float2 fl = floor(tp - 0.5);
    float3 cn = float3(0, 0, 0), cf = float3(0, 0, 0);
    float wn = 0, wf = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        float2 uv = (fl + float2(k & 1, k >> 1) + 0.5 - jit.xy) / size.zw;
        float2 t = float2(outerTan.x + uv.x * (outerTan.y - outerTan.x), outerTan.z - uv.y * (outerTan.z - outerTan.w));
        float2 px = float2((t.x - outTan.x) / (outTan.y - outTan.x) * size.x, (outTan.z - t.y) / (outTan.z - outTan.w) * size.y);
        float3 c = read(px).rgb;
        if (s.d[k] < split) {
            cn += c;
            wn += 1;
        } else {
            cf += c;
            wf += 1;
        }
    }
    if (wn < 0.5 || wf < 0.5)
        return prior;
    cn /= wn;
    cf /= wf;
    float3 e = cn - cf;
    float ee = dot(e, e);
    if (ee < 1e-8)
        return prior;
    float t = saturate(dot(read(x).rgb - cf, e) / ee);
    return lerp(prior, t, saturate(sqrt(ee) / 0.1));
}
// An edge at q in the view's taps: a nearer and a farther surface, each moved with its own push, the nearer over the
// farther by its coverage where its push brings it from. False: one surface (the gather's).
bool layered(int view, float2 q, out float4 c, out float2 fNear, out float2 fFar) {
    c = float4(0, 0, 0, 0);
    fNear = float2(0, 0);
    fFar = float2(0, 0);
    float2 tp;
    if (thr.z <= 1 || !view_texel(view, q, tp))
        return false;
    Taps t = view_taps(view, tp);
    float dmin = 1e30, dmax = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        dmin = min(dmin, t.d[k]);
        dmax = max(dmax, t.d[k]);
    }
    if (dmin >= 1e29 || dmax < dmin * thr.z)
        return false;
    float split = sqrt(dmin * min(dmax, dmin * 1e4));
    float wn = 0, wf = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        if (t.d[k] < split) {
            fNear += t.f[k] * t.w[k];
            wn += t.w[k];
        } else {
            fFar += t.f[k] * t.w[k];
            wf += t.w[k];
        }
    }
    if (wn < 1e-4 || wf < 1e-4)
        return false;
    fNear /= wn;
    fFar /= wf;
    float cover = 0;
    float2 sp;
    if (view_texel(view, q - fNear, sp)) {
        Taps s = view_taps(view, sp);
        [unroll] for (int k = 0; k < 4; ++k)
            cover += s.d[k] < split ? s.w[k] : 0;
        if (view == 0 && cover > 0.02 && cover < 0.98)  // the periphery: by colour (the focus view's texels are fine)
            cover = colour_cover(q - fNear, sp, s, split, cover);
    }
    c = lerp(read(q - fFar), read(q - fNear), cover);
    return true;
}
)"
R"(float luma(float4 c) { return dot(c.rgb, float3(0.2126, 0.7152, 0.0722)); }
// luma_ps, at half the eye's size: frame N's composed eye's luma (each texel its 2x2 pixels), kept as the next real
// frame's frame before.
float luma_ps(float4 pos : SV_Position) : SV_Target0 {
    return luma(read(floor(pos.xy) * 2 + 1));
}
// The colour check: does frame N's content at x (its push f) look as it did where its vector says it was in the frame
// before (the head's turn put back)? 0 it does, 1 it doesn't (a shadow that keeps pace with its car over a road whose
// vectors move on, a reflection, a light changed: what depth's vectors can't move).
float mismatch(float2 x, float2 f) {
    float lf = length(f);
    if (hist.x <= 0 || lf < 0.5)
        return 0;
    float2 x0 = x - f / max(dst.w, 0.2);  // where it stood in frame N's eye the frame before
    float3 d = float3(tangents(x0), -1);
    float3 r = float3(dot(hrot0.xyz, d), dot(hrot1.xyz, d), dot(hrot2.xyz, d));
    if (r.z > -1e-6)
        return 0;
    float2 t = r.xy / -r.z;
    float2 uv = float2((t.x - outTan.x) / (outTan.y - outTan.x), (outTan.z - t.y) / (outTan.z - outTan.w));
    if (!inside(uv))
        return 0;
    // The frame before's luma about where it stood: its range over a texel each way (a cross). Detail that shimmers or
    // moved by under a texel (the 20% periphery's thin fences, posts and leaves) falls inside it and passes; a shadow
    // that kept pace with its car or a light changed falls outside it. (One sample against it held the periphery's
    // close and medium objects in frame N's place: cyan trails behind them, the doubling of the 2026-12-01 runs.)
    float2 ht = 1.0 / hist.yz;
    float b0 = histIn.SampleLevel(linearClamp, uv, 0);
    float b1 = histIn.SampleLevel(linearClamp, uv + float2(ht.x, 0), 0);
    float b2 = histIn.SampleLevel(linearClamp, uv - float2(ht.x, 0), 0);
    float b3 = histIn.SampleLevel(linearClamp, uv + float2(0, ht.y), 0);
    float b4 = histIn.SampleLevel(linearClamp, uv - float2(0, ht.y), 0);
    float lo = min(b0, min(min(b1, b2), min(b3, b4))), hi = max(b0, max(max(b1, b2), max(b3, b4)));
    float now = 0.25 * (luma(read(x + float2(-0.5, -0.5))) + luma(read(x + float2(0.5, -0.5))) +
                        luma(read(x + float2(-0.5, 0.5))) + luma(read(x + float2(0.5, 0.5))));
    float outside = max(0, max(lo - now, now - hi));
    float m = outside / (max(now, hi) + 0.02);
    // Faded in with the push (0.5-1.5 px), so no edge where the check starts.
    return smoothstep(hist.w, hist.w * 2, m) * smoothstep(0.5, 1.5, lf);
}
)"
R"(// The output's pixel of tangents t.
float2 pixel_of(float2 t) {
    return float2((t.x - outTan.x) / (outTan.y - outTan.x) * size.x, (outTan.z - t.y) / (outTan.z - outTan.w) * size.y);
}
// The head's motion to the slot: the generated eye's pixel q (its pose, the slot's predicted one) as frame N's eye saw
// that point: turned into frame N's eye frame, then moved by the eye's move at its depth (frame N's, where the turn puts
// it). The rest of the warp works in frame N's pixels from there.
float2 headed(float2 q) {
    if (head.w <= 0)
        return q;
    float3 d = float3(tangents(q), -1);
    float3 r = float3(dot(hrel0.xyz, d), dot(hrel1.xyz, d), dot(hrel2.xyz, d));
    if (r.z > -1e-6)
        return q;
    float2 t = r.xy / -r.z;
    float z = distance_at(pixel_of(t));
    if (z < 1e29) {
        float3 x = float3(t, -1) * z + head.xyz;
        if (x.z < -1e-6)
            t = x.xy / -x.z;
    }
    return pixel_of(t);
}
// The game's UI at output point x (0 none, 1 all of it), from its mask: the outer view's, the focus view's in its box.
float ui_at(float2 x) {
    if (ui.x <= 0)
        return 0;
    float2 t = tangents(x);
    float2 uv = outer_uv(t);
    float u = inside(uv) ? 1 - uiIn.SampleLevel(linearClamp, uiOuter.xy + uv * uiOuter.zw, 0) : 0;
    float2 fuv;
    float fw = focus_weight(t, fuv);
    if (fw > 0)
        u = lerp(u, 1 - uiIn.SampleLevel(linearClamp, uiFocus.xy + fuv * uiFocus.zw, 0), fw);
    return smoothstep(0.02, 0.25, u);
}
float4 ui_shown(float4 c, float u) {
    if (misc.z == 1)
        c.rgb = lerp(c.rgb, float3(1, 1, 0), 0.4 * u);
    else if (misc.z == 2)
        c.rgb = lerp(c.rgb, float3(1, 1, 0), 0.8 * u);
    return c;
}
// A reactive mask's byte at texel t (its unorm value as the game wrote it: ACE's post_process_flags are bit flags).
uint mask_byte(Texture2D<float> m, int2 t, float2 tsize) {
    t = clamp(t, int2(0, 0), int2(tsize) - 1);
    return uint(round(saturate(m.Load(int3(t, 0))) * 255));
}
float bit_hold(uint v, uint bits) { return (v & bits) != 0 ? 1.0 : 0.0; }
// The flags' hold at texel position tp (texel units, its jitter added; warp_reactive_bits_hold): each of the four
// nearest texels held fully where its byte has one of the bits, weighted bilinearly: a one-texel feather at a held
// region's edge (in the focus box the eye's mask, ~7.5 focus pixels a texel, ramps smoothly instead of in squares).
float bits_hold(Texture2D<float> m, float2 tp, float2 tsize, uint bits) {
    float2 b = tp - 0.5;
    float2 f = b - floor(b);
    int2 i = int2(floor(b));
    float h00 = bit_hold(mask_byte(m, i, tsize), bits), h10 = bit_hold(mask_byte(m, i + int2(1, 0), tsize), bits);
    float h01 = bit_hold(mask_byte(m, i + int2(0, 1), tsize), bits), h11 = bit_hold(mask_byte(m, i + int2(1, 1), tsize), bits);
    return lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y);
}
// The reactive mask's hold at output point x: off (react.w 0); its flags (react.w 1-255: bits_hold); or its value over
// the threshold (react.w -1: warp_reactive_weight). The outer view's mask where its vectors are read (the jitter added),
// the focus view's in its box when it has one (else the outer view's there too, through the same geometry).
float flags_at(float2 x) {
    if (react.x <= 0 || react.w == 0)
        return 0;
    float2 t = tangents(x);
    float2 uv = outer_uv(t);
    if (react.w > 0) {
        uint bits = uint(react.w);
        float h = inside(uv) ? bits_hold(reactiveIn, uv * size.zw + jit.xy, size.zw, bits) : 0;
        if (react.y > 0) {
            float2 fuv;
            float fw = focus_weight(t, fuv);
            if (fw > 0)
                h = lerp(h, bits_hold(focusReactiveIn, fuv * focus.zw + jit.zw, focus.zw, bits), fw);
        }
        return h;
    }
    float r = inside(uv) ? reactiveIn.SampleLevel(linearClamp, (uv * size.zw + jit.xy) / size.zw, 0) : 0;
    if (react.y > 0) {
        float2 fuv;
        float fw = focus_weight(t, fuv);
        if (fw > 0)
            r = lerp(r, focusReactiveIn.SampleLevel(linearClamp, (fuv * focus.zw + jit.zw) / focus.zw, 0), fw);
    }
    return r > react.z ? saturate(r) : 0;
}
// The glass mask's value at texel t of a view's pair (warp_glass_value).
float glass_texel(Texture2D<float4> o, Texture2D<float4> c, int2 t, float2 tsize) {
    t = clamp(t, int2(0, 0), int2(tsize) - 1);
    float3 a = max(o.Load(int3(t, 0)).rgb, 0), b = max(c.Load(int3(t, 0)).rgb, 0);
    float3 d = abs(b - a);
    return saturate(max(d.r, max(d.g, d.b)) / (max(max(a.r, max(a.g, a.b)), max(b.r, max(b.g, b.b))) + 1e-3));
}
// Its hold (warp_glass_hold: the four nearest texels over the threshold, bilinearly) at texel position tp, or its value
// (bilinear) with `value`.
float glass_sample(Texture2D<float4> o, Texture2D<float4> c, float2 tp, float2 tsize, bool value) {
    float2 b = tp - 0.5;
    float2 f = b - floor(b);
    int2 i = int2(floor(b));
    float v00 = glass_texel(o, c, i, tsize), v10 = glass_texel(o, c, i + int2(1, 0), tsize);
    float v01 = glass_texel(o, c, i + int2(0, 1), tsize), v11 = glass_texel(o, c, i + int2(1, 1), tsize);
    if (!value) {
        v00 = v00 > glass.z ? 1 : 0;
        v10 = v10 > glass.z ? 1 : 0;
        v01 = v01 > glass.z ? 1 : 0;
        v11 = v11 > glass.z ? 1 : 0;
    }
    return lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);
}
// The glass mask at output point x: its hold (value false) or its value; the outer view's inputs where its vectors are
// read (the jitter added), the focus view's in its box when it has them (else the outer view's there too).
float glass_mask(float2 x, bool value) {
    if (glass.x <= 0 && glass.y <= 0)
        return 0;
    float2 t = tangents(x);
    float2 uv = outer_uv(t);
    float g = glass.x > 0 && inside(uv) ? glass_sample(glassOpaqueIn, glassComposedIn, uv * size.zw + jit.xy, size.zw, value) : 0;
    if (glass.y > 0) {
        float2 fuv;
        float fw = focus_weight(t, fuv);
        if (fw > 0)
            g = lerp(g, glass_sample(focusGlassOpaqueIn, focusGlassComposedIn, fuv * focus.zw + jit.zw, focus.zw, value), fw);
    }
    return g;
}
// The glass hold (framegen_glass_mode 1; 0: never held, warped as the rest).
float glass_at(float2 x) { return glass.w > 0 ? glass_mask(x, false) : 0; }
// What the warp holds at frame N's own pixel: the game's reactive flags and the glass, whichever holds more.
float reactive_at(float2 x) { return max(flags_at(x), glass_at(x)); }
// The mask's byte at output point x, its nearest texel (the focus view's own in its box when it has one): the
// histogram's and the debug tint's.
uint mask_byte_at(float2 x) {
    if (react.x <= 0)
        return 0;
    float2 t = tangents(x);
    if (react.y > 0) {
        float2 fuv;
        if (focus_weight(t, fuv) >= 0.5)
            return mask_byte(focusReactiveIn, int2(floor(fuv * focus.zw + jit.zw)), focus.zw);
    }
    float2 uv = outer_uv(t);
    return inside(uv) ? mask_byte(reactiveIn, int2(floor(uv * size.zw + jit.xy)), size.zw) : 0;
}
// framegen_debug_reactive: a colour per flag (kWarpReactiveBitNames; several: their mean), half over the image.
float4 reactive_tint(float4 c, uint v) {
    if (v == 0)
        return c;
    const float3 bitColour[8] = {float3(1, 0, 0), float3(0, 1, 0), float3(0, 0, 1), float3(1, 1, 0),
                                 float3(0, 1, 1), float3(1, 0, 1), float3(1, 1, 1), float3(1, 0.5, 0)};
    float3 sum = 0;
    float n = 0;
    [unroll] for (uint b = 0; b < 8; ++b) {
        if ((v >> b) & 1) {
            sum += bitColour[b];
            n += 1;
        }
    }
    c.rgb = lerp(c.rgb, sum / n, 0.5);
    return c;
}
// A counted pixel held as reactive (48), and of those in the focus box (52); debug 1 and 2 tint it yellow.
float4 reactive_shown(float4 c, float2 qd, float2 q, float r) {
    if (r <= 0)
        return c;
    if (counted(qd)) {
        counts.InterlockedAdd(48, 1);
        float2 fuv;
        if (focus_weight(tangents(q), fuv) >= 0.5)
            counts.InterlockedAdd(52, 1);
    }
    if (misc.z == 1)
        c.rgb = lerp(c.rgb, float3(1, 0.9, 0), 0.5 * r);
    else if (misc.z == 2)
        c.rgb = lerp(c.rgb, float3(1, 0.9, 0), 0.8 * r);
    return c;
}
)"
R"(// The path map (debug 3, the glitch capture's path image): which way each pixel was made. Grey: still (frame N's own
// pixel); green: gathered along its push (dark: pushed under 0.1 px); magenta: a depth edge's two layers; red: the gather
// unsettled or two surfaces apart (blended with frame N's pixel); cyan: the colour check (frame N's pixel held); blue: the
// glass mask held; yellow: the reactive flags held; white: the game's UI. Mixed by their weights.
float4 path_holds(float3 c, float2 a, float2 b) {
    c = lerp(c, float3(0.15, 0.3, 1), max(glass_at(a), glass_at(b)));
    c = lerp(c, float3(1, 0.9, 0), max(flags_at(a), flags_at(b)));
    return float4(c, 1);
}
// Search for a moving foreground object in N whose extrapolated N+0.5 position advances over background pixel q.
// Single flat loop (8 directions x 2 radii = 16 taps, only when a nearer surface exists within ~24 px of q).
bool extrap_find_car(float2 q, float dq0, out float2 pOut) {
    pOut = q;
    if (thr.z <= 1 || dq0 <= 2.0)
        return false;
    float dNear = dq0;
    dNear = min(dNear, min(distance_at(q + float2(24, 0)), distance_at(q - float2(24, 0))));
    dNear = min(dNear, min(distance_at(q + float2(0, 24)), distance_at(q - float2(0, 24))));
    dNear = min(dNear, min(distance_at(q + float2(18, 18)), distance_at(q - float2(18, 18))));
    dNear = min(dNear, min(distance_at(q + float2(18, -18)), distance_at(q - float2(18, -18))));
    if (!(dq0 > dNear * thr.z))
        return false;
    const float2 offsets[16] = {
        float2(12, 0), float2(-12, 0), float2(0, 12), float2(0, -12),
        float2(9, 9), float2(-9, 9), float2(9, -9), float2(-9, -9),
        float2(32, 0), float2(-32, 0), float2(0, 32), float2(0, -32),
        float2(24, 24), float2(-24, 24), float2(24, -24), float2(-24, -24)
    };
    [loop] for (int i = 0; i < 16; ++i) {
        float2 fs = push(q + offsets[i]);
        if (length(fs) > 1.0) {
            float2 pc = q - fs;
            float2 fc = push(pc);
            pc = q - fc;
            fc = push(pc);
            if (length(pc + fc - q) < max(thr.x * 2.0, 1.5)) {
                float dc = min(distance_at(pc), 65000.0);
                if (dc * thr.z < dq0) {
                    pOut = pc;
                    return true;
                }
            }
        }
    }
    return false;
}
float4 shade(float4 pos) {
    float2 qd = pos.xy - dst.xy;              // the target's pixel (its centre)
    float2 q = headed(qd * size.xy / dsz.xy);  // the same place in the output's pixels, in frame N's eye
    // The game's UI (its own mask): the real frame's pixel, never moved with the world behind it.
    float uq = ui_at(q);
    if (uq > 0 && (counted(qd)) && uq >= 0.5)
        counts.InterlockedAdd(20, 1);
    if (uq >= 0.999) {
        count(qd, false, false, false);
        if (misc.z == 3)
            return float4(1, 1, 1, 1);
        return ui_shown(read(q), uq);
    }
    // The reactive mask here (particles, smoke, spray drawn here in frame N: kept here, not dragged with the surface).
    float rq = reactive_at(q);
    {
        float2 fuv;
        int view = focus_weight(tangents(q), fuv) >= 0.5 ? 1 : 0;
        float4 lc;
        float2 fn, ff;
        if (layered(view, q, lc, fn, ff)) {
            if (misc.z == 3)
                return float4(lerp(path_holds(float3(1, 0, 1), q, q).rgb, float3(1, 1, 1), uq), 1);
            if (misc.z == 1)
                lc.rgb = lerp(lc.rgb, float3(1, 0, 1), 0.3);
            else if (misc.z == 2)  // an edge: magenta, brighter where the two surfaces move apart more
                lc.rgb = float3(0.6 + 0.4 * saturate(length(fn - ff) / 8), 0.1, 0.6 + 0.4 * saturate(length(fn - ff) / 8));
            count(qd, false, length(fn) > 0.1 || length(ff) > 0.1, true);
            if (view == 1 && counted(qd))  // of the edges, in the focus box (its own vectors)
                counts.InterlockedAdd(40, 1);
            if (uq > 0)
                lc = ui_shown(lerp(lc, read(q), uq), uq);
            if (rq > 0)
                lc = reactive_shown(lerp(lc, read(q), rq), qd, q, rq);
            return lc;
        }
    }
    float2 fq = push(q);
    bool wasStill = length(fq) < misc2.y;
    float2 p = q - fq;
    if (!wasStill) {
        [unroll] for (int i = 1; i < 5; ++i)
            p = q - push(p);
    }
    bool seededCar = false;
    {
        float dq0 = min(distance_at(q), 65000.0);
        float dp0 = wasStill ? dq0 : min(distance_at(p), 65000.0);
        if (wasStill || dp0 * thr.z >= dq0 || length(p + push(p) - q) > thr.x) {
            float2 pc;
            if (extrap_find_car(q, dq0, pc)) {
                p = pc;
                seededCar = true;
            }
        }
    }
    if (wasStill && !seededCar) {
        if (misc.z == 3)
            return float4(lerp(path_holds(float3(0.3, 0.3, 0.3), q, q).rgb, float3(1, 1, 1), uq), 1);
        float4 still = read(q);
        if (misc.z == 2) {
            float2 fuv;
            still.rgb = float3(0.5, 0.5, 0.3 * focus_weight(tangents(q), fuv));
        }
        count(qd, false, false, false);
        still = reactive_shown(still, qd, q, rq);
        return uq > 0 ? ui_shown(still, uq) : still;
    }
    float2 fp = push(p);
    float residual = length(p + fp - q);
    bool moved = length(fp) > 0.1;
    float blend = 0;
    if (thr.w > 0 && !seededCar) {
        float unsettled = smoothstep(thr.x * 0.5, thr.x * 1.5, residual);
        float apartPx = length(fp - fq);
        float apart = smoothstep(thr.y * 0.5, thr.y * 1.5, apartPx);
        float farther = 0, nearer = 0;
        if (apart > 0 || unsettled > 0) {
            float dq = max(distance_at(q), 1e-6), dp = max(distance_at(p), 1e-6);
            farther = smoothstep(1 + (thr.z - 1) * 0.5, 1 + (thr.z - 1) * 1.5, dp / dq);
            nearer = smoothstep(1 + (thr.z - 1) * 0.5, 1 + (thr.z - 1) * 1.5, dq / dp);
        }
        float disocc = max(apart, unsettled) * farther;
        float occ = apart * nearer;
        blend = cnt.y > 0 ? unsettled * (1 - disocc) : max(unsettled, max(disocc, occ));
    }
    // What doesn't move along its vector (the colour check), here or where the gather came from: frame N's own pixel.
    float held = max(mismatch(q, fq), mismatch(p, fp));
    // The game's UI here, or where the gather came from (its pixels not pulled over the world): the real pixel.
    float uiHere = max(uq, ui_at(p));
    blend = max(blend, max(held, uiHere));
    // The reactive mask here or where the gather came from (warp_reactive_hold): frame N's own pixel by its value, so a
    // particle stays where frame N drew it and none is pulled over its neighbours. Counted on its own, not as suppressed.
    float reactiveHere = max(rq, reactive_at(p));
    float hold = max(blend, reactiveHere);
    if (misc.z == 3) {
        float motion = 0;  // the unsettled / apart part of the blend alone
        if (thr.w > 0) {
            float unsettled = smoothstep(thr.x * 0.5, thr.x * 1.5, residual);
            float apart = smoothstep(thr.y * 0.5, thr.y * 1.5, length(fp - fq));
            float farther = 0, nearer = 0;
            if (apart > 0) {
                float dq = max(distance_at(q), 1e-6), dp = max(distance_at(p), 1e-6);
                farther = smoothstep(1 + (thr.z - 1) * 0.5, 1 + (thr.z - 1) * 1.5, dp / dq);
                nearer = smoothstep(1 + (thr.z - 1) * 0.5, 1 + (thr.z - 1) * 1.5, dq / dp);
            }
            float disocc = max(apart, unsettled) * farther;
            float occ = apart * nearer;
            motion = cnt.y > 0 ? unsettled * (1 - disocc) : max(unsettled, max(disocc, occ));
        }
        float3 pc = moved ? float3(0, 0.8, 0) : float3(0, 0.35, 0);
        pc = lerp(pc, float3(1, 0, 0), motion);
        pc = lerp(pc, float3(0, 1, 1), held);
        pc = path_holds(pc, q, p).rgb;
        return float4(lerp(pc, float3(1, 1, 1), uiHere), 1);
    }
    float4 c = hold < 1 ? read(p) : read(q);
    if (hold > 0 && hold < 1)
        c = lerp(c, read(q), hold);
    bool suppressed = blend >= 0.5;
    if (held >= 0.5 && counted(qd))  // (a pixel not counted adds nothing: no atomic for it)
        counts.InterlockedAdd(16, 1);
    if (misc.z == 1 && reactiveHere >= 0.5) {
        // (yellow below: reactive_shown)
    } else if (misc.z == 1) {
        if (held >= 0.5)
            c.rgb = lerp(c.rgb, float3(0, 1, 1), 0.4);
        else if (suppressed)
            c.rgb = lerp(c.rgb, float3(1, 0, 0), 0.4);
        else if (moved)
            c.rgb = lerp(c.rgb, float3(0, 1, 0), 0.25);
    } else if (misc.z == 2) {  // the push (red across, green up/down); blue: held (blend), faint where the focus view's own
        float2 fuv;
        float fw = focus_weight(tangents(q), fuv);
        c.rgb = float3(0.5 + fq.x / 16, 0.5 + fq.y / 16, max(blend, 0.3 * fw));
        if (held > 0)  // the colour check held frame N's pixel: cyan
            c.rgb = lerp(c.rgb, float3(0, 1, 1), held);
    }
    count(qd, suppressed, moved, false);
    c = reactive_shown(c, qd, q, reactiveHere);
    return uiHere > 0 ? ui_shown(c, uiHere) : c;
}
// A late-frame cover (ui.y): violet over everything in debug 2.
float4 ps(float4 pos : SV_Position) : SV_Target0 {
    float4 c = shade(pos);
    // How much the slot changed frame N's image: counted pixels whose luma moved more than 0.2 from frame N's at the
    // same place, in the periphery (24) and in the focus box (28).
    float2 qd = pos.xy - dst.xy;
    if (counted(qd)) {
        float2 q0 = qd * size.xy / dsz.xy;
        // The image's sums (a checksum of the counted pixels): what went out (32) and frame N where it stood (36).
        float n = luma(read(q0));
        counts.InterlockedAdd(32, uint(saturate(luma(c)) * 255));
        counts.InterlockedAdd(36, uint(saturate(n) * 255));
        float2 fuv;
        bool inBox = focus_weight(tangents(q0), fuv) >= 0.5;
        if (inBox)  // the counted pixels in the focus box (44): the share of its pixels at an edge (40)
            counts.InterlockedAdd(44, 1);
        if (abs(luma(c) - n) > 0.2)
            counts.InterlockedAdd(inBox ? 28 : 24, 1);
        // The mask's bytes over the counted pixels with a mask (56 outside the focus box, 60 in it): its nonzero values'
        // histogram from byte 64 (256 counters outside the box, then 256 in it).
        if (react.x > 0) {
            uint v = mask_byte_at(q0);
            counts.InterlockedAdd(inBox ? 60 : 56, 1);
            if (v != 0)
                counts.InterlockedAdd(64 + (inBox ? 1024 : 0) + v * 4, 1);
        }
    }
    // The glass mask over the counted pixels (kWarpGlass*: outside the focus box, in it): with its inputs, held, its value's
    // sum, with any glass.
    if ((glass.x > 0 || glass.y > 0) && counted(qd)) {
        float2 q0 = qd * size.xy / dsz.xy;
        float2 fuv;
        uint box = focus_weight(tangents(q0), fuv) >= 0.5 ? 4 : 0;
        float gv = glass_mask(q0, true);
        counts.InterlockedAdd(2112 + 0 + box, 1);
        if (glass_mask(q0, false) >= 0.5)
            counts.InterlockedAdd(2112 + 8 + box, 1);
        counts.InterlockedAdd(2112 + 16 + box, uint(saturate(gv) * 255));
        if (gv > 0.02)
            counts.InterlockedAdd(2112 + 24 + box, 1);
    }
    if (react2.x > 0)
        c = reactive_tint(c, mask_byte_at(qd * size.xy / dsz.xy));
    // framegen_debug_reactive: the glass mask cyan, strong where held, faint where it's under the threshold.
    if (react2.x > 0 && (glass.x > 0 || glass.y > 0)) {
        float2 q0 = qd * size.xy / dsz.xy;
        float gh = glass_mask(q0, false), gv = glass_mask(q0, true);
        float a = gh > 0 ? 0.55 * gh : 0.3 * saturate(gv / max(glass.z, 1e-3));
        c.rgb = lerp(c.rgb, float3(0, 1, 1), a);
    }
    if (misc.z == 2 && ui.y > 0)
        c.rgb = lerp(c.rgb, float3(0.6, 0.2, 1.0), 0.35);
    return c;
}
// The glitch capture: the part `snap` of the eye (size.xy at src's offset in its texture) into the viewport (dst, dsz).
float4 copy_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 t = (pos.xy - dst.xy) / dsz.xy;
    return float4(read((snap.xy + t * snap.zw) * size.xy).rgb, 1);
}
// The glitch capture's vector images (diag.x: 0 the game's vectors, 1 head_vector as subtracted, 2 the push), over the
// crop's output pixels (dst, dsz map the viewport onto them): in output pixels, red 0.5 + x / 32 and green 0.5 + y / 32
// (x right, y down; +-16 px at the ends); for 0 and 1 blue the texel's distance: 1 car-attached (under 1.5 m), 0.5 between,
// 0 the world past 20 m (and the sky). The push (2): its own scale, red 0.5 + x / 16, green 0.5 + y / 16, blue its length
// / 16. diag.y 1: the focus view's own (its share over a half; elsewhere left as the outer view's pass drew it).
float4 diag_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 q = (pos.xy - dst.xy) * size.xy / dsz.xy;
    float2 t = tangents(q);
    if (diag.x == 2) {
        float2 f = push(q);
        return float4(saturate(0.5 + f.x / 16), saturate(0.5 + f.y / 16), saturate(length(f) / 16), 1);
    }
    float2 tp;
    float2 tsize;
    if (diag.y > 0) {
        float2 fuv;
        if (focus_weight(t, fuv) < 0.5)
            discard;
        tp = fuv * focus.zw + jit.zw;
        tsize = focus.zw;
    } else {
        float2 uv = outer_uv(t);
        if (!inside(uv))
            return float4(0, 0, 0, 1);
        tp = uv * size.zw + jit.xy;
        tsize = size.zw;
    }
    int2 texel = clamp(int2(floor(tp)), int2(0, 0), int2(tsize) - 1);
    float z = distance_of(diag.y > 0 ? focusDepthIn.Load(int3(texel, 0)) : depthIn.Load(int3(texel, 0)));
    float2 v = float2(0, 0);
    if (diag.x == 0)
        v = diag.y > 0 ? vecFocusIn.Load(int3(texel, 0)) : vecOuterIn.Load(int3(texel, 0));
    else if (hmMisc.x > 0)
        v = (diag.y > 0 ? head_vector_in(focusDepthIn, float2(texel) + 0.5) : head_vector_in(depthIn, float2(texel) + 0.5)) *
            hmVar.xy;
    v *= misc.xy;  // the view's pixels -> the output's
    float near = z < 1.5 ? 1 : z > 20 ? 0 : 0.5;
    return float4(saturate(0.5 + v.x / 32), saturate(0.5 + v.y / 32), near, 1);
}
)";

}  // namespace simqvfr::layer
