// Offline check of the upscaler service (engine/upscale_service.h, SqvfrHost::upscale_*) through the host table on a
// WARP device, NGX and FSR replaced by the service's fake (no NVIDIA or AMD runtime on WARP). What the fake can't show
// is NGX's and FSR's own work: whether they take these textures, flags and numbers on a real GPU
// (tests/upscale_service_check.cpp, NGX builds, not in the suite). What it shows: the choice of upscaler and why; the
// depth convention from the depth terms; start, state, jitter, evaluate and stop as a state machine; the jitter's
// convention (render pixels, the clip shift 2 jx / w, -2 jy / h, the phase moving once a frame, 0 whenever the view
// won't be evaluated); the inputs the upscaler is handed (the depth and vectors copied from the mod's rectangles, the
// colour's place, the camera numbers); the result written into the output rectangle and nowhere else; live settings
// taken at the frame boundary once they hold; a new size remade once it holds; the format contract's refusals with
// their log lines; the caller's D3D state put back; the mod's observers seeing none of the core's calls; nothing held
// after stop or the session's end. Each check has a control that is wrong on purpose and must fail.
#include <windows.h>
#include <d3d11.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <d3dcompiler.h>

#include "engine/dlss_math.h"
#include "engine/dlss_views.h"
#include "engine/fsr_upscale.h"
#include "engine/ngx_dlss.h"
#include "engine/upscale_service.h"
#include "engine/upscaler_owner.h"
#include "mod_api/host_services.h"
#include "mod_api/mod.hpp"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
namespace up = simqvfr::upscale;

// The ABI as appended on 2026-12-16 (x64): these never move; d3d12_multiview (2026-12-20) comes right after them.
static_assert(offsetof(SqvfrHost, upscale_start) == 384 && offsetof(SqvfrHost, upscale_stop) == 416 &&
                  offsetof(SqvfrHost, d3d12_multiview) == 424,
              "the upscaler entries where they were appended, the next entry right after them");
static_assert(sizeof(SqvfrUpscaleStart) == 16 && sizeof(SqvfrUpscaleState) == 32 && sizeof(SqvfrUpscaleJitter) == 48 &&
                  sizeof(SqvfrUpscaleView) == 128,
              "the upscaler structs' sizes");
static_assert(offsetof(SqvfrUpscaleState, renderScale) == 16 && offsetof(SqvfrUpscaleJitter, jitter) == 24 &&
                  offsetof(SqvfrUpscaleView, colour) == 16 && offsetof(SqvfrUpscaleView, depthTerms) == 96 &&
                  offsetof(SqvfrUpscaleView, reset) == 120 && offsetof(SqvfrUpscaleView, fovY) == 124,
              "the upscaler structs' fields");

namespace {

constexpr unsigned kW = 32, kH = 24;                      // the eye's render size
constexpr unsigned kTexW = 64, kTexH = 48;                // the mod's textures
constexpr int kCX = 8, kCY = 4;                           // the render rect in the colour
constexpr int kDX = 12, kDY = 6;                          // in the depth
constexpr int kMX = 2, kMY = 3;                           // in the vectors
constexpr int kOX = 16, kOY = 10;                         // the output rect's corner
constexpr float kResult[4] = {0.25f, 0.5f, 0.75f, 1.0f};  // what the fake writes as the upscaled view

std::wstring logPath;
bool log_has(const char* text) {
    return read_text(logPath).find(text) != std::string::npos;
}
size_t log_count(const char* text) {
    const std::string log = read_text(logPath);
    size_t n = 0;
    for (size_t at = log.find(text); at != std::string::npos; at = log.find(text, at + 1)) ++n;
    return n;
}

struct Rig {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
};

ComPtr<ID3D11Texture2D> texture(Rig& rig, unsigned w, unsigned h, DXGI_FORMAT format, UINT bind,
                                const void* data = nullptr, unsigned pitch = 0, unsigned samples = 1) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w, td.Height = h, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = samples;
    td.Format = format, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = bind;
    const D3D11_SUBRESOURCE_DATA init{data, pitch, 0};
    ComPtr<ID3D11Texture2D> t;
    rig.device->CreateTexture2D(&td, data ? &init : nullptr, &t);
    return t;
}

// A texture's texels as floats (R32F: 1 a texel; RG16F: 2; RGBA16F: 4).
std::vector<float> read_back(Rig& rig, ID3D11Texture2D* src) {
    D3D11_TEXTURE2D_DESC td;
    src->GetDesc(&td);
    const unsigned channels = td.Format == DXGI_FORMAT_R32_FLOAT ? 1 : td.Format == DXGI_FORMAT_R16G16_FLOAT ? 2 : 4;
    const bool half = td.Format != DXGI_FORMAT_R32_FLOAT;
    td.Usage = D3D11_USAGE_STAGING, td.BindFlags = 0, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ, td.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    std::vector<float> out;
    if (FAILED(rig.device->CreateTexture2D(&td, nullptr, &staging))) return out;
    rig.context->CopyResource(staging.Get(), src);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(rig.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return out;
    out.resize(static_cast<size_t>(td.Width) * td.Height * channels);
    for (unsigned row = 0; row < td.Height; ++row) {
        const char* line = static_cast<const char*>(m.pData) + row * m.RowPitch;
        for (unsigned i = 0; i < td.Width * channels; ++i)
            out[row * td.Width * channels + i] =
                half ? DirectX::PackedVector::XMConvertHalfToFloat(
                           reinterpret_cast<const DirectX::PackedVector::HALF*>(line)[i])
                     : reinterpret_cast<const float*>(line)[i];
    }
    rig.context->Unmap(staging.Get(), 0);
    return out;
}

// The mod's side: its colour (RGBA16F), depth (R32_TYPELESS, depth-stencil and shader resource), vectors (RG16F) and
// output (RGBA16F), each texel's value known from its place.
struct Inputs {
    ComPtr<ID3D11Texture2D> colour, depth, vectors, output;
};
float depth_at(unsigned x, unsigned y) {
    return 0.001f * static_cast<float>(x + 100 * y) + 0.01f;
}
float vector_at(unsigned x, unsigned y, int c) {
    return c == 0 ? 0.25f * static_cast<float>(x) : -0.5f * static_cast<float>(y);
}
float colour_at(unsigned x, unsigned y, int c) {
    return c == 3 ? 1.0f : 0.01f * static_cast<float>((x * 3 + y * 7 + c) % 100);
}
Inputs inputs(Rig& rig) {
    using DirectX::PackedVector::XMConvertFloatToHalf;
    std::vector<uint16_t> colour(kTexW * kTexH * 4), vectors(kTexW * kTexH * 2);
    std::vector<float> depth(kTexW * kTexH);
    for (unsigned y = 0; y < kTexH; ++y)
        for (unsigned x = 0; x < kTexW; ++x) {
            for (int c = 0; c < 4; ++c) colour[(y * kTexW + x) * 4 + c] = XMConvertFloatToHalf(colour_at(x, y, c));
            for (int c = 0; c < 2; ++c) vectors[(y * kTexW + x) * 2 + c] = XMConvertFloatToHalf(vector_at(x, y, c));
            depth[y * kTexW + x] = depth_at(x, y);
        }
    Inputs in;
    in.colour = texture(rig, kTexW, kTexH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, colour.data(),
                        kTexW * 8);
    in.depth = texture(rig, kTexW, kTexH, DXGI_FORMAT_R32_TYPELESS,
                       D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depth.data(), kTexW * 4);
    in.vectors =
        texture(rig, kTexW, kTexH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE, vectors.data(), kTexW * 4);
    in.output = texture(rig, kTexW, kTexH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    return in;
}

SqvfrUpscaleView view_of(const Inputs& in, int view, unsigned w = kW, unsigned h = kH, unsigned ow = kW,
                         unsigned oh = kH) {
    SqvfrUpscaleView v = sqvfr::sized<SqvfrUpscaleView>();
    v.view = view;
    v.colour = in.colour.Get();
    v.colourRect[0] = kCX, v.colourRect[1] = kCY, v.colourRect[2] = static_cast<int32_t>(w);
    v.colourRect[3] = static_cast<int32_t>(h);
    v.depth = in.depth.Get();
    v.depthOrigin[0] = kDX, v.depthOrigin[1] = kDY;
    v.motion = in.vectors.Get();
    v.motionOrigin[0] = kMX, v.motionOrigin[1] = kMY;
    v.output = in.output.Get();
    v.outputRect[0] = kOX, v.outputRect[1] = kOY, v.outputRect[2] = static_cast<int32_t>(ow);
    v.outputRect[3] = static_cast<int32_t>(oh);
    v.depthTerms[0] = 0, v.depthTerms[1] = 0.1;  // reversed infinite, near 0.1 m
    v.fovY = 1.2f;
    return v;
}

// What the fake saw at its last evaluation.
struct Seen {
    up::testing::Eval e;
    std::vector<float> depth, vectors, colour;
    int calls = 0;
};
Seen seen;
Rig* fakeRig = nullptr;
bool fakeFails = false;
bool fakeDirties = false;  // the fake's evaluation leaves the context's state changed, as NGX's own work may

bool fake_evaluate(ID3D11DeviceContext* context, const up::testing::Eval& e) {
    seen.e = e;
    ++seen.calls;
    seen.depth = read_back(*fakeRig, e.depth);
    seen.vectors = read_back(*fakeRig, e.vectors);
    seen.colour.clear();
    if (e.kind == SQVFR_UPSCALE_FSR) seen.colour = read_back(*fakeRig, static_cast<ID3D11Texture2D*>(e.colour));
    if (fakeFails) return false;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    ComPtr<ID3D11RenderTargetView> rtv;
    device->CreateRenderTargetView(e.output, nullptr, &rtv);
    context->ClearRenderTargetView(rtv.Get(), kResult);
    if (fakeDirties) {
        ID3D11UnorderedAccessView* noUav = nullptr;
        ID3D11ShaderResourceView* noSrv = nullptr;
        ID3D11Buffer* noCb = nullptr;
        context->VSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(nullptr, nullptr, 0);
        context->CSSetShader(nullptr, nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        context->CSSetShaderResources(3, 1, &noSrv);
        context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        context->CSSetConstantBuffers(0, 1, &noCb);
        context->SetPredication(nullptr, FALSE);
    }
    return true;
}

// The output's texels: the rect (kOX, kOY, w, h) holds kResult, everything else still 0. `inside` false: the whole
// texture still 0 (untouched).
bool output_is(Rig& rig, const Inputs& in, bool inside, unsigned w = kW, unsigned h = kH) {
    const std::vector<float> o = read_back(rig, in.output.Get());
    if (o.size() != kTexW * kTexH * 4) return false;
    for (unsigned y = 0; y < kTexH; ++y)
        for (unsigned x = 0; x < kTexW; ++x) {
            const bool in_rect = inside && x >= unsigned(kOX) && x < kOX + w && y >= unsigned(kOY) && y < kOY + h;
            for (int c = 0; c < 4; ++c)
                if (std::fabs(o[(y * kTexW + x) * 4 + c] - (in_rect ? kResult[c] : 0.0f)) > 1e-3f) return false;
        }
    return true;
}
void clear_output(Rig& rig, const Inputs& in) {
    ComPtr<ID3D11RenderTargetView> rtv;
    rig.device->CreateRenderTargetView(in.output.Get(), nullptr, &rtv);
    const float zero[4] = {};
    rig.context->ClearRenderTargetView(rtv.Get(), zero);
}

// The depth and vectors the fake was handed are the mod's, from its origins, at the render size.
bool inputs_seen(unsigned w = kW, unsigned h = kH) {
    if (seen.depth.size() != w * h || seen.vectors.size() != 2 * w * h) return false;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            if (std::fabs(seen.depth[y * w + x] - depth_at(x + kDX, y + kDY)) > 1e-6f) return false;
            for (int c = 0; c < 2; ++c)
                if (std::fabs(seen.vectors[(y * w + x) * 2 + c] - vector_at(x + kMX, y + kMY, c)) > 1e-2f) return false;
        }
    return true;
}

// The depth the fake was handed, against `expect` (texel x, y of the render) within `tolerance`.
template <class Expect>
bool depth_seen(Expect expect, double tolerance, unsigned w = kW, unsigned h = kH) {
    if (seen.depth.size() != w * h) return false;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
            if (std::fabs(seen.depth[y * w + x] - expect(x, y)) > tolerance) return false;
    return true;
}
double unit_depth(unsigned x, unsigned y) {  // 0..1, for the UNORM depth formats
    return (x + kDX + 64.0 * (y + kDY)) / 4096.0;
}

ComPtr<ID3DBlob> compile(const char* source, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    D3DCompile(source, std::strlen(source), "test", nullptr, nullptr, "main", profile, 0, 0, &code, &errors);
    return code;
}

SqvfrUpscaleJitter jitter_ask(const SqvfrHost& h, int view, unsigned w = kW, unsigned hh = kH, unsigned ow = kW,
                              unsigned oh = kH, bool* on = nullptr) {
    SqvfrUpscaleJitter j = sqvfr::sized<SqvfrUpscaleJitter>();
    j.view = view;
    j.renderWidth = w, j.renderHeight = hh, j.outputWidth = ow, j.outputHeight = oh;
    const bool r = sqvfr::upscale_jitter(&h, j);
    if (on) *on = r;
    return j;
}

SqvfrUpscaleState state_of(const SqvfrHost& h, int view) {
    SqvfrUpscaleState s = sqvfr::sized<SqvfrUpscaleState>();
    s.view = view;
    if (!sqvfr::upscale_state(&h, s)) s.on = -1;
    return s;
}

simqvfr::DlssSettings settings_on() {
    simqvfr::DlssSettings s;
    s.on = true;
    s.focusScale = 50;
    s.focusPreset = 13;
    s.eyePreset = 11;
    return s;
}

// A setting change taken now (settle 0) at a frame boundary.
void apply(const simqvfr::DlssSettings& s) {
    up::settings_changed(s);
    up::frame_ended();
}

ULONG refs(IUnknown* p) {
    p->AddRef();
    return p->Release();
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    logPath = temp_path(L"sim-qvfr-upscale-service-test.log");
    DeleteFileW(logPath.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", logPath.c_str());
    SqvfrHost h = simqvfr::mod_api::host_table();
    h.modId = "test-mod";
    Rig rig;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &rig.device,
                                 nullptr, &rig.context))) {
        check(false, "a WARP device");
        return test_result();
    }
    fakeRig = &rig;
    up::testing::Fake fake;
    fake.evaluate = fake_evaluate;
    up::testing::use_fake(&fake);
    up::testing::settle_ms(0);
    up::session_ended();

    // The choice of upscaler, and why.
    {
        std::string why;
        const bool dlss = up::choose(0, 0x10de, true, true, false, "", why) == SQVFR_UPSCALE_DLSS &&
                          why == "the player's [dlss] upscaler=dlss on an NVIDIA GPU";
        const bool fsrAsked = up::choose(1, 0x10de, true, true, false, "", why) == SQVFR_UPSCALE_FSR;
        const bool amd = up::choose(0, 0x1002, true, true, false, "", why) == SQVFR_UPSCALE_FSR &&
                         why == "AMD FSR where DLSS can't run: the GPU isn't NVIDIA's (vendor 0x1002)";
        const bool ngxFailed = up::choose(0, 0x10de, true, true, true, "old driver", why) == SQVFR_UPSCALE_FSR &&
                               why == "AMD FSR where DLSS can't run: NGX didn't start (old driver)";
        const bool noNgx = up::choose(0, 0x10de, false, true, false, "", why) == SQVFR_UPSCALE_FSR;
        const bool noFsr = up::choose(1, 0x10de, true, false, false, "", why) == SQVFR_UPSCALE_DLSS;
        const bool none = up::choose(0, 0x1002, true, false, false, "", why) == SQVFR_UPSCALE_NONE;
        check(dlss && fsrAsked && amd && ngxFailed && noNgx && noFsr && none,
              "choose: DLSS on NVIDIA, FSR when asked or where DLSS can't run, DLSS where FSR isn't built, none on AMD "
              "without FSR");
        check(up::choose(0, 0x1002, true, true, false, "", why) != SQVFR_UPSCALE_DLSS,
              "choose control: an AMD GPU isn't given DLSS");
    }
    // The depth convention from the terms.
    {
        bool reversed = false, infinite = false;
        double n = 0, f = 0;
        const double rev[2] = {0, 0.1};
        const bool a =
            up::depth_convention(rev, reversed, infinite, n, f) && reversed && infinite && close_to(n, 0.1, 1e-9);
        const double ord[2] = {1000 / (1000 - 0.1), -0.1 * 1000 / (1000 - 0.1)};
        const bool b = up::depth_convention(ord, reversed, infinite, n, f) && !reversed && !infinite &&
                       close_to(n, 0.1, 1e-6) && close_to(f, 1000, 1e-3);
        const double bad[2] = {0.5, 0};
        check(a && b && !up::depth_convention(bad, reversed, infinite, n, f),
              "depth convention: reversed infinite and ordinary finite from the terms; b 0 makes no projection");
        check(!(up::depth_convention(ord, reversed, infinite, n, f) && reversed),
              "depth convention control: ordinary terms aren't read as reversed");
    }

    Inputs in = inputs(rig);
    const ULONG colourRefs = refs(in.colour.Get()), depthRefs = refs(in.depth.Get()),
                vectorsRefs = refs(in.vectors.Get()), outputRefs = refs(in.output.Get());

    // Before a start: nothing.
    {
        const SqvfrUpscaleView v = view_of(in, 0);
        check(!sqvfr::upscale_evaluate(&h, rig.context.Get(), v) && state_of(h, 0).on == -1 &&
                  log_has("upscale: test-mod: view 0: refused: no upscale_start this session") &&
                  output_is(rig, in, false),
              "before upscale_start: evaluate refused (said), state not answered, the output untouched");
    }
    // Start refusals.
    {
        SqvfrUpscaleStart bad = sqvfr::sized<SqvfrUpscaleStart>();
        bad.api = 1;
        bad.views = 0xF;
        SqvfrUpscaleStart none = sqvfr::sized<SqvfrUpscaleStart>();
        check(!sqvfr::upscale_start(&h, rig.device.Get(), bad) && !sqvfr::upscale_start(&h, rig.device.Get(), none) &&
                  log_has("upscale: test-mod: not started: api 1 isn't offered (0, D3D11, only in this version)") &&
                  log_has("upscale: test-mod: not started: no view declared"),
              "upscale_start refuses api 1 and no views, said");
    }
    // Started with [dlss] off: 1, off now; nothing evaluated.
    SqvfrUpscaleStart start = sqvfr::sized<SqvfrUpscaleStart>();
    start.views = 0x7;  // the eyes and the left focus view
    {
        simqvfr::DlssSettings off = settings_on();
        off.on = false;
        apply(off);
        const bool started = sqvfr::upscale_start(&h, rig.device.Get(), start);
        const SqvfrUpscaleView v = view_of(in, 0);
        const bool evaluated = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
        bool jittered = true;
        jitter_ask(h, 0, kW, kH, kW, kH, &jittered);
        check(started && state_of(h, 0).on == 0 && !evaluated && !jittered && fake.evaluated == 0 &&
                  log_has("; off now (the player's [dlss] on=0): the upscaler starts when it is turned on") &&
                  output_is(rig, in, false),
              "started with [dlss] off: 1, state off, nothing evaluated, no jitter");
        SqvfrUpscaleStart again = start;
        const int held = up::testing::held();
        check(!sqvfr::upscale_start(&h, rig.device.Get(), again) && held > 0 && up::testing::held() == held &&
                  log_has("upscale: test-mod: not started: it already started the service this session"),
              "a second start in the session refused, said; the running session keeps what it holds");
    }
    // Turned on live: state on with DLSS (an NVIDIA GPU, as the fake says), the focus view's render scale and phases.
    apply(settings_on());
    {
        const SqvfrUpscaleState eye = state_of(h, 0), focus = state_of(h, 2), undeclared = state_of(h, 3);
        check(eye.on == 1 && eye.upscaler == SQVFR_UPSCALE_DLSS && eye.renderScale == 1.0 && focus.on == 1 &&
                  close_to(focus.renderScale, 0.5, 1e-12) && focus.jitterPhases == 32 && undeclared.on == 0 &&
                  eye.mipBias == 0 && log_has("upscale: test-mod: settings taken at the frame boundary: [dlss] on=1"),
              "on live: DLSS, eyes at scale 1, the focus view at 0.5 with 32 jitter phases, a view not declared off");
        check(!(focus.renderScale == 1.0), "state control: the focus view's scale isn't the eyes'");
    }
    // The eye through DLAA: the inputs handed over, the result in the output rect alone.
    {
        const SqvfrUpscaleView v = view_of(in, 0);
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
        check(done && seen.e.kind == SQVFR_UPSCALE_DLSS && seen.e.width == kW && seen.e.outWidth == kW &&
                  seen.e.reset && seen.e.preset == 11 && seen.e.hdr && seen.e.reversed &&
                  seen.e.colourX == unsigned(kCX) && seen.e.colourY == unsigned(kCY) &&
                  seen.e.colour == in.colour.Get() && inputs_seen() && output_is(rig, in, true) &&
                  log_has("upscale: test-mod: NVIDIA DLSS runs the views (the player's [dlss] upscaler=dlss on an "
                          "NVIDIA GPU)") &&
                  log_has("upscale: test-mod: view 0: feature made in"),
              "DLAA: the mod's colour at its rect, depth and vectors copied from their origins, the result in the "
              "output rect and nowhere else, the first frame a reset");
        check(!output_is(rig, in, false), "output control: the result is there (not an untouched output)");
    }
    // The jitter: the next frame's, in render pixels, the clip shift it means, the phase moving once a frame; 0 when the
    // view won't be evaluated.
    {
        up::frame_ended();
        bool on = false, otherSize = true, notEvaluated = true;
        const SqvfrUpscaleJitter j = jitter_ask(h, 0, kW, kH, kW, kH, &on);
        const SqvfrUpscaleJitter resized = jitter_ask(h, 0, kW - 2, kH, kW - 2, kH, &otherSize);
        const SqvfrUpscaleJitter right = jitter_ask(h, 1, kW, kH, kW, kH, &notEvaluated);
        double ex = 0, ey = 0;
        simqvfr::dlss::jitter_pixels(j.phase, ex, ey, j.phases);
        check(on && j.phases == 32 && close_to(j.jitter[0], ex, 1e-6) && close_to(j.jitter[1], ey, 1e-6) &&
                  close_to(j.clipShift[0], 2 * j.jitter[0] / kW, 1e-6) &&
                  close_to(j.clipShift[1], -2 * j.jitter[1] / kH, 1e-6) && (j.jitter[0] != 0 || j.jitter[1] != 0),
              "jitter: the sequence's value in render pixels, the clip shift (2 jx / w, -2 jy / h)");
        check(!otherSize && resized.jitter[0] == 0 && resized.jitter[1] == 0 && !notEvaluated && right.jitter[0] == 0 &&
                  right.jitter[1] == 0,
              "jitter 0 for a view that won't be evaluated (a new size; a view not evaluated the frame before)");
        const SqvfrUpscaleView v = view_of(in, 0);
        SqvfrUpscaleView drawn = v;
        drawn.jitter[0] = j.jitter[0], drawn.jitter[1] = j.jitter[1];
        clear_output(rig, in);
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), drawn);
        check(done && !seen.e.reset && seen.e.jitterX == j.jitter[0] && seen.e.jitterY == j.jitter[1] &&
                  close_to(seen.e.nearM, 0.1, 1e-6) && seen.e.fovY == 1.2f,
              "the second consecutive frame keeps its history and hands the jitter as drawn");
        up::frame_ended();
        bool next = false;
        const SqvfrUpscaleJitter k = jitter_ask(h, 0, kW, kH, kW, kH, &next);
        check(next && k.phase == (j.phase + 1) % j.phases, "the phase moves on once a frame");
        up::frame_ended();  // a frame without an evaluation
        bool afterGap = true;
        jitter_ask(h, 0, kW, kH, kW, kH, &afterGap);
        const bool gapDone = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
        check(!afterGap && gapDone && seen.e.reset,
              "after a frame without an evaluation: no jitter, the history reset");
        up::frame_ended();
        SqvfrUpscaleView reset = v;
        reset.reset = 1;
        check(sqvfr::upscale_evaluate(&h, rig.context.Get(), reset) && seen.e.reset, "reset 1 resets the history");
        up::frame_ended();
        check(sqvfr::upscale_evaluate(&h, rig.context.Get(), v) && !seen.e.reset,
              "reset control: the next consecutive frame with reset 0 keeps its history");
    }
    // The calling pattern (the header's): upscale_jitter answers 0 on a view's first frame; the mod draws without
    // jitter and still calls upscale_evaluate; the next frame's answer is 1. The wrong pattern, skipping the evaluation
    // while the answer is 0 (what the text warns against), never gets an evaluation or a jitter.
    {
        int skipped = 0;
        const int evaluatedBefore = fake.evaluated;
        for (int f = 0; f < 4; ++f) {  // the wrong pattern, on the right eye (never evaluated yet)
            up::frame_ended();
            bool on = true;
            jitter_ask(h, 1, kW, kH, kW, kH, &on);
            if (!on) ++skipped;  // ... and doesn't call upscale_evaluate
        }
        check(skipped == 4 && fake.evaluated == evaluatedBefore,
              "the wrong pattern: a mod that evaluates only when the jitter answers 1 never gets either");
        up::frame_ended();
        bool first = true;
        const SqvfrUpscaleJitter j0 = jitter_ask(h, 1, kW, kH, kW, kH, &first);
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 1));
        const bool firstReset = seen.e.reset;
        up::frame_ended();
        bool second = false;
        const SqvfrUpscaleJitter j1 = jitter_ask(h, 1, kW, kH, kW, kH, &second);
        check(!first && j0.jitter[0] == 0 && j0.jitter[1] == 0 && done && firstReset && second &&
                  (j1.jitter[0] != 0 || j1.jitter[1] != 0),
              "the right pattern: jitter 0 on the first frame, evaluated anyway (a reset), the jitter on the next");
    }
    // The focus view by super resolution, its mip bias once evaluated.
    {
        simqvfr::DlssSettings s = settings_on();
        s.textureSharpening = 1;
        apply(s);
        const unsigned rw = sqvfr::upscale_render_size(kW, 0.5), rh = sqvfr::upscale_render_size(kH, 0.5);
        const SqvfrUpscaleView v = view_of(in, 2, rw, rh, kW, kH);
        clear_output(rig, in);
        const float before = state_of(h, 2).mipBias;
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
        up::frame_ended();
        const SqvfrUpscaleState after = state_of(h, 2), eye = state_of(h, 0);
        check(rw == 16 && done && seen.e.width == 16 && seen.e.outWidth == kW && seen.e.preset == 13 &&
                  inputs_seen(16, 12) && output_is(rig, in, true) && before == 0 &&
                  close_to(after.mipBias, -2.0, 1e-6) && eye.mipBias == 0 &&
                  log_has("upscale: test-mod: view 2: feature made in") && log_has("to 32x24 (performance (50%))"),
              "the focus view at 50%: super resolution into its whole output rect, preset M, mip bias -2 once "
              "evaluated, the eyes none at texture sharpening 1");
        s.textureSharpening = 2;
        apply(s);
        sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        up::frame_ended();
        check(state_of(h, 0).mipBias == -1.0f && log_has("(texture sharpening alone: no feature made again)"),
              "texture sharpening 2: the eyes' mip bias -1, taken at the next boundary without remaking");
    }
    // A live change waits until it holds; then the features are made again.
    {
        up::testing::settle_ms(150);
        const int created = fake.created, released = fake.released;
        simqvfr::DlssSettings s = settings_on();
        s.textureSharpening = 2;
        s.eyePreset = 6;
        up::settings_changed(s);
        up::frame_ended();
        const bool notYet = state_of(h, 0).on == 1 && seen.e.preset == 11;
        sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        const bool stillK = seen.e.preset == 11;
        Sleep(200);
        up::frame_ended();
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        const bool remadeReset = seen.e.reset;
        check(notYet && stillK && done && seen.e.preset == 6 && fake.created == created + 1 &&
                  fake.released == released + 1 && log_has("view 0: feature remade in") && log_has("(preset changed)"),
              "a preset change taken once it held: the eye's feature remade with F, the old one released");
        check(remadeReset, "the remade feature's first evaluation resets its history (the frame before was evaluated)");
    }
    // A new size: left as drawn until it holds, then remade.
    {
        clear_output(rig, in);
        const SqvfrUpscaleView v = view_of(in, 0, 24, 18, 24, 18);
        up::frame_ended();
        const bool first = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
        const bool untouched = output_is(rig, in, false);
        Sleep(200);
        up::frame_ended();
        const bool later = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
        check(
            !first && untouched && later && seen.e.width == 24 && output_is(rig, in, true, 24, 18) &&
                log_has("upscale: test-mod: view 0: a new size 24x18 to 24x18: left as drawn until it holds 150 ms") &&
                log_has("(size changed)"),
            "a new size left as drawn while it settles, then remade");
        // After a refusal, no feature: a size that changes every frame makes none each frame; one that holds, one.
        static int createCalls = 0;
        createCalls = 0;
        fake.create = [](const up::testing::Eval& e) {
            ++createCalls;
            return e.view != 1;
        };
        // (ordinary depth terms: another feature than the right eye's one, so it is made, and refused, at once)
        const auto ordinary = [&](unsigned w) {
            SqvfrUpscaleView v = view_of(in, 1, w, 20, w, 20);
            v.depthTerms[0] = 1000 / (1000 - 0.1), v.depthTerms[1] = -0.1 * 1000 / (1000 - 0.1);
            return v;
        };
        up::frame_ended();
        const bool refusedFirst = !sqvfr::upscale_evaluate(&h, rig.context.Get(), ordinary(30));
        const int afterRefusal = createCalls;
        for (unsigned f = 0; f < 8; ++f) {
            up::frame_ended();
            sqvfr::upscale_evaluate(&h, rig.context.Get(), ordinary(29 - f));
        }
        const int whileChanging = createCalls;
        Sleep(200);
        up::frame_ended();
        sqvfr::upscale_evaluate(&h, rig.context.Get(), ordinary(22));
        // (each attempt is two creates under DLSS: the preset asked, then NGX's default for the mode)
        check(refusedFirst && afterRefusal == 2 && whileChanging == afterRefusal && createCalls == 2 * afterRefusal,
              "after a refusal a size changing every frame makes no feature each frame; one that held 150 ms, one");
        fake.create = nullptr;
        up::testing::settle_ms(0);
    }
    // Colour formats: under DLSS a format without typed unordered access on this device is refused up front, named; the
    // others run. Under FSR (faked: AMD's own D3D12 textures can't be shown here) each runs.
    {
        const DXGI_FORMAT formats[3] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT,
                                        DXGI_FORMAT_R10G10B10A2_UNORM};
        const char* names[3] = {"B8G8R8A8_UNORM", "R11G11B10_FLOAT", "R10G10B10A2_UNORM"};
        bool all = true;
        for (int u = 0; u < 2; ++u) {
            simqvfr::DlssSettings s = settings_on();
            s.upscaler = u;
            apply(s);
            for (int i = 0; i < 3; ++i) {
                const ComPtr<ID3D11Texture2D> colour =
                    texture(rig, kTexW, kTexH, formats[i], D3D11_BIND_SHADER_RESOURCE);
                const ComPtr<ID3D11Texture2D> output =
                    texture(rig, kTexW, kTexH, formats[i], D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
                SqvfrUpscaleView v = view_of(in, 0);
                v.colour = colour.Get(), v.output = output.Get();
                up::frame_ended();
                const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
                UINT support = 0;
                rig.device->CheckFormatSupport(formats[i], &support);
                const bool uav = (support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0;
                char line[160];
                std::snprintf(line, sizeof(line), "the colour's format %d can't be NVIDIA DLSS's output on this device",
                              static_cast<int>(formats[i]));
                const bool expected = u == 1 ? done : (uav ? done : (!done && log_has(line)));
                std::printf("     %s under %s: %s (typed UAV on this device: %s)\n", names[i], u ? "FSR" : "DLSS",
                            done ? "evaluated" : "refused", uav ? "yes" : "no");
                all = all && expected;
            }
        }
        check(all,
              "BGRA8, R11G11B10_FLOAT, R10G10B10A2: under DLSS evaluated where the device has typed UAV for the "
              "format, else refused up front naming it; under FSR evaluated");
        apply(settings_on());
        // Control: a colour format no device writes through a typed UAV (R9G9B9E5_SHAREDEXP) is refused up front under
        // DLSS, named, and no feature is made for it.
        const ComPtr<ID3D11Texture2D> shared =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, D3D11_BIND_SHADER_RESOURCE);
        SqvfrUpscaleView v = view_of(in, 0);
        v.colour = shared.Get(), v.output = shared.Get();
        const int created = fake.created;
        up::frame_ended();
        check(shared && !sqvfr::upscale_evaluate(&h, rig.context.Get(), v) && fake.created == created &&
                  log_has("refused: the colour's format 67 can't be NVIDIA DLSS's output on this device (no typed "
                          "unordered access for it)"),
              "format control: R9G9B9E5 refused up front under DLSS, named, no feature made");
    }
    // Depth formats: R24G8, R16 and R32G8X24 typeless read as the view's depth (R32_TYPELESS above).
    {
        std::vector<uint32_t> d24(kTexW * kTexH);
        std::vector<uint16_t> d16(kTexW * kTexH);
        std::vector<uint32_t> d32s8(kTexW * kTexH * 2);
        for (unsigned y = 0; y < kTexH; ++y)
            for (unsigned x = 0; x < kTexW; ++x) {
                const double v = (x + 64.0 * y) / 4096.0;
                d24[y * kTexW + x] = static_cast<uint32_t>(v * 16777215.0 + 0.5) | (0xABu << 24);
                d16[y * kTexW + x] = static_cast<uint16_t>(v * 65535.0 + 0.5);
                const float f = static_cast<float>(v);
                std::memcpy(&d32s8[(y * kTexW + x) * 2], &f, 4);
                d32s8[(y * kTexW + x) * 2 + 1] = 0x55;
            }
        const UINT bind = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        const ComPtr<ID3D11Texture2D> t24 =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R24G8_TYPELESS, bind, d24.data(), kTexW * 4);
        const ComPtr<ID3D11Texture2D> t16 =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R16_TYPELESS, bind, d16.data(), kTexW * 2);
        const ComPtr<ID3D11Texture2D> t32 =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R32G8X24_TYPELESS, bind, d32s8.data(), kTexW * 8);
        const auto through = [&](ID3D11Texture2D* depth, double tolerance) {
            SqvfrUpscaleView v = view_of(in, 0);
            v.depth = depth;
            up::frame_ended();
            return sqvfr::upscale_evaluate(&h, rig.context.Get(), v) && depth_seen(unit_depth, tolerance);
        };
        const bool r24 = through(t24.Get(), 1e-5), r16 = through(t16.Get(), 3e-5), r32 = through(t32.Get(), 1e-6);
        check(r24 && r16 && r32, "R24G8, R16 and R32G8X24 depth: each read as the view's depth from its origin");
        check(!depth_seen([](unsigned, unsigned) { return 0.5; }, 1e-3), "depth control: not a constant");
    }
    // The format contract: each refused with its line, the output untouched; the good call then done.
    {
        clear_output(rig, in);
        up::frame_ended();
        const auto refused = [&](SqvfrUpscaleView v, const char* line) {
            return !sqvfr::upscale_evaluate(&h, rig.context.Get(), v) && log_has(line);
        };
        const ComPtr<ID3D11Texture2D> msaa =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, nullptr, 0, 4);
        const ComPtr<ID3D11Texture2D> rg32 =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_SHADER_RESOURCE);
        const ComPtr<ID3D11Texture2D> depthOnly =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL);
        const ComPtr<ID3D11Texture2D> rgba8 =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        const ComPtr<ID3D11Texture2D> srgb =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D11_BIND_SHADER_RESOURCE);
        Rig other;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &other.device,
                          nullptr, &other.context);
        const ComPtr<ID3D11Texture2D> foreign =
            texture(other, kTexW, kTexH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE);
        SqvfrUpscaleView a = view_of(in, 0), b = a, c = a, d = a, e = a, f = a, g = a, k = a, m = a, n = a;
        a.colour = msaa.Get();
        b.motion = rg32.Get();
        c.depth = depthOnly.Get();
        d.outputRect[2] = kW - 4;
        e.colourRect[0] = kTexW - 8;
        f.output = rgba8.Get();
        g.colour = foreign.Get();
        k.colour = srgb.Get();
        m.view = 3;
        n.depthTerms[1] = 0;
        const bool all =
            refused(a,
                    "upscale: test-mod: view 0: refused: the colour can't be taken: 64x48, format 10, 4 sample(s)") &&
            refused(b, "refused: the motion vectors can't be taken: 64x48, format 16") &&
            refused(c, "refused: the depth can't be read: 64x48, format 39, 1 sample(s), bind flags 0x40") &&
            refused(d, "refused: the output 28x24 is smaller than the render 32x24") &&
            refused(e, "refused: the colour rect 56,4 32x24 isn't inside the 64x48 colour") &&
            refused(f, "refused: the output can't be written: 64x48, format 28") &&
            refused(g, "refused: the colour belongs to another device than the context's") &&
            refused(
                k,
                "format 29, 1 sample(s), bind flags 0x8 (wanted: one sample, a typed colour format other than sRGB") &&
            refused(m, "upscale: test-mod: view 3: refused: the view wasn't declared at upscale_start") &&
            refused(n, "refused: the depth terms make no projection");
        check(all && output_is(rig, in, false),
              "refused with their lines: multisampled colour, RG32F vectors, an unreadable depth, an output smaller "
              "than the render, a rect outside, another format family, another device, sRGB, a view not declared, "
              "depth terms of no projection; the output untouched");
        check(sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0)) && output_is(rig, in, true),
              "contract control: the same call with the inputs as the contract says is done");
        // A struct from an older mod, cut before fovY: taken (fovY 0, 90 degrees for FSR); one cut before `reset`
        // refused; one from a newer mod (longer) read as far as this core knows.
        SqvfrUpscaleView older = view_of(in, 0);
        older.size = static_cast<uint32_t>(offsetof(SqvfrUpscaleView, fovY));
        older.fovY = 99;
        struct Newer {
            SqvfrUpscaleView v;
            float future[4];
        } newer{view_of(in, 0), {1, 2, 3, 4}};
        newer.v.size = sizeof(Newer);
        SqvfrUpscaleView tooShort = view_of(in, 0);
        tooShort.size = static_cast<uint32_t>(offsetof(SqvfrUpscaleView, reset));
        up::frame_ended();
        const bool olderDone =
            h.upscale_evaluate(&h, rig.context.Get(), &older) == 1 && seen.e.fovY > 1.57f && seen.e.fovY < 1.571f;
        up::frame_ended();
        const bool newerDone = h.upscale_evaluate(&h, rig.context.Get(), &newer.v) == 1 && seen.e.fovY == 1.2f;
        check(olderDone && newerDone && h.upscale_evaluate(&h, rig.context.Get(), &tooShort) == 0 &&
                  log_has("refused: the view struct is too short"),
              "the view struct read as far as its size: an older one without fovY takes 90 degrees, a longer one is "
              "read as far as the core knows, one without `reset` refused");
    }
    // The caller's state put back, with the fake's evaluation changing it as NGX's own work may; the mod's depth bound
    // as the depth-stencil view while it is handed over; the mod's observers see none of the core's calls.
    {
        const ComPtr<ID3D11Texture2D> rt =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
        ComPtr<ID3D11RenderTargetView> rtv;
        rig.device->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
        D3D11_DEPTH_STENCIL_VIEW_DESC dsd{};
        dsd.Format = DXGI_FORMAT_D32_FLOAT, dsd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11DepthStencilView> dsv;
        rig.device->CreateDepthStencilView(in.depth.Get(), &dsd, &dsv);
        ComPtr<ID3D11ShaderResourceView> srv;
        rig.device->CreateShaderResourceView(in.vectors.Get(), nullptr, &srv);
        D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ComPtr<ID3D11Buffer> cb;
        rig.device->CreateBuffer(&bd, nullptr, &cb);
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_WIREFRAME, rd.CullMode = D3D11_CULL_FRONT;
        ComPtr<ID3D11RasterizerState> rs;
        rig.device->CreateRasterizerState(&rd, &rs);
        const ComPtr<ID3DBlob> vsCode =
            compile("float4 main(float3 p : POSITION) : SV_Position { return float4(p, 1); }", "vs_4_0");
        const ComPtr<ID3DBlob> psCode = compile("float4 main() : SV_Target { return 1; }", "ps_4_0");
        const ComPtr<ID3DBlob> csCode = compile("[numthreads(1, 1, 1)] void main() {}", "cs_5_0");
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
        ComPtr<ID3D11ComputeShader> cs;
        ComPtr<ID3D11InputLayout> layout;
        const D3D11_INPUT_ELEMENT_DESC element{
            "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
        if (vsCode && psCode && csCode) {
            rig.device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
            rig.device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps);
            rig.device->CreateComputeShader(csCode->GetBufferPointer(), csCode->GetBufferSize(), nullptr, &cs);
            rig.device->CreateInputLayout(&element, 1, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout);
        }
        D3D11_BLEND_DESC bld{};
        bld.RenderTarget[0].BlendEnable = TRUE;
        bld.RenderTarget[0].SrcBlend = bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bld.RenderTarget[0].DestBlend = bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bld.RenderTarget[0].BlendOp = bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ComPtr<ID3D11BlendState> blend;
        rig.device->CreateBlendState(&bld, &blend);
        D3D11_DEPTH_STENCIL_DESC dsdesc{};
        dsdesc.DepthEnable = TRUE, dsdesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsdesc.DepthFunc = D3D11_COMPARISON_GREATER;
        ComPtr<ID3D11DepthStencilState> dss;
        rig.device->CreateDepthStencilState(&dsdesc, &dss);
        const ComPtr<ID3D11Texture2D> uavTex =
            texture(rig, 4, 4, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11UnorderedAccessView> uav;
        rig.device->CreateUnorderedAccessView(uavTex.Get(), nullptr, &uav);
        D3D11_QUERY_DESC qd{D3D11_QUERY_OCCLUSION_PREDICATE, 0};
        ComPtr<ID3D11Predicate> predicate;
        rig.device->CreatePredicate(&qd, &predicate);
        const bool made = vs && ps && cs && layout && blend && dss && uav && predicate && dsv;
        const float blendFactor[4] = {0.1f, 0.2f, 0.3f, 0.4f};
        rig.context->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
        rig.context->OMSetBlendState(blend.Get(), blendFactor, 0x0f);
        rig.context->OMSetDepthStencilState(dss.Get(), 3);
        rig.context->PSSetShaderResources(0, 1, srv.GetAddressOf());
        rig.context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        rig.context->VSSetShader(vs.Get(), nullptr, 0);
        rig.context->PSSetShader(ps.Get(), nullptr, 0);
        rig.context->CSSetShader(cs.Get(), nullptr, 0);
        rig.context->CSSetShaderResources(3, 1, srv.GetAddressOf());
        rig.context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
        rig.context->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
        rig.context->IASetInputLayout(layout.Get());
        rig.context->SetPredication(predicate.Get(), TRUE);
        rig.context->RSSetState(rs.Get());
        const D3D11_VIEWPORT vp{1, 2, 5, 6, 0, 1};
        rig.context->RSSetViewports(1, &vp);
        rig.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
        const auto same = [&] {
            ComPtr<ID3D11RenderTargetView> r;
            ComPtr<ID3D11DepthStencilView> ds;
            ComPtr<ID3D11ShaderResourceView> sr, csr;
            ComPtr<ID3D11Buffer> b, cb2;
            ComPtr<ID3D11RasterizerState> st;
            ComPtr<ID3D11VertexShader> v2;
            ComPtr<ID3D11PixelShader> p2;
            ComPtr<ID3D11ComputeShader> c2;
            ComPtr<ID3D11InputLayout> l2;
            ComPtr<ID3D11BlendState> bl;
            ComPtr<ID3D11DepthStencilState> dst;
            ComPtr<ID3D11UnorderedAccessView> ua;
            ComPtr<ID3D11Predicate> pr;
            FLOAT factor[4] = {};
            UINT mask = 0, ref = 0, nv = 1;
            BOOL predValue = FALSE;
            D3D11_VIEWPORT v{};
            D3D11_PRIMITIVE_TOPOLOGY t;
            rig.context->OMGetRenderTargets(1, &r, &ds);
            rig.context->PSGetShaderResources(0, 1, &sr);
            rig.context->PSGetConstantBuffers(0, 1, &b);
            rig.context->RSGetState(&st);
            rig.context->RSGetViewports(&nv, &v);
            rig.context->IAGetPrimitiveTopology(&t);
            rig.context->VSGetShader(&v2, nullptr, nullptr);
            rig.context->PSGetShader(&p2, nullptr, nullptr);
            rig.context->CSGetShader(&c2, nullptr, nullptr);
            rig.context->IAGetInputLayout(&l2);
            rig.context->OMGetBlendState(&bl, factor, &mask);
            rig.context->OMGetDepthStencilState(&dst, &ref);
            rig.context->CSGetShaderResources(3, 1, &csr);
            rig.context->CSGetUnorderedAccessViews(0, 1, &ua);
            rig.context->CSGetConstantBuffers(0, 1, &cb2);
            rig.context->GetPredication(&pr, &predValue);
            return r.Get() == rtv.Get() && ds.Get() == dsv.Get() && sr.Get() == srv.Get() && b.Get() == cb.Get() &&
                   st.Get() == rs.Get() && nv == 1 && v.TopLeftX == 1 && v.Width == 5 &&
                   t == D3D11_PRIMITIVE_TOPOLOGY_LINELIST && v2.Get() == vs.Get() && p2.Get() == ps.Get() &&
                   c2.Get() == cs.Get() && l2.Get() == layout.Get() && bl.Get() == blend.Get() && factor[2] == 0.3f &&
                   mask == 0x0f && dst.Get() == dss.Get() && ref == 3 && csr.Get() == srv.Get() &&
                   ua.Get() == uav.Get() && cb2.Get() == cb.Get() && pr.Get() == predicate.Get() && predValue == TRUE;
        };
        const bool setUp = made && same();
        static int draws = 0, copies = 0;
        static void* observed = nullptr;
        observed = rig.context.Get();
        SqvfrD3D11Observers o = sqvfr::sized<SqvfrD3D11Observers>();
        o.draw = [](void* c, int32_t, uint32_t, uint32_t) {
            if (c == observed) ++draws;
        };
        o.copy = [](void* c, const SqvfrCopyCall*) -> int32_t {
            if (c == observed) ++copies;
            return 0;
        };
        const uint32_t wanted =
            (1u << SQVFR_D3D11_DRAW) | (1u << SQVFR_D3D11_COPY_SUBRESOURCE_REGION) | (1u << SQVFR_D3D11_COPY_RESOURCE);
        const bool hooked = h.d3d11_hooks_install(rig.context.Get(), wanted, &o) == 1;
        up::frame_ended();
        fakeDirties = true;
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        fakeDirties = false;
        const bool depthRead = inputs_seen();
        const bool unseen = draws == 0 && copies == 0;
        check(setUp && done && same(),
              "the caller's state put back after an evaluation whose upscaler changed it: targets and depth view, "
              "shaders, input layout, topology, blend and depth-stencil state, rasterizer, viewport, PS and CS "
              "resources, constant buffers and the CS UAV, the predicate");
        check(done && depthRead, "the mod's depth read while it was bound as the depth-stencil view, then bound again");
        rig.context->SetPredication(nullptr, FALSE);
        rig.context->Draw(3, 0);
        const bool seenDraw = draws == 1;
        h.d3d11_hooks_uninstall();
        check(hooked && unseen, "the mod's observers see none of the core's draws and copies");
        check(seenDraw, "observer control: the mod's own draw is seen");
        rig.context->RSSetState(nullptr);
        check(!same(), "state control: a change of the caller's own is seen as one");
        rig.context->ClearState();
    }
    // A failed evaluation: 0, the output untouched, said; no jitter the next frame.
    {
        clear_output(rig, in);
        up::frame_ended();
        fakeFails = true;
        const bool failed = !sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        fakeFails = false;
        up::frame_ended();
        bool jittered = true;
        jitter_ask(h, 0, kW, kH, kW, kH, &jittered);
        check(failed && output_is(rig, in, false) && !jittered &&
                  log_has("upscale: test-mod: view 0: the evaluation failed (NGX 0x00000000; 1 failed so far)"),
              "a failed evaluation: 0, the output untouched, said, no jitter the next frame");
    }
    // Super resolution refused for the focus view: its scale back to 1 for the session's settings, said.
    {
        fake.create = [](const up::testing::Eval& e) { return !(e.view == 2 && e.width < e.outWidth); };
        simqvfr::DlssSettings s = settings_on();
        s.focusScale = 67;
        apply(s);
        const SqvfrUpscaleView v =
            view_of(in, 2, sqvfr::upscale_render_size(kW, 0.67), sqvfr::upscale_render_size(kH, 0.67), kW, kH);
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
        const SqvfrUpscaleState after = state_of(h, 2);
        check(!done && after.renderScale == 1.0 && after.jitterPhases == 16 &&
                  log_has("upscale: test-mod: view 2: its feature at 21x16 to 32x24") &&
                  log_has("upscale: test-mod: super resolution on the focus views off until the settings change"),
              "a focus feature refused for super resolution: said, the focus view's render scale back to 1");
        fake.create = nullptr;
        // The fallback to its size, the core's own answer, isn't a live resize: done at once, in the same frame, with
        // the game's settle time (500 ms). Control: a live resize of it after that waits.
        up::testing::settle_ms(500);
        const bool dlaa = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 2));
        up::frame_ended();
        const bool resized = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 2, 30, 22, 30, 22));
        up::testing::settle_ms(0);
        check(dlaa, "the focus view then at its size (DLAA) is done at once, the 500 ms settle notwithstanding");
        check(!resized, "settle control: a live resize of it waits");
    }
    // AMD FSR, live: the colour copied into its own texture, the camera numbers, the DLSS features released.
    {
        const int released = fake.released;
        up::frame_ended();
        const bool dlssDone = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));  // the frame before
        simqvfr::DlssSettings s = settings_on();
        s.upscaler = 1;
        apply(s);
        const SqvfrUpscaleState st = state_of(h, 0);
        clear_output(rig, in);
        SqvfrUpscaleView v = view_of(in, 0);
        v.fovY = 0;
        v.depthTerms[0] = 1000 / (1000 - 0.1), v.depthTerms[1] = -0.1 * 1000 / (1000 - 0.1);
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), v);
        bool colourOk = seen.colour.size() == kW * kH * 4;
        for (unsigned y = 0; colourOk && y < kH; ++y)
            for (unsigned x = 0; colourOk && x < kW; ++x)
                for (int c = 0; c < 4; ++c)
                    colourOk = colourOk &&
                               std::fabs(seen.colour[(y * kW + x) * 4 + c] - colour_at(x + kCX, y + kCY, c)) < 2e-3f;
        check(st.upscaler == SQVFR_UPSCALE_FSR && done && seen.e.kind == SQVFR_UPSCALE_FSR && colourOk &&
                  seen.e.colourX == 0 && !seen.e.reversed && !seen.e.infinite && close_to(seen.e.farM, 1000, 0.1) &&
                  close_to(seen.e.nearM, 0.1, 1e-4) && seen.e.fovY > 1.57f && inputs_seen() &&
                  output_is(rig, in, true) && fake.released > released &&
                  log_has("upscale: test-mod: AMD FSR runs the views (the player's [dlss] upscaler=fsr)") &&
                  log_has("upscale: test-mod: view 0: no fovY handed over: AMD FSR is told 90 degrees"),
              "AMD FSR live: the colour copied from its rect, near and far from ordinary terms, 90 degrees without "
              "fovY, the result in the output rect, DLSS's features released");
        check(seen.e.colour != in.colour.Get() && seen.e.colour != nullptr,
              "FSR control: FSR reads the core's copy of the colour, not the mod's texture (DLSS's way)");
        check(dlssDone && seen.e.reset, "after the switch from DLSS the FSR feature's first evaluation resets");
        // Settings the service ignores (one game's: light glow, the cars' motion; the DLL's folder at the start only)
        // are no change: no settle, no line. Control: texture sharpening is one.
        const size_t taken = log_count("settings taken at the frame boundary");
        simqvfr::DlssSettings ignored = s;
        ignored.lightGlow = 100, ignored.carVectors = !ignored.carVectors, ignored.carMotion = 1;
        ignored.folder = L"C:\\elsewhere";
        up::settings_changed(ignored);
        up::frame_ended();
        const size_t afterIgnored = log_count("settings taken at the frame boundary");
        ignored.textureSharpening = 2;
        apply(ignored);
        check(afterIgnored == taken && log_count("settings taken at the frame boundary") == taken + 1,
              "light glow, cars' motion and the folder changed: no change for the service; texture sharpening: one");
    }
    // Off live: features released, nothing evaluated, no jitter.
    {
        simqvfr::DlssSettings s = settings_on();
        s.on = false;
        apply(s);
        const int evaluated = fake.evaluated;
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        bool jittered = true;
        jitter_ask(h, 0, kW, kH, kW, kH, &jittered);
        check(!done && fake.evaluated == evaluated && !jittered && state_of(h, 0).on == 0 &&
                  fake.released == fake.created &&
                  log_has("upscale: test-mod: off (the player's [dlss] on=0): features released"),
              "off live: features released, nothing evaluated, no jitter, state off");
    }
    // Stop: the counters, nothing held, the mod's textures as they were.
    {
        apply(settings_on());
        sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        const int heldBefore = up::testing::held();
        Rig other;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &other.device,
                          nullptr, &other.context);
        fake.releaseDevice = fake.shutdownDevice = nullptr;
        sqvfr::upscale_stop(&h, other.context.Get());  // a context of another device: the start's own is used
        const bool startDevice = fake.releaseDevice == rig.device.Get() && fake.shutdownDevice == rig.device.Get();
        check(startDevice && other.device.Get() != rig.device.Get(),
              "stop with another device's context: the features released and the upscalers shut down on the start's "
              "device's own context");
        check(sqvfr::upscale_start(&h, rig.device.Get(), start) && up::page_offered(),
              "a start after a stop in the same session: the page stays offered");
        sqvfr::upscale_stop(&h, rig.context.Get());
        check(up::testing::held() == 0 && fake.released == fake.created && fake.shutdowns >= 1 &&
                  log_has("upscale: test-mod: stopped (by the mod): features released") &&
                  log_has("upscale: test-mod: upscale_stop's context isn't of upscale_start's device: the features "
                          "let go on that device's own immediate context") &&
                  log_has("upscale: test-mod: view 0: ") && log_has(" evaluated, 1 failed, ") &&
                  refs(in.colour.Get()) == colourRefs && refs(in.depth.Get()) == depthRefs &&
                  refs(in.vectors.Get()) == vectorsRefs && refs(in.output.Get()) == outputRefs &&
                  state_of(h, 0).on == -1,
              "stop: the counters logged, every feature released, the upscalers shut down, nothing held, no reference "
              "kept on the mod's textures, state no longer answered");
        check(heldBefore > 1, "held control: a running session's feature and textures are counted");
    }
    // The session's end stops it on its own; NGX refusing to start gives FSR on an NVIDIA GPU.
    {
        fake.dlssStarts = false;
        const bool started = sqvfr::upscale_start(&h, rig.device.Get(), start);
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 1));
        const int kind = seen.e.kind;
        const int shutdowns = fake.shutdowns;
        up::session_ended();
        fake.dlssStarts = true;
        check(fake.shutdowns == shutdowns + 2,
              "the session's end shuts down NGX too though its start failed (the layer forgets it: a later session "
              "tries again) and FSR");
        check(started && done && kind == SQVFR_UPSCALE_FSR &&
                  log_has("upscale: test-mod: AMD FSR runs the views (AMD FSR where DLSS can't run: NGX didn't start "
                          "(the fake NGX didn't start))") &&
                  log_has("upscale: test-mod: stopped (at the session's end)") && up::testing::held() == 0,
              "NGX refusing: FSR in its place, said; the session's end stops the service, nothing held");
    }
    // Neither upscaler starts: upscale_start 0, one line saying why.
    {
        fake.dlssStarts = fake.fsrStarts = false;
        const size_t startedLines = log_count("upscale: test-mod: started:");
        const bool started = sqvfr::upscale_start(&h, rig.device.Get(), start);
        fake.dlssStarts = fake.fsrStarts = true;
        check(!started &&
                  log_has("upscale: test-mod: not started: no upscaler could start: AMD FSR couldn't start (the fake "
                          "FSR didn't start)") &&
                  log_count("upscale: test-mod: started:") == startedLines && up::testing::held() == 0 &&
                  simqvfr::upscaler_owner::holder() == simqvfr::upscaler_owner::kNone,
              "no upscaler can start: upscale_start 0, one line saying why, nothing held, the claim let go");
        check(up::page_offered(),
              "the page offered after a start that failed (the player can turn DLSS off or pick the other upscaler)");
        up::session_ended();
    }
    // `started` is published after the upscaler's decision: during NGX's and FSR's starts upscale_state answers no
    // session (not on). Control: after the start it answers.
    {
        static bool answeredDuring = true;
        static SqvfrHost* host = nullptr;
        host = &h;
        answeredDuring = false;
        fake.onStart = [] {
            SqvfrUpscaleState st = sqvfr::sized<SqvfrUpscaleState>();
            answeredDuring = answeredDuring || host->upscale_state(host, &st) == 1;
        };
        const bool started = sqvfr::upscale_start(&h, rig.device.Get(), start);
        fake.onStart = nullptr;
        check(started && !answeredDuring && state_of(h, 0).on == 1,
              "no upscale_state answer during the start's upscaler decision; one after it");
        up::session_ended();
    }
    // A mod whose game's mod.json lacks "features": {"upscaler": true}: one line (X-Plane's entry has none; Assetto
    // Corsa's declares it since its mod 0.9.22: no line for it).
    {
        SqvfrHost acHost = h;
        acHost.gameId = "ac";
        const bool acStarted = sqvfr::upscale_start(&acHost, rig.device.Get(), start);
        up::session_ended();
        check(acStarted && log_count("the game ac's mod.json doesn't declare") == 0,
              "Assetto Corsa declares the service (GameFeatures::upscalerService): no line");
        SqvfrHost xpHost = h;
        xpHost.gameId = "xplane";
        const bool started = sqvfr::upscale_start(&xpHost, rig.device.Get(), start);
        up::session_ended();
        SqvfrHost again = h;
        again.gameId = "xplane";
        sqvfr::upscale_start(&again, rig.device.Get(), start);
        up::session_ended();
        check(started &&
                  log_count("upscale: test-mod: the game xplane's mod.json doesn't declare \"features\": {\"upscaler\": "
                            "true}: the launcher shows no DLSS card for it and its first settings copy keeps DLSS as "
                            "another game left it (declare the key)") == 1,
              "a game without the key: said once a process");
    }
    // The colour range: LDR reaches the feature's creation (no HDR flag), and the evaluation.
    {
        SqvfrUpscaleStart ldr = start;
        ldr.colourRange = SQVFR_UPSCALE_COLOUR_LDR;
        const bool started = sqvfr::upscale_start(&h, rig.device.Get(), ldr);
        up::frame_ended();
        const bool done = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        check(
            started && done && !fake.lastCreate.hdr && !seen.e.hdr && up::page_offered(),
            "LDR colour: the feature made without HDR, evaluated so; the headset menu's page offered after the start");
        up::session_ended();
        check(!up::page_offered(), "page control: not offered once the session has ended");
    }
    // One user of NGX and FSR in the core, through the DLSS views module's real start and shutdown (dlss_views.cpp
    // start_backend's claim, dlss_shutdown's guard and release), the NGX and FSR layers' shutdowns counted.
    {
        namespace own = simqvfr::upscaler_owner;
        const auto layer_shutdowns = [] { return simqvfr::ngx::shutdown_calls() + simqvfr::fsr::shutdown_calls(); };
        const ComPtr<ID3D11Texture2D> resolved =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE);
        const ComPtr<ID3D11Texture2D> depth =
            texture(rig, kTexW, kTexH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        D3D11_DEPTH_STENCIL_VIEW_DESC dsd{};
        dsd.Format = DXGI_FORMAT_D32_FLOAT, dsd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11DepthStencilView> dsv;
        rig.device->CreateDepthStencilView(depth.Get(), &dsd, &dsv);
        simqvfr::DlssPass pass;
        pass.eye = 0;
        pass.eyeWidth = kW, pass.eyeHeight = kH;
        const auto views_pass = [&](int views, bool vectorsOnly, const char* tag) {
            simqvfr::DlssRun run;
            run.tag = tag;
            run.views = views;
            run.framegenVectors = vectorsOnly;
            simqvfr::dlss_start(run);
            simqvfr::dlss_after_resolve(rig.context.Get(), resolved.Get(), dsv.Get(), pass);
        };
        // The service first. The views' pass made its resources (ready: start_backend comes after them, and its line
        // below shows it ran) and was refused at its claim; its shutdown leaves the layers alone.
        check(sqvfr::upscale_start(&h, rig.device.Get(), start) && own::holder() == own::kService,
              "the service holds NGX and FSR once started");
        views_pass(1, false, "owner test dlss");
        const unsigned beforeGuarded = layer_shutdowns();
        simqvfr::dlss_shutdown();
        const unsigned afterGuarded = layer_shutdowns();
        up::frame_ended();
        const bool stillRuns = sqvfr::upscale_evaluate(&h, rig.context.Get(), view_of(in, 0));
        check(log_has("owner test dlss: off for this session: NGX and AMD FSR are held by the upscaler service (a "
                      "mod's) in this process") &&
                  afterGuarded == beforeGuarded && own::holder() == own::kService && stillRuns,
              "the service first: the core's DLSS views refused at their start, said; their shutdown (ready) calls "
              "neither NGX's nor FSR's shutdown, and the service still evaluates");
        sqvfr::upscale_stop(&h, rig.context.Get());
        // Control: the views ready (vectors only: no upscaler start) with the service not holding them: their shutdown
        // shuts both layers down, as before the guard.
        views_pass(0, true, "owner test vectors");
        const unsigned beforeOpen = layer_shutdowns();
        simqvfr::dlss_shutdown();
        check(layer_shutdowns() == beforeOpen + 2,
              "guard control: without the service holding them, the views' shutdown shuts NGX and FSR down");
        // The views first, through start_backend's real claim (NGX's start refused by the layer's test switch, so no
        // NGX runs on WARP): the service refused, said; once dlss_shutdown's real release ran, the service starts.
        simqvfr::ngx::refuse_start_for_tests(true);
        views_pass(1, false, "owner test views first");
        simqvfr::ngx::refuse_start_for_tests(false);
        const bool viewsHold = own::holder() == own::kDlssViews;
        const bool refused = !sqvfr::upscale_start(&h, rig.device.Get(), start);
        simqvfr::dlss_shutdown();
        const bool released = own::holder() == own::kNone;
        const bool after = sqvfr::upscale_start(&h, rig.device.Get(), start);
        check(viewsHold && log_has("owner test views first: off for this session: refused for a test") && refused &&
                  log_has("upscale: test-mod: not started: NGX and AMD FSR are held by the core's own DLSS views (a "
                          "game Sim-QVFR runs itself) in this process") &&
                  released && after,
              "the views first: their start claims (its NGX refused), the service refused, said; started once the "
              "views' shutdown released them");
        up::session_ended();
        check(own::holder() == own::kNone, "owner control: no one holds them after both ended");
    }
    up::testing::use_fake(nullptr);
    up::testing::settle_ms(500);
    return test_result();
}
