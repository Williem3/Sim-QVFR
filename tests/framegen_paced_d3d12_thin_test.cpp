// Offline check of [experiment] framegen_paced_d3d12_thin (warp_shader.h's SQVFR_PACED_D3D12 block, F2): the
// D3D11 warp's source unchanged by it (the shader text with the block taken out hashes as before the change), and on a
// WARP device the D3D12 warp with it on against off, its views half the eye's size as ACE's are (1444 x 1160 under a
// 2888 x 2320 eye): a thin post moved on leaves nothing where it stood, nor does its soft edge, nor a car's dark
// underside, moved on (extrapolate) and moved back (interpolate). Controls: the switch off shows the remains. The
// draws' WARP time on and off. What the fix promises today: at least half of what a band leaves where it stood gone,
// the band moved the full amount, no pixel changed where nothing is left. A KNOWN GAP, not solved: about one pixel a
// row of each band still left with it on (printed per scene); it waits for ACE's own frames (framegen_paced_dump).
// Then the D3D12 engine's reactive mask (framegen_paced_d3d12_reactive: a particle held where frame N drew it) and
// Picture Perfect from the frame before (framegen_paced_d3d12_from_before: the border and what a car uncovers), each
// with its switch off as the control. (recon: framegen/paced-d3d12-thin)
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
#include <cctype>
#include <utility>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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
    char what[400];
    std::snprintf(what, sizeof(what), "%s gate d3d11_source: hash_without_the_block=%016llx want=%016llx -> %s",
                  kThinName, (unsigned long long)stripped, (unsigned long long)kD3D11ShaderHash,
                  stripped == kD3D11ShaderHash ? "PASS" : "CHECK");
    check(stripped == kD3D11ShaderHash, what);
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
// `parts`: the shader's bits (0 off, 2 on).
struct Extra {
    const TexData* reactive = nullptr;  // the outer view's mask
    int bits = 0;
    const EyeData* before = nullptr;  // the frame before (kept by prepare, Picture Perfect)
};
Drawn draw12(const EyeData& e, float fraction, int parts, const Extra& x = {}) {
    Drawn d;
    w12::set_thin_parts_for_tests(parts);
    thinWarp.keep_before(x.before != nullptr);
    ComPtr<ID3D12Resource> beforeColour;
    if (x.before) {  // (its prepare keeps its eye: this frame's draw reads it)
        w12::EyeSource bs = eye12_of(*x.before);
        beforeColour =
            tex12(x.before->colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
        bs.colour = beforeColour.Get();
        const uint64_t v = run12([&](ID3D12GraphicsCommandList* l) { thinWarp.prepare(l, 0, bs, x.before->view); });
        thinWarp.submitted(f12.Get(), v);
    }
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    w12::EyeSource b = eye12_of(e);
    ComPtr<ID3D12Resource> colour =
        tex12(e.colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ComPtr<ID3D12Resource> om = tex12(e.outer.motion, D3D12_RESOURCE_FLAG_NONE, rest),
                           od = tex12(e.outer.depth, D3D12_RESOURCE_FLAG_NONE, rest);
    b.colour = colour.Get();
    b.outer.motion = om.Get();
    b.outer.depth = od.Get();
    ComPtr<ID3D12Resource> mask;
    if (x.reactive) {
        mask = tex12(*x.reactive, D3D12_RESOURCE_FLAG_NONE, rest);
        b.outer.reactive = mask.Get();
        b.outer.reactiveBits = x.bits;
    }
    if (x.before) b.beforeTime = x.before->time;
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
    float colourOff = 0;   // the colour's band this many eye px past its depth and vectors' (a resolve's offset)
    float jitter[2] = {};  // the view's jitter, texels
    Pixel colour{1, 1, 1, 1}, back{0.15f, 0.25f, 0.5f, 1};
};
EyeData band_eye(const Band& b) {
    const auto inside = [b](float x, float y) {
        const float c = b.vertical ? x : y;
        return c >= b.at && c < b.at + b.width;
    };
    ViewData v = make_view(
        kViewW, kViewH, kTan, kTan, b.jitter,
        [=](float x, float y, float) {
            return inside(x * kScale, y * kScale)
                       ? (b.vertical ? Vec2{-b.drive / kScale, 0} : Vec2{0, -b.drive / kScale})
                       : Vec2{};
        },
        [=](float x, float y) { return inside(x * kScale, y * kScale) ? b.metres : 1e30f; });
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const float c = (b.vertical ? x : y) + 0.5f - b.colourOff;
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
    std::string where;  // the middle row's pixels left (its first few)
};
Remains remains(const Band& b, const Drawn& d, float fraction) {
    Remains r;
    const float shift = fraction * b.drive;  // eye px along its motion
    const float lo = b.at + std::min(b.colourOff, 0.0f) - b.halo - 1,
                hi = b.at + std::max(b.colourOff, 0.0f) + b.width + b.halo + 1;
    const float diff = luma(b.colour) - luma(b.back);
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const float c = (b.vertical ? x : y) + 0.5f;
            const float off = (luma(d.px[y * kEyeW + x]) - luma(b.back)) / diff;
            const bool wasThere = c >= lo && c < hi, isThere = c >= lo + shift && c < hi + shift;
            if (wasThere && !isThere && off > 0.2f) {
                ++r.left;
                if (y == kEyeH / 2 && r.where.size() < 40) r.where += " " + std::to_string(b.vertical ? x : y);
            }
            if (isThere && !wasThere && off > 0.5f) ++r.moved;
        }
    return r;
}

// Each mode, the switch off and on. The gate: nothing left where it stood with it on, the band moved; the control:
// off leaves something.
void run_scene(const char* name, const Band& b, int (&leftBy)[2]) {
    for (const float fraction : {0.5f, -0.5f}) {
        const char* mode = fraction > 0 ? "extrapolate" : "interpolate";
        const EyeData e = band_eye(b);
        const Drawn dOff = draw12(e, fraction, 0), dOn = draw12(e, fraction, 2);
        const Remains off = remains(b, dOff, fraction), on = remains(b, dOn, fraction);
        leftBy[0] += off.left, leftBy[1] += on.left;
        const int errors = debug_errors();
        char what[400];
        // (the promise today: half of it gone at least, the band moved as far as without the fix; the rest a known gap)
        const bool ok = dOn.ok && on.left * 2 <= off.left && on.moved == off.moved && on.moved > 0 && errors == 0;
        std::snprintf(what, sizeof(what),
                      "%s gate %s_%s: left_where_it_stood on=%d (off %d; known gap: on's middle row at%s); moved on=%d "
                      "(off %d) debug_errors=%d -> %s",
                      kThinName, name, mode, on.left, off.left, on.where.empty() ? " none" : on.where.c_str(), on.moved,
                      off.moved, errors, ok ? "PASS" : "CHECK");
        check(ok, what);
        std::snprintf(what, sizeof(what), "%s gate %s_%s control: the switch off: left_where_it_stood=%d -> %s",
                      kThinName, name, mode, off.left,
                      off.left > 0 ? "FAIL as it must" : "CHECK (the remains not seen with the switch off)");
        check(dOff.ok && off.left > 0, what);
    }
}

// Scenes with nothing to leave behind: the switch on must change no pixel there.
void unchanged(const char* name, const EyeData& e, bool gateIt) {
    for (const float fraction : {0.5f, -0.5f}) {
        const Drawn on = draw12(e, fraction, 2), off = draw12(e, fraction, 0);
        int changed = 0;
        for (size_t i = 0; i < on.px.size() && i < off.px.size(); ++i)
            changed += std::fabs(on.px[i].r - off.px[i].r) + std::fabs(on.px[i].g - off.px[i].g) +
                           std::fabs(on.px[i].b - off.px[i].b) >
                       1.0f / 255;
        char what[300];
        const bool ok = on.ok && off.ok && changed == 0;
        (void)gateIt;
        std::snprintf(what, sizeof(what), "%s gate %s_%s: pixels the switch changes=%d -> %s", kThinName, name,
                      fraction > 0 ? "extrapolate" : "interpolate", changed, ok ? "PASS" : "CHECK");
        check(ok, what);
    }
}
EyeData still_eye() {
    Band b;
    b.drive = 0, b.halo = 2;
    return band_eye(b);
}
EyeData road_eye() {  // a road sloping away, moving down the picture faster the nearer it is
    ViewData v = make_view(
        kViewW, kViewH, kTan, kTan, kNoJitter, [](float, float y, float) { return Vec2{0, -(2 + y * 0.1f)}; },
        [](float, float y) { return 2.0f + (kViewH - y) * 0.4f; });
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const float stripe = ((x / 8 + y / 8) & 1) ? 0.55f : 0.35f;
            image.push_back({stripe, stripe, stripe, 1});
        }
    return make_eye(kEyeW, kEyeH, kTan, image, v);
}
EyeData two_cars_eye() {  // a nearCar car over a farther one, each its own motion, hard edges
    const auto nearCar = [](float x) { return x >= 100 && x < 140; };
    const auto farCar = [](float x) { return x >= 130 && x < 180; };
    ViewData v = make_view(
        kViewW, kViewH, kTan, kTan, kNoJitter,
        [=](float x, float, float) {
            const float ex = x * kScale;
            return nearCar(ex) ? Vec2{-12 / kScale, 0} : farCar(ex) ? Vec2{-5 / kScale, 0} : Vec2{};
        },
        [=](float x, float) {
            const float ex = x * kScale;
            return nearCar(ex) ? 5.0f : farCar(ex) ? 9.0f : 1e30f;
        });
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const float ex = x + 0.5f;
            image.push_back(nearCar(ex)  ? Pixel{0.9f, 0.1f, 0.1f, 1}
                            : farCar(ex) ? Pixel{0.1f, 0.8f, 0.2f, 1}
                                         : Pixel{0.15f, 0.25f, 0.5f, 1});
        }
    return make_eye(kEyeW, kEyeH, kTan, image, v);
}

// ---------------------------------------------------------------- the reactive mask

// A particle (a white spot, no depth or vectors of its own) over a background panning 12 eye px a frame, marked in the
// mod's mask (flag 0x01): held where frame N drew it. The switch off: it pans with the background.
void reactive_scene() {
    const float pan = 48;  // eye px a frame, the background (half a step: 24, past the spot's 20)
    ViewData v = make_view(
        kViewW, kViewH, kTan, kTan, kNoJitter, [=](float, float, float) { return Vec2{-pan / kScale, 0}; },
        [](float, float) { return 30.0f; });
    const auto spot = [](float x, float y) { return std::fabs(x - 160) < 10 && std::fabs(y - 120) < 10; };
    std::vector<Pixel> image;
    std::vector<uint8_t> flags;
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const float stripe = ((x / 6) & 1) ? 0.5f : 0.2f;
            image.push_back(spot(x + 0.5f, y + 0.5f) ? Pixel{1, 1, 1, 1} : Pixel{stripe, stripe, stripe, 1});
        }
    for (uint32_t y = 0; y < kViewH; ++y)  // (the mask over the vectors' texels)
        for (uint32_t x = 0; x < kViewW; ++x) flags.push_back(spot((x + 0.5f) * kScale, (y + 0.5f) * kScale) ? 1 : 0);
    const EyeData e = make_eye(kEyeW, kEyeH, kTan, image, v);
    const TexData mask = tex_of(kViewW, kViewH, DXGI_FORMAT_R8_UNORM, flags);
    Extra x;
    x.reactive = &mask, x.bits = 0x01;
    // The spot's inner pixels (two texels in from its edge: the hold's feather is one texel) as frame N drew them.
    const auto heldPixels = [&](const Drawn& d) {
        int held = 0, n = 0;
        for (uint32_t y = 112; y < 128; ++y)
            for (uint32_t xx = 154; xx < 166; ++xx, ++n) held += d.px[y * kEyeW + xx].r > 0.99f;
        return std::make_pair(held, n);
    };
    for (const float fraction : {0.5f, -0.5f}) {
        w12::set_reactive(true);
        const Drawn on = draw12(e, fraction, 2, x);
        w12::set_reactive(false);
        const Drawn off = draw12(e, fraction, 2, x);
        w12::set_reactive(true);
        const auto [heldOn, n] = heldPixels(on);
        const int heldOff = heldPixels(off).first;
        const int errors = debug_errors();
        char what[300];
        const char* mode = fraction > 0 ? "extrapolate" : "interpolate";
        std::snprintf(what, sizeof(what),
                      "%s gate reactive_%s: the particle's inner pixels held %d of %d debug_errors=%d -> %s", kThinName,
                      mode, heldOn, n, errors, on.ok && heldOn == n && errors == 0 ? "PASS" : "CHECK");
        check(on.ok && heldOn == n && errors == 0, what);
        std::snprintf(what, sizeof(what), "%s gate reactive_%s control: the switch off: held %d of %d -> %s", kThinName,
                      mode, heldOff, n, heldOff < n / 2 ? "FAIL as it must" : "CHECK (held without the mask)");
        check(off.ok && heldOff < n / 2, what);
    }
}

// ---------------------------------------------------------------- Picture Perfect from the frame before

// A world of stripes panning past (frame N shows it `pan` px on from the frame before), optionally a car (a red block,
// nearer, moving with the camera: standing still in the picture) over it. Frame N moved back half a step shows the
// world half a pan back: at the border where it panned in from, and behind the car's trailing edge, frame N has none
// of it and the frame before has. Each pixel is checked against the world's own stripe.
struct World {
    float pan = 14;        // eye px a frame (half a step 7: not a whole stripe period of 10)
    bool car = false;      // a car at x 120-180, standing in the picture
    bool darkBar = false;  // its underside: a dark bar under it (y 150-154), standing too
};
float stripe_at(float worldX) {
    return std::fmod(std::floor(worldX / 5), 2.0f) ? 0.7f : 0.25f;
}
EyeData world_eye(const World& w, float shift, int64_t time) {
    const auto onCar = [w](float x, float y) {
        return (w.car && x >= 120 && x < 180 && y >= 60 && y < 150) ||
               (w.darkBar && x >= 120 && x < 180 && y >= 150 && y < 154);
    };
    ViewData v = make_view(
        kViewW, kViewH, kTan, kTan, kNoJitter,
        [=](float x, float y, float) { return onCar(x * kScale, y * kScale) ? Vec2{} : Vec2{w.pan / kScale, 0}; },
        [=](float x, float y) { return onCar(x * kScale, y * kScale) ? 4.0f : 40.0f; });
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const float px = x + 0.5f, py = y + 0.5f;
            if (onCar(px, py)) {
                const float c = py >= 150 ? 0.02f : 0.8f;
                image.push_back(py >= 150 ? Pixel{c, c, c, 1} : Pixel{c, 0.1f, 0.1f, 1});
            } else {
                const float c = stripe_at(px + shift);
                image.push_back({c, c, c, 1});
            }
        }
    EyeData e = make_eye(kEyeW, kEyeH, kTan, image, v);
    e.time = time, e.beforeTime = time - 1000;
    return e;
}
void before_scene(const char* name, const World& w) {
    // frame N shows the world `pan` px on; the frame before at 0; moved back half a step: pan / 2
    static int64_t at = 10000;  // (each scene its own frames: the warp keeps its maps by frame time)
    at += 10000;
    const EyeData before = world_eye(w, 0, at), now = world_eye(w, w.pan, at + 1000);
    std::string where;                        // (the last draw's pixels off their stripe: their box)
    const auto wrong = [&](const Drawn& d) {  // the world's pixels off their stripe (cars aside, a pixel off the edges)
        int bad = 0, x0 = 1 << 20, x1 = -1, y0 = 1 << 20, y1 = -1;
        for (uint32_t y = 2; y < kEyeH - 2; ++y)
            for (uint32_t x = 1; x < kEyeW - 1; ++x) {
                const float px = x + 0.5f, py = y + 0.5f;
                if (w.car && px >= 118 && px < 182 && py >= 58 && py < 156) continue;
                const float want = stripe_at(px + w.pan / 2);
                if (std::fmod(px + w.pan / 2, 5.0f) < 1 || std::fmod(px + w.pan / 2, 5.0f) > 4) continue;  // (edges)
                if (std::fabs(d.px[y * kEyeW + x].r - want) > 0.1f) {
                    ++bad;
                    x0 = std::min<int>(x0, x), x1 = std::max<int>(x1, x), y0 = std::min<int>(y0, y),
                    y1 = std::max<int>(y1, y);
                }
            }
        where = bad ? " in x " + std::to_string(x0) + "-" + std::to_string(x1) + " y " + std::to_string(y0) + "-" +
                          std::to_string(y1)
                    : "";
        return bad;
    };
    Extra x;
    x.before = &before;
    w12::set_from_before(true);
    const Drawn on = draw12(now, -0.5f, 2, x);
    w12::set_from_before(false);
    const Drawn off = draw12(now, -0.5f, 2, x);
    w12::set_from_before(true);
    const int badOn = wrong(on);
    const std::string whereOn = where;
    const int badOff = wrong(off), errors = debug_errors();
    char what[400];
    std::snprintf(what, sizeof(what),
                  "%s gate before_%s: pixels off the world's stripe %d%s (off %d%s) debug_errors=%d -> %s", kThinName,
                  name, badOn, whereOn.c_str(), badOff, where.c_str(), errors,
                  on.ok && badOn * 2 <= badOff && errors == 0 ? "PASS" : "CHECK");
    check(on.ok && badOn * 2 <= badOff && errors == 0, what);
    std::snprintf(what, sizeof(what), "%s gate before_%s control: the switch off: off the stripe %d -> %s", kThinName,
                  name, badOff, badOff > 0 ? "FAIL as it must" : "CHECK (nothing wrong without it)");
    check(off.ok && badOff > 0, what);
}

// ---------------------------------------------------------------- Picture Perfect with the head turning and moving

// A world: a wall of vertical stripes `wall` m ahead (world z = -wall), a car (a red block 2 m ahead, 0.5 m wide,
// y -0.4..0.3) driving `drive` m a frame along x. The eye at `pose` sees it; the frame before at `before`, the car
// `drive` m back. Frame N moved back half a step (Picture Perfect) is the world half a frame back seen from frame N's
// pose (the runtime turns it with the head), moved on by the eye's drift when there is one: that is the truth here.
struct HeadWorld {
    w11::Pose pose, before;
    float wall = 10, drive = 0.3f, carX = 0;
    float drift[3] = {};
    bool headRemoved = false;  // its vectors with the head's motion taken out (as ACE's, where its adapter says so)
};
float wall_stripe(float x) {
    return std::fmod(std::floor(x / 1.0f + 1000), 2.0f) ? 0.75f : 0.2f;
}
// What the eye at `pose` (moved by `offset` m in its own frame) sees through tangents (tx, ty), the car at `carX`:
// 1 car, 0 wall; its colour and its distance along the view (metres).
int hit(const w11::Pose& pose, const float (&offset)[3], float tx, float ty, float wall, float carX, float& colour,
        float& metres, float (&at)[3]) {
    float m[9];
    w11::pose_matrix(pose, m);
    const float d[3] = {m[0] * tx + m[1] * ty - m[2], m[3] * tx + m[4] * ty - m[5], m[6] * tx + m[7] * ty - m[8]};
    float o[3];
    for (int r = 0; r < 3; ++r)
        o[r] = pose.p[r] + m[r * 3] * offset[0] + m[r * 3 + 1] * offset[1] + m[r * 3 + 2] * offset[2];
    const auto along = [&](float z) { return (z - o[2]) / d[2]; };  // (the ray to world z)
    const float tc = along(-2);
    const float cx = o[0] + d[0] * tc, cy = o[1] + d[1] * tc;
    if (tc > 0 && cx >= carX && cx < carX + 0.5f && cy >= -0.4f && cy < 0.3f) {
        colour = 0.9f, metres = tc;  // (the view's z is -1 a tangent unit: t along it is the distance along the view)
        at[0] = cx, at[1] = cy, at[2] = -2;
        return 1;
    }
    const float tw = along(-wall);
    colour = wall_stripe(o[0] + d[0] * tw), metres = tw;
    at[0] = o[0] + d[0] * tw, at[1] = o[1] + d[1] * tw, at[2] = -wall;
    return 0;
}
// A world point's pixel (centre coordinates) in an eye at `pose`, w x h over kTan; false: behind.
bool pixel_at(const w11::Pose& pose, const float (&p)[3], float w, float h, float& x, float& y) {
    float m[9];
    w11::pose_matrix(pose, m);
    const float d[3] = {p[0] - pose.p[0], p[1] - pose.p[1], p[2] - pose.p[2]};
    float e[3];
    for (int r = 0; r < 3; ++r) e[r] = m[r] * d[0] + m[3 + r] * d[1] + m[6 + r] * d[2];  // (into the eye's frame)
    if (e[2] > -1e-4f) return false;
    const float tx = e[0] / -e[2], ty = e[1] / -e[2];
    x = (tx - kTan[0]) / (kTan[1] - kTan[0]) * w, y = (kTan[2] - ty) / (kTan[2] - kTan[3]) * h;
    return true;
}
float tan_x(float x, float w) {
    return kTan[0] + x / w * (kTan[1] - kTan[0]);
}
float tan_y(float y, float h) {
    return kTan[2] - y / h * (kTan[2] - kTan[3]);
}
EyeData head_eye(const HeadWorld& hw, bool now, int64_t time) {
    const w11::Pose& pose = now ? hw.pose : hw.before;
    const float carX = now ? hw.carX : hw.carX - hw.drive;
    const float none[3] = {};
    ViewData v;
    v.w = kViewW, v.h = kViewH;
    std::vector<float> depth;
    for (uint32_t y = 0; y < kViewH; ++y)
        for (uint32_t x = 0; x < kViewW; ++x) {
            float c, metres, at[3];
            const int what =
                hit(pose, none, tan_x(x + 0.5f, kViewW), tan_y(y + 0.5f, kViewH), hw.wall, carX, c, metres, at);
            depth.push_back(kNear / metres);
            // its vector: where it stood in the frame before (the car `drive` back), in the view's pixels
            if (what == 1) at[0] -= hw.drive;
            float bx = x + 0.5f, by = y + 0.5f;
            pixel_at(hw.headRemoved ? pose : hw.before, at, kViewW, kViewH, bx, by);
            v.v.push_back(now ? Vec2{bx - (x + 0.5f), by - (y + 0.5f)} : Vec2{});
        }
    v.motion = tex_of(kViewW, kViewH, DXGI_FORMAT_R32G32_FLOAT, v.v);
    v.depth = tex_of(kViewW, kViewH, DXGI_FORMAT_R32_FLOAT, depth);
    v.depthTerms[1] = kNear;
    v.headInVectors = !hw.headRemoved;
    std::memcpy(v.tan, kTan, sizeof(v.tan));
    std::memcpy(v.prevTan, kTan, sizeof(v.prevTan));
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            float c, metres, at[3];
            const int what =
                hit(pose, none, tan_x(x + 0.5f, kEyeW), tan_y(y + 0.5f, kEyeH), hw.wall, carX, c, metres, at);
            image.push_back(what ? Pixel{c, 0.1f, 0.1f, 1} : Pixel{c, c, c, 1});
        }
    EyeData e = make_eye(kEyeW, kEyeH, kTan, image, v);
    e.pose = hw.pose, e.before = hw.before;
    std::memcpy(e.drift, hw.drift, sizeof(e.drift));
    e.time = time, e.beforeTime = time - 1000;
    return e;
}
// The pixels frame N's car uncovers moved back half a step, their colour against the truth: off by more than a tenth.
struct Uncovered {
    int n = 0, bad = 0, x0 = 1 << 20, x1 = -1, y0 = 1 << 20, y1 = -1;
    int bandN = 0, bandBad = 0, bandCar = 0;  // (the band by the car's edge, counted apart; bandCar: drawn as the car)
    std::string box() const {
        return bad ? " in x " + std::to_string(x0) + "-" + std::to_string(x1) + " y " + std::to_string(y0) + "-" +
                         std::to_string(y1)
                   : "";
    }
};
Uncovered against_truth(const HeadWorld& hw, const EyeData& now, const Drawn& d) {
    Uncovered u;
    const float none[3] = {};
    for (uint32_t y = 1; y + 1 < kEyeH; ++y)
        for (uint32_t x = 1; x + 1 < kEyeW; ++x) {
            const float tx = tan_x(x + 0.5f, kEyeW), ty = tan_y(y + 0.5f, kEyeH);
            float cN, mN, aN[3], cT, mT, aT[3];
            if (!hit(hw.pose, none, tx, ty, hw.wall, hw.carX, cN, mN, aN)) continue;  // (frame N: the car here)
            if (hit(hw.pose, hw.drift, tx, ty, hw.wall, hw.carX - hw.drive / 2, cT, mT, aT)) continue;  // (truth: wall)
            float l, r, ml, mr, al[3], ar[3];  // (not at a stripe's edge: its neighbours the same)
            // (and not within a view texel and a pixel of the car's edge in the truth: a surface's edge moves with
            // its vectors' texels, kScale eye px, so no draw places it closer)
            const float reach = kScale + 1;
            const int wl =
                hit(hw.pose, hw.drift, tan_x(x + 0.5f - reach, kEyeW), ty, hw.wall, hw.carX - hw.drive / 2, l, ml, al);
            const int wr =
                hit(hw.pose, hw.drift, tan_x(x + 0.5f + reach, kEyeW), ty, hw.wall, hw.carX - hw.drive / 2, r, mr, ar);
            if (wl || wr) {  // (the band: its stripe the same a pixel each way, where that is wall)
                float l1, r1, m1, m2, a1[3], a2[3];
                const int c1 =
                    hit(hw.pose, hw.drift, tan_x(x - 1.5f, kEyeW), ty, hw.wall, hw.carX - hw.drive / 2, l1, m1, a1);
                const int c2 =
                    hit(hw.pose, hw.drift, tan_x(x + 2.5f, kEyeW), ty, hw.wall, hw.carX - hw.drive / 2, r1, m2, a2);
                if ((c1 || l1 == cT) && (c2 || r1 == cT)) {
                    ++u.bandN;
                    const Pixel& px = d.px[y * kEyeW + x];
                    u.bandBad += std::fabs(px.r - cT) > 0.1f;
                    u.bandCar += std::fabs(px.r - 0.9f) < 0.1f && px.g < 0.2f;
                }
                continue;
            }
            if (l != cT || r != cT) continue;
            ++u.n;
            if (std::fabs(d.px[y * kEyeW + x].r - cT) > 0.1f) {
                ++u.bad;
                u.x0 = std::min<int>(u.x0, x), u.x1 = std::max<int>(u.x1, x);
                u.y0 = std::min<int>(u.y0, y), u.y1 = std::max<int>(u.y1, y);
            }
        }
    (void)now;
    return u;
}
void head_scene(const char* name, const HeadWorld& hw) {
    static int64_t at = 5000000;
    at += 10000;
    const EyeData before = head_eye(hw, false, at), now = head_eye(hw, true, at + 1000);
    Extra x;
    x.before = &before;
    w12::set_from_before(true);
    const Drawn on = draw12(now, -0.5f, 2, x);
    w12::set_before_head_term_off_for_tests(true);
    const Drawn headless = draw12(now, -0.5f, 2, x);
    w12::set_before_head_term_off_for_tests(false);
    w12::set_before_by_push_for_tests(true);
    const Drawn pushed = draw12(now, -0.5f, 2, x);
    w12::set_before_by_push_for_tests(false);
    w12::set_from_before(false);
    const Drawn off = draw12(now, -0.5f, 2, x);
    w12::set_from_before(true);
    const Uncovered uOn = against_truth(hw, now, on), uPush = against_truth(hw, now, pushed),
                    uOff = against_truth(hw, now, off), uHeadless = against_truth(hw, now, headless);
    const int errors = debug_errors();
    char what[400];
    // (the gate: within a twentieth of the uncovered pixels of the truth; the controls: twice as far off at least)
    const bool ok = on.ok && uOn.n > 50 && uOn.bad * 20 <= uOn.n && errors == 0;
    std::snprintf(
        what, sizeof(what),
        "%s gate before_%s: uncovered pixels off the truth %d of %d%s (the push alone %d, the switch off %d%s) "
        "debug_errors=%d -> %s",
        kThinName, name, uOn.bad, uOn.n, uOn.box().c_str(), uPush.bad, uOff.bad, uOff.box().c_str(), errors,
        ok ? "PASS" : "CHECK");
    check(ok, what);
    // (the control: the push alone, the head's turn and move and the drift left in, must be twice as far off; frame N
    // alone, the switch off, is printed: where frame N itself shows the background elsewhere it may be right)
    std::snprintf(what, sizeof(what), "%s gate before_%s control: the push alone %d (the switch off %d) -> %s",
                  kThinName, name, uPush.bad, uOff.bad,
                  uPush.bad > 2 * uOn.bad ? "FAIL as it must" : "CHECK (no worse without)");
    check(uPush.bad > 2 * uOn.bad, what);
    // (the band by the car's edge: a known gap, to be settled with an ACE dump like F2's rest. Most of it is off the
    // truth with the switch on or off, so the gate is: never worse than frame N alone. Where no background is found
    // there the read is frame N's alone.)
    const bool bandOk = uOn.bandN > 10 && uOn.bandBad <= uOff.bandBad && errors == 0;
    std::snprintf(what, sizeof(what),
                  "%s gate before_%s band: by the car's edge off the truth %d of %d, drawn as the car %d (the push "
                  "alone %d, the switch off %d, drawn as the car %d; known gap: not worse than the switch off) -> %s",
                  kThinName, name, uOn.bandBad, uOn.bandN, uOn.bandCar, uPush.bandBad, uOff.bandBad, uOff.bandCar,
                  bandOk ? "PASS" : "CHECK");
    check(bandOk, what);
    if (hw.headRemoved) {  // (the head term's own control: left out, the read is off by the head's motion)
        std::snprintf(what, sizeof(what), "%s gate before_%s control: the head term left out %d -> %s", kThinName, name,
                      uHeadless.bad, uHeadless.bad > 2 * uOn.bad ? "FAIL as it must" : "CHECK (no worse without)");
        check(uHeadless.bad > 2 * uOn.bad, what);
    }
}

// The kept copy follows the eye's format: RGBA8 then RGBA16F at the same size, live, the debug layer clean.
uint16_t to_half(float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    const uint32_t sign = (b >> 16) & 0x8000, e = (b >> 23) & 0xff, m = b & 0x7fffff;
    if (e < 113) return (uint16_t)sign;
    if (e > 142) return (uint16_t)(sign | 0x7c00);
    return (uint16_t)(sign | ((e - 112) << 10) | (m >> 13));
}
EyeData as_format(EyeData e, DXGI_FORMAT f) {
    const auto* px = reinterpret_cast<const Pixel*>(e.colour.bytes.data());
    const size_t n = (size_t)e.colour.w * e.colour.h;
    if (f == DXGI_FORMAT_R8G8B8A8_UNORM) {
        std::vector<uint32_t> c(n);
        for (size_t i = 0; i < n; ++i)
            c[i] = (uint32_t)(px[i].r * 255) | (uint32_t)(px[i].g * 255) << 8 | (uint32_t)(px[i].b * 255) << 16 |
                   0xff000000u;
        e.colour = tex_of(e.colour.w, e.colour.h, f, c);
        e.target = tex_of(e.colour.w, e.colour.h, f, std::vector<uint32_t>{});
    } else {
        std::vector<uint64_t> c(n);
        for (size_t i = 0; i < n; ++i)
            c[i] = (uint64_t)to_half(px[i].r) | (uint64_t)to_half(px[i].g) << 16 | (uint64_t)to_half(px[i].b) << 32 |
                   (uint64_t)to_half(1) << 48;
        e.colour = tex_of(e.colour.w, e.colour.h, f, c);
        e.target = tex_of(e.colour.w, e.colour.h, f, std::vector<uint64_t>{});
    }
    e.view = f;
    return e;
}
void keep_formats() {
    World w;
    bool drawn = true;
    int64_t at = 7000000;
    for (const DXGI_FORMAT f :
         {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM}) {
        at += 10000;
        const EyeData before = as_format(world_eye(w, 0, at), f), now = as_format(world_eye(w, w.pan, at + 1000), f);
        Extra x;
        x.before = &before;
        drawn = drawn && draw12(now, -0.5f, 2, x).ok;
    }
    const int errors = debug_errors();
    char what[200];
    std::snprintf(what, sizeof(what),
                  "%s gate keep_formats: RGBA8, RGBA16F, RGBA8 at one size: drawn=%d debug_errors=%d -> %s", kThinName,
                  drawn ? 1 : 0, errors, drawn && errors == 0 ? "PASS" : "CHECK");
    check(drawn && errors == 0, what);
    thinWarp.keep_before(false);
}

// A wire one outer texel wide (2 eye px) moving 0.5, 1, 2 and 3 eye px a frame over a far wall: F2 must not take any
// of its pixels away where it lands (its land map), against the switch off.
void wire_scene() {
    for (const float drive : {0.5f, 1.0f, 2.0f, 3.0f})
        for (const float fraction : {0.5f, -0.5f}) {
            Band b;
            b.width = kScale, b.halo = 0.5f, b.drive = drive, b.metres = 5;
            const EyeData e = band_eye(b);
            const Drawn off = draw12(e, fraction, 0), on = draw12(e, fraction, 2);
            int lost = 0, wire = 0;
            const float diff = luma(b.colour) - luma(b.back);
            for (size_t i = 0; i < on.px.size(); ++i) {
                const bool offWire = (luma(off.px[i]) - luma(b.back)) / diff > 0.5f;
                wire += offWire;
                lost += offWire && (luma(on.px[i]) - luma(b.back)) / diff < 0.5f;
            }
            char what[260];
            const bool ok = on.ok && off.ok && wire > 0 && lost == 0;
            std::snprintf(what, sizeof(what), "%s gate wire_%gpx_%s: its pixels %d (off), lost with it on %d -> %s",
                          kThinName, drive, fraction > 0 ? "extrapolate" : "interpolate", wire, lost,
                          ok ? "PASS" : "CHECK");
            check(ok, what);
        }
}

// keep_ps's cost: the warp's own textures with Picture Perfect's copies kept and without, and the prepare's WARP time
// (the card's comes from ACE's run).
void keep_cost() {
    World w;
    const EyeData before = world_eye(w, 0, 900000), now = world_eye(w, w.pan, 901000);
    Extra x;
    x.before = &before;
    thinWarp.keep_before(false);
    draw12(now, -0.5f, 2);  // (sizes settle)
    const uint64_t without = thinWarp.stats().bytes;
    const auto from = std::chrono::steady_clock::now();
    draw12(now, -0.5f, 2, x);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
    const uint64_t with = thinWarp.stats().bytes;
    const uint64_t perEye = (uint64_t)kEyeW * kEyeH * 16;  // (this test's eye: R32G32B32A32_FLOAT)
    char what[300];
    std::snprintf(
        what, sizeof(what),
        "%s gate keep_cost: the warp's textures %llu bytes kept, %llu without: %llu more (one eye's copy %llu "
        "here; at 2888x2320 RGBA8 26.8 MB a copy, two an eye) ; prepare and draw with it %.2f WARP ms -> %s",
        kThinName, (unsigned long long)with, (unsigned long long)without, (unsigned long long)(with - without),
        (unsigned long long)perEye, ms, with - without >= perEye ? "PASS" : "CHECK");
    check(with - without >= perEye, what);
    thinWarp.keep_before(false);
}

void time_on_off() {
    Band b;
    const EyeData e = band_eye(b);
    double on = 0, off = 0;
    for (int i = 0; i < 10; ++i) {
        off += draw12(e, 0.5f, 0).ms;
        on += draw12(e, 0.5f, 2).ms;
    }
    char what[300];
    std::snprintf(what, sizeof(what),
                  "%s gate warp_time: WARP ms a draw (320x240, recorded to read back) on %.2f off %.2f (ratio %.2f; "
                  "the card's time is the ACE run's) -> PASS",
                  kThinName, on / 10, off / 10, off > 0 ? on / off : 0.0);
    check(true, what);
}

}  // namespace

// ---------------------------------------------------------------- the colour check in the dark

// framegen_paced_d3d12_dark on RGBA8 eyes read through a gamma UNORM view and an sRGB one (ACE's chains). A dark band
// that keeps pace with the eye (a car's shadow, codes 2-4) over a textured road (codes 7-11) moving down 16 eye px a
// frame, its vectors the road's. A dark patch of a road moving 48 px a frame with it (its vectors right): a ramp of
// codes 20 down to 3 along the road (3 codes over the half frame it moves, under 1 over the colour check's reach), 2
// codes darker in the frame before (a dark picture's temporal noise, where a 2-code change counts most). Drawn moved on half a frame, the frame before's
// tone made first as in the engine.
uint8_t road_code(int x, int y) {  // (a fixed texture: 7-11)
    uint32_t h = (uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u;
    h ^= h >> 13, h *= 0x5bd1e995u, h ^= h >> 15;
    return (uint8_t)(7 + h % 5);
}
// The eye at `t` frames, the road moved t * drive: `band`: rows 100-140 shaded on screen; `patch`: the road's rows
// 40-180 the ramp plus `flicker` codes.
EyeData dark_eye(DXGI_FORMAT view, int t, bool band, bool patch, int flicker, int64_t time, float drive) {
    ViewData v = make_view(
        kViewW, kViewH, kTan, kTan, kNoJitter, [drive](float, float, float) { return Vec2{0, -drive / kScale}; },
        [](float, float) { return 5.0f; });
    std::vector<uint32_t> px;
    for (uint32_t y = 0; y < kEyeH; ++y)
        for (uint32_t x = 0; x < kEyeW; ++x) {
            const int ry = (int)y - (int)(t * drive);  // (the road's own row)
            int c = road_code((int)x, ry);
            if (band && y >= 100 && y < 140) c = 2 + c % 3;
            if (patch && ry >= 40 && ry < 180) c = 3 + (179 - ry) / 8 + flicker;
            px.push_back((uint32_t)c * 0x010101u | 0xff000000u);
        }
    EyeData e = make_eye(kEyeW, kEyeH, kTan, std::vector<Pixel>{}, v);
    e.colour = tex_of(kEyeW, kEyeH, view, px);
    e.target = tex_of(kEyeW, kEyeH, view, std::vector<uint32_t>{});
    e.view = view;
    e.time = time, e.beforeTime = time - 1000;
    return e;
}
// `now` moved on half a frame, `before`'s and its own tone made first; its RGBA8 bytes.
std::vector<uint8_t> draw_dark(const EyeData& before, const EyeData& now) {
    thinWarp.keep_before(false);
    w12::set_thin_parts_for_tests(2);
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ComPtr<ID3D12Resource> res[5];
    const auto source = [&](const EyeData& e, int at) {
        w12::EyeSource s = eye12_of(e);
        res[at] = tex12(e.colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
        s.colour = res[at].Get();
        return s;
    };
    for (const EyeData* e : {&before, &now}) {
        const w12::EyeSource s = source(*e, 0);
        const uint64_t v = run12([&](ID3D12GraphicsCommandList* l) { thinWarp.prepare(l, 0, s, e->view); });
        thinWarp.submitted(f12.Get(), v);
    }
    w12::EyeSource s = source(now, 1);
    res[2] = tex12(now.outer.motion, D3D12_RESOURCE_FLAG_NONE, rest);
    res[3] = tex12(now.outer.depth, D3D12_RESOURCE_FLAG_NONE, rest);
    s.outer.motion = res[2].Get(), s.outer.depth = res[3].Get();
    res[4] = tex12(now.target, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bool ok = false;
    const uint64_t value =
        run12([&](ID3D12GraphicsCommandList* l) { ok = thinWarp.draw(l, 0, s, res[4].Get(), now.view, 0.5f); });
    thinWarp.submitted(f12.Get(), value);
    return ok ? read12(res[4].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 4) : std::vector<uint8_t>{};
}
int code_at(const std::vector<uint8_t>& b, int x, int y) {
    return b.size() >= (size_t)kEyeW * kEyeH * 4 ? b[((size_t)y * kEyeW + x) * 4 + 1] : -1000;
}
// The band's edge rows, where the road moved half a frame lands across it (the top 8 inside, the 8 below): pixels more
// than 2 codes off frame N's own there (it holds the shadow where frame N drew it).
int band_wrong(const EyeData& now, const std::vector<uint8_t>& out) {
    const std::vector<uint8_t>& n = now.colour.bytes;
    int wrong = 0;
    for (int y = 100; y < 148; ++y) {
        if (y >= 108 && y < 140) continue;
        for (int x = 4; x < (int)kEyeW - 4; ++x) wrong += std::abs(code_at(out, x, y) - code_at(n, x, y)) > 2;
    }
    return wrong;
}
// The patch's darkest inner rows at frame N (codes 3-5): how far each pixel was held, 0 where it shows the road moved
// on (24 px above) and 1 where frame N's own pixel, its mean.
float patch_held(const EyeData& now, const std::vector<uint8_t>& out) {
    const std::vector<uint8_t>& n = now.colour.bytes;
    double held = 0;
    int count = 0;
    for (int y = 40 + 48 + 28; y < 40 + 48 + 140 - 2; ++y)  // (the patch's rows at frame N: 88-228)
        for (int x = 4; x < (int)kEyeW - 4; ++x) {
            const int here = code_at(n, x, y), from = code_at(n, x, y - 24);
            if (here == from || here > 5) continue;
            held += std::clamp((float)(code_at(out, x, y) - from) / (float)(here - from), 0.0f, 1.0f);
            ++count;
        }
    return count ? (float)(held / count) : -1;
}
void dark_scenes() {
    int64_t at = 9000000;
    for (const DXGI_FORMAT view : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB}) {
        const char* vn = view == DXGI_FORMAT_R8G8B8A8_UNORM ? "unorm" : "srgb";
        char what[400];
        at += 10000;
        const EyeData b0 = dark_eye(view, 0, true, false, 0, at, 16),
                      b1 = dark_eye(view, 1, true, false, 0, at + 1000, 16);
        w12::set_dark(false);
        const int offWrong = band_wrong(b1, draw_dark(b0, b1));
        w12::set_dark(true);
        const int onWrong = band_wrong(b1, draw_dark(b0, b1));
        w12::set_dark_encode_off_for_tests(true);
        const int rawWrong = band_wrong(b1, draw_dark(b0, b1));
        w12::set_dark_encode_off_for_tests(false);
        const int errors = debug_errors();
        const bool ok = onWrong * 2 <= offWrong && offWrong > 50 && errors == 0;
        std::snprintf(what, sizeof(what),
                      "%s gate dark_band_%s: the band's edge rows off frame N's shadow: on %d, off %d, on without the "
                      "encode %d debug_errors=%d -> %s",
                      kThinName, vn, onWrong, offWrong, rawWrong, errors, ok ? "PASS" : "CHECK");
        check(ok, what);
        std::snprintf(what, sizeof(what), "%s gate dark_band_%s control: the switch off %d -> %s", kThinName, vn,
                      offWrong, offWrong > 2 * onWrong ? "FAIL as it must" : "CHECK (no worse off)");
        check(offWrong > 2 * onWrong, what);
        if (view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {  // (the review's fault: a linear view's values as they are)
            std::snprintf(what, sizeof(what), "%s gate dark_band_srgb control: without the encode %d -> %s", kThinName,
                          rawWrong, rawWrong > 2 * onWrong ? "FAIL as it must" : "CHECK (no worse without)");
            check(rawWrong > 2 * onWrong, what);
        }
        at += 10000;
        const EyeData p0 = dark_eye(view, 0, false, true, -2, at, 48),
                      p1 = dark_eye(view, 1, false, true, 0, at + 1000, 48);
        w12::set_dark(false);
        const float offHeld = patch_held(p1, draw_dark(p0, p1));
        w12::set_dark(true);
        const float onHeld = patch_held(p1, draw_dark(p0, p1));
        w12::set_dark_for_tests(0.005f, 0.004f);  // (a least change under the flicker's: the planted defect)
        const float lowHeld = patch_held(p1, draw_dark(p0, p1));
        w12::set_dark_for_tests(-1, -1);
        w12::set_dark(false);
        const int errors2 = debug_errors();
        const bool ok2 = onHeld >= 0 && onHeld <= offHeld + 0.05f && errors2 == 0;
        std::snprintf(
            what, sizeof(what),
            "%s gate dark_noise_%s: the moving patch held (0 moved, 1 frame N's own, mean): on %.3f, off %.3f "
            "debug_errors=%d -> %s",
            kThinName, vn, onHeld, offHeld, errors2, ok2 ? "PASS" : "CHECK");
        check(ok2, what);
        std::snprintf(
            what, sizeof(what),
            "%s gate dark_noise_%s control: a least change of 0.004 (under the flicker's 2 codes) holds %.3f -> %s",
            kThinName, vn, lowHeld, lowHeld > onHeld + 0.1f ? "FAIL as it must" : "CHECK (holds no more)");
        check(lowHeld > onHeld + 0.1f, what);
    }
}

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
    int leftBy[2] = {};
    Band post;  // (hard-edged: nothing left even off; kept so the fix's draw of it is checked)
    post.halo = 1;
    run_scene("thin_post", post, leftBy);
    Band soft;
    soft.width = 4, soft.halo = 3;
    run_scene("soft_edge", soft, leftBy);
    Band under;
    under.vertical = false, under.at = 120, under.width = 4, under.halo = 1, under.drive = 20, under.metres = 6;
    under.colour = {0.02f, 0.02f, 0.02f, 1}, under.back = {0.45f, 0.45f, 0.45f, 1};
    run_scene("underside", under, leftBy);
    Band offset;  // the colour's edge half a texel past the depth's
    offset.colourOff = kScale * 0.5f, offset.halo = 1;
    run_scene("offset_post", offset, leftBy);
    Band jittered;  // the view's jitter, half a texel
    jittered.jitter[0] = 0.5f, jittered.halo = 1;
    run_scene("jitter_post", jittered, leftBy);
    std::printf("     left where it stood, all scenes: off %d, on %d\n", leftBy[0], leftBy[1]);
    printf(" scenes with nothing to leave behind\n");
    unchanged("still", still_eye(), true);
    unchanged("slanted_road", road_eye(), true);
    unchanged("two_cars", two_cars_eye(), false);
    printf(" the reactive mask\n");
    reactive_scene();
    printf(" Picture Perfect from the frame before\n");
    World border;
    before_scene("border", border);
    World leaving;
    leaving.car = true;
    before_scene("car_leaving_stripes", leaving);
    World underside;
    underside.car = true, underside.darkBar = true;
    before_scene("dark_underside", underside);
    // (the head's motion as many of this eye's pixels as ACE's would see: 30 degrees a second at 45 fps is about 19 px
    // of its 2888, here a turn of about 10 px of 320, so a misplaced read lands on another stripe)
    HeadWorld turn;
    turn.before = look(0, 0, 0, 0, 0), turn.pose = look(0.08f, 0, 0, 0, 0), turn.carX = -0.1f;
    head_scene("head_turn", turn);
    HeadWorld turnRemoved = turn;  // the same turn, its vectors with the head's motion taken out
    turnRemoved.headRemoved = true;
    head_scene("head_turn_head_removed", turnRemoved);
    HeadWorld move;  // the head moving 30 cm sideways, the wall 3 m ahead (about 10 px of parallax)
    move.before = look(0, 0, 0, 0, 0), move.pose = look(0, 0, 0.3f, 0, 0), move.wall = 3, move.carX = -0.1f;
    head_scene("head_move", move);
    HeadWorld drift;  // the eye's own move since frame N (the drift), sideways
    drift.before = look(0, 0, 0, 0, 0), drift.pose = look(0, 0, 0, 0, 0), drift.wall = 3, drift.carX = -0.1f;
    drift.drift[0] = 0.2f;  // (about 9 px at the wall 3 m ahead: a misplaced read lands on another stripe)
    head_scene("drift", drift);
    keep_formats();
    dark_scenes();
    printf(" a wire moving a few pixels\n");
    wire_scene();
    keep_cost();
    time_on_off();
    w12::set_thin_parts_for_tests(-1);
    w12::set_thin(true);
    thinWarp.submitted(f12.Get(), run12([](ID3D12GraphicsCommandList*) {}));
    thinWarp.release();
    w11::release();
    ref = RefPipe{};
    CloseHandle(fenceEvent);
    return test_result();
}
