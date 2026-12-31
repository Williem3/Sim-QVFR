// Assetto Corsa's mod (sim-qvfr-ac.dll, built with the SDK alone) on a WARP device through the core's real hooks, stage
// W3 (mod 0.6.0, ac_w2=1 ac_w3=1), on W2's synthetic frame of the game's shape (tests/ac_w2_warp_test.cpp: an off-axis
// camera, the eyes drawn right eye first, OpenComposite's copies, the core's compose played). Checked:
//  - the room sized by the VRAM cap (ac_w3_room_mb) for the headset menu's largest focus view;
//  - a box MOVING every frame (the core's gaze before each frame), with a newer gaze given between the eyes every 5th
//    frame: every composed frame's record is the box given before that frame, and the room's focus view is the scene
//    drawn with the recorded box (a reference render with that box's own projection);
//  - a live size change mid-session (qvfr_set_live_layout: 400x320), a live box change (qvfr_set_live), and the clamp
//    (640x512 asked, 400x320 drawn, the box kept), each with the room's geometry against the reference;
//  - the log: the room, the size change, the clamp, W3's compares PASS, the W3 verdict PASS.
#include <windows.h>
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "games/ac/game.h"
#include "games/qvfr_off.h"
#include "log.h"
#include "mod_api/host_services.h"
#include "mod_api/mod_loader.h"
#include "mod_api/plugin_adapter.h"
#include "quad/views4_layout.h"
#include "games/ac/mod_gate_logic.h"
#include "games/ac/mod_look_logic.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr char kShaders[] = R"(
cbuffer Camera : register(b0) { float4 cam[20]; };
cbuffer Obj : register(b1) { float4 rectXY; float4 zTone; };
struct V { float4 pos : SV_Position; float2 world : TEXCOORD0; };
V VsPlane(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(0, 1), float2(1, 0), float2(1, 0), float2(0, 1), float2(1, 1)};
    float2 t = c[id];
    float x = lerp(rectXY.x, rectXY.z, t.x), y = lerp(rectXY.y, rectXY.w, t.y), z = zTone.x;
    float n = cam[13].x, f = cam[13].y;
    V v;
    v.pos = float4(cam[4].x * x + cam[4].z * z, cam[5].y * y + cam[5].z * z, f / (f - n) * z - n * f / (f - n), z);
    v.world = float2(x, y);
    return v;
}
float4 PsPlane(V v) : SV_Target {
    float s = 0.5 + 0.5 * sin(v.world.x * 9 + zTone.z) * cos(v.world.y * 7 - zTone.z);
    return float4(s * 2.0 + 0.05, s * 1.2 + 0.1, (1 - s) * 1.5 + 0.02, 1) * zTone.y;
}
// A screen-space effect: its colour by the eye pixel (SV_Position over the screen size at +224).
float4 PsScreen(V v) : SV_Target {
    float2 uv = v.pos.xy / cam[14].xy;
    return float4(uv.x * 3, uv.y * 2, 0.5, 1);
}
// The reference's: the eye pixel a focus pixel shows (map.xy + p * map.zw).
cbuffer RefMap : register(b2) { float4 map; };
float4 PsScreenRef(V v) : SV_Target {
    float2 uv = (map.xy + v.pos.xy * map.zw) / cam[14].xy;
    return float4(uv.x * 3, uv.y * 2, 0.5, 1);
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
float3 Tone(float3 c) { float3 s = float3(1, 0.9, 0.75); return pow(s * c / (1 + s * c), 1 / 2.2); }
float4 PsFinal(float4 p : SV_Position) : SV_Target {
    float3 c = res.Load(int3(p.xy, 0)).rgb;
    float2 d = p.xy / cam[14].xy - float2(0.2, 0.3);
    return float4(Tone(c) * (1 - 1.2 * dot(d, d)), 1);
}
)";

std::vector<uint8_t> compile(const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, "ac_w2", nullptr, nullptr, entry, profile, 0, 0, &code, &errors))) {
        if (errors)
            std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return {};
    }
    const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {b, b + code->GetBufferSize()};
}

// The views' edges (tangents left, right, up, down): view 0 the left eye, view 1 mirrored.
constexpr float kEye[2][4] = {{-1.2f, 0.9f, 1.0f, -1.1f}, {-0.9f, 1.2f, 1.0f, -1.1f}};
constexpr float kNear = 0.05f, kFar = 5000.0f;
// The planes: x0, y0, x1, y1, z, tone, seed; the last drawn by PsScreen.
constexpr float kPlanes[3][7] = {{-4, -4, 4, 4, 2.5f, 1.0f, 0.3f},
                                 {-0.35f, -0.3f, 0.25f, 0.2f, 1.2f, 1.4f, 1.7f},
                                 {0.05f, -0.15f, 0.4f, 0.35f, 1.6f, 1.0f, 0.0f}};

// cbCamera (320 bytes) for edges `e` on a screen of w x h.
void camera_for(const float (&e)[4], float w, float h, float (&cam)[80]) {
    std::memset(cam, 0, sizeof(cam));
    cam[16] = 2 / (e[1] - e[0]);
    cam[18] = -(e[1] + e[0]) / (e[1] - e[0]);
    cam[21] = 2 / (e[2] - e[3]);
    cam[22] = -(e[2] + e[3]) / (e[2] - e[3]);
    cam[52] = kNear;
    cam[53] = kFar;
    cam[56] = w;
    cam[57] = h;
}

float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

struct Gpu {
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    ComPtr<ID3D11VertexShader> planeVs, fullVs;
    ComPtr<ID3D11PixelShader> planePs, screenPs, screenRefPs, resolvePs, finalPs;
    ComPtr<ID3D11Buffer> camera, obj, refMap;
    bool make() {
        const auto pv = compile("VsPlane", "vs_5_0"), fv = compile("VsFull", "vs_5_0"), pp = compile("PsPlane", "ps_5_0"),
                   sp = compile("PsScreen", "ps_5_0"), sr = compile("PsScreenRef", "ps_5_0"),
                   rp = compile("PsResolve", "ps_5_0"), fp = compile("PsFinal", "ps_5_0");
        if (pv.empty() || fv.empty() || pp.empty() || sp.empty() || sr.empty() || rp.empty() || fp.empty())
            return false;
        D3D11_BUFFER_DESC cb = {320, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_BUFFER_DESC ob = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_BUFFER_DESC rb = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        return SUCCEEDED(d->CreateVertexShader(pv.data(), pv.size(), nullptr, &planeVs)) &&
               SUCCEEDED(d->CreateVertexShader(fv.data(), fv.size(), nullptr, &fullVs)) &&
               SUCCEEDED(d->CreatePixelShader(pp.data(), pp.size(), nullptr, &planePs)) &&
               SUCCEEDED(d->CreatePixelShader(sp.data(), sp.size(), nullptr, &screenPs)) &&
               SUCCEEDED(d->CreatePixelShader(sr.data(), sr.size(), nullptr, &screenRefPs)) &&
               SUCCEEDED(d->CreatePixelShader(rp.data(), rp.size(), nullptr, &resolvePs)) &&
               SUCCEEDED(d->CreatePixelShader(fp.data(), fp.size(), nullptr, &finalPs)) &&
               SUCCEEDED(d->CreateBuffer(&cb, nullptr, &camera)) && SUCCEEDED(d->CreateBuffer(&ob, nullptr, &obj)) &&
               SUCCEEDED(d->CreateBuffer(&rb, nullptr, &refMap));
    }
    bool texture(UINT w, UINT h, DXGI_FORMAT f, UINT samples, UINT bind, ComPtr<ID3D11Texture2D>& t) {
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        return SUCCEEDED(d->CreateTexture2D(&td, nullptr, &t));
    }
    // The three planes with camera `cam` into the bound targets (`ref`: the screen plane by the reference's shader).
    void planes(const float (&cam)[80], bool ref) {
        c->UpdateSubresource(camera.Get(), 0, nullptr, cam, 0, 0);
        ID3D11Buffer* cbs[3] = {camera.Get(), obj.Get(), refMap.Get()};
        c->VSSetConstantBuffers(0, 2, cbs);
        c->PSSetConstantBuffers(0, 3, cbs);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(planeVs.Get(), nullptr, 0);
        for (int i = 0; i < 3; ++i) {
            const float o[8] = {kPlanes[i][0], kPlanes[i][1], kPlanes[i][2], kPlanes[i][3],
                                kPlanes[i][4], kPlanes[i][5], kPlanes[i][6], 0};
            c->UpdateSubresource(obj.Get(), 0, nullptr, o, 0, 0);
            c->PSSetShader(i < 2 ? planePs.Get() : ref ? screenRefPs.Get() : screenPs.Get(), nullptr, 0);
            c->Draw(6, 0);
        }
    }
    std::vector<uint8_t> read(ID3D11Texture2D* t, UINT bpp, UINT& w, UINT& h) {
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
        if (FAILED(d->CreateTexture2D(&td, nullptr, &s)))
            return px;
        c->CopyResource(s.Get(), t);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return px;
        px.resize(static_cast<size_t>(td.Width) * td.Height * bpp);
        for (UINT y = 0; y < td.Height; ++y)
            std::memcpy(px.data() + static_cast<size_t>(y) * td.Width * bpp, static_cast<uint8_t*>(m.pData) + y * m.RowPitch,
                        static_cast<size_t>(td.Width) * bpp);
        c->Unmap(s.Get(), 0);
        return px;
    }
};

// The game: the eyes drawn right eye first (its eye 0 is view 1).
struct Game {
    Gpu* g = nullptr;
    UINT W = 0, H = 0;
    int viewOf[2] = {1, 0};
    ComPtr<ID3D11Texture2D> scene, depth, resolve, finalTex[2], swap[2][3];
    ComPtr<ID3D11RenderTargetView> sceneRtv, resolveRtv, finalRtv[2];
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, resolveSrv;
    int frames = 0;
    std::function<void()> between;  // called between the eyes (a late xrLocateViews)
    std::function<void()> early;    // called after the frame's first call, before eye 0's scene (0.8.1)
    bool hwResolve = false;         // 0.9.19: the scene resolved by ResolveSubresource this frame (no resolve draw)
    bool make() {
        ID3D11Device* d = g->d;
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, rs, scene) &&
                  g->texture(W, H, DXGI_FORMAT_R32_TYPELESS, 4, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depth) &&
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
    void frame() {
        ID3D11DeviceContext* c = g->c;
        const float black[4] = {0, 0, 0, 0};
        ID3D11ShaderResourceView* none[2] = {};
        for (int eye = 0; eye < 2; ++eye) {
            if (eye == 1 && between)
                between();
            float cam[80];
            camera_for(kEye[viewOf[eye]], static_cast<float>(W), static_cast<float>(H), cam);
            ID3D11RenderTargetView* r = sceneRtv.Get();
            c->OMSetRenderTargets(1, &r, dsv.Get());
            viewport();
            if (eye == 0 && early)
                early();  // (the frame began at the bind above: W0 took its box there)
            c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
            c->ClearRenderTargetView(sceneRtv.Get(), black);
            g->planes(cam, false);
            // The post: the resolve, then the final.
            r = resolveRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->fullVs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* s = sceneSrv.Get();
            if (hwResolve) {
                c->ResolveSubresource(resolve.Get(), 0, scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
            } else {
                c->PSSetShader(g->resolvePs.Get(), nullptr, 0);
                c->PSSetShaderResources(0, 1, &s);
                c->Draw(3, 0);
                c->PSSetShaderResources(0, 2, none);
            }
            r = finalRtv[eye].Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->PSSetShader(g->finalPs.Get(), nullptr, 0);
            s = resolveSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            // OpenComposite's submit: the eye's final into its view's swapchain image.
            c->CopyResource(swap[viewOf[eye]][image()].Get(), finalTex[eye].Get());
        }
        ++frames;
    }
};

std::string log_text() { return read_text(simqvfr::log_file()); }

#ifdef SQVFR_AC_OFF_TEST
// A fast synthetic window can submit every frame between two ticks of GetThreadTimes. Give the measured
// thread a real job on one frame: check both eyes' pixel centres against their off-axis camera matrices.
// Only a liveness check on the cost meter, never a CPU benchmark.
bool stock_cpu_tick(UINT width, UINT height) {
    const auto sample = [](uint64_t& ticks) {
        FILETIME created, exited, kernel, user;
        if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
            std::printf("ac stock CPU setup: GetThreadTimes error %lu -> CHECK\n", GetLastError());
            return false;
        }
        const auto value = [](FILETIME t) { return (uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime; };
        ticks = value(kernel) + value(user);
        return true;
    };
    uint64_t before = 0, now = 0;
    if (!sample(before)) return false;
    const ULONGLONG started = GetTickCount64();
    UINT row = 0;
    do {
        for (const auto& eye : kEye) {
            float cam[80];
            camera_for(eye, static_cast<float>(width), static_cast<float>(height), cam);
            for (UINT y = row; y < row + 32; ++y) {
                const double v = (y % height + 0.5) / height;
                const double ty = eye[2] + v * (eye[3] - eye[2]);
                for (UINT x = 0; x < width; ++x) {
                    const double u = (x + 0.5) / width;
                    const double tx = eye[0] + u * (eye[1] - eye[0]);
                    if (!close_to(cam[16] * tx + cam[18], 2 * u - 1, 1e-6) ||
                        !close_to(cam[21] * ty + cam[22], 1 - 2 * v, 1e-6)) {
                        std::printf("ac stock CPU setup: camera mismatch at %u,%u -> CHECK\n", x, y % height);
                        return false;
                    }
                }
            }
        }
        row += 32;
        if (!sample(now)) return false;
        if (now > before) {
            std::printf("ac stock CPU setup: %u rows per eye, thread time advanced -> PASS\n", row);
            return true;
        }
    } while (GetTickCount64() - started < 1000);
    std::printf("ac stock CPU setup: thread time did not advance in 1 s -> CHECK\n");
    return false;
}
#endif

// 0.9.13 (the look probe's saves): a PNG's mean luminance on its 8-bit codes (Rec. 709 weights), by WIC; -1 unread.
double png_mean(const std::wstring& path, UINT& w, UINT& h) {
    w = h = 0;
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    ComPtr<IWICFormatConverter> conv;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) ||
        FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) ||
        FAILED(dec->GetFrame(0, &fr)) || FAILED(f->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)) ||
        FAILED(conv->GetSize(&w, &h)) || !w || !h)
        return -1;
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(px.size()), px.data()))) return -1;
    double sum = 0;
    for (size_t i = 0; i + 3 < px.size(); i += 4) sum += acmod::look_luma(px[i], px[i + 1], px[i + 2]);
    return sum / (static_cast<double>(w) * h);
}
// The file a "save <tag>: written <path> (" line of the core names.
std::wstring saved_path(const std::string& log, const std::string& tag) {
    const size_t at = log.find("save " + tag + ": written ");
    if (at == std::string::npos) return L"";
    const size_t p0 = at + tag.size() + 15, p1 = log.find(" (", p0);
    const std::string p = log.substr(p0, p1 - p0);
    return std::wstring(p.begin(), p.end());
}

// The scene drawn with focus edges `fe` (the reference), `fw` x `fh`, the screen plane by the eye pixel each focus pixel
// shows; RGB floats.
std::vector<float> reference(Gpu& gpu, const float (&fe)[4], const float (&e)[4], UINT W, UINT H, UINT fw, UINT fh) {
    std::vector<float> ref(static_cast<size_t>(fw) * fh * 3);
    ComPtr<ID3D11Texture2D> rc, rd, rr;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dv;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    if (!gpu.texture(fw, fh, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, D3D11_BIND_RENDER_TARGET, rc) ||
        !gpu.texture(fw, fh, DXGI_FORMAT_D32_FLOAT, 4, D3D11_BIND_DEPTH_STENCIL, rd) ||
        !gpu.texture(fw, fh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 0, rr) ||
        FAILED(gpu.d->CreateRenderTargetView(rc.Get(), nullptr, &rtv)) ||
        FAILED(gpu.d->CreateDepthStencilView(rd.Get(), &dd, &dv)))
        return {};
    float cam[80];
    camera_for(fe, static_cast<float>(W), static_cast<float>(H), cam);
    const float Fx = (fe[0] - e[0]) / (e[1] - e[0]) * W, Fy = (e[2] - fe[2]) / (e[2] - e[3]) * H;
    const float Fw = (fe[1] - fe[0]) / (e[1] - e[0]) * W, Fh = (fe[2] - fe[3]) / (e[2] - e[3]) * H;
    const float map[4] = {Fx, Fy, Fw / fw, Fh / fh};
    gpu.c->UpdateSubresource(gpu.refMap.Get(), 0, nullptr, map, 0, 0);
    const float black[4] = {0, 0, 0, 0};
    ID3D11RenderTargetView* r = rtv.Get();
    gpu.c->OMSetRenderTargets(1, &r, dv.Get());
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(fw), static_cast<float>(fh), 0, 1};
    gpu.c->RSSetViewports(1, &vp);
    gpu.c->ClearDepthStencilView(dv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
    gpu.c->ClearRenderTargetView(rtv.Get(), black);
    gpu.planes(cam, true);
    gpu.c->OMSetRenderTargets(0, nullptr, nullptr);
    gpu.c->ResolveSubresource(rr.Get(), 0, rc.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
    UINT w = 0, h = 0;
    const std::vector<uint8_t> px = gpu.read(rr.Get(), 8, w, h);
    if (px.size() < ref.size() / 3 * 8)
        return {};
    for (size_t i = 0; i < ref.size(); ++i) {
        uint16_t hv;
        std::memcpy(&hv, px.data() + (i / 3) * 8 + (i % 3) * 2, 2);
        ref[i] = half_to_float(hv);
    }
    return ref;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring ini = temp_path(L"simqvfr-ac-w3-warp-test.ini");
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w2", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3_room_mb", L"64", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_probe_at", L"none", ini.c_str());
    // 0.9.0: W3 without W4/W5 (the shipped defaults add them), its self-checks on; the box's take said explicitly (the
    // default is now 1).
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w5", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_checks", L"1", ini.c_str());
#ifdef SQVFR_AC_W3_BOX_AT_EYE
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3_box_at_eye", L"1", ini.c_str());
    const bool boxAtEye = true;
#else
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3_box_at_eye", L"0", ini.c_str());
    const bool boxAtEye = false;
#endif
#ifdef SQVFR_AC_W3_MASK
    WritePrivateProfileStringW(L"mod_ac", L"ac_fg_probe", L"1", ini.c_str());  // (0.9.5: the probe beside the mask)
#endif
#ifdef SQVFR_AC_OFF_TEST
    WritePrivateProfileStringW(L"mod_ac", L"ac_cost_window", L"10:100", ini.c_str());  // (the quiet window in 120 frames)
#endif
#ifdef SQVFR_AC_LOOK
    WritePrivateProfileStringW(L"mod_ac", L"ac_look_probe", L"1", ini.c_str());  // (0.9.13: the look probe, stock)
    WritePrivateProfileStringW(L"mod_ac", L"ac_qvfr_ab", L"1", ini.c_str());     // (0.9.17: the fence measure, stock)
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
#ifdef SQVFR_AC_OFF_TEST
    // 0.9.5, the off test ([experiment] qvfr_off_test=1): QVFR refused at the start with the core's notice, the game drawn
    // as stock (nothing widened), W0 only timing it: the stock numbers written to the log's folder for the cost line.
    {
        simqvfr::games::qvfr_off_reset_for_tests();
        simqvfr::games::qvfr_off_test_set_for_tests(1);
        a->instance_created(ini.c_str(), L"views4");
        simqvfr::games::QvfrStart s0;
        s0.layout = simqvfr::views4_layout(0.5, 0.35, 0.35);
        s0.focusFraction = s0.focusFractionY = 0.35;
        s0.ini = ini.c_str();
#ifdef SQVFR_AC_OFF_TEST_CORE_SKIP
        // As a real launch: the core skips the game's qvfr_start under qvfr_off_test=1 (xr_layer.cpp, "QVFR's start
        // skipped") and says "qvfr off" itself; the mod hears only instance_created, views_offered, the sessions.
        simqvfr::games::qvfr_off(simqvfr::games::QvfrOffReason::GameBuild, "forced by [experiment] qvfr_off_test");
        (void)s0;
#else
        check(!a->qvfr_start(s0), "the off test: QVFR refused at the start");
#endif
        const UINT SW = 800, SH = 640;
        a->views_offered(SW, SH);
        const SqvfrHost& h0 = simqvfr::mod_api::host_table();
        ComPtr<ID3D11Device> d0;
        ComPtr<ID3D11DeviceContext> c0;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d0, nullptr, &c0);
        if (d0)
            a->d3d11_session(d0.Get());
        check(d0 && h0.d3d11_hooks_installed() == 1, "the off test: the session observed (to time it)");
        Gpu g0;
        g0.d = d0.Get();
        g0.c = c0.Get();
        Game stockGame;
        stockGame.g = &g0;
        stockGame.W = SW;
        stockGame.H = SH;
        const bool made = d0 && g0.make() && stockGame.make();
        D3D11_TEXTURE2D_DESC sd = {};
        if (made)
            stockGame.scene->GetDesc(&sd);
        check(made && sd.Width == SW, "the off test: the game's targets as it asks them (nothing widened)");
#ifdef SQVFR_AC_LOOK
        const int stockFrames = 960;  // (0.9.13: past the look probe's first samples, a flicker window and a save)
#else
        const int stockFrames = 120;
#endif
        for (int f = 0; made && f < stockFrames; ++f) {
#ifndef SQVFR_AC_LOOK
            stockGame.hwResolve = f % 10 == 9;  // (0.9.19: the game's ResolveSubresource goes through untouched)
#endif
            stockGame.frame();
            if (f == 49) check(stock_cpu_tick(SW, SH), "the off test: measurable CPU work inside the stock window");
            a->frame_end();
            c0->Flush();  // (the game's present does it)
            if (f % 50 == 0) Sleep(1);
        }
#ifdef SQVFR_AC_LOOK
        UINT fw0 = 0, fh0 = 0;
        const std::vector<uint8_t> final0 =
            made ? g0.read(stockGame.finalTex[0].Get(), 4, fw0, fh0) : std::vector<uint8_t>();
#endif
        a->session_destroyed();
        const std::string log0 = log_text().substr(logStart);
#ifdef SQVFR_AC_LOOK
        {  // 0.9.17: the fence measure in the off test: eye 0 as stock, phase stock, no switch, no marker
            const size_t at = log0.find("ac gate fence-flips: phase=stock (Sim-QVFR off) view=eye0 frames=");
            const std::string fence =
                at == std::string::npos ? std::string() : log0.substr(at, log0.find('\n', at) - at);
            std::printf("    %s\n", fence.c_str());
            check(log0.find("ac fence: on (ac_qvfr_ab 1, session 1): the off test") != std::string::npos &&
                      !fence.empty() && fence.find("frames=0 ") == std::string::npos &&
                      log0.find("ac fence ab: the marker") == std::string::npos &&
                      log0.find("view=eye0_focus_scene") == std::string::npos,
                  "the fence measure, stock: eye 0 measured as phase stock (no focus view, no marker)");
        }
        {
            // The probe's final numbers against the eye's final read here on the same grid (still frames: the same).
            std::vector<float> grid(static_cast<size_t>(acmod::kLookGridW) * acmod::kLookGridH * 4);
            for (uint32_t y = 0; y < acmod::kLookGridH && !final0.empty(); ++y)
                for (uint32_t x = 0; x < acmod::kLookGridW; ++x) {
                    const uint32_t px = static_cast<uint32_t>((x + 0.5) * fw0 / acmod::kLookGridW),
                                   py = static_cast<uint32_t>((y + 0.5) * fh0 / acmod::kLookGridH);
                    for (int k = 0; k < 4; ++k)
                        grid[(static_cast<size_t>(y) * acmod::kLookGridW + x) * 4 + k] =
                            final0[(static_cast<size_t>(py) * fw0 + px) * 4 + k] / 255.0f;
                }
            const acmod::LookPicture want =
                acmod::look_picture(grid.data(), acmod::kLookGridW, acmod::kLookGridH, 0, acmod::kLookGridH);
            const auto line = [&](const char* t) {
                const size_t at = log0.find(t);
                return at == std::string::npos ? std::string() : log0.substr(at, log0.find('\n', at) - at);
            };
            const std::string sample = line("ac look (session 1, scene frame 300, eye 0, stock)"),
                              flicker = line("ac look flicker (session 1, eye 0, scene frames 601..720, stock)"),
                              saved = line("ac look save 1 (session 1"), gate = line("ac gate look: "),
                              control = line("ac gate look control: "), readers = line("ac look readers (session 1)");
            std::printf("    %s\n    %s\n    %s\n    %s\n    %s\n    %s\n", sample.c_str(), flicker.c_str(),
                        saved.c_str(), readers.c_str(), gate.c_str(), control.c_str());
            double mean = -1;
            const size_t m = sample.find("(8-bit steps, as stored): mean ");
            if (m != std::string::npos) mean = std::atof(sample.c_str() + m + 31);
            char what[300];
            std::snprintf(what, sizeof(what),
                          "the look probe, stock: eye 0's final mean %.2f in its line, %.2f from the final read here",
                          mean, want.mean);
            check(!sample.empty() && std::fabs(mean - want.mean) < 0.15 &&
                      sample.find("no widened target") != std::string::npos,
                  what);
            check(!flicker.empty() && flicker.find("alternations 0;") != std::string::npos,
                  ("the look probe, stock: a still view's flicker window, no alternation: " + flicker).c_str());
            check(saved.find("a still moment") != std::string::npos && saved.find("NOT queued") == std::string::npos,
                  ("the look probe, stock: the first save at a still moment: " + saved).c_str());
            check(gate.find("launch=stock") != std::string::npos && gate.find("-> PASS") != std::string::npos,
                  ("the look probe, stock: " + gate).c_str());
            check(control.find("FAIL as it must") != std::string::npos, control.c_str());
            // The saved final: a PNG whose mean is the final's (box-filtered: the mean stays).
            UINT pw = 0, ph = 0;
            const std::wstring png = saved_path(log0, "ac-look-s1-1-final-eye0");
            const double pm = png.empty() ? -1 : png_mean(png, pw, ph);
            double full = 0;
            for (size_t i = 0; i + 3 < final0.size(); i += 4)
                full += acmod::look_luma(final0[i], final0[i + 1], final0[i + 2]);
            full /= std::max<size_t>(1, final0.size() / 4);
            std::snprintf(what, sizeof(what),
                          "the look probe, stock: the saved final %ls %ux%u, mean %.2f (the final's %.2f)", png.c_str(),
                          pw, ph, pm, full);
            check(pm >= 0 && pw == fw0 && ph == fh0 && std::fabs(pm - full) < 2.0, what);
            const std::wstring scenePng = saved_path(log0, "ac-look-s1-1-scene-eye0");
            UINT sw = 0, sh = 0;
            check(!scenePng.empty() && png_mean(scenePng, sw, sh) >= 0 && sw == fw0,
                  "the look probe, stock: the scene colour saved as a PNG of the eye's size");
            DeleteFileW(png.c_str());
            DeleteFileW(scenePng.c_str());
        }
#endif
        const auto has0 = [&](const char* t) { return log0.find(t) != std::string::npos; };
        const size_t at = log0.find("stock cost (session 1, the off test");
        std::printf("%s\n", at == std::string::npos ? "(no stock line)" : log0.substr(at, log0.find('\n', at) - at).c_str());
        const std::wstring file = std::wstring(h0.log_dir()) + L"\\ac-stock-cost.txt";
        const acmod::GateCost stock = acmod::stock_parse(read_text(file));
        check(has0("ac: QVFR not started: the off test ([experiment] qvfr_off_test=1)"), "the off test: the mod's line");
        check(has0("qvfr off: "), "the off test: the core's \"qvfr off: \" line (the notice)");
        check(at != std::string::npos && has0("written to") && !has0("W2 on (ac_w2 1, session"),
              "the off test: the stock numbers written, no focus view");
        check(stock.valid && stock.gpuFrames > 0 && stock.eyeW == SW && stock.eyeH == SH && stock.offeredW == SW &&
                  stock.cpuMs > 0 && stock.windowSet && stock.windowFirst == 10 && stock.windowLast == 109 &&
                  stock.frames == 100,
              "the off test: the stock numbers' file read back (GPU frames timed, the eye drawn and offered)");
        check(has0("the eye drawn 800x640 (offered 800x640"), "the off test: the stock line names the eye drawn");
#ifndef SQVFR_AC_LOOK
        {  // 0.9.19: the resolve fix replaces nothing in the off test (the game's ResolveSubresource every 10th frame)
            const bool offLine = has0("ac resolve fix: off (session ");
            const bool replaced = has0("ac resolve fix: scene frame ") || has0("ac resolve fix: session ") ||
                                  has0("the game's resolve draw replayed") ||
                                  has0("REPLACED (");  // (W0's copy line: through, as stock)
            char w0[300];
            std::snprintf(w0, sizeof(w0),
                          "ac_off_warp gate resolve-fix: the off test, ResolveSubresource in 12 frames: the fix's off "
                          "line %s, anything replaced or counted %s -> %s",
                          offLine ? "said" : "NOT said", replaced ? "YES" : "no",
                          offLine && !replaced ? "PASS" : "CHECK");
            std::printf("%s\n", w0);
            check(offLine && !replaced, w0);
        }
#endif
        DeleteFileW(file.c_str());
        simqvfr::games::qvfr_off_test_set_for_tests(0);
        simqvfr::games::qvfr_off_reset_for_tests();
        DeleteFileW(ini.c_str());
        return test_result();
    }
#endif
#ifdef SQVFR_AC_W3_MASK
    // 0.9.5: the focus mask on, a box rounded 50% with a 4-texel margin, as the layer hands it at launch.
    {
        simqvfr::FocusArea rounded;
        rounded.radius = 0.5f;
        a->qvfr_set_focus_mask(true, rounded, 4);
    }
    const bool masked = true;
#else
    const bool masked = false;
#endif
    a->instance_created(ini.c_str(), L"views4");
    check(a->qvfr_live_resolution(), "W3: live resolution on (the focus sizes from the headset menu)");
    simqvfr::games::QvfrStart start;
    start.layout = simqvfr::views4_layout(0.5, 0.35, 0.35);
    start.focusFraction = 0.35;
    start.focusFractionY = 0.35;
    start.ini = ini.c_str();
    check(a->qvfr_start(start), "QVFR started (W3)");
    // The periphery at 50% of an 800x640 eye: the launch's focus view 280x224; at 64 MiB the room 2496 wide (64 MiB / 84
    // bytes a pixel / 320 rows, in 8s): the focus view up to 2480x320.
    const UINT W = 400, H = 320, ROOM = 2496;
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
    check(host.d3d11_hooks_installed() == 1, "the session's hooks in");
    Gpu gpu;
    gpu.d = device.Get();
    gpu.c = context.Get();
    check(gpu.make(), "the game's shaders");
    Game game;
    game.g = &gpu;
    game.W = W;
    game.H = H;
    check(game.make(), "the game's targets (made after the rule was armed)");

    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    for (int v = 0; v < 2; ++v) {
        views[v].pose.orientation.w = 1;
        views[v].fov = {std::atan(kEye[v][0]), std::atan(kEye[v][1]), std::atan(kEye[v][2]), std::atan(kEye[v][3])};
    }
    const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}},
                                {{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}}};
    // The core's gaze each frame (at xrLocateViews): view v's box centre.
    float gaze[2][2] = {};
    const bool valid[2] = {true, true};
    double box = 0.35;
    int composed = 0, refused = 0, recordWrong = 0, recordChecked = 0;
    ID3D11Texture2D* atlas = nullptr;
    float uv[4][4] = {};
    simqvfr::Views4Frame record{};
    char what[600];
    // One frame as the layer plays it: the views and the gaze before the game draws; after, the record and the atlas.
    // 0.8.1: a gaze given after the frame's first call, before eye 0's scene (`earlyGaze` when `earlyOn`): with
    // ac_w3_box_at_eye 1 the box is taken again there and the record is that gaze; else the one before the frame.
    float earlyGaze[2][2] = {{-0.2f, 0.1f}, {-0.22f, 0.1f}};
    bool earlyOn = false;
    int earlyFrames = 0;
    const auto one = [&](bool checkRecord) {
        a->qvfr_note_views(views, 2);
        a->qvfr_set_gaze(gaze, valid, true);
        game.early = earlyOn ? std::function<void()>([&] { a->qvfr_set_gaze(earlyGaze, valid, true); })
                             : std::function<void()>();
        earlyFrames += earlyOn ? 1 : 0;
        const bool useEarly = earlyOn && boxAtEye;
        const float drawn[2][2] = {{useEarly ? earlyGaze[0][0] : gaze[0][0], useEarly ? earlyGaze[0][1] : gaze[0][1]},
                                   {useEarly ? earlyGaze[1][0] : gaze[1][0], useEarly ? earlyGaze[1][1] : gaze[1][1]}};
        game.frame();
        a->frame_end();
        host.d3d11_hooks_bypass(1);
        simqvfr::Views4Frame r{};
        const bool rec = a->qvfr_take_frame(r);
        ID3D11Texture2D* const eyes[2] = {game.swap[0][(game.frames - 1) % 3].Get(), game.swap[1][(game.frames - 1) % 3].Get()};
        float u[4][4] = {};
        ID3D11Texture2D* t = a->qvfr_views_atlas_rects(eyes, rects, u);
        host.d3d11_hooks_bypass(0);
        if (t) {
            ++composed;
            atlas = t;
            record = r;
            std::memcpy(uv, u, sizeof(uv));
            if (checkRecord && rec) {
                // The record's box: the gaze given before the frame (not one given between the eyes), the box's size.
                ++recordChecked;
                for (int v = 0; v < 2; ++v) {
                    const float hw = static_cast<float>((kEye[v][1] - kEye[v][0]) * box / 2),
                                hh = static_cast<float>((kEye[v][2] - kEye[v][3]) * box / 2);
                    const float want[4] = {drawn[v][0] - hw, drawn[v][0] + hw, drawn[v][1] + hh, drawn[v][1] - hh};
                    for (int i = 0; i < 4; ++i)
                        if (std::fabs(r.focusTan[v][i] - want[i]) > 1e-5f) {
                            ++recordWrong;
                            break;
                        }
                }
            }
        } else {
            ++refused;
        }
    };
    // The room's focus view (view 0: the game's eye 1, drawn last) against the reference drawn with the record's box.
    const auto geometry = [&](UINT fw, UINT fh, const char* when) {
        D3D11_TEXTURE2D_DESC td = {W + ROOM, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_SHADER_RESOURCE, 0, 0};
        ComPtr<ID3D11Texture2D> flat;
        host.d3d11_hooks_bypass(1);
        bool ok = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &flat));
        std::vector<uint8_t> px;
        std::vector<float> ref;
        UINT w = 0, h = 0;
        if (ok) {
            context->ResolveSubresource(flat.Get(), 0, game.scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
            px = gpu.read(flat.Get(), 8, w, h);
            const float fe[4] = {record.focusTan[0][0], record.focusTan[0][1], record.focusTan[0][2], record.focusTan[0][3]};
            ref = reference(gpu, fe, kEye[0], W, H, fw, fh);
        }
        host.d3d11_hooks_bypass(0);
        size_t off = 0, n = 0;
        double sum = 0;
        for (UINT y = 0; y < fh && !px.empty() && !ref.empty() && w == W + ROOM; ++y)
            for (UINT x = 0; x < fw; ++x)
                for (UINT ch = 0; ch < 3; ++ch) {
                    uint16_t hv;
                    std::memcpy(&hv, px.data() + ((static_cast<size_t>(y) * w + W + 8 + x) * 8 + ch * 2), 2);
                    const float room = half_to_float(hv), want = ref[(static_cast<size_t>(y) * fw + x) * 3 + ch];
                    const double d = std::fabs(room - want);
                    sum += d;
                    off += d > 0.02 * std::fmax(1.0f, std::fabs(want)) ? 1 : 0;
                    ++n;
                }
        std::snprintf(what, sizeof(what), "%s: the room's focus view %ux%u against the scene drawn with the frame's recorded "
                                          "box: %zu of %zu values off by more than 2%% (mean %.5f)",
                      when, fw, fh, off, n, n ? sum / n : 0.0);
        // (0.9.5, the mask on: the corners past the shape hold the clear colour, a few percent of the view)
        check(n && (masked ? off <= n * 6 / 100 : off <= n / 200 && sum / n < 0.005), what);
    };

    // 1. The launch's box, fixed gaze: the eye order learned (the first frame refused), 60 frames.
    for (int f = 0; f < 60; ++f)
        one(false);
    check(composed >= 57 && refused >= 1, "the first 60 frames composed (the eye order learned)");
    // 2. The box moving every frame (a gaze sweep), a newer gaze given between the eyes every 5th frame (a late
    //    xrLocateViews): each frame's record is the box given before it, and the room is drawn with that box.
    for (int f = 0; f < 120; ++f) {
        const float s = 0.15f * std::sin(f * 0.21f), c = 0.12f * std::cos(f * 0.17f);
        gaze[0][0] = s;
        gaze[0][1] = c;
        gaze[1][0] = s - 0.02f;
        gaze[1][1] = c;
        game.between = f % 5 == 0 ? std::function<void()>([&] {
            const float late[2][2] = {{0.3f, -0.3f}, {0.3f, -0.3f}};
            a->qvfr_set_gaze(late, valid, true);
        })
                                  : std::function<void()>();
        earlyOn = f % 7 == 3;  // (0.8.1: a locate after the frame's take, before eye 0)
        one(true);
    }
    game.between = nullptr;
    earlyOn = false;
    game.early = nullptr;
    std::snprintf(what, sizeof(what), "the moving box: %d of %d composed frames' records are the box given before the frame "
                                      "(%d not)",
                  recordChecked - recordWrong, recordChecked, recordWrong);
    check(recordChecked >= 110 && recordWrong == 0, what);
    geometry(280, 224, "the moving box (its last frame)");
    // 3. A live size change: focus 50% x 50% of the native eye (the headset menu's density up): the focus view 400x320.
    a->qvfr_set_live_layout(simqvfr::views4_layout(0.5, 0.5, 0.5));
    for (int f = 0; f < 30; ++f)
        one(true);
    // (0.9.1: the atlas's cell held at the room's largest focus view: each region's pixels from the atlas's own size)
    const auto atlasSize = [&](UINT& w, UINT& h) {
        D3D11_TEXTURE2D_DESC d = {};
        if (atlas)
            atlas->GetDesc(&d);
        w = d.Width;
        h = d.Height;
    };
    UINT aw = 0, ah = 0;
    atlasSize(aw, ah);
    check(atlas && close_to(uv[2][2] * aw, 400, 1e-2) && close_to(uv[2][3] * ah, 320, 1e-2),
          "a live size change: the atlas's focus pictures 400x320");
    geometry(400, 320, "after the live size change");
    // 4. A live box change (the headset menu's focus size down to 30%).
    a->qvfr_set_live(0.30, 0.30, 1.0, true);
    box = 0.30;
    recordWrong = recordChecked = 0;
    for (int f = 0; f < 30; ++f)
        one(true);
    check(recordChecked >= 29 && recordWrong == 0, "a live box change: the records at 0.30 of the tangents");
    // 5. The clamp: focus 80% x 80% (640x512 asked) doesn't fit the room's 320 rows: drawn 400x320, the box kept.
    a->qvfr_set_live_layout(simqvfr::views4_layout(0.5, 0.8, 0.8));
    recordWrong = recordChecked = 0;
    for (int f = 0; f < 30; ++f)
        one(true);
    atlasSize(aw, ah);
    check(recordWrong == 0 && close_to(uv[2][2] * aw, 400, 1e-2), "the clamp: drawn 400x320, the box as given");
    geometry(400, 320, "clamped");
    // 6. On to the verdict (600 scene frames), the launch's sizes back.
    a->qvfr_set_live_layout(simqvfr::views4_layout(0.5, 0.35, 0.35));
    if (masked) {  // (0.9.5: the runtime showing only the box's left 85%: folded into the mask from here on)
        const float shown[4] = {0, 0, 0.85f, 1};
        a->qvfr_set_focus_visible(shown);
    }
    for (int f = 0; f < 360; ++f)
        one(false);
    const size_t logMain = log_text().size();
    a->session_destroyed();
    const std::string log = log_text().substr(logStart, logMain - logStart);
    const auto has = [&](const char* s) { return log.find(s) != std::string::npos; };
    check(has(boxAtEye ? "ac: W3: ac_w3 1, ac_w3_follow 1, ac_w3_room_mb 64, ac_w3_box_at_eye 1"
                       : "ac: W3: ac_w3 1, ac_w3_follow 1, ac_w3_room_mb 64, ac_w3_box_at_eye 0"),
          "W3's settings line");
    {
        // 0.8.1: the box's latency line: the early locates seen before eye 0, taken again only with ac_w3_box_at_eye.
        char want[160];
        std::snprintf(want, sizeof(want), "frames; taken again there in %d, ac_w3_box_at_eye)", boxAtEye ? earlyFrames : 0);
        const size_t at = log.find("W3: the box's latency (");
        std::printf("%s\n",
                    at == std::string::npos ? "(no latency line)" : log.substr(at, log.find('\n', at) - at).c_str());
        check(at != std::string::npos && log.find(want) != std::string::npos && earlyFrames >= 17,
              boxAtEye ? "the latency line: every early locate before eye 0 taken again there"
                       : "the latency line: early locates seen, the box not taken again (ac_w3_box_at_eye 0)");
    }
    check(has("W3 room: 2496x0 added beside the 400x320 eye (set by the VRAM cap): the focus view up to 2480x320 (the "
              "launch's 280x224, the headset menu's largest 3200x2560"),
          "the room: sized by the cap for the menu's largest");
    check(has("W3 on (ac_w3 1, session "), "W3 on");
    check(has("the focus view 400x320, was 280x224 (a live size change)"), "the live size change logged");
    check(has("W3 clamp (session ") && has("asked 640x512 doesn't fit the room (it holds 2480x320): drawn 400x320"),
          "the clamp logged once, with what more would need");
    check(has("W3 live sizes: the focus view's scales 0.500 x 0.500"), "the live layout taken");
    check(has("W3 compare (frame ") && has("the focus picture vs the eye's final, as displayed") &&
              has("the room vs the eye's scene colour, tone mapped") && !has(") -> FAIL ("),
          "W3's compares measured and PASS");
    check(!has("is NOT the box an eye drew with"), "no record/drawn mismatch");
    check(has("ac mvr: W3: the box following (ac_w3_follow 1): ") && has("with a newer gaze between the eyes") &&
              has("-> PASS (the box follows, sizes live"),
          "the W3 verdict PASS");
    {
        const size_t at = log.find("ac mvr: W3: the box following");
        std::printf("%s\n",
                    at == std::string::npos ? "(no W3 verdict)" : log.substr(at, log.find('\n', at) - at).c_str());
    }
    if (masked) {
        // 0.9.5: the mask drawn into each eye's depth, its check, W3's compares over the shape, the gate's lines.
        const std::string full = log_text().substr(logStart);  // (the gate's lines come at the session's end)
        const auto line = [&](const char* start) {
            const size_t at = full.find(start);
            const std::string l = at == std::string::npos ? std::string("(none)") : full.substr(at, full.find('\n', at) - at);
            std::printf("%s\n", l.c_str());
            return l;
        };
        line("ac mvr: mask (session ");
        line("ac mvr: mask check (frame ");
        check(has("ac mvr: mask: a box rounded 50%, margin 4 texels") && has("the first mask drawn: eye ") &&
                  has("mask check (frame ") && !has("misplaced) -> FAIL"),
              "the mask: its mesh from the core, drawn, its checks PASS");
        check(has("masked: the shape's cells only") && !has(") -> FAIL ("), "W3's compares over the shape, PASS");
        const std::string g = line("ac gate mask: ");
        check(g.find(" lost=0 ") != std::string::npos && g.find("-> PASS") != std::string::npos, "ac gate mask PASS");
        check(full.find("focus mask mesh (ac): asked for a box rounded 50% shown only in part") != std::string::npos &&
                  full.find("misplaced) -> FAIL") == std::string::npos,
              "qvfr_set_focus_visible folded into the mask: the core's mesh for the part shown, the checks PASS");
        check(line("ac gate mask control: ").find("-> FAIL as it must") != std::string::npos, "its control fails as it must");
        check(line("ac gate sweep: ").find("-> PASS") != std::string::npos, "ac gate sweep PASS (the sizes compared)");
        check(line("ac gate restart: ").find("sessions=2 ") != std::string::npos, "ac gate restart: two sessions");
        check(line("ac gate cost: ").find("gpu_ms=") != std::string::npos, "ac gate cost said");
        // The frame generation probe (ac_fg_probe 1): its answers and summary said, nothing of the room changed.
        line("ac probe: framegen: prev camera: ");
        line("ac probe: framegen: objects: ");
        line("ac probe: framegen: threads: ");
        check(line("ac probe: framegen: summary: ").find("wait thread: not visible to a mod") != std::string::npos &&
                  full.find("ac probe: framegen: hud: eye=1 ") != std::string::npos,
              "the frame generation probe: its lines and summary");
    }
    check(!has("an exception in"), "no exception in any observer");
    DeleteFileW(ini.c_str());
    return test_result();
}
