// The vector helper's HLSL (engine/vectors_service.h): the world's vectors (kShader) and the moving volumes'
// passes (kVolumeShader), compiled by device.cpp and volumes.cpp.
#pragma once

#include "../../mod_api/mod_api.h"

namespace simqvfr::vectors {

namespace vectors_impl {

// One full-screen triangle; each pixel's depth read from the mod's texture at the view's rect and its vector made as
// the DLSS views module's vectors shader makes it (dlss_views_shaders.h kVectorsShader: through this frame's clip as
// drawn, into the frame before's without jitter, less where the pixel is now without jitter), plus the head's box and
// removal. GPU_CAMERA: the cameras are read from constant buffers on the GPU and the three matrices made in the vertex
// shader (once a vertex, three a draw; no extra pass or resource), handed down uninterpolated. The world's path is made
// camera-relative there (inverse(view) x view before first, then the projections), so the large world translations
// cancel before they meet the projections.
inline constexpr char kShader[] = R"(
cbuffer C : register(b0) {
#ifdef GPU_CAMERA
    row_major float4x4 postNow;    // clip' = clip x post, this frame's (identity for none)
    row_major float4x4 postBefore; // the frame before's
    row_major float4x4 headRel;    // inverse(head view now) x head view before: the tracking space's path
    row_major float4x4 headInv;    // inverse(head view now): view space -> tracking space
    float4 cam;                    // float4 indices: this frame's view, projection; the frame before's view, projection
    float4 camFlags;               // x: 1 the matrices stored column-major
#else
    row_major float4x4 R;   // this frame's clip as drawn -> the frame before's without jitter, through the world
    row_major float4x4 R2;  // the same through the tracking space (the head's motion alone)
    row_major float4x4 T;   // this frame's clip as drawn -> the tracking space
#endif
    float4 js;              // this frame's clip shift x, y; the view's width, height
    float4 origin;          // the view's top-left in the depth; z: the head's box on; w: the head's motion taken out
    float4 head;            // the eye's position in the tracking space
    float4 boxMin;          // the box about it: x right, y up, z back
    float4 boxMax;
};
Texture2D<float> depthIn : register(t0);
float2 to_before(float4 before, float2 ndc) {
    return before.w > 1e-6 ? (before.xy / before.w - (ndc - js.xy)) * float2(0.5 * js.z, -0.5 * js.w) : float2(0, 0);
}
struct Out {
    float depth : SV_Target0;
    float2 motion : SV_Target1;
};
Out vectors(float4 pos, float4x4 R, float4x4 R2, float4x4 T, bool valid) {
    int2 p = int2(pos.xy) + int2(origin.xy);
    float d = depthIn.Load(int3(p, 0));
    float2 ndc = float2(pos.x / js.z * 2 - 1, 1 - pos.y / js.w * 2);
    float4 c = float4(ndc, d, 1);
    bool inBox = false;
    if (origin.z > 0) {
        float4 q = mul(c, T);
        if (abs(q.w) > 1e-9) {
            float3 rel = q.xyz / q.w - head.xyz;
            inBox = all(rel > boxMin.xyz) && all(rel < boxMax.xyz);
        }
    }
    float2 v = to_before(mul(c, inBox ? R2 : R), ndc);
    if (origin.w > 0)
        v -= to_before(mul(c, R2), ndc);
    Out o;
    o.depth = d;
    o.motion = valid ? v : float2(0, 0);
    return o;
}
#ifdef GPU_CAMERA
cbuffer Now : register(b1) { float4 camNow[1024]; };  // (kCameraBufferMax / 16)
cbuffer Before : register(b2) { float4 camBefore[1024]; };
float4x4 stored(float4 a, float4 b, float4 c, float4 d) {
    float4x4 m = float4x4(a, b, c, d);
    return camFlags.x > 0 ? transpose(m) : m;
}
float4x4 now_at(uint i) { return stored(camNow[i], camNow[i + 1], camNow[i + 2], camNow[i + 3]); }
float4x4 before_at(uint i) { return stored(camBefore[i], camBefore[i + 1], camBefore[i + 2], camBefore[i + 3]); }
// The inverse by cofactors; `ok` false for a matrix that has none (its determinant in `det`).
float4x4 inverse4(float4x4 m, out bool ok, out float det) {
    float a00 = m[0][0], a01 = m[0][1], a02 = m[0][2], a03 = m[0][3];
    float a10 = m[1][0], a11 = m[1][1], a12 = m[1][2], a13 = m[1][3];
    float a20 = m[2][0], a21 = m[2][1], a22 = m[2][2], a23 = m[2][3];
    float a30 = m[3][0], a31 = m[3][1], a32 = m[3][2], a33 = m[3][3];
    float b00 = a00 * a11 - a01 * a10, b01 = a00 * a12 - a02 * a10, b02 = a00 * a13 - a03 * a10;
    float b03 = a01 * a12 - a02 * a11, b04 = a01 * a13 - a03 * a11, b05 = a02 * a13 - a03 * a12;
    float b06 = a20 * a31 - a21 * a30, b07 = a20 * a32 - a22 * a30, b08 = a20 * a33 - a23 * a30;
    float b09 = a21 * a32 - a22 * a31, b10 = a21 * a33 - a23 * a31, b11 = a22 * a33 - a23 * a32;
    det = b00 * b11 - b01 * b10 + b02 * b09 + b03 * b08 - b04 * b07 + b05 * b06;
    ok = abs(det) > 1e-30 && det == det;
    float k = ok ? 1 / det : 0;
    float4x4 r;
    r[0] = float4(a11 * b11 - a12 * b10 + a13 * b09, a02 * b10 - a01 * b11 - a03 * b09,
                  a31 * b05 - a32 * b04 + a33 * b03, a22 * b04 - a21 * b05 - a23 * b03);
    r[1] = float4(a12 * b08 - a10 * b11 - a13 * b07, a00 * b11 - a02 * b08 + a03 * b07,
                  a32 * b02 - a30 * b05 - a33 * b01, a20 * b05 - a22 * b02 + a23 * b01);
    r[2] = float4(a10 * b10 - a11 * b08 + a13 * b06, a01 * b08 - a00 * b10 - a03 * b06,
                  a30 * b04 - a31 * b02 + a33 * b00, a21 * b02 - a20 * b04 - a23 * b00);
    r[3] = float4(a11 * b07 - a10 * b09 - a12 * b06, a00 * b09 - a01 * b07 + a02 * b06,
                  a31 * b01 - a30 * b03 - a32 * b00, a20 * b03 - a21 * b01 + a22 * b00);
    return r * k;
}
float3x3 inverse3(float3x3 m, out bool ok, out float det) {
    float3x3 c;
    c[0] = float3(m[1][1] * m[2][2] - m[1][2] * m[2][1], m[0][2] * m[2][1] - m[0][1] * m[2][2],
                  m[0][1] * m[1][2] - m[0][2] * m[1][1]);
    c[1] = float3(m[1][2] * m[2][0] - m[1][0] * m[2][2], m[0][0] * m[2][2] - m[0][2] * m[2][0],
                  m[0][2] * m[1][0] - m[0][0] * m[1][2]);
    c[2] = float3(m[1][0] * m[2][1] - m[1][1] * m[2][0], m[0][1] * m[2][0] - m[0][0] * m[2][1],
                  m[0][0] * m[1][1] - m[0][1] * m[1][0]);
    det = m[0][0] * c[0][0] + m[0][1] * c[1][0] + m[0][2] * c[2][0];
    ok = abs(det) > 1e-30 && det == det;
    return c * (ok ? 1 / det : 0);
}
bool affine(float4x4 m) { return m[0][3] == 0 && m[1][3] == 0 && m[2][3] == 0 && m[3][3] == 1; }
// inverse(V) x Vb, the frame before's view seen from this frame's: for affine views (rows x, y, z the 3x3 part A, row 4
// the translation t) as I + D with D = inverse(A) x (Ab - A) and the translation (tb - t) - t x D, so the two cameras'
// absolute translations (kilometres from the origin in floats) only meet in tb - t, exact for nearby cameras, and D
// is small. Otherwise the general inverse (`general`).
float4x4 relative_view(float4x4 V, float4x4 Vb, out bool ok, out float det, out bool general) {
    general = !(affine(V) && affine(Vb));
    if (general)
        return mul(inverse4(V, ok, det), Vb);
    float3x3 inv = inverse3((float3x3)V, ok, det);
    precise float3x3 D = mul(inv, (float3x3)Vb - (float3x3)V);
    precise float3 dt = Vb[3].xyz - V[3].xyz;
    precise float3 T = dt - mul(V[3].xyz, D);
    return float4x4(float4(1 + D[0][0], D[0][1], D[0][2], 0), float4(D[1][0], 1 + D[1][1], D[1][2], 0),
                    float4(D[2][0], D[2][1], 1 + D[2][2], 0), float4(T, 1));
}
struct VOut {
    float4 pos : SV_Position;
    nointerpolation float4 r0 : R0;
    nointerpolation float4 r1 : R1;
    nointerpolation float4 r2 : R2;
    nointerpolation float4 r3 : R3;
    nointerpolation float4 h0 : H0;
    nointerpolation float4 h1 : H1;
    nointerpolation float4 h2 : H2;
    nointerpolation float4 h3 : H3;
    nointerpolation float4 t0 : T0;
    nointerpolation float4 t1 : T1;
    nointerpolation float4 t2 : T2;
    nointerpolation float4 t3 : T3;
    // x: 1 this frame's view inverts (+2 by the general inverse: not affine), y: 1 its projection x post x shift does;
    // z, w: their determinants (the late probe reads them back).
    nointerpolation float4 info : I0;
};
VOut vs(uint id : SV_VertexID) {
    VOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    float4x4 V = now_at((uint)cam.x), P = now_at((uint)cam.y);
    float4x4 Vb = before_at((uint)cam.z), Pb = before_at((uint)cam.w);
    float4x4 S = float4x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, js.x, js.y, 0, 1);
    bool okP, okV, general;
    float detP, detV;
    // inverse(view x projection x post x shift) = inverse(projection x post x shift) x inverse(view).
    float4x4 invP = inverse4(mul(mul(P, postNow), S), okP, detP);
    float4x4 rel = relative_view(V, Vb, okV, detV, general);
    float4x4 before = mul(Pb, postBefore);
    float4x4 R = mul(mul(invP, rel), before);
    float4x4 R2 = mul(mul(invP, headRel), before);
    float4x4 T = mul(invP, headInv);
    o.r0 = R[0], o.r1 = R[1], o.r2 = R[2], o.r3 = R[3];
    o.h0 = R2[0], o.h1 = R2[1], o.h2 = R2[2], o.h3 = R2[3];
    o.t0 = T[0], o.t1 = T[1], o.t2 = T[2], o.t3 = T[3];
    o.info = float4((okV ? 1 : 0) + (general ? 2 : 0), okP ? 1 : 0, detV, detP);
    return o;
}
Out ps(VOut i) {
    bool valid = fmod(i.info.x, 2) > 0.5 && i.info.y > 0.5;
    return vectors(i.pos, float4x4(i.r0, i.r1, i.r2, i.r3), float4x4(i.h0, i.h1, i.h2, i.h3),
                   float4x4(i.t0, i.t1, i.t2, i.t3), valid);
}
// The late probe: the vertex shader's verdict into a 1x1 target, read back frames later without waiting.
float4 probe(VOut i) : SV_Target0 { return i.info; }
// The GPU cameras' precision self-test (vectors_volumes.h camera_self_test): this shader's own relative_view on two
// views 10 km out (postNow the view now, postBefore the one before); the relative translation, and 1 if it inverted.
float4 selftest(float4 pos : SV_Position) : SV_Target {
    bool ok, general;
    float det;
    float4x4 rel = relative_view(postNow, postBefore, ok, det, general);
    return float4(rel[3].xyz, ok && !general ? 1 : 0);
}
#else
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
Out ps(float4 pos : SV_Position) { return vectors(pos, R, R2, T, true); }
#endif
)";

// Moving volumes (SqvfrVectorsView::volumes), three passes after the world's vectors, compiled for Shader Model 5 (its
// bytecode marks `precise` operations for the driver's compiler; Shader Model 4's has no such mark):
//  - pair (256 x 1, once per pair of this call's volumes and its frame before's): each volume's partner in the frame
//    before (by index, or the nearest usable one of its group, one to one: mutual nearest), the distance it moved in
//    the world and why not;
//  - prep (per call, 257 x 14): per volume its object -> clip as drawn (K), clip -> object (C) and clip -> the frame
//    before's clip following the object (R), with its validity, world volume, distance and speed against the camera;
//    column 256 the view's head path (R2) and clip -> tracking (T) as the world's pass has them. The object in the
//    camera is formed as world x view with the translation t_world x A_view + t_view in two-float arithmetic, so the
//    kilometres of both translations cancel exactly before anything meets the projections; a view that isn't exactly
//    affine takes the general inverse (less precise far from the origin, counted), as the world's pass does; a world
//    matrix that isn't exactly affine is not paired (a rigid object's motion is affine; with kilometres of translation
//    a last column off by a float's rounding would move the object by centimetres);
//  - proxy (per call, one instanced draw): each valid volume's screen rectangle; the pixel shader takes the pixel's
//    point from the depth into the volume's object space, discards it outside the shape (or inside the head box,
//    unless the volume wins over it), writes the object's vector, and log2 of its world volume as the depth: the depth
//    test keeps the smallest volume;
//  - selftest (4 x 1, once per device): the two-float helpers and the GPU cameras' relative translation on values that
//    show reassociation or fused operations, read back late (vectors_volumes.h self_test).
// Registers: t0 depth, t1 prep, t2 shapes now, t3 shapes before, t4 matrices now, t5 matrices before, t6 pairing.
// kVolumeShader's cbuffer V (the D3D11 and D3D12 volume passes fill it alike).
struct VolConstants {
    float headRel[16], headInv[16], post[16], postBefore[16];
    float vHi[16], vLo[16], vbHi[16], vbLo[16], pNow[16], pBefore[16];
    float js[4], origin[4], head[4], boxMin[4], boxMax[4];
    float cam[4], camFlags[4];
    float counts[4], nowLayout[4], beforeLayout[4];
};
static_assert(sizeof(VolConstants) == 800, "the volume shader's constants as HLSL packs them");
constexpr unsigned kMaxVolumes = SQVFR_VECTORS_MAX_VOLUMES;
constexpr unsigned kPrepWidth = kMaxVolumes + 1, kPrepHeight = 14;
inline constexpr char kVolumeShader[] = R"(
cbuffer V : register(b0) {
    row_major float4x4 headRel;     // inverse(head view now) x head view before
    row_major float4x4 headInv;     // inverse(head view now)
    row_major float4x4 post;        // clip' = clip x post (GPU cameras; identity for numbers: folded into pNow)
    row_major float4x4 postBefore;
    row_major float4x4 vHi, vLo, vbHi, vbLo;  // numbers: this frame's and the frame before's view, as two floats
    row_major float4x4 pNow, pBefore;         // numbers: the projections (post folded in)
    float4 js;           // this frame's clip shift x, y; the view's width, height
    float4 origin;       // the view's top-left in the depth; z: the head's box on; w: the head's motion taken out
    float4 head;         // the eye's position in the tracking space
    float4 boxMin;
    float4 boxMax;
    float4 cam;          // GPU cameras: float4 indices of the view, projection, the frame before's view, projection
    float4 camFlags;     // x: 1 column-major
    float4 counts;       // x: volumes now, y: volumes before, z: 1 pair by nearest, w: the most units a frame (0: w of
                         // nowLayout times the volume's world radius)
    float4 nowLayout;    // x: float4s between two matrices, y: 1 a low float4x4 follows each (numbers), z: 1 column-major,
                         // w: the default move in the volume's radii
    float4 beforeLayout;
};
Texture2D<float> depthIn : register(t0);
Texture2D<float4> prepIn : register(t1);
Buffer<float4> shapesNow : register(t2);     // per volume: (shape, group low 16, group high 16, ok),
Buffer<float4> shapesBefore : register(t3);  // (centre, object volume), (extents, wins over the head box),
                                             // (axis, its matrix's index)
Buffer<float4> nowM : register(t4);
Buffer<float4> beforeM : register(t5);
Texture2D<float4> pairingIn : register(t6);  // (the pairing pass: the pass before's; prep: the pairing)
#define SH 5  // float4s per volume in the shapes; the fifth: (its parent's index or -1, its depth, 0, 0)

float3x3 inverse3(float3x3 m, out bool ok, out float det) {
    float3x3 c;
    c[0] = float3(m[1][1] * m[2][2] - m[1][2] * m[2][1], m[0][2] * m[2][1] - m[0][1] * m[2][2],
                  m[0][1] * m[1][2] - m[0][2] * m[1][1]);
    c[1] = float3(m[1][2] * m[2][0] - m[1][0] * m[2][2], m[0][0] * m[2][2] - m[0][2] * m[2][0],
                  m[0][2] * m[1][0] - m[0][0] * m[1][2]);
    c[2] = float3(m[1][0] * m[2][1] - m[1][1] * m[2][0], m[0][1] * m[2][0] - m[0][0] * m[2][1],
                  m[0][0] * m[1][1] - m[0][1] * m[1][0]);
    det = m[0][0] * c[0][0] + m[0][1] * c[1][0] + m[0][2] * c[2][0];
    ok = abs(det) > 1e-30 && det == det;
    return c * (ok ? 1 / det : 0);
}
float4x4 inverse4(float4x4 m, out bool ok, out float det) {
    float a00 = m[0][0], a01 = m[0][1], a02 = m[0][2], a03 = m[0][3];
    float a10 = m[1][0], a11 = m[1][1], a12 = m[1][2], a13 = m[1][3];
    float a20 = m[2][0], a21 = m[2][1], a22 = m[2][2], a23 = m[2][3];
    float a30 = m[3][0], a31 = m[3][1], a32 = m[3][2], a33 = m[3][3];
    float b00 = a00 * a11 - a01 * a10, b01 = a00 * a12 - a02 * a10, b02 = a00 * a13 - a03 * a10;
    float b03 = a01 * a12 - a02 * a11, b04 = a01 * a13 - a03 * a11, b05 = a02 * a13 - a03 * a12;
    float b06 = a20 * a31 - a21 * a30, b07 = a20 * a32 - a22 * a30, b08 = a20 * a33 - a23 * a30;
    float b09 = a21 * a32 - a22 * a31, b10 = a21 * a33 - a23 * a31, b11 = a22 * a33 - a23 * a32;
    det = b00 * b11 - b01 * b10 + b02 * b09 + b03 * b08 - b04 * b07 + b05 * b06;
    ok = abs(det) > 1e-30 && det == det;
    float k = ok ? 1 / det : 0;
    float4x4 r;
    r[0] = float4(a11 * b11 - a12 * b10 + a13 * b09, a02 * b10 - a01 * b11 - a03 * b09,
                  a31 * b05 - a32 * b04 + a33 * b03, a22 * b04 - a21 * b05 - a23 * b03);
    r[1] = float4(a12 * b08 - a10 * b11 - a13 * b07, a00 * b11 - a02 * b08 + a03 * b07,
                  a32 * b02 - a30 * b05 - a33 * b01, a20 * b05 - a22 * b02 + a23 * b01);
    r[2] = float4(a10 * b10 - a11 * b08 + a13 * b06, a01 * b08 - a00 * b10 - a03 * b06,
                  a30 * b04 - a31 * b02 + a33 * b00, a21 * b02 - a20 * b04 - a23 * b00);
    r[3] = float4(a11 * b07 - a10 * b09 - a12 * b06, a00 * b09 - a01 * b07 + a02 * b06,
                  a31 * b01 - a30 * b03 - a32 * b00, a20 * b03 - a21 * b01 + a22 * b00);
    return r * k;
}
float4x4 affine4(float3x3 a, float3 t) {
    return float4x4(float4(a[0], 0), float4(a[1], 0), float4(a[2], 0), float4(t, 1));
}
// A matrix as hi + lo floats (lo zero for floats from the GPU). Affine: its last column exactly (0, 0, 0, 1), the
// world pass's test (relative_view), so one view takes the same path in both passes.
struct M {
    float3x3 a, aLo;
    float3 t, tLo;
    float4x4 full;
    bool affine, zero;
};
M rows(float4x4 m, float4x4 lo) {
    M r;
    r.a = (float3x3)m, r.t = m[3].xyz;
    r.aLo = (float3x3)lo, r.tLo = lo[3].xyz;
    r.full = m;
    r.affine = m[0][3] == 0 && m[1][3] == 0 && m[2][3] == 0 && m[3][3] == 1;
    r.zero = !any(m[0]) && !any(m[1]) && !any(m[2]) && !any(m[3]);
    return r;
}
M load_m(Buffer<float4> b, uint i, float4 lay) {
    uint base = i * (uint)lay.x;
    float4x4 m = float4x4(b.Load(base), b.Load(base + 1), b.Load(base + 2), b.Load(base + 3));
    if (lay.z > 0) m = transpose(m);
    float4x4 lo = 0;
    if (lay.y > 0) lo = float4x4(b.Load(base + 4), b.Load(base + 5), b.Load(base + 6), b.Load(base + 7));
    return rows(m, lo);
}
// Volume k's world matrix (its matrix index in its shape's last float).
M volume_m(Buffer<float4> b, Buffer<float4> shapes, uint k, float4 lay) {
    return load_m(b, (uint)shapes.Load(k * SH + 3).w, lay);
}
// Error-free sum and product (Knuth, Dekker; `precise`: no reassociation, no fused multiply-add).
void two_sum(float a, float b, out float s, out float e) {
    precise float ss = a + b;
    precise float bb = ss - a;
    precise float ee = (a - (ss - bb)) + (b - bb);
    s = ss, e = ee;
}
void two_prod(float a, float b, out float p, out float e) {
    precise float pp = a * b;
    precise float ca = 4097.0 * a;
    precise float ah = ca - (ca - a);
    precise float al = a - ah;
    precise float cb = 4097.0 * b;
    precise float bh = cb - (cb - b);
    precise float bl = b - bh;
    precise float ee = ((ah * bh - pp) + ah * bl + al * bh) + al * bl;
    p = pp, e = ee;
}
// p x A + u, each as hi + lo: the large terms (kilometres from the origin) cancel exactly, the result keeps about a
// float of its own (small) size.
float3 affine_exact(float3 p, float3 pLo, float3x3 A, float3x3 ALo, float3 u, float3 uLo) {
    float3 r;
    [unroll] for (int j = 0; j < 3; ++j) {
        float s = u[j], e = uLo[j];
        [unroll] for (int k = 0; k < 3; ++k) {
            float pr, pe, se;
            two_prod(p[k], A[k][j], pr, pe);
            two_sum(s, pr, s, se);
            precise float c = (pe + se) + (pLo[k] * A[k][j] + p[k] * ALo[k][j]);
            precise float ee = e + c;
            e = ee;
        }
        precise float rr = s + e;
        r[j] = rr;
    }
    return r;
}
// Where a's centre ca is in the world minus where b's centre cb is (the translations subtracted first: exact for
// nearby objects however far out).
float3 apart(M a, float3 ca, M b, float3 cb) {
    return (mul(ca, a.a) - mul(cb, b.a)) + ((a.t - b.t) + (a.tLo - b.tLo));
}
bool same_group(float4 s, float4 o) { return s.y == o.y && s.z == o.z; }
bool invertible(float3x3 a) {
    bool ok;
    float det;
    inverse3(a, ok, det);
    return ok;
}
// A volume pairing can use: taken at the call, its matrix not all zero (a frame before's "none"), affine, invertible.
bool usable(float4 s0, M m) { return s0.w > 0.5 && !m.zero && m.affine && invertible(m.a); }
// The shape's bounding radius (vectors_volumes.h shape_radius) times the matrix's scale.
float world_radius(float4 s0, float3 e, M m) {
    float r = s0.x < 0.5 ? length(e) : s0.x < 1.5 ? max(e.x, max(e.y, e.z)) : s0.x < 2.5 ? e.x + e.y : length(e.xy);
    bool ok;
    float det;
    inverse3(m.a, ok, det);
    return r * pow(abs(det), 1.0 / 3.0);
}

// A point of volume m (its centre c) in its parent p's own space, in world units (the parent's scale kept): the
// translations subtracted first, so it holds however far out.
float3 in_parent(M m, float3 c, M p) {
    float3 d = mul(c, m.a) + ((m.t - p.t) + (m.tLo - p.tLo));
    bool ok;
    float det;
    float3x3 inv = inverse3(p.a, ok, det);
    return mul(d, inv) * pow(abs(det), 1.0 / 3.0);
}

// Pairing: one texel per volume: (the frame before's index or -1, units moved (a part with a parent: in the parent's
// space), why: 0 paired, 1 no frame before, 2 moved further than the move allows, 3 a matrix without an inverse or not
// affine, 4 skipped at the call, 5 no one-to-one pair, 6 beyond the count, 7 its parent has no pair, 8 not this pass's;
// the determinant of this frame's world matrix). By nearest, a pass per parent depth (beforeLayout.w the depth this
// pass pairs; pairingIn the pass before's, where the parents' pairs are).
float4 pair(float4 pos : SV_Position) : SV_Target {
    uint i = (uint)pos.x, n = (uint)counts.x, nb = (uint)counts.y, passNo = (uint)beforeLayout.w;
    if (i >= n) return float4(-1, 0, 6, 0);
    float4 s0 = shapesNow.Load(i * SH), s4 = shapesNow.Load(i * SH + 4);
    bool nearest = counts.z > 0.5;
    if (nearest && (uint)s4.y != passNo) return (uint)s4.y < passNo ? pairingIn.Load(int3(i, 0, 0)) : float4(-1, 0, 8, 0);
    if (s0.w < 0.5) return float4(-1, 0, 4, 0);
    M a = volume_m(nowM, shapesNow, i, nowLayout);
    bool okA;
    float detA;
    inverse3(a.a, okA, detA);
    float3 ca = shapesNow.Load(i * SH + 1).xyz;
    if (!usable(s0, a)) return float4(-1, 0, 3, detA);
    int j = -1;
    float best = 3.0e38;
    if (!nearest) {
        if (i < nb && shapesBefore.Load(i * SH).w > 0.5) {
            j = (int)i;
            best = length(apart(a, ca, volume_m(beforeM, shapesBefore, i, beforeLayout),
                                shapesBefore.Load(i * SH + 1).xyz));
        }
    } else if (s4.x < 0) {
        [loop] for (uint k = 0; k < nb; ++k) {
            float4 o = shapesBefore.Load(k * SH);
            if (!same_group(s0, o) || shapesBefore.Load(k * SH + 4).x >= 0) continue;  // (roots pair with roots)
            M b = volume_m(beforeM, shapesBefore, k, beforeLayout);
            if (!usable(o, b)) continue;
            float d = length(apart(a, ca, b, shapesBefore.Load(k * SH + 1).xyz));
            if (d < best) best = d, j = (int)k;
        }
        if (j >= 0) {  // one to one: this volume must be its partner's nearest usable one of this frame in the group
            M b = volume_m(beforeM, shapesBefore, (uint)j, beforeLayout);
            float3 cb = shapesBefore.Load((uint)j * SH + 1).xyz;
            [loop] for (uint k = 0; k < n; ++k) {
                float4 o = shapesNow.Load(k * SH);
                if (k == i || !same_group(s0, o) || shapesNow.Load(k * SH + 4).x >= 0) continue;
                M c = volume_m(nowM, shapesNow, k, nowLayout);
                if (!usable(o, c)) continue;
                float d = length(apart(c, shapesNow.Load(k * SH + 1).xyz, b, cb));
                if (d < best || (d == best && k < i)) return float4(-1, best, 5, detA);
            }
        }
    } else {  // a part: among the parts of the parent's pair, by nearest place in the parent's space
        uint parent = (uint)s4.x;
        float4 pp = pairingIn.Load(int3(parent, 0, 0));
        if (pp.z != 0 || pp.x < 0) return float4(-1, 0, 7, detA);
        uint parentWas = (uint)pp.x;
        M mp = volume_m(nowM, shapesNow, parent, nowLayout), mpb = volume_m(beforeM, shapesBefore, parentWas, beforeLayout);
        float3 qi = in_parent(a, ca, mp);
        [loop] for (uint k = 0; k < nb; ++k) {
            float4 o = shapesBefore.Load(k * SH);
            if (!same_group(s0, o) || shapesBefore.Load(k * SH + 4).x != (float)parentWas) continue;
            M b = volume_m(beforeM, shapesBefore, k, beforeLayout);
            if (!usable(o, b)) continue;
            float d = length(in_parent(b, shapesBefore.Load(k * SH + 1).xyz, mpb) - qi);
            if (d < best) best = d, j = (int)k;
        }
        if (j >= 0) {  // one to one among the parent's parts of this frame
            float3 qj = in_parent(volume_m(beforeM, shapesBefore, (uint)j, beforeLayout),
                                  shapesBefore.Load((uint)j * SH + 1).xyz, mpb);
            [loop] for (uint k = 0; k < n; ++k) {
                float4 o = shapesNow.Load(k * SH);
                if (k == i || !same_group(s0, o) || shapesNow.Load(k * SH + 4).x != (float)parent) continue;
                M c = volume_m(nowM, shapesNow, k, nowLayout);
                if (!usable(o, c)) continue;
                float d = length(in_parent(c, shapesNow.Load(k * SH + 1).xyz, mp) - qj);
                if (d < best || (d == best && k < i)) return float4(-1, best, 5, detA);
            }
        }
    }
    if (j < 0) return float4(-1, 0, 1, detA);
    M b = volume_m(beforeM, shapesBefore, (uint)j, beforeLayout);
    if (b.zero) return float4(-1, 0, 1, detA);
    if (!usable(shapesBefore.Load((uint)j * SH), b)) return float4(-1, 0, 3, detA);
    float limit = counts.w > 0 ? counts.w : nowLayout.w * world_radius(s0, shapesNow.Load(i * SH + 2).xyz, a);
    if (!(best <= limit)) return float4(-1, best, 2, detA);
    return float4(j, best, 0, detA);
}
)"
                                 R"(
#ifdef GPU_CAMERA
cbuffer Now : register(b1) { float4 camNow[1024]; };
cbuffer Before : register(b2) { float4 camBefore[1024]; };
float4x4 stored(float4 a, float4 b, float4 c, float4 d) {
    float4x4 m = float4x4(a, b, c, d);
    return camFlags.x > 0 ? transpose(m) : m;
}
float4x4 now_at(uint i) { return stored(camNow[i], camNow[i + 1], camNow[i + 2], camNow[i + 3]); }
float4x4 before_at(uint i) { return stored(camBefore[i], camBefore[i + 1], camBefore[i + 2], camBefore[i + 3]); }
#endif
// Prep: rows 0-3 K (object -> clip as drawn), 4-7 C (clip -> object), 8-11 R (clip with its depth re-based at dc ->
// the frame before's clip through the object), 12 (1 valid, 2 valid through the general inverse, 0 no partner, -1 a
// matrix or camera that can't be used; the world volume; units from the camera; units a frame against the camera, -1
// without a partner), 13 (dc: the volume centre's depth). Column 256: rows 0-3 R2, 4-7 T, 8 (1 the projection
// inverts).
float4 prep(float4 pos : SV_Position) : SV_Target {
    uint col = (uint)pos.x, row = (uint)pos.y;
#ifdef GPU_CAMERA
    M V = rows(now_at((uint)cam.x), (float4x4)0), Vb = rows(before_at((uint)cam.z), (float4x4)0);
    float4x4 P = now_at((uint)cam.y), Pb = before_at((uint)cam.w);
#else
    M V = rows(vHi, vLo), Vb = rows(vbHi, vbLo);
    float4x4 P = pNow, Pb = pBefore;
#endif
    float4x4 S = float4x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, js.x, js.y, 0, 1);
    bool okP;
    float detP;
    float4x4 drawn = mul(mul(P, post), S);
    float4x4 invP = inverse4(drawn, okP, detP);
    float4x4 before = mul(Pb, postBefore);
    if (col >= 256) {
        if (row >= 8) return float4(okP ? 1 : 0, detP, 0, 0);
        float4x4 m = row < 4 ? mul(mul(invP, headRel), before) : mul(invP, headInv);
        return m[row & 3];
    }
    if (col >= (uint)counts.x) return 0;
    float4 pr = pairingIn.Load(int3(col, 0, 0));
    int j = (int)pr.x;
    M mn = volume_m(nowM, shapesNow, col, nowLayout);
    M mb = volume_m(beforeM, shapesBefore, j >= 0 ? (uint)j : 0, beforeLayout);
    // The object in the camera this frame (On) and in the frame before (Ob), and On's inverse.
    bool precisePath = V.affine && Vb.affine && mn.affine && mb.affine;
    float4x4 On, Ob, invOn;
    bool okR;
    float detR;
    if (precisePath) {
        float3x3 Rn = mul(mn.a, V.a), Rb = mul(mb.a, Vb.a);
        float3 tn = affine_exact(mn.t, mn.tLo, V.a, V.aLo, V.t, V.tLo);
        float3 tb = affine_exact(mb.t, mb.tLo, Vb.a, Vb.aLo, Vb.t, Vb.tLo);
        float3x3 Rni = inverse3(Rn, okR, detR);
        On = affine4(Rn, tn), Ob = affine4(Rb, tb), invOn = affine4(Rni, -mul(tn, Rni));
    } else {
        On = mul(mn.full, V.full), Ob = mul(mb.full, Vb.full);
        invOn = inverse4(On, okR, detR);
    }
    bool okUse = okP && okR;
    bool valid = okUse && pr.z == 0 && j >= 0;
    float4 s1 = shapesNow.Load(col * SH + 1);
    if (row == 12) {
        bool okM;
        float detM;
        inverse3(mn.a, okM, detM);
        float4 cn = mul(float4(s1.xyz, 1), On), cb = mul(float4(s1.xyz, 1), Ob);
        float3 vn = cn.xyz / cn.w, vb = cb.xyz / cb.w;
        return float4(valid ? (precisePath ? 1 : 2) : okUse ? 0 : -1, s1.w * abs(detM), length(vn),
                      j >= 0 ? length(vb - vn) : -1);
    }
    // R takes the pixel's clip with its depth re-based at the volume's centre (z - dc w): under ordinary depth near 1
    // a pixel's d x row 2 + row 3 cancels to a fraction of either, and a spinning object turns that error into pixels;
    // d - dc is exact (Sterbenz) and the re-based inverse has no such cancellation.
    float4 qc = mul(float4(s1.xyz, 1), mul(On, drawn));
    float dc = qc.w > 1e-6 ? qc.z / qc.w : 0;
    if (row >= 13) return float4(dc, 0, 0, 0);
    float4x4 m;
    if (row < 4) {
        m = mul(On, drawn);
    } else if (row < 8) {
        m = mul(invP, invOn);
    } else {
        float4x4 D = float4x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, -dc, 1);
        bool okD;
        float detD;
        float4x4 invPD = inverse4(mul(drawn, D), okD, detD);
        float4x4 W;
        if (precisePath) {
            float3x3 Wr = mul((float3x3)invOn, (float3x3)Ob);
            W = affine4(Wr, Ob[3].xyz - mul(On[3].xyz, Wr));
        } else {
            W = mul(invOn, Ob);
        }
        m = mul(mul(invPD, W), before);
    }
    return m[row & 3];
}

float2 to_before(float4 b, float2 ndc) {
    return b.w > 1e-6 ? (b.xy / b.w - (ndc - js.xy)) * float2(0.5 * js.z, -0.5 * js.w) : float2(0, 0);
}
float4x4 prep_at(uint col, uint row) {
    return float4x4(prepIn.Load(int3(col, row, 0)), prepIn.Load(int3(col, row + 1, 0)),
                    prepIn.Load(int3(col, row + 2, 0)), prepIn.Load(int3(col, row + 3, 0)));
}
struct PV {
    float4 pos : SV_Position;
    nointerpolation uint id : ID;
};
// A volume's screen rectangle (its shape's bounds in its own space through K, 2 pixels wider each way; the whole view
// when a corner is behind the camera, nothing when all are); nothing for a volume that isn't valid.
PV proxy_vs(uint v : SV_VertexID, uint i : SV_InstanceID) {
    PV o;
    o.id = i;
    o.pos = float4(2, 2, 0.5, 1);
    if (i >= (uint)counts.x || prepIn.Load(int3(i, 12, 0)).x < 0.5) return o;
    float4x4 K = prep_at(i, 0);
    float4 s0 = shapesNow.Load(i * SH);
    float3 c = shapesNow.Load(i * SH + 1).xyz, e = shapesNow.Load(i * SH + 2).xyz, ax = shapesNow.Load(i * SH + 3).xyz;
    float3 hb = s0.x >= 1.5 ? abs(ax) * e.y + e.x : e;
    float2 lo = 1e30, hi = -1e30;
    uint behind = 0;
    [unroll] for (uint k = 0; k < 8; ++k) {
        float3 sgn = float3((k & 1) ? 1 : -1, (k & 2) ? 1 : -1, (k & 4) ? 1 : -1);
        float4 q = mul(float4(c + sgn * hb, 1), K);
        if (q.w <= 1e-6) {
            ++behind;
        } else {
            lo = min(lo, q.xy / q.w), hi = max(hi, q.xy / q.w);
        }
    }
    if (behind == 8) return o;
    if (behind > 0) {
        lo = -1, hi = 1;
    } else {
        lo -= 4.0 / js.zw, hi += 4.0 / js.zw;
    }
    lo = max(lo, -1), hi = min(hi, 1);
    if (any(lo >= hi)) return o;
    o.pos = float4((v & 1) ? hi.x : lo.x, (v & 2) ? lo.y : hi.y, 0.5, 1);
    return o;
}
struct PO {
    float2 motion : SV_Target0;
    float depth : SV_Depth;
};
PO proxy_ps(PV i) {
    int2 p = int2(i.pos.xy) + int2(origin.xy);
    float d = depthIn.Load(int3(p, 0));
    float2 ndc = float2(i.pos.x / js.z * 2 - 1, 1 - i.pos.y / js.w * 2);
    float4 c = float4(ndc, d, 1);
    float4 q = mul(c, prep_at(i.id, 4));
    if (!(abs(q.w) > 1e-20)) discard;
    float4 s0 = shapesNow.Load(i.id * SH), s2 = shapesNow.Load(i.id * SH + 2);
    float3 x = q.xyz / q.w - shapesNow.Load(i.id * SH + 1).xyz, e = s2.xyz, ax = shapesNow.Load(i.id * SH + 3).xyz;
    bool inside;
    if (s0.x < 0.5) {
        inside = all(abs(x) <= e);
    } else if (s0.x < 1.5) {
        float3 u = x / e;
        inside = dot(u, u) <= 1;
    } else {
        float t = dot(x, ax);
        float3 r = x - (s0.x < 2.5 ? clamp(t, -e.y, e.y) : t) * ax;
        inside = dot(r, r) <= e.x * e.x && (s0.x < 2.5 || abs(t) <= e.y);
    }
    if (!inside) discard;
    if (origin.z > 0 && s2.w < 0.5) {  // the head box wins over this volume
        float4 h = mul(c, prep_at(256, 4));
        if (abs(h.w) > 1e-9) {
            float3 rel = h.xyz / h.w - head.xyz;
            if (all(rel > boxMin.xyz) && all(rel < boxMax.xyz)) discard;
        }
    }
    float dc = prepIn.Load(int3(i.id, 13, 0)).x;
    float2 v = to_before(mul(float4(ndc, d - dc, 1), prep_at(i.id, 8)), ndc);
    if (origin.w > 0) v -= to_before(mul(c, prep_at(256, 0)), ndc);
    float m = prepIn.Load(int3(i.id, 12, 0)).y;
    PO o;
    o.motion = v;
    // log2 of the world volume over 2^-20 to 2^40 cubic units (vectors_volumes.h size_depth): precision relative to
    // the size, whatever the unit.
    o.depth = saturate((log2(max(m, 1e-30)) + 20) / 61) * 0.99999;
    return o;
}

// The volumes' precision self-test (vectors_volumes.h self_test): x 0 the shader's own two_sum and two_prod, 1 its
// affine_exact on a point 10 km out.
float4 selftest(float4 pos : SV_Position) : SV_Target {
    uint x = (uint)pos.x;
    if (x == 0) {
        float s, e, p, pe;
        two_sum(headRel[0].x, headRel[0].y, s, e);
        two_prod(headRel[0].z, headRel[0].w, p, pe);
        return float4(s, e, p, pe);
    }
    if (x == 1)
        return float4(affine_exact(headInv[3].xyz, 0, (float3x3)headInv, (float3x3)0, post[0].xyz, post[1].xyz), 0);
    return 0;
}
)";

}  // namespace vectors_impl

}  // namespace simqvfr::vectors
