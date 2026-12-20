// Assetto Corsa's mod 0.9.8 (sim-qvfr-ac.dll, built with the SDK alone) on a WARP device through the core's real hooks
// and the core's real vector helper: frame generation's inputs on the live path (the pre-flight test of
// .claude/rules/framegen.md). A synthetic frame of the game's shape: per eye cbCamera written by Map(WRITE_DISCARD) into
// one dynamic 320-byte buffer as the game writes it (view +0, projection +64 stored as the game stores them: floats
// 4j..4j+3 output j's coefficients, a right-handed view, w = -z; near +208, far +212), two textured planes (a far wall
// at 2.5 m, a panel at 1.2 m) into the widened 4x MSAA scene colour and depth, the post, and the final copied to its
// swapchain image; the core's compose and frame generation's asks played as the layer plays them (the helper's frame
// boundary, the mod's frame_end, the record and the atlas in a hook bypass, then framegen_view for views 0-3).
//  - the convention read back and logged as the census's (column-major, forward -1); the helper's GPU-camera probe:
//    the matrices invert;
//  - the helper's first calls refused while its shaders compile: framegen_view answers 0 then, counted;
//  - the camera moved by a known (dx, dy): every texel of view 0 (an eye) and view 2 (its focus view) holds the analytic
//    vector for its own depth, in render pixels, x right, y down, towards the frame before (the focus view's at its
//    density: the eye's times the focus view's pixels over the box's); the camera still: zero;
//  - the gate's lines at the session's end (ac_checks 1): fg-vectors PASS and its control FAIL as it must, fg-on PASS,
//    fg-masks;
//  - a session with ac_framegen=0: nothing answered, no vectors made; the next session with it on again: fresh again.
// SQVFR_FG_NOT_WANTED ([experiment] framegen=0): the core doesn't want vectors: no caps, nothing answered, the helper
// never called (its first-call line never appears), the off line says why.
// 0.9.9, the UI mask: the game's HUD as Assetto Corsa draws it (the eye's last scene draw: a quad reading a 1280x720
// R8G8B8A8 UI target whose alpha is 1 over its left half, SRC_ALPHA / INV_SRC_ALPHA on colour, ONE / ONE MAX on alpha, no
// depth test): qvfr_ui_mask's texels against the known coverage over an eye's region of the atlas and its focus view's;
// the game's state after its HUD draw as it set it; a few frames without the HUD (that frame's mask holds no UI, the line
// says so once); fg-masks PASS with its control FAIL as it must; a session without a HUD says so and passes.
// 0.9.10, where the vectors miss: the map's lines after the gate's (the head box in the header); a session with a
// "bonnet" (a plane 1.8 m ahead at the bottom centre, beyond the head box's 1.5 m, fixed to the head while the world
// moves): its texels missed in the map's bottom centre cells and in the 1-2 m band, the head-only vector (zero here: the
// head still in the tracking space) fitting them (world_missed_fit_as_cockpit high), the scene without it near zero.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "engine/vectors_service.h"
#include "games/ac/game.h"
#include "layer/views4_internal.h"
#include "log.h"
#include "mod_api/host_services.h"
#include "mod_api/mod_loader.h"
#include "mod_api/plugin_adapter.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr char kShaders[] = R"(
cbuffer Camera : register(b0) { float4 cam[20]; };
cbuffer Obj : register(b1) { float4 rectXY; float4 zTone; float4 texOff; };
struct V { float4 pos : SV_Position; float2 world : TEXCOORD0; };
V VsPlane(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(0, 1), float2(1, 0), float2(1, 0), float2(0, 1), float2(1, 1)};
    float2 t = c[id];
    float4 w = float4(lerp(rectXY.x, rectXY.z, t.x), lerp(rectXY.y, rectXY.w, t.y), zTone.x, 1);
    // cbCamera as the game stores it: each matrix's float4 j the coefficients of output j.
    float4 v = float4(dot(cam[0], w), dot(cam[1], w), dot(cam[2], w), dot(cam[3], w));
    V o;
    o.pos = float4(dot(cam[4], v), dot(cam[5], v), dot(cam[6], v), dot(cam[7], v));
    o.world = w.xy;
    return o;
}
float4 PsPlane(V v) : SV_Target {
    float2 q = v.world.xy - texOff.xy;  // (the bonnet's pattern fixed to it, not to the world)
    float s = 0.5 + 0.5 * sin(q.x * 23 + zTone.z) * cos(q.y * 19 - zTone.z);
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
// The HUD: a quad in clip space (x -0.5..0.5, y -0.3..0.3) reading the UI target.
struct H { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
H VsHud(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1)};
    H o;
    o.uv = c[id];
    o.pos = float4(lerp(-0.5, 0.5, c[id].x), lerp(0.3, -0.3, c[id].y), 0.5, 1);
    return o;
}
Texture2D<float4> uiTex : register(t0);
float4 PsHud(H h) : SV_Target { return uiTex.Load(int3(h.uv * float2(1280, 720), 0)); }
Texture2D<float4> res : register(t0);
float4 PsFinal(float4 p : SV_Position) : SV_Target {
    float3 c = res.Load(int3(p.xy, 0)).rgb;
    return float4(c / (1 + c), 1);
}
)";

std::vector<uint8_t> compile(const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, "ac_fg", nullptr, nullptr, entry, profile, 0, 0, &code,
                          &errors))) {
        if (errors)
            std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return {};
    }
    const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {b, b + code->GetBufferSize()};
}

// The views' edges (tangents left, right, up, down): view 0 the left eye, view 1 mirrored.
constexpr float kEye[2][4] = {{-1.2f, 0.9f, 1.0f, -1.1f}, {-0.9f, 1.2f, 1.0f, -1.1f}};
constexpr float kNear = 0.05f, kFar = 15000.0f;
constexpr float kIpd = 0.064f;
// The planes in the world (camera at the origin looking down -z): x0, y0, x1, y1, z, tone, seed.
constexpr float kPlanes[2][7] = {{-8, -8, 8, 8, -2.5f, 1.0f, 0.3f}, {-0.45f, -0.35f, 0.35f, 0.4f, -1.2f, 1.3f, 1.7f}};

// cbCamera (80 floats) for view `v`'s edges with the camera (its eye) at `pos`, as the game stores it.
void camera_for(int v, const float (&pos)[3], float w, float h, float (&cam)[80]) {
    std::memset(cam, 0, sizeof(cam));
    const float* e = kEye[v];
    // The view: identity rotation, the eye's position taken off (each float4 one output's coefficients).
    cam[0] = 1, cam[3] = -pos[0];
    cam[5] = 1, cam[7] = -pos[1];
    cam[10] = 1, cam[11] = -pos[2];
    cam[15] = 1;
    // The projection, right-handed (w = -z), AC's depth: 0 near, 1 far.
    const float A = kFar / (kFar - kNear), B = -kNear * kFar / (kFar - kNear);
    cam[16] = 2 / (e[1] - e[0]);
    cam[18] = (e[1] + e[0]) / (e[1] - e[0]);
    cam[21] = 2 / (e[2] - e[3]);
    cam[22] = (e[2] + e[3]) / (e[2] - e[3]);
    cam[26] = -A;
    cam[27] = B;
    cam[30] = -1;
    cam[52] = kNear;
    cam[53] = kFar;
    cam[56] = w;
    cam[57] = h;
}

float half_to_float(uint16_t hv) {
    const uint32_t s = (hv >> 15) & 1, e = (hv >> 10) & 31, m = hv & 1023;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24)
                     : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

struct Gpu {
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    ComPtr<ID3D11VertexShader> planeVs, fullVs, hudVs;
    ComPtr<ID3D11PixelShader> planePs, resolvePs, finalPs, hudPs;
    ComPtr<ID3D11Buffer> camera, obj;
    ComPtr<ID3D11Texture2D> ui;
    ComPtr<ID3D11ShaderResourceView> uiSrv;
    ComPtr<ID3D11BlendState> hudBlend;
    ComPtr<ID3D11DepthStencilState> hudDepth;
    bool make() {
        const auto pv = compile("VsPlane", "vs_5_0"), fv = compile("VsFull", "vs_5_0"),
                   pp = compile("PsPlane", "ps_5_0"), rp = compile("PsResolve", "ps_5_0"),
                   fp = compile("PsFinal", "ps_5_0"), hv = compile("VsHud", "vs_5_0"), hp = compile("PsHud", "ps_5_0");
        if (pv.empty() || fv.empty() || pp.empty() || rp.empty() || fp.empty() || hv.empty() || hp.empty())
            return false;
        // The UI target: alpha 1 over its left half (the HUD's coverage), 0 over its right.
        std::vector<uint32_t> px(1280 * 720);
        for (UINT y = 0; y < 720; ++y)
            for (UINT x = 0; x < 1280; ++x)
                px[y * 1280 + x] = x < 640 ? 0xffcc33ffu : 0x00ffffffu;  // (ABGR: alpha 255, or 0)
        const D3D11_TEXTURE2D_DESC ud = {1280, 720, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA ui0 = {px.data(), 1280 * 4, 0};
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = FALSE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        if (FAILED(d->CreateVertexShader(hv.data(), hv.size(), nullptr, &hudVs)) ||
            FAILED(d->CreatePixelShader(hp.data(), hp.size(), nullptr, &hudPs)) ||
            FAILED(d->CreateTexture2D(&ud, &ui0, &ui)) || FAILED(d->CreateShaderResourceView(ui.Get(), nullptr, &uiSrv)) ||
            FAILED(d->CreateBlendState(&bd, &hudBlend)) || FAILED(d->CreateDepthStencilState(&dd, &hudDepth)))
            return false;
        // cbCamera as the game makes it: dynamic, written by Map(WRITE_DISCARD) for each eye.
        D3D11_BUFFER_DESC cb = {320, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        D3D11_BUFFER_DESC ob = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        return SUCCEEDED(d->CreateVertexShader(pv.data(), pv.size(), nullptr, &planeVs)) &&
               SUCCEEDED(d->CreateVertexShader(fv.data(), fv.size(), nullptr, &fullVs)) &&
               SUCCEEDED(d->CreatePixelShader(pp.data(), pp.size(), nullptr, &planePs)) &&
               SUCCEEDED(d->CreatePixelShader(rp.data(), rp.size(), nullptr, &resolvePs)) &&
               SUCCEEDED(d->CreatePixelShader(fp.data(), fp.size(), nullptr, &finalPs)) &&
               SUCCEEDED(d->CreateBuffer(&cb, nullptr, &camera)) && SUCCEEDED(d->CreateBuffer(&ob, nullptr, &obj));
    }
    bool texture(UINT w, UINT h, DXGI_FORMAT f, UINT samples, UINT bind, ComPtr<ID3D11Texture2D>& t) {
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        return SUCCEEDED(d->CreateTexture2D(&td, nullptr, &t));
    }
    // `bonnet` (0.9.10): the head's position, a plane 1.8 m ahead of it drawn too (fixed to the head), else null.
    void planes(const float (&cam)[80], const float* bonnet = nullptr) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(c->Map(camera.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, cam, sizeof(cam));
            c->Unmap(camera.Get(), 0);
        }
        ID3D11Buffer* cbs[2] = {camera.Get(), obj.Get()};
        c->VSSetConstantBuffers(0, 2, cbs);
        c->PSSetConstantBuffers(0, 2, cbs);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(planeVs.Get(), nullptr, 0);
        c->PSSetShader(planePs.Get(), nullptr, 0);
        for (const auto& p : kPlanes) {
            const float o[12] = {p[0], p[1], p[2], p[3], p[4], p[5], p[6], 0};
            c->UpdateSubresource(obj.Get(), 0, nullptr, o, 0, 0);
            c->Draw(6, 0);
        }
        if (bonnet) {
            const float o[12] = {bonnet[0] - 0.6f,
                                 bonnet[1] - 1.6f,
                                 bonnet[0] + 0.6f,
                                 bonnet[1] - 0.6f,
                                 bonnet[2] - 1.8f,
                                 1.2f,
                                 2.3f,
                                 0,
                                 bonnet[0],
                                 bonnet[1],
                                 0,
                                 0};
            c->UpdateSubresource(obj.Get(), 0, nullptr, o, 0, 0);
            c->Draw(6, 0);
        }
    }
    template <class T>
    std::vector<T> read(ID3D11Resource* r, UINT channels, UINT& w, UINT& h) {
        ComPtr<ID3D11Texture2D> t;
        std::vector<T> px;
        if (!r || FAILED(r->QueryInterface(IID_PPV_ARGS(&t))))
            return px;
        D3D11_TEXTURE2D_DESC td = {};
        t->GetDesc(&td);
        w = td.Width;
        h = td.Height;
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> s;
        if (FAILED(d->CreateTexture2D(&td, nullptr, &s)))
            return px;
        c->CopyResource(s.Get(), t.Get());
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return px;
        px.resize(static_cast<size_t>(td.Width) * td.Height * channels);
        for (UINT y = 0; y < td.Height; ++y)
            std::memcpy(px.data() + static_cast<size_t>(y) * td.Width * channels,
                        static_cast<uint8_t*>(m.pData) + y * m.RowPitch, sizeof(T) * td.Width * channels);
        c->Unmap(s.Get(), 0);
        return px;
    }
};

// The game: left eye first; the head (both eyes) at `head`.
struct Game {
    Gpu* g = nullptr;
    UINT W = 0, H = 0;
    ComPtr<ID3D11Texture2D> scene, depth, resolve, finalTex[2], swap[2][3];
    ComPtr<ID3D11RenderTargetView> sceneRtv, resolveRtv, finalRtv[2];
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, resolveSrv;
    int frames = 0;
    bool hud = false;          // the HUD drawn as each eye's last scene draw
    bool bonnet = false;       // 0.9.10: a plane fixed to the head 1.8 m ahead (the car's own bonnet)
    uint64_t hudStateWrong = 0, hudDraws = 0;  // the game's state after its HUD draw not as it set it
    bool make() {
        ID3D11Device* d = g->d;
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, rs, scene) &&
                  g->texture(W, H, DXGI_FORMAT_R32_TYPELESS, 4, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE,
                             depth) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, resolve) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[0]) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[1]);
        for (int v = 0; v < 2; ++v)
            for (int i = 0; i < 3; ++i)
                ok = ok && g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, swap[v][i]);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        return ok && SUCCEEDED(d->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv)) &&
               SUCCEEDED(d->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
               SUCCEEDED(d->CreateShaderResourceView(scene.Get(), nullptr, &sceneSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(resolve.Get(), nullptr, &resolveRtv)) &&
               SUCCEEDED(d->CreateShaderResourceView(resolve.Get(), nullptr, &resolveSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(finalTex[0].Get(), nullptr, &finalRtv[0])) &&
               SUCCEEDED(d->CreateRenderTargetView(finalTex[1].Get(), nullptr, &finalRtv[1]));
    }
    void viewport() {
        const D3D11_VIEWPORT v = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        g->c->RSSetViewports(1, &v);
    }
    int image() const { return frames % 3; }
    void frame(const float (&head)[3]) {
        ID3D11DeviceContext* c = g->c;
        const float black[4] = {0, 0, 0, 0};
        ID3D11ShaderResourceView* none[2] = {};
        for (int eye = 0; eye < 2; ++eye) {
            const float pos[3] = {head[0] + (eye ? kIpd / 2 : -kIpd / 2), head[1], head[2]};
            float cam[80];
            camera_for(eye, pos, static_cast<float>(W), static_cast<float>(H), cam);
            ID3D11RenderTargetView* r = sceneRtv.Get();
            c->OMSetRenderTargets(1, &r, dsv.Get());
            viewport();
            c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
            c->ClearRenderTargetView(sceneRtv.Get(), black);
            g->planes(cam, bonnet ? head : nullptr);
            if (hud) {
                const float factor[4] = {0.25f, 0.5f, 0.75f, 1};
                c->OMSetBlendState(g->hudBlend.Get(), factor, 0xffffffffu);
                c->OMSetDepthStencilState(g->hudDepth.Get(), 0);
                c->VSSetShader(g->hudVs.Get(), nullptr, 0);
                c->PSSetShader(g->hudPs.Get(), nullptr, 0);
                c->PSSetShaderResources(0, 1, g->uiSrv.GetAddressOf());
                c->Draw(6, 0);
                ++hudDraws;
                // The game's state as it set it, whatever the mod drew after its call.
                ID3D11RenderTargetView* rt = nullptr;
                ID3D11DepthStencilView* ds = nullptr;
                c->OMGetRenderTargets(1, &rt, &ds);
                ID3D11BlendState* b = nullptr;
                float fa[4] = {};
                UINT mask = 0;
                c->OMGetBlendState(&b, fa, &mask);
                ID3D11DepthStencilState* dss = nullptr;
                UINT ref = 0;
                c->OMGetDepthStencilState(&dss, &ref);
                ID3D11VertexShader* v = nullptr;
                c->VSGetShader(&v, nullptr, nullptr);
                ID3D11PixelShader* ps = nullptr;
                c->PSGetShader(&ps, nullptr, nullptr);
                ID3D11ShaderResourceView* sr = nullptr;
                c->PSGetShaderResources(0, 1, &sr);
                ID3D11Buffer* cb9 = nullptr;
                c->PSGetConstantBuffers(9, 1, &cb9);
                ID3D11RasterizerState* rs = nullptr;
                c->RSGetState(&rs);
                D3D11_VIEWPORT vps[4] = {};
                UINT nv = 4;
                c->RSGetViewports(&nv, vps);
                const bool same = rt == sceneRtv.Get() && ds == dsv.Get() && b == g->hudBlend.Get() &&
                                  std::memcmp(fa, factor, sizeof(fa)) == 0 && mask == 0xffffffffu &&
                                  dss == g->hudDepth.Get() && v == g->hudVs.Get() && ps == g->hudPs.Get() &&
                                  sr == g->uiSrv.Get() && cb9 == nullptr && rs == nullptr && nv == 1 &&
                                  vps[0].Width == static_cast<float>(W) && vps[0].TopLeftX == 0;
                hudStateWrong += same ? 0 : 1;
                for (IUnknown* u : std::initializer_list<IUnknown*>{rt, ds, b, dss, v, ps, sr, cb9, rs})
                    if (u)
                        u->Release();
                c->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
                c->OMSetDepthStencilState(nullptr, 0);
                c->PSSetShaderResources(0, 2, none);
            }
            r = resolveRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->fullVs.Get(), nullptr, 0);
            c->PSSetShader(g->resolvePs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* s = sceneSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            r = finalRtv[eye].Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->PSSetShader(g->finalPs.Get(), nullptr, 0);
            s = resolveSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            c->CopyResource(swap[eye][image()].Get(), finalTex[eye].Get());
        }
        ++frames;
    }
};

std::string log_text() {
    return read_text(simqvfr::log_file());
}

// A view's vectors (R16G16_FLOAT) and depth (R32_FLOAT) read back.
struct Read {
    std::vector<uint16_t> motion;
    std::vector<float> depth;
    UINT w = 0, h = 0;
};
Read read_view(Gpu& gpu, const simqvfr::games::FramegenView& fv) {
    Read r;
    if (!fv.motion || !fv.depth)
        return r;
    ComPtr<ID3D11Resource> m, d;
    fv.motion->GetResource(&m);
    fv.depth->GetResource(&d);
    UINT w2 = 0, h2 = 0;
    r.motion = gpu.read<uint16_t>(m.Get(), 2, r.w, r.h);
    r.depth = gpu.read<float>(d.Get(), 1, w2, h2);
    if (w2 != r.w || h2 != r.h)
        r.depth.clear();
    return r;
}

// Every texel against the analytic vector of a camera moved by (dx, dy) at the texel's own distance (from its depth):
// ((W/2) sx dx / D, -(H/2) sy dy / D) on the eye, times `scale` on a focus view. The worst error (pixels) and the mean
// vector over the texels.
double vector_error(const Read& r, double sx, double sy, double dx, double dy, double scaleX, double scaleY,
                    double eyeW, double eyeH, double& meanX, double& meanY, size_t& texels) {
    const double a = kFar / (static_cast<double>(kFar) - kNear),
                 b = -static_cast<double>(kNear) * kFar / (static_cast<double>(kFar) - kNear);
    double worst = 0, mx = 0, my = 0;
    texels = 0;
    for (UINT y = 2; y + 2 < r.h; ++y)
        for (UINT x = 2; x + 2 < r.w; ++x) {
            const size_t i = static_cast<size_t>(y) * r.w + x;
            const double dist = b / (r.depth[i] - a);
            if (!(dist > 0.1 && dist < 100))
                continue;
            const double ex = eyeW / 2 * sx * dx / dist * scaleX, ey = -eyeH / 2 * sy * dy / dist * scaleY;
            const double vx = half_to_float(r.motion[2 * i]), vy = half_to_float(r.motion[2 * i + 1]);
            worst = std::fmax(worst, std::fmax(std::fabs(vx - ex), std::fabs(vy - ey)));
            mx += vx;
            my += vy;
            ++texels;
        }
    meanX = texels ? mx / texels : 0;
    meanY = texels ? my / texels : 0;
    return worst;
}

// The UI mask (R8, 1 - coverage, laid out as the atlas) against the HUD's known coverage: on view 0's eye (W x H) the
// quad's left half, x 0.25..0.5 W, y 0.35..0.65 H; on its focus view (fw x fh) the same through the focus rect `f` on the
// eye. Texels within `margin` of an edge aren't judged. Counts of texels judged and wrong, each region.
struct MaskCheck {
    size_t eyeJudged = 0, eyeWrong = 0, eyeUi = 0, focusJudged = 0, focusWrong = 0, focusUi = 0;
};
MaskCheck mask_check(const std::vector<uint8_t>& m, UINT mw, UINT mh, const float (&uv)[4][4], UINT W, UINT H,
                     const double (&f)[4], bool hud) {
    MaskCheck r;
    const double x0 = 0.25 * W, x1 = 0.5 * W, y0 = 0.35 * H, y1 = 0.65 * H;
    const auto covered = [&](double x, double y, double margin, bool& sure) {
        sure = std::fabs(x - x0) > margin && std::fabs(x - x1) > margin && std::fabs(y - y0) > margin &&
               std::fabs(y - y1) > margin;
        return hud && x >= x0 && x < x1 && y >= y0 && y < y1;
    };
    for (int region = 0; region < 2; ++region) {
        const float* u = uv[region * 2];  // view 0's eye, then its focus view (uv[2])
        const UINT rx = static_cast<UINT>(u[0] * mw + 0.5f), ry = static_cast<UINT>(u[1] * mh + 0.5f),
                   rw = static_cast<UINT>(u[2] * mw + 0.5f), rh = static_cast<UINT>(u[3] * mh + 0.5f);
        for (UINT y = 0; y < rh; ++y)
            for (UINT x = 0; x < rw; ++x) {
                double ex = x + 0.5, ey = y + 0.5;
                if (region) {
                    ex = f[0] + ex * f[2] / rw;
                    ey = f[1] + ey * f[3] / rh;
                }
                bool sure = false;
                const bool ui = covered(ex, ey, 2.0, sure);
                if (!sure || rx + x >= mw || ry + y >= mh)
                    continue;
                const uint8_t v = m[static_cast<size_t>(ry + y) * mw + rx + x];
                const bool wrong = ui ? v > 8 : v < 247;
                (region ? r.focusJudged : r.eyeJudged) += 1;
                (region ? r.focusWrong : r.eyeWrong) += wrong ? 1 : 0;
                (region ? r.focusUi : r.eyeUi) += ui ? 1 : 0;
            }
    }
    return r;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
#ifdef SQVFR_FG_NOT_WANTED
    const std::wstring ini = temp_path(L"simqvfr-ac-framegen-off-warp-test.ini");
#else
    const std::wstring ini = temp_path(L"simqvfr-ac-framegen-warp-test.ini");
#endif
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w2", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w5", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_checks", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_framegen", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_fg_probe", L"1",
                               ini.c_str());  // (0.9.10: the HUD watch on the live path)
#ifdef SQVFR_FG_NOT_WANTED
    WritePrivateProfileStringW(L"experiment", L"framegen", L"0", ini.c_str());
#else
    WritePrivateProfileStringW(L"experiment", L"framegen", L"1", ini.c_str());
#endif
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());
    const size_t logStart = log_text().size();
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& ch : path)
        if (ch == L'/')
            ch = L'\\';
    std::string why;
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ac::kGame, why, "ac");
    check(a != nullptr, ("Assetto Corsa's mod loads" + (why.empty() ? std::string() : ": " + why)).c_str());
    if (!a)
        return test_result();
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
    if (!device)
        return test_result();
    a->d3d11_session(device.Get());
    a->session_destroyed();
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    Gpu gpu;
    gpu.d = device.Get();
    gpu.c = context.Get();
    check(gpu.make(), "the game's shaders");
    Game game;
    game.g = &gpu;
    game.W = W;
    game.H = H;
    game.hud = true;
    check(game.make(), "the game's targets (made after the rule was armed)");

    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    for (int v = 0; v < 2; ++v) {
        views[v].pose.orientation.w = 1;
        views[v].fov = {std::atan(kEye[v][0]), std::atan(kEye[v][1]), std::atan(kEye[v][2]), std::atan(kEye[v][3])};
    }
    const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}},
                                {{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}}};
    float head[3] = {0, 0, 0};
    simqvfr::games::FramegenView last[4];
    bool fresh[4] = {};
    ID3D11Texture2D* uiMask = nullptr;  // qvfr_ui_mask's answer this frame, with the atlas's places of the views
    float uiUv[4][4] = {};
    uint32_t atlasW = 0, atlasH = 0;
    uint64_t answered = 0, asked = 0, notAnswered = 0;
    // One frame as the layer plays it: the locate, the game's frame, xrEndFrame (the helper's frame boundary, the mod's
    // frame_end, the compose in a hook bypass, frame generation's asks).
    const auto frame = [&](Game& gm) {
        a->qvfr_note_views(views, 2);
        gm.frame(head);
        simqvfr::vectors::frame_ended();
        a->frame_end();
        host.d3d11_hooks_bypass(1);
        simqvfr::Views4Frame r{};
        a->qvfr_take_frame(r);
        ID3D11Texture2D* const eyes[2] = {gm.swap[0][(gm.frames - 1) % 3].Get(), gm.swap[1][(gm.frames - 1) % 3].Get()};
        float u[4][4] = {};
        ID3D11Texture2D* atlas = a->qvfr_views_atlas_rects(eyes, rects, u);
        const bool composed = atlas != nullptr;
        uiMask = composed ? a->qvfr_ui_mask() : nullptr;  // (right after the atlas, as the layer asks)
        std::memcpy(uiUv, u, sizeof(uiUv));
        if (atlas) {
            D3D11_TEXTURE2D_DESC ad = {};
            atlas->GetDesc(&ad);
            atlasW = ad.Width;
            atlasH = ad.Height;
        }
        for (int v = 0; v < 4; ++v) {
            fresh[v] = false;
            if (!composed)
                continue;
            ++asked;
            simqvfr::games::FramegenView fv;
            if (a->framegen_view(v, fv) && fv.fresh) {
                last[v] = fv;
                fresh[v] = true;
                ++answered;
            } else {
                ++notAnswered;
            }
        }
        host.d3d11_hooks_bypass(0);
        // The runtime's pacing: the frame's work done before the next frame starts (a WARP queue left to grow lags many
        // frames behind, past the time any read back waits).
        ComPtr<ID3D11Query> done;
        const D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        if (SUCCEEDED(gpu.d->CreateQuery(&qd, &done))) {
            gpu.c->End(done.Get());
            BOOL finished = FALSE;
            while (gpu.c->GetData(done.Get(), &finished, sizeof(finished), 0) == S_FALSE)
                Sleep(0);
        }
    };
    char what[640];

#ifdef SQVFR_FG_NOT_WANTED
    check(!a->framegen_caps().vectors && !a->framegen_caps().focusVectors,
          "frame generation not wanted ([experiment] framegen=0): no vectors offered");
    for (int f = 0; f < 60; ++f) {
        head[0] += 0.05f;
        frame(game);
    }
    std::snprintf(what, sizeof(what), "60 frames: %llu answers of %llu asks", static_cast<unsigned long long>(answered),
                  static_cast<unsigned long long>(asked));
    check(answered == 0, what);
    const size_t logEnd = log_text().size();
    a->session_destroyed();
    const std::string log = log_text().substr(logStart, logEnd - logStart);
    const auto has = [&](const char* s) { return log.find(s) != std::string::npos; };
    check(has("ac framegen: off (session 2): Sim-QVFR's frame generation doesn't want vectors this launch"),
          "the off line says why (the core doesn't want vectors)");
    check(!has("vectors: ac: view") && !has("ac framegen: on") && !has("ac framegen: cbCamera read back"),
          "nothing of frame generation's: the helper never called (its first-call line absent), no camera read back");
    check(!has("an exception in"), "no exception in any observer");
    DeleteFileW(ini.c_str());
    return test_result();
#else
    check(a->framegen_caps().vectors && a->framegen_caps().depth && a->framegen_caps().focusVectors &&
              !a->framegen_caps().uiMask,
          "framegen_caps: vectors, depth and the focus views' (no UI mask)");
    // Until all four views come fresh: the eye order learned, the camera read back, the helper's shaders compiled. Its
    // compile held at first (as half a second of a game's frames would see it): those frames refused, answered 0.
    simqvfr::vectors::gpu_shaders_hold(true);
    int warm = 0, heldFrames = 0;
    uint64_t heldAnswered = UINT64_MAX;
    bool released = false;
    for (; warm < 400; ++warm) {
        head[0] += 0.05f;
        frame(game);
        if (fresh[0] && fresh[1] && fresh[2] && fresh[3])
            break;
        if (!released && log_text().find("the helper refused view", logStart) != std::string::npos &&
            ++heldFrames >= 3) {
            heldAnswered = answered;  // (three frames refused and answered 0)
            released = true;
            simqvfr::vectors::gpu_shaders_hold(false);
            simqvfr::vectors::gpu_shaders_wait(20000);
        }
    }
    simqvfr::vectors::gpu_shaders_hold(false);
    std::snprintf(what, sizeof(what),
                  "the helper's shaders held: its calls refused and nothing answered for %d frames "
                  "(answers then %llu); all four views fresh %d frames in",
                  heldFrames, static_cast<unsigned long long>(heldAnswered), warm + 1);
    check(warm < 400 && released && heldAnswered == 0, what);
    // A known move: the head 0.05 m right and 0.02 m up since the frame before.
    head[0] += 0.05f;
    head[1] += 0.02f;
    frame(game);
    check(fresh[0] && fresh[1] && fresh[2] && fresh[3], "the moved frame: all four views fresh");
    const double sx = 2.0 / (kEye[0][1] - kEye[0][0]), sy = 2.0 / (kEye[0][2] - kEye[0][3]);
    // The focus view (view 2): the box 0.35 of view 0's tangents centred on its axis, 280x224 in the room.
    const double boxW = 0.35 * (kEye[0][1] - kEye[0][0]) / (kEye[0][1] - kEye[0][0]) * W,
                 boxH = 0.35 * (kEye[0][2] - kEye[0][3]) / (kEye[0][2] - kEye[0][3]) * H;
    {
        const Read e = read_view(gpu, last[0]), fo = read_view(gpu, last[2]);
        double mx = 0, my = 0, fx = 0, fy = 0;
        size_t n = 0, fn = 0;
        const double worst = e.depth.empty() ? 1e9 : vector_error(e, sx, sy, 0.05, 0.02, 1, 1, W, H, mx, my, n);
        const double fworst =
            fo.depth.empty() ? 1e9 : vector_error(fo, sx, sy, 0.05, 0.02, fo.w / boxW, fo.h / boxH, W, H, fx, fy, fn);
        std::snprintf(what, sizeof(what),
                      "view 0 (an eye, %ux%u): every texel's vector the analytic one for its depth "
                      "(worst %.3f pixels over %zu texels; mean %.3f, %.3f: right and up moved, so the "
                      "frame before's place is right and below... x %s, y %s)",
                      e.w, e.h, worst, n, mx, my, mx > 0 ? "positive" : "NOT positive",
                      my < 0 ? "negative" : "NOT negative");
        check(e.w == W && e.h == H && n > W * H / 2 && worst < 0.05 && mx > 1 && my < -0.3, what);
        std::snprintf(what, sizeof(what),
                      "view 2 (its focus view, %ux%u): the eye's vectors at the focus view's density "
                      "(x %.2f, y %.2f): worst %.3f pixels over %zu texels, mean %.3f, %.3f",
                      fo.w, fo.h, fo.w / boxW, fo.h / boxH, fworst, fn, fx, fy);
        check(fo.w == 280 && fo.h == 224 && fn > 280 * 224 / 2 && fworst < 0.1 && fx > mx * 1.5, what);
        check(!last[0].headRemoved && close_to(last[0].depthTerms[0], kFar / (kFar - kNear), 1e-6) &&
                  close_to(last[0].depthTerms[1], -kNear * kFar / (kFar - kNear), 1e-6),
              "the depth terms from near and far; the head's motion left in (no located pose in this test: said so)");
    }
    // The camera still: zero.
    frame(game);
    {
        const Read e = read_view(gpu, last[0]), fo = read_view(gpu, last[2]);
        double mx = 0, my = 0;
        size_t n = 0;
        const double worst = e.depth.empty() ? 1e9 : vector_error(e, sx, sy, 0, 0, 1, 1, W, H, mx, my, n);
        const double fworst = fo.depth.empty() ? 1e9 : vector_error(fo, sx, sy, 0, 0, 1, 1, W, H, mx, my, n);
        std::snprintf(what, sizeof(what),
                      "the camera still: the eye's and the focus view's vectors zero (worst %.4f, %.4f)", worst,
                      fworst);
        check(fresh[0] && fresh[2] && worst < 1e-3 && fworst < 1e-3, what);
    }
    // The UI mask (0.9.9): the HUD's coverage over view 0's eye and its focus view, the focus rect on the eye the box
    // 0.35 of the eye centred on its axis.
    const double focusRect[4] = {W * (0 - kEye[0][0]) / (kEye[0][1] - kEye[0][0]) - boxW / 2,
                                 H * kEye[0][2] / (kEye[0][2] - kEye[0][3]) - boxH / 2, boxW, boxH};
    {
        UINT mw = 0, mh = 0;
        const std::vector<uint8_t> m = uiMask ? gpu.read<uint8_t>(uiMask, 1, mw, mh) : std::vector<uint8_t>();
        const MaskCheck mc = mask_check(m, mw, mh, uiUv, W, H, focusRect, true);
        std::snprintf(what, sizeof(what),
                      "ac_framegen_warp gate ui-mask: mask=%ux%u (atlas %ux%u) eye_judged=%zu eye_ui=%zu eye_wrong=%zu "
                      "focus_judged=%zu focus_ui=%zu focus_wrong=%zu caps_ui=%d -> %s",
                      mw, mh, atlasW, atlasH, mc.eyeJudged, mc.eyeUi, mc.eyeWrong, mc.focusJudged, mc.focusUi,
                      mc.focusWrong, a->framegen_caps().uiMask ? 1 : 0,
                      uiMask && mw == atlasW && mh == atlasH && mc.eyeUi > 5000 && mc.eyeWrong == 0 &&
                              mc.focusUi > 5000 && mc.focusWrong == 0 && a->framegen_caps().uiMask
                          ? "PASS"
                          : "CHECK");
        check(std::string(what).find("-> PASS") != std::string::npos, what);
        // The control: the same texels against no HUD at all must fail.
        const MaskCheck none = mask_check(m, mw, mh, uiUv, W, H, focusRect, false);
        std::snprintf(what, sizeof(what),
                      "ac_framegen_warp gate ui-mask control: taken as no HUD: eye_wrong=%zu focus_wrong=%zu -> %s",
                      none.eyeWrong, none.focusWrong, none.eyeWrong > 5000 ? "FAIL as it must" : "CHECK");
        check(none.eyeWrong > 5000 && none.focusWrong > 5000, what);
        std::snprintf(what, sizeof(what), "the game's state after each of its %llu HUD draws as it set it (%llu not)",
                      static_cast<unsigned long long>(game.hudDraws), static_cast<unsigned long long>(game.hudStateWrong));
        check(game.hudDraws > 0 && game.hudStateWrong == 0, what);
    }
    // Moving on for the checks (a pair every 36 frames), then the session's end: the gate's lines. Eight frames without
    // the HUD among them: their masks hold no UI.
    size_t hudOffJudged = 0, hudOffWrong = 0;
    bool hudOffAnswered = false;
    for (int f = 0; f < 400; ++f) {  // (back and forth: the panel stays in view)
        head[0] += (f / 10) % 2 ? -0.05f : 0.05f;
        head[1] += (f / 25) % 2 ? 0.01f : -0.01f;
        game.hud = f < 200 || f >= 208;
        frame(game);
        if (f == 204 && uiMask) {
            UINT mw = 0, mh = 0;
            const std::vector<uint8_t> m = gpu.read<uint8_t>(uiMask, 1, mw, mh);
            const MaskCheck mc = mask_check(m, mw, mh, uiUv, W, H, focusRect, false);
            hudOffAnswered = true;
            hudOffJudged = mc.eyeJudged + mc.focusJudged;
            hudOffWrong = mc.eyeWrong + mc.focusWrong;
        }
    }
    std::snprintf(what, sizeof(what), "a frame without the HUD: its mask holds no UI (%s; %zu of %zu texels wrong)",
                  hudOffAnswered ? "answered" : "none answered", hudOffWrong, hudOffJudged);
    check(!hudOffAnswered || (hudOffJudged > 10000 && hudOffWrong == 0), what);
    std::snprintf(what, sizeof(what), "%llu asks answered, %llu not (the warm-up's)",
                  static_cast<unsigned long long>(answered), static_cast<unsigned long long>(notAnswered));
    check(answered > 1400, what);
    const size_t logMain = log_text().size();
    a->session_destroyed();
    const size_t logGate = log_text().size();
    // A session with ac_framegen=0: nothing answered.
    WritePrivateProfileStringW(L"mod_ac", L"ac_framegen", L"0", ini.c_str());
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    check(!a->framegen_caps().vectors, "ac_framegen=0 (a new session): no vectors offered");
    Game g2;
    g2.g = &gpu;
    g2.W = W;
    g2.H = H;
    check(g2.make(), "ac_framegen=0: a fresh game");
    answered = 0;
    for (int f = 0; f < 40; ++f) {
        head[0] += 0.05f;
        frame(g2);
    }
    check(answered == 0, "ac_framegen=0: nothing answered");
    a->session_destroyed();
    const size_t logOff = log_text().size();
    // ... and on again: fresh again (the session restarted, the helper's shaders already made).
    WritePrivateProfileStringW(L"mod_ac", L"ac_framegen", L"1", ini.c_str());
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    Game g3;
    g3.g = &gpu;
    g3.W = W;
    g3.H = H;
    g3.hud = false;    // (0.9.9: a session without a HUD)
    g3.bonnet = true;  // (0.9.10: with the car's own bonnet, fixed to the head while the world moves)
    check(g3.make(), "the restart: a fresh game");
    int again = 0;
    for (; again < 60; ++again) {
        head[0] += 0.05f;
        frame(g3);
        if (fresh[0] && fresh[1] && fresh[2] && fresh[3])
            break;
    }
    std::snprintf(what, sizeof(what), "a session restarted: all four views fresh again after %d frames", again + 1);
    check(again < 60, what);
    for (int f = 0; f < 300; ++f) {  // (moving: the checks' pairs, every 36 frames)
        head[0] += (f / 10) % 2 ? -0.05f : 0.05f;
        head[1] += (f / 25) % 2 ? 0.01f : -0.01f;
        frame(g3);
    }
    check(!a->framegen_caps().uiMask && uiMask == nullptr, "a session without a HUD: no UI mask offered or handed over");
    const size_t logOn = log_text().size();
    a->session_destroyed();

    const std::string all = log_text();
    const std::string log = all.substr(logStart, logMain - logStart), gate = all.substr(logMain, logGate - logMain),
                      off = all.substr(logGate, logOff - logGate), noHud = all.substr(logOn);
    const auto has = [](const std::string& s, const char* t) { return s.find(t) != std::string::npos; };
    for (const char* key :
         {"ac gate fg-", "ac framegen", "ac fg-vectors", "ac probe: framegen: census", "ac probe: framegen: hud"})
        for (size_t p = all.find(key, logStart); p != std::string::npos; p = all.find(key, p + 1))
            std::printf("    %s\n", all.substr(p, std::min<size_t>(all.find('\n', p) - p, 400)).c_str());
    check(has(log,
              "ac framegen: on (ac_framegen 1): vectors through the core's helper (cameras on the GPU, cbCamera view "
              "+0 projection +64, column-major, forward -1") &&
              has(log, "head box left 1.45 right 1.45 down 1.00 up 0.50 front 1.50 back 0.60 m (default") &&
              has(log, "UI mask looked for (ac_fg_ui_mask 1)"),
          "the start line: what is on");
    check(has(log, "ac cars: on (session 2, ac_cars unset: on with ac_framegen or ac_upscale)") &&
              has(log, "ac cars: learning 1 (session 2, scene frames ") &&
              has(log, "nothing learned: no other moving draw"),
          "the other cars' lines (0.9.14: ac_cars on with ac_framegen; this scene has no per-object buffer: nothing "
          "learned, no volumes)");
    check(has(log, "ac framegen: cbCamera read back (session 2, frame ") &&
              has(log,
                  "-> column-major (stored transposed: SQVFR_VECTORS_CAMERA_COLUMN_MAJOR), forward -1 (w = -z), as the "
                  "census showed"),
          "the convention read back: column-major, forward -1, as the census showed");
    check(has(log, "the helper refused view") && has(log, "vectors: ac: view 0 (frame generation): refused: "),
          "the helper's first calls refused (its shaders compiling): said by the mod and the helper");
    check(has(log, "vectors: ac: view 0 (frame generation): cameras on the GPU: the matrices at +0 and +64 invert") &&
              has(log, "vectors: ac: view 2 (frame generation): cameras on the GPU: the matrices at +0 and +64 invert"),
          "the helper's GPU-camera probe: the eye's and the focus view's matrices invert");
    check(has(log, "a 320-byte buffer, view at byte 0, projection at 64, column-major"),
          "the helper's state line: cameras on the GPU, cbCamera's layout");
    check(has(log, "ac framegen (session 2, frame ") && has(log,
                                                            "first vectors made: view 0 (eye 0) over 0,0 400x320 and "
                                                            "view 2 (its focus view) over 408,0 280x224"),
          "the first vectors' line: the eye's rect and the focus view's in the room");
    check(has(gate, "ac gate fg-vectors: ") && has(gate, "views=4 ") &&
              gate.find("-> PASS", gate.find("ac gate fg-vectors: ")) <
                  gate.find('\n', gate.find("ac gate fg-vectors: ")),
          "fg-vectors PASS");
    check(has(gate, "ac gate fg-vectors control: ") &&
              gate.find("-> FAIL as it must", gate.find("ac gate fg-vectors control: ")) <
                  gate.find('\n', gate.find("ac gate fg-vectors control: ")),
          "its control (zero vectors) FAIL as it must");
    check(has(gate, "ac gate fg-on: generated=") &&
              gate.find("-> PASS", gate.find("ac gate fg-on: ")) < gate.find('\n', gate.find("ac gate fg-on: ")),
          "fg-on PASS");
    check(has(log, "ac framegen: UI mask on: the HUD draw (the eye's last scene draw, reading the 1280x720 UI target, "
                   "format 28) drawn again into the mod's coverage target (696x320 A8, the room's layout: the eye at "
                   "0,0 400x320, its focus view at 408,0 280x224, by its own pixel shader)"),
          "the UI mask's on line: what was recognised, where it is drawn");
    check(has(log, "UI mask: the HUD draw not recognised in this frame (eye "), "the line when the HUD stops being recognised");
    const auto line_of = [](const std::string& s, const char* t) {
        const size_t at = s.find(t);
        return at == std::string::npos ? std::string() : s.substr(at, s.find('\n', at) - at);
    };
    const std::string masks = line_of(gate, "ac gate fg-masks: "), masksControl = line_of(gate, "ac gate fg-masks control: ");
    check(masks.find("ac gate fg-masks: ui=1 ui_frames=") == 0 && masks.find(" ui_missed=8 ") != std::string::npos &&
              masks.find(" reactive=0 glass=0 ") != std::string::npos && masks.find("-> PASS") != std::string::npos,
          ("fg-masks: the mask made, its frames without a HUD counted, PASS: " + masks).c_str());
    check(masksControl.find("-> FAIL as it must") != std::string::npos,
          ("fg-masks control (the mask taken as empty): FAIL as it must: " + masksControl).c_str());
    const std::string noHudMasks = line_of(noHud, "ac gate fg-masks: ");
    check(noHudMasks.find("ac gate fg-masks: ui=1 ui_frames=0 ") == 0 &&
              noHudMasks.find("no HUD drawn this session") != std::string::npos &&
              noHudMasks.find("-> PASS") != std::string::npos,
          ("a session without a HUD says so and passes: " + noHudMasks).c_str());
    // 0.9.10: the map's lines after the gate's; the main scene's misses near zero, the bonnet's where it is.
    const auto value = [](const std::string& l, const char* key) {
        const size_t at = l.find(key);
        return at == std::string::npos ? -1.0 : std::atof(l.c_str() + at + std::strlen(key));
    };
    const std::string mainMap = line_of(gate, "ac fg-vectors map (session "),
                      mainMiss = line_of(gate, "ac fg-vectors misses: ");
    const double mainShare = value(mainMiss, "world_missed=") * value(mainMiss, "world_missed_fit_as_cockpit=") / 100 /
                             std::max(1.0, value(line_of(gate, "ac gate fg-vectors: "), "world_judged="));
    check(
        mainMap.find("head box left 1.45 right 1.45 down 1.00 up 0.50 front 1.50 back 0.60 m (default") !=
                std::string::npos &&
            gate.find("ac fg-vectors map (") > gate.find("ac gate fg-masks control: ") && mainShare >= 0 &&
            mainShare < 0.01,
        ("the map after the gate's lines, the head box in its header; without a bonnet the world texels the head-only "
         "vector rescues are near none (" +
         std::to_string(100 * mainShare) + "% of the judged): " + mainMiss)
            .c_str());
    const std::string bMiss = line_of(noHud, "ac fg-vectors misses: "),
                      bDepth = line_of(noHud, "ac fg-vectors depth world"),
                      bRow6 = line_of(noHud, "ac fg-vectors map world row 6:"),
                      bRow1 = line_of(noHud, "ac fg-vectors map world row 1:");
    check(value(bMiss, "world_missed=") > 200 && value(bMiss, "world_missed_fit_as_cockpit=") > 90 &&
              bDepth.find(" 1-2m=0/") != std::string::npos && bRow6.find(" 0/100/100/") != std::string::npos &&
              bRow1.find("/100/") == std::string::npos,
          ("the bonnet: its texels missed in the bottom centre cells and in 1-2 m, the head-only vector fits them: " +
           bMiss + " / " + bDepth + " / " + bRow6)
              .c_str());
    // 0.9.10, the probe's HUD watch on the live path: the HUD draw appears, goes for 8 frames (a census the frame after:
    // the eye's last scene draws, the blended draws after the scene, every target with its later readers) and comes back.
    const std::string census = line_of(log, "ac probe: framegen: census 1/4 ");
    check(has(log, "ac probe: framegen: hud watch on (session 2)") &&
              has(log, "ac probe: framegen: hud draw appears (session 2, ") &&
              has(log, "reading a 1280x720 format 28 UI target") &&
              has(log, "ac probe: framegen: hud draw gone (session 2, ") &&
              census.find("the HUD draw gone since scene frame ") != std::string::npos &&
              census.find("ui_target_draws=0 ") != std::string::npos &&
              has(log, "ac probe: framegen: census 1 scene draw #") &&
              has(log, "ac probe: framegen: census 1 target 0: 400x320 f10 x4 (eye-size) ") &&
              has(gate + log, "ac probe: framegen: hud watch (session 2, "),
          ("the HUD watch on the live path: appears, goes, its census (scene draws, targets): " + census).c_str());
    check(has(off, "ac framegen: off (session 3): ac_framegen 0") && !has(off, "first vectors made") &&
              !has(off, "ac gate fg-vectors"),
          "ac_framegen=0: the off line, nothing made, no gate line");
    check(!has(all.substr(logStart), "an exception in"), "no exception in any observer");
    DeleteFileW(ini.c_str());
    return test_result();
#endif
}
