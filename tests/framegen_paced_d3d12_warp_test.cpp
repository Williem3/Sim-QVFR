// Offline check of the D3D12 paced frame generator's warp (layer/framegen_paced_d3d12/warp.h) against the D3D11 one
// (layer/framegen_paced/warp.h), on WARP devices with the D3D12 debug layer on. Every scene of
// tests/framegen_paced_warp_test.cpp (which checks the D3D11 warp against the math on the CPU) is drawn by both with the
// same inputs, in the same order (the tone of the frames before is each one's own history):
// - the picture: within kPictureLimit of the D3D11 one in every channel (an 8-bit image: 1 of 255; a float image of
//   pixel places: as many pixels);
// - the push maps within kPushLimitPx, the landing maps equal: the D3D12 warp's own maps against the same passes run
//   on D3D11 from the shared constants (the D3D11 warp keeps its maps to itself; its picture checks the constants);
// - no debug layer error.
// Controls that must fail: the jitter's sign turned, the focus vectors dropped, the previous focus tangents replaced by
// this frame's, the landing map read without its barrier after land_cs (debug layer). The optical flow is stage 3's: its
// scene is left out. Then the lease's pick of a free ring entry, which needs no device.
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
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "engine/multiview/framegen_lease.h"
#include "framegen_paced_d3d12_warp_both.h"
#include "test_util.h"

namespace {

w12::Warp warp;  // the gates' D3D12 warp, through every scene in turn as the D3D11 one goes

// ---------------------------------------------------------------- the scenes (framegen_paced_warp_test's)

EyeData head_motion_eye(bool headIn) {
    const Pose before = look(0.10f, -0.05f, 0.02f, 1.20f, 0.30f), now = look(0.13f, -0.04f, 0.03f, 1.205f, 0.28f);
    const float jitter[2] = {0.3f, -0.4f};
    const uint32_t w = 80, h = 60;
    auto metres = [](float x, float y) { return y > 40 ? 0.7f : y < 10 ? 1e30f : 8 + 0.2f * x; };
    auto motion = [&](float x, float y, float z) { return projected(now, before, kTan, kTan, w, h, x, y, z); };
    EyeData e = make_eye(160, 120, kTan, places(160, 120), make_view(w, h, kTan, kTan, jitter, motion, metres));
    e.pose = now;
    e.before = before;
    e.outer.headInVectors = headIn;
    return e;
}
void head_motion() {
    printf(" the head's motion\n");
    scene.push_back(both(warp, 0, head_motion_eye(true), 0.5f));
    scene.push_back(both(warp, 0, head_motion_eye(false), 0.5f));
    gate("head_motion");
}

EyeData turned_focus_eye(bool driving) {
    const uint32_t w = 240, h = 160, fw = 96, fh = 96;
    const Pose before = look(0.02f, 0.01f, 0, 1.2f, 0), now = look(0.05f, -0.01f, 0.006f, 1.2f, -0.01f);
    const Pose was = look(0.15f, -0.08f, 0, 0, 0), is = look(0.18f, -0.05f, 0, 0, 0);
    const float tan[4] = {-0.3f, 0.3f, 0.3f, -0.3f}, wasTan[4] = {-0.32f, 0.28f, 0.3f, -0.3f};
    auto seen = [](const Pose& eye, const Pose& in) {
        float a[9], v[9];
        w11::pose_matrix(eye, a);
        w11::pose_matrix(in, v);
        std::array<float, 9> m{};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                for (int k = 0; k < 3; ++k) m[r * 3 + c] += a[r * 3 + k] * v[k * 3 + c];
        return m;
    };
    const auto nowView = seen(now, is), beforeView = seen(before, was);
    auto motion = [&](float x, float y, float metres) {
        const float d[3] = {(tan[0] + x / fw * (tan[1] - tan[0])) * metres,
                            (tan[2] - y / fh * (tan[2] - tan[3])) * metres, -metres};
        float at[3], v[3] = {};
        for (int r = 0; r < 3; ++r)
            at[r] =
                nowView[r * 3] * d[0] + nowView[r * 3 + 1] * d[1] + nowView[r * 3 + 2] * d[2] + now.p[r] - before.p[r];
        for (int c = 0; c < 3; ++c)
            for (int r = 0; r < 3; ++r) v[c] += beforeView[r * 3 + c] * at[r];
        const Vec2 f{(v[0] / -v[2] - wasTan[0]) / (wasTan[1] - wasTan[0]) * fw - x,
                     (wasTan[2] - v[1] / -v[2]) / (wasTan[2] - wasTan[3]) * fh - y};
        return driving ? Vec2{f.x - 12, f.y} : f;
    };
    auto metres = [](float, float) { return 3.0f; };
    ViewData focus = make_view(fw, fh, tan, wasTan, kNoJitter, motion, metres);
    float inEye[9], inEyeBefore[9];
    w11::pose_matrix(is, inEye);
    w11::pose_matrix(was, inEyeBefore);
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) {
            focus.turn[r * 3 + c] = inEye[c * 3 + r];
            focus.prevTurn[r * 3 + c] = inEyeBefore[c * 3 + r];
        }
    const ViewData outer = make_view(
        80, 54, kTan, kTan, kNoJitter,
        [&](float x, float y, float z) { return projected(now, before, kTan, kTan, 80, 54, x, y, z); }, metres);
    EyeData e = make_eye(w, h, kTan, places(w, h), outer);
    e.focus = focus;
    e.hasFocus = true;
    e.pose = now;
    e.before = before;
    return e;
}
void turned_focus() {
    printf(" a focus view turned against the eye\n");
    scene.push_back(both(warp, 0, turned_focus_eye(false), 0.5f));
    scene.push_back(both(warp, 0, turned_focus_eye(true), 0.5f));
    scene.push_back(both(warp, 0, turned_focus_eye(true), -0.5f));  // Picture Perfect: moved back
    gate("turned_focus");
}

void eye_drift() {
    printf(" the eye's own move\n");
    const uint32_t w = 160, h = 120;
    auto still = [](float, float, float) { return Vec2{}; };
    const float drift[3] = {0.004f, -0.003f, -0.006f};
    for (const float metres : {0.7f, 40.0f}) {
        EyeData e = make_eye(w, h, kTan, places(w, h),
                             make_view(80, 60, kTan, kTan, kNoJitter, still, [=](float, float) { return metres; }));
        std::memcpy(e.drift, drift, sizeof(drift));
        scene.push_back(both(warp, 0, e, 0.5f));
        e.drift[0] = e.drift[1] = e.drift[2] = 0;
        scene.push_back(both(warp, 0, e, 0.5f));
    }
    gate("eye_drift");
}

EyeData against_cpu_eye() {
    const uint32_t w = 192, h = 128, vw = 96, vh = 80;
    const float jitter[2] = {0.25f, -0.125f};
    auto motion = [](float x, float y, float) {
        return Vec2{-7 + 3 * std::sin(x / 14), 4 + 2.5f * std::cos(y / 11 + x / 30)};
    };
    return make_eye(w, h, kTan, places(w, h),
                    make_view(vw, vh, kTan, kTan, jitter, motion, [](float, float) { return 12.0f; }));
}
void against_cpu(float fraction, const char* name) {
    printf(" moved by %.2f of the vectors\n", fraction);
    scene.push_back(both(warp, 0, against_cpu_eye(), fraction));
    gate(name);
}

void vector_unit() {
    printf(" vectors in other pixels than their texels\n");
    const uint32_t w = 192, h = 128;
    auto motion = [](float x, float y, float) { return Vec2{-6 + 2 * std::sin(x / 14), 3 + std::cos(y / 11)}; };
    auto metres = [](float, float) { return 12.0f; };
    scene.push_back(both(
        warp, 0, make_eye(w, h, kTan, places(w, h), make_view(96, 80, kTan, kTan, kNoJitter, motion, metres)), 0.5f));
    EyeData half = make_eye(w, h, kTan, places(w, h),
                            make_view(
                                96, 80, kTan, kTan, kNoJitter,
                                [&](float x, float y, float z) {
                                    const Vec2 v = motion(x, y, z);
                                    return Vec2{v.x * 2, v.y * 4};
                                },
                                metres));
    half.outer.unit[0] = 0.5f;
    half.outer.unit[1] = 0.25f;
    scene.push_back(both(warp, 0, half, 0.5f));
    gate("vector_unit");
}

void corner() {
    printf(" an eye in a part of its image\n");
    const uint32_t w = 96, h = 64, tw = 2 * w + 16, th = h + 24;
    auto motion = [](float x, float, float) { return Vec2{-9 + std::sin(x / 9), 2}; };
    const ViewData v = make_view(48, 32, kTan, kTan, kNoJitter, motion, [](float, float) { return 9.0f; });
    const std::vector<Pixel> image = places(w, h);
    scene.push_back(both(warp, 0, make_eye(w, h, kTan, image, v), 0.5f));
    for (const uint32_t slice : {0u, 1u}) {
        EyeData e = make_eye(w, h, kTan, image, v);
        e.x = w + 8;
        e.y = 12;
        e.slice = slice;
        std::vector<Pixel> colour((size_t)tw * th * 2, Pixel{-9, -9, -9, 1});
        for (uint32_t k = 0; k < 2; ++k)
            if (k == slice) std::fill_n(colour.begin() + (size_t)k * tw * th, (size_t)tw * th, Pixel{-7, -7, -7, 1});
        for (uint32_t y = 0; y < h; ++y)
            std::copy_n(&image[(size_t)y * w], w, &colour[(size_t)slice * tw * th + (size_t)(y + e.y) * tw + e.x]);
        e.colour = tex_of(tw, th, DXGI_FORMAT_R32G32B32A32_FLOAT, colour, 2);
        e.target =
            tex_of(tw, th, DXGI_FORMAT_R32G32B32A32_FLOAT, std::vector<Pixel>((size_t)tw * th * 2, {5, 5, 5, 5}), 2);
        scene.push_back(both(warp, 0, e, 0.5f));
    }
    gate("corner");
}

EyeData box_eye() {
    const uint32_t w = 200, h = 100;
    auto inBox = [](float x, float y) { return x > 60 && x < 120 && y > 30 && y < 70; };
    const ViewData v = make_view(
        w, h, kTan, kTan, kNoJitter, [&](float x, float y, float) { return inBox(x, y) ? Vec2{-12, 0} : Vec2{}; },
        [&](float x, float y) { return inBox(x, y) ? 5.0f : 60.0f; });
    std::vector<Pixel> image = places(w, h);
    for (Pixel& p : image) p.b = inBox(p.r, p.g) ? 1.0f : 0.0f;
    return make_eye(w, h, kTan, image, v);
}
void box() {
    printf(" a moving box\n");
    scene.push_back(both(warp, 0, box_eye(), 0.5f));
    gate("box");
}

void outlines() {
    printf(" outlines in views of another size\n");
    const uint32_t w = 240, h = 160;
    struct Case {
        uint32_t vw, vh;
        Vec2 box, back;
    };
    for (const Case& k :
         {Case{240, 160, {24, 0}, {0, 0}}, Case{80, 53, {-24, 0}, {0, 0}}, Case{120, 80, {0, -20}, {0, 0}},
          Case{120, 80, {-30, 0}, {-10, 0}}, Case{120, 80, {10, 0}, {-16, 0}}}) {
        auto inBox = [](float x, float y) { return x > 90 && x < 150 && y > 50 && y < 110; };
        const float sx = (float)w / k.vw, sy = (float)h / k.vh;
        const ViewData v = make_view(
            k.vw, k.vh, kTan, kTan, kNoJitter,
            [&](float x, float y, float) {
                const Vec2 p = inBox(x * sx, y * sy) ? k.box : k.back;
                return Vec2{-p.x / sx, -p.y / sy};
            },
            [&](float x, float y) { return inBox(x * sx, y * sy) ? 5.0f : 60.0f; });
        std::vector<Pixel> image = places(w, h);
        for (Pixel& p : image) p.b = inBox(p.r, p.g) ? 1.0f : 0.0f;
        scene.push_back(both(warp, 0, make_eye(w, h, kTan, image, v), 0.5f));
    }
    gate("outlines");
}

void pole(int density) {
    printf(" a pole in the focus window, %d texel(s) of it per pixel\n", density);
    const uint32_t w = 320, h = 240;
    const float window[4] = {kTan[0] + (kTan[1] - kTan[0]) * 0.2f, kTan[0] + (kTan[1] - kTan[0]) * 0.8f,
                             kTan[2] - (kTan[2] - kTan[3]) * 0.2f, kTan[2] - (kTan[2] - kTan[3]) * 0.8f};
    const float drive = 14;
    auto inPole = [](float x, float y) { return std::fabs(x - 150 - y * 0.3f) < 4; };
    auto view = [&](uint32_t vw, uint32_t vh, const float (&tan)[4]) {
        const float kx = (tan[1] - tan[0]) / (kTan[1] - kTan[0]) * w / vw,
                    x0 = (tan[0] - kTan[0]) / (kTan[1] - kTan[0]) * w;
        const float ky = (tan[2] - tan[3]) / (kTan[2] - kTan[3]) * h / vh,
                    y0 = (kTan[2] - tan[2]) / (kTan[2] - kTan[3]) * h;
        return make_view(
            vw, vh, tan, tan, kNoJitter,
            [=](float x, float y, float) { return inPole(x0 + x * kx, y0 + y * ky) ? Vec2{-drive / kx, 0} : Vec2{}; },
            [=](float x, float y) { return inPole(x0 + x * kx, y0 + y * ky) ? 30.0f : 1e30f; });
    };
    std::vector<Pixel> image = places(w, h);
    for (Pixel& p : image) p.b = inPole(p.r, p.g) ? 1.0f : 0.0f;
    EyeData e = make_eye(w, h, kTan, image, view(40, 30, kTan));
    e.focus = view(192 * density, 144 * density, window);
    e.hasFocus = true;
    const uint64_t reduced = warp.stats().focusReduced;
    scene.push_back(both(warp, 0, e, 0.5f));
    check((warp.stats().focusReduced > reduced) == (density > 1), "focus read at the eye's density where it is denser");
    gate(density > 1 ? "pole_reduced" : "pole");
}

EyeData window_eye(int step) {
    const uint32_t w = 240, h = 160, fw = 120, fh = 90;
    const Pose before = look(0.02f, 0.01f, 0, 1.2f, 0), now = look(0.03f, 0.005f, 0.004f, 1.2f, -0.01f);
    const float was[4] = {-0.45f, 0.35f, 0.50f, -0.20f}, is[4] = {-0.35f, 0.45f, 0.42f, -0.28f},
                jitter[2] = {-0.2f, 0.4f};
    auto metres = [](float, float) { return 20.0f; };
    auto still = [&](const float (&tan)[4], const float (&prev)[4], float vw, float vh) {
        return
            [=, &tan, &prev](float x, float y, float z) { return projected(now, before, tan, prev, vw, vh, x, y, z); };
    };
    EyeData e =
        make_eye(w, h, kTan, places(w, h), make_view(80, 54, kTan, kTan, jitter, still(kTan, kTan, 80, 54), metres));
    const float perX = fw / (is[1] - is[0]) * (kTan[1] - kTan[0]) / w;
    auto driving = [&](float x, float y, float z) {
        const Vec2 f = still(is, was, fw, fh)(x, y, z);
        return Vec2{f.x - 10 * perX, f.y};
    };
    e.focus = step == 0 ? make_view(fw, fh, is, was, jitter, still(is, was, fw, fh), metres)
                        : make_view(fw, fh, is, was, jitter, driving, metres);
    e.hasFocus = step < 2;
    e.feather = 0.2f;
    e.pose = now;
    e.before = before;
    return e;
}
void window_moves() {
    printf(" the focus window\n");
    for (int step = 0; step < 3; ++step) scene.push_back(both(warp, 1, window_eye(step), 0.5f));
    for (int step = 0; step < 3; ++step) scene.push_back(both(warp, 1, window_eye(step), -0.5f));  // moved back
    gate("window_moves");
}

EyeData shadow_eye(int64_t time, int64_t beforeTime) {
    const uint32_t w = 160, h = 100;
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const float l = x >= 60 && x < 100 && y >= 30 && y < 70 ? 0.1f : 0.6f;
            image.push_back({l, l, l, 1});
        }
    EyeData e = make_eye(w, h, kTan, image,
                         make_view(
                             w, h, kTan, kTan, kNoJitter, [](float, float, float) { return Vec2{-16, 0}; },
                             [](float, float) { return 15.0f; }));
    e.time = time;
    e.beforeTime = beforeTime;
    return e;
}
void shadow() {
    printf(" what does not follow its vector\n");
    const uint64_t checked = warp.stats().checked;
    scene.push_back(both(warp, 0, shadow_eye(1000, 0), 0.5f));
    scene.push_back(both(warp, 0, shadow_eye(2000, 1000), 0.5f));
    scene.push_back(both(warp, 0, shadow_eye(4000, 3000), 0.5f));
    check(warp.stats().checked == checked + 1, "the frame before's tone used once, as on D3D11");
    gate("shadow");
}

void resources() {
    printf(" resources\n");
    std::vector<uint32_t> px(64 * 48);
    for (size_t i = 0; i < px.size(); ++i) px[i] = 0xFF000000u | (uint32_t)(i * 2654435761u >> 8);
    auto nothing = [](float, float, float) { return Vec2{}; };
    auto ten = [](float, float) { return 10.0f; };
    EyeData e = make_eye(64, 48, kTan, places(64, 48), make_view(32, 24, kTan, kTan, kNoJitter, nothing, ten));
    e.colour = tex_of(64, 48, DXGI_FORMAT_R8G8B8A8_TYPELESS, px);
    e.target = tex_of(64, 48, DXGI_FORMAT_R8G8B8A8_TYPELESS, std::vector<uint32_t>{});
    e.view = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    scene.push_back(both(warp, 0, e, 0.5f));
    const uint64_t bytes = warp.stats().bytes;
    // (D3D12 books small textures by 64 KB: a size past that, unlike the D3D11 test's 128 x 96)
    scene.push_back(both(
        warp, 0, make_eye(512, 384, kTan, places(512, 384), make_view(256, 192, kTan, kTan, kNoJitter, nothing, ten)),
        0.5f));
    check(warp.stats().bytes > bytes, "another size: more memory");
    scene.push_back(both(warp, 0, e, 0.5f));
    scene.push_back(both(warp, 0, e, 0.5f));
    check(warp.stats().bytes == bytes, "back to the first one: as much memory as before");
    gate("resources");

    EyeData noVectors = e;
    noVectors.outer.hasMotion = false;
    EyeData noView = e;
    noView.outer.tan[1] = noView.outer.tan[0];
    EyeData badFormat = e;
    badFormat.view = DXGI_FORMAT_R32G32_FLOAT;
    const Seen a = both(warp, 0, noVectors, 0.5f), b = both(warp, 0, noView, 0.5f), c = both(warp, 0, badFormat, 0.5f);
    const Seen d = both(warp, 0, e, 0.5f);
    char what[256];
    std::snprintf(what, sizeof(what),
                  "%s gate refusals: no_vectors=%d/%d no_view=%d/%d bad_format=%d/%d next=%d/%d debug_errors=%d -> %s",
                  kName, a.drawn11, a.drawn12, b.drawn11, b.drawn12, c.drawn11, c.drawn12, d.drawn11, d.drawn12,
                  a.debug + b.debug + c.debug + d.debug,
                  !a.drawn12 && !b.drawn12 && !c.drawn12 && !a.drawn11 && !b.drawn11 && !c.drawn11 && same(d) &&
                          a.debug + b.debug + c.debug == 0
                      ? "PASS"
                      : "CHECK (the D3D12 warp refuses other inputs than the D3D11 one, or the next draw differs)");
    check(!a.drawn12 && !b.drawn12 && !c.drawn12 && !a.drawn11 && !b.drawn11 && !c.drawn11 && same(d) &&
              a.debug + b.debug + c.debug == 0,
          what);
}

// ---------------------------------------------------------------- the rings under load

// The descriptor and constant rings (kTables tables) while draws are in flight: one list until they are full (refused,
// a passing cause), then a draw again once its list is done; then many lists sent without waiting, each ring slot
// written again only once our fence passed it. The last picture of each against the D3D11 warp's.
void rings_in_flight() {
    printf(" the rings while draws are in flight\n");
    const EyeData e = box_eye();
    ComPtr<ID3D11Texture2D> t11 = tex11(e.target, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    {
        w11::EyeSource a;
        a.colour = tex11(e.colour, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        a.w = e.w, a.h = e.h;
        std::memcpy(a.tan, e.tan, sizeof(a.tan));
        a.outer.motion = srv11(e.outer.motion);
        a.outer.depth = srv11(e.outer.depth);
        a.outer.w = e.outer.w, a.outer.h = e.outer.h;
        std::memcpy(a.outer.depthTerms, e.outer.depthTerms, sizeof(a.outer.depthTerms));
        std::memcpy(a.outer.tan, e.outer.tan, sizeof(a.outer.tan));
        std::memcpy(a.outer.prevTan, e.outer.prevTan, sizeof(a.outer.prevTan));
        w11::draw(c11.Get(), 0, a, t11.Get(), e.view, 0.5f);
    }
    const std::vector<uint8_t> want = read11(t11.Get(), 0, e.target.texelBytes);
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ComPtr<ID3D12Resource> colour = tex12(e.colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET),
                           motion = tex12(e.outer.motion, D3D12_RESOURCE_FLAG_NONE, rest),
                           depth = tex12(e.outer.depth, D3D12_RESOURCE_FLAG_NONE, rest),
                           target = tex12(e.target, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET);
    w12::EyeSource b = eye12_of(e);
    b.colour = colour.Get();
    b.outer.motion = motion.Get();
    b.outer.depth = depth.Get();
    w12::Warp w;

    // One list: draws until a ring is full.
    int inOneList = 0;
    w12::Failure refused = w12::Failure::None;
    const uint64_t value = run12([&](ID3D12GraphicsCommandList* l) {
        for (int i = 0; i < 1000; ++i) {
            if (!w.draw(l, 0, b, target.Get(), e.view, 0.5f)) {
                refused = w.last_failure();
                break;
            }
            ++inOneList;
        }
    });
    w.submitted(f12.Get(), value);
    const uint64_t full = w.stats().noDescriptors;
    bool again = false;
    w.submitted(f12.Get(),
                run12([&](ID3D12GraphicsCommandList* l) { again = w.draw(l, 0, b, target.Get(), e.view, 0.5f); }));
    const float first =
        differ(want, read12(target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, e.target.texelBytes), e.view);
    char what[400];
    std::snprintf(
        what, sizeof(what),
        "%s gate ring_full: draws_in_one_list=%d refused_as=%d ring_full=%llu drawn_once_done=%d picture=%.6g "
        "debug_errors=%d -> %s",
        kName, inOneList, (int)refused, (unsigned long long)full, again, first, debug_errors(),
        inOneList > 50 && refused == w12::Failure::Passing && full == 1 && again && first <= kPictureLimit
            ? "PASS"
            : "CHECK (a full ring not refused as a passing cause, or not free once its list was done)");
    check(inOneList > 50 && refused == w12::Failure::Passing && full == 1 && again && first <= kPictureLimit, what);

    // Lists sent one after another, none waited for (allocators reused only once done): every draw drawn.
    constexpr int kLists = 300, kAllocators = 8;
    ComPtr<ID3D12CommandAllocator> allocators[kAllocators];
    uint64_t allocatorValue[kAllocators] = {};
    ComPtr<ID3D12GraphicsCommandList> l;
    for (auto& a : allocators) d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&l));
    l->Close();
    int drawn = 0, ahead = 0;
    for (int i = 0; i < kLists; ++i) {
        const int k = i % kAllocators;
        if (f12->GetCompletedValue() < allocatorValue[k]) {
            f12->SetEventOnCompletion(allocatorValue[k], fenceEvent);
            WaitForSingleObject(fenceEvent, 30000);
        }
        ahead = std::max(ahead, (int)(fenceValue - f12->GetCompletedValue()));
        allocators[k]->Reset();
        l->Reset(allocators[k].Get(), nullptr);
        drawn += w.draw(l.Get(), 0, b, target.Get(), e.view, 0.5f);
        l->Close();
        ID3D12CommandList* lists[1] = {l.Get()};
        q12->ExecuteCommandLists(1, lists);
        q12->Signal(f12.Get(), ++fenceValue);
        allocatorValue[k] = fenceValue;
        w.submitted(f12.Get(), fenceValue);
    }
    w.submitted(f12.Get(), run12([](ID3D12GraphicsCommandList*) {}));
    const float last =
        differ(want, read12(target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, e.target.texelBytes), e.view);
    const int errors = debug_errors();
    std::snprintf(
        what, sizeof(what),
        "%s gate rings_in_flight: lists=%d drawn=%d most_lists_ahead=%d ring_full=%llu picture=%.6g "
        "debug_errors=%d -> %s",
        kName, kLists, drawn, ahead, (unsigned long long)(w.stats().noDescriptors - full), last, errors,
        drawn == kLists && last <= kPictureLimit && errors == 0
            ? "PASS"
            : "CHECK (a draw refused while the rings had room, or a slot written again before its list was done)");
    check(drawn == kLists && last <= kPictureLimit && errors == 0, what);
    w.release();
}

// ---------------------------------------------------------------- the controls

void controls() {
    printf(" controls (planted defects)\n");
    auto with = [](const w12::Faults& f, const std::function<void(w12::Warp&, std::vector<Seen>&)>& draws) {
        w12::Warp faulty;
        faulty.set_faults(f);
        std::vector<Seen> seen;
        draws(faulty, seen);
        {
            const uint64_t v = run12([](ID3D12GraphicsCommandList*) {});
            faulty.submitted(f12.Get(), v);
        }
        faulty.release();
        return seen;
    };
    w12::Faults f;
    f.jitterTurned = true;
    control("against_cpu_0_42", "the jitter's sign turned", with(f, [](w12::Warp& w, std::vector<Seen>& s) {
                s.push_back(both(w, 0, against_cpu_eye(), 0.42f));
                s.push_back(both(w, 0, head_motion_eye(true), 0.5f));
            }));
    f = {};
    f.focusDropped = true;
    control("window_moves", "the focus vectors dropped",
            with(f, [](w12::Warp& w, std::vector<Seen>& s) { s.push_back(both(w, 1, window_eye(1), 0.5f)); }));
    control("window_moves", "the focus vectors dropped, moved back (Picture Perfect)",
            with(f, [](w12::Warp& w, std::vector<Seen>& s) { s.push_back(both(w, 1, window_eye(1), -0.5f)); }));
    f = {};
    f.focusPrevIsNow = true;
    control("window_moves", "the previous focus tangents replaced by this frame's",
            with(f, [](w12::Warp& w, std::vector<Seen>& s) { s.push_back(both(w, 1, window_eye(0), 0.5f)); }));
    f = {};
    f.landBarrierLeftOut = true;
    control("box", "the landing map's barrier after land_cs left out", with(f, [](w12::Warp& w, std::vector<Seen>& s) {
                s.push_back(both(w, 0, box_eye(), 0.5f));
                s.push_back(both(w, 0, box_eye(), 0.5f));  // the next draw's barrier finds the map in another state
            }));
}

// ---------------------------------------------------------------- the lease

void lease() {
    printf(" the lease of the input rings\n");
    const bool none[3] = {false, false, false}, middle[3] = {false, true, false}, two[3] = {true, true, false},
               all[3] = {true, true, true};
    check(simqvfr::mv12::fg_free_entry(none, 3, 1) == 1, "nothing leased: the next entry, as before");
    check(simqvfr::mv12::fg_free_entry(middle, 3, 1) == 2, "the next leased: the one after it");
    check(simqvfr::mv12::fg_free_entry(two, 3, 0) == 2 && simqvfr::mv12::fg_free_entry(two, 3, 1) == 2,
          "two leased: the free one, wherever the ring stands");
    check(simqvfr::mv12::fg_free_entry(all, 3, 2) == -1, "all leased: none (nothing copied, counted)");
    ComPtr<ID3D12Resource> mine = buffer12(D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COMMON);
    check(simqvfr::mv12::framegen_lease(mine.Get(), f12.Get(), simqvfr::mv12::kFgLeaseHeld) ==
              simqvfr::mv12::FgLeaseResult::NotRing,
          "a texture that isn't a ring entry: not leased (the engine copies it itself)");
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
    std::printf("debug layer: %s\n", debug ? "on" : "not installed (the barrier control can't see)");
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12));
    d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f12));
    d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a12));
    d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a12.Get(), nullptr, IID_PPV_ARGS(&l12));
    l12->Close();
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto refs = [] {
        d12->AddRef();
        return d12->Release();
    };
    const ULONG before = refs();
    w12::set_thin(false);  // (framegen_paced_d3d12_thin's block off: the D3D11 warp's picture, compared below)
    w12::set_dark(false);  // (framegen_paced_d3d12_dark off: the D3D11 warp's colour check)
    check(warp.ready(d12.Get()), "the D3D12 warp's shaders and pipeline made");
    head_motion();
    turned_focus();
    eye_drift();
    against_cpu(0.42f, "against_cpu_0_42");
    against_cpu(-0.5f, "against_cpu_back");
    vector_unit();
    corner();
    box();
    outlines();
    pole(1);
    pole(2);
    window_moves();
    shadow();
    printf(" the optical flow: stage 3's, left out\n");
    resources();
    rings_in_flight();
    controls();
    lease();
    warp.submitted(f12.Get(), run12([](ID3D12GraphicsCommandList*) {}));
    warp.release();
    check(warp.stats().bytes == 0, "released: no textures left in the counter");
    const ULONG after = refs();
    std::printf("     D3D12 device references: %lu before, %lu after\n", before, after);
    check(after == before, "nothing of the warp's is left on the device");
    w11::release();
    ref = RefPipe{};
    CloseHandle(fenceEvent);
    return test_result();
}
