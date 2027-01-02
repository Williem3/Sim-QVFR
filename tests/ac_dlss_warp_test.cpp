// Assetto Corsa's mod 0.9.11 (sim-qvfr-ac.dll, built with the SDK alone) on a WARP device through the core's real hooks,
// its real vector helper and its real upscaler service, NGX replaced by the service's fake (no NVIDIA runtime on WARP):
// the live path of the mod's upscaler (ac_upscale=1, ac_w4=1). A synthetic frame of the game's shape (as
// ac_framegen_warp_test's: cbCamera written by Map(WRITE_DISCARD), two planes into the widened 4x MSAA scene and depth),
// the game's projection built from the located FOV the mod jittered (as Assetto Corsa does), the post a resolve (reading
// the multisampled scene colour into an eye-size FP16 target) and an 8-bit pass into the eye's final. Checked:
//  - per frame, once settled: four evaluations in the frame's order (eye, its focus view, the other eye, its focus view);
//    the eyes at their size over the resolve target (in place), the focus views from W4's resolve replay at the render
//    size into the focus view's size; the jitter the service gave each view handed back unchanged;
//  - the result lands where the post reads it: the eye's final is the fake's result tone-mapped everywhere;
//  - the game's state after its resolve draw as it set it (the evaluation in between);
//  - the focus views drawn smaller at the focus scale 50 (Performance): the render size even, the output the focus view's;
//  - the gate lines at the session's end: dlss-inputs PASS (the game's projection read back follows the jitter, eyes and
//    focus views) and its control FAIL as it must, dlaa PASS, dlss-focus PASS, upscaler-switch PASS, fsr CHECK (never
//    chosen);
//  - the service refusing (the fake fails): the eye shown as drawn (the final not the fake's), said;
//  - frame generation on too: framegen_view fresh for the four views in the same frames as the evaluations;
//  - ac_upscale=0 (a new session): nothing evaluated, no start line; the views drawn without jitter.
// 0.9.12 (the fake now copying its colour, stretched, or moving it back by the jitter handed to it):
//  - W4 never replaying (six extra float passes between the resolve and the tone pass) and W4 coming and going (blocks
//    of frames with and without them), at the focus scale 100 and 50: the focus views evaluated every frame their eyes
//    are; the focus picture (the atlas's view 2) the same on both paths and at both scales over a still frame (the
//    transfer reads the upscaled focus colour at the focus view's size, never the room's smaller rectangle);
//  - the dlss-steady control's window at the first still moment after session frame 300 (the fake moving its colour
//    back by the handed jitter: right sign steadier, negated shakier): the window's start said, steady PASS, its
//    control FAIL as it must;
//  - the cars census's copy: an 80-byte constant buffer written by Map(WRITE_DISCARD) copied whole by
//    CopySubresourceRegion into a staging buffer at its place after cbCamera's 320 bytes, read back exactly.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "engine/dlss_settings.h"
#include "engine/upscale_service.h"
#include "engine/vectors_service.h"
#include "games/ac/game.h"
#include "layer/views4_internal.h"
#include "log.h"
#include "mod_api/host_services.h"
#include "mod_api/mod_loader.h"
#include "mod_api/plugin_adapter.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
namespace up = simqvfr::upscale;

namespace {

constexpr char kShaders[] = R"(
cbuffer Camera : register(b0) { float4 cam[20]; };
cbuffer Obj : register(b1) { float4 rectXY; float4 zTone; };
struct V { float4 pos : SV_Position; float2 world : TEXCOORD0; };
V VsPlane(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(0, 1), float2(1, 0), float2(1, 0), float2(0, 1), float2(1, 1)};
    float2 t = c[id];
    float4 w = float4(lerp(rectXY.x, rectXY.z, t.x), lerp(rectXY.y, rectXY.w, t.y), zTone.x, 1);
    float4 v = float4(dot(cam[0], w), dot(cam[1], w), dot(cam[2], w), dot(cam[3], w));
    V o;
    o.pos = float4(dot(cam[4], v), dot(cam[5], v), dot(cam[6], v), dot(cam[7], v));
    o.world = w.xy;
    return o;
}
float4 PsPlane(V v) : SV_Target {
    float s = 0.5 + 0.5 * sin(v.world.x * 23 + zTone.z) * cos(v.world.y * 19 - zTone.z);
    return float4(s * 2.0 + 0.05, s * 1.2 + 0.1, (1 - s) * 1.5 + 0.02, 1) * zTone.y;
}
float4 VsFull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
Texture2DMS<float4> sceneMs : register(t0);
float4 PsResolve(float4 p : SV_Position) : SV_Target {
    int2 q = int2(p.xy);
    float4 c = 0;
    for (int s = 0; s < 4; ++s)
        c += sceneMs.Load(q, s);
    return c * 0.25;
}
Texture2D<float4> res : register(t0);
SamplerState pointClamp : register(s0);
SamplerState linClamp : register(s1);
// 0.9.12: the tone pass and the final as YEBIS lays them out (TEXCOORD0..n then SV_Position, the input at TEXCOORD0),
// so W4 replays them; an extra float pass (SV_Position then TEXCOORD0, as Custom Shaders Patch's) between.
struct T5 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;
            float4 t4 : TEXCOORD4; float4 pos : SV_Position; };
T5 VsTone(uint id : SV_VertexID) {
    T5 o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.t0 = o.t1 = o.t2 = o.t3 = o.t4 = float4(uv, 0, 0);
    return o;
}
struct P5 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float4 t4 : TEXCOORD4; };
float4 PsTone(P5 i) : SV_Target {
    float3 c = res.SampleLevel(pointClamp, i.t0.xy, 0).rgb;
    return float4(c / (1 + c), 1);
}
struct T4 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float4 pos : SV_Position; };
T4 VsFinal(uint id : SV_VertexID) {
    T4 o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.t0 = o.t1 = o.t2 = o.t3 = float4(uv, 0, 0);
    return o;
}
struct P4 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; };
float4 PsCopy(P4 i) : SV_Target { return res.SampleLevel(pointClamp, i.t0.xy, 0); }
struct PT { float4 pos : SV_Position; float4 uv : TEXCOORD0; };
PT VsFullTex(uint id : SV_VertexID) {
    PT o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.uv = float4(uv, 0, 0);
    return o;
}
float4 PsExtra(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target { return res.Load(int3(p.xy, 0)); }
// 0.9.13: an extra pass that also samples a second eye-size texture at its UV (a screen-space map: a vignette, a mask).
Texture2D<float4> side : register(t1);
float4 PsExtraSide(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target {
    return res.Load(int3(p.xy, 0)) * (0.25 + side.SampleLevel(linClamp, uv.xy, 0).r);
}
// The fake upscaler's copy: the output pixel p reads the colour at its origin + p x scale + the handed jitter x k.
cbuffer FK : register(b0) { float4 fk0; float4 fk1; float4 fk2; };  // origin x, y, scale x, y; jitter x, y, 1 / w, 1 / h; gain
float4 PsFake(float4 p : SV_Position) : SV_Target {
    float2 s = fk0.xy + p.xy * fk0.zw + fk1.xy;
    float4 c = res.SampleLevel(linClamp, s * fk1.zw, 0);
    return float4(c.rgb * fk2.x, c.a);
}
)";

// The service's name of a shader: its DXBC checksum's first two words (sqvfr::multi_view_shader_name).
std::string shader_name(const std::vector<uint8_t>& code) {
    uint32_t w[2] = {};
    if (code.size() >= 12) std::memcpy(w, code.data() + 4, 8);
    char s[17];
    std::snprintf(s, sizeof(s), "%08x%08x", w[0], w[1]);
    return s;
}

std::vector<uint8_t> compile(const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, "ac_dlss", nullptr, nullptr, entry, profile, 0, 0, &code,
                          &errors))) {
        if (errors) std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return {};
    }
    const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {b, b + code->GetBufferSize()};
}

constexpr float kEye[2][4] = {{-1.2f, 0.9f, 1.0f, -1.1f}, {-0.9f, 1.2f, 1.0f, -1.1f}};
constexpr float kNear = 0.05f, kFar = 15000.0f, kIpd = 0.064f;
constexpr float kPlanes[2][7] = {{-8, -8, 8, 8, -2.5f, 1.0f, 0.3f}, {-0.45f, -0.35f, 0.35f, 0.4f, -1.2f, 1.3f, 1.7f}};
constexpr float kResult[4] = {0.25f, 0.5f, 0.75f, 1.0f};  // what the fake writes as the upscaled view

// cbCamera from the edges the game was located with (tangents left, right, up, down), as Assetto Corsa builds it.
void camera_for(const float (&e)[4], const float (&pos)[3], float w, float h, float (&cam)[80]) {
    std::memset(cam, 0, sizeof(cam));
    cam[0] = 1, cam[3] = -pos[0];
    cam[5] = 1, cam[7] = -pos[1];
    cam[10] = 1, cam[11] = -pos[2];
    cam[15] = 1;
    const float A = kFar / (kFar - kNear), B = -kNear * kFar / (kFar - kNear);
    cam[16] = 2 / (e[1] - e[0]);
    cam[18] = (e[1] + e[0]) / (e[1] - e[0]);
    cam[21] = 2 / (e[2] - e[3]);
    cam[22] = (e[2] + e[3]) / (e[2] - e[3]);
    cam[26] = -A;
    cam[27] = B;
    cam[30] = -1;
    cam[48] = pos[0], cam[49] = pos[1], cam[50] = pos[2];
    cam[52] = kNear;
    cam[53] = kFar;
    cam[56] = w;
    cam[57] = h;
}

struct Gpu {
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    ComPtr<ID3D11VertexShader> planeVs, fullVs, toneVs, finalVs, texVs;
    ComPtr<ID3D11PixelShader> planePs, resolvePs, tonePs, finalPs, extraPs, fakePs, extraSidePs;
    ComPtr<ID3D11Buffer> camera, obj, fakeCb;
    ComPtr<ID3D11SamplerState> pointClamp, linClamp;
    std::string names[3];  // the service's names of the resolve, the tone pass, the final (ac_w4_shaders)
    bool make() {
        const auto pv = compile("VsPlane", "vs_5_0"), fv = compile("VsFull", "vs_5_0"),
                   pp = compile("PsPlane", "ps_5_0"), rp = compile("PsResolve", "ps_5_0"),
                   tp = compile("PsTone", "ps_5_0"), fp = compile("PsCopy", "ps_5_0"), tv = compile("VsTone", "vs_5_0"),
                   fnv = compile("VsFinal", "vs_5_0"), xv = compile("VsFullTex", "vs_5_0"),
                   xp = compile("PsExtra", "ps_5_0"), kp = compile("PsFake", "ps_5_0"),
                   sp = compile("PsExtraSide", "ps_5_0");
        for (const auto* b : {&pv, &fv, &pp, &rp, &tp, &fp, &tv, &fnv, &xv, &xp, &kp, &sp})
            if (b->empty()) return false;
        names[0] = shader_name(rp);
        names[1] = shader_name(tp);
        names[2] = shader_name(fp);
        D3D11_BUFFER_DESC cb = {320, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        D3D11_BUFFER_DESC ob = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC kb = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_SAMPLER_DESC ld = sd;
        ld.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        return SUCCEEDED(d->CreateVertexShader(pv.data(), pv.size(), nullptr, &planeVs)) &&
               SUCCEEDED(d->CreateVertexShader(fv.data(), fv.size(), nullptr, &fullVs)) &&
               SUCCEEDED(d->CreateVertexShader(tv.data(), tv.size(), nullptr, &toneVs)) &&
               SUCCEEDED(d->CreateVertexShader(fnv.data(), fnv.size(), nullptr, &finalVs)) &&
               SUCCEEDED(d->CreateVertexShader(xv.data(), xv.size(), nullptr, &texVs)) &&
               SUCCEEDED(d->CreatePixelShader(pp.data(), pp.size(), nullptr, &planePs)) &&
               SUCCEEDED(d->CreatePixelShader(rp.data(), rp.size(), nullptr, &resolvePs)) &&
               SUCCEEDED(d->CreatePixelShader(tp.data(), tp.size(), nullptr, &tonePs)) &&
               SUCCEEDED(d->CreatePixelShader(fp.data(), fp.size(), nullptr, &finalPs)) &&
               SUCCEEDED(d->CreatePixelShader(xp.data(), xp.size(), nullptr, &extraPs)) &&
               SUCCEEDED(d->CreatePixelShader(kp.data(), kp.size(), nullptr, &fakePs)) &&
               SUCCEEDED(d->CreatePixelShader(sp.data(), sp.size(), nullptr, &extraSidePs)) &&
               SUCCEEDED(d->CreateSamplerState(&sd, &pointClamp)) && SUCCEEDED(d->CreateSamplerState(&ld, &linClamp)) &&
               SUCCEEDED(d->CreateBuffer(&cb, nullptr, &camera)) && SUCCEEDED(d->CreateBuffer(&ob, nullptr, &obj)) &&
               SUCCEEDED(d->CreateBuffer(&kb, nullptr, &fakeCb));
    }
    bool texture(UINT w, UINT h, DXGI_FORMAT f, UINT samples, UINT bind, ComPtr<ID3D11Texture2D>& t) {
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        return SUCCEEDED(d->CreateTexture2D(&td, nullptr, &t));
    }
    std::vector<uint8_t> read8(ID3D11Texture2D* t, UINT& w, UINT& h) {
        D3D11_TEXTURE2D_DESC td = {};
        t->GetDesc(&td);
        w = td.Width;
        h = td.Height;
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> s;
        std::vector<uint8_t> px;
        if (FAILED(d->CreateTexture2D(&td, nullptr, &s))) return px;
        c->CopyResource(s.Get(), t);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return px;
        px.resize(static_cast<size_t>(w) * h * 4);
        for (UINT y = 0; y < h; ++y)
            std::memcpy(px.data() + static_cast<size_t>(y) * w * 4, static_cast<uint8_t*>(m.pData) + y * m.RowPitch,
                        w * 4);
        c->Unmap(s.Get(), 0);
        return px;
    }
};

struct Game {
    Gpu* g = nullptr;
    UINT W = 0, H = 0;
    ComPtr<ID3D11Texture2D> scene, depth, resolve, tone, finalTex[2], swap[2][3], extra[2];
    ComPtr<ID3D11RenderTargetView> sceneRtv, resolveRtv, toneRtv, finalRtv[2], extraRtv[2];
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, resolveSrv, toneSrv, extraSrv[2];
    int extras = 0;  // 0.9.12: extra float passes between the resolve and the tone pass this frame (6: W4 can't replay)
    bool sideRead = false;  // 0.9.13: the first extra pass also samples an eye-size side texture (a gradient) at its UV
    ComPtr<ID3D11Texture2D> sideTex;
    ComPtr<ID3D11ShaderResourceView> sideSrv;
    int frames = 0;
    uint64_t stateWrong = 0, resolves = 0;
    bool hwResolve = false;  // 0.9.19: the scene resolved by ResolveSubresource this frame (no resolve draw)
    // 0.9.22 (the player's path, ac_player_warp_test): the scene's MSAA count; the resolve target made typeless (its
    // views typed: not evaluable in place); the resolve drawn straight into the 8-bit target (no float resolve: what the
    // mod can't recognise); cbCamera a buffer of another size (the mod's cameras unreadable).
    UINT samples = 4;
    bool typelessResolve = false, resolveTo8 = false;
    ID3D11Buffer* cameraOverride = nullptr;
    bool make() {
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, samples, rs, scene) &&
                  g->texture(W, H, DXGI_FORMAT_R32_TYPELESS, samples,
                             D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depth) &&
                  g->texture(W, H, typelessResolve ? DXGI_FORMAT_R16G16B16A16_TYPELESS : DXGI_FORMAT_R16G16B16A16_FLOAT,
                             1, rs, resolve) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, tone) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[0]) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[1]) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, extra[0]) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, extra[1]);
        if (ok) {  // the side texture: a strong gradient across, eye-size
            std::vector<float> px(static_cast<size_t>(W) * H * 4, 1.0f);
            for (UINT y = 0; y < H; ++y)
                for (UINT x = 0; x < W; ++x)
                    for (int c = 0; c < 3; ++c)
                        px[(static_cast<size_t>(y) * W + x) * 4 + c] = static_cast<float>(x) / static_cast<float>(W);
            D3D11_TEXTURE2D_DESC sd = {
                W, H, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE,
                0, 0};
            const D3D11_SUBRESOURCE_DATA init = {px.data(), W * 16, 0};
            ok = SUCCEEDED(g->d->CreateTexture2D(&sd, &init, &sideTex)) &&
                 SUCCEEDED(g->d->CreateShaderResourceView(sideTex.Get(), nullptr, &sideSrv));
        }
        for (int k = 0; k < 2 && ok; ++k)
            ok = SUCCEEDED(g->d->CreateRenderTargetView(extra[k].Get(), nullptr, &extraRtv[k])) &&
                 SUCCEEDED(g->d->CreateShaderResourceView(extra[k].Get(), nullptr, &extraSrv[k]));
        for (int v = 0; v < 2; ++v)
            for (int i = 0; i < 3; ++i) ok = ok && g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, swap[v][i]);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        ID3D11Device* d = g->d;
        D3D11_RENDER_TARGET_VIEW_DESC rrd = {};
        rrd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rrd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_SHADER_RESOURCE_VIEW_DESC rsd = {};
        rsd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        rsd.Texture2D.MipLevels = 1;
        return ok && SUCCEEDED(d->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv)) &&
               SUCCEEDED(d->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
               SUCCEEDED(d->CreateShaderResourceView(scene.Get(), nullptr, &sceneSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(resolve.Get(), typelessResolve ? &rrd : nullptr, &resolveRtv)) &&
               SUCCEEDED(d->CreateShaderResourceView(resolve.Get(), typelessResolve ? &rsd : nullptr, &resolveSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(tone.Get(), nullptr, &toneRtv)) &&
               SUCCEEDED(d->CreateShaderResourceView(tone.Get(), nullptr, &toneSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(finalTex[0].Get(), nullptr, &finalRtv[0])) &&
               SUCCEEDED(d->CreateRenderTargetView(finalTex[1].Get(), nullptr, &finalRtv[1]));
    }
    void viewport() {
        const D3D11_VIEWPORT v = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        g->c->RSSetViewports(1, &v);
    }
    // `located`: the FOV the game got (its projection rebuilt from it each frame).
    void frame(const float (&head)[3], const float (&located)[2][4]) {
        ID3D11DeviceContext* c = g->c;
        const float black[4] = {0, 0, 0, 0};
        ID3D11ShaderResourceView* none[2] = {};
        for (int eye = 0; eye < 2; ++eye) {
            const float pos[3] = {head[0] + (eye ? kIpd / 2 : -kIpd / 2), head[1], head[2]};
            float cam[80];
            camera_for(located[eye], pos, static_cast<float>(W), static_cast<float>(H), cam);
            ID3D11Buffer* camera = cameraOverride ? cameraOverride : g->camera.Get();
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (SUCCEEDED(c->Map(camera, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, cam, sizeof(cam));
                c->Unmap(camera, 0);
            }
            ID3D11RenderTargetView* r = sceneRtv.Get();
            c->OMSetRenderTargets(1, &r, dsv.Get());
            viewport();
            c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
            c->ClearRenderTargetView(sceneRtv.Get(), black);
            ID3D11Buffer* cbs[2] = {camera, g->obj.Get()};
            c->VSSetConstantBuffers(0, 2, cbs);
            c->PSSetConstantBuffers(0, 2, cbs);
            c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            c->VSSetShader(g->planeVs.Get(), nullptr, 0);
            c->PSSetShader(g->planePs.Get(), nullptr, 0);
            for (const auto& p : kPlanes) {
                const float o[8] = {p[0], p[1], p[2], p[3], p[4], p[5], p[6], 0};
                c->UpdateSubresource(g->obj.Get(), 0, nullptr, o, 0, 0);
                c->Draw(6, 0);
            }
            ID3D11ShaderResourceView* s = sceneSrv.Get();
            if (hwResolve) c->ResolveSubresource(resolve.Get(), 0, scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
            r = resolveTo8 ? toneRtv.Get() : resolveRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->fullVs.Get(), nullptr, 0);
            c->PSSetShader(g->resolvePs.Get(), nullptr, 0);
            c->PSSetShaderResources(0, 1, &s);
            if (!hwResolve) {
                c->Draw(3, 0);
                ++resolves;
            }
            if (!hwResolve) {  // The game's state after its resolve draw (the mod's evaluation ran inside it) as it set it.
                ID3D11RenderTargetView* rt = nullptr;
                c->OMGetRenderTargets(1, &rt, nullptr);
                ID3D11PixelShader* ps = nullptr;
                c->PSGetShader(&ps, nullptr, nullptr);
                ID3D11VertexShader* vs = nullptr;
                c->VSGetShader(&vs, nullptr, nullptr);
                ID3D11ShaderResourceView* sr = nullptr;
                c->PSGetShaderResources(0, 1, &sr);
                ID3D11Buffer* cb0 = nullptr;
                c->PSGetConstantBuffers(0, 1, &cb0);
                D3D11_VIEWPORT vps[2] = {};
                UINT nv = 2;
                c->RSGetViewports(&nv, vps);
                const bool same = rt == resolveRtv.Get() && ps == g->resolvePs.Get() && vs == g->fullVs.Get() &&
                                  sr == sceneSrv.Get() && cb0 == g->camera.Get() && nv == 1 &&
                                  vps[0].Width == static_cast<float>(W);
                stateWrong += same ? 0 : 1;
                for (IUnknown* u : {static_cast<IUnknown*>(rt), static_cast<IUnknown*>(ps), static_cast<IUnknown*>(vs),
                                    static_cast<IUnknown*>(sr), static_cast<IUnknown*>(cb0)})
                    if (u) u->Release();
            }
            c->PSSetShaderResources(0, 2, none);
            // 0.9.12: another setup's extra float passes, each reading the one before (six: more than W4 takes)
            ID3D11ShaderResourceView* latest = resolveSrv.Get();
            for (int k = 0; k < extras; ++k) {
                r = extraRtv[k & 1].Get();
                c->OMSetRenderTargets(1, &r, nullptr);
                viewport();
                c->VSSetShader(g->texVs.Get(), nullptr, 0);
                const bool withSide = sideRead && k == 0;
                c->PSSetShader(withSide ? g->extraSidePs.Get() : g->extraPs.Get(), nullptr, 0);
                ID3D11ShaderResourceView* ins[2] = {latest, withSide ? sideSrv.Get() : nullptr};
                c->PSSetShaderResources(0, 2, ins);
                if (withSide) {
                    ID3D11SamplerState* ss[2] = {g->pointClamp.Get(), g->linClamp.Get()};
                    c->PSSetSamplers(0, 2, ss);
                }
                c->Draw(3, 0);
                c->PSSetShaderResources(0, 2, none);
                latest = extraSrv[k & 1].Get();
            }
            ID3D11SamplerState* smp = g->pointClamp.Get();
            c->PSSetSamplers(0, 1, &smp);
            if (!resolveTo8) {
                r = toneRtv.Get();  // the tone pass (into 8 bits)
                c->OMSetRenderTargets(1, &r, nullptr);
                viewport();
                c->VSSetShader(g->toneVs.Get(), nullptr, 0);
                c->PSSetShader(g->tonePs.Get(), nullptr, 0);
                c->PSSetShaderResources(0, 1, &latest);
                c->Draw(3, 0);
                c->PSSetShaderResources(0, 2, none);
            }
            r = finalRtv[eye].Get();  // the final (into the eye's final)
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->finalVs.Get(), nullptr, 0);
            c->PSSetShader(g->finalPs.Get(), nullptr, 0);
            s = toneSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            c->CopyResource(swap[eye][frames % 3].Get(), finalTex[eye].Get());
        }
        ++frames;
    }
};

std::string log_text() {
    return read_text(simqvfr::log_file());
}
bool has_text(const std::string& s, const char* t) {
    return s.find(t) != std::string::npos;
}

struct Seen {
    int view = 0;
    unsigned width = 0, height = 0, outWidth = 0, outHeight = 0;
    float jx = 0, jy = 0;
    bool reset = false;
    int frame = 0;
    bool brightDraw = false;
};
std::vector<Seen> seen;
int seenFrame = 0;
bool fakeFails = false;

// 0.9.12: what the fake writes: 0 kResult everywhere; 1 its colour copied (stretched to the output's size: an upscaler
// that changes nothing); 2 its colour moved back by the jitter handed to it (an upscaler taking the jitter out by it);
// 0.9.13: 3 its colour copied 1.25 times as bright (an upscaler whose image isn't the resolve's: what the post reads then
// differs from what W4's twin of the resolve makes).
int fakeMode = 0;
Gpu* fakeGpu = nullptr;
// 0.9.21: the largest channel of the colour handed to the fake (FP16 colours only), while `fakeProbe`.
bool fakeProbe = false;
float fakeInMax = 0;

float half_to_float(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1fu, man = h & 0x3ffu;
    float v = exp == 0    ? std::ldexp(static_cast<float>(man), -24)
              : exp == 31 ? 65504.0f
                          : std::ldexp(static_cast<float>(man | 0x400u), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}
// An FP16 RGBA texture's colour, read back (waited for).
std::vector<float> read_half(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC td = {};
    t->GetDesc(&td);
    std::vector<float> out;
    if (td.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return out;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> s;
    if (FAILED(d->CreateTexture2D(&td, nullptr, &s))) return out;
    c->CopyResource(s.Get(), t);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return out;
    out.resize(static_cast<size_t>(td.Width) * td.Height * 3);
    for (UINT y = 0; y < td.Height; ++y)
        for (UINT x = 0; x < td.Width; ++x) {
            uint16_t h[4];
            std::memcpy(h, static_cast<const uint8_t*>(m.pData) + y * m.RowPitch + x * 8, 8);
            for (int k = 0; k < 3; ++k) out[(static_cast<size_t>(y) * td.Width + x) * 3 + k] = half_to_float(h[k]);
        }
    c->Unmap(s.Get(), 0);
    return out;
}

bool fake_evaluate(ID3D11DeviceContext* context, const up::testing::Eval& e) {
    seen.push_back({e.view, e.width, e.height, e.outWidth, e.outHeight, e.jitterX, e.jitterY, e.reset, seenFrame});
    if (fakeFails) return false;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateRenderTargetView(e.output, nullptr, &rtv))) return false;
    if (fakeMode == 0 || !fakeGpu) {
        context->ClearRenderTargetView(rtv.Get(), kResult);
        return true;
    }
    // On a deferred context of its own, executed with the caller's state put back (the eye's is evaluated in place:
    // its colour copied first).
    ComPtr<ID3D11Texture2D> src;
    if (!e.colour || FAILED(e.colour->QueryInterface(IID_PPV_ARGS(&src)))) return false;
    if (fakeProbe)
        for (float v : read_half(device.Get(), context, src.Get())) fakeInMax = std::max(fakeInMax, v);
    D3D11_TEXTURE2D_DESC td = {};
    src->GetDesc(&td);
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;
    ComPtr<ID3D11Texture2D> copy;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11DeviceContext> dc;
    ComPtr<ID3D11CommandList> list;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &copy)) ||
        FAILED(device->CreateShaderResourceView(copy.Get(), nullptr, &srv)) ||
        FAILED(device->CreateDeferredContext(0, &dc)))
        return false;
    dc->CopyResource(copy.Get(), src.Get());
    const float k[12] = {static_cast<float>(e.colourX),
                         static_cast<float>(e.colourY),
                         static_cast<float>(e.width) / static_cast<float>(e.outWidth),
                         static_cast<float>(e.height) / static_cast<float>(e.outHeight),
                         fakeMode == 2 ? e.jitterX : 0.0f,
                         fakeMode == 2 ? e.jitterY : 0.0f,
                         1.0f / static_cast<float>(td.Width),
                         1.0f / static_cast<float>(td.Height),
                         fakeMode == 3 ? 1.25f : 1.0f,
                         0.0f,
                         0.0f,
                         0.0f};
    dc->UpdateSubresource(fakeGpu->fakeCb.Get(), 0, nullptr, k, 0, 0);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(fakeGpu->fullVs.Get(), nullptr, 0);
    dc->PSSetShader(fakeGpu->fakePs.Get(), nullptr, 0);
    ID3D11Buffer* cb = fakeGpu->fakeCb.Get();
    dc->PSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* smp[2] = {fakeGpu->pointClamp.Get(), fakeGpu->linClamp.Get()};
    dc->PSSetSamplers(0, 2, smp);
    ID3D11ShaderResourceView* in = srv.Get();
    dc->PSSetShaderResources(0, 1, &in);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(e.outWidth), static_cast<float>(e.outHeight), 0, 1};
    dc->RSSetViewports(1, &vp);
    ID3D11RenderTargetView* out = rtv.Get();
    dc->OMSetRenderTargets(1, &out, nullptr);
    dc->Draw(3, 0);
    if (FAILED(dc->FinishCommandList(FALSE, &list))) return false;
    context->ExecuteCommandList(list.Get(), TRUE);
    if (fakeMode == 3) seen.back().brightDraw = true;
    return true;
}

simqvfr::DlssSettings settings(bool on, int focusScale) {
    simqvfr::DlssSettings s;
    s.on = on;
    s.focusScale = focusScale;
    return s;
}

}  // namespace

// 0.9.22: the player's features (ac_player_warp_test) and the mod on an older core (ac_old_core_warp_test), on this
// file's game.
#if defined(SQVFR_AC_PLAYER) || defined(SQVFR_AC_OLD_CORE)
#include "ac_player_warp.inl"
#endif

int SIM_QVFR_TEST_MAIN() {
#if defined(SQVFR_AC_PLAYER) || defined(SQVFR_AC_OLD_CORE)
    return player_tests();
#else
    const std::wstring ini = temp_path(L"simqvfr-ac-dlss-warp-test.ini");
    DeleteFileW(ini.c_str());
    for (const auto& kv : std::vector<std::pair<const wchar_t*, const wchar_t*>>{{L"ac_w2", L"1"},
                                                                                 {L"ac_w3", L"0"},
                                                                                 {L"ac_w4", L"1"},
                                                                                 {L"ac_w5", L"0"},
                                                                                 {L"ac_checks", L"1"},
                                                                                 {L"ac_upscale", L"1"},
                                                                                 {L"ac_framegen", L"1"}})
        WritePrivateProfileStringW(L"mod_ac", kv.first, kv.second, ini.c_str());
    WritePrivateProfileStringW(L"experiment", L"framegen", L"1", ini.c_str());
    WritePrivateProfileStringW(L"dlss", L"on", L"1", ini.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());
    up::testing::Fake fake;
    fake.evaluate = fake_evaluate;
    up::testing::use_fake(&fake);
    up::testing::settle_ms(0);
    up::session_ended();
    up::settings_changed(settings(true, 100));
    up::frame_ended();
    const size_t logStart = log_text().size();
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& ch : path)
        if (ch == L'/') ch = L'\\';
    std::string why;
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ac::kGame, why, "ac");
    check(a != nullptr, ("Assetto Corsa's mod loads" + (why.empty() ? std::string() : ": " + why)).c_str());
    if (!a) return test_result();
    a->instance_created(ini.c_str(), L"views4");
    simqvfr::games::QvfrStart start;
    start.layout = simqvfr::views4_layout(0.5, 0.35, 0.35);
    start.focusFraction = 0.35;
    start.focusFractionY = 0.35;
    start.ini = ini.c_str();
    check(a->qvfr_start(start), "QVFR started (W2)");
    const UINT W = 400, H = 320;
    a->views_offered(W, H);
    const SqvfrHost& host = simqvfr::mod_api::host_table();
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                      nullptr, &context)),
          "a WARP device");
    if (!device) return test_result();
    a->d3d11_session(device.Get());
    a->session_destroyed();
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    Gpu gpu;
    gpu.d = device.Get();
    gpu.c = context.Get();
    check(gpu.make(), "the game's shaders");
    fakeGpu = &gpu;
    {  // 0.9.12, the cars census's copy: cbCamera (320 bytes) and three 80-byte cbPerObject written by Map(WRITE_DISCARD),
        // each copied whole by CopySubresourceRegion into one staging buffer (the camera at 0, object k at 320 + 80 k).
        const D3D11_BUFFER_DESC ob = {80, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0,
                                      0};
        const D3D11_BUFFER_DESC sd = {320 + 80 * 3, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        const D3D11_BUFFER_DESC cd = {320, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0,
                                      0};
        ComPtr<ID3D11Buffer> object, camera, staging;
        host.d3d11_hooks_bypass(1);  // (the test's own work, outside the game's frames)
        bool ok = SUCCEEDED(device->CreateBuffer(&ob, nullptr, &object)) &&
                  SUCCEEDED(device->CreateBuffer(&cd, nullptr, &camera)) &&
                  SUCCEEDED(device->CreateBuffer(&sd, nullptr, &staging));
        float cam[80] = {};
        cam[48] = 1.5f, cam[49] = 2.5f, cam[50] = -3.5f;
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (ok && SUCCEEDED(context->Map(camera.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, cam, sizeof(cam));
            context->Unmap(camera.Get(), 0);
        }
        const D3D11_BOX camBox = {0, 0, 0, 320, 1, 1}, objBox = {0, 0, 0, 80, 1, 1};
        if (ok) context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, camera.Get(), 0, &camBox);
        for (int k = 0; k < 3 && ok; ++k) {
            float w[20] = {};
            for (int i = 0; i < 20; ++i) w[i] = static_cast<float>(100 * k + i);
            ok = SUCCEEDED(context->Map(object.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
            if (ok) {
                std::memcpy(m.pData, w, sizeof(w));
                context->Unmap(object.Get(), 0);
                context->CopySubresourceRegion(staging.Get(), 0, 320 + 80 * k, 0, 0, object.Get(), 0, &objBox);
            }
        }
        size_t wrong = 0;
        if (ok && SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            const float* f = static_cast<const float*>(m.pData);
            wrong += f[48] != 1.5f || f[49] != 2.5f || f[50] != -3.5f;
            for (int k = 0; k < 3; ++k)
                for (int i = 0; i < 20; ++i) wrong += f[80 + 20 * k + i] != static_cast<float>(100 * k + i);
            context->Unmap(staging.Get(), 0);
        } else {
            ok = false;
        }
        host.d3d11_hooks_bypass(0);
        check(ok && wrong == 0,
              "the cars census's copy: cbCamera and each cbPerObject (Map WRITE_DISCARD) copied whole "
              "into its place of one staging buffer, read back exactly");
    }
    Game game;
    game.g = &gpu;
    game.W = W;
    game.H = H;
    check(game.make(), "the game's targets (made after the rule was armed)");
    const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}},
                                {{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}}};
    float head[3] = {0, 0, 0};
    bool fresh[4] = {};
    ComPtr<ID3D11Texture2D> atlas;  // the last frame's atlas (0.9.12: its focus picture read)
    float atlasUv[4][4] = {};
    uint64_t locateDiffer = 0;  // locates of one frame given different jitters
    // Six extra passes use W3's transfer. Don't offer W4 a structural chain until the fake has actually
    // drawn all four views in one frame and that frame's GPU event has completed.
    constexpr auto startup_passes = [](int target, unsigned drawn, bool done) {
        return drawn == 15 && done ? target : 6;
    };
    static_assert(startup_passes(2, 0, true) == 6 && startup_passes(2, 7, true) == 6 &&
                  startup_passes(2, 15, false) == 6 && startup_passes(2, 15, true) == 2);
    unsigned brightDrawn = 0;
    bool brightDone = false;
    // One frame as the layer plays it: the locate (the views noted, then jittered), the game's frame from the jittered
    // FOV, xrEndFrame (the helpers' frame boundaries, the mod's frame_end, the compose, frame generation's asks).
    const auto frame = [&](Game& gm) {
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        for (int v = 0; v < 2; ++v) {
            views[v].pose.orientation.w = 1;
            views[v].fov = {std::atan(kEye[v][0]), std::atan(kEye[v][1]), std::atan(kEye[v][2]), std::atan(kEye[v][3])};
        }
        a->qvfr_note_views(views, 2);
        a->qvfr_jitter_views(views, 2);
        XrView again[2] = {views[0], views[1]};
        for (int v = 0; v < 2; ++v)  // (OpenComposite locates twice: the second must get the same jitter)
            again[v].fov = {std::atan(kEye[v][0]), std::atan(kEye[v][1]), std::atan(kEye[v][2]), std::atan(kEye[v][3])};
        a->qvfr_jitter_views(again, 2);
        float located[2][4];
        for (int v = 0; v < 2; ++v) {
            locateDiffer +=
                again[v].fov.angleLeft != views[v].fov.angleLeft || again[v].fov.angleUp != views[v].fov.angleUp;
            located[v][0] = std::tan(views[v].fov.angleLeft);
            located[v][1] = std::tan(views[v].fov.angleRight);
            located[v][2] = std::tan(views[v].fov.angleUp);
            located[v][3] = std::tan(views[v].fov.angleDown);
        }
        ++seenFrame;
        gm.frame(head, located);
        simqvfr::vectors::frame_ended();
        up::frame_ended();
        a->frame_end();
        host.d3d11_hooks_bypass(1);
        simqvfr::Views4Frame r{};
        a->qvfr_take_frame(r);
        ID3D11Texture2D* const eyes[2] = {gm.swap[0][(gm.frames - 1) % 3].Get(), gm.swap[1][(gm.frames - 1) % 3].Get()};
        float u[4][4] = {};
        ID3D11Texture2D* at = a->qvfr_views_atlas_rects(eyes, rects, u);
        const bool composed = at != nullptr;
        atlas = at;
        std::memcpy(atlasUv, u, sizeof(u));
        for (int v = 0; v < 4; ++v) {
            simqvfr::games::FramegenView fv;
            fresh[v] = composed && a->framegen_view(v, fv) && fv.fresh;
        }
        host.d3d11_hooks_bypass(0);
        ComPtr<ID3D11Query> done;
        const D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        bool gpuDone = false;
        if (SUCCEEDED(gpu.d->CreateQuery(&qd, &done))) {
            gpu.c->End(done.Get());
            BOOL finished = FALSE;
            HRESULT hr;
            while ((hr = gpu.c->GetData(done.Get(), &finished, sizeof(finished), 0)) == S_FALSE) Sleep(0);
            gpuDone = hr == S_OK && finished;
        }
        if (fakeMode == 3) {
            brightDrawn = 0;
            brightDone = gpuDone;
            for (const Seen& x : seen) {
                if (!x.brightDraw || x.frame != seenFrame || x.view < 0 || x.view >= 4 ||
                    (brightDrawn & (1u << x.view))) {
                    brightDone = false;
                    break;
                }
                brightDrawn |= 1u << x.view;
            }
            if (!brightDone || (gm.extras != 6 && brightDrawn != 15)) {
                std::printf("    W4 bright frame=%d extras=%d mask=%x GPU done=%d\n", seenFrame, gm.extras, brightDrawn,
                            int(gpuDone));
                check(false, "W4 needs successful fake draws and four completed outputs on every target frame");
            }
        }
    };
    char what[700];
    // Warm-up until all four views are evaluated in one frame (the eye order learned, the camera read back, the
    // helper's shaders compiled, the service started, W4's chain seen).
    int warm = 0;
    for (; warm < 400; ++warm) {
        head[0] += 0.002f;
        seen.clear();
        frame(game);
        if (seen.size() == 4) break;
    }
    std::snprintf(what, sizeof(what), "four evaluations a frame %d frames in", warm + 1);
    check(warm < 400, what);
    // A run of frames: the order, the rectangles, the jitter.
    size_t wrongOrder = 0, wrongRect = 0, jittered = 0, frames = 0, allFresh = 0;
    for (int f = 0; f < 40; ++f) {
        head[0] += (f / 10) % 2 ? -0.003f : 0.003f;
        seen.clear();
        frame(game);
        ++frames;
        allFresh += fresh[0] && fresh[1] && fresh[2] && fresh[3];
        if (seen.size() != 4) {
            ++wrongOrder;
            continue;
        }
        const int v0 = seen[0].view;
        wrongOrder += !(seen[1].view == 2 + v0 && seen[2].view == 1 - v0 && seen[3].view == 3 - v0);
        for (const Seen& s : seen) {
            const bool focus = s.view >= 2;
            wrongRect += focus ? !(s.width == 280 && s.height == 224 && s.outWidth == 280 && s.outHeight == 224)
                               : !(s.width == W && s.height == H && s.outWidth == W && s.outHeight == H);
            jittered += (s.jx != 0 || s.jy != 0) ? 1 : 0;
        }
    }
    std::snprintf(
        what, sizeof(what),
        "%zu frames: the evaluations in order (eye, its focus view, the other eye, its focus view) in all but "
        "%zu; rectangles wrong %zu (eyes %ux%u in place, focus views 280x224 DLAA); %zu of %zu evaluations "
        "with a jitter; frame generation's four views fresh in %zu",
        frames, wrongOrder, wrongRect, W, H, jittered, frames * 4, allFresh);
    check(wrongOrder == 0 && wrongRect == 0 && jittered >= frames * 4 - 4 && allFresh == frames, what);
    // The result where the post reads it: the eye's final the fake's colour tone-mapped.
    {
        UINT fw = 0, fh = 0;
        const std::vector<uint8_t> px = gpu.read8(game.finalTex[0].Get(), fw, fh);
        size_t wrong = 0;
        for (size_t i = 0; i + 3 < px.size(); i += 4) {
            const int r = px[i], g = px[i + 1], b = px[i + 2];
            wrong += std::abs(r - 51) > 2 || std::abs(g - 85) > 2 || std::abs(b - 109) > 2;
        }
        std::snprintf(
            what, sizeof(what),
            "the post read the upscaled eye: its final the fake's result tone-mapped (%zu of %zu texels not); "
            "the game's state after its resolve as it set it (%llu of %llu not)",
            wrong, px.size() / 4, static_cast<unsigned long long>(game.stateWrong),
            static_cast<unsigned long long>(game.resolves));
        check(!px.empty() && wrong == 0 && game.stateWrong == 0, what);
    }
    // Performance on the focus views: drawn smaller (even), upscaled to their size.
    up::settings_changed(settings(true, 50));
    size_t smaller = 0, smallFrames = 0, smallFresh = 0;
    for (int f = 0; f < 30; ++f) {
        head[0] += 0.002f;
        seen.clear();
        frame(game);
        for (const Seen& s : seen)
            if (s.view >= 2 && s.width == 140 && s.height == 112 && s.outWidth == 280 && s.outHeight == 224) ++smaller;
        smallFrames += seen.size() == 4;
        smallFresh += f >= 8 && fresh[0] && fresh[1] && fresh[2] && fresh[3];  // (0.9.13: past the scale's settling)
    }
    std::snprintf(
        what, sizeof(what),
        "focus scale 50: the focus views drawn 140x112 and upscaled to 280x224 in %zu evaluations (%zu frames "
        "with four); frame generation's four views fresh in %zu of the last 22 frames (ac_framegen=1 with a reduced "
        "focus size)",
        smaller, smallFrames, smallFresh);
    check(smaller >= 20 && smallFresh == 22, what);
    up::settings_changed(settings(true, 100));
    for (int f = 0; f < 10; ++f) {
        head[0] -= 0.002f;
        frame(game);
    }
    std::snprintf(what, sizeof(what), "both locates of each frame given the same jitter (%llu differed)",
                  static_cast<unsigned long long>(locateDiffer));
    check(locateDiffer == 0, what);
    // Moving on for the checks (follow samples every 36 frames), then the session's end: the gate's lines.
    for (int f = 0; f < 400;
         ++f) {  // (back and forth, as ac_framegen_warp_test's: the fit's texels move a pixel or more)
        head[0] += (f / 10) % 2 ? -0.05f : 0.05f;
        head[1] += (f / 25) % 2 ? 0.01f : -0.01f;
        frame(game);
    }
    const size_t logMain = log_text().size();
    a->session_destroyed();
    const size_t logGate = log_text().size();
    // ac_upscale=0: nothing evaluated.
    WritePrivateProfileStringW(L"mod_ac", L"ac_upscale", L"0", ini.c_str());
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    Game g2;
    g2.g = &gpu;
    g2.W = W;
    g2.H = H;
    check(g2.make(), "ac_upscale=0: a fresh game");
    seen.clear();
    for (int f = 0; f < 40; ++f) {
        head[0] += 0.002f;
        frame(g2);
    }
    check(seen.empty(), "ac_upscale=0: nothing evaluated");
    a->session_destroyed();
    const size_t logOff = log_text().size();
    // The service refusing from the start (a new session): the eye shown as drawn (the final not the fake's colour).
    WritePrivateProfileStringW(L"mod_ac", L"ac_upscale", L"1", ini.c_str());
    fakeFails = true;
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    Game g3;
    g3.g = &gpu;
    g3.W = W;
    g3.H = H;
    check(g3.make(), "the refusing session: a fresh game");
    seen.clear();
    for (int f = 0; f < 60; ++f) {
        head[0] += 0.002f;
        frame(g3);
    }
    {
        UINT fw = 0, fh = 0;
        const std::vector<uint8_t> px = gpu.read8(g3.finalTex[0].Get(), fw, fh);
        size_t fakes = 0;
        for (size_t i = 0; i + 3 < px.size(); i += 4)
            fakes += std::abs(px[i] - 51) <= 2 && std::abs(px[i + 1] - 85) <= 2 && std::abs(px[i + 2] - 109) <= 2;
        std::snprintf(what, sizeof(what),
                      "the service failing every evaluation (%zu asked): the eye shown as drawn (%zu of %zu texels the "
                      "fake's)",
                      seen.size(), fakes, px.size() / 4);
        check(!seen.empty() && !px.empty() && fakes < px.size() / 40, what);
    }
    fakeFails = false;
    a->session_destroyed();
    // ---- 0.9.12: the focus views upscaled whether or not W4 replays, at the focus scale 100 and 50 ----
    // The fake moves its colour back by the jitter handed to it (an upscaler taking the jitter out), so a still frame's
    // pictures compare across frames; W4 told the game's resolve, tone pass and final by their names (ac_w4_shaders): a
    // frame without the extra passes is replayed by W4, one with six (more than W4 takes) by W3's transfer.
    fakeMode = 2;
    const std::wstring roles = L"resolve=" + std::wstring(gpu.names[0].begin(), gpu.names[0].end()) + L",tone=" +
                               std::wstring(gpu.names[1].begin(), gpu.names[1].end()) + L",final=" +
                               std::wstring(gpu.names[2].begin(), gpu.names[2].end());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", roles.c_str(), ini.c_str());
    struct Pic {
        std::vector<uint8_t> px;
        int w = 0, h = 0;
    };
    const auto focus_picture = [&]() {
        Pic p;
        if (!atlas) return p;
        UINT aw = 0, ah = 0;
        const std::vector<uint8_t> all = gpu.read8(atlas.Get(), aw, ah);
        const int x0 = static_cast<int>(std::lround(atlasUv[2][0] * aw)),
                  y0 = static_cast<int>(std::lround(atlasUv[2][1] * ah));
        p.w = static_cast<int>(std::lround(atlasUv[2][2] * aw));
        p.h = static_cast<int>(std::lround(atlasUv[2][3] * ah));
        if (all.empty() || x0 + p.w > static_cast<int>(aw) || y0 + p.h > static_cast<int>(ah)) return Pic();
        p.px.resize(static_cast<size_t>(p.w) * p.h * 4);
        for (int y = 0; y < p.h; ++y)
            std::memcpy(p.px.data() + static_cast<size_t>(y) * p.w * 4,
                        all.data() + (static_cast<size_t>(y0 + y) * aw + x0) * 4, static_cast<size_t>(p.w) * 4);
        return p;
    };
    // The mean 8-bit difference of two pictures over their common part, `dx` columns of b moved (the control's crop).
    const auto differ = [](const Pic& a, const Pic& b, int dx) {
        if (a.px.empty() || a.w != b.w || a.h != b.h) return 255.0;
        double sum = 0;
        size_t n = 0;
        for (int y = 2; y < a.h - 2; ++y)
            for (int x = 2; x + dx < a.w - 2; ++x)
                for (int c = 0; c < 3; ++c) {
                    sum += std::abs(static_cast<int>(a.px[(static_cast<size_t>(y) * a.w + x) * 4 + c]) -
                                    static_cast<int>(b.px[(static_cast<size_t>(y) * a.w + x + dx) * 4 + c]));
                    ++n;
                }
        return n ? sum / static_cast<double>(n) : 255.0;
    };
    struct Run {
        uint64_t eyeEvals = 0, focusEvals = 0, frames = 0, smallFocus = 0;
        Pic w4, transfer;
    };
    // `frames` still frames (the head at the origin) at the focus scale `scale`, extra passes as `extrasOf` says.
    const auto still_run = [&](Game& gm, int scale, int frames, const auto& extrasOf) {
        Run r;
        up::settings_changed(settings(true, scale));
        head[0] = head[1] = head[2] = 0;
        for (int f = 0; f < frames; ++f) {
            gm.extras = extrasOf(f);
            seen.clear();
            frame(gm);
            if (f < 8) continue;  // (a scale change settles: the service's own frames)
            ++r.frames;
            for (const Seen& x : seen) {
                (x.view >= 2 ? r.focusEvals : r.eyeEvals) += 1;
                r.smallFocus +=
                    x.view >= 2 && x.width == 140 && x.height == 112 && x.outWidth == 280 && x.outHeight == 224;
            }
            // (the last frame of a block: W4's when it had no extra passes, the transfer's when it had)
            if (extrasOf(f + 1) != gm.extras) (gm.extras ? r.transfer : r.w4) = focus_picture();
        }
        if (gm.extras)
            r.transfer = focus_picture();
        else
            r.w4 = focus_picture();
        return r;
    };
    const auto new_session = [&](Game& gm, int extras) {
        gm.extras = extras;
        a->views_offered(W, H);
        a->d3d11_session(device.Get());
        gm.g = &gpu;
        gm.W = W;
        gm.H = H;
        const bool made = gm.make();
        if (fakeMode == 3) {
            gm.extras = startup_passes(extras, 0, false);  // never inherit the previous session's outputs
            int cold = 0;
            while (gm.extras == 6 && cold < 120) {
                ++cold;
                head[0] += 0.01f;
                seen.clear();
                frame(gm);
                gm.extras = startup_passes(extras, brightDrawn, brightDone);
            }
            std::printf("    W4 bright startup target=%d cold=%d mask=%x done=%d\n", extras, cold, brightDrawn,
                        int(brightDone));
            check(gm.extras == extras, "four completed 1.25x outputs before W4's first structural frame");
            gm.extras = extras;  // keep the entire target run even on a failed startup
        }
        for (int f = 0; f < 120; ++f) {  // (the eye order learned, the service started, W4's chain seen)
            head[0] += 0.01f;
            seen.clear();
            frame(gm);
            if (f > 30 && seen.size() == 4) break;
        }
        return made;
    };
    // Session 5: W4 never replays (six extra passes every frame).
    const size_t logNever = log_text().size();
    Game g5;
    check(new_session(g5, 6), "W4 never replaying: a fresh game");
    const auto always6 = [](int) { return 6; };
    const Run n1 = still_run(g5, 100, 30, always6), n5 = still_run(g5, 50, 30, always6);
    a->session_destroyed();
    // Session 6: W4 comes and goes (blocks of 6 frames with and without the extra passes).
    const size_t logCome = log_text().size();
    Game g6;
    check(new_session(g6, 0), "W4 coming and going: a fresh game");
    const auto blocks = [](int f) { return (f / 6) % 2 ? 6 : 0; };
    const Run c1 = still_run(g6, 100, 44, blocks), c5 = still_run(g6, 50, 44, blocks);
    a->session_destroyed();
    const size_t logComeEnd = log_text().size();
    {
        const std::string never = log_text().substr(logNever, logCome - logNever),
                          come = log_text().substr(logCome, logComeEnd - logCome);
        // W4's own count at the session's end: "N of M focus pictures by the game's own post replayed (K by W3's
        // transfer".
        const auto w4_counts = [](const std::string& s, unsigned long long& replayed, unsigned long long& viaTransfer) {
            const size_t at = s.rfind("focus pictures (");
            replayed = viaTransfer = 0;
            if (at == std::string::npos) return false;
            const size_t start = s.rfind(": ", at);
            return start != std::string::npos &&
                   sscanf_s(s.c_str() + start + 2, "%llu of %*llu focus pictures (%llu by W3's transfer", &replayed,
                            &viaTransfer) == 2;
        };
        unsigned long long nr = 0, nt = 0, cr = 0, ct = 0;
        const bool nOk = w4_counts(never, nr, nt), cOk = w4_counts(come, cr, ct);
        std::snprintf(what, sizeof(what),
                      "W4's own counts: never %llu replayed / %llu by the transfer (%s); coming and going %llu / %llu "
                      "(%s)",
                      nr, nt, nOk ? "read" : "NOT read", cr, ct, cOk ? "read" : "NOT read");
        check(nOk && cOk && nr == 0 && nt > 0 && cr > 20 && ct > 20, what);
        for (const Run* r : {&n1, &n5, &c1, &c5}) {
            std::snprintf(what, sizeof(what),
                          "%s, focus scale %d: the focus views evaluated %llu times, the eyes %llu, over %llu frames%s",
                          r == &n1 || r == &n5 ? "W4 never" : "W4 coming and going", r == &n1 || r == &c1 ? 100 : 50,
                          static_cast<unsigned long long>(r->focusEvals), static_cast<unsigned long long>(r->eyeEvals),
                          static_cast<unsigned long long>(r->frames),
                          r == &n5 || r == &c5 ? " (drawn 140x112, upscaled to 280x224 in every one)" : "");
            check(r->eyeEvals == 2 * r->frames && r->focusEvals == r->eyeEvals &&
                      (r == &n1 || r == &c1 || r->smallFocus == r->focusEvals),
                  what);
        }
        const double w4VsTransfer1 = differ(c1.w4, c1.transfer, 0), w4VsTransfer5 = differ(c5.w4, c5.transfer, 0),
                     neverVsW4 = differ(n1.transfer, c1.w4, 0), halfVsFull = differ(c5.w4, c1.w4, 0),
                     halfTransferVsFull = differ(c5.transfer, n1.transfer, 0),
                     control = differ(c1.w4, c1.w4, c1.w4.w / 8);
        std::snprintf(what, sizeof(what),
                      "the focus picture (%dx%d): W4's against the transfer's %.2f (scale 100) %.2f (scale 50); W4 "
                      "never against W4's %.2f; scale 50 against 100 %.2f (W4) %.2f (the transfer); control: the "
                      "picture against itself an eighth across %.2f (a wrong crop reads as this)",
                      c1.w4.w, c1.w4.h, w4VsTransfer1, w4VsTransfer5, neverVsW4, halfVsFull, halfTransferVsFull,
                      control);
        std::printf("    %s\n", what);
        // (each picture of a different still frame, moved back by its own jitter phase; the transfer's curve a few
        // 8-bit steps from the tone pass's own mapping)
        check(c1.w4.w == 280 && c5.transfer.w == 280 && w4VsTransfer1 < 3 && w4VsTransfer5 < 3 && neverVsW4 < 3 &&
                  halfVsFull < 3 && halfTransferVsFull < 3 && control > 12,
              what);
        check(has_text(never, "W2's own box average of the room's samples") ||
                  has_text(never, "the game's resolve draw replayed by W4"),
              "the focus view's inputs line names where its colour came from");
    }
    // ---- 0.9.12: the dlss-steady control's window at the first still moment after session frame 300 ----
    WritePrivateProfileStringW(L"mod_ac", L"ac_upscale_selftest", L"1", ini.c_str());
    const size_t logSelf = log_text().size();
    Game g7;
    check(new_session(g7, 0), "the steady control's session: a fresh game");
    up::settings_changed(settings(true, 100));
    for (int f = 0; f < 300; ++f) {  // moving (no still texel) past session frame 300
        head[0] += (f / 10) % 2 ? -0.02f : 0.02f;
        frame(g7);
    }
    head[0] = head[1] = head[2] = 0;
    for (int f = 0; f < 200; ++f) frame(g7);  // still: the window, then the steady pairs
    a->session_destroyed();
    WritePrivateProfileStringW(L"mod_ac", L"ac_upscale_selftest", L"0", ini.c_str());
    {
        const std::string self = log_text().substr(logSelf);
        const auto line = [&](const char* t) {
            const size_t at = self.find(t);
            return at == std::string::npos ? std::string() : self.substr(at, self.find('\n', at) - at);
        };
        const std::string started = line("ac upscale: dlss-steady control window started"),
                          steady = line("ac gate dlss-steady: "), control = line("ac gate dlss-steady control: ");
        std::printf("    %s\n    %s\n    %s\n", started.c_str(), steady.c_str(), control.c_str());
        check(!started.empty(), ("the window's start said: " + started).c_str());
        check(steady.find("-> PASS") != std::string::npos, ("dlss-steady PASS: " + steady).c_str());
        check(
            control.find("FAIL as it must") != std::string::npos,
            ("dlss-steady control FAIL as it must (an upscaler moving its colour back by a negated jitter): " + control)
                .c_str());
    }
    // ---- 0.9.13: W4's replay check while the eye is upscaled in place (the fake 1.25 times as bright) ----
    // A chain with 1, 2 and 3 extra passes found by structure (blocks of frames), proven by a check that replays the post
    // on the eye's scene as the post read it (upscaled); the control (ac_w4_check_resolve=1, the 0.9.12 check: the
    // game's resolve replayed) fails it (0.9.14: refused after 5 failures; a failure counted here): unlike pictures.
    fakeMode = 3;
    const auto chains = [&](const std::string& s, const char* verdict) {
        size_t n = 0;
        for (size_t p = s.find("found by structure "); p != std::string::npos; p = s.find("found by structure ", p + 1))
            n += s.compare(p + 19, std::strlen(verdict), verdict) == 0;
        // (0.9.14: a failed check is checked again before it refuses: "failed its replay check N of 5" counts too)
        if (std::strcmp(verdict, "REFUSED") == 0)
            for (size_t p = s.find("failed its replay check "); p != std::string::npos;
                 p = s.find("failed its replay check ", p + 1))
                ++n;
        return n;
    };
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3", L"1", ini.c_str());  // (W4's checks ride on W3's compares)
    const size_t logUp = log_text().size();
    Game g8;
    check(new_session(g8, 1), "W4's check while upscaling: a fresh game");
    const auto oneTwoThree = [](int f) { return 1 + (f / 60) % 3; };
    still_run(g8, 100, 180, oneTwoThree);
    a->session_destroyed();
    const size_t logCtl = log_text().size();
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_check_resolve", L"1", ini.c_str());
    Game g9;
    check(new_session(g9, 2), "W4's check control: a fresh game");
    still_run(g9, 100, 90, [](int) { return 2; });
    a->session_destroyed();
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_check_resolve", nullptr, ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3", L"0", ini.c_str());
    {
        const std::string up = log_text().substr(logUp, logCtl - logUp), ctl = log_text().substr(logCtl);
        const size_t proven = chains(up, "PROVEN"), refused = chains(up, "REFUSED"),
                     ctlRefused = chains(ctl, "REFUSED"), ctlProven = chains(ctl, "PROVEN");
        const bool upLine =
            has_text(up, "the post replayed on the eye's own scene as its post read it (upscaled in place)");
        std::snprintf(
            what, sizeof(what),
            "W4's check with the eye upscaled in place (1-3 extra passes by structure): %zu chains proven, %zu "
            "refused, the check's line names the upscaled scene: %s; control (ac_w4_check_resolve=1, the "
            "game's resolve replayed): %zu refused, %zu proven -> %s",
            proven, refused, upLine ? "yes" : "NO", ctlRefused, ctlProven,
            ctlRefused >= 1 && ctlProven == 0 ? "FAIL as it must" : "CHECK (unexpected control verdict)");
        std::printf("    %s\n", what);
        check(proven >= 3 && refused == 0 && upLine && ctlRefused >= 1 && ctlProven == 0, what);
    }
    // ---- 0.9.13: an extra pass sampling a second eye-size texture at its UV (W4's side-input crop) ----
    // Proven by its replay check with the side input over the part of the eye drawn; the control (ac_w4_side_whole=1,
    // the 0.9.12 replay: the whole side texture squeezed into the focus picture) fails it (0.9.14: counted as refused).
    fakeMode = 2;
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3", L"1", ini.c_str());
    const size_t logSide = log_text().size();
    Game g11;
    g11.sideRead = true;
    check(new_session(g11, 2), "the side-input session: a fresh game");
    still_run(g11, 100, 90, [](int) { return 2; });
    a->session_destroyed();
    const size_t logSideCtl = log_text().size();
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_side_whole", L"1", ini.c_str());
    Game g12;
    g12.sideRead = true;
    check(new_session(g12, 2), "the side-input control session: a fresh game");
    still_run(g12, 100, 90, [](int) { return 2; });
    a->session_destroyed();
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_side_whole", nullptr, ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3", L"0", ini.c_str());
    {
        const std::string side = log_text().substr(logSide, logSideCtl - logSide), ctl = log_text().substr(logSideCtl);
        const size_t proven = chains(side, "PROVEN"), refused = chains(side, "REFUSED"),
                     ctlRefused = chains(ctl, "REFUSED"), ctlProven = chains(ctl, "PROVEN");
        const bool said = has_text(side, "reads a screen-space side input at t1");
        std::snprintf(what, sizeof(what),
                      "an extra pass sampling a second eye-size texture: %zu proven, %zu refused, the crop said: %s; "
                      "control (ac_w4_side_whole=1): %zu refused, %zu proven -> FAIL as it must",
                      proven, refused, said ? "yes" : "NO", ctlRefused, ctlProven);
        std::printf("    %s\n", what);
        check(proven >= 1 && refused == 0 && said && ctlRefused >= 1 && ctlProven == 0, what);
    }
    // ---- 0.9.13: the look probe in a QVFR session with the upscaler (ac_look_probe=1), a still view ----
    fakeMode = 2;
    WritePrivateProfileStringW(L"mod_ac", L"ac_look_probe", L"1", ini.c_str());
    const size_t logLook = log_text().size();
    Game g10;
    check(new_session(g10, 0), "the look probe's QVFR session: a fresh game");
    head[0] = head[1] = head[2] = 0;
    for (int f = 0; f < 780; ++f) frame(g10);
    a->session_destroyed();
    WritePrivateProfileStringW(L"mod_ac", L"ac_look_probe", nullptr, ini.c_str());
    {
        const std::string look = log_text().substr(logLook);
        const auto line = [&](const char* t) {
            const size_t at = look.find(t);
            return at == std::string::npos ? std::string() : look.substr(at, look.find('\n', at) - at);
        };
        const std::string on = line("ac look: on (ac_look_probe 1"), sample = line("ac look (session "),
                          flicker = line("ac look flicker (session "), saved = line("ac look save 1 "),
                          focus = line("ac look save (session "), gate = line("ac gate look: "),
                          summary = line("ac look summary (session "), readers = line("ac look readers (session ");
        std::printf("    %s\n    %s\n    %s\n    %s\n    %s\n    %s\n    %s\n", sample.c_str(), flicker.c_str(),
                    saved.c_str(), focus.c_str(), readers.c_str(), summary.c_str(), gate.c_str());
        check(!on.empty() && on.find("QVFR, the eye offered 400x320") != std::string::npos, ("look on: " + on).c_str());
        check(sample.find("QVFR): the final 400x320") != std::string::npos &&
                  sample.find("the whole widened target: mean ") != std::string::npos &&
                  sample.find("of 400x320") == std::string::npos,
              ("look sample, QVFR: the final read, the widened scene's whole and the eye's part: " + sample).c_str());
        check(flicker.find("alternations") != std::string::npos, ("look flicker window: " + flicker).c_str());
        check(saved.find("queued as ac-look-") != std::string::npos &&
                  focus.find("the focus picture of view") != std::string::npos &&
                  focus.find("NOT queued") == std::string::npos,
              ("look saves: the final, the scene and the focus picture: " + saved + " / " + focus).c_str());
        check(gate.find("launch=qvfr") != std::string::npos && gate.find("-> PASS") != std::string::npos,
              ("look gate, QVFR: " + gate).c_str());
    }
    // ---- 0.9.19: the resolve fix with the upscaler and frame generation on (ac_upscale=1, ac_framegen=1) ----
    // The game resolves by ResolveSubresource in every 10th frame: the eye evaluated from that call's destination (the
    // fix's resolve), its focus view's colour the game's resolve replayed from the recording (W4's pass isn't seeded yet
    // at the post's first draw), frame generation's four views fresh in those frames; the control (ac_resolve_fix=0):
    // the focus view's colour W2's own box average in those frames.
    fakeMode = 2;
    struct FixRun {
        std::string log;
        size_t rsFrames = 0, four = 0, fresh4 = 0;
    };
    const auto fix_run = [&](const wchar_t* fix) {
        FixRun out;
        if (fix) WritePrivateProfileStringW(L"mod_ac", L"ac_resolve_fix", fix, ini.c_str());
        Game gf;
        check(new_session(gf, 0), "the resolve fix with the upscaler: a fresh game");
        const size_t at = log_text().size();  // (past the warm-up: W4's chain seen)
        head[0] = head[1] = head[2] = 0;
        for (int f = 0; f < 60; ++f) {
            gf.hwResolve = f % 10 == 9;
            seen.clear();
            frame(gf);
            if (!gf.hwResolve) continue;
            ++out.rsFrames;
            out.four += seen.size() == 4;
            out.fresh4 += fresh[0] && fresh[1] && fresh[2] && fresh[3];
        }
        a->session_destroyed();
        WritePrivateProfileStringW(L"mod_ac", L"ac_resolve_fix", nullptr, ini.c_str());
        out.log = log_text().substr(at);
        return out;
    };
    {
        const FixRun on = fix_run(nullptr), off = fix_run(L"0");
        const auto line = [](const std::string& s, const char* t) {
            const size_t at = s.find(t);
            return at == std::string::npos ? std::string() : s.substr(at, s.find('\n', at) - at);
        };
        const auto count_after = [](const std::string& l, const char* what) {
            const size_t p = l.find(what);
            return p == std::string::npos ? -1L : std::strtol(l.c_str() + p + std::strlen(what), nullptr, 10);
        };
        const std::string fl = line(on.log, "ac resolve fix: session "), ol = line(off.log, "ac resolve fix: session ");
        std::printf("    %s\n    %s\n", fl.c_str(), ol.c_str());
        const long fixedN = count_after(fl, "resolved the game's way "),
                   upFocus = count_after(fl, "the upscaler's focus input from the recording ");
        const bool w2Box = has_text(on.log, "W2's own box average of the room's samples");
        const bool pass = on.rsFrames == 6 && on.four == on.rsFrames && on.fresh4 == on.rsFrames && fixedN == 12 &&
                          upFocus == 12 && !w2Box;
        char w[600];
        std::snprintf(
            w, sizeof(w),
            "ac_dlss_warp gate resolve-fix-upscaler: ResolveSubresource frames %zu: four evaluations in %zu, "
            "frame generation's four views fresh in %zu; resolved the game's way %ld, the focus views' colour "
            "from the recording %ld, W2's box named %s -> %s",
            on.rsFrames, on.four, on.fresh4, fixedN, upFocus, w2Box ? "yes" : "no", pass ? "PASS" : "CHECK");
        std::printf("    %s\n", w);
        check(pass, w);
        const bool fails = count_after(ol, "the upscaler's focus input from the recording ") == 0 &&
                           has_text(off.log, "W2's own box average of the room's samples");
        std::snprintf(w, sizeof(w),
                      "ac_dlss_warp gate resolve-fix-upscaler control: ac_resolve_fix=0: the focus views' colour from "
                      "the recording %ld, W2's box named %s -> %s",
                      count_after(ol, "the upscaler's focus input from the recording "),
                      has_text(off.log, "W2's own box average of the room's samples") ? "yes" : "no",
                      fails ? "FAIL as it must" : "CHECK");
        std::printf("    %s\n", w);
        check(fails, w);
    }
    // ---- 0.9.21: the tone-map trial and the watch (ac_upscale_tonemap, ac_upscale_watch) ----
    // The fake copying its colour (an upscaler changing nothing): with the trial on, the colour it gets is in 0..1 and the
    // eye's resolve target afterwards (mapped back) is the scene's resolve within the stated bound; with it off, the
    // colour it gets is the scene's own (over 1) and the target exactly the resolve. The watch's lines in both.
    fakeMode = 1;
    struct TmRun {
        std::string log;
        float inMax = 0;
        double worst = -1, worstBound = -1, level = 0;
        size_t frames4 = 0;
        std::vector<float> want, got;
    };
    const auto tm_run = [&](bool tm) {
        TmRun r;
        WritePrivateProfileStringW(L"mod_ac", L"ac_upscale_tonemap", tm ? L"1" : nullptr, ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_upscale_watch", L"1", ini.c_str());
        const size_t at = log_text().size();
        Game gt;
        check(new_session(gt, 0), "the tone-map trial: a fresh game");
        fakeInMax = 0;
        fakeProbe = true;
        for (int f = 0; f < 40; ++f) {
            head[2] -= 0.02f;
            seen.clear();
            frame(gt);
            r.frames4 += seen.size() == 4;
        }
        fakeProbe = false;
        r.inMax = fakeInMax;
        // The scene (eye 1's, the frame's last) resolved again by the test against what the post read.
        ComPtr<ID3D11Texture2D> ref;
        ComPtr<ID3D11RenderTargetView> refRtv;
        host.d3d11_hooks_bypass(1);
        if (gpu.texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, D3D11_BIND_RENDER_TARGET, ref) &&
            SUCCEEDED(gpu.d->CreateRenderTargetView(ref.Get(), nullptr, &refRtv))) {
            ID3D11RenderTargetView* rt = refRtv.Get();
            gpu.c->OMSetRenderTargets(1, &rt, nullptr);
            gt.viewport();
            gpu.c->VSSetShader(gpu.fullVs.Get(), nullptr, 0);
            gpu.c->PSSetShader(gpu.resolvePs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* s = gt.sceneSrv.Get();
            gpu.c->PSSetShaderResources(0, 1, &s);
            gpu.c->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            gpu.c->PSSetShaderResources(0, 1, &none);
            gpu.c->OMSetRenderTargets(0, nullptr, nullptr);
            r.want = read_half(gpu.d, gpu.c, ref.Get());
            r.got = read_half(gpu.d, gpu.c, gt.resolve.Get());
        }
        host.d3d11_hooks_bypass(0);
        a->session_destroyed();
        WritePrivateProfileStringW(L"mod_ac", L"ac_upscale_tonemap", nullptr, ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_upscale_watch", nullptr, ini.c_str());
        r.log = log_text().substr(at);
        // L as the trial said it (its first frame; the level moves 5% a frame towards a like one here), 0.8 of it for
        // the bound (the bound grows as L falls).
        double L = 0;
        const size_t lp = r.log.find("ac upscale tonemap: session ");
        const size_t lv = lp == std::string::npos ? std::string::npos : r.log.find(": L ", lp);
        if (lv != std::string::npos && lv < r.log.find('\n', lp)) L = std::strtod(r.log.c_str() + lv + 4, nullptr);
        r.level = L;
        if (!r.want.empty() && r.want.size() == r.got.size()) {
            r.worst = r.worstBound = 0;
            for (size_t i = 0; i < r.want.size(); ++i) {
                const double x = r.want[i], err = std::fabs(r.got[i] - x);
                r.worst = std::max(r.worst, err);
                if (L > 0)
                    r.worstBound =
                        std::max(r.worstBound, err / (std::ldexp(1.0, -10) * (2 + x / (0.8 * L)) * x + 1e-6));
            }
        }
        return r;
    };
    {
        const TmRun on = tm_run(true), off = tm_run(false);
        const auto line = [](const std::string& s, const char* t) {
            const size_t at = s.find(t);
            return at == std::string::npos ? std::string() : s.substr(at, s.find('\n', at) - at);
        };
        const std::string onLine = line(on.log, "ac upscale tonemap: on ("),
                          endLine = line(on.log, "ends: views mapped "),
                          started = line(on.log, "ac upscale: started (session "),
                          watchOn = line(on.log, "ac upscale watch: on ("),
                          gateOn = line(on.log, "ac gate dlss-road-motion: "),
                          still = line(on.log, "ac upscale watch: standstill (session ");
        std::printf("    %s\n    %s\n    %s\n    %s\n    %s\n    %s\n", onLine.c_str(), started.c_str(),
                    endLine.c_str(), watchOn.c_str(), gateOn.c_str(), still.c_str());
        const bool pass = on.frames4 >= 35 && on.inMax > 0 && on.inMax < 1.0f && on.worstBound >= 0 &&
                          on.worstBound <= 1.0 && !onLine.empty() && has_text(started, "colour 0..1") &&
                          has_text(endLine, "not mapped (shown as drawn) 0") && !watchOn.empty() && !gateOn.empty() &&
                          !still.empty();
        char w[700];
        std::snprintf(
            w, sizeof(w),
            "ac_dlss_warp gate tonemap: four evaluations in %zu of 40 frames, the colour handed at most %.4f, "
            "L %.4f, the eye mapped back against the scene's resolve worst %.5f (%.2f of the bound), the on, "
            "started, end and watch lines %s -> %s",
            on.frames4, on.inMax, on.level, on.worst, on.worstBound,
            !onLine.empty() && !endLine.empty() && !watchOn.empty() && !gateOn.empty() ? "said" : "MISSING",
            pass ? "PASS" : "CHECK");
        std::printf("    %s\n", w);
        check(pass, w);
        const bool offFails = off.inMax > 1.0f && off.worst >= 0 && off.worst < 1e-6 &&
                              !has_text(off.log, "ac upscale tonemap:") &&
                              has_text(line(off.log, "ac upscale: started (session "), "colour HDR") &&
                              has_text(off.log, "ac gate dlss-road-motion: ");
        std::snprintf(w, sizeof(w),
                      "ac_dlss_warp gate tonemap control: the key off: the colour handed at most %.4f (the scene's), "
                      "the eye against the resolve worst %.6f, no tonemap line, the watch's gate said %s -> %s",
                      off.inMax, off.worst, has_text(off.log, "ac gate dlss-road-motion: ") ? "yes" : "no",
                      offFails ? "FAIL as it must" : "CHECK");
        std::printf("    %s\n", w);
        check(offFails, w);
    }
    fakeMode = 0;
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", nullptr, ini.c_str());
    const std::string all = log_text();
    const std::string log = all.substr(logStart, logMain - logStart), gate = all.substr(logMain, logGate - logMain),
                      off = all.substr(logGate, logOff - logGate), refusing = all.substr(logOff);
    check(has_text(refusing, "ac upscale: view 0 (session 4, frame ") && has_text(refusing, "the service answered 0"),
          "the refusing session: the answer of 0 said, shown as drawn");
    for (const char* key : {"ac upscale", "ac gate dlss", "ac gate dlaa", "ac gate fsr", "ac gate upscaler"})
        for (size_t p = all.find(key, logStart); p != std::string::npos; p = all.find(key, p + 1))
            std::printf("    %s\n", all.substr(p, std::min<size_t>(all.find('\n', p) - p, 500)).c_str());
    const auto has = [](const std::string& s, const char* t) { return s.find(t) != std::string::npos; };
    const auto line_of = [](const std::string& s, const char* t) {
        const size_t at = s.find(t);
        return at == std::string::npos ? std::string() : s.substr(at, s.find('\n', at) - at);
    };
    const auto passes = [&](const char* t) { return line_of(gate, t).find("-> PASS") != std::string::npos; };
    check(has(log, "ac upscale: on (ac_upscale 1, session 2)") && has(log, "ac upscale: started (session 2, frame "),
          "the on and started lines");
    check(has(log, "ac upscale: inputs (session 2, frame ") &&
              has(log,
                  "the eye's resolve target, after the game's "
                  "resolve draw") &&
              has(log, "evaluated in place") && has(log, "the game's resolve draw replayed by W4") &&
              has(log, "evaluated every frame whatever W4 replays after it"),
          "the inputs lines: the eye's resolve target in place, the focus view's colour the game's resolve replayed "
          "(0.9.12: at the eye's resolve, every frame)");
    check(passes("ac gate dlss-inputs: "), ("dlss-inputs PASS: " + line_of(gate, "ac gate dlss-inputs: ")).c_str());
    check(line_of(gate, "ac gate dlss-inputs control: ").find("FAIL as it must") != std::string::npos,
          ("dlss-inputs control FAIL as it must: " + line_of(gate, "ac gate dlss-inputs control: ")).c_str());
    check(passes("ac gate dlaa: ") && passes("ac gate dlss-focus: ") && passes("ac gate upscaler-switch: "),
          "dlaa, dlss-focus and upscaler-switch PASS");
    check(has(line_of(gate, "ac gate fsr: "), "FSR never chosen this session"), "fsr: CHECK, never chosen");
    check(!has(off, "ac upscale:") && !has(off, "ac gate dlss") && !has(off, "ac gate dlaa"),
          "ac_upscale=0: nothing of the upscaler's in the session's log (today's path)");
    check(!has(all.substr(logStart), "an exception in"), "no exception in any observer");
    up::testing::use_fake(nullptr);
    DeleteFileW(ini.c_str());
    return test_result();
#endif
}
