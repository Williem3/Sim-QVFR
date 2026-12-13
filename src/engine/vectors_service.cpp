#include "vectors_service.h"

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
#include <mutex>
#include <string>

#include "../log.h"
#include "../mod_api/mod.hpp"
#include "context_hooks.h"
#include "d3d11_state.h"
#include "vectors_math.h"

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
    ComPtr<ID3DBlob> vs, ps, probe;
    std::string errors;
    unsigned long long ms = 0;
};

struct State {
    std::mutex mutex;  // the render thread's calls and the session's end
    std::mutex compileMutex;
    std::shared_future<GpuBlobs> gpuBlobs;  // valid once started
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11VertexShader> vs, vsGpu;
    ComPtr<ID3D11PixelShader> ps, psGpu, psProbe;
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

bool ensure_device(State& s, ID3D11Device* device) {
    if (s.device.Get() == device) return s.vs && s.ps && s.constants && s.gpuConstants && s.raster;
    // Another device (a game that made its device again): everything of the old one let go.
    for (auto& view : s.slots)
        for (Slot& slot : view) slot = Slot();
    for (EyeCall& e : s.eyes) e = EyeCall();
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
                         if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "vs",
                                               "vs_4_0", flags, 0, &b.vs, &errors)) ||
                             FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "ps",
                                               "ps_4_0", flags, 0, &b.ps, &errors)) ||
                             FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "probe",
                                               "ps_4_0", flags, 0, &b.probe, &errors))) {
                             b.vs.Reset(), b.ps.Reset(), b.probe.Reset();
                             b.errors = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "";
                         }
                         b.ms = GetTickCount64() - start;
                         return b;
                     }).share();
    return s.gpuBlobs;
}

// The GPU cameras' shaders on this device: 1 made, 0 still being compiled, -1 can't be made (logged once).
int ensure_gpu_shaders(State& s, ID3D11Device* device) {
    if (s.vsGpu && s.psGpu && s.psProbe) return 1;
    if (s.gpuShadersFailed) return -1;
    const std::shared_future<GpuBlobs> blobs = gpu_blobs(s);
    if (blobs.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    const GpuBlobs& b = blobs.get();
    if (!b.vs || !b.ps || !b.probe ||
        FAILED(device->CreateVertexShader(b.vs->GetBufferPointer(), b.vs->GetBufferSize(), nullptr, &s.vsGpu)) ||
        FAILED(device->CreatePixelShader(b.ps->GetBufferPointer(), b.ps->GetBufferSize(), nullptr, &s.psGpu)) ||
        FAILED(device->CreatePixelShader(b.probe->GetBufferPointer(), b.probe->GetBufferSize(), nullptr, &s.psProbe))) {
        s.gpuShadersFailed = true;
        s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset();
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
    if (in.api != 0) {
        std::snprintf(why, sizeof(why), "api %d isn't offered (0, D3D11, only in this version)", in.api);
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
        spec.unbindFirst = true;
        d3d11_state::Guard<> guard(context, spec);
        ID3D11Buffer* constants = gpu ? s.gpuConstants.Get() : s.constants.Get();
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
            ID3D11Buffer* cams[3] = {constants, slot.cameras[copyTo].Get(),
                                     camBefore         ? slot.cameras[3].Get()
                                     : beforeCopy >= 0 ? slot.cameras[beforeCopy].Get()
                                                       : slot.cameras[copyTo].Get()};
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
        if (probe) {  // the same vertex shader's verdict into the probe's 1x1 target, copied for a later read
            context->OMSetRenderTargets(1, slot.probeRtv.GetAddressOf(), nullptr);
            const D3D11_VIEWPORT one{0, 0, 1, 1, 0, 1};
            context->RSSetViewports(1, &one);
            context->PSSetShader(s.psProbe.Get(), nullptr, 0);
            context->Draw(3, 0);
            context->CopyResource(slot.probeRead.Get(), slot.probeTarget.Get());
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
    State& s = st();
    {  // the compile task finished before the layer could be unloaded (never at a frame: at the session's end)
        std::shared_future<GpuBlobs> blobs;
        {
            std::lock_guard guard(s.compileMutex);
            blobs = s.gpuBlobs;
        }
        if (blobs.valid()) blobs.wait();
    }
    {
        std::lock_guard guard(s.mutex);
        for (auto& view : s.slots)
            for (Slot& slot : view) slot = Slot();
        for (EyeCall& e : s.eyes) e = EyeCall();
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
