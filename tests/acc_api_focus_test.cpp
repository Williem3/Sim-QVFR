// Offline check of ACC's API-level QVFR, R1 step 1 (games/acc/api_focus.h) on a WARP device: a two-eye depth prepass
// shaped like UE's (each draw both eyes, the eye from SV_InstanceID, View and InstancedView at slots 1 and 2, each eye
// squeezed into its half of one viewport with clip distances, reversed Z), through the real context hooks.
//   - The View buffers are copied as the game maps them; each eye's focus twin made; each prepass draw drawn again
//     into a depth twin at the focus pair's size, the game's targets, viewports and constant buffers put back.
//   - The depth gate after the prepass: the twin's depth against the eye's at the same points, both eyes in
//     agreement at offset 0,0.
//   - What the game draws next sees its own state (its depth target still bound, its viewport, its View buffers).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "games/acc/api_focus.h"
#include "games/acc/focus_view.h"

using Microsoft::WRL::ComPtr;
namespace fv = acc::focus_view;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors))) {
        std::printf("compile %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

// UE's row-vector matrices: mul(float4, M) with M as stored (row_major in the shader).
constexpr const char* kShaders = R"(
cbuffer Pad : register(b0) { float4 Unused; };
cbuffer View : register(b1) { row_major float4x4 TranslatedWorldToClip; float4 ViewRest[191]; float4 WidthShare; };
cbuffer InstancedView : register(b2) { row_major float4x4 InstancedTranslatedWorldToClip; float4 InstancedRest[191]; float4 InstancedWidthShare; };
static const float3 kPoints[9] = {
    float3(-40, -40, 10), float3(0, 40, 10), float3(40, -40, 10),     // a wall 10 m ahead, over the whole view
    float3(-1, -1, 3), float3(-1, 1, 3), float3(1, 1, 3),             // a 2 m square 3 m ahead
    float3(-1, -1, 3), float3(1, 1, 3), float3(1, -1, 3) };
struct VOut { float4 pos : SV_Position; float2 clip : SV_ClipDistance0; };
VOut vs(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    VOut o;
    uint eye = instance % 2;
    float4 c = mul(float4(kPoints[vertex], 1), eye == 0 ? TranslatedWorldToClip : InstancedTranslatedWorldToClip);
    o.clip = float2(c.x + c.w, -c.x + c.w);
    float s = WidthShare.y;
    c.x = c.x * s / 2 + (eye == 0 ? -1 : 1) * (1 - s / 2) * c.w;
    o.pos = c;
    return o;
}
float4 ps_post(float4 pos : SV_Position) : SV_Target { return 1; }
)";

// A minimal View: camera at the origin looking down +z (TranslatedWorldToView = identity), the eye's projection, the
// fields focus_view reads, the width share at v195.
void fill_view(float* f, int floats, double ox, float rectX, float w, float h, float bw, float bh, float share) {
    std::memset(f, 0, floats * 4);
    fv::detail::M4 p;
    p.m[0][0] = 0.8;
    p.m[1][1] = 1.0;
    p.m[2][0] = ox;
    p.m[2][3] = 1;
    p.m[3][2] = 1.0;  // reversed Z, near 1 m
    fv::detail::M4 inv;
    fv::detail::invert(p, inv);
    fv::detail::M4 id;
    for (int i = 0; i < 4; ++i)
        id.m[i][i] = 1;
    for (const int v : {fv::kTranslatedWorldToClip, fv::kWorldToClip, fv::kViewToClip, fv::kViewToClipNoAA,
                        fv::kPrevProjection, fv::kPrevViewProj, fv::kPrevViewRotationProj, fv::kPrevViewToClip,
                        fv::kPrevTranslatedWorldToClip})
        fv::detail::store(f, v, p);
    for (const int v : {fv::kClipToWorld, fv::kClipToView, fv::kClipToTranslatedWorld, fv::kPrevClipToView, fv::kPrevInvViewProj})
        fv::detail::store(f, v, inv);
    fv::detail::store(f, fv::kClipToPrevClip, id);
    fv::detail::set4(f, fv::kViewRectMin, rectX, 0, 0, 0);
    fv::detail::set4(f, fv::kViewSizeAndInvSize, w, h, 1 / w, 1 / h);
    fv::detail::set4(f, fv::kBufferSizeAndInvSize, bw, bh, 1 / bw, 1 / bh);
    f[195 * 4 + 1] = share;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr,
                                 &context))) {
        std::printf("FAIL no WARP device\n");
        return 1;
    }
    acc::ApiFocusConfig config;
    config.on = true;
    config.box = 0.5;
    config.density = 1.0;
    config.gateFirst = 2;
    config.gateEvery = 1;
    config.gateSamples = 2;
    check(acc::api_focus_start(device.Get(), config), "started on the device's immediate context");

    // The eyes: 128x96 each, side by side with UE's 2 px between, in a 260x99 target (UE's 6928x2784 shape).
    const float w = 128, h = 96, bw = 2 * w + 4, bh = h + 3, share = static_cast<float>(2 * w / (2 * w + 2));
    const ComPtr<ID3DBlob> vsCode = compile(kShaders, "vs", "vs_5_0"), psCode = compile(kShaders, "ps_post", "ps_5_0");
    if (!vsCode || !psCode)
        return 1;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
    device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps);
    D3D11_BUFFER_DESC bd = {8192, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> view, instanced, pad;
    device->CreateBuffer(&bd, nullptr, &view);
    bd.ByteWidth = 4096;
    device->CreateBuffer(&bd, nullptr, &instanced);
    bd.ByteWidth = 256;
    device->CreateBuffer(&bd, nullptr, &pad);
    D3D11_TEXTURE2D_DESC td = {static_cast<UINT>(bw), static_cast<UINT>(bh), 1, 1, DXGI_FORMAT_R32_TYPELESS, {1, 0},
                               D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> depth;
    device->CreateTexture2D(&td, nullptr, &depth);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> dsv;
    device->CreateDepthStencilView(depth.Get(), &dd, &dsv);
    // A shadow map's depth target (another size): its two-eye-looking draws aren't the eyes' and aren't drawn again.
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Width = sd.Height = 64;
    ComPtr<ID3D11Texture2D> shadowTex;
    device->CreateTexture2D(&sd, nullptr, &shadowTex);
    ComPtr<ID3D11DepthStencilView> shadowDsv;
    device->CreateDepthStencilView(shadowTex.Get(), &dd, &shadowDsv);
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    // The base pass's GBuffer: three colour targets on the eye depth (the gate's moment).
    ComPtr<ID3D11Texture2D> gbuffer[3];
    ComPtr<ID3D11RenderTargetView> rtv[3];
    for (int i = 0; i < 3; ++i) {
        device->CreateTexture2D(&td, nullptr, &gbuffer[i]);
        device->CreateRenderTargetView(gbuffer[i].Get(), nullptr, &rtv[i]);
    }
    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_GREATER;  // reversed Z
    ComPtr<ID3D11DepthStencilState> depthState;
    device->CreateDepthStencilState(&ds, &depthState);
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    ComPtr<ID3D11RasterizerState> raster;
    device->CreateRasterizerState(&rd, &raster);

    bool gameStateKept = true;
    for (int frame = 0; frame < 5; ++frame) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(view.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 2048, 0.1, 0, w, h, bw, bh, share);  // left eye
            context->Unmap(view.Get(), 0);
        }
        if (SUCCEEDED(context->Map(instanced.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 1024, -0.1, w + 2, w, h, bw, bh, share);  // right eye
            context->Unmap(instanced.Get(), 0);
        }
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
        context->OMSetRenderTargets(0, nullptr, dsv.Get());
        context->OMSetDepthStencilState(depthState.Get(), 0);
        context->RSSetState(raster.Get());
        const D3D11_VIEWPORT vp = {0, 0, 2 * w + 2, h, 0, 1};
        const D3D11_RECT sc = {0, 0, static_cast<LONG>(2 * w + 2), static_cast<LONG>(h)};
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        ID3D11Buffer* cbs[3] = {pad.Get(), view.Get(), instanced.Get()};
        context->VSSetConstantBuffers(0, 3, cbs);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(nullptr, nullptr, 0);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (int i = 0; i < 12; ++i)  // UE's prepass: many draws (the gate waits for a real share of them)
            context->DrawInstanced(9, 2, 0, 0);
        // The shadow map's draw.
        context->OMSetRenderTargets(0, nullptr, shadowDsv.Get());
        context->DrawInstanced(9, 2, 0, 0);
        context->OMSetRenderTargets(0, nullptr, dsv.Get());
        // What the game sees after the draw: its own targets, viewport and View buffers.
        {
            ID3D11DepthStencilView* boundDsv = nullptr;
            ID3D11RenderTargetView* boundRtv = nullptr;
            context->OMGetRenderTargets(1, &boundRtv, &boundDsv);
            UINT n = 1;
            D3D11_VIEWPORT got{};
            context->RSGetViewports(&n, &got);
            ID3D11Buffer* got3[3] = {};
            context->VSGetConstantBuffers(0, 3, got3);
            gameStateKept = gameStateKept && boundDsv == dsv.Get() && !boundRtv && n == 1 && got.Width == vp.Width &&
                            got3[1] == view.Get() && got3[2] == instanced.Get();
            for (ID3D11Buffer* b : got3)
                if (b)
                    b->Release();
            if (boundDsv)
                boundDsv->Release();
            if (boundRtv)
                boundRtv->Release();
        }
        // The base pass after the prepass (the gate's moment): the GBuffer on the eye depth.
        ID3D11RenderTargetView* r[3] = {rtv[0].Get(), rtv[1].Get(), rtv[2].Get()};
        context->OMSetRenderTargets(3, r, dsv.Get());
        context->PSSetShader(ps.Get(), nullptr, 0);
        context->Draw(3, 0);
        acc::api_focus_frame_end();
    }
    const acc::ApiFocusTotals t = acc::api_focus_totals();
    char what[240];
    std::snprintf(what, sizeof(what), "every prepass draw drawn again (%llu of 60; none into the shadow map), the focus views %dx%d", t.reissued,
                  t.focusSize[0], t.focusSize[1]);
    check(t.reissued == 60 && t.focusSize[0] == 64 && t.focusSize[1] == 48, what);
    check(t.viewWrites >= 10 && t.twinsMade == 2 && t.syntheses >= 10 && t.skippedNoView == 0 && t.skippedNoTwin == 0,
          "both View buffers copied as mapped, two focus twins, made again each frame");
    check(gameStateKept, "the game's depth target, viewport and View buffers bound again after each re-issue");
    std::snprintf(what, sizeof(what), "the depth gate ran (%llu) and both eyes agree at 0,0: %.2f%% and %.2f%% (best offsets "
                  "%d,%d and %d,%d)", t.gates, t.lastAgree[0] * 100, t.lastAgree[1] * 100, t.lastBest[0][0],
                  t.lastBest[0][1], t.lastBest[1][0], t.lastBest[1][1]);
    check(t.gates == 2 && t.lastAgree[0] > 0.97 && t.lastAgree[1] > 0.97 && t.lastBest[0][0] == 0 && t.lastBest[0][1] == 0 &&
              t.lastBest[1][0] == 0 && t.lastBest[1][1] == 0,
          what);
    acc::api_focus_stop();
    std::printf("%s\n", failures ? "acc_api_focus_test: FAILED" : "acc_api_focus_test: all passed");
    return failures ? 1 : 0;
}
