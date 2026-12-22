// Offline check of the paced frame generator's warp (layer/framegen_paced/warp.h) on a WARP device:
// - The math on the CPU: the views' mapping, the push and its limit, the head's motion taken out of a still world's
//   vectors (poses projected point by point), also in a focus view turned against the eye.
// - The shader against that math: made-up smooth vectors, an image whose colours are its pixels' places, so the output
//   says where each pixel came from.
// - Known motion: a box in front of a still background; a still world under a turning and moving head; a focus window
//   that moves with the gaze; focus's own vectors inside its window; a shadow that does not follow the road's vectors.
// - An eye in a corner of a slice of a larger image: the same picture there, nothing touched around it. Vectors that
//   count in other pixels than their textures' texels.
// - Another size, a still pixel bit for bit through the swapchain's sRGB format, bad inputs, the pipeline left as it
//   was, everything released.
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_warp_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#include "layer/framegen_paced/warp.h"
#include "test_util.h"

namespace {

using Microsoft::WRL::ComPtr;
using namespace simqvfr::layer::framegen_paced::warp;

ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;

struct Pixel {
    float r = 0, g = 0, b = 0, a = 1;
};

ComPtr<ID3D11Texture2D> make_texture(UINT w, UINT h, DXGI_FORMAT fmt, const void* texels, UINT texelBytes) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    const D3D11_SUBRESOURCE_DATA init{texels, w * texelBytes, 0};
    ComPtr<ID3D11Texture2D> t;
    g_dev->CreateTexture2D(&d, texels ? &init : nullptr, &t);
    return t;
}

template <class T>
std::vector<T> read_back(ID3D11Texture2D* t, UINT slice = 0) {
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.ArraySize = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> s;
    g_dev->CreateTexture2D(&d, nullptr, &s);
    g_ctx->CopySubresourceRegion(s.Get(), 0, 0, 0, 0, t, slice, nullptr);
    std::vector<T> px((size_t)d.Width * d.Height);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    for (UINT y = 0; y < d.Height; ++y)
        memcpy(&px[(size_t)y * d.Width], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, d.Width * sizeof(T));
    g_ctx->Unmap(s.Get(), 0);
    return px;
}

// A view's vectors (its pixels) and distances by texel; the functions get the texel's centre without the jitter.
struct ViewData {
    uint32_t w = 0, h = 0;
    std::vector<Vec2> v;
    std::vector<float> metres;
    ViewSource src;
};
constexpr float kNear = 0.015f;
ViewData make_view(uint32_t w, uint32_t h, const float (&tan)[4], const float (&prevTan)[4], const float (&jitter)[2],
                   const std::function<Vec2(float, float, float)>& motion,
                   const std::function<float(float, float)>& metres) {
    ViewData d;
    d.w = w;
    d.h = h;
    std::vector<float> depth;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const float px = x + 0.5f - jitter[0], py = y + 0.5f - jitter[1];
            const float z = metres(px, py);
            d.metres.push_back(z);
            depth.push_back(z < 1e29f ? kNear / z : 0);
            d.v.push_back(motion(px, py, z));
        }
    auto view = [](const ComPtr<ID3D11Texture2D>& t) {
        ComPtr<ID3D11ShaderResourceView> s;
        g_dev->CreateShaderResourceView(t.Get(), nullptr, &s);
        return s;
    };
    d.src.motion = view(make_texture(w, h, DXGI_FORMAT_R32G32_FLOAT, d.v.data(), 8));
    d.src.depth = view(make_texture(w, h, DXGI_FORMAT_R32_FLOAT, depth.data(), 4));
    d.src.w = w;
    d.src.h = h;
    d.src.depthTerms[1] = kNear;
    memcpy(d.src.jitter, jitter, sizeof(d.src.jitter));
    memcpy(d.src.tan, tan, sizeof(d.src.tan));
    memcpy(d.src.prevTan, prevTan, sizeof(d.src.prevTan));
    return d;
}

// The image whose colours are its pixels' places.
std::vector<Pixel> places(uint32_t w, uint32_t h) {
    std::vector<Pixel> px;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) px.push_back({x + 0.5f, y + 0.5f, 0, 1});
    return px;
}
EyeSource make_eye(uint32_t w, uint32_t h, const float (&tan)[4], const std::vector<Pixel>& image,
                   const ViewData& outer) {
    EyeSource e;
    e.colour = make_texture(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, image.data(), 16);
    e.w = w;
    e.h = h;
    memcpy(e.tan, tan, sizeof(e.tan));
    e.outer = outer.src;
    return e;
}
std::vector<Pixel> draw_eye(int eye, const EyeSource& s, float fraction) {
    ComPtr<ID3D11Texture2D> out = make_texture(s.w, s.h, DXGI_FORMAT_R32G32B32A32_FLOAT, nullptr, 16);
    if (!draw(g_ctx.Get(), eye, s, out.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, fraction)) return {};
    return read_back<Pixel>(out.Get());
}

constexpr float kTan[4] = {-1.3448f, 1.1249f, 1.0307f, -1.0307f};  // the Dream Air's left eye
constexpr float kNoJitter[2] = {};

void math() {
    printf(" the math\n");
    Geometry g;
    memcpy(g.outTan, kTan, sizeof(kTan));
    memcpy(g.viewTan, kTan, sizeof(kTan));
    g.outW = 400, g.outH = 300, g.viewW = 200, g.viewH = 100;
    const Vec2 uv = view_uv(g, 100, 75), k = vector_scale(g);
    check(std::fabs(uv.x - 0.25f) < 1e-5f && std::fabs(uv.y - 0.25f) < 1e-5f && std::fabs(k.x - 2) < 1e-5f &&
              std::fabs(k.y - 3) < 1e-5f,
          "a view with the eye's field of view: the same places, its vectors longer by the pixels");
    g.viewTan[0] = -0.5f, g.viewTan[1] = 0.5f;  // a window
    check(std::fabs(vector_scale(g).x - 400 / (kTan[1] - kTan[0]) / 200) < 1e-5f && view_uv(g, 1, 75).x < 0,
          "a window: by its pixels per tangent; outside it nothing");
    const Vec2 f = push({10, -4}, 0.5f, 0), limited = push({100, 0}, 0.5f, 20);
    check(f.x == -5 && f.y == 2 && limited.x == -20 && limited.y == 0,
          "half on, against the vector; held to the limit");
    const Thresholds t = thresholds_of(90), off = thresholds_of(0);
    check(t.on && !off.on && blend_of(0, 0, 1, t) == 0 && blend_of(t.residualPx * 2, 0, 1, t) == 1 &&
              blend_of(0, t.motionPx * 2, t.depthRatio * 2, t) == 1 && blend_of(0, t.motionPx * 2, 1, t) == 0 &&
              blend_of(99, 99, 99, off) == 0,
          "the suppression: unsettled, or uncovered and farther; off: never");
}

// A still world's vectors from the poses, point by point, and what head_vector says.
Pose look(float yaw, float pitch, float x, float y, float z) {
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {{cy * sp, sy * cp, -sy * sp, cy * cp}, {x, y, z}};
}
Vec2 projected(const Pose& now, const Pose& before, const float (&tan)[4], const float (&prevTan)[4], float w, float h,
               float x, float y, float metres) {
    float n[9], b[9];
    pose_matrix(now, n);
    pose_matrix(before, b);
    const float far_ = std::min(metres, 1e7f);
    const float d[3] = {(tan[0] + x / w * (tan[1] - tan[0])) * far_, (tan[2] - y / h * (tan[2] - tan[3])) * far_,
                        -far_};
    float world[3], v[3];
    for (int r = 0; r < 3; ++r) world[r] = n[r * 3] * d[0] + n[r * 3 + 1] * d[1] + n[r * 3 + 2] * d[2] + now.p[r];
    for (int r = 0; r < 3; ++r) {
        v[r] = 0;
        for (int c = 0; c < 3; ++c) v[r] += b[c * 3 + r] * (world[c] - before.p[c]);
    }
    return {(v[0] / -v[2] - prevTan[0]) / (prevTan[1] - prevTan[0]) * w - x,
            (prevTan[2] - v[1] / -v[2]) / (prevTan[2] - prevTan[3]) * h - y};
}

// The largest distance of a pixel's content from where it belongs (`from`: its place in the image given), over the
// pixels `in` says.
float worst_of(const std::vector<Pixel>& out, uint32_t w, const std::function<Vec2(float, float)>& from,
               const std::function<bool(float, float)>& in) {
    float worst = out.empty() ? 1e9f : 0;
    for (size_t i = 0; i < out.size(); ++i) {
        const float x = (float)(i % w) + 0.5f, y = (float)(i / w) + 0.5f;
        if (!in(x, y)) continue;
        const Vec2 f = from(x, y);
        worst = std::max(worst, std::hypot(out[i].r - f.x, out[i].g - f.y));
    }
    return worst;
}
Vec2 same(float x, float y) {
    return {x, y};
}
bool everywhere(float, float) {
    return true;
}

// The head turns and moves over a still world: the vectors hold nothing but that, so nothing may move.
void head_motion() {
    printf(" the head's motion\n");
    const Pose before = look(0.10f, -0.05f, 0.02f, 1.20f, 0.30f), now = look(0.13f, -0.04f, 0.03f, 1.205f, 0.28f);
    const float jitter[2] = {0.3f, -0.4f};
    const uint32_t w = 80, h = 60;
    auto metres = [](float x, float y) {
        return y > 40 ? 0.7f : y < 10 ? 1e30f : 8 + 0.2f * x;
    };  // cockpit, sky, world
    auto motion = [&](float x, float y, float z) { return projected(now, before, kTan, kTan, w, h, x, y, z); };
    const ViewData v = make_view(w, h, kTan, kTan, jitter, motion, metres);
    const Head head = head_of(now, before);
    float worst = 0, longest = 0;
    for (float y = 0.5f; y < h; y += 5)
        for (float x = 0.5f; x < w; x += 5) {
            const Vec2 a = motion(x, y, metres(x, y)), b = head_vector(head, kTan, kTan, w, h, x, y, metres(x, y));
            worst = std::max(worst, std::hypot(a.x - b.x, a.y - b.y));
            longest = std::max(longest, std::hypot(a.x, a.y));
        }
    check(longest > 1 && worst < 0.01f, "the head's vector of a still point is the one projected from the poses");
    EyeSource e = make_eye(160, 120, kTan, places(160, 120), v);
    e.pose = now;
    e.before = before;
    check(worst_of(draw_eye(0, e, 0.5f), 160, same, everywhere) < 0.05f, "a still world: every pixel stays");
    e.outer.headInVectors = false;
    check(worst_of(draw_eye(0, e, 0.5f), 160, same, everywhere) > 0.5f, "... and moves when the head is left in");
}

// The same in a focus view that looks elsewhere than the eye, by another turn in each frame.
void turned_focus() {
    printf(" a focus view turned against the eye\n");
    const uint32_t w = 240, h = 160, fw = 96, fh = 96;
    const Pose before = look(0.02f, 0.01f, 0, 1.2f, 0), now = look(0.05f, -0.01f, 0.006f, 1.2f, -0.01f);
    const Pose was = look(0.15f, -0.08f, 0, 0, 0), is = look(0.18f, -0.05f, 0, 0, 0);  // the views in their eye
    const float tan[4] = {-0.3f, 0.3f, 0.3f, -0.3f}, wasTan[4] = {-0.32f, 0.28f, 0.3f, -0.3f};
    auto seen = [](const Pose& eye, const Pose& in) {  // the view's pose in the space
        float e[9], v[9];
        pose_matrix(eye, e);
        pose_matrix(in, v);
        std::array<float, 9> m{};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                for (int k = 0; k < 3; ++k) m[r * 3 + c] += e[r * 3 + k] * v[k * 3 + c];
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
        return Vec2{(v[0] / -v[2] - wasTan[0]) / (wasTan[1] - wasTan[0]) * fw - x,
                    (wasTan[2] - v[1] / -v[2]) / (wasTan[2] - wasTan[3]) * fh - y};
    };
    auto metres = [](float, float) { return 3.0f; };
    ViewData focus = make_view(fw, fh, tan, wasTan, kNoJitter, motion, metres);
    float inEye[9], inEyeBefore[9];
    pose_matrix(is, inEye);
    pose_matrix(was, inEyeBefore);
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) {  // rows: the eye's frame -> the view's
            focus.src.turn[r * 3 + c] = inEye[c * 3 + r];
            focus.src.prevTurn[r * 3 + c] = inEyeBefore[c * 3 + r];
        }
    const Head head = head_in_view(head_of(now, before), focus.src.turn, focus.src.prevTurn);
    float worst = 0, longest = 0;
    for (float y = 0.5f; y < fh; y += 7)
        for (float x = 0.5f; x < fw; x += 7) {
            const Vec2 a = motion(x, y, 3), b = head_vector(head, tan, wasTan, fw, fh, x, y, 3);
            worst = std::max(worst, std::hypot(a.x - b.x, a.y - b.y));
            longest = std::max(longest, std::hypot(a.x, a.y));
        }
    printf("     vectors up to %.2f px, off by %.4f\n", longest, worst);
    check(longest > 1 && worst < 0.01f, "the head's vector of a still point in the turned view");
    // Outer at another distance than focus holds: the push is outer's outside the window, none inside.
    const ViewData outer = make_view(
        80, 54, kTan, kTan, kNoJitter,
        [&](float x, float y, float z) { return projected(now, before, kTan, kTan, 80, 54, x, y, z); }, metres);
    EyeSource e = make_eye(w, h, kTan, places(w, h), outer);
    e.focus = focus.src;
    e.hasFocus = true;
    e.pose = now;
    e.before = before;
    const uint64_t with = stats().withFocus;
    check(worst_of(draw_eye(0, e, 0.5f), w, same, everywhere) < 0.05f && stats().withFocus == with + 1,
          "a still world through it: every pixel stays");
    // Something in the window that only its vectors know: it lands where the turned view shows it.
    auto driving = [&](float x, float y, float z) {
        const Vec2 f = motion(x, y, z);
        return Vec2{f.x - 12, f.y};
    };
    e.focus.motion = make_view(fw, fh, tan, wasTan, kNoJitter, driving, metres).src.motion;
    const std::vector<Pixel> out = draw_eye(0, e, 0.5f);
    // The view's centre as an eye pixel.
    const float* t = focus.src.turn;
    const float cx = -t[6] / t[8], cy = -t[7] / t[8];  // the ray (0, 0, -1) of the view in the eye's frame
    const float ex = (cx - kTan[0]) / (kTan[1] - kTan[0]) * w, ey = (kTan[2] - cy) / (kTan[2] - kTan[3]) * h;
    float moved = 0, still = 0;
    if (!out.empty()) {
        const Pixel& mid = out[(size_t)ey * w + (size_t)ex];
        moved = std::hypot(mid.r - (std::floor(ex) + 0.5f), mid.g - (std::floor(ey) + 0.5f));
        const Pixel& corner = out[(size_t)(h - 5) * w + 5];
        still = std::hypot(corner.r - 5.5f, corner.g - (h - 4.5f));
    }
    printf("     moved by %.2f px at the view's centre, %.2f outside it\n", moved, still);
    check(moved > 1.0f && still < 0.05f, "... its own vectors count where it looks, not elsewhere");
}

// The eye moves on after the frame: every point of a still world by what its distance makes of it.
void eye_drift() {
    printf(" the eye's own move\n");
    const uint32_t w = 160, h = 120;
    auto still = [](float, float, float) { return Vec2{}; };
    const float drift[3] = {0.004f, -0.003f, -0.006f};
    for (const float metres : {0.7f, 40.0f}) {
        const ViewData v = make_view(80, 60, kTan, kTan, kNoJitter, still, [=](float, float) { return metres; });
        EyeSource e = make_eye(w, h, kTan, places(w, h), v);
        memcpy(e.drift, drift, sizeof(drift));
        float longest = 0;
        auto from = [&](float x, float y) {  // the tangent it came from: the point less the eye's move, turned round
            const float k = 1 + drift[2] / metres;
            const float tx = (kTan[0] + x / w * (kTan[1] - kTan[0])) * k + drift[0] / metres;
            const float ty = (kTan[2] - y / h * (kTan[2] - kTan[3])) * k + drift[1] / metres;
            const Vec2 p{(tx - kTan[0]) / (kTan[1] - kTan[0]) * w, (kTan[2] - ty) / (kTan[2] - kTan[3]) * h};
            longest = std::max(longest, std::hypot(p.x - x, p.y - y));
            return p;
        };
        const float worst = worst_of(draw_eye(0, e, 0.5f), w, from,
                                     [&](float x, float y) { return x > 3 && x < w - 3 && y > 3 && y < h - 3; });
        printf("       at %.1f m: up to %.2f px, off by %.3f\n", metres, longest, worst);
        check(worst < 0.05f && (metres < 1 ? longest > 0.5f : longest < 0.05f),
              metres < 1 ? "the cockpit stands where the moved eye sees it" : "... and the road hardly moves");
        e.drift[0] = e.drift[1] = e.drift[2] = 0;
        check(worst_of(draw_eye(0, e, 0.5f), w, same, everywhere) == 0, "... without it everything stays");
    }
}

// bilinear from a map of the CPU's, clamped at its edges.
Vec2 bilinear(const std::vector<Vec2>& map, uint32_t w, uint32_t h, float tx, float ty) {
    const float bx = tx - 0.5f, by = ty - 0.5f, fx = bx - std::floor(bx), fy = by - std::floor(by);
    auto at = [&](int x, int y) {
        return map[(size_t)std::clamp(y, 0, (int)h - 1) * w + std::clamp(x, 0, (int)w - 1)];
    };
    const int x = (int)std::floor(bx), y = (int)std::floor(by);
    const Vec2 a = at(x, y), b = at(x + 1, y), c = at(x, y + 1), d = at(x + 1, y + 1);
    auto mix = [&](float p, float q, float r, float s) {
        const float top = p + (q - p) * fx, low = r + (s - r) * fx;
        return top + (low - top) * fy;
    };
    return {mix(a.x, b.x, c.x, d.x), mix(a.y, b.y, c.y, d.y)};
}

// `fraction` below 0: moved back, towards the frame before (Picture Perfect).
void against_cpu(float fraction) {
    printf(" the shader against the math, moved by %.2f of the vectors\n", fraction);
    const uint32_t w = 192, h = 128, vw = 96, vh = 80;
    const float jitter[2] = {0.25f, -0.125f};
    auto motion = [](float x, float y, float) {
        return Vec2{-7 + 3 * std::sin(x / 14), 4 + 2.5f * std::cos(y / 11 + x / 30)};
    };
    const ViewData v = make_view(vw, vh, kTan, kTan, jitter, motion, [](float, float) { return 12.0f; });
    const EyeSource e = make_eye(w, h, kTan, places(w, h), v);
    const std::vector<Pixel> out = draw_eye(0, e, fraction);

    Geometry g;
    memcpy(g.outTan, kTan, sizeof(kTan));
    memcpy(g.viewTan, kTan, sizeof(kTan));
    g.outW = w, g.outH = h, g.viewW = vw, g.viewH = vh;
    const Vec2 scale = vector_scale(g);
    std::vector<Vec2> map;
    for (const Vec2& m : v.v) map.push_back(push({m.x * scale.x, m.y * scale.y}, fraction, w * kMotionLimit));
    auto push = [&](Vec2 q) {
        const Vec2 uv = view_uv(g, q.x, q.y);
        if (uv.x < 0 || uv.x > 1 || uv.y < 0 || uv.y > 1) return Vec2{};
        return bilinear(map, vw, vh, uv.x * vw + jitter[0], uv.y * vh + jitter[1]);
    };
    auto inside = [&](Vec2 p) { return Vec2{std::clamp(p.x, 0.5f, w - 0.5f), std::clamp(p.y, 0.5f, h - 0.5f)}; };
    float longest = 0;
    auto from = [&](float x, float y) {
        const Sample s = gather({x, y}, push, [](Vec2) { return 12.0f; }, thresholds_of(kSuppression));
        const Vec2 p = inside(s.from);
        longest = std::max(longest, std::hypot(p.x - x, p.y - y));
        return Vec2{p.x + (x - p.x) * s.blend, p.y + (y - p.y) * s.blend};
    };
    // A search that ends on the image's very edge: rounding decides whether it is inside, where the push stops.
    auto decided = [&](float x, float y) {
        const Vec2 p = gather({x, y}, push, [](Vec2) { return 12.0f; }, thresholds_of(kSuppression)).from;
        const float edge = std::min({std::fabs(p.x), std::fabs(p.y), std::fabs(p.x - w), std::fabs(p.y - h)});
        return edge > 0.01f;
    };
    int ties = 0;
    for (size_t i = 0; i < out.size(); ++i) ties += !decided((float)(i % w) + 0.5f, (float)(i / w) + 0.5f);
    check(ties < 10, "only a few searches end on the image's very edge (left out)");
    const float worst = worst_of(out, w, from, decided);
    printf("       pushes up to %.2f px, the sources apart by %.4f px at most\n", longest, worst);
    check(longest > 5 && worst < 0.08f, "every pixel comes from where the CPU says");
}

// Vectors counted in the pixels of a render of another size than their textures.
void vector_unit() {
    printf(" vectors in other pixels than their texels\n");
    const uint32_t w = 192, h = 128;
    auto motion = [](float x, float y, float) { return Vec2{-6 + 2 * std::sin(x / 14), 3 + std::cos(y / 11)}; };
    auto metres = [](float, float) { return 12.0f; };
    const EyeSource e = make_eye(w, h, kTan, places(w, h), make_view(96, 80, kTan, kTan, kNoJitter, motion, metres));
    EyeSource half = make_eye(w, h, kTan, places(w, h),
                              make_view(
                                  96, 80, kTan, kTan, kNoJitter,
                                  [&](float x, float y, float z) {
                                      const Vec2 v = motion(x, y, z);
                                      return Vec2{v.x * 2, v.y * 4};
                                  },
                                  metres));
    half.outer.unit[0] = 0.5f;
    half.outer.unit[1] = 0.25f;
    const std::vector<Pixel> want = draw_eye(0, e, 0.5f), got = draw_eye(0, half, 0.5f);
    float worst = want.empty() || got.empty() ? 1e9f : 0;
    for (size_t i = 0; i < std::min(want.size(), got.size()); ++i)
        worst = std::max(worst, std::hypot(want[i].r - got[i].r, want[i].g - got[i].g));
    check(worst < 0.01f, "a render twice as wide and four times as high: the same picture");
}

// The eye as a part of a larger image: beside the other one, or in its slice.
void corner() {
    printf(" an eye in a part of its image\n");
    const uint32_t w = 96, h = 64, tw = 2 * w + 16, th = h + 24;
    auto motion = [](float x, float, float) { return Vec2{-9 + std::sin(x / 9), 2}; };
    const ViewData v = make_view(48, 32, kTan, kTan, kNoJitter, motion, [](float, float) { return 9.0f; });
    const std::vector<Pixel> image = places(w, h);
    const std::vector<Pixel> want = draw_eye(0, make_eye(w, h, kTan, image, v), 0.5f);
    for (const uint32_t slice : {0u, 1u}) {
        std::vector<Pixel> around((size_t)tw * th, Pixel{-7, -7, -7, 1});  // must never be read into the eye
        EyeSource e = make_eye(w, h, kTan, image, v);
        e.x = w + 8;
        e.y = 12;
        e.slice = slice;
        for (uint32_t y = 0; y < h; ++y) std::copy_n(&image[(size_t)y * w], w, &around[(size_t)(y + e.y) * tw + e.x]);
        D3D11_TEXTURE2D_DESC d{};
        d.Width = tw;
        d.Height = th;
        d.MipLevels = 1;
        d.ArraySize = 2;
        d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> target;
        g_dev->CreateTexture2D(&d, nullptr, e.colour.ReleaseAndGetAddressOf());
        g_dev->CreateTexture2D(&d, nullptr, &target);
        const std::vector<Pixel> blank((size_t)tw * th, Pixel{5, 5, 5, 5});
        for (UINT k = 0; k < 2; ++k) {
            const std::vector<Pixel> other((size_t)tw * th, Pixel{-9, -9, -9, 1});
            g_ctx->UpdateSubresource(e.colour.Get(), k, nullptr, (k == slice ? around : other).data(), tw * 16, 0);
            g_ctx->UpdateSubresource(target.Get(), k, nullptr, blank.data(), tw * 16, 0);
        }
        bool ok = draw(g_ctx.Get(), 0, e, target.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, 0.5f);
        float worst = 0;
        bool untouched = true;
        for (UINT k = 0; k < 2 && ok; ++k) {
            const std::vector<Pixel> got = read_back<Pixel>(target.Get(), k);
            for (uint32_t y = 0; y < th; ++y)
                for (uint32_t x = 0; x < tw; ++x) {
                    const Pixel& p = got[(size_t)y * tw + x];
                    if (k == slice && x >= e.x && x < e.x + w && y >= e.y && y < e.y + h) {
                        const Pixel& q = want[(size_t)(y - e.y) * w + x - e.x];
                        worst = std::max(worst, std::hypot(p.r - q.r, p.g - q.g));
                    } else {
                        untouched &= p.r == 5 && p.a == 5;
                    }
                }
        }
        printf("     slice %u: apart from the eye alone by %.4f px\n", slice, worst);
        check(ok && worst < 0.02f, slice ? "in the second slice: the same picture" : "in a corner: the same picture");
        check(untouched, "... nothing drawn around it or in the other slice");
    }
}

// A textured box 5 m away drives right over a still background at 60 m.
void box() {
    printf(" a moving box\n");
    const uint32_t w = 200, h = 100;
    auto inBox = [](float x, float y) { return x > 60 && x < 120 && y > 30 && y < 70; };
    const ViewData v = make_view(
        w, h, kTan, kTan, kNoJitter, [&](float x, float y, float) { return inBox(x, y) ? Vec2{-12, 0} : Vec2{}; },
        [&](float x, float y) { return inBox(x, y) ? 5.0f : 60.0f; });
    std::vector<Pixel> image = places(w, h);
    for (Pixel& p : image) p.b = inBox(p.r, p.g) ? 1.0f : 0.0f;
    const EyeSource e = make_eye(w, h, kTan, image, v);
    const std::vector<Pixel> out = draw_eye(0, e, 0.5f);
    check(worst_of(
              out, w, [](float x, float y) { return Vec2{x - 6, y}; },
              [](float x, float y) { return x > 70 && x < 118 && y > 33 && y < 67; }) < 0.05f,
          "the box's content stands 6 pixels on");
    check(worst_of(out, w, same, [&](float x, float y) { return x < 57 || x > 130 || y < 27 || y > 73; }) < 0.01f,
          "the background stays");
    auto blueAt = [&](uint32_t x) { return out.empty() ? -1.0f : out[50 * w + x].b; };
    check(blueAt(118) == 1 && blueAt(128) == 0, "nothing of it past its new front edge");
    int front = 0, rear = 0;
    for (uint32_t x = 121; x < 125; ++x) front += blueAt(x) > 0.9f;
    for (uint32_t x = 61; x < 65; ++x) rear += blueAt(x) < 0.1f;
    printf("       its outline: %d of 4 pixels covered in front, %d of 4 uncovered behind\n", front, rear);
    check(front == 4, "its front covers the background it drove over");
    check(rear == 4, "behind it the background, not the box at its old place");
}

// The same in views of fewer pixels than the eye, where a texel covers several: both directions and up, over a
// background that moves too, beside a still post in front of everything.
void outlines() {
    printf(" outlines in views of another size\n");
    const uint32_t w = 240, h = 160;
    struct Case {
        uint32_t vw, vh;
        Vec2 box, back;  // pushes over the vectors' span in the eye's pixels
        const char* name;
    };
    for (const Case& k : {Case{240, 160, {24, 0}, {0, 0}, "to the right, a texel per pixel"},
                          Case{80, 53, {-24, 0}, {0, 0}, "to the left, three pixels per texel"},
                          Case{120, 80, {0, -20}, {0, 0}, "up, two pixels per texel"},
                          Case{120, 80, {-30, 0}, {-10, 0}, "over a background that moves the same way"},
                          Case{120, 80, {10, 0}, {-16, 0}, "against the background"}}) {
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
        const std::vector<Pixel> out = draw_eye(0, make_eye(w, h, kTan, image, v), 0.5f);
        int wrong = 0, all = 0;
        const float margin = std::max(sx, sy) + 1;  // an edge is known to a texel
        for (uint32_t y = 30; y < h - 30; ++y)
            for (uint32_t x = 40; x < w - 40; ++x) {
                const float bx = x + 0.5f - k.box.x / 2, by = y + 0.5f - k.box.y / 2;
                const float d = std::max(std::max(90 - bx, bx - 150), std::max(50 - by, by - 110));
                if (std::fabs(d) < margin) continue;
                ++all;
                wrong += out.empty() || std::fabs(out[y * w + x].b - (d < 0 ? 1.0f : 0.0f)) > 0.1f;
            }
        char what[160];
        snprintf(what, sizeof(what), "%s: the whole box stands where it drove (%d of %d pixels wrong)", k.name, wrong,
                 all);
        check(wrong == 0, what);
    }
}

// A thin slanted pole in the focus window, where outer's texels are far coarser than it: what it uncovers has to be told
// by focus's depth. `density`: focus's texels per eye pixel; above 1 its maps are made at the eye's.
void pole(int density) {
    printf(" a pole in the focus window, %d texel(s) of it per pixel\n", density);
    const uint32_t w = 320, h = 240;
    const float window[4] = {kTan[0] + (kTan[1] - kTan[0]) * 0.2f, kTan[0] + (kTan[1] - kTan[0]) * 0.8f,
                             kTan[2] - (kTan[2] - kTan[3]) * 0.2f, kTan[2] - (kTan[2] - kTan[3]) * 0.8f};
    const float drive = 14;  // pixels over the vectors' span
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
    const ViewData outer = view(40, 30, kTan), focus = view(192 * density, 144 * density, window);
    EyeSource e = make_eye(w, h, kTan, image, outer);
    e.focus = focus.src;
    e.hasFocus = true;
    const uint64_t reduced = stats().focusReduced;
    const std::vector<Pixel> out = draw_eye(0, e, 0.5f);
    check((stats().focusReduced > reduced) == (density > 1), "focus read at the eye's density where it is denser");
    int left = 0, missing = 0;
    for (uint32_t y = 60; y < 180; ++y)
        for (uint32_t x = 80; x < 240; ++x) {
            const float d = std::fabs(x + 0.5f - drive / 2 - 150 - (y + 0.5f) * 0.3f);
            const float b = out.empty() ? -1 : out[y * w + x].b;
            left += d > 6 && b > 0.1f;
            missing += d < 2 && b < 0.9f;
        }
    printf("       %d pixels of it left behind, %d missing where it stands\n", left, missing);
    check(left == 0 && missing == 0, "a thin pole leaves nothing behind");
}

// The window follows the gaze: its vectors hold the window's move; with that taken out nothing moves. Then a car in the
// window, which only focus's vectors know.
void window_moves() {
    printf(" the focus window\n");
    const uint32_t w = 240, h = 160, fw = 120, fh = 90;
    const Pose before = look(0.02f, 0.01f, 0, 1.2f, 0), now = look(0.03f, 0.005f, 0.004f, 1.2f, -0.01f);
    const float was[4] = {-0.45f, 0.35f, 0.50f, -0.20f}, is[4] = {-0.35f, 0.45f, 0.42f, -0.28f},
                jitter[2] = {-0.2f, 0.4f};
    auto metres = [](float, float) { return 20.0f; };
    auto still = [&](const float (&tan)[4], const float (&prev)[4], float vw, float vh) {
        return
            [=, &tan, &prev](float x, float y, float z) { return projected(now, before, tan, prev, vw, vh, x, y, z); };
    };
    const ViewData outer = make_view(80, 54, kTan, kTan, jitter, still(kTan, kTan, 80, 54), metres);
    const ViewData focus = make_view(fw, fh, is, was, jitter, still(is, was, fw, fh), metres);
    EyeSource e = make_eye(w, h, kTan, places(w, h), outer);
    e.focus = focus.src;
    e.hasFocus = true;
    e.feather = 0.2f;
    e.pose = now;
    e.before = before;
    check(worst_of(draw_eye(1, e, 0.5f), w, same, everywhere) < 0.05f,
          "the window moved, the world still: every pixel stays");

    const float perX = fw / (is[1] - is[0]) * (kTan[1] - kTan[0]) / w;  // window pixels per eye pixel
    auto driving = [&](float x, float y, float z) {
        const Vec2 f = still(is, was, fw, fh)(x, y, z);
        return Vec2{f.x - 10 * perX, f.y};
    };
    e.focus = make_view(fw, fh, is, was, jitter, driving, metres).src;
    auto place = [&](float x, float y) {  // in the window, 0..1
        const float tx = kTan[0] + x / w * (kTan[1] - kTan[0]), ty = kTan[2] - y / h * (kTan[2] - kTan[3]);
        return Vec2{(tx - is[0]) / (is[1] - is[0]), (is[2] - ty) / (is[2] - is[3])};
    };
    const std::vector<Pixel> out = draw_eye(1, e, 0.5f);
    check(worst_of(
              out, w, [](float x, float y) { return Vec2{x - 5, y}; },
              [&](float x, float y) {
                  const Vec2 p = place(x - 5, y), q = place(x, y);
                  return p.x > 0.21f && q.x < 0.79f && q.y > 0.21f && q.y < 0.79f;
              }) < 0.08f,
          "inside the window the pixels go by focus's own vectors");
    check(worst_of(out, w, same,
                   [&](float x, float y) {
                       const Vec2 q = place(x, y);
                       return q.x < -0.06f || q.x > 1.06f || q.y < -0.02f || q.y > 1.02f;
                   }) < 0.05f,
          "outside it by outer's");
    e.hasFocus = false;
    check(worst_of(draw_eye(1, e, 0.5f), w, same, everywhere) < 0.05f, "without focus's vectors by outer's everywhere");
}

// A shadow that keeps its place while the road's vectors move on.
void shadow() {
    printf(" what does not follow its vector\n");
    const uint32_t w = 160, h = 100;
    const ViewData v = make_view(
        w, h, kTan, kTan, kNoJitter, [](float, float, float) { return Vec2{-16, 0}; },
        [](float, float) { return 15.0f; });
    std::vector<Pixel> image;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const float l = x >= 60 && x < 100 && y >= 30 && y < 70 ? 0.1f : 0.6f;
            image.push_back({l, l, l, 1});
        }
    EyeSource e = make_eye(w, h, kTan, image, v);
    e.time = 1000;
    const Stats s0 = stats();
    std::vector<Pixel> out = draw_eye(0, e, 0.5f);
    auto at = [&](uint32_t x) { return out.empty() ? -1.0f : out[50 * w + x].r; };
    check(std::fabs(at(63) - 0.6f) < 0.01f && std::fabs(at(104) - 0.1f) < 0.01f && stats().checked == s0.checked,
          "the first frame: the shadow goes with the road");
    e.time = 2000;
    e.beforeTime = 1000;
    out = draw_eye(0, e, 0.5f);
    check(std::fabs(at(63) - 0.1f) < 0.01f && std::fabs(at(104) - 0.6f) < 0.01f && stats().checked == s0.checked + 1,
          "seen at the same place in the frame before: it stays");
    e.time = 4000;
    e.beforeTime = 3000;
    out = draw_eye(0, e, 0.5f);
    check(std::fabs(at(104) - 0.1f) < 0.01f, "a frame before that was not kept: no comparison");
}

// The swapchain's way: a typeless 8-bit image through sRGB views; other sizes; bad inputs; state; release.
// Content the game gives no vectors for: a pattern that moves under vectors that say it is the still sky, and a still
// half beside it. On the system's graphics card, where it has an optical flow unit.
void optical_flow() {
    printf(" the optical flow\n");
    const ComPtr<ID3D11Device> warpDevice = g_dev;
    const ComPtr<ID3D11DeviceContext> warpContext = g_ctx;
    release();
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 g_dev.ReleaseAndGetAddressOf(), nullptr, g_ctx.ReleaseAndGetAddressOf()))) {
        printf("       no graphics card: left out\n");
    } else {
        const uint32_t w = 768, h = 512;
        const int step = 24;
        auto blob = [](int x, int y) {  // soft blobs without a period
            auto at = [](int i, int j) {
                uint32_t n = (uint32_t)i * 374761393u + (uint32_t)j * 668265263u;
                n = (n ^ n >> 13) * 1274126177u;
                return 0.1f + 0.8f * (float)((n ^ n >> 16) & 255) / 255;
            };
            const int i = x / 16, j = y / 16;
            const float u = (float)(x % 16) / 16, v = (float)(y % 16) / 16;
            return (at(i, j) * (1 - u) + at(i + 1, j) * u) * (1 - v) +
                   (at(i, j + 1) * (1 - u) + at(i + 1, j + 1) * u) * v;
        };
        auto image = [&](int moved) {
            std::vector<Pixel> px;
            for (int y = 0; y < (int)h; ++y)
                for (int x = 0; x < (int)w; ++x) {
                    const float v = blob(y < (int)h / 2 ? x + 4096 - moved : x, y);
                    px.push_back({v, v, v, 1});
                }
            return px;
        };
        const ViewData still = make_view(
            192, 128, kTan, kTan, kNoJitter, [](float, float, float) { return Vec2{}; },
            [](float, float) { return 1e30f; });
        auto run = [&](bool flow) {
            use_flow(flow);
            EyeSource a = make_eye(w, h, kTan, image(0), still), b = make_eye(w, h, kTan, image(step), still);
            a.time = flow ? 3000 : 1000;
            b.beforeTime = a.time;
            b.time = a.time + 1000;
            draw_eye(0, a, 0.5f);
            return draw_eye(0, b, 0.5f);
        };
        auto off = [&](const std::vector<Pixel>& out, int moved, int top) {  // the mean difference, away from the edges
            const std::vector<Pixel> want = image(moved);
            float sum = 0;
            int n = 0;
            for (uint32_t y = top + 48; y < top + h / 2 - 48; ++y)
                for (uint32_t x = 64; x < w - 64; ++x, ++n) sum += std::fabs(out[y * w + x].r - want[y * w + x].r);
            return sum / n;
        };
        const std::vector<Pixel> without = run(false);
        const uint64_t before = stats().withFlow;
        const std::vector<Pixel> with = run(true);
        if (stats().withFlow == before) {
            printf("       none on this graphics card: left out\n");
        } else if (with.empty() || without.empty()) {
            check(false, "drawn");
        } else {
            printf("       off the pattern half a step on: %.3f without, %.3f with; the still half %.3f\n",
                   off(without, step * 3 / 2, 0), off(with, step * 3 / 2, 0), off(with, step, h / 2));
            check(off(with, step * 3 / 2, 0) < 0.03f && off(without, step * 3 / 2, 0) > 0.1f,
                  "what moves without vectors stands half a step on with it, not without");
            check(off(with, step, h / 2) < 0.01f, "what stands still stays");
        }
        use_flow(false);
    }
    release();
    g_dev = warpDevice;
    g_ctx = warpContext;
}

void resources() {
    printf(" resources\n");
    std::vector<uint32_t> px(64 * 48);
    for (size_t i = 0; i < px.size(); ++i) px[i] = 0xFF000000u | (uint32_t)(i * 2654435761u >> 8);
    auto nothing = [](float, float, float) { return Vec2{}; };
    auto ten = [](float, float) { return 10.0f; };
    EyeSource e = make_eye(64, 48, kTan, places(64, 48), make_view(32, 24, kTan, kTan, kNoJitter, nothing, ten));
    e.colour = make_texture(64, 48, DXGI_FORMAT_R8G8B8A8_TYPELESS, px.data(), 4);
    ComPtr<ID3D11Texture2D> target = make_texture(64, 48, DXGI_FORMAT_R8G8B8A8_TYPELESS, nullptr, 4);
    const DXGI_FORMAT srgb = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

    // The game's state around it.
    ComPtr<ID3D11Texture2D> rt = make_texture(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 4);
    ComPtr<ID3D11RenderTargetView> rtv, rtvAfter;
    ComPtr<ID3D11ShaderResourceView> srvAfter;
    g_dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
    const D3D11_VIEWPORT vp{1, 2, 3, 4, 0, 1};
    g_ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
    g_ctx->PSSetShaderResources(3, 1, e.outer.depth.GetAddressOf());
    const bool drawn = draw(g_ctx.Get(), 0, e, target.Get(), srgb, 0.5f);
    D3D11_VIEWPORT vpAfter{};
    UINT n = 1;
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ComPtr<ID3D11PixelShader> ps;
    g_ctx->OMGetRenderTargets(1, &rtvAfter, nullptr);
    g_ctx->RSGetViewports(&n, &vpAfter);
    g_ctx->IAGetPrimitiveTopology(&topology);
    g_ctx->PSGetShaderResources(3, 1, &srvAfter);
    g_ctx->PSGetShader(&ps, nullptr, nullptr);
    check(drawn && rtvAfter == rtv && !memcmp(&vp, &vpAfter, sizeof(vp)) &&
              topology == D3D11_PRIMITIVE_TOPOLOGY_LINELIST && srvAfter == e.outer.depth && !ps,
          "the game's pipeline state is left as it was");
    check(read_back<uint32_t>(target.Get()) == px, "a still eye through the sRGB format: bit for bit");

    const uint64_t bytes = stats().bytes;
    EyeSource big = make_eye(128, 96, kTan, places(128, 96), make_view(64, 48, kTan, kTan, kNoJitter, nothing, ten));
    check(worst_of(draw_eye(0, big, 0.5f), 128, same, everywhere) < 0.01f && stats().bytes > bytes, "another size");
    draw_eye(0, e, 0.5f);
    check(draw(g_ctx.Get(), 0, e, target.Get(), srgb, 0.5f) && stats().bytes == bytes,
          "back to the first one: as much memory as before");

    EyeSource bad = e;
    bad.outer.motion.Reset();
    const bool noVectors = draw(g_ctx.Get(), 0, bad, target.Get(), srgb, 0.5f);
    bad = e;
    bad.outer.tan[1] = bad.outer.tan[0];
    const bool noView = draw(g_ctx.Get(), 0, bad, target.Get(), srgb, 0.5f);
    const bool badFormat = draw(g_ctx.Get(), 0, e, target.Get(), DXGI_FORMAT_R32G32_FLOAT, 0.5f);
    check(!noVectors && !noView && !badFormat && draw(g_ctx.Get(), 0, e, target.Get(), srgb, 0.5f),
          "no vectors, no field of view, a format that does not fit: not drawn, the next one is");

    release();
    check(stats().bytes == 0, "released: no textures left in the counter");
    g_ctx->ClearState();
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_dev,
                                 nullptr, &g_ctx))) {
        check(false, "a WARP device");
        return test_result();
    }
    auto refs = [&] {
        g_ctx->Flush();
        g_dev->AddRef();
        return g_dev->Release();
    };
    const ULONG before = refs();
    math();
    head_motion();
    turned_focus();
    eye_drift();
    against_cpu(0.42f);
    against_cpu(-0.5f);
    vector_unit();
    corner();
    box();
    outlines();
    pole(1);
    pole(2);
    window_moves();
    shadow();
    optical_flow();
    resources();
    release();
    const ULONG after = refs();
    printf("     device references: %lu before, %lu after\n", before, after);
    check(after == before, "nothing of the module's is left on the device");
    g_ctx.Reset();
    g_dev.Reset();
    return test_result();
}
