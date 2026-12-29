// Offline check of [experiment] framegen_paced_d3d12_thin (warp_shader.h's SQVFR_PACED_D3D12 block, F1 and F2): the
// D3D11 warp's source unchanged by it (the shader text with the block taken out hashes as before the change), and on a
// WARP device the D3D12 warp with it on against off, its views half the eye's size as ACE's are (1444 x 1160 under a
// 2888 x 2320 eye): a thin post moved on leaves nothing where it stood, nor does its soft edge, nor a car's dark
// underside, moved on (extrapolate) and moved back (interpolate). Controls: the switch off shows the remains. The
// draws' WARP time on and off. (recon: framegen/paced-d3d12-thin)
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_warp_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "framegen_paced_d3d12_warp_both.h"
#include "test_util.h"

namespace {

w12::Warp thinWarp;
constexpr const char* kThinName = "framegen_paced_d3d12_thin";

// FNV-1a 64 of the shared shader's text as it was before the D3D12 block (1cf19317's warp_shader.h).
constexpr uint64_t kD3D11ShaderHash = 0x6e6eaca074494b25ull;

uint64_t fnv(const std::string& s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
    return h;
}
// The shader's text with every `#ifdef SQVFR_PACED_D3D12` ... `#endif` block taken out, lines whole.
std::string without_d3d12_block(const std::string& text) {
    std::string out, line;
    bool skip = false;
    size_t at = 0;
    while (at <= text.size()) {
        const size_t end = text.find('\n', at);
        line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
        const std::string trimmed =
            line.substr(line.find_first_not_of(' ') == std::string::npos ? line.size() : line.find_first_not_of(' '));
        if (trimmed == "#ifdef SQVFR_PACED_D3D12") {
            skip = true;
        } else if (skip && trimmed == "#endif") {
            skip = false;
        } else if (!skip) {
            out += line;
            if (end != std::string::npos) out += '\n';
        }
        if (end == std::string::npos) break;
        at = end + 1;
    }
    return out;
}

void d3d11_unchanged() {
    printf(" the D3D11 warp's shader\n");
    const std::string text(w11::kShader, sizeof(w11::kShader) - 1);
    const uint64_t stripped = fnv(without_d3d12_block(text)), whole = fnv(text);
    // What the D3D11 compile sees: no trace of the block without the define, the block with it.
    ComPtr<ID3DBlob> plain, with, errors;
    const D3D_SHADER_MACRO defines[] = {{"SQVFR_PACED_D3D12", "1"}, {nullptr, nullptr}};
    const bool pre =
        SUCCEEDED(D3DPreprocess(w11::kShader, sizeof(w11::kShader) - 1, "warp", nullptr, nullptr, &plain, &errors)) &&
        SUCCEEDED(D3DPreprocess(w11::kShader, sizeof(w11::kShader) - 1, "warp", defines, nullptr, &with, &errors));
    const auto has = [](ID3DBlob* b, const char* word) {
        return b && std::string(static_cast<const char*>(b->GetBufferPointer()), b->GetBufferSize()).find(word) !=
                        std::string::npos;
    };
    const bool plainClean = pre && !has(plain.Get(), "thin"), withBlock = pre && has(with.Get(), "thin");
    char what[400];
    std::snprintf(what, sizeof(what),
                  "%s gate d3d11_source: hash_without_the_block=%016llx want=%016llx preprocessed_plain_has_it=%d "
                  "with_the_define_has_it=%d -> %s",
                  kThinName, (unsigned long long)stripped, (unsigned long long)kD3D11ShaderHash, plainClean ? 0 : 1,
                  withBlock ? 1 : 0, stripped == kD3D11ShaderHash && plainClean && withBlock ? "PASS" : "CHECK");
    check(stripped == kD3D11ShaderHash && plainClean && withBlock, what);
    std::snprintf(what, sizeof(what), "%s gate d3d11_source control: the text with the block hashes %016llx -> %s",
                  kThinName, (unsigned long long)whole, whole != kD3D11ShaderHash ? "FAIL as it must" : "CHECK");
    check(whole != kD3D11ShaderHash, what);
}

// ---------------------------------------------------------------- the scenes

constexpr uint32_t kEyeW = 320, kEyeH = 240, kViewW = 160, kViewH = 120;  // the views half the eye's size
constexpr float kScale = (float)kEyeW / kViewW;                           // eye px per view texel

struct Drawn {
    bool ok = false;
    std::vector<Pixel> px;
    double ms = 0;
};
Drawn draw12(const EyeData& e, float fraction, bool thin) {
    Drawn d;
    w12::set_thin(thin);
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    w12::EyeSource b = eye12_of(e);
    ComPtr<ID3D12Resource> colour =
        tex12(e.colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ComPtr<ID3D12Resource> om = tex12(e.outer.motion, D3D12_RESOURCE_FLAG_NONE, rest),
                           od = tex12(e.outer.depth, D3D12_RESOURCE_FLAG_NONE, rest);
    b.colour = colour.Get();
    b.outer.motion = om.Get();
    b.outer.depth = od.Get();
    ComPtr<ID3D12Resource> t12 =
        tex12(e.target, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto from = std::chrono::steady_clock::now();
    const uint64_t value =
        run12([&](ID3D12GraphicsCommandList* l) { d.ok = thinWarp.draw(l, 0, b, t12.Get(), e.view, fraction); });
    d.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
    thinWarp.submitted(f12.Get(), value);
    const std::vector<uint8_t> bytes = read12(t12.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 16);
    d.px.resize(bytes.size() / sizeof(Pixel));
    std::memcpy(d.px.data(), bytes.data(), d.px.size() * sizeof(Pixel));
    return d;
}
float luma(const Pixel& p) {
    return 0.2126f * p.r + 0.7152f * p.g + 0.0722f * p.b;
}

// A vertical band (a post: x0..x0+width eye px) at `metres`, moving `drive` eye px a frame, a soft edge of `halo` px
// each side in the colour only (the vectors and depth have none, as the game's), over a far background.
struct Band {
    bool vertical = true;  // a post; else a horizontal bar (a car's underside), moving down
    float at = 150, width = 6, halo = 0, drive = 24, metres = 5;
    Pixel colour{1, 1, 1, 1}, back{0.15f, 0.25f, 0.5f, 1};
};
EyeData band_eye(const Band& b) {
    const auto inside = [b](float x, float y) {
        const float c = b.vertical ? x : y;
        return c >= b.at && c < b.at + b.width;
    };
    ViewData v = make_view(
        kViewW, kViewH, kTan, kTan, kNoJitter,
        [=](float x, float y, float) {
            return inside(x * kScale, y * kScale)
                       ? (b.vertical ? Vec2{-b.drive / kScale, 0} : Vec2{0, -b.drive / kScale})
                       : Vec2{};
        },
        [=](float x, float y) { return inside(x * kScale, y * kScale) ? b.metres : 1e30f; });
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const float c = (b.vertical ? x : y) + 0.5f;
            float k = c >= b.at && c < b.at + b.width ? 1.0f : 0.0f;
            if (!k && b.halo > 0) {
                const float off = c < b.at ? b.at - c : c - (b.at + b.width);
                k = std::max(0.0f, 1 - off / (b.halo + 1));
            }
            image.push_back({b.back.r + (b.colour.r - b.back.r) * k, b.back.g + (b.colour.g - b.back.g) * k,
                             b.back.b + (b.colour.b - b.back.b) * k, 1});
        }
    return make_eye(kEyeW, kEyeH, kTan, image, v);
}
// What a draw left of the band where it stood (its colour, its edge: off the background by a fifth of the band's own
// difference) and how much of it stands where it went.
struct Remains {
    int left = 0, moved = 0;
};
Remains remains(const Band& b, const Drawn& d, float fraction) {
    Remains r;
    const float shift = fraction * b.drive;  // eye px along its motion
    const float lo = b.at - b.halo - 1, hi = b.at + b.width + b.halo + 1;
    const float diff = luma(b.colour) - luma(b.back);
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const float c = (b.vertical ? x : y) + 0.5f;
            const float off = (luma(d.px[y * kEyeW + x]) - luma(b.back)) / diff;
            const bool wasThere = c >= lo && c < hi, isThere = c >= lo + shift && c < hi + shift;
            if (wasThere && !isThere && off > 0.2f) ++r.left;
            if (isThere && !wasThere && off > 0.5f) ++r.moved;
        }
    return r;
}

void run_scene(const char* name, const Band& b) {
    for (const float fraction : {0.5f, -0.5f}) {
        const char* mode = fraction > 0 ? "extrapolate" : "interpolate";
        const EyeData e = band_eye(b);
        const Drawn on = draw12(e, fraction, true), off = draw12(e, fraction, false);
        const Remains ron = remains(b, on, fraction), roff = remains(b, off, fraction);
        int differ = 0;  // (pixels the switch changes at all)
        for (size_t i = 0; i < on.px.size() && i < off.px.size(); ++i)
            differ += std::fabs(on.px[i].r - off.px[i].r) + std::fabs(on.px[i].g - off.px[i].g) +
                          std::fabs(on.px[i].b - off.px[i].b) >
                      1e-4f;
        const int errors = debug_errors();
        char what[400];
        const bool ok = on.ok && ron.left == 0 && ron.moved > 0 && errors == 0;
        std::snprintf(what, sizeof(what),
                      "%s gate %s_%s: left_where_it_stood=%d moved=%d pixels_the_switch_changes=%d debug_errors=%d -> %s",
                      kThinName, name, mode, ron.left, ron.moved, differ, errors, ok ? "PASS" : "CHECK");
        check(ok, what);
        std::snprintf(what, sizeof(what),
                      "%s gate %s_%s control: the switch off: left_where_it_stood=%d moved=%d -> %s", kThinName, name,
                      mode, roff.left, roff.moved,
                      roff.left > 0 ? "FAIL as it must" : "CHECK (the remains not seen with the switch off)");
        check(off.ok && roff.left > 0, what);
    }
}

void time_on_off() {
    Band b;
    const EyeData e = band_eye(b);
    double on = 0, off = 0;
    for (int i = 0; i < 10; ++i) {
        off += draw12(e, 0.5f, false).ms;
        on += draw12(e, 0.5f, true).ms;
    }
    char what[300];
    std::snprintf(what, sizeof(what),
                  "%s gate warp_time: WARP ms a draw (320x240, recorded to read back) on %.2f off %.2f (ratio %.2f; "
                  "the card's time is the ACE run's) -> PASS",
                  kThinName, on / 10, off / 10, off > 0 ? on / off : 0.0);
    check(true, what);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11,
                                 nullptr, &c11)) ||
        FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
        FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)))) {
        check(false, "WARP devices");
        return test_result();
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12));
    d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f12));
    d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a12));
    d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a12.Get(), nullptr, IID_PPV_ARGS(&l12));
    l12->Close();
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    d3d11_unchanged();
    check(thinWarp.ready(d12.Get()), "the D3D12 warp's shaders and pipeline made (with its D3D12 block)");
    printf(" a thin post, its soft edge, a car's underside: moved on and back, the switch on and off\n");
    Band post;
    run_scene("thin_post", post);
    Band soft;
    soft.width = 4, soft.halo = 3;
    run_scene("soft_edge", soft);
    Band under;
    under.vertical = false, under.at = 120, under.width = 4, under.halo = 1, under.drive = 20, under.metres = 6;
    under.colour = {0.02f, 0.02f, 0.02f, 1}, under.back = {0.45f, 0.45f, 0.45f, 1};
    run_scene("underside", under);
    time_on_off();
    w12::set_thin(true);
    thinWarp.submitted(f12.Get(), run12([](ID3D12GraphicsCommandList*) {}));
    thinWarp.release();
    w11::release();
    ref = RefPipe{};
    CloseHandle(fenceEvent);
    return test_result();
}
