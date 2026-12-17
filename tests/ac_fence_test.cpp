// Assetto Corsa's mod 0.9.17, the fence measure and plain QVFR's cycle (src/games/ac/mod_fence_logic.h,
// mod_fence_draw.h): the keys and the phases (each switches one thing), the flips and the solid events on synthetic
// tiles (a fence tile flat for 3 frames counted, kept or lost by its depth; a moving camera over a static fence, a tile
// that changed for good and a flat tile not counted), the gate line and its control, the census's disassembly scan, the
// capture's crop; on WARP the tile pass against the CPU reference (a 4x scene colour averaged, the mixed share from a 4x
// depth, a single-sampled picture, the marker's rectangle left out, the capture's pixels) with the game's state put
// back, and the guard's control (a sample mask other than 0xffffffff seen on the context).
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstring>
#include <string>
#include <vector>

#include "games/ac/mod_fence_draw.h"
#include "games/ac/mod_fence_logic.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using namespace acmod;

namespace {

bool has(const std::string& s, const char* part) {
    return s.find(part) != std::string::npos;
}

FenceTile tile(float r, float g, float b, float var, float mixed) {
    FenceTile t;
    t.c[0] = r, t.c[1] = g, t.c[2] = b, t.var = var, t.mixed = mixed, t.n = 256;
    return t;
}

void keys() {
    const std::string list = "aCi", bad = "xyz";
    FenceSettings s = fence_settings(1, &list, 600, 1, 20, 40, 1);
    check(s.ab && s.list.size() == 3 && s.list[0] == 0 && s.list[1] == 2 && s.list[2] == 8 && s.frames == 600 &&
              s.marker && s.markerX == 20 && s.markerY == 40 && s.capture && fence_list_text(s) == "aci",
          "fence keys: phases aCi -> a, c, i; frames 600; marker at 20/40; capture on");
    s = fence_settings(-1, &bad, 5, -1, 99, -5, -1);
    check(!s.ab && s.listBad && s.list.empty() && s.frames == kFenceAbFrames && !s.marker && s.markerX == 35 &&
              s.markerY == 35 && !s.capture && fence_list_text(s) == "abcdefghi",
          "fence keys: defaults off; no phase letter -> all phases; frames out of range -> 1200; places out of range "
          "-> 35");
    s = fence_settings(1, nullptr, -1, -1, -1, -1, -1);
    check(fence_phase(0, s) == 0 && fence_phase(1199, s) == 0 && fence_phase(1200, s) == 1 &&
              fence_phase(1200 * 9, s) == 0 && fence_starts(2400, s) && !fence_starts(2401, s) &&
              fence_slot(1200 * 10, s) == 1,
          "fence cycle: 1200 frames a phase, a..i in turn, wrapping");
    s = fence_settings(1, &list, 30, -1, -1, -1, -1);
    check(fence_phase(0, s) == 0 && fence_phase(30, s) == 2 && fence_phase(60, s) == 8 && fence_phase(90, s) == 0,
          "fence cycle: the list's phases in its order");
    bool one = fence_variant(0).letter == 'a';
    for (int p = 0; p < kFencePhases; ++p) {
        const FenceVariant v = fence_variant(p);
        const int n = v.fixedBox + v.redrawAll + v.noScaleTwin + v.noPosTwinA2c + v.noMask + v.noW4 + v.a2cEyeOnly +
                      v.guard + v.resolveGame + v.resolveBox + v.resolveFixOff;
        one = one && n == (p == 0 ? 0 : 1) && v.letter == 'a' + p;
    }
    check(one && fence_variant(9).resolveGame && fence_variant(10).resolveBox && fence_variant(11).resolveFixOff,
          "fence phases: a switches nothing, b..l exactly one thing each (0.9.18: j the game's resolve, k the box; "
          "0.9.19: l the resolve fix off)");
    {  // 0.9.18: j and k only when named; an empty list stays a..i
        const std::string jk = "ajk";
        const FenceSettings sjk = fence_settings(1, &jk, 30, -1, -1, -1, -1);
        const FenceSettings none = fence_settings(1, nullptr, 30, -1, -1, -1, -1);
        check(fence_list_text(sjk) == "ajk" && fence_phase(60, sjk) == 10 && fence_list_text(none) == "abcdefghi",
              "fence phases: \"ajk\" takes j and k; an empty list a..i as 0.9.17");
    }
    check(fence_phase_name(kFenceStock) == "stock" && fence_phase_name(3) == "d", "fence phases: names (stock, d)");
}

// The tiles' CPU reference: a 32x16 picture, two tiles.
void tiles_ref() {
    std::vector<float> rgb(32 * 16 * 3, 0.0f);
    std::vector<uint8_t> mixed(32 * 16, 0);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 32; ++x) {
            const float v = x < 16 ? ((x + y) % 2 ? 0.5f : 0.1f) : 0.3f;
            for (int i = 0; i < 3; ++i) rgb[(y * 32 + x) * 3 + i] = v;
            mixed[y * 32 + x] = x < 16 && (x % 2) == 0;
        }
    const std::vector<FenceTile> t = fence_tiles_ref(rgb, mixed, 32, 16);
    check(t.size() == 2 && close_to(t[0].c[0], 0.3, 1e-6) && close_to(t[0].var, 0.04, 1e-5) &&
              close_to(t[0].mixed, 0.5, 1e-6) && close_to(t[1].c[0], 0.3, 1e-6) && close_to(t[1].var, 0.0, 1e-6) &&
              t[1].mixed == 0 && t[0].n == 256,
          "fence tiles (CPU): a checkered tile's mean 0.3, variance 0.04, mixed half; a flat one's variance 0");
}

void flips() {
    FenceFlips f;
    std::vector<FenceTile> a(2, tile(0.3f, 0.3f, 0.3f, 0.01f, 0.6f)), b = a, c = a;
    a[1].mixed = b[1].mixed = c[1].mixed = 0.0f;
    b[0] = tile(0.5f, 0.5f, 0.45f, 0.01f, 0.6f);  // the see-through tile's middle frame away
    fence_flips_step(a, b, c, f);
    check(f.flips[1] == 1 && f.steady[1] == 1 && f.flips[0] == 0 && f.steady[0] == 1,
          "fence flips: a see-through tile away for one frame is a flip; a steady other tile isn't");
    FenceFlips g;
    c[0] = tile(0.6f, 0.6f, 0.6f, 0.01f, 0.6f);  // moved on: not steady
    fence_flips_step(a, b, c, g);
    check(g.flips[1] == 0 && g.steady[1] == 0, "fence flips: a tile that moved on isn't steady, not a flip");
}

// One tile's sequence through a tracker; the frames' tally back.
FenceTally run(const std::vector<FenceTile>& seq) {
    FenceTally t;
    FenceTracker tr;
    for (size_t f = 0; f < seq.size(); ++f) {
        tr.step(std::vector<FenceTile>(1, seq[f]), f, t.flips, t.ev);
        ++t.frames;
    }
    t.seconds = static_cast<double>(seq.size()) / 72.0;
    return t;
}

void events() {
    const FenceTile fence = tile(0.30f, 0.32f, 0.35f, 0.010f, 0.6f), beige = tile(0.62f, 0.56f, 0.44f, 0.0004f, 0.6f);
    std::vector<FenceTile> seq(24, fence);
    for (int i = 0; i < 3; ++i) seq.push_back(beige);
    for (int i = 0; i < 8; ++i) seq.push_back(fence);
    FenceTally t = run(seq);
    check(
        t.ev.events[0] == 1 && t.ev.bins[0][1] == 1 && t.ev.events[1] == 0 && t.ev.maxSame == 1 && t.ev.large == 1 &&
            close_to(t.ev.inSum[0][0], 0.62, 1e-4) && close_to(t.ev.outSum[0][0], 0.30, 1e-3),
        "fence events: a see-through tile flat and beige for 3 frames: one event (kept: the depth still see-through), "
        "length 2-3, colour in beige, out the fence's");
    std::vector<FenceTile> lost = seq;
    for (int i = 24; i < 27; ++i) lost[i].mixed = 0.0f;
    t = run(lost);
    check(t.ev.events[1] == 1 && t.ev.events[0] == 0,
          "fence events: the samples agreeing at the start: a 'lost' event");
    std::vector<FenceTile> moving;
    for (int f = 0; f < 200; ++f) {
        const float w = 0.03f * std::sin(static_cast<float>(f) * 0.7f);
        moving.push_back(tile(0.30f + w, 0.32f + w, 0.35f - w, 0.010f + 0.002f * std::cos(f * 0.3f), 0.6f));
    }
    t = run(moving);
    check(t.ev.events[0] + t.ev.events[1] == 0 && t.ev.longer[0] + t.ev.longer[1] == 0,
          "fence events: a moving camera over a static fence (the mean wanders, the texture stays): none");
    std::vector<FenceTile> changed(24, fence);
    for (int i = 0; i < 60; ++i) changed.push_back(beige);
    t = run(changed);
    check(t.ev.events[0] == 0 && t.ev.longer[0] == 1,
          "fence events: a tile flat for good (60 frames): longer than 30, not an event");
    std::vector<FenceTile> sky(24, tile(0.5f, 0.6f, 0.8f, 0.00005f, 0.6f));
    for (int i = 0; i < 3; ++i) sky.push_back(tile(0.7f, 0.6f, 0.5f, 0.00001f, 0.6f));
    for (int i = 0; i < 4; ++i) sky.push_back(sky[0]);
    t = run(sky);
    check(t.ev.events[0] + t.ev.events[1] == 0,
          "fence events: a tile with no texture to lose (variance under the floor): none");
    std::vector<FenceTile> other(24, tile(0.30f, 0.32f, 0.35f, 0.010f, 0.0f));
    for (int i = 0; i < 3; ++i) other.push_back(tile(0.62f, 0.56f, 0.44f, 0.0004f, 0.0f));
    for (int i = 0; i < 8; ++i) other.push_back(other[0]);
    t = run(other);
    check(t.ev.events[0] + t.ev.events[1] == 0, "fence events: a tile that isn't see-through (no mixed samples): none");
}

void lines() {
    bool must = false;
    const std::string control = fence_control_line(must);
    std::printf("    %s\n", control.c_str());
    check(must && has(control, "-> FAIL as it must"),
          "fence gate control: the synthetic solid tile makes the gate CHECK");
    FenceTally quiet;
    quiet.frames = 100;
    quiet.seconds = 1.4;
    quiet.flips.steady[0] = quiet.flips.steady[1] = 10000;
    quiet.flips.flips[0] = 2;
    quiet.flips.flips[1] = 3;
    quiet.ev.seeTileFrames = 100 * 500;
    bool pass = false;
    const std::string ok = fence_flips_line("a", "plain QVFR as it ships", "eye", quiet, pass);
    std::printf("    %s\n", ok.c_str());
    check(pass && has(ok, "ac gate fence-flips: phase=a") && has(ok, "-> PASS"), "fence gate: a quiet phase passes");
    FenceTally busy = quiet;
    busy.flips.flips[1] = 300;
    fence_flips_line("b", "x", "eye", busy, pass);
    check(!pass, "fence gate: see-through tiles flipping 15x the others -> CHECK");
    FenceTally none;
    fence_flips_line("c", "x", "eye", none, pass);
    check(!pass, "fence gate: no frame measured -> CHECK");
}

void scan() {
    const char* src = R"(
Texture2D t : register(t0);
SamplerState s : register(s0);
float4 Fence(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 c = t.Sample(s, uv);
    c.a = (c.a - 0.5) / max(fwidth(c.a), 1e-4) + 0.5;
    if (p.x < 0) discard;
    return c + t.SampleLevel(s, uv, 2);
}
float4 Plain(float2 uv : TEXCOORD0) : SV_Target { return t.Sample(s, uv); }
)";
    const auto disasm = [&](const char* entry) {
        ID3DBlob* code = nullptr;
        ID3DBlob* text = nullptr;
        std::string out;
        if (SUCCEEDED(
                D3DCompile(src, std::strlen(src), "t", nullptr, nullptr, entry, "ps_5_0", 0, 0, &code, nullptr)) &&
            SUCCEEDED(D3DDisassemble(code->GetBufferPointer(), code->GetBufferSize(), 0, nullptr, &text)))
            out.assign(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
        if (code) code->Release();
        if (text) text->Release();
        return out;
    };
    const FenceAsm a = fence_scan_asm(disasm("Fence")), b = fence_scan_asm(disasm("Plain"));
    std::printf("    Fence: %s\n    Plain: %s\n", fence_asm_text(a).c_str(), fence_asm_text(b).c_str());
    check(a.derivatives >= 2 && a.discard >= 1 && a.position == 1 && a.lodSamples >= 1,
          "fence census scan: fwidth (deriv_rtx + deriv_rty), discard, SV_Position and SampleLevel seen");
    check(b.derivatives == 0 && b.discard == 0 && b.position == 0 && b.lodSamples == 0 && b.coverageOut == 0,
          "fence census scan control: a plain sampler shows none of them");
}

void crop() {
    int32_t r[4];
    fence_crop({0}, 100, 1600, 1200, 512, r);
    check(r[0] == 0 && r[1] == 0 && r[2] == 64 && r[3] == 64, "fence crop: one tile at the corner -> 64x64 at 0,0");
    fence_crop({0, 99 + 74 * 100}, 100, 1600, 1200, 512, r);
    check(r[2] == 512 && r[3] == 512 && r[0] >= 0 && r[0] + r[2] <= 1600 && r[1] + r[3] <= 1200,
          "fence crop: tiles far apart -> at most 512x512, inside the view");
}

// ---- WARP ----

bool make_device(ComPtr<ID3D11Device>& d, ComPtr<ID3D11DeviceContext>& c) {
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    return SUCCEEDED(
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &d, nullptr, &c));
}

// The 4x scene: colour per sample c(x, y, s), depth per sample: x < 32 alternating near / far (a fence), else far.
constexpr int kW = 64, kH = 48;
void colour_at(int x, int y, int s, float (&c)[3]) {
    c[0] = static_cast<float>(x % 8) / 8.0f * 2.0f;
    c[1] = static_cast<float>(y % 4) / 4.0f;
    c[2] = static_cast<float>(s) / 4.0f + (x < 32 && s < 2 ? 1.0f : 0.0f);
}
float depth_at(int x, int, int s) {
    return x < 32 ? (s < 2 ? 0.5f : 0.99f) : 0.9f;
}

bool fill(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Texture2D* colour, ID3D11Texture2D* depth) {
    const char* src = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
struct O { float4 c : SV_Target; float d : SV_Depth; };
O PS(float4 p : SV_Position, uint s : SV_SampleIndex) {
    int x = int(p.x), y = int(p.y);
    O o;
    o.c = float4(float(x % 8) / 8.0 * 2.0, float(y % 4) / 4.0, float(s) / 4.0 + (x < 32 && s < 2 ? 1.0 : 0.0), 1);
    o.d = x < 32 ? (s < 2 ? 0.5 : 0.99) : 0.9;
    return o;
})";
    ComPtr<ID3DBlob> vs, ps;
    if (FAILED(D3DCompile(src, std::strlen(src), "f", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr)) ||
        FAILED(D3DCompile(src, std::strlen(src), "f", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, nullptr)))
        return false;
    ComPtr<ID3D11VertexShader> v;
    ComPtr<ID3D11PixelShader> p;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11DepthStencilState> always;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    D3D11_DEPTH_STENCIL_DESC ds = {};
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(d->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &v)) ||
        FAILED(d->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &p)) ||
        FAILED(d->CreateRenderTargetView(colour, nullptr, &rtv)) ||
        FAILED(d->CreateDepthStencilView(depth, &dd, &dsv)) || FAILED(d->CreateDepthStencilState(&ds, &always)))
        return false;
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
    c->RSSetViewports(1, &vp);
    c->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
    c->OMSetDepthStencilState(always.Get(), 0);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(v.Get(), nullptr, 0);
    c->PSSetShader(p.Get(), nullptr, 0);
    c->Draw(3, 0);
    c->ClearState();
    return true;
}

// The CPU reference of the same scene: averaged, tone-mapped, mixed from the depth (a = 1, b = -0.05).
std::vector<FenceTile> scene_ref(const int32_t (&excl)[4]) {
    std::vector<float> rgb;
    std::vector<uint8_t> mixed;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            float sum[3] = {};
            float dep[4];
            for (int s = 0; s < 4; ++s) {
                float c[3];
                colour_at(x, y, s, c);
                for (int i = 0; i < 3; ++i) sum[i] += c[i] / 4.0f;
                dep[s] = depth_at(x, y, s);
            }
            const float Y = fence_luma(sum);
            for (int i = 0; i < 3; ++i) rgb.push_back(sum[i] / (1.0f + Y));
            float lo = 1e30f, hi = 0;
            for (float dd : dep) {
                const float dist = std::fabs(-0.05f / (dd - 1.0f));
                lo = (std::min)(lo, dist);
                hi = (std::max)(hi, dist);
            }
            mixed.push_back(hi - lo > kFenceMixedRel * lo ? 1 : 0);
        }
    std::vector<FenceTile> t = fence_tiles_ref(rgb, mixed, kW, kH);
    if (excl[2] > 0) {
        // recount the tiles touching it without those pixels
        const int tw = (kW + kFenceTile - 1) / kFenceTile;
        for (size_t k = 0; k < t.size(); ++k) {
            const int tx = static_cast<int>(k % tw) * kFenceTile, ty = static_cast<int>(k / tw) * kFenceTile;
            double n = 0, s3[3] = {}, l = 0, l2 = 0, m = 0;
            for (int y = ty; y < ty + kFenceTile && y < kH; ++y)
                for (int x = tx; x < tx + kFenceTile && x < kW; ++x) {
                    if (x >= excl[0] && y >= excl[1] && x < excl[0] + excl[2] && y < excl[1] + excl[3]) continue;
                    const float* c = &rgb[(static_cast<size_t>(y) * kW + x) * 3];
                    const double L = fence_luma(c);
                    for (int i = 0; i < 3; ++i) s3[i] += c[i];
                    l += L, l2 += L * L, m += mixed[static_cast<size_t>(y) * kW + x], n += 1;
                }
            t[k] = FenceTile();
            t[k].n = static_cast<float>(n);
            if (n > 0) {
                for (int i = 0; i < 3; ++i) t[k].c[i] = static_cast<float>(s3[i] / n);
                t[k].var = static_cast<float>((std::max)(0.0, l2 / n - (l / n) * (l / n)));
                t[k].mixed = static_cast<float>(m / n);
            }
        }
    }
    return t;
}

bool same_tiles(const std::vector<FenceTile>& a, const std::vector<FenceTile>& b, double eps, std::string& why) {
    if (a.size() != b.size()) {
        why = "tile counts differ";
        return false;
    }
    for (size_t k = 0; k < a.size(); ++k) {
        bool ok = close_to(a[k].n, b[k].n, 0.5) && close_to(a[k].var, b[k].var, eps) &&
                  close_to(a[k].mixed, b[k].mixed, 1e-5);
        for (int i = 0; i < 3; ++i) ok = ok && close_to(a[k].c[i], b[k].c[i], eps);
        if (!ok) {
            char line[200];
            std::snprintf(line, sizeof(line),
                          "tile %zu: GPU %.5f,%.5f,%.5f var %.6f mixed %.4f n %.0f; CPU %.5f,%.5f,%.5f "
                          "var %.6f mixed %.4f n %.0f",
                          k, a[k].c[0], a[k].c[1], a[k].c[2], a[k].var, a[k].mixed, a[k].n, b[k].c[0], b[k].c[1],
                          b[k].c[2], b[k].var, b[k].mixed, b[k].n);
            why = line;
            return false;
        }
    }
    return true;
}

void warp() {
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> c;
    if (!make_device(d, c)) {
        check(false, "a WARP device");
        return;
    }
    D3D11_TEXTURE2D_DESC cd = {kW,
                               kH,
                               1,
                               1,
                               DXGI_FORMAT_R16G16B16A16_FLOAT,
                               {4, 0},
                               D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                               0,
                               0};
    D3D11_TEXTURE2D_DESC dd = {kW,
                               kH,
                               1,
                               1,
                               DXGI_FORMAT_R32_TYPELESS,
                               {4, 0},
                               D3D11_USAGE_DEFAULT,
                               D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE,
                               0,
                               0};
    ComPtr<ID3D11Texture2D> colour, depth;
    ComPtr<ID3D11ShaderResourceView> colourSrv, depthSrv;
    D3D11_SHADER_RESOURCE_VIEW_DESC ds = {};
    ds.Format = DXGI_FORMAT_R32_FLOAT;
    ds.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (FAILED(d->CreateTexture2D(&cd, nullptr, &colour)) || FAILED(d->CreateTexture2D(&dd, nullptr, &depth)) ||
        FAILED(d->CreateShaderResourceView(colour.Get(), nullptr, &colourSrv)) ||
        FAILED(d->CreateShaderResourceView(depth.Get(), &ds, &depthSrv)) ||
        !fill(d.Get(), c.Get(), colour.Get(), depth.Get())) {
        check(false, "WARP: the 4x scene made");
        return;
    }
    // The game's state before: a blend state with sample mask 0x3, a compute shader's UAV slot, a viewport.
    D3D11_BLEND_DESC bd = {};
    bd.AlphaToCoverageEnable = TRUE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> a2c;
    d->CreateBlendState(&bd, &a2c);
    const float factor[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    c->OMSetBlendState(a2c.Get(), factor, 0x3);
    const D3D11_VIEWPORT gameVp = {3, 4, 50, 40, 0, 1};
    c->RSSetViewports(1, &gameVp);
    FenceDraw f;
    check(f.tools(d.Get()), "WARP: the fence pass's shaders made");
    const int32_t rect[4] = {0, 0, kW, kH}, none[4] = {0, 0, 0, 0}, excl[4] = {40, 20, 10, 6};
    uint32_t tw = 0, th = 0;
    ID3D11Buffer* st = f.tiles(c.Get(), colourSrv.Get(), true, depthSrv.Get(), rect, none, 1.0f, -0.05f, true, tw, th);
    std::vector<FenceTile> gpu;
    const bool read = st && FenceDraw::read(c.Get(), st, tw, th, gpu, true);
    f.recycle(st);
    std::string why;
    const bool same = read && same_tiles(gpu, scene_ref(none), 2e-4, why);
    check(same && tw == 4 && th == 3,
          ("WARP: the 4x scene's tiles (averaged, tone-mapped, mixed from the depth) match the "
           "CPU reference" +
           (why.empty() ? std::string() : ": " + why))
              .c_str());
    check(read && gpu[0].mixed > 0.99f && gpu[2].mixed < 0.01f,
          "WARP: the fence half's tiles all mixed, the far half's none");
    // The state as the game had it.
    ComPtr<ID3D11BlendState> bs;
    float fNow[4] = {};
    UINT mask = 0;
    c->OMGetBlendState(&bs, fNow, &mask);
    D3D11_VIEWPORT vNow = {};
    UINT nv = 1;
    c->RSGetViewports(&nv, &vNow);
    check(bs.Get() == a2c.Get() && mask == 0x3 && fNow[1] == 0.5f && nv == 1 && vNow.TopLeftX == 3 && vNow.Width == 50,
          "WARP: the game's blend state, sample mask 0x3 and viewport as they were (the pass on its own deferred "
          "context)");
    // The marker's rectangle left out.
    st = f.tiles(c.Get(), colourSrv.Get(), true, depthSrv.Get(), rect, excl, 1.0f, -0.05f, true, tw, th);
    why.clear();
    const bool exclOk =
        st && FenceDraw::read(c.Get(), st, tw, th, gpu, true) && same_tiles(gpu, scene_ref(excl), 2e-4, why);
    f.recycle(st);
    check(exclOk,
          ("WARP: the marker's rectangle left out of its tiles" + (why.empty() ? std::string() : ": " + why)).c_str());
    // A single-sampled picture (the focus picture's kind), no depth, not tone-mapped.
    D3D11_TEXTURE2D_DESC pd = {
        kW, kH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    std::vector<uint8_t> px(kW * kH * 4);
    std::vector<float> rgb;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            const uint8_t v = static_cast<uint8_t>((x * 4 + y * 2) & 255);
            px[(y * kW + x) * 4 + 0] = v;
            px[(y * kW + x) * 4 + 1] = 128;
            px[(y * kW + x) * 4 + 2] = static_cast<uint8_t>(255 - v);
            px[(y * kW + x) * 4 + 3] = 255;
            rgb.push_back(v / 255.0f);
            rgb.push_back(128 / 255.0f);
            rgb.push_back((255 - v) / 255.0f);
        }
    const D3D11_SUBRESOURCE_DATA init = {px.data(), kW * 4, 0};
    ComPtr<ID3D11Texture2D> pic;
    ComPtr<ID3D11ShaderResourceView> picSrv;
    d->CreateTexture2D(&pd, &init, &pic);
    d->CreateShaderResourceView(pic.Get(), nullptr, &picSrv);
    st = f.tiles(c.Get(), picSrv.Get(), false, nullptr, rect, none, 0, 0, false, tw, th);
    why.clear();
    const bool flatOk = st && FenceDraw::read(c.Get(), st, tw, th, gpu, true) &&
                        same_tiles(gpu, fence_tiles_ref(rgb, {}, kW, kH), 2e-5, why);
    f.recycle(st);
    check(flatOk, ("WARP: a single-sampled picture's tiles (stored values, no depth) match the CPU reference" +
                   (why.empty() ? std::string() : ": " + why))
                      .c_str());
    // The capture's pixels: the tone-mapped colour and the mixed flags.
    D3D11_TEXTURE2D_DESC capD = {
        kW, kH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    ComPtr<ID3D11Texture2D> capC, capM, readC, readM;
    ComPtr<ID3D11UnorderedAccessView> capCu, capMu;
    d->CreateTexture2D(&capD, nullptr, &capC);
    capD.Format = DXGI_FORMAT_R8_UNORM;
    d->CreateTexture2D(&capD, nullptr, &capM);
    d->CreateUnorderedAccessView(capC.Get(), nullptr, &capCu);
    d->CreateUnorderedAccessView(capM.Get(), nullptr, &capMu);
    capD.Usage = D3D11_USAGE_STAGING;
    capD.BindFlags = 0;
    capD.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d->CreateTexture2D(&capD, nullptr, &readM);
    capD.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d->CreateTexture2D(&capD, nullptr, &readC);
    st = f.tiles(c.Get(), colourSrv.Get(), true, depthSrv.Get(), rect, none, 1.0f, -0.05f, true, tw, th, capCu.Get(),
                 capMu.Get());
    f.recycle(st);
    c->CopyResource(readC.Get(), capC.Get());
    c->CopyResource(readM.Get(), capM.Get());
    D3D11_MAPPED_SUBRESOURCE mc = {}, mm = {};
    bool capOk = SUCCEEDED(c->Map(readC.Get(), 0, D3D11_MAP_READ, 0, &mc)) &&
                 SUCCEEDED(c->Map(readM.Get(), 0, D3D11_MAP_READ, 0, &mm));
    if (capOk) {
        const auto* m = static_cast<const uint8_t*>(mm.pData);
        const auto* cc = static_cast<const uint8_t*>(mc.pData);
        capOk = m[0] == 255 && m[40] == 0 && cc[3] == 255 && cc[0] == 0;  // (pixel 0,0: red 0, mixed; 40,0: far)
        c->Unmap(readC.Get(), 0);
        c->Unmap(readM.Get(), 0);
    }
    check(capOk, "WARP: the capture's pixels written (the mixed flag 1 on the fence, 0 behind; the colour)");
    f.release();
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    keys();
    tiles_ref();
    flips();
    events();
    lines();
    scan();
    crop();
    warp();
    return test_result();
}
