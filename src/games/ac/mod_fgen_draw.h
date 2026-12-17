// Assetto Corsa's mod, 0.9.8: frame generation's inputs, the Direct3D part (mod_fgen_logic.h says what they are),
// header-only so tests/ac_framegen_test.cpp draws it on WARP. Built with the SDK alone. Every call is made on the game's
// immediate context from inside an observer (the core passes those straight to D3D11) and puts back the state it
// changed: the input assembler's layout and topology, the five draw stages' shaders (with their class instances), the
// pixel shader's resource 0, the rasterizer state, viewports and scissors, the output merger's targets, depth and UAVs,
// depth-stencil and blend state, the predicate; for the check's dispatch the compute shader, its constant buffer 0,
// resources 0-3, UAV 0 and sampler 0. 0.9.9, the UI mask: the HUD's draw again into the mod's coverage target (the
// game's state but its target, its blend and, for the focus view, its viewport, scissor, rasterizer and pixel shader),
// the coverage into the atlas's R8 mask, and the cross-check's grid.
#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mod_api.h"
#include "mod_fgen_logic.h"

namespace acmod {

// 0.9.14: the context's predicate off for the mod's own clears, updates, dispatches and copies (D3D11 predication
// covers those as well as draws: a caller's occlusion predicate could skip them), put back when it goes.
struct PredicateOff {
    ID3D11DeviceContext* c = nullptr;
    ID3D11Predicate* p = nullptr;
    BOOL v = FALSE;
    explicit PredicateOff(ID3D11DeviceContext* ctx) : c(ctx) {
        c->GetPredication(&p, &v);
        if (p) c->SetPredication(nullptr, FALSE);
    }
    ~PredicateOff() {
        if (p) {
            c->SetPredication(p, v);
            p->Release();
        }
    }
    PredicateOff(const PredicateOff&) = delete;
    PredicateOff& operator=(const PredicateOff&) = delete;
};

class FgenDraw {
  public:
    FgenDraw() = default;
    FgenDraw(const FgenDraw&) = delete;
    FgenDraw& operator=(const FgenDraw&) = delete;
    ~FgenDraw() { release(); }

    // The shaders and states, once per device. False: they couldn't be made (frame generation's inputs off).
    bool tools(ID3D11Device* device) {
        if (vs_)
            return true;
        if (failed_ || !device)
            return false;
        static const char kVs[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
})";
        // Sample 0 of the eye's multisampled depth, texel for texel (the target's pixels are the source's).
        static const char kDepth[] = R"(
Texture2DMS<float> msDepth : register(t0);
float PS(float4 p : SV_Position) : SV_Target { return msDepth.Load(int2(p.xy), 0); })";
        // 0.9.15, the upscaler's variants and the mask's hole: mode.x 0 sample 0, 1 the nearest of the pixel's samples,
        // 2 the nearest of a 3x3 of those (within the view's rectangle); mode.y the depth reversed (nearer = larger);
        // mode.z the focus view's mask hole (its sample 0 the mask's 0) given the eye's depth at its place (sample 0).
        static const char kDepthEx[] = R"(
cbuffer K : register(b0) { int4 mode; float4 focus; float4 eye; float4 eyeRect; };
// focus: the focus view's rectangle (x, y, w, h) in the target; eye: its place in the eye (x, y, w, h); eyeRect: the eye's
Texture2DMS<float> ms : register(t0);
float nearer(float a, float b) { return mode.y ? max(a, b) : min(a, b); }
bool inRect(float2 c, float4 r) { return all(c >= r.xy) && all(c < r.xy + r.zw); }
bool hole(int2 q, bool inFocus) { return mode.z && inFocus && ms.Load(q, 0) == 0; }
float nearest(int2 q) {
    uint w, h, n;
    ms.GetDimensions(w, h, n);
    float d = ms.Load(q, 0);
    for (uint i = 1; i < n; ++i) d = nearer(d, ms.Load(q, i));
    return d;
}
float farthest(int2 q) {  // (mode 3: the background through a fence)
    uint w, h, n;
    ms.GetDimensions(w, h, n);
    float d = ms.Load(q, 0);
    for (uint i = 1; i < n; ++i) d = mode.y ? min(d, ms.Load(q, i)) : max(d, ms.Load(q, i));
    return d;
}
float PS(float4 p : SV_Position) : SV_Target {
    int2 q = int2(p.xy);
    bool inFocus = focus.z > 0 && inRect(p.xy, focus);
    if (hole(q, inFocus)) {  // (the mask's hole: the eye's depth at the same place)
        float2 e = eye.xy + (p.xy - focus.xy) * eye.zw / focus.zw;
        return ms.Load(clamp(int2(e), int2(eyeRect.xy), int2(eyeRect.xy + eyeRect.zw) - 1), 0);
    }
    if (mode.x == 0) return ms.Load(q, 0);
    if (mode.x == 1) return nearest(q);
    if (mode.x == 3) return farthest(q);
    float4 r = inFocus ? focus : eyeRect;
    int2 lo = int2(r.xy), hi = int2(r.xy + r.zw) - 1;
    float d = nearest(q);
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            int2 n = clamp(q + int2(dx, dy), lo, hi);
            if (!hole(n, inFocus)) d = nearer(d, nearest(n));
        }
    return d;
})";
        // 0.9.15: the focus mask's hole as a map: 1 where sample 0 at the focus view's origin (mode's focus.xy) + p is 0.
        static const char kHoleMap[] = R"(
cbuffer K : register(b0) { int4 mode; float4 focus; float4 eye; float4 eyeRect; };
Texture2DMS<float> ms : register(t0);
float PS(float4 p : SV_Position) : SV_Target { return ms.Load(int2(focus.xy) + int2(p.xy), 0) == 0 ? 1 : 0; })";
        // 0.9.16: the mixed-sample map (the upscaler's measure): 1 where the pixel's samples' distances (depth = a + b /
        // distance; focus.xy a, b) differ by more than focus.z of the nearest (see-through geometry under MSAA).
        static const char kMixed[] = R"(
cbuffer K : register(b0) { int4 mode; float4 focus; float4 eye; float4 eyeRect; };
Texture2DMS<float> ms : register(t0);
float PS(float4 p : SV_Position) : SV_Target {
    uint w, h, n;
    ms.GetDimensions(w, h, n);
    float lo = 1e30, hi = 0, k = 0;
    for (uint i = 0; i < n; ++i) {
        float d = ms.Load(int2(p.xy), i), e = d - focus.x;
        if (d == 0 || abs(e) < 1e-12) continue;
        float dist = abs(focus.y / e);
        lo = min(lo, dist);
        hi = max(hi, dist);
        k += 1;
    }
    return k >= 2 && hi - lo > focus.z * lo ? 1 : 0;
})";
        // Sample 0 of the eye's multisampled scene colour as luminance (the check's frame before).
        static const char kLuma[] = R"(
Texture2DMS<float4> msColour : register(t0);
float PS(float4 p : SV_Position) : SV_Target { return dot(msColour.Load(int2(p.xy), 0).rgb, float3(0.2126, 0.7152, 0.0722)); })";
        // The check: at each grid texel this frame's luminance and its 3x3 contrast, the frame before's fetched through
        // the vector and at the texel itself, the raw depth, the vector, and whether it stays on the eye; 0.9.9: the frame
        // before's 1 pixel off the vector (+x, -x, +y, -y), three texels a grid texel.
        static const char kFit[] = R"(
cbuffer K : register(b0) { int4 grid; int4 step; float4 terms; int4 flags; float4 shift; };  // gx, gy, x0, y0; sx, sy, W, H; a, b
// 0.9.12, shift.xy: the frame before's jitter minus this frame's (pixels, x right, y down): the vectors carry no jitter,
// the two pictures were drawn with different sub-pixel offsets, so each fetch of the frame before moves by it (the world
// vector's cameras are the jittered ones as drawn: it has the difference already).
// 0.9.10, the misses' alternatives: flags.x the frame generation vectors bound (t5), flags.y both cameras (b1, b2),
// flags.z cbCamera stored column-major.
cbuffer Now : register(b1) { float4 camNow[20]; };
cbuffer Before : register(b2) { float4 camBefore[20]; };
Texture2DMS<float4> now : register(t0);
Texture2D<float> before : register(t1);
Texture2D<float2> motion : register(t2);
Texture2D<float> depth : register(t3);
Texture2D<float4> ui : register(t4);  // 0.9.9: the eye's UI coverage this frame (unbound: none)
Texture2D<float2> fgMotion : register(t5);
SamplerState lin : register(s0);
RWTexture2D<float4> outTex : register(u0);
float luma(int2 q) { return dot(now.Load(q, 0).rgb, float3(0.2126, 0.7152, 0.0722)); }
bool onEye(float2 at) { return all(at >= 0.5) && all(at <= float2(step.zw) - 0.5); }
// A matrix as stored in the camera, as one that multiplies a column vector (out = mul(m, in)).
float4x4 colform(float4 r0, float4 r1, float4 r2, float4 r3) {
    float4x4 m = float4x4(r0, r1, r2, r3);
    return flags.z ? m : transpose(m);
}
float3x3 inverse3(float3x3 m) {
    float3 c0 = cross(m[1], m[2]), c1 = cross(m[2], m[0]), c2 = cross(m[0], m[1]);
    return transpose(float3x3(c0, c1, c2)) / dot(m[0], c0);
}
// The vector of a point fixed in the world drawn at pixel centre c at raw depth z: unprojected with this frame's camera,
// projected with the frame before's (0, 0 behind it, as the helper's).
bool worldVec(float2 c, float z, out float2 v) {
    v = 0;
    float4x4 V = colform(camNow[0], camNow[1], camNow[2], camNow[3]), P = colform(camNow[4], camNow[5], camNow[6], camNow[7]);
    float4x4 Vb = colform(camBefore[0], camBefore[1], camBefore[2], camBefore[3]);
    float4x4 Pb = colform(camBefore[4], camBefore[5], camBefore[6], camBefore[7]);
    float d = terms.y / (z - terms.x);
    if (!(d > 0) || P[3].z == 0 || P[0].x == 0 || P[1].y == 0)
        return false;
    float2 n = float2(c.x / step.z * 2 - 1, 1 - c.y / step.w * 2);
    float vz = (d - P[3].w) / P[3].z;
    float3 vv = float3((n.x * d - P[0].z * vz - P[0].w) / P[0].x, (n.y * d - P[1].z * vz - P[1].w) / P[1].y, vz);
    float3 w = mul(inverse3((float3x3)V), vv - float3(V[0].w, V[1].w, V[2].w));
    float4 cb = mul(Pb, float4(mul(Vb, float4(w, 1)).xyz, 1));
    if (cb.w > 1e-6)
        v = float2((cb.x / cb.w + 1) * 0.5 * step.z, (1 - cb.y / cb.w) * 0.5 * step.w) - c;
    return true;
}
[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.x || id.y >= (uint)grid.y) return;
    int2 p = grid.zw + int2(id.xy) * step.xy;
    float l = luma(p), lo = l, hi = l;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            float v = luma(clamp(p + int2(dx, dy), int2(0, 0), step.zw - 1));
            lo = min(lo, v);
            hi = max(hi, v);
        }
    float2 v = motion.Load(int3(p, 0));
    float2 at = float2(p) + 0.5 + v + shift.xy;
    bool inside = onEye(at) && ui.Load(int3(p, 0)).a < 0.02;
    float lv = before.SampleLevel(lin, at / float2(step.zw), 0);
    float lz = before.SampleLevel(lin, (float2(p) + 0.5 + shift.xy) / float2(step.zw), 0);
    float2 px = 1 / float2(step.zw);
    float4 near4 = float4(before.SampleLevel(lin, (at + float2(1, 0)) * px, 0), before.SampleLevel(lin, (at - float2(1, 0)) * px, 0),
                          before.SampleLevel(lin, (at + float2(0, 1)) * px, 0), before.SampleLevel(lin, (at - float2(0, 1)) * px, 0));
    float raw = depth.Load(int3(p, 0));
    // 0.9.10: the head-only vector (the upscaler vectors minus the frame generation ones: the head's motion the core
    // takes out) and the world's vector, each with the frame before's fetched through it.
    float2 c = float2(p) + 0.5;
    float4 alt = 0, alt2 = 0;
    if (flags.x) {
        float2 h = v - fgMotion.Load(int3(p, 0));
        alt.zw = h;
        alt2.z = onEye(c + h + shift.xy) ? 1 : 0;
        alt.x = before.SampleLevel(lin, (c + h + shift.xy) * px, 0);
    }
    float2 wv;
    if (flags.y && worldVec(c, raw, wv)) {
        alt2.xy = wv;
        alt2.w = onEye(c + wv) ? 1 : 0;
        alt.y = before.SampleLevel(lin, (c + wv) * px, 0);
    }
    outTex[int2(id.x * 5, id.y)] = float4(l, lv, lz, hi - lo);
    outTex[int2(id.x * 5 + 1, id.y)] = float4(raw, v, inside ? 1 : 0);
    outTex[int2(id.x * 5 + 2, id.y)] = near4;
    outTex[int2(id.x * 5 + 3, id.y)] = alt;
    outTex[int2(id.x * 5 + 4, id.y)] = alt2;
})";
        std::vector<uint8_t> vs, depthPs, lumaPs, fit, depthEx, holeMap, mixed;
        bool ok = compile(kVs, sizeof(kVs) - 1, "VS", "vs_5_0", vs) &&
                  compile(kDepth, sizeof(kDepth) - 1, "PS", "ps_5_0", depthPs) &&
                  compile(kDepthEx, sizeof(kDepthEx) - 1, "PS", "ps_5_0", depthEx) &&
                  compile(kHoleMap, sizeof(kHoleMap) - 1, "PS", "ps_5_0", holeMap) &&
                  compile(kMixed, sizeof(kMixed) - 1, "PS", "ps_5_0", mixed) &&
                  compile(kLuma, sizeof(kLuma) - 1, "PS", "ps_5_0", lumaPs) &&
                  compile(kFit, sizeof(kFit) - 1, "CS", "cs_5_0", fit);
        D3D11_RASTERIZER_DESC rs{};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        D3D11_DEPTH_STENCIL_DESC ds{};  // (no depth test, nothing written: no depth target is bound anyway)
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        const D3D11_BUFFER_DESC cb = {80, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC exCb = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ok = ok && SUCCEEDED(device->CreateVertexShader(vs.data(), vs.size(), nullptr, &vs_)) &&
             SUCCEEDED(device->CreatePixelShader(depthPs.data(), depthPs.size(), nullptr, &depthPs_)) &&
             SUCCEEDED(device->CreatePixelShader(depthEx.data(), depthEx.size(), nullptr, &depthExPs_)) &&
             SUCCEEDED(device->CreatePixelShader(holeMap.data(), holeMap.size(), nullptr, &holeMapPs_)) &&
             SUCCEEDED(device->CreatePixelShader(mixed.data(), mixed.size(), nullptr, &mixedPs_)) &&
             SUCCEEDED(device->CreateBuffer(&exCb, nullptr, &exCb_)) &&
             SUCCEEDED(device->CreatePixelShader(lumaPs.data(), lumaPs.size(), nullptr, &lumaPs_)) &&
             SUCCEEDED(device->CreateRasterizerState(&rs, &raster_)) &&
             SUCCEEDED(device->CreateDepthStencilState(&ds, &depth_)) &&
             (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 ||
              (SUCCEEDED(device->CreateComputeShader(fit.data(), fit.size(), nullptr, &fitCs_)) &&
               SUCCEEDED(device->CreateSamplerState(&sd, &sampler_)) &&
               SUCCEEDED(device->CreateBuffer(&cb, nullptr, &cb_))));
        if (!ok) {
            release();
            failed_ = true;
        }
        device_ = ok ? device : nullptr;
        return ok;
    }
    bool failed() const { return failed_; }
    bool can_check() const { return fitCs_ != nullptr; }

    // Sample 0 of `msDepth` (a multisampled depth's shader view) into `target` over each rect (x, y, w, h: the same
    // texels in both), as R32_FLOAT. The context's state as it was afterwards.
    bool depth_copy(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msDepth, ID3D11RenderTargetView* target,
                    const int32_t (*rects)[4], uint32_t n) {
        return copy(c, depthPs_, msDepth, target, rects, n);
    }
    // 0.9.15: the copy as the upscaler's variant asks (mode 0 without the hole repaired: depth_copy itself).
    struct DepthEx {
        int mode = 0;  // 0 sample 0, 1 the nearest of the pixel's samples, 2 of a 3x3 of those, 3 the farthest
        bool reversed = false;    // nearer = larger
        bool repairHole = false;  // the focus view's mask hole given the eye's depth at its place
        float focus[4] = {};      // the focus view's rectangle in the target
        float eye[4] = {};        // its place in the eye
        float eyeRect[4] = {};    // the eye's rectangle in the target
    };
    bool depth_copy_ex(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msDepth, ID3D11RenderTargetView* target,
                       const int32_t (*rects)[4], uint32_t n, const DepthEx& x) {
        if (x.mode == 0 && !x.repairHole) return depth_copy(c, msDepth, target, rects, n);
        if (!depthExPs_ || !exCb_) return false;
        struct {
            int32_t mode[4];
            float focus[4], eye[4], eyeRect[4];
        } k = {{x.mode, x.reversed ? 1 : 0, x.repairHole ? 1 : 0, 0},
               {x.focus[0], x.focus[1], x.focus[2], x.focus[3]},
               {x.eye[0], x.eye[1], x.eye[2], x.eye[3]},
               {x.eyeRect[0], x.eyeRect[1], x.eyeRect[2], x.eyeRect[3]}};
        c->UpdateSubresource(exCb_, 0, nullptr, &k, 0, 0);
        return copy(c, depthExPs_, msDepth, target, rects, n, exCb_);
    }
    // 0.9.15: the focus mask's hole of `msDepth` at (ox, oy) as a w x h map into `target` (R8: 1 inside).
    bool hole_map(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msDepth, ID3D11RenderTargetView* target, int32_t ox,
                  int32_t oy, int32_t w, int32_t h) {
        if (!holeMapPs_ || !exCb_) return false;
        const float k[16] = {0, 0, 0, 0, static_cast<float>(ox), static_cast<float>(oy), 0, 0};
        c->UpdateSubresource(exCb_, 0, nullptr, k, 0, 0);
        const int32_t rect[1][4] = {{0, 0, w, h}};
        return copy(c, holeMapPs_, msDepth, target, rect, 1, exCb_);
    }
    // 0.9.16: the mixed-sample map of `msDepth` (w x h from 0, 0) into `target` (R8: 1 mixed); `a`, `b` the depth's
    // terms (depth = a + b / distance), `rel` the distances' spread over the nearest that makes a pixel mixed.
    bool mixed_map(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msDepth, ID3D11RenderTargetView* target, int32_t w,
                   int32_t h, float a, float b, float rel) {
        if (!mixedPs_ || !exCb_) return false;
        const float k[16] = {0, 0, 0, 0, a, b, rel, 0};
        c->UpdateSubresource(exCb_, 0, nullptr, k, 0, 0);
        const int32_t rect[1][4] = {{0, 0, w, h}};
        return copy(c, mixedPs_, msDepth, target, rect, 1, exCb_);
    }
    // Sample 0 of `msColour` as luminance into `target` (R16_FLOAT or R32_FLOAT) over `rect`.
    bool luma_copy(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msColour, ID3D11RenderTargetView* target,
                   const int32_t (&rect)[4]) {
        return copy(c, lumaPs_, msColour, target, &rect, 1);
    }

    // The check's grid: `gx` x `gy` texels from (x0, y0) every (sx, sy) on an eye of w x h. `now` the eye's multisampled
    // scene colour, `before` the frame before's luminance (luma_copy), `motion` and `depth` the vectors made for this
    // frame (R16G16_FLOAT, R32_FLOAT at the eye's 0, 0). Copied into a staging texture of its own (returned, or null):
    // three RGBA32F texels a grid texel (read()). `ui` (0.9.9, may be null): the eye's UI coverage; a texel under the
    // HUD reads as off the eye (not judged: the HUD doesn't move with the vectors, the UI mask holds it).
    // `alt` (0.9.10, may be null): what the misses' alternatives need (FitAlt); five RGBA32F texels a grid texel then.
    // `jitterShift` (0.9.12, may be null): the frame before's jitter minus this frame's, pixels: every fetch of the frame
    // before through a jitter-free vector (and at the texel itself) moved by it.
    struct FitAlt {
        ID3D11ShaderResourceView* framegen = nullptr;  // this frame's frame generation vectors of the same view
        ID3D11Buffer* camera = nullptr;                // cbCamera this frame (a 320-byte constant buffer, GPU copy)
        ID3D11Buffer* cameraBefore = nullptr;          // ... at the check's first frame (the helper's frame before)
        double terms[2] = {};                          // depth = terms[0] + terms[1] / distance
        bool columnMajor = false;                      // cbCamera's matrices stored transposed
    };
    ID3D11Texture2D* fit(ID3D11DeviceContext* c, ID3D11ShaderResourceView* now, ID3D11ShaderResourceView* before,
                         ID3D11ShaderResourceView* motion, ID3D11ShaderResourceView* depth, uint32_t gx, uint32_t gy,
                         uint32_t x0, uint32_t y0, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h,
                         ID3D11ShaderResourceView* ui = nullptr, const FitAlt* alt = nullptr,
                         const float* jitterShift = nullptr) {
        if (!fitCs_ || !now || !before || !motion || !depth || !gx || !gy)
            return nullptr;
        D3D11_TEXTURE2D_DESC td = {kFitTexels * gx,
                                   gy,
                                   1,
                                   1,
                                   DXGI_FORMAT_R32G32B32A32_FLOAT,
                                   {1, 0},
                                   D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_UNORDERED_ACCESS,
                                   0,
                                   0};
        if (!out_ || outW_ != gx || outH_ != gy) {
            drop(outUav_);
            drop(out_);
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &out_)) ||
                FAILED(device_->CreateUnorderedAccessView(out_, nullptr, &outUav_))) {
                drop(outUav_);
                drop(out_);
                return nullptr;
            }
            outW_ = gx;
            outH_ = gy;
        }
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging)))
            return nullptr;
        struct K {
            int32_t i[8];
            float terms[4];
            int32_t flags[4];
            float shift[4];
        } k = {{static_cast<int32_t>(gx), static_cast<int32_t>(gy), static_cast<int32_t>(x0), static_cast<int32_t>(y0),
                static_cast<int32_t>(sx), static_cast<int32_t>(sy), static_cast<int32_t>(w), static_cast<int32_t>(h)},
               {},
               {},
               {jitterShift ? jitterShift[0] : 0.0f, jitterShift ? jitterShift[1] : 0.0f, 0, 0}};
        const PredicateOff np(c);
        ID3D11Buffer* cams[2] = {};
        if (alt) {
            k.terms[0] = static_cast<float>(alt->terms[0]);
            k.terms[1] = static_cast<float>(alt->terms[1]);
            k.flags[0] = alt->framegen ? 1 : 0;
            k.flags[1] = alt->camera && alt->cameraBefore ? 1 : 0;
            k.flags[2] = alt->columnMajor ? 1 : 0;
            if (k.flags[1]) {
                cams[0] = alt->camera;
                cams[1] = alt->cameraBefore;
            }
        }
        ID3D11ComputeShader* oldCs = nullptr;
        ID3D11ClassInstance* oldInst[16] = {};
        UINT nInst = 16;
        c->CSGetShader(&oldCs, oldInst, &nInst);
        ID3D11Buffer* oldCb[3] = {};
        c->CSGetConstantBuffers(0, 3, oldCb);
        ID3D11ShaderResourceView* oldSrv[6] = {};
        c->CSGetShaderResources(0, 6, oldSrv);
        ID3D11UnorderedAccessView* oldUav = nullptr;
        c->CSGetUnorderedAccessViews(0, 1, &oldUav);
        ID3D11SamplerState* oldSampler = nullptr;
        c->CSGetSamplers(0, 1, &oldSampler);
        Om om;
        save_om(c, om);
        c->OMSetRenderTargets(0, nullptr, nullptr);  // (a source still bound as a target would read as nothing)
        c->UpdateSubresource(cb_, 0, nullptr, &k, 0, 0);
        c->CSSetShader(fitCs_, nullptr, 0);
        ID3D11Buffer* cbs[3] = {cb_, cams[0], cams[1]};
        c->CSSetConstantBuffers(0, 3, cbs);
        ID3D11ShaderResourceView* in[6] = {now, before, motion, depth, ui, alt ? alt->framegen : nullptr};
        c->CSSetShaderResources(0, 6, in);
        c->CSSetUnorderedAccessViews(0, 1, &outUav_, nullptr);
        c->CSSetSamplers(0, 1, &sampler_);
        c->Dispatch((gx + 7) / 8, (gy + 7) / 8, 1);
        const UINT keep = static_cast<UINT>(-1);
        c->CSSetUnorderedAccessViews(0, 1, &oldUav, &keep);
        c->CSSetShaderResources(0, 6, oldSrv);
        c->CSSetConstantBuffers(0, 3, oldCb);
        c->CSSetSamplers(0, 1, &oldSampler);
        c->CSSetShader(oldCs, oldInst, nInst);
        restore_om(c, om);
        drop(oldCs);
        for (UINT i = 0; i < nInst && i < 16; ++i)
            drop(oldInst[i]);
        for (ID3D11Buffer*& b : oldCb) drop(b);
        for (ID3D11ShaderResourceView*& v : oldSrv)
            drop(v);
        drop(oldUav);
        drop(oldSampler);
        c->CopyResource(staging, out_);
        return staging;
    }
    // A check's read back, never waiting (`wait` only in tests): true with `out` filled (staging released), false while
    // the GPU isn't done. The texels' places from the same grid.
    static bool read(ID3D11DeviceContext* c, ID3D11Texture2D*& staging, uint32_t gx, uint32_t gy, uint32_t x0,
                     uint32_t y0, uint32_t sx, uint32_t sy, std::vector<FgenSample>& out, bool wait = false,
                     HRESULT* result = nullptr) {
        if (!staging)
            return false;
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = c->Map(staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (result)
            *result = hr;
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        out.clear();
        if (SUCCEEDED(hr) && m.pData) {
            out.reserve(static_cast<size_t>(gx) * gy);
            for (uint32_t y = 0; y < gy; ++y) {
                const auto* row = reinterpret_cast<const float*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
                for (uint32_t x = 0; x < gx; ++x) {
                    const float* a = row + 4 * kFitTexels * x;
                    FgenSample s;
                    s.lNow = a[0];
                    s.lVec = a[1];
                    s.lZero = a[2];
                    s.contrast = a[3];
                    s.depth = a[4];
                    s.vx = a[5];
                    s.vy = a[6];
                    s.inside = a[7] > 0.5f;
                    std::memcpy(s.lNear, a + 8, sizeof(s.lNear));
                    s.nearRead = true;
                    s.lHead = a[12];
                    s.lWorld = a[13];
                    s.hx = a[14];
                    s.hy = a[15];
                    s.wx = a[16];
                    s.wy = a[17];
                    s.headRead = a[18] > 0.5f && std::isfinite(s.lHead);
                    s.worldRead = a[19] > 0.5f && std::isfinite(s.lWorld);
                    s.px = x0 + x * sx;
                    s.py = y0 + y * sy;
                    s.gi = x;
                    s.gj = y;
                    out.push_back(s);
                }
            }
            c->Unmap(staging, 0);
        }
        drop(staging);
        return true;
    }

    // ---- 0.9.9: the UI mask ----

    // The format of the coverage target: A8 (one byte, blendable), else R8G8B8A8 where A8 can't be a blended target.
    static DXGI_FORMAT ui_coverage_format(ID3D11Device* device) {
        UINT support = 0;
        const UINT need = D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_BLENDABLE |
                          D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_TEXTURE2D;
        if (device && SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_A8_UNORM, &support)) && (support & need) == need)
            return DXGI_FORMAT_A8_UNORM;
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    // The UI mask's shaders and blend state, once per device. False: they couldn't be made (no UI mask).
    bool ui_tools(ID3D11Device* device) {
        if (uiBlend_)
            return true;
        if (uiFailed_ || !device)
            return false;
        static const char kVsSrc[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
})";
        // The coverage of a region (src, the coverage's texels) into the mask's (dst, the atlas's pixels): 1 - alpha.
        static const char kCompose[] = R"(
cbuffer U : register(b0) { float4 dst; float4 src; };
Texture2D<float4> cov : register(t0);
float PS(float4 p : SV_Position) : SV_Target {
    float2 q = src.xy + (p.xy - dst.xy) * src.zw / dst.zw;
    uint w, h;
    cov.GetDimensions(w, h);
    int2 t = clamp(int2(floor(q)), int2(0, 0), int2(w, h) - 1);
    return 1 - cov.Load(int3(t, 0)).a;
})";
        // The cross-check's grid: before the HUD's draw the eye's scene colour (sample 0) at each grid texel; after it the
        // same, with the coverage there, and over the focus view its coverage and the eye's at the same eye point.
        static const char kGrid[] = R"(
cbuffer G : register(b0) { int4 grid; float4 eye; float4 f; float4 fv; };
Texture2DMS<float4> scene : register(t0);
Texture2D<float4> cov : register(t1);
Texture2D<float4> before : register(t2);
RWTexture2D<float4> outTex : register(u0);
float2 at(float4 r, uint2 id) { return r.xy + (float2(id) + 0.5) * r.zw / float2(grid.xy); }
float covAt(float2 q) {
    uint w, h;
    cov.GetDimensions(w, h);
    return cov.Load(int3(clamp(int2(floor(q)), int2(0, 0), int2(w, h) - 1), 0)).a;
}
[numthreads(8, 8, 1)]
void Before(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.x || id.y >= (uint)grid.y) return;
    outTex[id.xy] = scene.Load(int2(at(eye, id.xy)), 0);
}
[numthreads(8, 8, 1)]
void After(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.x || id.y >= (uint)grid.y) return;
    float2 p = at(eye, id.xy);
    float3 a = scene.Load(int2(p), 0).rgb, b = before.Load(int3(id.xy, 0)).rgb;
    float3 d = abs(a - b);
    float3 m = max(abs(a), abs(b));
    float2 q = at(fv, id.xy);
    float2 e = f.xy + (q - fv.xy) * f.zw / fv.zw;
    outTex[int2(id.x * 2, id.y)] = float4(covAt(p), max(d.x, max(d.y, d.z)), max(m.x, max(m.y, m.z)), 0);
    outTex[int2(id.x * 2 + 1, id.y)] = float4(covAt(q), covAt(e), 0, 0);
})";
        std::vector<uint8_t> vs, ps, before, after;
        bool ok = compile(kVsSrc, sizeof(kVsSrc) - 1, "VS", "vs_5_0", vs) &&
                  compile(kCompose, sizeof(kCompose) - 1, "PS", "ps_5_0", ps);
        const bool cs = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 &&
                        compile(kGrid, sizeof(kGrid) - 1, "Before", "cs_5_0", before) &&
                        compile(kGrid, sizeof(kGrid) - 1, "After", "cs_5_0", after);
        D3D11_BLEND_DESC bd = {};
        D3D11_RENDER_TARGET_BLEND_DESC& b = bd.RenderTarget[0];
        b.BlendEnable = TRUE;  // max: the largest coverage of the HUD's fragments, from the target cleared to 0
        b.SrcBlend = b.DestBlend = b.SrcBlendAlpha = b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_MAX;
        b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
        D3D11_RASTERIZER_DESC rs{};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        const D3D11_BUFFER_DESC cb = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ok = ok && SUCCEEDED(device->CreateVertexShader(vs.data(), vs.size(), nullptr, &uiVs_)) &&
             SUCCEEDED(device->CreatePixelShader(ps.data(), ps.size(), nullptr, &uiComposePs_)) &&
             SUCCEEDED(device->CreateRasterizerState(&rs, &uiRaster_)) &&
             SUCCEEDED(device->CreateBuffer(&cb, nullptr, &uiCb_)) &&
             SUCCEEDED(device->CreateBlendState(&bd, &uiBlend_));
        if (ok && cs && (FAILED(device->CreateComputeShader(before.data(), before.size(), nullptr, &uiBeforeCs_)) ||
                         FAILED(device->CreateComputeShader(after.data(), after.size(), nullptr, &uiAfterCs_)))) {
            drop(uiBeforeCs_);
            drop(uiAfterCs_);
        }
        if (!ok) {
            ui_release();
            uiFailed_ = true;
            return false;
        }
        uiDevice_ = device;
        return true;
    }
    bool ui_can_check() const { return uiAfterCs_ != nullptr; }

    // The focus view's pass of the redraw: the game's viewport mapped onto the focus view, a scissor on it, a rasterizer
    // with the scissor on (the game's otherwise alike), the pixel shader's pixel-position twin with its constants.
    struct UiFocus {
        D3D11_VIEWPORT viewport = {};
        D3D11_RECT scissor = {};
        ID3D11RasterizerState* raster = nullptr;  // null: the game's
        ID3D11PixelShader* ps = nullptr;          // null: the game's (else with the game's class instances)
        ID3D11Buffer* psCb = nullptr;             // with ps: bound at psCbSlot
        UINT psCbSlot = 0;
    };
    // The game's draw `call` again with the game's state into `coverage` (single-sampled; no depth): the eye as the game
    // drew it, then (`focus`) the focus view. `clear`: the target cleared to 0 first. The mod's blend (alpha MAX, alpha
    // alone written). The context's state as it was afterwards.
    bool ui_redraw(ID3D11DeviceContext* c, const SqvfrDrawCall& call, ID3D11RenderTargetView* coverage, bool clear,
                   const UiFocus* focus) {
        if (!uiBlend_ || !coverage)
            return false;
        Saved s;
        save(c, s);
        ID3D11Buffer* oldCb = nullptr;
        const bool cbSwap = focus && focus->ps && focus->psCb;
        if (cbSwap)
            c->PSGetConstantBuffers(focus->psCbSlot, 1, &oldCb);
        if (clear) {  // (the clear outside the game's predicate; the redraw under it, as the game's own draw)
            c->SetPredication(nullptr, FALSE);
            const float zero[4] = {};
            c->ClearRenderTargetView(coverage, zero);
            c->SetPredication(s.predicate, s.predicateValue);
        }
        c->OMSetRenderTargets(1, &coverage, nullptr);
        const float factor[4] = {};
        c->OMSetBlendState(uiBlend_, factor, 0xffffffffu);
        bool ok = issue(c, call);
        if (ok && focus) {
            if (focus->raster)
                c->RSSetState(focus->raster);
            c->RSSetViewports(1, &focus->viewport);
            c->RSSetScissorRects(1, &focus->scissor);
            if (focus->ps) {
                c->PSSetShader(focus->ps, s.inst[4], s.nInst[4]);
                if (focus->psCb)
                    c->PSSetConstantBuffers(focus->psCbSlot, 1, &focus->psCb);
            }
            ok = issue(c, call);
        }
        if (cbSwap) {
            c->PSSetConstantBuffers(focus->psCbSlot, 1, &oldCb);
            drop(oldCb);
        }
        restore(c, s);
        return ok;
    }
    // A draw's call again, as it was made (false: a kind that can't be).
    static bool issue(ID3D11DeviceContext* c, const SqvfrDrawCall& call) {
        switch (call.entry) {
            case SQVFR_D3D11_DRAW_INDEXED: c->DrawIndexed(call.count, call.start, call.baseVertex); return true;
            case SQVFR_D3D11_DRAW: c->Draw(call.count, call.start); return true;
            case SQVFR_D3D11_DRAW_INDEXED_INSTANCED:
                c->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
                return true;
            case SQVFR_D3D11_DRAW_INSTANCED:
                c->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
                return true;
            case SQVFR_D3D11_DRAW_INDEXED_INSTANCED_INDIRECT:
                if (!call.indirect)
                    return false;
                c->DrawIndexedInstancedIndirect(static_cast<ID3D11Buffer*>(call.indirect), call.indirectOffset);
                return true;
            case SQVFR_D3D11_DRAW_INSTANCED_INDIRECT:
                if (!call.indirect)
                    return false;
                c->DrawInstancedIndirect(static_cast<ID3D11Buffer*>(call.indirect), call.indirectOffset);
                return true;
            case SQVFR_D3D11_DRAW_AUTO: c->DrawAuto(); return true;
            default: return false;
        }
    }

    // One region of the mask: the atlas's pixels `dst` (x, y, w, h) from the coverage's texels `src`; a null coverage
    // leaves the region as cleared (no UI).
    struct UiRegion {
        ID3D11ShaderResourceView* coverage = nullptr;
        float dst[4] = {};
        float src[4] = {};
    };
    // The mask (R8: 1 - coverage) cleared to 1, then each region drawn. The context's state as it was afterwards.
    bool ui_compose(ID3D11DeviceContext* c, ID3D11RenderTargetView* mask, const UiRegion* regions, uint32_t n) {
        if (!uiComposePs_ || !mask)
            return false;
        Saved s;
        save(c, s);
        // (predication covers clears too: the caller's predicate off first, or the mask may keep last frame's texels)
        c->SetPredication(nullptr, FALSE);
        const float one[4] = {1, 1, 1, 1};
        c->ClearRenderTargetView(mask, one);
        c->IASetInputLayout(nullptr);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(uiVs_, nullptr, 0);
        c->HSSetShader(nullptr, nullptr, 0);
        c->DSSetShader(nullptr, nullptr, 0);
        c->GSSetShader(nullptr, nullptr, 0);
        c->PSSetShader(uiComposePs_, nullptr, 0);
        c->RSSetState(uiRaster_);
        c->OMSetRenderTargets(1, &mask, nullptr);
        c->OMSetDepthStencilState(nullptr, 0);
        c->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        c->PSSetConstantBuffers(0, 1, &uiCb_);
        for (uint32_t i = 0; i < n; ++i) {
            const UiRegion& r = regions[i];
            if (!r.coverage || r.dst[2] <= 0 || r.dst[3] <= 0 || r.src[2] <= 0 || r.src[3] <= 0)
                continue;
            float k[16] = {r.dst[0], r.dst[1], r.dst[2], r.dst[3], r.src[0], r.src[1], r.src[2], r.src[3]};
            c->UpdateSubresource(uiCb_, 0, nullptr, k, 0, 0);
            c->PSSetShaderResources(0, 1, &r.coverage);
            const D3D11_VIEWPORT vp = {r.dst[0], r.dst[1], r.dst[2], r.dst[3], 0, 1};
            c->RSSetViewports(1, &vp);
            c->Draw(3, 0);
        }
        ID3D11ShaderResourceView* none = nullptr;
        c->PSSetShaderResources(0, 1, &none);
        restore(c, s);
        return true;
    }

    // The cross-check's grid: `gx` x `gy` texels over the eye's rect (`eye`: x, y, w, h in the scene target), and as many
    // over the focus view (`fv`, in the room) with `f` its rect on the eye.
    struct UiGrid {
        uint32_t gx = 0, gy = 0;
        float eye[4] = {}, f[4] = {}, fv[4] = {};
    };
    // Before the HUD's draw: the eye's scene colour (`msScene`, sample 0) at the grid, kept on the GPU.
    bool ui_grid_before(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msScene, const UiGrid& g) {
        if (!uiBeforeCs_ || !msScene || !g.gx || !g.gy || !ui_grid_textures(g.gx, g.gy))
            return false;
        const PredicateOff np(c);
        ui_grid_constants(c, g);
        ID3D11ShaderResourceView* in[3] = {msScene, nullptr, nullptr};
        run_cs(c, uiBeforeCs_, in, uiBeforeUav_, g.gx, g.gy);
        return true;
    }
    // After it (and the redraw): the grid's texels (two RGBA32F each, ui_read) copied into a staging texture of its own
    // (returned, or null).
    ID3D11Texture2D* ui_grid_after(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msScene,
                                   ID3D11ShaderResourceView* coverage, const UiGrid& g) {
        if (!uiAfterCs_ || !msScene || !coverage || !uiBeforeSrv_ || uiGridW_ != g.gx || uiGridH_ != g.gy)
            return nullptr;
        D3D11_TEXTURE2D_DESC td = {};
        uiOut_->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(uiDevice_->CreateTexture2D(&td, nullptr, &staging)))
            return nullptr;
        const PredicateOff np(c);
        ui_grid_constants(c, g);
        ID3D11ShaderResourceView* in[3] = {msScene, coverage, uiBeforeSrv_};
        run_cs(c, uiAfterCs_, in, uiOutUav_, g.gx, g.gy);
        c->CopyResource(staging, uiOut_);
        return staging;
    }
    // A grid's read back, never waiting (`wait` only in tests): true with `out` filled (staging released), false while
    // the GPU isn't done.
    static bool ui_read(ID3D11DeviceContext* c, ID3D11Texture2D*& staging, uint32_t gx, uint32_t gy,
                        std::vector<FgenUiSample>& out, bool wait = false, HRESULT* result = nullptr) {
        if (!staging)
            return false;
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = c->Map(staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (result)
            *result = hr;
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        out.clear();
        if (SUCCEEDED(hr) && m.pData) {
            out.reserve(static_cast<size_t>(gx) * gy);
            for (uint32_t y = 0; y < gy; ++y) {
                const auto* row = reinterpret_cast<const float*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
                for (uint32_t x = 0; x < gx; ++x) {
                    const float* a = row + 8 * x;
                    FgenUiSample s;
                    s.cover = a[0];
                    s.diff = a[1];
                    s.mag = a[2];
                    s.coverFocus = a[4];
                    s.coverEyeAt = a[5];
                    out.push_back(s);
                }
            }
            c->Unmap(staging, 0);
        }
        drop(staging);
        return true;
    }

    void ui_release() {
        drop(uiVs_);
        drop(uiComposePs_);
        drop(uiRaster_);
        drop(uiCb_);
        drop(uiBlend_);
        drop(uiBeforeCs_);
        drop(uiAfterCs_);
        drop(uiBeforeUav_);
        drop(uiBeforeSrv_);
        drop(uiBefore_);
        drop(uiOutUav_);
        drop(uiOut_);
        uiGridW_ = uiGridH_ = 0;
        uiDevice_ = nullptr;
        uiFailed_ = false;
    }

    void release() {
        ui_release();
        drop(vs_);
        drop(depthPs_);
        drop(depthExPs_);
        drop(holeMapPs_);
        drop(mixedPs_);
        drop(exCb_);
        drop(lumaPs_);
        drop(fitCs_);
        drop(raster_);
        drop(depth_);
        drop(sampler_);
        drop(cb_);
        drop(outUav_);
        drop(out_);
        outW_ = outH_ = 0;
        device_ = nullptr;
        failed_ = false;
    }

    template <class T>
    static void drop(T*& p) {
        if (p)
            p->Release();
        p = nullptr;
    }

    static constexpr uint32_t kFitTexels = 5;  // RGBA32F texels a grid texel in the check's output

  private:
    static bool compile(const char* source, size_t size, const char* entry, const char* profile,
                        std::vector<uint8_t>& out) {
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        const bool ok = SUCCEEDED(D3DCompile(source, size, "ac_fgen", nullptr, nullptr, entry, profile,
                                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)) &&
                        code;
        if (ok) {
            const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
            out.assign(b, b + code->GetBufferSize());
        }
        drop(code);
        drop(errors);
        return ok;
    }

    // The output merger: targets, depth, UAVs (slots 0-7), as the game had them.
    struct Om {
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    };
    static void save_om(ID3D11DeviceContext* c, Om& o) {
        c->OMGetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, o.rtvs, &o.dsv, 0,
                                                     D3D11_PS_CS_UAV_REGISTER_COUNT, o.uavs);
    }
    static void restore_om(ID3D11DeviceContext* c, Om& o) {
        UINT nRtv = 0, first = D3D11_PS_CS_UAV_REGISTER_COUNT, last = 0;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            if (o.rtvs[i])
                nRtv = i + 1;
        for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i)
            if (o.uavs[i]) {
                first = std::min(first, i);
                last = i + 1;
            }
        if (first < last && first >= nRtv) {
            const UINT keep[D3D11_PS_CS_UAV_REGISTER_COUNT] = {
                static_cast<UINT>(-1), static_cast<UINT>(-1), static_cast<UINT>(-1), static_cast<UINT>(-1),
                static_cast<UINT>(-1), static_cast<UINT>(-1), static_cast<UINT>(-1), static_cast<UINT>(-1)};
            c->OMSetRenderTargetsAndUnorderedAccessViews(nRtv, o.rtvs, o.dsv, first, last - first, o.uavs + first,
                                                         keep);
        } else {
            c->OMSetRenderTargets(nRtv, o.rtvs, o.dsv);
        }
        for (ID3D11RenderTargetView*& r : o.rtvs)
            drop(r);
        drop(o.dsv);
        for (ID3D11UnorderedAccessView*& u : o.uavs)
            drop(u);
    }

    // A full-screen pixel shader `ps` reading `src` at t0 into `target` over each rect (its viewport: the same texels).
    bool copy(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11ShaderResourceView* src,
              ID3D11RenderTargetView* target, const int32_t (*rects)[4], uint32_t n, ID3D11Buffer* cb = nullptr) {
        if (!vs_ || !ps || !src || !target || !rects || !n)
            return false;
        Saved s;
        save(c, s);
        c->IASetInputLayout(nullptr);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vs_, nullptr, 0);
        c->HSSetShader(nullptr, nullptr, 0);
        c->DSSetShader(nullptr, nullptr, 0);
        c->GSSetShader(nullptr, nullptr, 0);
        c->PSSetShader(ps, nullptr, 0);
        c->RSSetState(raster_);
        c->SetPredication(nullptr, FALSE);
        c->OMSetRenderTargets(1, &target, nullptr);  // (first: the source may have been bound as the game's target)
        c->PSSetShaderResources(0, 1, &src);
        if (cb) c->PSSetConstantBuffers(0, 1, &cb);  // (the saved state puts the game's back)
        c->OMSetDepthStencilState(depth_, 0);
        const float factor[4] = {};
        c->OMSetBlendState(nullptr, factor, 0xffffffffu);
        for (uint32_t i = 0; i < n; ++i) {
            const int32_t* r = rects[i];
            if (r[2] <= 0 || r[3] <= 0)
                continue;
            const D3D11_VIEWPORT vp = {static_cast<float>(r[0]),
                                       static_cast<float>(r[1]),
                                       static_cast<float>(r[2]),
                                       static_cast<float>(r[3]),
                                       0.0f,
                                       1.0f};
            c->RSSetViewports(1, &vp);
            c->Draw(3, 0);
        }
        ID3D11ShaderResourceView* none = nullptr;
        c->PSSetShaderResources(0, 1, &none);
        restore(c, s);
        return true;
    }

    // 0.9.9: the grid's textures (the before kept on the GPU, the out copied to staging), made once per grid size.
    bool ui_grid_textures(uint32_t gx, uint32_t gy) {
        if (uiBefore_ && uiGridW_ == gx && uiGridH_ == gy)
            return true;
        drop(uiBeforeUav_);
        drop(uiBeforeSrv_);
        drop(uiBefore_);
        drop(uiOutUav_);
        drop(uiOut_);
        uiGridW_ = uiGridH_ = 0;
        D3D11_TEXTURE2D_DESC td = {gx, gy, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        bool ok = uiDevice_ && SUCCEEDED(uiDevice_->CreateTexture2D(&td, nullptr, &uiBefore_)) &&
                  SUCCEEDED(uiDevice_->CreateUnorderedAccessView(uiBefore_, nullptr, &uiBeforeUav_)) &&
                  SUCCEEDED(uiDevice_->CreateShaderResourceView(uiBefore_, nullptr, &uiBeforeSrv_));
        td.Width = 2 * gx;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        ok = ok && SUCCEEDED(uiDevice_->CreateTexture2D(&td, nullptr, &uiOut_)) &&
             SUCCEEDED(uiDevice_->CreateUnorderedAccessView(uiOut_, nullptr, &uiOutUav_));
        if (!ok) {
            drop(uiBeforeUav_);
            drop(uiBeforeSrv_);
            drop(uiBefore_);
            drop(uiOutUav_);
            drop(uiOut_);
            return false;
        }
        uiGridW_ = gx;
        uiGridH_ = gy;
        return true;
    }
    void ui_grid_constants(ID3D11DeviceContext* c, const UiGrid& g) {
        struct K {
            int32_t grid[4];
            float eye[4], f[4], fv[4];
        } k = {{static_cast<int32_t>(g.gx), static_cast<int32_t>(g.gy), 0, 0}, {}, {}, {}};
        std::memcpy(k.eye, g.eye, sizeof(k.eye));
        std::memcpy(k.f, g.f, sizeof(k.f));
        std::memcpy(k.fv, g.fv, sizeof(k.fv));
        c->UpdateSubresource(uiCb_, 0, nullptr, &k, 0, 0);
    }
    // A dispatch of `cs` (`gx` x `gy` threads, groups of 8 x 8) with uiCb_ at b0, `in` at t0-t2 and `uav` at u0; the
    // compute stage's state and the output merger's (unbound for it: a source bound as a target reads as nothing) put
    // back after.
    void run_cs(ID3D11DeviceContext* c, ID3D11ComputeShader* cs, ID3D11ShaderResourceView* const (&in)[3],
                ID3D11UnorderedAccessView* uav, uint32_t gx, uint32_t gy) {
        ID3D11ComputeShader* oldCs = nullptr;
        ID3D11ClassInstance* oldInst[16] = {};
        UINT nInst = 16;
        c->CSGetShader(&oldCs, oldInst, &nInst);
        ID3D11Buffer* oldCb = nullptr;
        c->CSGetConstantBuffers(0, 1, &oldCb);
        ID3D11ShaderResourceView* oldSrv[3] = {};
        c->CSGetShaderResources(0, 3, oldSrv);
        ID3D11UnorderedAccessView* oldUav = nullptr;
        c->CSGetUnorderedAccessViews(0, 1, &oldUav);
        Om om;
        save_om(c, om);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        c->CSSetShader(cs, nullptr, 0);
        c->CSSetConstantBuffers(0, 1, &uiCb_);
        c->CSSetShaderResources(0, 3, in);
        c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        c->Dispatch((gx + 7) / 8, (gy + 7) / 8, 1);
        const UINT keep = static_cast<UINT>(-1);
        c->CSSetUnorderedAccessViews(0, 1, &oldUav, &keep);
        c->CSSetShaderResources(0, 3, oldSrv);
        c->CSSetConstantBuffers(0, 1, &oldCb);
        c->CSSetShader(oldCs, oldInst, nInst);
        restore_om(c, om);
        drop(oldCs);
        for (UINT i = 0; i < nInst && i < 16; ++i)
            drop(oldInst[i]);
        drop(oldCb);
        for (ID3D11ShaderResourceView*& v : oldSrv)
            drop(v);
        drop(oldUav);
    }

    struct Saved {
        ID3D11InputLayout* layout = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ID3D11VertexShader* vs = nullptr;
        ID3D11HullShader* hs = nullptr;
        ID3D11DomainShader* ds = nullptr;
        ID3D11GeometryShader* gs = nullptr;
        ID3D11PixelShader* ps = nullptr;
        ID3D11ClassInstance* inst[5][16] = {};
        UINT nInst[5] = {};
        ID3D11ShaderResourceView* psSrv = nullptr;
        ID3D11Buffer* psCb = nullptr;  // (0.9.9: the pixel shader's constant buffer 0, the UI mask's compose)
        ID3D11RasterizerState* raster = nullptr;
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nRects = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        Om om;
        ID3D11DepthStencilState* depth = nullptr;
        UINT stencilRef = 0;
        ID3D11BlendState* blend = nullptr;
        float factor[4] = {};
        UINT sampleMask = 0;
        ID3D11Predicate* predicate = nullptr;
        BOOL predicateValue = FALSE;
    };
    static void save(ID3D11DeviceContext* c, Saved& s) {
        c->IAGetInputLayout(&s.layout);
        c->IAGetPrimitiveTopology(&s.topology);
        for (UINT& n : s.nInst)
            n = 16;
        c->VSGetShader(&s.vs, s.inst[0], &s.nInst[0]);
        c->HSGetShader(&s.hs, s.inst[1], &s.nInst[1]);
        c->DSGetShader(&s.ds, s.inst[2], &s.nInst[2]);
        c->GSGetShader(&s.gs, s.inst[3], &s.nInst[3]);
        c->PSGetShader(&s.ps, s.inst[4], &s.nInst[4]);
        c->PSGetShaderResources(0, 1, &s.psSrv);
        c->PSGetConstantBuffers(0, 1, &s.psCb);
        c->RSGetState(&s.raster);
        c->RSGetViewports(&s.nVps, s.vps);
        c->RSGetScissorRects(&s.nRects, s.rects);
        save_om(c, s.om);
        c->OMGetDepthStencilState(&s.depth, &s.stencilRef);
        c->OMGetBlendState(&s.blend, s.factor, &s.sampleMask);
        c->GetPredication(&s.predicate, &s.predicateValue);
    }
    static void restore(ID3D11DeviceContext* c, Saved& s) {
        c->IASetInputLayout(s.layout);
        c->IASetPrimitiveTopology(s.topology);
        c->VSSetShader(s.vs, s.inst[0], s.nInst[0]);
        c->HSSetShader(s.hs, s.inst[1], s.nInst[1]);
        c->DSSetShader(s.ds, s.inst[2], s.nInst[2]);
        c->GSSetShader(s.gs, s.inst[3], s.nInst[3]);
        c->PSSetShader(s.ps, s.inst[4], s.nInst[4]);
        c->RSSetState(s.raster);
        c->RSSetViewports(s.nVps, s.vps);
        c->RSSetScissorRects(s.nRects, s.rects);
        restore_om(c, s.om);  // (before the resource: a view the game binds as both stays the game's way)
        c->PSSetShaderResources(0, 1, &s.psSrv);
        c->PSSetConstantBuffers(0, 1, &s.psCb);
        c->OMSetDepthStencilState(s.depth, s.stencilRef);
        c->OMSetBlendState(s.blend, s.factor, s.sampleMask);
        c->SetPredication(s.predicate, s.predicateValue);
        drop(s.layout);
        drop(s.vs);
        drop(s.hs);
        drop(s.ds);
        drop(s.gs);
        drop(s.ps);
        for (int k = 0; k < 5; ++k)
            for (UINT i = 0; i < s.nInst[k] && i < 16; ++i)
                drop(s.inst[k][i]);
        drop(s.psSrv);
        drop(s.psCb);
        drop(s.raster);
        drop(s.depth);
        drop(s.blend);
        drop(s.predicate);
    }

    ID3D11Device* device_ = nullptr;  // (not held: the session's, W0's reference)
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* depthPs_ = nullptr;
    ID3D11PixelShader* depthExPs_ = nullptr;  // 0.9.15: the upscaler's depth variants and the mask hole
    ID3D11PixelShader* holeMapPs_ = nullptr;
    ID3D11PixelShader* mixedPs_ = nullptr;  // 0.9.16
    ID3D11Buffer* exCb_ = nullptr;
    ID3D11PixelShader* lumaPs_ = nullptr;
    ID3D11ComputeShader* fitCs_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11DepthStencilState* depth_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11Texture2D* out_ = nullptr;
    ID3D11UnorderedAccessView* outUav_ = nullptr;
    uint32_t outW_ = 0, outH_ = 0;
    bool failed_ = false;
    // 0.9.9: the UI mask's.
    ID3D11Device* uiDevice_ = nullptr;  // (not held)
    ID3D11VertexShader* uiVs_ = nullptr;
    ID3D11PixelShader* uiComposePs_ = nullptr;
    ID3D11RasterizerState* uiRaster_ = nullptr;
    ID3D11Buffer* uiCb_ = nullptr;
    ID3D11BlendState* uiBlend_ = nullptr;
    ID3D11ComputeShader* uiBeforeCs_ = nullptr;
    ID3D11ComputeShader* uiAfterCs_ = nullptr;
    ID3D11Texture2D* uiBefore_ = nullptr;
    ID3D11UnorderedAccessView* uiBeforeUav_ = nullptr;
    ID3D11ShaderResourceView* uiBeforeSrv_ = nullptr;
    ID3D11Texture2D* uiOut_ = nullptr;
    ID3D11UnorderedAccessView* uiOutUav_ = nullptr;
    uint32_t uiGridW_ = 0, uiGridH_ = 0;
    bool uiFailed_ = false;
};

}  // namespace acmod
