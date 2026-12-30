// [experiment] framegen_msaa_vectors: the GPU passes (msaa_vectors.cpp; the tests compile them on WARP). The maths is
// logic_msaa_vectors.h's. (recon: framegen/ace-msaa-vectors)
// The head's own motion (mvv_head, mvv_head_vector; the vectors pass's head part) follows the paced warp's head_of and
// head_vector (layer/framegen_paced/warp.h, warp_shader.h), ported from AMS2 QVFR. PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <cstdint>

namespace simqvfr::mv12 {

// Our rows buffer: 4 slots (eye x 2 + the stamp's parity), each a header (stamp, R | I << 8 | P << 16 | yUp << 24,
// rows | offset component << 8, 0) then 32 float4 rows of the resolve's constant buffer.
inline constexpr uint32_t kMvvSlotBytes = 16 + 32 * 16;
inline constexpr uint32_t kMvvRowsBytes = 4 * kMvvSlotBytes;
// After the slots: an identity matrix (64 bytes, the object volumes'), then per slot the camera's place as a
// translation matrix T(camera) (64 bytes each: the inverse block's third row over its w), which takes the game's
// camera-relative worlds into the rows' world ([experiment] ace_object_motion).
inline constexpr uint32_t kMvvIdentityAt = kMvvRowsBytes, kMvvCameraAt = kMvvRowsBytes + 64;
inline constexpr uint32_t kMvvRowsBufferBytes = kMvvRowsBytes + 64 + 4 * 64;

// At the game's resolve, on its list: its constant buffer (its own root CBV address) into the eye's slot, the eye by
// the viewport row's offset (past `half`: the right eye's). b1: stamp, packed indices, rows | component, half.
inline constexpr char kMvvRowsCs[] = R"(
cbuffer G : register(b0) { float4 g[32]; };
cbuffer K : register(b1) { uint stamp; uint packed; uint rowsComp; float half_; };
RWByteAddressBuffer o : register(u0);
[numthreads(32, 1, 1)] void main(uint i : SV_DispatchThreadID) {
    const uint R = packed & 255, comp = (rowsComp >> 8) & 3, n = rowsComp & 255;
    const uint eye = g[R][comp] >= half_ ? 1 : 0;
    const uint at = (eye * 2 + (stamp & 1)) * 528;
    if (i == 0) o.Store4(at, uint4(stamp, packed, rowsComp, 0));
    if (i < n) o.Store4(at + 16 + i * 16, asuint(g[i]));
    if (i == 31) {  // (the camera's place: (0, 0, 1, 0) through the inverse block, row vectors)
        const uint I = (packed >> 8) & 255;
        const float4 c = I + 2 < 32 ? g[I + 2] : float4(0, 0, 0, 0);
        const float3 p = abs(c.w) > 1e-20 ? c.xyz / c.w : float3(0, 0, 0);
        const uint t = 2112 + 64 + (eye * 2 + (stamp & 1)) * 64;
        o.Store4(t, asuint(float4(1, 0, 0, 0)));
        o.Store4(t + 16, asuint(float4(0, 1, 0, 0)));
        o.Store4(t + 32, asuint(float4(0, 0, 1, 0)));
        o.Store4(t + 48, asuint(float4(p, 1)));
    }
})";

// At the game's resolve, on its list after the rows pass: the eye's part of the depth room (slice 0, mip 0) into our
// copy, the eye by the resolve's own viewport row (its offset; the eye's size from b1). b1: row | component << 8, w, h.
inline constexpr char kMvvCopyCs[] = R"(
cbuffer G : register(b0) { float4 g[32]; };
cbuffer K : register(b1) { uint rowComp; uint w; uint h; uint pad_; };
Texture2DArray<float> depthIn : register(t0);
RWTexture2D<float> copyOut : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= w || id.y >= h) return;
    const float4 vp = g[rowComp & 255];
    const uint comp = (rowComp >> 8) & 3;
    const float2 offset = comp == 0 ? vp.xy : (comp == 1 ? vp.yz : vp.zw);
    const int2 p = int2(offset) + int2(id.xy);
    uint cw, ch;
    copyOut.GetDimensions(cw, ch);
    if (p.x < 0 || p.y < 0 || p.x >= (int)cw || p.y >= (int)ch) return;
    copyOut[p] = depthIn.Load(int4(p, 0, 0));
})";

// At the frame's end, on our list: an eye's vectors (render px towards the frame before) and depth into the frame
// generator's ring, and the proof's verdict (u2 at eye x 32: 1 proven, else the reasons' bits; the worst term; the
// stamps found; then the jitter's verdict, logic_msaa_vectors.h kMvvJitter*, and the change the matrices carry, px).
// Reasons: 2 now's rows not there, 4 the frame before's not there (a frame missing), 8 last frame's inverse x this
// frame's previous not the identity within the limits (or not finite), 16 a camera cut (the camera moved or turned
// past the limits since last frame, by the inverse blocks' own camera place and axes).
inline constexpr uint32_t kMvvProofEyeBytes = 32;
// After both eyes' verdicts: per eye a 64-bit word, 0 when the eye's frame is proven, 1 when not (a camera cut among
// the reasons): the camera's vectors are put back over the object volumes on it, so a frame shown as drawn gets none.
inline constexpr uint32_t kMvvProofPredicateAt = 2 * kMvvProofEyeBytes;
inline constexpr char kMvvVectorsCs[] = R"(
ByteAddressBuffer rows : register(t0);
Texture2DArray<float> depthIn : register(t1);
RWTexture2D<float2> vecOut : register(u0);
RWTexture2D<float> depthOut : register(u1);
RWByteAddressBuffer proof : register(u2);
cbuffer K : register(b0) {
    uint4 k0;   // stamp now, stamp before, eye, flags (1 the proof on, 2 depth terms known, 4 the drawn jitter known)
    float4 k1;  // the eye's w, h; cockpit metres; the jitter terms' limit (NDC)
    float4 k2;  // the other terms' limit; depth terms t0, t1 (depth = t0 + t1 / metres); the jitter's tolerance (px)
    float4 tanNow, tanWas;
    float4 hm0, hm1, hm2;  // the head's turn rows (now's frame -> before's), w: its move
    float4 k3;             // the cut's metres, the cosine of its angle; the drawn jitter's change (before - now, px)
};
// A camera's place and two axes (forward, up: unit) from its inverse view-projection rows.
void camera_of(float4 r[4], out float3 place, out float3 fwd, out float3 up) {
    place = r[2].xyz / r[2].w;
    const float4 f = 0.5 * r[2] + r[3], u = r[1] + 0.5 * r[2] + r[3];
    fwd = normalize(f.xyz / f.w - place);
    up = normalize(u.xyz / u.w - place);
}
// The NDC shift a view-projection's projection carries, and an inverse block's (logic_msaa_vectors.h mvv_vp_shift,
// mvv_inverse_shift); 1e30: not readable.
float2 vp_shift(float4 v[4]) {
    const float3 x = float3(v[0].x, v[1].x, v[2].x), y = float3(v[0].y, v[1].y, v[2].y);
    const float3 w = float3(v[0].w, v[1].w, v[2].w);
    const float n = dot(w, w);
    return n > 1e-20 ? float2(dot(x, w), dot(y, w)) / n : float2(1e30, 1e30);
}
float2 inverse_shift(float4 r[4]) {
    const float a = dot(r[0].xyz, r[0].xyz), b = dot(r[1].xyz, r[1].xyz);
    if (!(abs(r[2].w) > 1e-20) || !(a > 1e-20) || !(b > 1e-20)) return float2(1e30, 1e30);
    const float3 d = r[3].xyz - r[3].w / r[2].w * r[2].xyz;
    return -float2(dot(d, r[0].xyz) / a, dot(d, r[1].xyz) / b);
}
float4 row_at(uint slot, uint r) { return asfloat(rows.Load4(slot * 528 + 16 + r * 16)); }
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint eye = k0.z;
    const uint sn = eye * 2 + (k0.x & 1), sb = eye * 2 + (k0.y & 1);
    const uint4 hn = rows.Load4(sn * 528), hb = rows.Load4(sb * 528);
    const uint R = hn.y & 255, I = (hn.y >> 8) & 255, P = (hn.y >> 16) & 255, comp = (hn.z >> 8) & 3;
    const bool yUp = ((hn.y >> 24) & 1) != 0;
    uint why = 0;
    if (hn.x != k0.x) why |= 2;
    if (hb.x != k0.y) why |= 4;
    float4 li[4], pv[4], inv[4];
    [unroll] for (uint k = 0; k < 4; ++k) {
        li[k] = row_at(sb, I + k);
        pv[k] = row_at(sn, P + k);
        inv[k] = row_at(sn, I + k);
    }
    float worst = 0;
    bool ok = true;
    float4 m[4];
    [unroll] for (uint i = 0; i < 4; ++i) m[i] = li[i].x * pv[0] + li[i].y * pv[1] + li[i].z * pv[2] + li[i].w * pv[3];
    const float s = m[3].w;
    ok = abs(s) > 1e-12 && !isnan(s) && !isinf(s);
    [unroll] for (uint r = 0; r < 4; ++r) {
        [unroll] for (uint c = 0; c < 4; ++c) {
            const float v = m[r][c] / s, off = abs(v - (r == c ? 1.0 : 0.0));
            // (fp32's rounding of this term's own sum: logic_msaa_vectors.h kMvvRounding)
            const float size = abs(li[r].x * pv[0][c]) + abs(li[r].y * pv[1][c]) + abs(li[r].z * pv[2][c]) +
                               abs(li[r].w * pv[3][c]);
            const float rounding = 4.76837158e-7 * size / abs(s);
            const bool jitterTerm = r == 3 && c < 2;
            ok = ok && !isnan(v) && !isinf(v) && off <= (jitterTerm ? k1.w : k2.x) + rounding;
            if (!jitterTerm) worst = max(worst, off);
        }
    }
    if (!ok) why |= 8;
    {
        float3 pn, fn, un, pb, fb, ub;
        camera_of(inv, pn, fn, un);
        camera_of(li, pb, fb, ub);
        const float moved = length(pn - pb), turned = min(dot(fn, fb), dot(un, ub));
        if (!(moved <= k3.x) || !(turned >= k3.y)) why |= 16;
    }
    if ((k0.w & 1) == 0) why = 0;  // (the tests' control: the proof off)
    const bool proven = why == 0;
    const float w = k1.x, h = k1.y;
    // The jitter's change these matrices carry (render px, before - now): taken out only when it is the drawn one.
    const float2 sp = vp_shift(pv), si = inverse_shift(inv);
    const float2 carried = float2(0.5 * w * (sp.x - si.x), (yUp ? -0.5 : 0.5) * h * (sp.y - si.y));
    uint jv = 4;
    if (abs(sp.x) < 1e29 && abs(si.x) < 1e29 && !any(isnan(carried)) && !any(isinf(carried))) {
        const float tol = k2.w;
        const bool drawnMoves = max(abs(k3.z), abs(k3.w)) > tol;
        if ((k0.w & 4) != 0 && drawnMoves && abs(carried.x - k3.z) <= tol && abs(carried.y - k3.w) <= tol)
            jv = 1;
        else
            jv = max(abs(carried.x), abs(carried.y)) <= tol ? 2 : 3;
    }
    const float2 takeOut = (k0.w & 8) != 0 ? k3.zw : (jv == 1 ? carried : float2(0, 0));  // (8: the tests' control)
    if (id.x == 0 && id.y == 0) {
        proof.Store4(eye * 32, uint4(proven ? 1 : why, asuint(worst), hn.x, hb.x));
        proof.Store4(eye * 32 + 16, uint4(jv, asuint(carried.x), asuint(carried.y), 0));
        proof.Store2(64 + eye * 8, uint2(proven ? 0 : 1, 0));  // (kMvvProofPredicateAt: the volumes' predicate)
    }
    if (id.x >= (uint)w || id.y >= (uint)h) return;
    const float4 vp = row_at(sn, R);
    const float2 offset = comp == 0 ? vp.xy : (comp == 1 ? vp.yz : vp.zw);
    const float d = depthIn.Load(int4(int2(offset) + int2(id.xy), 0, 0));
    depthOut[id.xy] = hn.x == k0.x ? d : 0;  // (an eye without this frame's rows: no depth of an older frame)
    const float2 px = float2(id.xy) + 0.5;
    float2 cam = 0;
    bool camOk = false;
    float metresInv = 1e30;
    const float4 ndc = float4(2 * px.x / w - 1, yUp ? 1 - 2 * px.y / h : 2 * px.y / h - 1, d, 1);
    const float4 wh = ndc.x * inv[0] + ndc.y * inv[1] + ndc.z * inv[2] + inv[3];
    if (wh.w > 1e-12) {
        metresInv = 1 / wh.w;
        const float3 world = wh.xyz / wh.w;
        const float4 c = world.x * pv[0] + world.y * pv[1] + world.z * pv[2] + pv[3];
        if (c.w > 1e-12) {
            const float2 n = c.xy / c.w;
            cam = float2((n.x * 0.5 + 0.5) * w, (yUp ? 0.5 - 0.5 * n.y : 0.5 * n.y + 0.5) * h) - px - takeOut;
            camOk = true;
        }
    }
    // (the warp's own distance: the handed depth by its terms, none without them)
    const bool terms = (k0.w & 2) != 0;
    const float den = d - k2.y;
    const float metres = terms && den > 1e-12 ? k2.z / den : 1e30;
    const float nearBy = terms ? metres : metresInv;
    const float3 dir = float3(tanNow.x + px.x / w * (tanNow.y - tanNow.x), tanNow.z - px.y / h * (tanNow.z - tanNow.w), -1);
    float3 q = float3(dot(hm0.xyz, dir), dot(hm1.xyz, dir), dot(hm2.xyz, dir));
    if (metres < 1e29) q += float3(hm0.w, hm1.w, hm2.w) / metres;
    float2 head = 0;
    if (q.z < -1e-6) {
        const float2 t = q.xy / -q.z;
        head = float2((t.x - tanWas.x) / (tanWas.y - tanWas.x) * w, (tanWas.z - t.y) / (tanWas.z - tanWas.w) * h) - px;
    }
    vecOut[id.xy] = proven && camOk && nearBy >= k1.z ? cam : head;
})";
inline constexpr uint32_t kMvvConsts = 36;  // (b0's dwords)

}  // namespace simqvfr::mv12
