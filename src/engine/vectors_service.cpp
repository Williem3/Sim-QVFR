#include "vectors_service.h"
#include "d3d12_vectors.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../log.h"
#include "../mod_api/mod.hpp"
#include "context_hooks.h"
#include "d3d11_state.h"
#include "vectors_math.h"
#include "vectors_volumes.h"

namespace simqvfr::vectors {

namespace {

using Microsoft::WRL::ComPtr;

// One full-screen triangle; each pixel's depth read from the mod's texture at the view's rect and its vector made as
// the DLSS views module's vectors shader makes it (dlss_views_shaders.h kVectorsShader: through this frame's clip as
// drawn, into the frame before's without jitter, less where the pixel is now without jitter), plus the head's box and
// removal. GPU_CAMERA: the cameras are read from constant buffers on the GPU and the three matrices made in the vertex
// shader (once a vertex, three a draw; no extra pass or resource), handed down uninterpolated. The world's path is made
// camera-relative there (inverse(view) x view before first, then the projections), so the large world translations
// cancel before they meet the projections.
constexpr char kShader[] = R"(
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

struct Constants {
    float r[16], r2[16], t[16];
    float js[4], origin[4], head[4], boxMin[4], boxMax[4];
};
static_assert(sizeof(Constants) % 16 == 0, "a constant buffer is whole float4s");
// The GPU cameras' constants (kShader with GPU_CAMERA).
struct GpuConstants {
    float post[16], postBefore[16], headRel[16], headInv[16];
    float cam[4], camFlags[4];
    float js[4], origin[4], head[4], boxMin[4], boxMax[4];
};
static_assert(sizeof(GpuConstants) % 16 == 0, "a constant buffer is whole float4s");
// The most of a camera buffer the core copies a call (up to 8 views and purposes a frame: 128 KB at most).
constexpr unsigned kCameraBufferMax = 16384;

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
constexpr char kVolumeShader[] = R"(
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
// The tests hold the GPU shaders' compile back to see a call refused before it is done (gpu_shaders_hold).
std::atomic<bool> holdCompile{false};

// What a head option did this call.
// kStill: the box applied with the head taken as still (no pose for the frame before); kNoBefore: the head's motion
// left in for the same reason. Both pass at the next consecutive frame, so the state line doesn't count them a change.
enum Option { kNotAsked = 0, kApplied, kNoPose, kNoBefore, kShape, kViewSpace, kStill, kShapeBefore, kNoForward };
int settled(int o) {
    return o == kNoBefore || o == kStill ? kApplied : o;
}
const char* option_text(int o) {
    switch (o) {
        case kNotAsked:
            return "not asked";
        case kApplied:
            return "applied";
        case kNoPose:
            return "asked, no located eye pose yet (off)";
        case kNoBefore:
            return "asked, no pose for this view's frame before (its first call, after a gap, or out of step): off "
                   "this frame";
        case kShape:
            return "asked, the projection isn't w = z or w = -z (off)";
        case kViewSpace:
            return "asked, the game locates its views only in a head-locked (VIEW) space: no head motion known (off)";
        case kStill:
            return "applied, the head taken as still this frame (no pose for its frame before: its first call, after "
                   "a gap, or out of step)";
        case kShapeBefore:
            return "asked, the frame before's projection isn't w = z or w = -z like this frame's (a view x projection "
                   "handed over as viewMatrixBefore?): off";
        case kNoForward:
            return "asked, cameras on the GPU without projectionForward (+1 for w = z, -1 for w = -z): off";
        default:
            return "?";
    }
}

// What a view and purpose's lines last said (a change logs again).
struct Said {
    unsigned w = 0, h = 0, depthW = 0, depthH = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int box = -1, removed = -1;  // the head's options: an Option below
    bool gpu = false;            // cameras on the GPU
    unsigned viewOffset = 0, projectionOffset = 0, layout = 0;
    bool operator==(const Said& o) const {
        return w == o.w && h == o.h && depthW == o.depthW && depthH == o.depthH && format == o.format &&
               settled(box) == settled(o.box) && settled(removed) == settled(o.removed) && gpu == o.gpu &&
               viewOffset == o.viewOffset && projectionOffset == o.projectionOffset && layout == o.layout;
    }
};

struct VolumeSet;

struct Slot {
    ComPtr<ID3D11Texture2D> motion, depth;
    ComPtr<ID3D11RenderTargetView> motionRtv, depthRtv;
    ComPtr<ID3D11ShaderResourceView> motionSrv, depthSrv;
    unsigned w = 0, h = 0;
    bool said = false;
    Said last;
    std::string refusal;  // the last refusal's reason (a new one logs again)
    unsigned long long refusals = 0, calls = 0;
    // The frame (the core's xrEndFrame count) of the last call, the head view at it (the next frame's frame before's)
    // and the frame before's it used (a second call in the same frame uses it again), with the projection's shape.
    bool called = false;
    unsigned long long frame = 0, gaps = 0;
    unsigned long long serial = 0, outOfStep = 0;  // the pose sample at the last call; calls out of step counted
    bool focusAloneSaid = false;                   // a focus view with no call of its eye in the pose sample: said once
    // Cameras on the GPU: the core's own copies of the camera buffer (default usage, never mapped), taken at the
    // calls: `now` this call's, `before` the one this call used as the frame before's (-1: this frame's own).
    // All kCameraBufferMax bytes, the size the shader declares (a game buffer is copied into the start of one): [0-2]
    // the copies of `cameraBuffer`, [3] this call's copy of a `cameraBufferBefore` handed over.
    ComPtr<ID3D11Buffer> cameras[4];
    int cameraNow = -1, cameraBefore = -1;
    bool gpuFirstSaid = false;  // the first call without a frame before's camera: said once
    // The late probe: the vertex shader's verdict on the cameras (do they invert?) in a 1x1 target, copied to
    // `probeRead` and read back with DO_NOT_WAIT at a later call; asked at the first GPU call and at each change of the
    // buffer's size, offsets or layout (and every 90 calls with vectors_service_log).
    ComPtr<ID3D11Texture2D> probeTarget, probeRead;
    ComPtr<ID3D11RenderTargetView> probeRtv;
    bool probePending = false, probeAsked = false;
    unsigned probeBytes = 0, probeView = 0, probeProjection = 0, probeLayout = 0;
    dlss::M4 headAtLast = dlss::identity(), beforeAtLast = dlss::identity();
    bool headAtLastValid = false, beforeAtLastValid = false;
    double headZSign = 0;
    // Moving volumes: this view's prep (kPrepWidth x kPrepHeight); the late probe's read-back (256 x 2: the pairing row
    // and this view's validity row of one call) with what it was copied from; what the lines last said.
    ComPtr<ID3D11Texture2D> prep, volRead;
    ComPtr<ID3D11RenderTargetView> prepRtv;
    ComPtr<ID3D11ShaderResourceView> prepSrv;
    bool volPending = false;
    unsigned long long volCopiedAt = 0, volProbes = 0;
    unsigned volProbeCount = 0;
    float volProbeMaxMove = 0;
    uint32_t volProbeGroups[8] = {};
    std::map<std::string, unsigned long long> volSaid;  // per issue key: how many (said at 1 and every 1000th)
    std::string volForm, volProbeKey, volProbeForm;
    int latePaired = -1, lateJumped = -1, lateUnpaired = -1, lateNoInverse = -1, lateGeneral = -1, lateParent = -1;
    std::vector<char> volProbeParent;  // per volume of the read-back: it has a parent
    unsigned long long lateAt = 0, volLoggedAt = 0;
    // The core's own frame before for this view and purpose: the set its last call drew with (the next frame's frame
    // before), the one that call paired with (a second call with the same input in the frame pairs with it again), and
    // that call's input.
    std::shared_ptr<VolumeSet> volNow, volBefore;
    uint64_t volSig = 0;
};

// What one set was paired with: the frame before's set (by address and generation: no ownership, so sets never chain)
// or the frame before handed with the set itself; the pairing texture (256 x 1).
struct Pairing {
    const VolumeSet* before = nullptr;
    unsigned long long beforeGeneration = 0;
    int mode = 0;  // 0 no frame before, 1 handed with the set, 2 `before`
    bool nearest = false;
    float maxMove = 0;
    ComPtr<ID3D11Texture2D> texture, spare;  // spare: the passes by nearest ping-pong between the two
    ComPtr<ID3D11RenderTargetView> rtv, spareRtv;
    ComPtr<ID3D11ShaderResourceView> srv, spareSrv;
};

// One call's volumes as the shaders take them (vectors_volumes.h has the CPU side): shared by the calls of a frame
// (and pose sample) that hand the same input, kept by a view and purpose as its next frame's frame before.
struct VolumeSet {
    unsigned long long generation = 0;  // (each reuse: pairings naming an older one no longer match)
    unsigned long long frame = 0, serial = 0;
    uint64_t sig = 0;
    unsigned count = 0, matrixCount = 0;
    int maxDepth = 0;  // the deepest parent chain (the pairing's passes by nearest: one more)
    std::vector<VolumeRecord> records;
    float layout[4] = {};                           // float4s between two matrices, 1 hi + lo, 1 column-major
    ComPtr<ID3D11Buffer> matrices, handed, shapes;  // handed: the mod's frame before's (copied or uploaded)
    ComPtr<ID3D11ShaderResourceView> matricesSrv, handedSrv, shapesSrv;
    unsigned matricesBytes = 0, handedBytes = 0;
    bool beforeHanded = false;
    std::vector<Pairing> pairings;
};

// The volumes' bytecode (device-independent, Shader Model 5), compiled once a process off the render thread.
struct VolBlobs {
    ComPtr<ID3DBlob> pair, prep, prepGpu, proxyVs, proxyPs, selftest;
    std::string errors;
    unsigned long long ms = 0;
};

// A depth target for the proxy pass: D3D11 binds a depth view only with render targets of the same size, so one per
// view size in use (an eye's and a focus view's).
struct VolDepth {
    unsigned w = 0, h = 0;
    unsigned long long used = 0;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11DepthStencilView> dsv;
};

// An eye's head view and view matrix at its last call in this pose sample (a focus view of the same frame follows it).
struct EyeCall {
    unsigned long long serial = 0;
    bool valid = false;
    double zSign = 0;
    dlss::M4 head = dlss::identity(), view = dlss::identity();
};

struct Pose {
    double q[4] = {0, 0, 0, 1}, t[3] = {};
    bool valid = false;
    bool headLocked = false;  // located in a VIEW space: the head's motion isn't in it
};

// The GPU cameras' shader bytecode (device-independent), compiled once a process off the render thread.
struct GpuBlobs {
    ComPtr<ID3DBlob> vs, ps, probe, selftest;
    std::string errors;
    unsigned long long ms = 0;
};

struct State {
    std::mutex mutex;  // the render thread's calls and the session's end
    std::mutex compileMutex;
    std::shared_future<GpuBlobs> gpuBlobs;  // valid once started
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11VertexShader> vs, vsGpu;
    ComPtr<ID3D11PixelShader> ps, psGpu, psProbe, psCamSelf;
    // The GPU cameras' precision self-test (once per device): its 1x1 target, the read-back and its state (0 not run,
    // 1 drawn, 2 said).
    ComPtr<ID3D11Texture2D> camSelfTarget, camSelfRead;
    ComPtr<ID3D11RenderTargetView> camSelfRtv;
    int camSelfState = 0;
    ComPtr<ID3D11Buffer> constants, gpuConstants;
    ComPtr<ID3D11RasterizerState> raster;
    bool shadersFailed = false, gpuShadersFailed = false;
    Slot slots[4][2];
    EyeCall eyes[2];
    std::mutex poseMutex;  // the locate thread's poses
    Pose pose[2];
    unsigned long long poseSerial = 0;
    unsigned long long sceneTick = 0;  // GetTickCount64 at the last pose in a scene space (0: none)
    std::atomic<unsigned long long> frames{0};
    std::atomic<bool> verbose{false};
    // Moving volumes: the shaders (compiled like the GPU cameras', on a thread of their own), their constants, the
    // depth test that keeps the smallest volume (a depth target per view size), the sets (a pool, reused once no view
    // and purpose holds them; `current` those made in this frame and pose sample, for sharing) and the self-test.
    std::shared_future<VolBlobs> volBlobs;
    ComPtr<ID3D11VertexShader> vsProxy;
    ComPtr<ID3D11PixelShader> psPair, psPrep, psPrepGpu, psProxy, psSelf;
    bool volShadersFailed = false;
    ComPtr<ID3D11Buffer> volConstants;
    ComPtr<ID3D11DepthStencilState> volDepthState;
    std::vector<VolDepth> volDepths;
    std::vector<std::shared_ptr<VolumeSet>> pool, current;
    unsigned long long currentFrame = ~0ull, currentSerial = 0, generations = 0, depthUses = 0;
    ComPtr<ID3D11Texture2D> selfTarget, selfRead;
    ComPtr<ID3D11RenderTargetView> selfRtv;
    int selfState = 0;  // 0 not run, 1 drawn (read back later), 2 said
    CallCost cost;
};

State& st() {
    static State* s = new State;  // never destroyed: no D3D release in the process's exit order
    return *s;
}

const char* purpose_text(int purpose) {
    return purpose == SQVFR_VECTORS_FRAMEGEN   ? "frame generation"
           : purpose == SQVFR_VECTORS_UPSCALER ? "upscaler"
                                               : "?";
}

const char* format_text(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
            return "R32_TYPELESS";
        case DXGI_FORMAT_R32_FLOAT:
            return "R32_FLOAT";
        case DXGI_FORMAT_D32_FLOAT:
            return "D32_FLOAT";
        case DXGI_FORMAT_R24G8_TYPELESS:
            return "R24G8_TYPELESS";
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return "D24_UNORM_S8_UINT";
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return "R32G8X24_TYPELESS";
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return "D32_FLOAT_S8X24_UINT";
        case DXGI_FORMAT_R16_TYPELESS:
            return "R16_TYPELESS";
        case DXGI_FORMAT_D16_UNORM:
            return "D16_UNORM";
        default:
            return nullptr;
    }
}

// The shader view format a readable depth takes; UNKNOWN for one the service doesn't read.
DXGI_FORMAT depth_view_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

bool finite(const double* v, int n) {
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(v[i])) return false;
    return true;
}

dlss::M4 m4(const double (&m)[16]) {
    dlss::M4 r;
    for (int i = 0; i < 16; ++i) r[i] = m[i];
    return r;
}

// A post-projection as handed over: all zero reads as identity.
dlss::M4 post_of(const double (&m)[16]) {
    for (double v : m)
        if (v != 0) return m4(m);
    return dlss::identity();
}

// A camera buffer as the GPU path takes it, or why not ("" when it can).
std::string camera_buffer_problem(void* p, const char* which, uint32_t viewOffset, uint32_t projectionOffset,
                                  ComPtr<ID3D11Buffer>& out, D3D11_BUFFER_DESC& desc) {
    char why[256];
    if (FAILED(static_cast<IUnknown*>(p)->QueryInterface(IID_PPV_ARGS(&out)))) {
        std::snprintf(why, sizeof(why), "the %s isn't an ID3D11Buffer", which);
        return why;
    }
    out->GetDesc(&desc);
    if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
        std::snprintf(why, sizeof(why), "the %s isn't a constant buffer (bind flags 0x%x)", which, desc.BindFlags);
        return why;
    }
    if (desc.ByteWidth > kCameraBufferMax) {
        std::snprintf(why, sizeof(why), "the %s is %u bytes (the core copies at most %u bytes a call)", which,
                      desc.ByteWidth, kCameraBufferMax);
        return why;
    }
    if (viewOffset % 16 || projectionOffset % 16 || static_cast<unsigned long long>(viewOffset) + 64 > desc.ByteWidth ||
        static_cast<unsigned long long>(projectionOffset) + 64 > desc.ByteWidth) {
        std::snprintf(why, sizeof(why),
                      "the %s's view offset %u or projection offset %u isn't inside its %u bytes (each a 64-byte "
                      "matrix at a multiple of 16)",
                      which, viewOffset, projectionOffset, desc.ByteWidth);
        return why;
    }
    return "";
}

void to_floats(const dlss::M4& m, float (&out)[16]) {
    for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(m[i]);
}

// The refusal line, once per view and purpose for each new reason (and every 1000th of the same).
void refuse(const char* mod, int view, int purpose, Slot* slot, const std::string& why) {
    if (slot) {
        ++slot->refusals;
        if (slot->refusal == why && slot->refusals % 1000 != 0) return;
        slot->refusal = why;
        logf("vectors: %s: view %d (%s): refused: %s (%llu refused so far)", mod, view, purpose_text(purpose),
             why.c_str(), slot->refusals);
        return;
    }
    static std::atomic<int> lines{0};  // no slot to keep it in (a view or purpose out of range): a few lines
    if (lines.fetch_add(1) < 16)
        logf("vectors: %s: view %d (%s): refused: %s", mod, view, purpose_text(purpose), why.c_str());
}

// The volumes' device objects let go (another device, the session's end); the compiled bytecode stays.
void reset_volumes(State& s) {
    s.vsProxy.Reset(), s.psPair.Reset(), s.psPrep.Reset(), s.psPrepGpu.Reset(), s.psProxy.Reset(), s.psSelf.Reset();
    s.volShadersFailed = false;
    s.volConstants.Reset(), s.volDepthState.Reset();
    s.volDepths.clear();
    s.pool.clear(), s.current.clear();
    s.currentFrame = ~0ull, s.currentSerial = 0;
    s.selfTarget.Reset(), s.selfRead.Reset(), s.selfRtv.Reset();
    s.selfState = 0;
}

bool ensure_device(State& s, ID3D11Device* device) {
    if (s.device.Get() == device) return s.vs && s.ps && s.constants && s.gpuConstants && s.raster;
    // Another device (a game that made its device again): everything of the old one let go.
    reset_volumes(s);
    for (auto& view : s.slots)
        for (Slot& slot : view) slot = Slot();
    for (EyeCall& e : s.eyes) e = EyeCall();
    s.psCamSelf.Reset(), s.camSelfTarget.Reset(), s.camSelfRtv.Reset(), s.camSelfRead.Reset(), s.camSelfState = 0;
    s.vs.Reset(), s.ps.Reset(), s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset(), s.constants.Reset(),
        s.gpuConstants.Reset();
    s.raster.Reset();
    s.device = device;
    s.shadersFailed = s.gpuShadersFailed = false;
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", nullptr, nullptr, "vs", "vs_4_0", flags, 0,
                          &vsCode, &errors)) ||
        FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", nullptr, nullptr, "ps", "ps_4_0", flags, 0,
                          &psCode, &errors)) ||
        FAILED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &s.vs)) ||
        FAILED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &s.ps))) {
        s.shadersFailed = true;
        logf("vectors: the service's shaders couldn't be made on this device%s%s", errors ? ": " : "",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Constants);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    D3D11_BUFFER_DESC gd = bd;
    gd.ByteWidth = sizeof(GpuConstants);
    if (FAILED(device->CreateBuffer(&bd, nullptr, &s.constants)) ||
        FAILED(device->CreateBuffer(&gd, nullptr, &s.gpuConstants)) ||
        FAILED(device->CreateRasterizerState(&rd, &s.raster))) {
        logf("vectors: the service's constant buffers or rasterizer state couldn't be made");
        s.psCamSelf.Reset(), s.camSelfTarget.Reset(), s.camSelfRtv.Reset(), s.camSelfRead.Reset(), s.camSelfState = 0;
        s.vs.Reset(), s.ps.Reset(), s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset(), s.constants.Reset(),
            s.gpuConstants.Reset();
        s.raster.Reset();
        return false;
    }
    return true;
}

// The GPU cameras' bytecode: compiling it takes about half a second (its large camera arrays), so it is compiled once a
// process on a thread of its own, started at the first call that hands its cameras as buffers; until it is done such
// calls are refused ("being made"), never stalling the game's thread.
std::shared_future<GpuBlobs> gpu_blobs(State& s) {
    std::lock_guard guard(s.compileMutex);
    if (!s.gpuBlobs.valid())
        s.gpuBlobs = std::async(std::launch::async, [] {
                         while (holdCompile.load()) Sleep(1);  // (the tests' hold)
                         GpuBlobs b;
                         const unsigned long long start = GetTickCount64();
                         ComPtr<ID3DBlob> errors;
                         const D3D_SHADER_MACRO gpu[] = {{"GPU_CAMERA", "1"}, {nullptr, nullptr}};
                         const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
                         // Shader Model 5: its bytecode carries relative_view's `precise` to the driver's compiler.
                         if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "vs",
                                               "vs_5_0", flags, 0, &b.vs, &errors)) ||
                             FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "ps",
                                               "ps_5_0", flags, 0, &b.ps, &errors)) ||
                             FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "probe",
                                               "ps_5_0", flags, 0, &b.probe, &errors)) ||
                             FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr,
                                               "selftest", "ps_5_0", flags, 0, &b.selftest, &errors))) {
                             b.vs.Reset(), b.ps.Reset(), b.probe.Reset(), b.selftest.Reset();
                             b.errors = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "";
                         }
                         b.ms = GetTickCount64() - start;
                         return b;
                     }).share();
    return s.gpuBlobs;
}

// The GPU cameras' shaders on this device: 1 made, 0 still being compiled, -1 can't be made (logged once).
int ensure_gpu_shaders(State& s, ID3D11Device* device) {
    if (s.vsGpu && s.psGpu && s.psProbe && s.camSelfRead) return 1;
    if (s.gpuShadersFailed) return -1;
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
        s.gpuShadersFailed = true;
        logf(
            "vectors: the GPU cameras' shaders need a feature level 11 device (Shader Model 5, whose bytecode carries "
            "`precise` to the driver): this device is below it");
        return -1;
    }
    const std::shared_future<GpuBlobs> blobs = gpu_blobs(s);
    if (blobs.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    const GpuBlobs& b = blobs.get();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC rd = td;
    rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!b.vs || !b.ps || !b.probe || !b.selftest ||
        FAILED(device->CreateVertexShader(b.vs->GetBufferPointer(), b.vs->GetBufferSize(), nullptr, &s.vsGpu)) ||
        FAILED(device->CreatePixelShader(b.ps->GetBufferPointer(), b.ps->GetBufferSize(), nullptr, &s.psGpu)) ||
        FAILED(device->CreatePixelShader(b.probe->GetBufferPointer(), b.probe->GetBufferSize(), nullptr, &s.psProbe)) ||
        FAILED(device->CreatePixelShader(b.selftest->GetBufferPointer(), b.selftest->GetBufferSize(), nullptr,
                                         &s.psCamSelf)) ||
        FAILED(device->CreateTexture2D(&td, nullptr, &s.camSelfTarget)) ||
        FAILED(device->CreateRenderTargetView(s.camSelfTarget.Get(), nullptr, &s.camSelfRtv)) ||
        FAILED(device->CreateTexture2D(&rd, nullptr, &s.camSelfRead))) {
        s.gpuShadersFailed = true;
        s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset(), s.psCamSelf.Reset();
        s.camSelfTarget.Reset(), s.camSelfRtv.Reset(), s.camSelfRead.Reset();
        logf("vectors: the GPU cameras' shaders couldn't be made on this device%s%s", b.errors.empty() ? "" : ": ",
             b.errors.c_str());
        return -1;
    }
    logf("vectors: the GPU cameras' shaders made on this device (compiled in %llu ms on a thread of their own)", b.ms);
    return 1;
}

bool ensure_slot(ID3D11Device* device, Slot& slot, unsigned w, unsigned h) {
    if (slot.motion && slot.w == w && slot.h == h) return true;
    Slot made;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w, td.Height = h, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &made.motion))) return false;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &made.depth)) ||
        FAILED(device->CreateRenderTargetView(made.motion.Get(), nullptr, &made.motionRtv)) ||
        FAILED(device->CreateRenderTargetView(made.depth.Get(), nullptr, &made.depthRtv)) ||
        FAILED(device->CreateShaderResourceView(made.motion.Get(), nullptr, &made.motionSrv)) ||
        FAILED(device->CreateShaderResourceView(made.depth.Get(), nullptr, &made.depthSrv)))
        return false;
    slot.motion = made.motion, slot.depth = made.depth;
    slot.motionRtv = made.motionRtv, slot.depthRtv = made.depthRtv;
    slot.motionSrv = made.motionSrv, slot.depthSrv = made.depthSrv;
    slot.w = w, slot.h = h;
    return true;
}

// ---- Moving volumes ----

// A volume issue line: each reason (`key`: the reason without the numbers that change from call to call) once per view
// and purpose, then every 1000th time; the line carries the numbers of the call it was said at.
void volume_note(const char* mod, int view, int purpose, Slot& slot, const std::string& key, const std::string& text) {
    const unsigned long long n = ++slot.volSaid[key];
    if (n != 1 && n % 1000 != 0) return;
    logf("vectors: %s: view %d (%s): volumes: %s (%llu so far)", mod, view, purpose_text(purpose), text.c_str(), n);
}

std::shared_future<VolBlobs> vol_blobs(State& s) {
    std::lock_guard guard(s.compileMutex);
    if (!s.volBlobs.valid())
        s.volBlobs =
            std::async(std::launch::async, [] {
                while (holdCompile.load()) Sleep(1);  // (the tests' hold)
                VolBlobs b;
                const unsigned long long start = GetTickCount64();
                ComPtr<ID3DBlob> errors;
                const D3D_SHADER_MACRO gpu[] = {{"GPU_CAMERA", "1"}, {nullptr, nullptr}};
                const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
                const auto compile = [&](const D3D_SHADER_MACRO* defines, const char* entry, const char* target,
                                         ComPtr<ID3DBlob>& out) {
                    return SUCCEEDED(D3DCompile(kVolumeShader, sizeof(kVolumeShader) - 1, "vectors_volumes", defines,
                                                nullptr, entry, target, flags, 0, &out, &errors));
                };
                if (!compile(nullptr, "pair", "ps_5_0", b.pair) || !compile(nullptr, "prep", "ps_5_0", b.prep) ||
                    !compile(gpu, "prep", "ps_5_0", b.prepGpu) || !compile(nullptr, "proxy_vs", "vs_5_0", b.proxyVs) ||
                    !compile(nullptr, "proxy_ps", "ps_5_0", b.proxyPs) ||
                    !compile(nullptr, "selftest", "ps_5_0", b.selftest)) {
                    b.pair.Reset(), b.prep.Reset(), b.prepGpu.Reset(), b.proxyVs.Reset(), b.proxyPs.Reset();
                    b.selftest.Reset();
                    b.errors = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "";
                }
                b.ms = GetTickCount64() - start;
                return b;
            }).share();
    return s.volBlobs;
}

// The volumes' shaders and fixed objects on this device: 1 made, 0 still being compiled, -1 can't be made (said once).
int ensure_volume_shaders(State& s, ID3D11Device* device) {
    if (s.psProxy && s.volConstants && s.volDepthState && s.selfRead) return 1;
    if (s.volShadersFailed) return -1;
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
        s.volShadersFailed = true;
        logf(
            "vectors: the volume shaders need a feature level 11 device (Shader Model 5, whose bytecode carries "
            "`precise` to the driver): this device is below it, volumes are skipped");
        return -1;
    }
    const std::shared_future<VolBlobs> blobs = vol_blobs(s);
    if (blobs.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    const VolBlobs& b = blobs.get();
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(VolConstants), bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE, dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL, dd.DepthFunc = D3D11_COMPARISON_LESS;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 4, td.Height = 1, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC rd = td;
    rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    const auto ps = [&](const ComPtr<ID3DBlob>& blob, ComPtr<ID3D11PixelShader>& out) {
        return SUCCEEDED(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &out));
    };
    if (!b.pair || !b.prep || !b.prepGpu || !b.proxyVs || !b.proxyPs || !b.selftest || !ps(b.pair, s.psPair) ||
        !ps(b.prep, s.psPrep) || !ps(b.prepGpu, s.psPrepGpu) || !ps(b.proxyPs, s.psProxy) ||
        !ps(b.selftest, s.psSelf) ||
        FAILED(device->CreateVertexShader(b.proxyVs->GetBufferPointer(), b.proxyVs->GetBufferSize(), nullptr,
                                          &s.vsProxy)) ||
        FAILED(device->CreateBuffer(&bd, nullptr, &s.volConstants)) ||
        FAILED(device->CreateDepthStencilState(&dd, &s.volDepthState)) ||
        FAILED(device->CreateTexture2D(&td, nullptr, &s.selfTarget)) ||
        FAILED(device->CreateRenderTargetView(s.selfTarget.Get(), nullptr, &s.selfRtv)) ||
        FAILED(device->CreateTexture2D(&rd, nullptr, &s.selfRead))) {
        s.vsProxy.Reset(), s.psPair.Reset(), s.psPrep.Reset(), s.psPrepGpu.Reset(), s.psProxy.Reset(), s.psSelf.Reset();
        s.volConstants.Reset(), s.volDepthState.Reset(), s.selfTarget.Reset(), s.selfRtv.Reset(), s.selfRead.Reset();
        s.volShadersFailed = true;
        logf("vectors: the volume shaders couldn't be made on this device%s%s", b.errors.empty() ? "" : ": ",
             b.errors.c_str());
        return -1;
    }
    logf("vectors: the volume shaders made on this device (compiled in %llu ms on a thread of their own)", b.ms);
    return 1;
}

// A call's volume input as the CPU checks it. Nothing here fails the call: what is wrong skips volumes (said).
struct VolumeInput {
    bool active = false;
    unsigned handed = 0, skipped = 0, taken = 0, matrixCount = 0;
    int maxDepth = 0;                   // the deepest parent chain taken
    std::vector<VolumeRecord> records;  // the first min(handed, 256), ok or not (the index is the pairing's)
    bool numbers = false, beforeHanded = false, nearest = false;
    float maxMove = 0;  // units a frame; 0: kDefaultMoveRadii times each volume's radius
    ComPtr<ID3D11Buffer> buffer, bufferBefore;
    unsigned region = 0, offset = 0, stride = 0;  // bytes of the buffers copied, from `offset`
    bool columnMajor = false;
    std::vector<float> now, before;  // numbers as the shader takes them (hi rows then lo rows, 8 float4 a matrix)
    uint64_t sig = 0;
    std::vector<std::pair<std::string, std::string>> issues;  // (key, line)
};

// A volume buffer as the core takes it, or why not ("" when it can; `key` the reason without its numbers).
std::string volume_buffer_problem(void* p, const char* which, const SqvfrVectorsView& in, unsigned count,
                                  ID3D11Device* device, ComPtr<ID3D11Buffer>& out, unsigned& region, std::string& key) {
    char why[256];
    if (FAILED(static_cast<IUnknown*>(p)->QueryInterface(IID_PPV_ARGS(&out)))) {
        key = std::string(which) + ": not a buffer";
        std::snprintf(why, sizeof(why), "the %s isn't an ID3D11Buffer", which);
        return why;
    }
    D3D11_BUFFER_DESC desc;
    out->GetDesc(&desc);
    ComPtr<ID3D11Device> d;
    out->GetDevice(&d);
    if (d.Get() != device) {
        key = std::string(which) + ": another device";
        std::snprintf(why, sizeof(why), "the %s belongs to another device than the context's", which);
        return why;
    }
    if (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) {
        key = std::string(which) + ": structured";
        std::snprintf(why, sizeof(why), "the %s is a structured buffer (the core copies from a plain one)", which);
        return why;
    }
    if (in.volumeOffset % 16 || in.volumeStride % 16 || in.volumeStride < 64) {
        key = std::string(which) + ": offset or stride";
        std::snprintf(why, sizeof(why),
                      "the %s's offset %u or stride %u isn't usable (multiples of 16, the stride at least 64)", which,
                      in.volumeOffset, in.volumeStride);
        return why;
    }
    const unsigned long long bytes = static_cast<unsigned long long>(count - 1) * in.volumeStride + 64;
    if (bytes > kVolumeBufferMax) {
        key = std::string(which) + ": over the copy cap";
        std::snprintf(why, sizeof(why),
                      "the %s's %u matrices every %u bytes span %llu bytes (the core copies at most %u: copy just the "
                      "matrices into a compact buffer of your own)",
                      which, count, in.volumeStride, bytes, kVolumeBufferMax);
        return why;
    }
    if (in.volumeOffset + bytes > desc.ByteWidth) {
        key = std::string(which) + ": past the end";
        std::snprintf(why, sizeof(why), "the %s is %u bytes: %u matrices from byte %u every %u bytes don't fit", which,
                      desc.ByteWidth, count, in.volumeOffset, in.volumeStride);
        return why;
    }
    region = static_cast<unsigned>(bytes);
    return "";
}

void matrix_floats(const double* m, float* out) {  // 4x4 as 8 float4: hi rows, then lo rows
    for (int i = 0; i < 16; ++i) split(m[i], out[i], out[16 + i]);
}

// The most matrices a call takes (several volumes may share one; more than this: the volumes naming them skipped).
constexpr unsigned kMaxMatrices = 1024;

VolumeInput volume_input(const SqvfrVectorsView& in, ID3D11Device* device) {
    VolumeInput v;
    char why[320];
    v.handed = in.volumeCount;
    if (in.volumeReserved) {  // (the core reads past it only when it means something; ignored)
        char text[96];
        std::snprintf(text, sizeof(text), "volumeReserved is %u, not 0: ignored", in.volumeReserved);
        v.issues.emplace_back("reserved", text);
    }
    if (!in.volumeCount) return v;
    const auto none = [&](const std::string& key, const std::string& reason) {
        v.issues.emplace_back(key, reason);
        v.skipped = v.handed, v.taken = 0, v.records.clear();
        return v;
    };
    if (!in.volumes) {
        std::snprintf(why, sizeof(why), "volumeCount %u but no volumes array: none taken", in.volumeCount);
        return none("no array", why);
    }
    const uint32_t element = in.volumes->size;
    if (element < kVolumeElementMin || element > kVolumeElementMax) {
        std::snprintf(why, sizeof(why),
                      "the first volume's size %u (the array's stride) is outside %u to %u bytes: none taken", element,
                      kVolumeElementMin, kVolumeElementMax);
        return none("element size", why);
    }
    const unsigned n = (std::min)(in.volumeCount, kMaxVolumes);
    if (in.volumeCount > kMaxVolumes) {
        std::snprintf(why, sizeof(why), "volumeCount %u is over the %u the core takes: the first %u taken",
                      in.volumeCount, kMaxVolumes, kMaxVolumes);
        v.issues.emplace_back("over the count", why);
        v.skipped += in.volumeCount - kMaxVolumes;
    }
    if (in.volumeFlags & ~1u) v.issues.emplace_back("unknown flag", "a volume flag the core doesn't know (ignored)");
    v.nearest = (in.volumeFlags & SQVFR_VECTORS_VOLUMES_PAIR_NEAREST) != 0;
    if (in.volumeMaxMove > 0 && std::isfinite(in.volumeMaxMove))
        v.maxMove = in.volumeMaxMove;
    else if (in.volumeMaxMove != 0)
        v.issues.emplace_back("max move",
                              "volumeMaxMove below 0 or not finite: the default (10 times each volume's size) taken");
    const unsigned asked = in.volumeMatrixCount ? in.volumeMatrixCount : in.volumeCount;
    v.matrixCount = (std::min)(asked, kMaxMatrices);
    if (asked > kMaxMatrices) {
        std::snprintf(why, sizeof(why),
                      "%u matrices are over the %u the core takes: the volumes naming the others skipped", asked,
                      kMaxMatrices);
        v.issues.emplace_back("over the matrices", why);
    }
    v.records.resize(n);
    std::vector<uint32_t> parents(n);
    for (unsigned i = 0; i < n; ++i) {
        const SqvfrVectorsVolume sv = sqvfr::read_sized(sqvfr::sized_at(in.volumes, i));
        v.records[i] = volume_record(sv);
        parents[i] = sv.parent;
        if (v.records[i].ok) resolve_matrix(sv, i, v.matrixCount, v.records[i]);
    }
    v.maxDepth = resolve_parents(v.records.data(), parents.data(), n);
    for (const VolumeRecord& r : v.records)
        if (!r.ok) {
            std::snprintf(why, sizeof(why), "a volume skipped: %s", r.why);
            v.issues.emplace_back(r.why, why);
        }
    const auto skipMatrix = [&](unsigned m, const char* reason) {  // every volume naming matrix m
        for (VolumeRecord& r : v.records)
            if (r.ok && r.matrix == m) {
                r.ok = false, r.why = reason;
                v.issues.emplace_back(reason, std::string("a volume skipped: ") + reason);
            }
    };
    if (in.volumeMatrices) {
        v.numbers = true;
        v.beforeHanded = in.volumeMatricesBefore != nullptr;
        v.now.assign(static_cast<size_t>(v.matrixCount) * 32, 0.0f);
        if (v.beforeHanded) v.before.assign(static_cast<size_t>(v.matrixCount) * 32, 0.0f);
        for (unsigned m = 0; m < v.matrixCount; ++m) {
            const double* a = in.volumeMatrices + static_cast<size_t>(m) * 16;
            if (finite_matrix(a))
                matrix_floats(a, &v.now[static_cast<size_t>(m) * 32]);
            else
                skipMatrix(m, "a world matrix that isn't finite");
            if (v.beforeHanded) {  // one not finite: no frame before for it (left zero)
                const double* b = in.volumeMatricesBefore + static_cast<size_t>(m) * 16;
                if (finite_matrix(b)) matrix_floats(b, &v.before[static_cast<size_t>(m) * 32]);
            }
        }
    } else if (in.volumeBuffer) {
        if (in.volumeLayout & ~1u) return none("layout bit", "a volume layout bit the core doesn't know: none taken");
        std::string key;
        std::string problem =
            volume_buffer_problem(in.volumeBuffer, "volume buffer", in, v.matrixCount, device, v.buffer, v.region, key);
        if (!problem.empty()) return none(key, problem + ": none taken");
        v.offset = in.volumeOffset, v.stride = in.volumeStride;
        v.columnMajor = (in.volumeLayout & SQVFR_VECTORS_CAMERA_COLUMN_MAJOR) != 0;
        if (in.volumeBufferBefore) {
            unsigned regionBefore = 0;
            problem = volume_buffer_problem(in.volumeBufferBefore, "frame before's volume buffer", in, v.matrixCount,
                                            device, v.bufferBefore, regionBefore, key);
            if (problem.empty())
                v.beforeHanded = true;
            else
                v.issues.emplace_back(key, problem + ": the core's own copy used instead"), v.bufferBefore.Reset();
        }
    } else {
        return none("no matrices",
                    "volumes without world matrices (neither volumeMatrices nor volumeBuffer): none taken");
    }
    for (const VolumeRecord& r : v.records) r.ok ? ++v.taken : ++v.skipped;
    v.active = v.taken > 0;
    // What decides whether another call in the frame hands the same input.
    uint64_t h = fnv(&in.volumeCount, sizeof(in.volumeCount));
    h = fnv(&v.matrixCount, sizeof(v.matrixCount), h);
    h = fnv(&in.volumeFlags, sizeof(in.volumeFlags), h);
    h = fnv(&v.maxMove, sizeof(v.maxMove), h);
    h = fnv(&in.volumeLayout, sizeof(in.volumeLayout), h);
    h = fnv(&in.volumeOffset, sizeof(in.volumeOffset), h);
    h = fnv(&in.volumeStride, sizeof(in.volumeStride), h);
    void* pointers[2] = {v.buffer.Get(), v.bufferBefore.Get()};
    h = fnv(pointers, sizeof(pointers), h);
    for (const VolumeRecord& r : v.records) {
        h = fnv(&r.ok, sizeof(r.ok), h), h = fnv(&r.matrix, sizeof(r.matrix), h),
        h = fnv(&r.parent, sizeof(r.parent), h);
        h = fnv(&r.shape, sizeof(r.shape), h), h = fnv(&r.group, sizeof(r.group), h);
        h = fnv(&r.flags, sizeof(r.flags), h);
        h = fnv(r.centre, sizeof(r.centre), h), h = fnv(r.extents, sizeof(r.extents), h);
        h = fnv(r.axis, sizeof(r.axis), h);
    }
    if (!v.now.empty()) h = fnv(v.now.data(), v.now.size() * sizeof(float), h);
    if (!v.before.empty()) h = fnv(v.before.data(), v.before.size() * sizeof(float), h) ^ 1;
    v.sig = h;
    return v;
}

// A default-usage buffer read as float4s (Buffer<float4>), at least `bytes`.
bool ensure_float4_buffer(ID3D11Device* device, ComPtr<ID3D11Buffer>& b, ComPtr<ID3D11ShaderResourceView>& srv,
                          unsigned& have, unsigned bytes) {
    if (b && have >= bytes) return true;
    const unsigned size = (std::max)(bytes, 16384u);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = size, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0, sd.Buffer.NumElements = size / 16;
    ComPtr<ID3D11Buffer> nb;
    ComPtr<ID3D11ShaderResourceView> ns;
    if (FAILED(device->CreateBuffer(&bd, nullptr, &nb)) || FAILED(device->CreateShaderResourceView(nb.Get(), &sd, &ns)))
        return false;
    b = nb, srv = ns, have = size;
    return true;
}

bool ensure_volume_slot(ID3D11Device* device, Slot& slot) {
    if (slot.prep && slot.volRead) return true;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kPrepWidth, td.Height = kPrepHeight, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3D11_TEXTURE2D_DESC rd = td;
    rd.Width = kMaxVolumes, rd.Height = 2, rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0;
    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &slot.prep)) &&
           SUCCEEDED(device->CreateRenderTargetView(slot.prep.Get(), nullptr, &slot.prepRtv)) &&
           SUCCEEDED(device->CreateShaderResourceView(slot.prep.Get(), nullptr, &slot.prepSrv)) &&
           SUCCEEDED(device->CreateTexture2D(&rd, nullptr, &slot.volRead));
}

// The proxy pass's depth target for a w x h view: exactly that size (D3D11 binds a depth view only with render targets
// of the same size); a few kept, the least recently used let go.
ID3D11DepthStencilView* volume_depth(State& s, ID3D11Device* device, unsigned w, unsigned h) {
    ++s.depthUses;
    for (VolDepth& d : s.volDepths)
        if (d.w == w && d.h == h) return d.used = s.depthUses, d.dsv.Get();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w, td.Height = h, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_D32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    VolDepth made;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &made.texture)) ||
        FAILED(device->CreateDepthStencilView(made.texture.Get(), nullptr, &made.dsv)))
        return nullptr;
    made.w = w, made.h = h, made.used = s.depthUses;
    if (s.volDepths.size() >= 4)
        s.volDepths.erase(std::min_element(s.volDepths.begin(), s.volDepths.end(),
                                           [](const VolDepth& a, const VolDepth& b) { return a.used < b.used; }));
    s.volDepths.push_back(made);
    return s.volDepths.back().dsv.Get();
}

// The shapes as the shaders take them: per volume (shape, group low 16, group high 16, ok), (centre, object volume),
// (extents, 1 wins over the head box), (axis, its matrix's index), (its parent's index or -1, its depth, 0, 0).
void shape_floats(const std::vector<VolumeRecord>& records, std::vector<float>& out) {
    out.assign(records.size() * 20, 0.0f);
    for (size_t i = 0; i < records.size(); ++i) {
        const VolumeRecord& r = records[i];
        float* f = &out[i * 20];
        f[0] = static_cast<float>(r.shape), f[1] = static_cast<float>(r.group & 0xffffu);
        f[2] = static_cast<float>(r.group >> 16), f[3] = r.ok ? 1.0f : 0.0f;
        f[4] = r.centre[0], f[5] = r.centre[1], f[6] = r.centre[2], f[7] = static_cast<float>(r.objectVolume);
        f[8] = r.extents[0], f[9] = r.extents[1], f[10] = r.extents[2];
        f[11] = (r.flags & SQVFR_VOLUME_OVER_HEAD_BOX) ? 1.0f : 0.0f;
        f[12] = r.axis[0], f[13] = r.axis[1], f[14] = r.axis[2], f[15] = static_cast<float>(r.matrix);
        f[16] = static_cast<float>(r.parent), f[17] = static_cast<float>(r.depth);
    }
}

// (A constant buffer takes only whole updates: `whole`.)
void update_buffer(ID3D11DeviceContext* context, ID3D11Buffer* b, const void* data, unsigned bytes, CallCost& cost,
                   bool whole = false) {
    if (!bytes) return;
    const D3D11_BOX box{0, 0, 0, bytes, 1, 1};
    context->UpdateSubresource(b, 0, whole ? nullptr : &box, data, 0, 0);
    ++cost.updates;
}

// A set no view and purpose holds (nor this frame's sharing), reused; or a new one (at most 32).
std::shared_ptr<VolumeSet> acquire_set(State& s) {
    for (const std::shared_ptr<VolumeSet>& p : s.pool)
        if (p.use_count() == 1) return p;
    if (s.pool.size() >= 32) return nullptr;
    s.pool.push_back(std::make_shared<VolumeSet>());
    return s.pool.back();
}

// This call's set: the frame's (and pose sample's) set of the same input, or one made now (uploads and copies).
std::shared_ptr<VolumeSet> volume_set(State& s, ID3D11DeviceContext* context, ID3D11Device* device, VolumeInput& vi,
                                      unsigned long long frame, unsigned long long serial) {
    if (frame != s.currentFrame || serial != s.currentSerial) s.current.clear();
    s.currentFrame = frame, s.currentSerial = serial;
    for (const std::shared_ptr<VolumeSet>& p : s.current)
        if (p->sig == vi.sig) return p;
    std::shared_ptr<VolumeSet> set = acquire_set(s);
    if (!set) return nullptr;
    VolumeSet& v = *set;
    v.generation = ++s.generations;
    for (Pairing& p : v.pairings) p.before = nullptr;
    const unsigned n = static_cast<unsigned>(vi.records.size());
    if (!v.shapes) {
        unsigned have = 0;
        if (!ensure_float4_buffer(device, v.shapes, v.shapesSrv, have, kMaxVolumes * 80)) return nullptr;
    }
    const unsigned bytes = vi.numbers ? vi.matrixCount * 128 : vi.region;
    if (!ensure_float4_buffer(device, v.matrices, v.matricesSrv, v.matricesBytes, bytes) ||
        (vi.beforeHanded && !ensure_float4_buffer(device, v.handed, v.handedSrv, v.handedBytes, bytes)))
        return nullptr;
    v.count = n, v.matrixCount = vi.matrixCount, v.records = vi.records, v.sig = vi.sig, v.maxDepth = vi.maxDepth;
    v.frame = frame, v.serial = serial, v.beforeHanded = vi.beforeHanded;
    std::vector<float> shapes;
    shape_floats(vi.records, shapes);
    update_buffer(context, v.shapes.Get(), shapes.data(), static_cast<unsigned>(shapes.size() * sizeof(float)), s.cost);
    if (vi.numbers) {
        update_buffer(context, v.matrices.Get(), vi.now.data(), bytes, s.cost);
        if (vi.beforeHanded) update_buffer(context, v.handed.Get(), vi.before.data(), bytes, s.cost);
        v.layout[0] = 8, v.layout[1] = 1, v.layout[2] = 0;
    } else {  // the range from the first matrix on: matrix i at i x stride in the copy
        const D3D11_BOX range{vi.offset, 0, 0, vi.offset + vi.region, 1, 1};
        context->CopySubresourceRegion(v.matrices.Get(), 0, 0, 0, 0, vi.buffer.Get(), 0, &range);
        ++s.cost.copies;
        if (vi.beforeHanded) {
            context->CopySubresourceRegion(v.handed.Get(), 0, 0, 0, 0, vi.bufferBefore.Get(), 0, &range);
            ++s.cost.copies;
        }
        v.layout[0] = static_cast<float>(vi.stride / 16), v.layout[1] = 0;
        v.layout[2] = vi.columnMajor ? 1.0f : 0.0f;
    }
    v.layout[3] = 0;
    s.current.push_back(set);
    return set;
}

// The pairing of `now` with its frame before: `mode` 0 none (every volume without one), 1 the frame before handed with
// `now`, 2 the set `before`. The one made earlier in the frame for the same pair, or drawn now (256 x 1).
Pairing* volume_pairing(State& s, ID3D11DeviceContext* context, ID3D11Device* device, VolumeSet& now,
                        const VolumeSet* before, int mode, bool nearest, float maxMove) {
    const VolumeSet* key = mode == 2 ? before : &now;
    const unsigned long long generation = key->generation;
    nearest = nearest && mode == 2;  // (a frame before handed pairs by index)
    Pairing* use = nullptr;
    for (Pairing& p : now.pairings)
        if (p.before == key && p.beforeGeneration == generation && p.mode == mode && p.nearest == nearest &&
            p.maxMove == maxMove)
            return &p;
    for (Pairing& p : now.pairings)
        if (!p.before) use = &p;
    if (!use) {
        if (now.pairings.size() >= 4) now.pairings.erase(now.pairings.begin());
        now.pairings.emplace_back();
        use = &now.pairings.back();
    }
    const int passes = nearest ? now.maxDepth + 1 : 1;  // (by nearest: the parents before their parts)
    const auto make = [&](ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11RenderTargetView>& r,
                          ComPtr<ID3D11ShaderResourceView>& v) {
        if (t) return true;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kMaxVolumes, td.Height = 1, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &t)) &&
            SUCCEEDED(device->CreateRenderTargetView(t.Get(), nullptr, &r)) &&
            SUCCEEDED(device->CreateShaderResourceView(t.Get(), nullptr, &v)))
            return true;
        t.Reset(), r.Reset(), v.Reset();
        return false;
    };
    if (!make(use->texture, use->rtv, use->srv) || (passes > 1 && !make(use->spare, use->spareRtv, use->spareSrv)))
        return nullptr;
    use->before = key, use->beforeGeneration = generation, use->mode = mode, use->nearest = nearest;
    use->maxMove = maxMove;
    const VolumeSet& b = mode == 2 ? *before : now;
    VolConstants k{};
    k.counts[0] = static_cast<float>(now.count);
    k.counts[1] = mode == 0 ? 0.0f : static_cast<float>(b.count);
    k.counts[2] = nearest ? 1.0f : 0.0f, k.counts[3] = maxMove;
    std::memcpy(k.nowLayout, now.layout, sizeof(k.nowLayout));
    k.nowLayout[3] = kDefaultMoveRadii;
    std::memcpy(k.beforeLayout, b.layout, sizeof(k.beforeLayout));
    ID3D11ShaderResourceView* srvs[4] = {now.shapesSrv.Get(), b.shapesSrv.Get(), now.matricesSrv.Get(),
                                         mode == 1 ? now.handedSrv.Get() : b.matricesSrv.Get()};
    context->PSSetShaderResources(2, 4, srvs);
    context->PSSetConstantBuffers(0, 1, s.volConstants.GetAddressOf());
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->PSSetShader(s.psPair.Get(), nullptr, 0);
    context->OMSetDepthStencilState(nullptr, 0);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kMaxVolumes), 1, 0, 1};
    context->RSSetViewports(1, &vp);
    for (int pass = 0; pass < passes; ++pass) {  // the last pass writes `texture`
        const bool toMain = (passes - 1 - pass) % 2 == 0;
        k.beforeLayout[3] = static_cast<float>(pass);
        update_buffer(context, s.volConstants.Get(), &k, sizeof(k), s.cost, true);
        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(6, 1, &none);
        context->OMSetRenderTargets(1, toMain ? use->rtv.GetAddressOf() : use->spareRtv.GetAddressOf(), nullptr);
        ID3D11ShaderResourceView* last = pass == 0 ? nullptr : toMain ? use->spareSrv.Get() : use->srv.Get();
        context->PSSetShaderResources(6, 1, &last);
        context->Draw(3, 0);
        ++s.cost.draws;
    }
    return use;
}

// The precision self-test's draw (once per device, inside the caller's state guard), and its read-back at a later call
// (never waiting) with its one line.
void self_test_draw(State& s, ID3D11DeviceContext* context) {
    VolConstants k{};
    const SelfTest t = self_test();
    std::memcpy(&k, t.in, sizeof(t.in));
    update_buffer(context, s.volConstants.Get(), &k, sizeof(k), s.cost, true);
    context->OMSetRenderTargets(1, s.selfRtv.GetAddressOf(), nullptr);
    context->PSSetConstantBuffers(0, 1, s.volConstants.GetAddressOf());
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->PSSetShader(s.psSelf.Get(), nullptr, 0);
    context->OMSetDepthStencilState(nullptr, 0);
    const D3D11_VIEWPORT vp{0, 0, 4, 1, 0, 1};
    context->RSSetViewports(1, &vp);
    context->Draw(3, 0);
    context->CopyResource(s.selfRead.Get(), s.selfTarget.Get());
    ++s.cost.draws, ++s.cost.copies;
    s.selfState = 1;
}
void self_test_read(State& s, ID3D11DeviceContext* context) {
    if (s.selfState != 1) return;
    context_hooks::Bypass bypass;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(s.selfRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) return;
    float got[16];
    std::memcpy(got, m.pData, sizeof(got));
    context->Unmap(s.selfRead.Get(), 0);
    s.selfState = 2;
    double worst = 0;
    if (self_test_holds(got, self_test(), worst))
        logf(
            "vectors: the volume shaders' precise arithmetic holds on this device (10 km from the origin: %.2g units "
            "off)",
            worst);
    else
        logf(
            "vectors: the volume shaders' precise arithmetic does not hold on this device: object vectors far from the "
            "origin lose precision (about %.2f px at 10 km for an object 10 units away in a 2600-pixel eye; %.2g units "
            "off; an error-free sum's error gave %g, wanted 1)",
            worst / 10.0 * 1500.0, worst, got[1]);
}

// The GPU cameras' precision self-test: drawn once per device inside the caller's state guard, read back at a later
// call (never waiting), one line.
void camera_self_test_draw(State& s, ID3D11DeviceContext* context) {
    GpuConstants k{};
    const CameraSelfTest t = camera_self_test();
    std::memcpy(k.post, t.in, sizeof(k.post));
    std::memcpy(k.postBefore, t.in + 16, sizeof(k.postBefore));
    context->UpdateSubresource(s.gpuConstants.Get(), 0, nullptr, &k, 0, 0);
    ++s.cost.updates;
    context->OMSetRenderTargets(1, s.camSelfRtv.GetAddressOf(), nullptr);
    context->PSSetConstantBuffers(0, 1, s.gpuConstants.GetAddressOf());
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->PSSetShader(s.psCamSelf.Get(), nullptr, 0);
    const D3D11_VIEWPORT vp{0, 0, 1, 1, 0, 1};
    context->RSSetViewports(1, &vp);
    context->Draw(3, 0);
    context->CopyResource(s.camSelfRead.Get(), s.camSelfTarget.Get());
    ++s.cost.draws, ++s.cost.copies;
    s.camSelfState = 1;
}
void camera_self_test_read(State& s, ID3D11DeviceContext* context) {
    if (s.camSelfState != 1) return;
    context_hooks::Bypass bypass;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(s.camSelfRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) return;
    float got[4];
    std::memcpy(got, m.pData, sizeof(got));
    context->Unmap(s.camSelfRead.Get(), 0);
    s.camSelfState = 2;
    double worst = 0;
    if (camera_self_test_holds(got, camera_self_test(), worst))
        logf(
            "vectors: the GPU cameras' precise arithmetic holds on this device (10 km from the origin: %.2g units off)",
            worst);
    else
        logf(
            "vectors: the GPU cameras' precise arithmetic does not hold on this device: cameras far from the origin "
            "lose precision (their relative translation %.2g units off at 10 km)",
            worst);
}

// The volumes' late probe: what the GPU made of a call some calls ago (never waited for), into the slot's late counts;
// a line at the first read-back, when the input's form changes, when matrices that can't be used, the general inverse
// or the first pairs appear, and every 90 calls with vectors_service_log.
void volume_read_late(State& s, ID3D11DeviceContext* context, const char* mod, int view, int purpose, Slot& slot) {
    if (!slot.volPending) return;
    context_hooks::Bypass bypass;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(slot.volRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) return;
    std::vector<float> pairing(kMaxVolumes * 4), info(kMaxVolumes * 4);
    std::memcpy(pairing.data(), m.pData, pairing.size() * sizeof(float));
    std::memcpy(info.data(), static_cast<const char*>(m.pData) + m.RowPitch, info.size() * sizeof(float));
    context->Unmap(slot.volRead.Get(), 0);
    slot.volPending = false;
    ++slot.volProbes;
    int paired = 0, jumped = 0, unpaired = 0, noInverse = 0, general = 0, throughParent = 0;
    for (unsigned i = 0; i < slot.volProbeCount; ++i) {
        const float why = pairing[i * 4 + 2], valid = info[i * 4];
        if (why == 3 || (why == 0 && valid < -0.5f))
            ++noInverse;
        else if (why == 0 && valid > 0.5f)
            ++paired, general += valid > 1.5f ? 1 : 0,
                throughParent += i < slot.volProbeParent.size() && slot.volProbeParent[i] ? 1 : 0;
        else if (why == 2)
            ++jumped;
        else if (why == 1 || why == 5 || why == 7)
            ++unpaired;
    }
    slot.latePaired = paired, slot.lateJumped = jumped, slot.lateUnpaired = unpaired, slot.lateNoInverse = noInverse;
    slot.lateGeneral = general, slot.lateParent = throughParent;
    slot.lateAt = slot.volCopiedAt;
    const std::string key = slot.volProbeForm + (noInverse ? "; some can't be used" : "") + (paired ? "; paired" : "") +
                            (general ? "; general" : "") + (throughParent ? "; parents" : "");
    const bool verboseDue = s.verbose.load(std::memory_order_relaxed) && slot.calls >= slot.volLoggedAt + 90;
    if (key == slot.volProbeKey && !verboseDue) return;
    slot.volProbeKey = key;
    slot.volLoggedAt = slot.calls;
    std::string each;
    for (unsigned i = 0; i < slot.volProbeCount && i < 8; ++i) {
        const float* p = &pairing[i * 4];
        const float* f = &info[i * 4];
        const double scale = std::cbrt(std::fabs(double(p[3])));
        char one[240];
        if (p[2] == 4) {
            std::snprintf(one, sizeof(one), "; #%u skipped at the call", i);
        } else if (p[2] == 3 || f[0] < -0.5f) {
            std::snprintf(one, sizeof(one),
                          "; #%u (group %u): its world matrix can't be inverted or isn't affine, or the camera can't "
                          "be inverted (world matrix scale %.3g: "
                          "all zero? a wrong offset, stride or layout?)",
                          i, slot.volProbeGroups[i], scale);
        } else {
            char world[64] = "no frame before", camera[48] = "";
            if (p[2] != 1 && p[2] != 5 && p[2] != 7)
                std::snprintf(world, sizeof(world), "%.3f units a frame against the world", p[1]);
            if (f[3] >= 0) std::snprintf(camera, sizeof(camera), ", %.3f against the camera", f[3]);
            std::snprintf(one, sizeof(one), "; #%u (group %u): %.1f units away, %s%s, world matrix scale %.3f%s%s", i,
                          slot.volProbeGroups[i], f[2], world, camera, scale,
                          f[0] > 1.5f ? ", through a view that isn't affine (inverted whole)" : "",
                          p[2] == 2   ? " (moved further than allowed: no frame before)"
                          : p[2] == 5 ? " (no one-to-one pair)"
                          : p[2] == 7 ? " (its parent has no pair)"
                                      : "");
        }
        each += one;
    }
    char limit[64];
    if (slot.volProbeMaxMove > 0)
        std::snprintf(limit, sizeof(limit), "%.3g units", slot.volProbeMaxMove);
    else
        std::snprintf(limit, sizeof(limit), "%.0f times its size", double(kDefaultMoveRadii));
    logf(
        "vectors: %s: view %d (%s): volumes (read back %llu calls late): %u in the set, %d paired (%d through a "
        "parent, %d through the "
        "general inverse), %d moved further than %s a frame, %d without a pair, %d with a matrix that can't be used%s",
        mod, view, purpose_text(purpose), slot.calls - slot.volCopiedAt, slot.volProbeCount, paired, throughParent,
        general, jumped, limit, unpaired, noInverse, each.c_str());
}

int32_t make_locked(State& s, const char* mod, void* contextPtr, const SqvfrVectorsView* inPtr, SqvfrVectorsOut* out) {
    if (!inPtr || inPtr->size < offsetof(SqvfrVectorsView, jitter)) {
        const bool named = inPtr && inPtr->size >= offsetof(SqvfrVectorsView, depth);
        refuse(mod, named ? inPtr->view : -1, named ? inPtr->purpose : -1, nullptr,
               inPtr ? "the view struct is too short (its size doesn't reach the matrices)" : "no view struct");
        return 0;
    }
    const SqvfrVectorsView in = sqvfr::read_sized(inPtr);  // beyond the mod's size: zero, every option off
    const int view = in.view, purpose = in.purpose;
    if (view < 0 || view > 3 || (purpose != SQVFR_VECTORS_FRAMEGEN && purpose != SQVFR_VECTORS_UPSCALER)) {
        refuse(mod, view, purpose, nullptr, "a view outside 0-3 or a purpose the core doesn't know");
        return 0;
    }
    Slot& slot = s.slots[view][purpose];
    char why[256];
    if (in.api == 1)
        return d3d12_vectors::make(mod, contextPtr, in, out);
    if (in.api != 0) {
        std::snprintf(why, sizeof(why), "api %d isn't offered (0 D3D11 or 1 D3D12 only)", in.api);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }
    if (!contextPtr || !in.depth || !out) {
        refuse(mod, view, purpose, &slot,
               !contextPtr ? "no context"
               : !in.depth ? "no depth texture"
                           : "no out struct");
        return 0;
    }
    auto* context = static_cast<ID3D11DeviceContext*>(contextPtr);
    if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        refuse(mod, view, purpose, &slot, "a deferred context (the game's immediate context only)");
        return 0;
    }
    ComPtr<ID3D11Texture2D> depth;
    if (FAILED(static_cast<IUnknown*>(in.depth)->QueryInterface(IID_PPV_ARGS(&depth)))) {
        refuse(mod, view, purpose, &slot, "the depth isn't an ID3D11Texture2D");
        return 0;
    }
    D3D11_TEXTURE2D_DESC dd;
    depth->GetDesc(&dd);
    const DXGI_FORMAT viewFormat = depth_view_format(dd.Format);
    if (viewFormat == DXGI_FORMAT_UNKNOWN || dd.SampleDesc.Count != 1 || !(dd.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        const char* name = format_text(dd.Format);
        char format[32];
        if (!name) std::snprintf(format, sizeof(format), "format %d", static_cast<int>(dd.Format));
        std::snprintf(why, sizeof(why),
                      "the depth can't be read: %s, %u sample(s), bind flags 0x%x (wanted: one sample, R32_FLOAT or a "
                      "typeless depth format, bound as a shader resource)",
                      name ? name : format, dd.SampleDesc.Count, dd.BindFlags);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }
    const int32_t* r = in.rect;
    if (r[0] < 0 || r[1] < 0 || r[2] < 1 || r[3] < 1 || r[2] > 16384 || r[3] > 16384 ||
        static_cast<long long>(r[0]) + r[2] > dd.Width || static_cast<long long>(r[1]) + r[3] > dd.Height) {
        std::snprintf(why, sizeof(why), "the rect %d,%d %dx%d isn't inside the %ux%u depth", r[0], r[1], r[2], r[3],
                      dd.Width, dd.Height);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }
    const float box[6] = {in.headBox[0], in.headBox[1], in.headBox[2], in.headBox[3], in.headBox[4], in.headBox[5]};
    bool boxFinite = true, boxNegative = false;
    for (float b : box) boxFinite = boxFinite && std::isfinite(b), boxNegative = boxNegative || b < 0;
    // Cameras on the GPU: the matrices aren't read on the CPU (their numbers in the struct are ignored).
    const bool gpu = in.cameraBuffer != nullptr;
    const bool cpuMatricesFinite = finite(in.viewMatrix, 16) && finite(in.projection, 16) &&
                                   finite(in.viewMatrixBefore, 16) && finite(in.projectionBefore, 16);
    if (!finite(in.depthTerms, 2) || (!gpu && !cpuMatricesFinite) || !finite(in.postProjection, 16) ||
        !finite(in.postProjectionBefore, 16) || !std::isfinite(in.jitter[0]) || !std::isfinite(in.jitter[1]) ||
        (in.headBoxOn && !boxFinite)) {
        refuse(mod, view, purpose, &slot,
               "a value that isn't finite (a matrix, the depth terms, the jitter, or the box)");
        return 0;
    }
    if (in.headBoxOn && boxNegative) {
        refuse(mod, view, purpose, &slot,
               "a head box side below 0 (each is a distance from the eye: left, right, down, up, front, back)");
        return 0;
    }
    ComPtr<ID3D11Buffer> camNow, camBefore;
    D3D11_BUFFER_DESC camNowDesc{}, camBeforeDesc{};
    if (gpu) {
        std::string problem = camera_buffer_problem(in.cameraBuffer, "camera buffer", in.viewOffset,
                                                    in.projectionOffset, camNow, camNowDesc);
        if (problem.empty() && in.cameraBufferBefore)
            problem = camera_buffer_problem(in.cameraBufferBefore, "frame before's camera buffer", in.viewOffset,
                                            in.projectionOffset, camBefore, camBeforeDesc);
        if (problem.empty() && (in.cameraLayout & ~1u)) problem = "a camera layout bit the core doesn't know";
        if (!problem.empty()) {
            refuse(mod, view, purpose, &slot, problem);
            return 0;
        }
    }
    const unsigned w = static_cast<unsigned>(r[2]), h = static_cast<unsigned>(r[3]);
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device || !ensure_device(s, device.Get())) {
        refuse(mod, view, purpose, &slot, "the service's shaders couldn't be made on this device");
        return 0;
    }
    // Everything handed over must be the context's device's (another device's resource would fail at the draw).
    {
        const auto other = [&](ID3D11DeviceChild* child) {
            ComPtr<ID3D11Device> d;
            child->GetDevice(&d);
            return d.Get() != device.Get();
        };
        const char* foreign = other(depth.Get())                    ? "the depth texture"
                              : camNow && other(camNow.Get())       ? "the camera buffer"
                              : camBefore && other(camBefore.Get()) ? "the frame before's camera buffer"
                                                                    : nullptr;
        if (foreign) {
            std::snprintf(why, sizeof(why), "%s belongs to another device than the context's", foreign);
            refuse(mod, view, purpose, &slot, why);
            return 0;
        }
    }
    if (!ensure_slot(device.Get(), slot, w, h)) {
        std::snprintf(why, sizeof(why), "its %ux%u textures couldn't be made", w, h);
        refuse(mod, view, purpose, &slot, why);
        return 0;
    }
    if (gpu) {
        const int shaders = ensure_gpu_shaders(s, device.Get());
        if (shaders <= 0) {
            refuse(mod, view, purpose, &slot,
                   shaders < 0 ? "the GPU cameras' shaders couldn't be made on this device"
                               : "the GPU cameras' shaders are being made (on a thread of their own, about half a "
                                 "second at the first such call): not made this frame");
            return 0;
        }
    }
    if (gpu && !slot.probeRead) {  // the core's copies (all the size the shader declares) and the probe's target
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = kCameraBufferMax;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_TEXTURE2D_DESC pd{};
        pd.Width = pd.Height = pd.MipLevels = pd.ArraySize = 1, pd.SampleDesc.Count = 1;
        pd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        pd.Usage = D3D11_USAGE_DEFAULT;
        pd.BindFlags = D3D11_BIND_RENDER_TARGET;
        D3D11_TEXTURE2D_DESC rd = pd;
        rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        bool made = true;
        for (auto& b : slot.cameras) made = made && SUCCEEDED(device->CreateBuffer(&cd, nullptr, &b));
        made = made && SUCCEEDED(device->CreateTexture2D(&pd, nullptr, &slot.probeTarget)) &&
               SUCCEEDED(device->CreateRenderTargetView(slot.probeTarget.Get(), nullptr, &slot.probeRtv)) &&
               SUCCEEDED(device->CreateTexture2D(&rd, nullptr, &slot.probeRead));
        slot.cameraNow = slot.cameraBefore = -1;
        if (!made) {
            for (auto& b : slot.cameras) b.Reset();
            slot.probeTarget.Reset(), slot.probeRtv.Reset(), slot.probeRead.Reset();
            refuse(mod, view, purpose, &slot, "its camera copies couldn't be made");
            return 0;
        }
    }
    s.cost = CallCost();
    // Moving volumes: checked on the CPU; whatever is wrong skips volumes (said) and the world's vectors are made.
    VolumeInput vi = volume_input(in, device.Get());
    for (const auto& issue : vi.issues) volume_note(mod, view, purpose, slot, issue.first, issue.second);
    const auto setVolumesAside = [&](const char* key, const char* why) {
        volume_note(mod, view, purpose, slot, key, why);
        vi.skipped += vi.taken, vi.taken = 0, vi.active = false;
    };
    // The volume shaders (and their precision self-test): compiled and made at the first call that hands volumes.
    const int volumeShaders = vi.active ? ensure_volume_shaders(s, device.Get()) : s.psProxy ? 1 : -1;
    ID3D11DepthStencilView* volumeDsv = nullptr;
    if (vi.active) {
        if (volumeShaders < 0)
            setVolumesAside("shaders failed", "the volume shaders couldn't be made on this device: none taken");
        else if (volumeShaders == 0)
            setVolumesAside("shaders being made",
                            "the volume shaders are being made (on a thread of their own, at the first call that hands "
                            "volumes): none taken this frame");
        else if (!ensure_volume_slot(device.Get(), slot) || !(volumeDsv = volume_depth(s, device.Get(), w, h)))
            setVolumesAside("textures", "the volumes' textures couldn't be made: none taken");
    }
    if (volumeShaders == 1) self_test_read(s, context);
    if (gpu) camera_self_test_read(s, context);
    volume_read_late(s, context, mod, view, purpose, slot);
    // A probe asked before: its verdict, if the GPU has it (never waiting).
    if (slot.probePending) {
        context_hooks::Bypass bypass;
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(context->Map(slot.probeRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
            float info[4];
            std::memcpy(info, m.pData, sizeof(info));
            context->Unmap(slot.probeRead.Get(), 0);
            slot.probePending = false;
            const bool viewOk = std::fmod(info[0], 2.0f) > 0.5f, projectionOk = info[1] > 0.5f,
                       general = info[0] > 1.5f;
            if (viewOk && projectionOk)
                logf(
                    "vectors: %s: view %d (%s): cameras on the GPU: the matrices at +%u and +%u invert (determinants "
                    "%.6g and %.6g%s)",
                    mod, view, purpose_text(purpose), slot.probeView, slot.probeProjection, info[2], info[3],
                    general ? "; the view isn't affine: inverted whole, less precise far from the origin" : "");
            else
                logf(
                    "vectors: %s: view %d (%s): cameras on the GPU: the matrix at +%u can't be inverted (all zero? a "
                    "wrong offset?): the vectors are zero until it can",
                    mod, view, purpose_text(purpose), viewOk ? slot.probeProjection : slot.probeView);
        }
    }

    // The head: the eye's located pose, the head view for this view's camera, the one at the last call as the frame
    // before's.
    // The projections as drawn: the game's, then the post-projection (clip' = clip x post; none: identity).
    const dlss::M4 postNow = post_of(in.postProjection), postBefore = post_of(in.postProjectionBefore);
    const dlss::M4 viewNow = m4(in.viewMatrix), projNow = dlss::mul(m4(in.projection), postNow);
    const dlss::M4 viewBefore = m4(in.viewMatrixBefore), projBefore = dlss::mul(m4(in.projectionBefore), postBefore);
    const bool headAsked = in.headBoxOn || in.removeHead;
    int boxOption = in.headBoxOn ? kApplied : kNotAsked, removeOption = in.removeHead ? kApplied : kNotAsked;
    dlss::M4 headNow = dlss::identity();
    bool headNowValid = false;
    double zSign = 0;
    double eyePos[3] = {};
    Pose pose;
    unsigned long long serial = 0;
    {
        std::lock_guard guard(s.poseMutex);
        pose = s.pose[view & 1];
        serial = s.poseSerial;
    }
    // On the GPU the shape can't be read: the mod says it (projectionForward).
    if (gpu) zSign = in.projectionForward == 1 ? 1.0 : in.projectionForward == -1 ? -1.0 : 0.0;
    const bool shape = gpu ? zSign != 0 : vectors::head_projection(projNow, zSign);
    // The head path takes the frame before's projection alone (head view x projectionBefore): it must be a projection
    // of the same shape, not a combined matrix (that gives the world's vectors right and the head's wrong).
    double zSignBefore = 0;
    const bool shapeBefore =
        gpu ? shape : shape && vectors::head_projection(projBefore, zSignBefore) && zSignBefore == zSign;
    bool focusAlone = false;  // a focus view with no call of its eye in this pose sample: it looks where its eye looks
    if (shape && shapeBefore && pose.valid && !pose.headLocked) {
        headNow = vectors::head_view(pose.q, pose.t, zSign);
        for (int i = 0; i < 3; ++i) eyePos[i] = pose.t[i];
        headNowValid = true;
        const EyeCall& eye = s.eyes[view & 1];
        if (view >= 2 && !gpu && eye.valid && eye.serial == serial && eye.zSign == zSign) {
            dlss::M4 focusHead;
            if (vectors::focus_head_view(eye.head, eye.view, viewNow, focusHead)) headNow = focusHead;
        } else if (view >= 2) {
            focusAlone = true;
        }
    }
    // The frame before's head view: the head at this view and purpose's call in the frame before (the core's xrEndFrame
    // counts the frames); a second call in the same frame uses that call's again. After a gap (or at the first call)
    // there is none: the box takes the head as still for this frame, the removal is left out.
    // A call in what the counter calls the same frame that sees a newer pose sample is out of step: the mod's call for
    // the next frame came before the core's xrEndFrame of this one (or the game located the next frame before drawing
    // this one). Its frame before's pose isn't known: treated as after a gap.
    const unsigned long long frame = s.frames.load(std::memory_order_relaxed);
    const bool next = slot.called && frame == slot.frame + 1;
    const bool same = slot.called && frame == slot.frame && serial == slot.serial;
    const bool outOfStep = slot.called && frame == slot.frame && serial != slot.serial;
    const bool gap = slot.called && !next && !same && !outOfStep;
    dlss::M4 headBefore = dlss::identity();
    bool before = false;
    if (headNowValid && slot.headZSign == zSign) {
        if (next && slot.headAtLastValid)
            headBefore = slot.headAtLast, before = true;
        else if (same && slot.beforeAtLastValid)
            headBefore = slot.beforeAtLast, before = true;
    }
    if (headAsked) {
        const int missing = !shape            ? (gpu ? kNoForward : kShape)
                            : !shapeBefore    ? kShapeBefore
                            : !pose.valid     ? kNoPose
                            : pose.headLocked ? kViewSpace
                                              : kApplied;
        if (in.headBoxOn) boxOption = missing == kApplied && !before ? kStill : missing;
        if (in.removeHead) removeOption = missing == kApplied && !before ? kNoBefore : missing;
    }
    // The box without a frame before's head: the head taken as still (better for what's in it than the world's motion).
    const bool boxStill = boxOption == kStill;
    vectors::Matrices mats;
    dlss::M4 headRel = dlss::identity(), headInv = dlss::identity();  // the GPU path's head (its world on the GPU)
    if (gpu) {
        dlss::clip_shift_for(in.jitter[0], in.jitter[1], w, h, mats.clipX, mats.clipY);
        if ((before || boxStill) && dlss::invert(headNow, headInv)) {
            headRel = dlss::mul(headInv, before ? headBefore : headNow);
            mats.headOk = true;
        }
    } else if (!vectors::matrices(viewNow, projNow, viewBefore, projBefore, in.jitter[0], in.jitter[1], w, h,
                                  before || boxStill ? &headNow : nullptr,
                                  before     ? &headBefore
                                  : boxStill ? &headNow
                                             : nullptr,
                                  mats)) {
        refuse(mod, view, purpose, &slot, "this frame's view x projection can't be inverted");
        return 0;
    }
    if (headAsked && (before || boxStill) && !mats.headOk) {
        boxOption = in.headBoxOn ? kShape : kNotAsked;
        removeOption = in.removeHead ? kShape : kNotAsked;
    }
    // The volumes' head path, as the GPU cameras' (either way of handing the cameras).
    dlss::M4 volHeadRel = dlss::identity(), volHeadInv = dlss::identity();
    if ((before || boxStill) && dlss::invert(headNow, volHeadInv))
        volHeadRel = dlss::mul(volHeadInv, before ? headBefore : headNow);
    std::shared_ptr<VolumeSet> volumeSet;
    int withBefore = 0;

    Constants c{};
    to_floats(mats.world, c.r);
    to_floats(mats.head, c.r2);
    to_floats(mats.clipToTracking, c.t);
    c.js[0] = static_cast<float>(mats.clipX);
    c.js[1] = static_cast<float>(mats.clipY);
    c.js[2] = static_cast<float>(w);
    c.js[3] = static_cast<float>(h);
    c.origin[0] = static_cast<float>(r[0]);
    c.origin[1] = static_cast<float>(r[1]);
    c.origin[2] = boxOption == kApplied || boxStill ? 1.0f : 0.0f;
    c.origin[3] = removeOption == kApplied ? 1.0f : 0.0f;
    for (int i = 0; i < 3; ++i) c.head[i] = static_cast<float>(eyePos[i]);
    // The box in the tracking space's axes: x right, y up, z back (forward is -z).
    c.boxMin[0] = -box[0], c.boxMax[0] = box[1];
    c.boxMin[1] = -box[2], c.boxMax[1] = box[3];
    c.boxMin[2] = -box[4], c.boxMax[2] = box[5];
    GpuConstants g{};
    if (gpu) {
        to_floats(postNow, g.post);
        to_floats(postBefore, g.postBefore);
        to_floats(headRel, g.headRel);
        to_floats(headInv, g.headInv);
        g.cam[0] = static_cast<float>(in.viewOffset / 16), g.cam[1] = static_cast<float>(in.projectionOffset / 16);
        g.cam[2] = g.cam[0], g.cam[3] = g.cam[1];
        g.camFlags[0] = (in.cameraLayout & 1u) ? 1.0f : 0.0f;
        std::memcpy(g.js, c.js, sizeof(c.js));
        std::memcpy(g.origin, c.origin, sizeof(c.origin));
        std::memcpy(g.head, c.head, sizeof(c.head));
        std::memcpy(g.boxMin, c.boxMin, sizeof(c.boxMin));
        std::memcpy(g.boxMax, c.boxMax, sizeof(c.boxMax));
    }
    // The GPU path's frame before's camera: the mod's buffer; else the core's copy from this view and purpose's call in
    // the frame before (or, for a second call in the same frame, the one that call used); else none: this frame's own
    // stands for both, as a first frame's matrices do on the CPU path.
    int beforeCopy = -1;
    bool gpuFirst = false;
    if (gpu && !camBefore) {
        if (next && slot.cameraNow >= 0)
            beforeCopy = slot.cameraNow;
        else if (same && slot.cameraBefore >= 0)
            beforeCopy = slot.cameraBefore;
        else if (!same)
            gpuFirst = true;
    }
    int copyTo = 0;  // this call's copy goes where neither the copy it reads nor (next frame) the one kept is
    while (copyTo == beforeCopy || (next && copyTo == slot.cameraNow)) ++copyTo;
    // No camera for the frame before on the GPU: the world's vectors are zero this frame; the volumes would move
    // against a camera taken as still, so they sit it out, but their set is still made: the next frame's frame before.
    bool sitOut = false;
    if (vi.active && gpu && !camBefore && beforeCopy < 0) {
        volume_note(mod, view, purpose, slot, "no camera before",
                    "no camera for the frame before (cameras on the GPU: the first call, after a gap or out of step, "
                    "and no cameraBufferBefore): the world's vectors are zero this frame, the volumes sit it out (kept "
                    "as the next frame's frame before)");
        sitOut = true;
    }
    // The volumes' frame before (the core's own copy), per view and purpose as the cameras': this view and purpose's
    // call in the frame before; a second call with the same input in the frame pairs as the first did; a different
    // input in the same frame, or a call out of step, has none.
    std::shared_ptr<VolumeSet> volumeBefore;
    if (vi.active && !vi.beforeHanded && slot.volNow) {
        if (next)
            volumeBefore = slot.volNow;
        else if (same && slot.volSig == vi.sig)
            volumeBefore = slot.volBefore;
        else if (same)
            volume_note(mod, view, purpose, slot, "second input",
                        "a second, different volume input for this view and purpose in one frame (the next frame's, "
                        "made before the core's xrEndFrame of this one?): no frame before for it");
        else if (outOfStep)
            volume_note(
                mod, view, purpose, slot, "out of step",
                "out of step: a new eye pose since this view and purpose's last call with no xrEndFrame between "
                "(call vectors_make before your xrEndFrame of the frame its views were located for): no frame "
                "before for it");
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = viewFormat;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> depthSrv;  // made per call and let go: no hold on the game's texture after it
    if (FAILED(device->CreateShaderResourceView(depth.Get(), &sd, &depthSrv))) {
        refuse(mod, view, purpose, &slot, "a shader view of the depth couldn't be made");
        return 0;
    }
    // The late probe: at the first GPU call, at each change of the buffer's size, offsets or layout, and every 90
    // calls with vectors_service_log (one at a time).
    const bool probe =
        gpu && !slot.probePending &&
        (!slot.probeAsked || slot.probeBytes != camNowDesc.ByteWidth || slot.probeView != in.viewOffset ||
         slot.probeProjection != in.projectionOffset || slot.probeLayout != in.cameraLayout ||
         (s.verbose.load(std::memory_order_relaxed) && slot.calls % 90 == 0));
    {
        context_hooks::Bypass bypass;  // our calls aren't the game's: the mod's observers don't see them
        // What the draw changes, put back (d3d11_state.h): the game's predicate is set off first (it can't skip the
        // draw and leave stale vectors marked fresh), the output merger's UAVs kept with its targets. Not touched, so
        // left as they are: stream-output targets (no geometry shader draws here). Put back without their class
        // instances: the geometry, hull and domain shaders (set off for the draw).
        d3d11_state::Spec spec;
        spec.parts = d3d11_state::kInputLayout | d3d11_state::kIABuffers | d3d11_state::kVS | d3d11_state::kPS |
                     d3d11_state::kGsHsDs | d3d11_state::kOMUavs | d3d11_state::kBlend | d3d11_state::kDepth |
                     d3d11_state::kRSState | d3d11_state::kViewports | d3d11_state::kPredication;
        spec.vsCb = {0, 3};
        spec.psCb = {0, 1};
        spec.psSrv = {0, 1};
        if (vi.active) {  // the volumes' passes bind more (only then: a call without them puts back what it did)
            spec.psCb = {0, 3};
            spec.vsSrv = {0, 3};
            spec.psSrv = {0, 7};
        }
        spec.unbindFirst = true;
        d3d11_state::Guard<> guard(context, spec);
        ID3D11Buffer* constants = gpu ? s.gpuConstants.Get() : s.constants.Get();
        ID3D11Buffer* cams[3] = {};
        if (gpu) {
            context->UpdateSubresource(constants, 0, nullptr, &g, 0, 0);
            // The game's buffer copied on the GPU into the core's own (never mapped or read back): the camera as it
            // is now, kept as the next frame's frame before's.
            // Into the start of buffers the size the shader declares (nothing bound is smaller than declared).
            const D3D11_BOX nowBox{0, 0, 0, camNowDesc.ByteWidth, 1, 1};
            context->CopySubresourceRegion(slot.cameras[copyTo].Get(), 0, 0, 0, 0, camNow.Get(), 0, &nowBox);
            if (camBefore) {
                const D3D11_BOX beforeBox{0, 0, 0, camBeforeDesc.ByteWidth, 1, 1};
                context->CopySubresourceRegion(slot.cameras[3].Get(), 0, 0, 0, 0, camBefore.Get(), 0, &beforeBox);
            }
            cams[0] = constants, cams[1] = slot.cameras[copyTo].Get();
            cams[2] = camBefore         ? slot.cameras[3].Get()
                      : beforeCopy >= 0 ? slot.cameras[beforeCopy].Get()
                                        : slot.cameras[copyTo].Get();
            context->VSSetConstantBuffers(0, 3, cams);
        } else {
            context->UpdateSubresource(constants, 0, nullptr, &c, 0, 0);
        }
        ID3D11RenderTargetView* targets[2] = {slot.depthRtv.Get(), slot.motionRtv.Get()};
        // First: the depth leaves the game's depth binding (and its output merger UAVs come off).
        context->OMSetRenderTargetsAndUnorderedAccessViews(2, targets, nullptr, 2, 0, nullptr, nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
        context->VSSetShader(gpu ? s.vsGpu.Get() : s.vs.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(gpu ? s.psGpu.Get() : s.ps.Get(), nullptr, 0);
        context->PSSetConstantBuffers(0, 1, &constants);
        context->PSSetShaderResources(0, 1, depthSrv.GetAddressOf());
        context->RSSetState(s.raster.Get());
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        context->RSSetViewports(1, &vp);
        context->Draw(3, 0);
        ++s.cost.draws;
        if (probe) {  // the same vertex shader's verdict into the probe's 1x1 target, copied for a later read
            context->OMSetRenderTargets(1, slot.probeRtv.GetAddressOf(), nullptr);
            const D3D11_VIEWPORT one{0, 0, 1, 1, 0, 1};
            context->RSSetViewports(1, &one);
            context->PSSetShader(s.psProbe.Get(), nullptr, 0);
            context->Draw(3, 0);
            context->CopyResource(slot.probeRead.Get(), slot.probeTarget.Get());
            ++s.cost.draws, ++s.cost.copies;
        }
        if (volumeShaders == 1 && s.selfState == 0) self_test_draw(s, context);
        if (gpu && s.camSelfState == 0) camera_self_test_draw(s, context);
        Pairing* pairing = nullptr;
        if (vi.active) {
            volumeSet = volume_set(s, context, device.Get(), vi, frame, serial);
            if (volumeSet && !sitOut)
                pairing = volume_pairing(s, context, device.Get(), *volumeSet, volumeBefore.get(),
                                         vi.beforeHanded ? 1
                                         : volumeBefore  ? 2
                                                         : 0,
                                         vi.nearest, vi.maxMove);
            if (!volumeSet || (!sitOut && !pairing)) {
                setVolumesAside("set", "the volume set or its pairing couldn't be made (32 sets in use?): none taken");
                volumeSet.reset();
            }
        }
        if (volumeSet && !sitOut) {
            // Had a frame before to pair with (the CPU's count; whether it paired is the GPU's, read back late).
            const VolumeSet* fb = vi.beforeHanded ? volumeSet.get() : volumeBefore.get();
            for (unsigned i = 0; fb && i < volumeSet->count; ++i) {
                if (!volumeSet->records[i].ok) continue;
                bool has = vi.beforeHanded || (!vi.nearest && i < fb->count && fb->records[i].ok);
                if (!has && vi.nearest && !vi.beforeHanded)
                    for (const VolumeRecord& rec : fb->records)
                        has = has || (rec.ok && rec.group == volumeSet->records[i].group);
                withBefore += has ? 1 : 0;
            }
            // This view's prep: per volume K, C, R and its validity; column 256 the view's head path.
            VolConstants k{};
            to_floats(volHeadRel, k.headRel);
            to_floats(volHeadInv, k.headInv);
            if (gpu) {
                to_floats(postNow, k.post);
                to_floats(postBefore, k.postBefore);
                std::memcpy(k.cam, g.cam, sizeof(k.cam));
                std::memcpy(k.camFlags, g.camFlags, sizeof(k.camFlags));
            } else {
                to_floats(dlss::identity(), k.post);
                to_floats(dlss::identity(), k.postBefore);
                for (int i = 0; i < 16; ++i) {
                    split(viewNow[i], k.vHi[i], k.vLo[i]);
                    split(viewBefore[i], k.vbHi[i], k.vbLo[i]);
                }
                to_floats(projNow, k.pNow);
                to_floats(projBefore, k.pBefore);
            }
            std::memcpy(k.js, c.js, sizeof(k.js));
            std::memcpy(k.origin, c.origin, sizeof(k.origin));
            std::memcpy(k.head, c.head, sizeof(k.head));
            std::memcpy(k.boxMin, c.boxMin, sizeof(k.boxMin));
            std::memcpy(k.boxMax, c.boxMax, sizeof(k.boxMax));
            const bool handed = vi.beforeHanded || !volumeBefore;  // (no frame before: the pairing has none to name)
            const VolumeSet& b = handed ? *volumeSet : *volumeBefore;
            k.counts[0] = static_cast<float>(volumeSet->count);
            k.counts[1] = static_cast<float>(b.count);
            k.counts[3] = vi.maxMove;
            std::memcpy(k.nowLayout, volumeSet->layout, sizeof(k.nowLayout));
            std::memcpy(k.beforeLayout, b.layout, sizeof(k.beforeLayout));
            ID3D11Buffer* volConstants = s.volConstants.Get();
            update_buffer(context, volConstants, &k, sizeof(k), s.cost, true);
            context->OMSetRenderTargets(1, slot.prepRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* prepIn[5] = {
                volumeSet->shapesSrv.Get(), b.shapesSrv.Get(), volumeSet->matricesSrv.Get(),
                vi.beforeHanded ? volumeSet->handedSrv.Get() : b.matricesSrv.Get(), pairing->srv.Get()};
            context->PSSetShaderResources(2, 5, prepIn);
            ID3D11Buffer* prepCb[3] = {volConstants, cams[1], cams[2]};
            context->PSSetConstantBuffers(0, gpu ? 3 : 1, prepCb);
            context->VSSetShader(s.vs.Get(), nullptr, 0);
            context->PSSetShader(gpu ? s.psPrepGpu.Get() : s.psPrep.Get(), nullptr, 0);
            context->OMSetDepthStencilState(nullptr, 0);
            const D3D11_VIEWPORT pv{0, 0, static_cast<float>(kPrepWidth), static_cast<float>(kPrepHeight), 0, 1};
            context->RSSetViewports(1, &pv);
            context->Draw(3, 0);
            ++s.cost.draws;
            // The proxies: each volume's rectangle, the smallest volume kept by the depth test.
            context->ClearDepthStencilView(volumeDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
            ++s.cost.clears;
            context->OMSetRenderTargets(1, slot.motionRtv.GetAddressOf(), volumeDsv);
            context->OMSetDepthStencilState(s.volDepthState.Get(), 0);
            ID3D11ShaderResourceView* vsIn[2] = {slot.prepSrv.Get(), volumeSet->shapesSrv.Get()};
            context->VSSetShaderResources(1, 2, vsIn);
            ID3D11ShaderResourceView* psIn[3] = {depthSrv.Get(), slot.prepSrv.Get(), volumeSet->shapesSrv.Get()};
            context->PSSetShaderResources(0, 3, psIn);
            context->VSSetConstantBuffers(0, 1, &volConstants);
            context->PSSetConstantBuffers(0, 1, &volConstants);
            context->VSSetShader(s.vsProxy.Get(), nullptr, 0);
            context->PSSetShader(s.psProxy.Get(), nullptr, 0);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            context->RSSetViewports(1, &vp);
            context->DrawInstanced(4, volumeSet->count, 0, 0);
            ++s.cost.draws;
            s.cost.instances += volumeSet->count;
            if (!slot.volPending) {  // the late probe: the frame's pairing row and this view's validity row
                const D3D11_BOX pairRow{0, 0, 0, kMaxVolumes, 1, 1}, infoRow{0, 12, 0, kMaxVolumes, 13, 1};
                context->CopySubresourceRegion(slot.volRead.Get(), 0, 0, 0, 0, pairing->texture.Get(), 0, &pairRow);
                context->CopySubresourceRegion(slot.volRead.Get(), 0, 0, 1, 0, slot.prep.Get(), 0, &infoRow);
                s.cost.copies += 2;
                slot.volPending = true;
                slot.volCopiedAt = slot.calls;
                slot.volProbeCount = volumeSet->count;
                slot.volProbeMaxMove = vi.maxMove;
                for (unsigned i = 0; i < 8; ++i)
                    slot.volProbeGroups[i] = i < volumeSet->records.size() ? volumeSet->records[i].group : 0;
                slot.volProbeParent.assign(volumeSet->records.size(), 0);
                for (size_t i = 0; i < volumeSet->records.size(); ++i)
                    slot.volProbeParent[i] =
                        vi.nearest && !vi.beforeHanded && volumeSet->records[i].parent >= 0 ? 1 : 0;
            }
        }
    }
    if (probe) {
        slot.probePending = slot.probeAsked = true;
        slot.probeBytes = camNowDesc.ByteWidth, slot.probeView = in.viewOffset;
        slot.probeProjection = in.projectionOffset, slot.probeLayout = in.cameraLayout;
    }

    // Made: the head chain moves on only now (a refused call is a frame without a call). This call's head view is the
    // next frame's frame before's; an eye's is its focus view's in this pose sample.
    if (gap) {  // said at the first gap of a view and purpose and every 1000th; counted in the verbose line
        ++slot.gaps;
        if (headAsked && (slot.gaps == 1 || slot.gaps % 1000 == 0))
            logf(
                "vectors: %s: view %d (%s): a gap of %llu frames since its last call: the head taken as still in the "
                "box and its motion left in for this frame (%llu gaps so far)",
                mod, view, purpose_text(purpose), frame - slot.frame - 1, slot.gaps);
    }
    if (outOfStep) {
        ++slot.outOfStep;
        if (headAsked && (slot.outOfStep == 1 || slot.outOfStep % 1000 == 0))
            logf(
                "vectors: %s: view %d (%s): out of step: a new eye pose arrived since its last call while the core saw "
                "no xrEndFrame between them: the head taken as still in the box and its motion left in for this call "
                "(call vectors_make before your xrEndFrame of the frame its views were located for; %llu so far)",
                mod, view, purpose_text(purpose), slot.outOfStep);
    }
    if (focusAlone && headAsked && !slot.focusAloneSaid && gpu) {
        slot.focusAloneSaid = true;
        logf(
            "vectors: %s: view %d (%s): cameras on the GPU: the focus camera is taken to look where its eye (view %d) "
            "looks (a focus camera turned against its eye needs its matrices as numbers)",
            mod, view, purpose_text(purpose), view & 1);
    }
    if (focusAlone && headAsked && !slot.focusAloneSaid) {
        slot.focusAloneSaid = true;
        logf(
            "vectors: %s: view %d (%s): no call for its eye (view %d) in this pose sample: the focus camera is taken "
            "to "
            "look where its eye looks (call the eye first each frame for a focus camera turned against it)",
            mod, view, purpose_text(purpose), view & 1);
    }
    if (gpu) {
        if (gpuFirst && !slot.gpuFirstSaid) {
            slot.gpuFirstSaid = true;
            logf(
                "vectors: %s: view %d (%s): cameras on the GPU: no camera for the frame before (its first call, after "
                "a gap or out of step, and no cameraBufferBefore): this frame's camera stands for both, as a first "
                "frame's matrices do (said once)",
                mod, view, purpose_text(purpose));
        }
        if (next)
            slot.cameraBefore = slot.cameraNow;
        else if (!same)
            slot.cameraBefore = -1;
        slot.cameraNow = copyTo;
    } else {
        slot.cameraNow = slot.cameraBefore = -1;  // (back to CPU matrices: the copies start again)
    }
    if (!same) {
        slot.beforeAtLast = headBefore;
        slot.beforeAtLastValid = before;
    }
    slot.headAtLast = headNow;
    slot.headAtLastValid = headNowValid;
    slot.headZSign = zSign;
    // The volumes' chain moves on with the cameras': this call's set is the next frame's frame before.
    if (volumeSet) {
        if (!same || slot.volSig != vi.sig) slot.volBefore = volumeBefore;
        slot.volNow = volumeSet;
        slot.volSig = vi.sig;
    } else {
        slot.volNow.reset(), slot.volBefore.reset();
        slot.volSig = 0;
    }
    slot.called = true;
    slot.frame = frame;
    slot.serial = serial;
    if (view < 2) {
        EyeCall& eye = s.eyes[view];
        eye.valid = headNowValid && !gpu;  // (its view matrix is on the GPU: no focus camera can follow it)
        eye.serial = serial;
        eye.zSign = zSign;
        eye.head = headNow;
        eye.view = viewNow;
    }

    ++slot.calls;
    Said now;
    now.w = w, now.h = h, now.depthW = dd.Width, now.depthH = dd.Height, now.format = dd.Format;
    now.box = boxOption, now.removed = removeOption;
    now.gpu = gpu;
    if (gpu) now.viewOffset = in.viewOffset, now.projectionOffset = in.projectionOffset, now.layout = in.cameraLayout;
    if (!slot.said || !(now == slot.last)) {
        const char* name = format_text(dd.Format);
        char camerasText[160] = "";
        if (gpu)
            std::snprintf(camerasText, sizeof(camerasText),
                          "; cameras on the GPU (a %u-byte buffer, view at byte %u, projection at %u%s; the frame "
                          "before's %s)",
                          camNowDesc.ByteWidth, in.viewOffset, in.projectionOffset,
                          (in.cameraLayout & 1u) ? ", column-major" : "",
                          camBefore ? "handed over" : "the core's copy");
        logf(
            "vectors: %s: view %d (%s): %ux%u at %d,%d of a %ux%u depth (%s), depth terms %.6g + %.6g / distance; "
            "head box %s; head's motion taken out: %s%s",
            mod, view, purpose_text(purpose), w, h, r[0], r[1], dd.Width, dd.Height, name ? name : "?",
            in.depthTerms[0], in.depthTerms[1], option_text(boxOption), option_text(removeOption), camerasText);
        // A diagnostic hint, once a view and purpose: depth terms that aren't the projection's.
        double a = 0, b = 0;
        if (!slot.said && shape && !gpu) {
            vectors::projection_depth_terms(projNow, zSign, a, b);
            const double scale = (std::max)(1e-9, std::fabs(a) + std::fabs(b));
            if (std::fabs(a - in.depthTerms[0]) + std::fabs(b - in.depthTerms[1]) > 1e-3 * scale)
                logf(
                    "vectors: %s: view %d (%s): the depth terms handed over (%.6g, %.6g) aren't the projection's "
                    "(%.6g, %.6g): the vectors read the depth through the projection, frame generation through the "
                    "terms",
                    mod, view, purpose_text(purpose), in.depthTerms[0], in.depthTerms[1], a, b);
        }
        slot.said = true;
        slot.last = now;
    }
    if (s.verbose.load(std::memory_order_relaxed) && slot.calls % 90 == 1)
        logf(
            "vectors: %s: view %d (%s): call %llu: jitter %.3f, %.3f px; clip shift %.5f, %.5f; head box %s; head's "
            "motion taken out: %s; %llu refused, %llu gaps, %llu out of step so far",
            mod, view, purpose_text(purpose), slot.calls, in.jitter[0], in.jitter[1], mats.clipX, mats.clipY,
            option_text(boxOption), option_text(removeOption), slot.refusals, slot.gaps, slot.outOfStep);

    SqvfrVectorsOut o = sqvfr::sized<SqvfrVectorsOut>();
    o.motion = slot.motionSrv.Get();
    o.depth = slot.depthSrv.Get();
    o.width = o.viewWidth = w;
    o.height = o.viewHeight = h;
    o.depthTerms[0] = in.depthTerms[0];
    o.depthTerms[1] = in.depthTerms[1];
    o.fresh = 1;
    o.headRemoved = removeOption == kApplied ? 1 : 0;
    o.jitter[0] = in.jitter[0];
    o.jitter[1] = in.jitter[1];
    o.headBox = boxOption == kApplied || boxStill ? 1 : 0;
    o.motionTexture = slot.motion.Get();
    o.depthTexture = slot.depth.Get();
    if (in.volumeCount && (!volumeSet || sitOut) && vi.active) vi.skipped += vi.taken, vi.taken = 0;  // (none drawn)
    o.volumesTaken = volumeSet && !sitOut ? static_cast<int32_t>(vi.taken) : 0;
    o.volumesSkipped = static_cast<int32_t>(vi.skipped);
    o.volumesWithBefore = volumeSet && !sitOut ? withBefore : 0;
    o.volumesPaired = slot.latePaired, o.volumesJumped = slot.lateJumped;
    o.volumesUnpaired = slot.lateUnpaired, o.volumesNoInverse = slot.lateNoInverse;
    o.volumesLateCalls = slot.latePaired < 0 ? -1 : static_cast<int32_t>(slot.calls - slot.lateAt);
    o.volumesGeneral = slot.lateGeneral;
    o.volumesThroughParent = slot.lateParent;
    // The volumes' form, said at the first call that hands them and at each change of how they are handed (the counts
    // are in the line, not in what is compared: a count that changes every frame says nothing new).
    if (in.volumeCount) {
        char form[320];
        if (vi.numbers)
            std::snprintf(form, sizeof(form), "matrices as numbers");
        else if (vi.buffer)
            std::snprintf(form, sizeof(form), "matrices in a GPU buffer (from byte %u, every %u bytes%s)", vi.offset,
                          vi.stride, vi.columnMajor ? ", column-major" : "");
        else
            std::snprintf(form, sizeof(form), "no matrices taken");
        std::string key = form;
        char limit[64], rest[240];
        if (vi.maxMove > 0)
            std::snprintf(limit, sizeof(limit), "%.3g units", vi.maxMove);
        else
            std::snprintf(limit, sizeof(limit), "%.0f times each volume's size", double(kDefaultMoveRadii));
        std::snprintf(rest, sizeof(rest), "; the frame before's %s; paired %s; at most %s a frame",
                      vi.beforeHanded ? "handed over" : "the core's copy (this view and purpose's last call)",
                      vi.nearest && !vi.beforeHanded ? "by nearest within a group (one to one)" : "by index", limit);
        key += rest;
        slot.volProbeForm = key;
        if (key != slot.volForm) {
            slot.volForm = key;
            logf("vectors: %s: view %d (%s): volumes: %u handed, %u taken, %u skipped (%u matrices); %s", mod, view,
                 purpose_text(purpose), vi.handed, volumeSet ? vi.taken : 0u, vi.skipped, vi.matrixCount, key.c_str());
        }
    }
    sqvfr::write_sized(out, o);
    return 1;
}

}  // namespace

void note_eye_poses(const float orientation[2][4], const float position[2][3], bool headLocked) {
    State& s = st();
    const unsigned long long now = GetTickCount64();
    std::lock_guard guard(s.poseMutex);
    // A game that locates in a scene space and in a VIEW space (OpenComposite's eyes-to-head call): the scene's only.
    if (headLocked && s.sceneTick && now - s.sceneTick < 1000) return;
    if (!headLocked) s.sceneTick = now;
    for (int e = 0; e < 2; ++e) {
        const float* q = orientation[e];
        Pose& p = s.pose[e];
        p.valid = std::fabs(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3] - 1.0f) < 0.01f;
        for (int i = 0; i < 4; ++i) p.q[i] = q[i];
        for (int i = 0; i < 3; ++i) p.t[i] = position[e][i];
        p.headLocked = headLocked;
    }
    ++s.poseSerial;
}

void gpu_shaders_hold(bool hold) {
    holdCompile.store(hold);
}

bool gpu_shaders_wait(unsigned ms) {
    return gpu_blobs(st()).wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready;
}

bool self_test_compiled(void* contextPtr, bool withPrecise, float (&out)[16]) {
    auto* context = static_cast<ID3D11DeviceContext*>(contextPtr);
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    // `precise` defined away: the same shader as the compiler alone would make it (it folds the error terms to 0).
    const D3D_SHADER_MACRO none[] = {{"precise", ""}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", nullptr, nullptr, "vs", "vs_4_0", 0, 0,
                          &vsCode, &errors)) ||
        FAILED(D3DCompile(kVolumeShader, sizeof(kVolumeShader) - 1, "vectors_volumes", withPrecise ? nullptr : none,
                          nullptr, "selftest", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psCode, &errors)))
        return false;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Texture2D> target, read;
    ComPtr<ID3D11RenderTargetView> rtv;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(VolConstants), bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    VolConstants k{};
    const SelfTest t = self_test();
    std::memcpy(&k, t.in, sizeof(t.in));
    const D3D11_SUBRESOURCE_DATA init{&k, 0, 0};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 4, td.Height = 1, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC rd = td;
    rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)) ||
        FAILED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) ||
        FAILED(device->CreateBuffer(&bd, &init, &cb)) || FAILED(device->CreateTexture2D(&td, nullptr, &target)) ||
        FAILED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)) ||
        FAILED(device->CreateTexture2D(&rd, nullptr, &read)))
        return false;
    context->ClearState();
    context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    context->VSSetShader(vs.Get(), nullptr, 0);
    context->PSSetShader(ps.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D11_VIEWPORT vp{0, 0, 4, 1, 0, 1};
    context->RSSetViewports(1, &vp);
    context->Draw(3, 0);
    context->CopyResource(read.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    std::memcpy(out, m.pData, sizeof(out));
    context->Unmap(read.Get(), 0);
    context->ClearState();
    return true;
}

bool volume_shaders_wait(unsigned ms) {
    return vol_blobs(st()).wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready;
}

CallCost last_call_cost() {
    State& s = st();
    std::lock_guard guard(s.mutex);
    return s.cost;
}

void frame_ended() {
    st().frames.fetch_add(1, std::memory_order_relaxed);
}

int32_t make(const char* modId, void* context, const SqvfrVectorsView* in, SqvfrVectorsOut* out) {
    try {
        State& s = st();
        std::lock_guard guard(s.mutex);
        return make_locked(s, modId && *modId ? modId : "a mod", context, in, out);
    } catch (...) {
        return 0;
    }
}

void set_verbose(bool on) {
    st().verbose.store(on, std::memory_order_relaxed);
}

void session_ended() {
    d3d12_vectors::session_ended();
    State& s = st();
    {  // the compile task finished before the layer could be unloaded (never at a frame: at the session's end)
        std::shared_future<GpuBlobs> blobs;
        std::shared_future<VolBlobs> volBlobs;
        {
            std::lock_guard guard(s.compileMutex);
            blobs = s.gpuBlobs;
            volBlobs = s.volBlobs;
        }
        if (blobs.valid()) blobs.wait();
        if (volBlobs.valid()) volBlobs.wait();
    }
    {
        std::lock_guard guard(s.mutex);
        reset_volumes(s);
        for (auto& view : s.slots)
            for (Slot& slot : view) slot = Slot();
        for (EyeCall& e : s.eyes) e = EyeCall();
        s.psCamSelf.Reset(), s.camSelfTarget.Reset(), s.camSelfRtv.Reset(), s.camSelfRead.Reset(), s.camSelfState = 0;
        s.vs.Reset(), s.ps.Reset(), s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset(), s.constants.Reset(),
            s.gpuConstants.Reset();
        s.raster.Reset();
        s.device.Reset();
        s.shadersFailed = s.gpuShadersFailed = false;
    }
    std::lock_guard guard(s.poseMutex);
    for (Pose& p : s.pose) p = Pose();
    s.sceneTick = 0;
}

}  // namespace simqvfr::vectors
