// Assetto Corsa's mod 0.9.21, the tone-map trial's GPU passes (src/games/ac/mod_upscale_measure.h tm_level, tm_map) on
// WARP: an eye's FP16 colour holding values 0.001 to 60 and a focus view's of other values; the level measured once from
// the eye; both mapped into 0..1 (FP16), passed through unchanged (an upscaler changing nothing), mapped back into FP16:
// the round trip within the stated bound; the L each view was mapped with (x (1 - y) / y) the same for the eye and its
// focus view and the CPU's log-average of the same grid; with the control: the focus view mapped after a second level
// measure of its own carries another L.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "games/ac/mod_upscale_measure.h"
#include "games/ac/mod_upscale_watch_logic.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using namespace acmod;

namespace {

constexpr UINT kW = 256, kH = 144;

uint16_t to_half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const float a = std::fabs(f);
    if (a == 0) return static_cast<uint16_t>(sign);
    const float r = ut_half_round(a);
    int e = 0;
    const float m = std::frexp(r, &e);  // r = m 2^e, m in [0.5, 1)
    if (e - 1 < -14) {                  // subnormal: r / 2^-24
        return static_cast<uint16_t>(sign | static_cast<uint32_t>(std::lround(r / std::ldexp(1.0f, -24))));
    }
    const uint32_t exp = static_cast<uint32_t>(e - 1 + 15);
    const uint32_t man = static_cast<uint32_t>(std::lround((m * 2 - 1) * 1024)) & 0x3ffu;
    return static_cast<uint16_t>(sign | (exp << 10) | man);
}

struct Img {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
};

bool make(ID3D11Device* d, const std::vector<float>* rgb, Img& img) {
    D3D11_TEXTURE2D_DESC td = {kW,
                               kH,
                               1,
                               1,
                               DXGI_FORMAT_R16G16B16A16_FLOAT,
                               {1, 0},
                               D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                               0,
                               0};
    std::vector<uint16_t> px;
    D3D11_SUBRESOURCE_DATA init = {};
    if (rgb) {
        px.resize(static_cast<size_t>(kW) * kH * 4);
        for (size_t i = 0; i < static_cast<size_t>(kW) * kH; ++i) {
            for (int c = 0; c < 3; ++c) px[i * 4 + c] = to_half((*rgb)[i * 3 + c]);
            px[i * 4 + 3] = to_half(1.0f);
        }
        init = {px.data(), kW * 8, 0};
    }
    return SUCCEEDED(d->CreateTexture2D(&td, rgb ? &init : nullptr, &img.tex)) &&
           SUCCEEDED(d->CreateShaderResourceView(img.tex.Get(), nullptr, &img.srv)) &&
           SUCCEEDED(d->CreateRenderTargetView(img.tex.Get(), nullptr, &img.rtv));
}

std::vector<float> read(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC td = {};
    t->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> s;
    std::vector<float> out;
    if (FAILED(d->CreateTexture2D(&td, nullptr, &s))) return out;
    c->CopyResource(s.Get(), t);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return out;
    out.resize(static_cast<size_t>(kW) * kH * 3);
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            uint16_t h[4];
            std::memcpy(h, static_cast<const uint8_t*>(m.pData) + y * m.RowPitch + x * 8, 8);
            for (int k = 0; k < 3; ++k) out[(static_cast<size_t>(y) * kW + x) * 3 + k] = up_half(h[k]);
        }
    c->Unmap(s.Get(), 0);
    return out;
}

float read_level(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Buffer* b) {
    const D3D11_BUFFER_DESC sd = {8, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    ComPtr<ID3D11Buffer> s;
    float v[2] = {};
    if (FAILED(d->CreateBuffer(&sd, nullptr, &s))) return 0;
    c->CopyResource(s.Get(), b);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (SUCCEEDED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        std::memcpy(v, m.pData, sizeof(v));
        c->Unmap(s.Get(), 0);
    }
    return v[0];
}

// The L a pixel was mapped with: x (1 - y) / y, from mid-range values (y 0.2 .. 0.8), its median.
double implied_l(const std::vector<float>& x, const std::vector<float>& y) {
    std::vector<double> ls;
    for (size_t i = 0; i < x.size(); ++i)
        if (y[i] > 0.2f && y[i] < 0.8f) ls.push_back(x[i] * (1.0 - y[i]) / y[i]);
    return uw_pct(ls, 0.5);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> c;
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                      nullptr, &c)),
          "a WARP device");
    if (!d) return test_result();
    // The eye: 0.001 .. 60 along x (log), the channels apart; the focus view: 0.5 .. 30.
    std::vector<float> eye(static_cast<size_t>(kW) * kH * 3), focus(eye.size());
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            const double t = (x + kW * (y % 4)) / (4.0 * kW - 1);
            const double v = 0.001 * std::pow(60000.0, t);
            const size_t i = (static_cast<size_t>(y) * kW + x) * 3;
            eye[i] = static_cast<float>(v);
            eye[i + 1] = static_cast<float>(v * 0.7);
            eye[i + 2] = static_cast<float>(v * 1.3 > 60 ? 60 : v * 1.3);
            for (int k = 0; k < 3; ++k) focus[i + k] = static_cast<float>(0.5 + 29.5 * x / (kW - 1.0)) * (k + 1) / 2;
        }
    Img eyeIn, focusIn, eyeMap, focusMap, eyeBack, focusBack, focusMap2;
    bool ok = make(d.Get(), &eye, eyeIn) && make(d.Get(), &focus, focusIn) && make(d.Get(), nullptr, eyeMap) &&
              make(d.Get(), nullptr, focusMap) && make(d.Get(), nullptr, eyeBack) &&
              make(d.Get(), nullptr, focusBack) && make(d.Get(), nullptr, focusMap2);
    UpMeasureDraw m;
    ok = ok && m.tools(d.Get());
    check(ok, "the textures and the mod's shaders");
    if (!ok) return test_result();
    const float f = static_cast<float>(kUtScale), ceil = static_cast<float>(kUtCeiling),
                fb = static_cast<float>(kUtFallback);
    const int32_t rect[4] = {0, 0, static_cast<int32_t>(kW), static_cast<int32_t>(kH)};
    m.tm_level(c.Get(), eyeIn.srv.Get(), rect);  // (once: the frame's first view)
    ok = m.tm_map(c.Get(), false, eyeIn.srv.Get(), eyeMap.rtv.Get(), kW, kH, f, ceil, fb) &&
         m.tm_map(c.Get(), false, focusIn.srv.Get(), focusMap.rtv.Get(), kW, kH, f, ceil, fb) &&
         // (an upscaler changing nothing: its output is its input) mapped back
         m.tm_map(c.Get(), true, eyeMap.srv.Get(), eyeBack.rtv.Get(), kW, kH, f, ceil, fb) &&
         m.tm_map(c.Get(), true, focusMap.srv.Get(), focusBack.rtv.Get(), kW, kH, f, ceil, fb);
    const float level = read_level(d.Get(), c.Get(), m.tm_level_buffer());
    const std::vector<float> eyeIn16 = read(d.Get(), c.Get(), eyeIn.tex.Get()),
                             yEye = read(d.Get(), c.Get(), eyeMap.tex.Get()),
                             back = read(d.Get(), c.Get(), eyeBack.tex.Get()),
                             focusIn16 = read(d.Get(), c.Get(), focusIn.tex.Get()),
                             yFocus = read(d.Get(), c.Get(), focusMap.tex.Get()),
                             backF = read(d.Get(), c.Get(), focusBack.tex.Get());
    // The CPU's level: the log-average over the same 64 x 36 grid.
    double s = 0;
    for (int gy = 0; gy < 36; ++gy)
        for (int gx = 0; gx < 64; ++gx) {
            const int qx = static_cast<int>((gx + 0.5) / 64 * kW), qy = static_cast<int>((gy + 0.5) / 36 * kH);
            const size_t i = (static_cast<size_t>(qy) * kW + qx) * 3;
            const float rgb[3] = {eyeIn16[i], eyeIn16[i + 1], eyeIn16[i + 2]};
            s += std::log(std::max(uw_luma(rgb), 0.0) + 1e-4);
        }
    const double cpuLevel = std::exp(s / 2304);
    double worst = 0, worstRatio = 0, yMax = 0;
    const double L = level * kUtScale;
    // The stated bound (ut_bound; the start line's): one FP16 step per rounding, whichever way the GPU rounds.
    const auto bound = [&](double x) { return ut_bound(x, L); };
    for (size_t i = 0; i < eyeIn16.size(); ++i) {
        const double x = eyeIn16[i];
        worst = std::max(worst, std::fabs(back[i] - x) / x);
        worstRatio = std::max(worstRatio, std::fabs(back[i] - x) / bound(x));
        yMax = std::max(yMax, static_cast<double>(yEye[i]));
    }
    double worstF = 0;
    for (size_t i = 0; i < focusIn16.size(); ++i)
        worstF = std::max(worstF, std::fabs(backF[i] - focusIn16[i]) / bound(focusIn16[i]));
    const double lEye = implied_l(eyeIn16, yEye), lFocus = implied_l(focusIn16, yFocus);
    char what[700];
    const bool pass = ok && worstRatio <= 1.0 && worstF <= 1.0 && yMax < 1.0 &&
                      std::fabs(lEye - lFocus) < 2e-3 * lEye && std::fabs(lEye - L) < 2e-3 * L &&
                      std::fabs(level - cpuLevel) < 2e-3 * cpuLevel;
    std::snprintf(what, sizeof(what),
                  "ac_upscale_tonemap gate warp: L %.4f (the CPU's log-average %.4f), mapped with L eye %.4f focus "
                  "%.4f; y at most %.5f; the round trip 0.001..60 worst %.3f%% (%.2f of the stated bound), the focus "
                  "view's worst %.2f of it -> %s",
                  L, cpuLevel, lEye, lFocus, yMax, 100 * worst, worstRatio, worstF, pass ? "PASS" : "CHECK");
    std::printf("    %s\n", what);
    check(pass, what);
    // The control: a second level of the focus view's own before its map: another L.
    m.tm_level(c.Get(), focusIn.srv.Get(), rect);
    m.tm_map(c.Get(), false, focusIn.srv.Get(), focusMap2.rtv.Get(), kW, kH, f, ceil, fb);
    const double lOther = implied_l(focusIn16, read(d.Get(), c.Get(), focusMap2.tex.Get()));
    std::snprintf(what, sizeof(what),
                  "ac_upscale_tonemap gate warp control: the focus view after a level of its own maps with L %.4f "
                  "against the eye's %.4f -> %s",
                  lOther, lEye, std::fabs(lOther - lEye) > 0.01 * lEye ? "FAIL as it must" : "CHECK");
    std::printf("    %s\n", what);
    check(std::fabs(lOther - lEye) > 0.01 * lEye, what);
    return test_result();
}
