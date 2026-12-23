// Frame generation's interpolation shader (layer/framegen_warp.h): kInterpShader, the HLSL of the bidirectional
// interpolation (FramegenMode::Interpolate: dist_ps, interp_ps), same cbuffer and root signature as kWarpShader.
#pragma once

namespace simqvfr::layer {

// Bidirectional interpolation shader (FramegenMode::Interpolate / Picture Perfect): separate HLSL unit sharing the
// exact WarpConstants cbuffer and 15-SRV + 1-UAV root signature so t13/t14 can bind prevColorIn (float4) and
// prevDistIn (float) without clashing with diag_ps's Texture2D<float2> declarations in kWarpShader.
inline constexpr char kInterpShader[] = R"(
cbuffer W : register(b0) {
    float4 outTan, outerTan, size, src, dst, thr, misc, misc2, dsz;
    float4 focusTan, rot0, rot1, rot2, focus;
    float4 jit;
    float4 hist, hrot0, hrot1, hrot2;
    float4 ui, uiOuter, uiFocus;
    float4 hrel0, hrel1, hrel2, head;
    float4 snap;
    float4 hm0, hm1, hm2, hmTan, hmPrev, hmSize, hmMisc;
    float4 react, react2, glass, hmVar, diag, cnt;
};
Texture2D<float4> colorIn : register(t0);
Texture2D<float2> pushIn : register(t1);
Texture2D<float> depthIn : register(t2);
Texture2D<float2> focusPushIn : register(t3);
Texture2D<float> focusDepthIn : register(t4);
Texture2D<float> histIn : register(t5);
Texture2D<float> uiIn : register(t6);
Texture2D<float> reactiveIn : register(t7);
Texture2D<float> focusReactiveIn : register(t8);
Texture2D<float4> glassOpaqueIn : register(t9);
Texture2D<float4> glassComposedIn : register(t10);
Texture2D<float4> focusGlassOpaqueIn : register(t11);
Texture2D<float4> focusGlassComposedIn : register(t12);
Texture2D<float4> prevColorIn : register(t13);
Texture2D<float> prevDistIn : register(t14);
SamplerState linearClamp : register(s0);
RWByteAddressBuffer counts : register(u1);

float distance_of(float d) {
    float den = misc2.z > 0 ? d - misc.w : misc.w - d;
    return abs(den) > 1e-12 ? abs(misc2.x / den) : 1e30;
}
float2 tangents(float2 q) {
    return float2(outTan.x + q.x / size.x * (outTan.y - outTan.x), outTan.z - q.y / size.y * (outTan.z - outTan.w));
}
float2 outer_uv(float2 t) {
    return float2((t.x - outerTan.x) / (outerTan.y - outerTan.x), (outerTan.z - t.y) / (outerTan.z - outerTan.w));
}
bool inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }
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
    if (w > 0)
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
float4 read_tex(Texture2D<float4> tex, float2 p) {
    float2 c = clamp(p, float2(0.5, 0.5), size.xy - 0.5);
    return tex.SampleLevel(linearClamp, (src.xy + c) / src.zw, 0);
}
bool prev_uv_of(float2 pInN, out float2 uv) {
    uv = float2(0, 0);
    float3 d = float3(tangents(pInN), -1);
    float3 r = float3(dot(hrot0.xyz, d), dot(hrot1.xyz, d), dot(hrot2.xyz, d));
    if (r.z > -1e-6)
        return false;
    float2 t = r.xy / -r.z;
    uv = float2((t.x - outTan.x) / (outTan.y - outTan.x), (outTan.z - t.y) / (outTan.z - outTan.w));
    return inside(uv);
}
float prev_distance_min(float2 uv) {
    // 4-tap minimum on quarter-res prevDistIn: detects any nearby foreground car in N-1 so trailing rear quarter
    // panels never bleed a sliver of N-1's car onto N's road, while ensuring leading-edge car pixels (which have at
    // least one car tap in the 2x2) never falsely trigger road bleed and true leading occlusions (all 4 taps road)
    // still cleanly read N-1's background.
    float4 g = max(prevDistIn.GatherRed(linearClamp, uv), float4(1e-4, 1e-4, 1e-4, 1e-4));
    return min(min(g.x, g.y), min(g.z, g.w));
}
float prev_distance_max(float2 uv) {
    float4 g = max(prevDistIn.GatherRed(linearClamp, uv), float4(1e-4, 1e-4, 1e-4, 1e-4));
    return max(max(g.x, g.y), max(g.z, g.w));
}
bool view_texel(int view, float2 q, out float2 tp) {
    float2 t = tangents(q);
    if (view == 1) {
        float2 fuv;
        if (focus_weight(t, fuv) <= 0) {
            tp = float2(0, 0);
            return false;
        }
        tp = fuv * focus.zw + jit.zw;
        return true;
    }
    float2 uv = outer_uv(t);
    tp = uv * size.zw + jit.xy;
    return inside(uv);
}
struct InterpTaps {
    float2 f[4];
    float d[4];
    float w[4];
    int2 c[4];
};
InterpTaps view_taps(int view, float2 tp) {
    float2 tsize = view == 1 ? focus.zw : size.zw;
    float2 b = tp - 0.5;
    float2 fr = b - floor(b);
    int2 i = int2(floor(b));
    int2 mx = int2(tsize) - 1;
    InterpTaps t;
    t.c[0] = clamp(i, int2(0, 0), mx);
    t.c[1] = clamp(i + int2(1, 0), int2(0, 0), mx);
    t.c[2] = clamp(i + int2(0, 1), int2(0, 0), mx);
    t.c[3] = clamp(i + int2(1, 1), int2(0, 0), mx);
    t.w[0] = (1 - fr.x) * (1 - fr.y);
    t.w[1] = fr.x * (1 - fr.y);
    t.w[2] = (1 - fr.x) * fr.y;
    t.w[3] = fr.x * fr.y;
    [unroll] for (int k = 0; k < 4; ++k) {
        t.f[k] = view == 1 ? focusPushIn.Load(int3(t.c[k], 0)) : pushIn.Load(int3(t.c[k], 0));
        t.d[k] = distance_of(view == 1 ? focusDepthIn.Load(int3(t.c[k], 0)) : depthIn.Load(int3(t.c[k], 0)));
    }
    return t;
}
float colour_cover(float2 x, InterpTaps s, float split, float prior) {
    float3 cn = float3(0, 0, 0), cf = float3(0, 0, 0);
    float wn = 0, wf = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        float2 uv = (float2(s.c[k]) + 0.5 - jit.xy) / size.zw;
        float2 t = float2(outerTan.x + uv.x * (outerTan.y - outerTan.x), outerTan.z - uv.y * (outerTan.z - outerTan.w));
        float2 px = float2((t.x - outTan.x) / (outTan.y - outTan.x) * size.x, (outTan.z - t.y) / (outTan.z - outTan.w) * size.y);
        float3 c = read_tex(colorIn, px).rgb;
        if (s.d[k] < split) { cn += c; wn += 1; } else { cf += c; wf += 1; }
    }
    if (wn < 0.5 || wf < 0.5)
        return prior;
    cn /= wn;
    cf /= wf;
    float3 e = cn - cf;
    float ee = dot(e, e);
    if (ee < 1e-8)
        return prior;
    float t = saturate(dot(read_tex(colorIn, x).rgb - cf, e) / ee);
    return lerp(prior, t, saturate(sqrt(ee) / 0.1));
}
// Two-layer silhouette edge compositing at midpoint N-0.5 (fixes quarter-panel fringing): foreground moved by +fNear,
// background moved by +fFar (or sampled from N-1 where N's foreground now covers the background).
bool interp_layered(int view, float2 q, out float4 c) {
    c = float4(0, 0, 0, 0);
    float2 tp;
    if (thr.z <= 1 || !view_texel(view, q, tp))
        return false;
    InterpTaps t = view_taps(view, tp);
    float dmin = 1e30, dmax = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        dmin = min(dmin, t.d[k]);
        dmax = max(dmax, t.d[k]);
    }
    if (dmin >= 1e29 || dmax < dmin * thr.z)
        return false;
    float split = sqrt(dmin * min(dmax, dmin * 1e4));
    float2 fNear = float2(0, 0), fFar = float2(0, 0);
    float wn = 0, wf = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        if (t.d[k] < split) { fNear += t.f[k] * t.w[k]; wn += t.w[k]; }
        else { fFar += t.f[k] * t.w[k]; wf += t.w[k]; }
    }
    if (wn < 1e-4 || wf < 1e-4)
        return false;
    fNear /= wn;
    fFar /= wf;
    // Frame N's depth edge at q only matches N-0.5's silhouette when relative motion is small (< 3 px). On fast
    // passing cars (large speed difference), frame N's silhouette at q is far from N-0.5's edge and compositing
    // there creates a ghost quarter-panel seam; let the bidirectional gather + wake search handle fast edges.
    if (length(fNear - fFar) > 3.0)
        return false;
    float cover = 0;
    float2 sp;
    if (view_texel(view, q + fNear, sp)) {
        InterpTaps s = view_taps(view, sp);
        [unroll] for (int k = 0; k < 4; ++k)
            cover += s.d[k] < split ? s.w[k] : 0;
        if (view == 0 && cover > 0.02 && cover < 0.98)
            cover = colour_cover(q + fNear, s, split, cover);
    }
    float4 cNear = read_tex(colorIn, q + fNear);
    float4 cFar = read_tex(colorIn, q + fFar);
    // If N's background tap at q + fFar is actually occluded by the foreground in N, read clean background from N-1
    // only when N-1's 2x2 depth there is genuinely background (>= split).
    if (distance_at(q + fFar) < split) {
        float2 pPrevUv;
        if (prev_uv_of(q - fFar, pPrevUv) && prev_distance_min(pPrevUv) >= split)
            cFar = read_tex(prevColorIn, pPrevUv * size.xy);
    }
    c = lerp(cFar, cNear, cover);
    return true;
}
uint mask_byte(Texture2D<float> m, int2 t, float2 tsize) {
    t = clamp(t, int2(0, 0), int2(tsize) - 1);
    return uint(round(saturate(m.Load(int3(t, 0))) * 255));
}
float bits_hold(Texture2D<float> m, float2 tp, float2 tsize, uint bits) {
    float2 b = tp - 0.5;
    float2 f = b - floor(b);
    int2 i = int2(floor(b));
    float h00 = (mask_byte(m, i, tsize) & bits) != 0 ? 1.0 : 0.0;
    float h10 = (mask_byte(m, i + int2(1, 0), tsize) & bits) != 0 ? 1.0 : 0.0;
    float h01 = (mask_byte(m, i + int2(0, 1), tsize) & bits) != 0 ? 1.0 : 0.0;
    float h11 = (mask_byte(m, i + int2(1, 1), tsize) & bits) != 0 ? 1.0 : 0.0;
    return lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y);
}
float reactive_at(float2 x) {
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
float glass_texel(Texture2D<float4> o, Texture2D<float4> c, int2 t, float2 tsize) {
    t = clamp(t, int2(0, 0), int2(tsize) - 1);
    float3 a = max(o.Load(int3(t, 0)).rgb, 0), b = max(c.Load(int3(t, 0)).rgb, 0);
    float3 d = abs(b - a);
    return saturate(max(d.r, max(d.g, d.b)) / (max(max(a.r, max(a.g, a.b)), max(b.r, max(b.g, b.b))) + 1e-3));
}
float glass_hold_sample(Texture2D<float4> o, Texture2D<float4> c, float2 tp, float2 tsize) {
    float2 b = tp - 0.5;
    float2 f = b - floor(b);
    int2 i = int2(floor(b));
    float v00 = glass_texel(o, c, i, tsize) > glass.z ? 1 : 0;
    float v10 = glass_texel(o, c, i + int2(1, 0), tsize) > glass.z ? 1 : 0;
    float v01 = glass_texel(o, c, i + int2(0, 1), tsize) > glass.z ? 1 : 0;
    float v11 = glass_texel(o, c, i + int2(1, 1), tsize) > glass.z ? 1 : 0;
    return lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);
}
float glass_at(float2 x) {
    if (glass.w <= 0 || (glass.x <= 0 && glass.y <= 0))
        return 0;
    float2 t = tangents(x);
    float2 uv = outer_uv(t);
    float g = glass.x > 0 && inside(uv) ? glass_hold_sample(glassOpaqueIn, glassComposedIn, uv * size.zw + jit.xy, size.zw) : 0;
    if (glass.y > 0) {
        float2 fuv;
        float fw = focus_weight(t, fuv);
        if (fw > 0)
            g = lerp(g, glass_hold_sample(focusGlassOpaqueIn, focusGlassComposedIn, fuv * focus.zw + jit.zw, focus.zw), fw);
    }
    return g;
}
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
float interp_hold_at(float2 x) { return max(reactive_at(x), glass_at(x)); }
float interp_weight(float dNow, float dPrev) {
    if (thr.z <= 1 || dNow <= 0 || dPrev <= 0)
        return 0.5;
    float lo = 1 + (thr.z - 1) * 0.5;
    float hi = 1 + (thr.z - 1) * 1.5;
    float nowFarther = smoothstep(lo, hi, dNow / dPrev);
    float prevFarther = smoothstep(lo, hi, dPrev / dNow);
    return saturate(0.5 + 0.5 * nowFarther - 0.5 * prevFarther);
}
bool counted(float2 qd) {
    int2 iq = int2(qd);
    int m = cnt.x > 0 ? int(cnt.x) : 3;
    return ((iq.x | iq.y) & m) == 0;
}
float dist_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 scale = size.xy / max(hist.yz, float2(1, 1));
    float2 p = pos.xy * scale;
    float2 d = scale * 0.25;
    // 4-tap min across the 4x4 cell so thin foreground features (2-4 px front splitters, wing edges) are never missed.
    float z = min(min(distance_at(p + float2(-d.x, -d.y)), distance_at(p + float2(d.x, -d.y))),
                  min(distance_at(p + float2(-d.x, d.y)), distance_at(p + float2(d.x, d.y))));
    return clamp(z, 0.01, 65000.0);
}
)"
R"(float4 interp_ps(float4 pos : SV_Position) : SV_Target0 {
    float2 qd = pos.xy - dst.xy;
    float2 q = qd * size.xy / dsz.xy;
    float uq = ui_at(q);
    float rq = max(interp_hold_at(q), uq);
    if (rq >= 0.999)
        return read_tex(colorIn, q);

    // Two-layer depth-edge compositing for crisp car quarter-panel silhouettes (no 1-texel fringing).
    {
        float2 fuv;
        int view = focus_weight(tangents(q), fuv) >= 0.5 ? 1 : 0;
        float4 lc;
        if (interp_layered(view, q, lc)) {
            if (counted(qd)) {
                counts.InterlockedAdd(0, 1);
                counts.InterlockedAdd(12, 1);
            }
            return rq > 0 ? lerp(lc, read_tex(colorIn, q), rq) : lc;
        }
    }

    float2 fq = push(q);
    float2 pNow = q + fq;
    [unroll] for (int i = 1; i < 5; ++i)
        pNow = q + push(pNow);
    float2 fNow = push(pNow);
    float residual = length(pNow - fNow - q);

    // Unsettled gather: only fall back to q / N-1 on a TRUE leading occlusion (dPrevQ > dNowQ * thr.z, where N has
    // an approaching car and N-1 saw road) or a severely diverging gather (> 4 px). On a moving car interior with a
    // small residual (0.5-3 px on curved panels/wheels), keep pNow instead of snapping back to unwarped q (which
    // caused patches of moving cars to jump between N-0.5 and N at 36 Hz).
    if (thr.w > 0 && residual > thr.x) {
        float dNowQ = min(distance_at(q), 65000.0);
        float dNowP = min(distance_at(pNow), 65000.0);
        float2 qPrevUv;
        if (prev_uv_of(q, qPrevUv)) {
            // Use max of the 4 quarter-res taps when checking if q was background in N-1 (leading occlusion):
            // prev_distance_min dilates foreground cars outward by ~6-8 px and would miss narrow leading edges,
            // causing frame N's front bumper to draw forward of N-0.5.
            float dPrevQ = prev_distance_max(qPrevUv);
            if (dPrevQ > dNowQ * thr.z) {
                float w = interp_weight(dNowQ, dPrevQ);
                float4 c = lerp(read_tex(prevColorIn, qPrevUv * size.xy), read_tex(colorIn, q), w);
                if (counted(qd)) {
                    counts.InterlockedAdd(0, 1);
                    counts.InterlockedAdd(4, 1);
                }
                return rq > 0 ? lerp(c, read_tex(colorIn, q), rq) : c;
            }
        }
        // If q is foreground in N and pNow jumped off onto background road (dNowQ * thr.z < dNowP), never fall back
        // to foreground read_tex(colorIn, q) (that draws a sliver of frame N's front bumper forward of N-0.5); sample
        // the background road at pNow instead.
        if (dNowQ * thr.z < dNowP) {
            if (counted(qd)) {
                counts.InterlockedAdd(0, 1);
                counts.InterlockedAdd(4, 1);
            }
            float4 c = read_tex(colorIn, pNow);
            return rq > 0 ? lerp(c, read_tex(colorIn, q), rq) : c;
        }
        // If the gather did not settle AND jumped from background onto a foreground car (oversteer) or diverged
        // severely (> 4 px), hold q instead of sampling the oscillating foreground hit.
        if (dNowP * thr.z < dNowQ || residual > max(thr.x * 4.0, 4.0)) {
            if (counted(qd)) {
                counts.InterlockedAdd(0, 1);
                counts.InterlockedAdd(4, 1);
            }
            return read_tex(colorIn, q);
        }
    }

    // Trailing / diagonal wake check: if a foreground car was at or near q in N-1 (within ~20 px in quarter-res
    // prevDistIn, catching both trailing wakes and diagonal quarter-panel corners where N and N-1 both see road),
    // search 8 directions across {6, 14, 28, 52} px for a foreground car whose midpoint N-0.5 covers q.
    float2 pPrevInN = pNow - 2.0 * fNow;
    float2 prevUv;
    bool prevOk = prev_uv_of(pPrevInN, prevUv);
    float dNow = min(distance_at(pNow), 65000.0);
    float dPrev = prevOk ? prev_distance_min(prevUv) : dNow;
    float dPrevNear = dPrev;
    if (thr.w > 0 && prevOk && !(dNow > dPrev * thr.z)) {
        float2 duv = 28.0 / max(size.xy, float2(1, 1));
        dPrevNear = min(dPrevNear, prev_distance_min(saturate(prevUv + float2(duv.x, 0))));
        dPrevNear = min(dPrevNear, prev_distance_min(saturate(prevUv - float2(duv.x, 0))));
        dPrevNear = min(dPrevNear, prev_distance_min(saturate(prevUv + float2(0, duv.y))));
        dPrevNear = min(dPrevNear, prev_distance_min(saturate(prevUv - float2(0, duv.y))));
    }
    if (thr.w > 0 && prevOk && dNow > dPrevNear * thr.z) {
        const float2 dirs[16] = {
            float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1),
            float2(0.7071, 0.7071), float2(-0.7071, 0.7071), float2(0.7071, -0.7071), float2(-0.7071, -0.7071),
            float2(0.9239, 0.3827), float2(-0.9239, 0.3827), float2(0.9239, -0.3827), float2(-0.9239, -0.3827),
            float2(0.3827, 0.9239), float2(-0.3827, 0.9239), float2(0.3827, -0.9239), float2(-0.3827, -0.9239)
        };
        const float steps[4] = {3.0, 10.0, 24.0, 48.0};
        bool found = false;
        [loop] for (int si = 0; si < 4 && !found; ++si) {
            [loop] for (int d = 0; d < 16 && !found; ++d) {
                float2 seed = q + dirs[d] * steps[si];
                float2 fs = push(seed);
                if (length(fs) > 1.0) {
                    float2 pc = q + fs;
                    [unroll] for (int k = 0; k < 3; ++k)
                        pc = q + push(pc);
                    float2 fc = push(pc);
                    if (length(pc - fc - q) < max(thr.x * 2.0, 1.5)) {
                        float dc = min(distance_at(pc), 65000.0);
                        if (dc * thr.z < dNow) {
                            pNow = pc;
                            fNow = fc;
                            pPrevInN = pNow - 2.0 * fNow;
                            prevOk = prev_uv_of(pPrevInN, prevUv);
                            dNow = dc;
                            dPrev = prevOk ? prev_distance_min(prevUv) : dNow;
                            found = true;
                        }
                    }
                }
            }
        }
    }

    float4 cNow = read_tex(colorIn, pNow);
    float4 c = cNow;
    float uiNow = ui_at(pNow);
    if (prevOk) {
        float wNow = interp_weight(dNow, dPrev);
        float4 cPrev = read_tex(prevColorIn, prevUv * size.xy);
        float uiPrev = ui_at(pPrevInN);
        if (uiNow > 0.5 && uiPrev < 0.5) {
            // Frame N's sample is covered by stationary UI (e.g. LMU HUD): take the unoccluded N-1 sample instead.
            wNow = 0.0;
        } else if (uiPrev > 0.5 && uiNow < 0.5) {
            wNow = 1.0;
        } else {
            // On matching-depth pixels (wNow near 0.5), if N-1 and N disagree in colour (1-2 px misalignment, specular
            // shift, or fast-car edge), bias smoothly to single-source cNow so a 50/50 blend never creates a double
            // edge, while keeping 100% cPrev on leading occlusions (wNow near 0) and 100% cNow on trailing
            // disocclusions (1).
            float interior = 1.0 - abs(wNow * 2.0 - 1.0);
            float3 dc = abs(cNow.rgb - cPrev.rgb);
            float diff = max(dc.r, max(dc.g, dc.b));
            float disagree = smoothstep(0.05, 0.16, diff);
            wNow = lerp(wNow, 1.0, interior * disagree);
        }
        c = lerp(cPrev, cNow, wNow);
    }
    float reactiveHere = max(rq, interp_hold_at(pNow));
    if (uiNow > 0.5 && (!prevOk || ui_at(pPrevInN) > 0.5))
        reactiveHere = max(reactiveHere, uiNow);
    if (reactiveHere > 0)
        c = lerp(c, read_tex(colorIn, q), reactiveHere);
    if (counted(qd)) {
        counts.InterlockedAdd(0, 1);
        if (length(fNow) > 0.1)
            counts.InterlockedAdd(8, 1);
    }
    return c;
}
)";

}  // namespace simqvfr::layer
