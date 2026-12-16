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
float4 PsTone(float4 p : SV_Position) : SV_Target {
    float3 c = res.Load(int3(p.xy, 0)).rgb;
    return float4(c / (1 + c), 1);
}
float4 PsCopy(float4 p : SV_Position) : SV_Target { return res.Load(int3(p.xy, 0)); }
)";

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
    ComPtr<ID3D11VertexShader> planeVs, fullVs;
    ComPtr<ID3D11PixelShader> planePs, resolvePs, tonePs, finalPs;
    ComPtr<ID3D11Buffer> camera, obj;
    bool make() {
        const auto pv = compile("VsPlane", "vs_5_0"), fv = compile("VsFull", "vs_5_0"),
                   pp = compile("PsPlane", "ps_5_0"), rp = compile("PsResolve", "ps_5_0"),
                   tp = compile("PsTone", "ps_5_0"), fp = compile("PsCopy", "ps_5_0");
        if (pv.empty() || fv.empty() || pp.empty() || rp.empty() || tp.empty() || fp.empty()) return false;
        D3D11_BUFFER_DESC cb = {320, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        D3D11_BUFFER_DESC ob = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        return SUCCEEDED(d->CreateVertexShader(pv.data(), pv.size(), nullptr, &planeVs)) &&
               SUCCEEDED(d->CreateVertexShader(fv.data(), fv.size(), nullptr, &fullVs)) &&
               SUCCEEDED(d->CreatePixelShader(pp.data(), pp.size(), nullptr, &planePs)) &&
               SUCCEEDED(d->CreatePixelShader(rp.data(), rp.size(), nullptr, &resolvePs)) &&
               SUCCEEDED(d->CreatePixelShader(tp.data(), tp.size(), nullptr, &tonePs)) &&
               SUCCEEDED(d->CreatePixelShader(fp.data(), fp.size(), nullptr, &finalPs)) &&
               SUCCEEDED(d->CreateBuffer(&cb, nullptr, &camera)) && SUCCEEDED(d->CreateBuffer(&ob, nullptr, &obj));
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
    ComPtr<ID3D11Texture2D> scene, depth, resolve, tone, finalTex[2], swap[2][3];
    ComPtr<ID3D11RenderTargetView> sceneRtv, resolveRtv, toneRtv, finalRtv[2];
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, resolveSrv, toneSrv;
    int frames = 0;
    uint64_t stateWrong = 0, resolves = 0;
    bool make() {
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, rs, scene) &&
                  g->texture(W, H, DXGI_FORMAT_R32_TYPELESS, 4, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE,
                             depth) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, resolve) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, tone) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[0]) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[1]);
        for (int v = 0; v < 2; ++v)
            for (int i = 0; i < 3; ++i) ok = ok && g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, swap[v][i]);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        ID3D11Device* d = g->d;
        return ok && SUCCEEDED(d->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv)) &&
               SUCCEEDED(d->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
               SUCCEEDED(d->CreateShaderResourceView(scene.Get(), nullptr, &sceneSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(resolve.Get(), nullptr, &resolveRtv)) &&
               SUCCEEDED(d->CreateShaderResourceView(resolve.Get(), nullptr, &resolveSrv)) &&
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
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (SUCCEEDED(c->Map(g->camera.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, cam, sizeof(cam));
                c->Unmap(g->camera.Get(), 0);
            }
            ID3D11RenderTargetView* r = sceneRtv.Get();
            c->OMSetRenderTargets(1, &r, dsv.Get());
            viewport();
            c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
            c->ClearRenderTargetView(sceneRtv.Get(), black);
            ID3D11Buffer* cbs[2] = {g->camera.Get(), g->obj.Get()};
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
            r = resolveRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->fullVs.Get(), nullptr, 0);
            c->PSSetShader(g->resolvePs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* s = sceneSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            ++resolves;
            {  // The game's state after its resolve draw (the mod's evaluation ran inside it) as it set it.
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
            r = toneRtv.Get();  // the tone pass (into 8 bits)
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->PSSetShader(g->tonePs.Get(), nullptr, 0);
            s = resolveSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            r = finalRtv[eye].Get();  // the final (into the eye's final)
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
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
};
std::vector<Seen> seen;
int seenFrame = 0;
bool fakeFails = false;

bool fake_evaluate(ID3D11DeviceContext* context, const up::testing::Eval& e) {
    seen.push_back({e.view, e.width, e.height, e.outWidth, e.outHeight, e.jitterX, e.jitterY, e.reset, seenFrame});
    if (fakeFails) return false;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    ComPtr<ID3D11RenderTargetView> rtv;
    device->CreateRenderTargetView(e.output, nullptr, &rtv);
    context->ClearRenderTargetView(rtv.Get(), kResult);
    return true;
}

simqvfr::DlssSettings settings(bool on, int focusScale) {
    simqvfr::DlssSettings s;
    s.on = on;
    s.focusScale = focusScale;
    return s;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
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
    Game game;
    game.g = &gpu;
    game.W = W;
    game.H = H;
    check(game.make(), "the game's targets (made after the rule was armed)");
    const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}},
                                {{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}}};
    float head[3] = {0, 0, 0};
    bool fresh[4] = {};
    uint64_t locateDiffer = 0;  // locates of one frame given different jitters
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
        const bool composed = a->qvfr_views_atlas_rects(eyes, rects, u) != nullptr;
        for (int v = 0; v < 4; ++v) {
            simqvfr::games::FramegenView fv;
            fresh[v] = composed && a->framegen_view(v, fv) && fv.fresh;
        }
        host.d3d11_hooks_bypass(0);
        ComPtr<ID3D11Query> done;
        const D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        if (SUCCEEDED(gpu.d->CreateQuery(&qd, &done))) {
            gpu.c->End(done.Get());
            BOOL finished = FALSE;
            while (gpu.c->GetData(done.Get(), &finished, sizeof(finished), 0) == S_FALSE) Sleep(0);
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
    size_t smaller = 0, smallFrames = 0;
    for (int f = 0; f < 30; ++f) {
        head[0] += 0.002f;
        seen.clear();
        frame(game);
        for (const Seen& s : seen)
            if (s.view >= 2 && s.width == 140 && s.height == 112 && s.outWidth == 280 && s.outHeight == 224) ++smaller;
        smallFrames += seen.size() == 4;
    }
    std::snprintf(
        what, sizeof(what),
        "focus scale 50: the focus views drawn 140x112 and upscaled to 280x224 in %zu evaluations (%zu frames "
        "with four)",
        smaller, smallFrames);
    check(smaller >= 20, what);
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
              has(log, "evaluated in place") && has(log, "W4's replay of the eye's resolve over the focus view"),
          "the inputs lines: the eye's resolve target in place, the focus view's W4 replay");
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
}
