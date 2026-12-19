// Assetto Corsa's mod: W2's pure parts, no Direct3D (the tests run them alone). Built with the SDK alone.
//
// W2, "the first composed quad-view image": W1's second view of every scene draw, drawn into the room beside each eye in
// the widened multisampled scene targets, now with the FOCUS VIEW's camera: the eye's camera with its projection
// narrowed to the focus box (the twins' clip-space remap, the standard Sim-QVFR way), into a viewport in the room of the
// focus view's own size (the launch's layout: focus_percent x focus_density of the native eye, so the focus view is
// sharper than the eye by focus_density / periphery_scale). The pixel-position twins read the room's pixels as the eye
// pixels they show (SV_Position mapped onto the eye's screen), so screen-space effects compute as the eye's would there.
//
// The game's post-processing only processes the eye, so the focus view's final picture is made from the room by a COLOUR
// TRANSFER (approximate by design): the room's scene colour resolved, then each channel mapped by a curve fitted this
// frame between the eye's own scene colour (before its post) and the eye's final 8-bit image over the focus rectangle
// (bins of log2 brightness: what the tone mapping, exposure and grading do to a colour, per channel), plus a
// low-frequency residual (the final minus the curve's prediction, averaged over a 16 x 16 grid of the rectangle, added
// back bilinearly) so glare, bloom and vignette roughly follow. What it cannot reproduce: anything the post does that
// depends on more than the pixel's own colour at a fine scale (sharpening, the post's anti-aliasing, film grain, depth of
// field, motion blur, cross-channel grading that differs between pixels of the same colour, light shafts' fine shape),
// and anything drawn into the eye after its scene part (the HUD and the apps if the game draws them there).
//
// The four views go to the core's own compositor through the public SDK (qvfr_views_atlas_rects + qvfr_take_frame): one
// texture of the mod's with each eye's image as the game submitted it and each focus view's final picture, and the
// record of the tangents each was drawn with, so the compositor places the focus picture where it was drawn.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "mod_box_keep.h"
#include "mod_probe_logic.h"

namespace acmod {

// ---- Settings ----

struct W2Settings {
    bool on = true;                // ac_w2: the focus view drawn into the room and composed (0.9.0: on by default, the
                                   // shipped behaviour; 0 (ini only, a developer's): W0/W1 alone, the eyes as stock)
    bool follow = false;           // ac_w2_follow: the focus box where the core puts it (qvfr_set_gaze: converged by the
                                   // scene depth, and on the gaze when eye tracking is on); 0: fixed, centred on each
                                   // eye's view axis (no convergence)
    uint32_t residualPercent = 100;  // ac_w2_residual: the low-frequency residual's strength (0: the curve alone)
    bool ab = false;               // ac_w2_ab (ini only, with ac_checks; 0.9.0 default 0): a frame in 600 without the
                                   // second view (the focus picture of the frame before reused), for the GPU A/B
    uint32_t compareEvery = 150;   // the session's scene frames between the self-checks (both eyes)
    bool lowQuantile = true;       // ac_w2_fit (ini only, a developer's A/B): 1 (unset) each bin's curve value a low
                                   // quantile of its final values (glow-robust); 0 the bin's mean, as 0.9.3
    bool monotone = true;          // ac_w2_monotone (ini only, a developer's A/B): 1 (unset) each channel's curve made
                                   // non-decreasing (w2_isotonic); 0 the curves as fitted, as 0.9.13
    uint32_t eyeSource = 0;        // ac_w2_eye_source (ini only, a diagnostic A/B): where the atlas reads each eye
                                   // (w2_eye_source): 0 (unset) the game's own eye image, 1 the submitted swapchain
                                   // image (0.9.25's read), 2 always a copy held at OpenComposite's copy
    static constexpr uint32_t kMaxResidualPercent = 200;
};

inline W2Settings w2_settings(int on, int follow = -1, long long residualPercent = -1, int ab = -1, int fit = -1,
                              int monotone = -1, int eyeSource = -1) {
    W2Settings s;
    if (on >= 0)
        s.on = on != 0;
    if (follow >= 0)
        s.follow = follow != 0;
    if (residualPercent >= 0)
        s.residualPercent = static_cast<uint32_t>(std::min<long long>(residualPercent, W2Settings::kMaxResidualPercent));
    if (ab >= 0)
        s.ab = ab != 0;
    if (fit >= 0)
        s.lowQuantile = fit != 0;
    if (monotone >= 0) s.monotone = monotone != 0;
    if (eyeSource >= 0 && eyeSource <= 2) s.eyeSource = static_cast<uint32_t>(eyeSource);
    return s;
}

// ---- Geometry ----

// A rectangle in pixels: x, y, width, height (floats: the focus rectangle on the eye isn't whole pixels).
struct W2Rect {
    float x = 0, y = 0, w = 0, h = 0;
};

// Pixels between the eye's right edge and the focus view in the room (half the room's margin): the eye's own bilinear
// reads at its right edge (the post's sample-scale twins) touch the game's clear colour there, never the focus picture.
inline constexpr uint32_t kW2Gap = 8;

// The focus view's viewport in the room: beside the eye (from its asked width plus the gap), top-aligned, its own size.
inline W2Rect w2_focus_viewport(uint32_t askedW, uint32_t focusW, uint32_t focusH) {
    return {static_cast<float>(askedW + kW2Gap), 0.0f, static_cast<float>(focusW), static_cast<float>(focusH)};
}

// Whether the focus viewport fits the widened targets (real width x real height).
inline bool w2_fits(const W2Rect& fv, uint32_t realW, uint32_t realH) {
    return fv.w >= 1 && fv.h >= 1 && fv.x + fv.w <= static_cast<float>(realW) + 1e-3f &&
           fv.y + fv.h <= static_cast<float>(realH) + 1e-3f;
}

// The focus view's edges (tangents: left, right, up, down; SqvfrViews4Frame's order) for an eye over `eye` with the box's
// centre at tangents (cx, cy) and the box `fx` x `fy` of the eye's tangent width and height (qvfr_start's focusFraction,
// focusFractionY).
inline void w2_focus_tan(const float (&eye)[4], float cx, float cy, double fx, double fy, float (&out)[4]) {
    const float hw = static_cast<float>((eye[1] - eye[0]) * fx / 2), hh = static_cast<float>((eye[2] - eye[3]) * fy / 2);
    out[0] = cx - hw;
    out[1] = cx + hw;
    out[2] = cy + hh;
    out[3] = cy - hh;
}

// Where the focus view's picture lies on the eye's screen (pixels of the eye drawn over `eyeW` x `eyeH`), from both
// views' edges (the projection is linear in tangents: x right, y down in pixels).
inline W2Rect w2_on_eye(const float (&eye)[4], const float (&focus)[4], float eyeW, float eyeH) {
    const float w = eye[1] - eye[0], h = eye[2] - eye[3];
    if (!(w > 0) || !(h > 0))
        return {};
    return {(focus[0] - eye[0]) / w * eyeW, (eye[2] - focus[2]) / h * eyeH, (focus[1] - focus[0]) / w * eyeW,
            (focus[2] - focus[3]) / h * eyeH};
}

// The twins' remap (second clip x = a x + b w, y = c y + d w) for a draw whose game viewport is `v` (on the eye's
// screen), the second view drawn into the focus viewport, `f` the focus picture's rectangle on the eye's screen: a point
// at eye pixel p lands at focus pixel FV.xy + (p - f.xy) * FV.wh / f.wh whatever FV is. For v = the whole eye this is
// sqvfr::multi_view_remap(eye edges, focus edges). Out: a, b, c, d.
inline bool w2_remap(const W2Rect& v, const W2Rect& f, float (&abcd)[4]) {
    abcd[0] = 1, abcd[1] = 0, abcd[2] = 1, abcd[3] = 0;
    if (!(f.w > 0) || !(f.h > 0) || !(v.w > 0) || !(v.h > 0))
        return false;
    abcd[0] = v.w / f.w;
    abcd[1] = (2 * (v.x - f.x) + v.w) / f.w - 1;
    abcd[2] = v.h / f.h;
    abcd[3] = 1 - (2 * (v.y - f.y) + v.h) / f.h;
    return true;
}

// Where an eye pixel lands in the focus viewport (the transform the remap makes).
inline void w2_eye_to_focus(float px, float py, const W2Rect& f, const W2Rect& fv, float& qx, float& qy) {
    qx = fv.x + (px - f.x) * (fv.w / f.w);
    qy = fv.y + (py - f.y) * (fv.h / f.h);
}

// The game's scissor rect (left, top, right, bottom on the eye's screen) for the second view: the same part of the
// picture in the focus viewport, clamped to it (whole pixels, outward). An empty result is a valid rect drawing nothing.
inline void w2_scissor(const long (&in)[4], const W2Rect& f, const W2Rect& fv, long (&out)[4]) {
    float x0, y0, x1, y1;
    w2_eye_to_focus(static_cast<float>(in[0]), static_cast<float>(in[1]), f, fv, x0, y0);
    w2_eye_to_focus(static_cast<float>(in[2]), static_cast<float>(in[3]), f, fv, x1, y1);
    const float lx = fv.x, ly = fv.y, hx = fv.x + fv.w, hy = fv.y + fv.h;
    out[0] = static_cast<long>(std::floor(std::clamp(x0, lx, hx)));
    out[1] = static_cast<long>(std::floor(std::clamp(y0, ly, hy)));
    out[2] = static_cast<long>(std::ceil(std::clamp(x1, lx, hx)));
    out[3] = static_cast<long>(std::ceil(std::clamp(y1, ly, hy)));
    out[2] = std::max(out[2], out[0]);
    out[3] = std::max(out[3], out[1]);
}

// The focus rectangle on the eye in whole pixels, clipped to the eye (the fit's region): x, y, width, height.
inline bool w2_fit_rect(const W2Rect& f, uint32_t eyeW, uint32_t eyeH, uint32_t (&out)[4]) {
    const long x0 = std::max(0L, static_cast<long>(std::floor(f.x))), y0 = std::max(0L, static_cast<long>(std::floor(f.y)));
    const long x1 = std::min(static_cast<long>(eyeW), static_cast<long>(std::ceil(f.x + f.w))),
               y1 = std::min(static_cast<long>(eyeH), static_cast<long>(std::ceil(f.y + f.h)));
    if (x1 - x0 < 8 || y1 - y0 < 8)
        return false;
    out[0] = static_cast<uint32_t>(x0);
    out[1] = static_cast<uint32_t>(y0);
    out[2] = static_cast<uint32_t>(x1 - x0);
    out[3] = static_cast<uint32_t>(y1 - y0);
    return true;
}

// The self-checks' rectangles (x, y, width, height): A the eye's whole pixels inside the focus picture's rectangle (and
// the eye), B the same part of the focus view, whole pixels (rounded), inside it, from (`bx`, `by`) (the focus
// viewport's origin in the room, or 0,0 in the focus picture's own texture). False: too little of it on the eye.
inline bool w2_compare_rects(const W2Rect& f, const W2Rect& fv, uint32_t eyeW, uint32_t eyeH, float bx, float by,
                             int32_t (&a)[4], int32_t (&b)[4]) {
    if (!(f.w > 0) || !(f.h > 0))
        return false;
    const float x0 = std::max(0.0f, std::ceil(f.x)), y0 = std::max(0.0f, std::ceil(f.y));
    const float x1 = std::min(static_cast<float>(eyeW), std::floor(f.x + f.w)),
                y1 = std::min(static_cast<float>(eyeH), std::floor(f.y + f.h));
    if (x1 - x0 < 8 || y1 - y0 < 8)
        return false;
    const float sx = fv.w / f.w, sy = fv.h / f.h;
    const float u0 = std::clamp(std::round((x0 - f.x) * sx), 0.0f, fv.w), v0 = std::clamp(std::round((y0 - f.y) * sy), 0.0f, fv.h);
    const float u1 = std::clamp(std::round((x1 - f.x) * sx), 0.0f, fv.w), v1 = std::clamp(std::round((y1 - f.y) * sy), 0.0f, fv.h);
    a[0] = static_cast<int32_t>(x0);
    a[1] = static_cast<int32_t>(y0);
    a[2] = static_cast<int32_t>(x1 - x0);
    a[3] = static_cast<int32_t>(y1 - y0);
    b[0] = static_cast<int32_t>(bx + u0);
    b[1] = static_cast<int32_t>(by + v0);
    b[2] = static_cast<int32_t>(u1 - u0);
    b[3] = static_cast<int32_t>(v1 - v0);
    return b[2] >= 8 && b[3] >= 8;
}

// ---- The atlas the core composes from ----

// Each view in a cell (`cw` x `ch`, the larger of the eye's and the focus view's sizes): the eyes on the top row, each
// eye's focus view under it. uv: each view's region (u0, v0, du, dv; views 0-1 the eyes, 2-3 their focus views).
struct W2Atlas {
    uint32_t cw = 0, ch = 0, w = 0, h = 0;
    float uv[4][4] = {};
};

// `cellW` x `cellH` (0.9.1): the cell at least that size, the largest focus view the launch can draw (the room's), so
// the atlas keeps one size while the focus size changes live: never made again then, and the core's compositor sees
// the same cell every frame (qvfr_target_sizes; its focus_layer swapchain made once, at that size).
inline W2Atlas w2_atlas_layout(const uint32_t (&eyeW)[2], const uint32_t (&eyeH)[2], uint32_t focusW, uint32_t focusH,
                               uint32_t cellW = 0, uint32_t cellH = 0) {
    W2Atlas a;
    a.cw = std::max({eyeW[0], eyeW[1], focusW, cellW});
    a.ch = std::max({eyeH[0], eyeH[1], focusH, cellH});
    a.w = 2 * a.cw;
    a.h = 2 * a.ch;
    const float aw = static_cast<float>(a.w), ah = static_cast<float>(a.h);
    for (int v = 0; v < 2; ++v) {
        const float x = static_cast<float>(v * a.cw);
        const float eye[4] = {x / aw, 0.0f, eyeW[v] / aw, eyeH[v] / ah};
        const float focus[4] = {x / aw, a.ch / ah, focusW / aw, focusH / ah};
        std::memcpy(a.uv[v], eye, sizeof(eye));
        std::memcpy(a.uv[v + 2], focus, sizeof(focus));
    }
    return a;
}

// ---- The colour transfer (the shader's reference: the same bins, the same fill) ----

inline constexpr int kW2Bins = 64;              // per channel
inline constexpr float kW2LogMin = -14.0f;      // log2 of the darkest colour binned (lower ones in bin 0)
inline constexpr float kW2LogMax = 8.0f;        // log2 of the brightest (higher ones in the last bin)
inline constexpr float kW2Fixed = 1024.0f;      // the fit's sums in fixed point (a final 0..1 x 1024: 660 000 pixels fit)
inline constexpr uint32_t kW2MinCount = 4;      // pixels a bin needs to be used (else filled from its neighbours)
inline constexpr int kW2Grid = 16;              // the residual's cells across and down the focus rectangle

// The bin of a pre-post colour channel `v` (linear HDR).
inline int w2_bin(float v) {
    const float l = std::log2(std::max(v, 1e-7f));
    const float t = (l - kW2LogMin) / (kW2LogMax - kW2LogMin) * kW2Bins;
    return std::clamp(static_cast<int>(std::floor(t)), 0, kW2Bins - 1);
}

// One curve a channel: the final value (0..1, as stored) at each bin's centre.
struct W2Curve {
    float y[3][kW2Bins] = {};
    uint32_t used[3] = {};  // bins with at least kW2MinCount pixels
};

// One channel's curve made non-decreasing: the least-squares fit with equal weights a bin (pool adjacent violators: a
// run that goes down takes its mean). A brighter scene colour must never come out darker: a channel bent down in a
// bright sky turned it purple or black, and a fit flattened by bloom looked foggy. (recon: ac/pure-exposure)
inline void w2_isotonic(float (&y)[kW2Bins]) {
    float pv[kW2Bins];
    uint32_t pw[kW2Bins];
    uint32_t n = 0;
    for (int i = 0; i < kW2Bins; ++i) {
        float v = y[i];
        uint32_t w = 1;
        while (n > 0 && pv[n - 1] > v) {  // (the same steps as kW2IsotonicHlsl: the GPU's curve within rounding)
            --n;
            v = (pv[n] * static_cast<float>(pw[n]) + v * static_cast<float>(w)) / static_cast<float>(pw[n] + w);
            w += pw[n];
        }
        pv[n] = v;
        pw[n] = w;
        ++n;
    }
    int at = 0;
    for (uint32_t k = 0; k < n; ++k)
        for (uint32_t j = 0; j < pw[k]; ++j) y[at++] = pv[k];
}

// w2_isotonic on the GPU (kW2Shaders' Curve and CurveQ, and the WARP parity test): over `gv`, one thread of the group.
inline constexpr char kW2IsotonicHlsl[] = R"(
#ifndef BINS
#define BINS 64
#endif
groupshared float gv[BINS];
void Isotonic() {
    float pv[BINS];
    uint pw[BINS];
    uint n = 0;
    for (uint i = 0; i < BINS; ++i) {
        float v = gv[i];
        uint w = 1;
        while (n > 0 && pv[n - 1] > v) {
            --n;
            v = (pv[n] * (float)pw[n] + v * (float)w) / (float)(pw[n] + w);
            w += pw[n];
        }
        pv[n] = v;
        pw[n] = w;
        ++n;
    }
    uint at = 0;
    for (uint k = 0; k < n; ++k)
        for (uint j = 0; j < pw[k]; ++j)
            gv[at++] = pv[k];
}
)";

// The bins' sums (fixed point) and counts to a curve: a bin with too few pixels takes the linear interpolation of its
// nearest used neighbours (or the nearer one's value at the ends); a channel with none maps to its own value, clamped.
// `monotone` (ac_w2_monotone): each channel then made non-decreasing (w2_isotonic).
inline W2Curve w2_curve(const uint32_t (&sums)[3][kW2Bins], const uint32_t (&counts)[3][kW2Bins],
                        bool monotone = true) {
    W2Curve c;
    for (int ch = 0; ch < 3; ++ch) {
        float y[kW2Bins];
        bool ok[kW2Bins];
        for (int b = 0; b < kW2Bins; ++b) {
            ok[b] = counts[ch][b] >= kW2MinCount;
            y[b] = ok[b] ? static_cast<float>(sums[ch][b]) / (static_cast<float>(counts[ch][b]) * kW2Fixed) : 0.0f;
            c.used[ch] += ok[b] ? 1 : 0;
        }
        for (int b = 0; b < kW2Bins; ++b) {
            if (ok[b]) {
                c.y[ch][b] = y[b];
                continue;
            }
            int l = b - 1, r = b + 1;
            while (l >= 0 && !ok[l])
                --l;
            while (r < kW2Bins && !ok[r])
                ++r;
            if (l >= 0 && r < kW2Bins)
                c.y[ch][b] = y[l] + (y[r] - y[l]) * static_cast<float>(b - l) / static_cast<float>(r - l);
            else if (l >= 0)
                c.y[ch][b] = y[l];
            else if (r < kW2Bins)
                c.y[ch][b] = y[r];
            else  // nothing fitted: the colour as it is (the bin's centre), clamped
                c.y[ch][b] = std::clamp(
                    std::exp2(kW2LogMin + (b + 0.5f) * (kW2LogMax - kW2LogMin) / kW2Bins), 0.0f, 1.0f);
        }
        if (monotone) w2_isotonic(c.y[ch]);
    }
    return c;
}

// ---- The low-quantile fit (ac_w2_fit 1, the default) ----
//
// The game's glare and bloom are added on top of the scene (YEBIS screen-blends its glare in the tone pass), so where a
// strong light glows (Custom Shaders Patch's emissive rev LEDs) a bin's MEAN final is lifted in that light's colour and
// the curve tints every pixel of the box with it. The pixels the glow doesn't reach are the lower part of each bin's
// final values: each bin's curve value is a low quantile of them instead, paired with the same quantile of the bin's
// "before" values (so a bin's spread doesn't shift the curve), resampled at the bins' centres. The residual then
// carries the glow where it is. (recon: ac/emissive-green-focus)
inline constexpr float kW2Quantile = 0.25f;  // a clean pixel's value while under 3/4 of a bin glows (ac_w2_test)
inline constexpr int kW2PostLevels = 64;     // a bin's final values in levels of 4 8-bit steps (count + offsets)
inline constexpr int kW2PreSubs = 16;        // a bin's "before" values in sixteenths of the bin
inline constexpr uint32_t kW2QPreBase = 3u * kW2Bins * kW2PostLevels * 2;  // the "before" counts' first word
inline constexpr uint32_t kW2QAccWords = kW2QPreBase + 3u * kW2Bins * kW2PreSubs;

// A pre-post channel's bin and its sixteenth of the bin (below the first bin: its first; above the last: its last).
inline void w2_bin_sub(float v, int& bin, int& sub) {
    const float l = std::log2(std::max(v, 1e-7f));
    const float t = (l - kW2LogMin) / (kW2LogMax - kW2LogMin) * kW2Bins;
    bin = std::clamp(static_cast<int>(std::floor(t)), 0, kW2Bins - 1);
    sub = std::clamp(static_cast<int>(std::floor((t - static_cast<float>(bin)) * kW2PreSubs)), 0, kW2PreSubs - 1);
}

// One pixel's channel into the quantile fit's words (the shader's layout: per channel, bin and level a count and the
// sum of the 8-bit values' offsets in the level; then per channel, bin and sixteenth a count).
inline void w2_accumulate(uint32_t* acc, int ch, float pre, float post) {
    int b, s;
    w2_bin_sub(pre, b, s);
    const uint32_t q = static_cast<uint32_t>(std::clamp(post, 0.0f, 1.0f) * 255.0f + 0.5f);
    const uint32_t at = ((static_cast<uint32_t>(ch) * kW2Bins + b) * kW2PostLevels + (q >> 2)) * 2;
    acc[at] += 1;
    acc[at + 1] += q & 3;
    acc[kW2QPreBase + (static_cast<uint32_t>(ch) * kW2Bins + b) * kW2PreSubs + s] += 1;
}

// The value (8-bit steps) at share `f` (0..1) of level `l`'s pixels whose offsets average `meanOff`. `spread` (a
// neighbouring level holds pixels too: part of a wider spread): uniform round the mean, as wide as the level allows;
// else (a level alone: concentrated values) the two 8-bit values either side of the mean, each over its own step.
inline float w2_in_level(int l, float meanOff, float f, bool spread) {
    const float m = 4.0f * static_cast<float>(l) + meanOff;
    if (spread) {
        const float h = std::min(m - (4.0f * static_cast<float>(l) - 0.5f), (4.0f * static_cast<float>(l) + 3.5f) - m);
        return m - h + 2 * h * f;
    }
    const float lo = std::floor(m), wLo = 1.0f - (m - lo);
    return f < wLo ? lo - 0.5f + f / wLo : lo + 0.5f + (f - wLo) / (1.0f - wLo);
}

// The quantile fit's words to a curve. Each bin with at least kW2MinCount pixels gives a point: x its "before" values'
// kW2Quantile-th quantile (in bins, uniform within a sixteenth), y its final values' (w2_in_level within the level the
// quantile falls in). The curve at each bin's centre: linear between the points either side of it, flat past the ends;
// no point at all: the colour as it is (as w2_curve). `monotone` (ac_w2_monotone, the default): then made non-decreasing
// as the mean fit's (w2_isotonic): a grade that bends a channel down is rare, a fit that does it by spatial post (bloom
// over a bright sky, a weather script's exposure pass) turned colours negative. (recon: ac/pure-exposure)
inline W2Curve w2_curve_quantile(const uint32_t* acc, bool monotone = true) {
    W2Curve c;
    for (int ch = 0; ch < 3; ++ch) {
        float px[kW2Bins], py[kW2Bins];
        bool ok[kW2Bins];
        for (int b = 0; b < kW2Bins; ++b) {
            const uint32_t base = ((static_cast<uint32_t>(ch) * kW2Bins + b) * kW2PostLevels) * 2;
            uint32_t n = 0;
            for (int l = 0; l < kW2PostLevels; ++l)
                n += acc[base + l * 2];
            ok[b] = n >= kW2MinCount;
            px[b] = static_cast<float>(b) + 0.5f;
            py[b] = 0;
            c.used[ch] += ok[b] ? 1 : 0;
            if (!ok[b])
                continue;
            const float target = kW2Quantile * static_cast<float>(n);
            float cum = 0;
            for (int l = 0; l < kW2PostLevels; ++l) {
                const float k = static_cast<float>(acc[base + l * 2]);
                if (k == 0)
                    continue;
                if (cum + k > target) {
                    const bool spread = (l > 0 && acc[base + (l - 1) * 2]) ||
                                        (l + 1 < kW2PostLevels && acc[base + (l + 1) * 2]);
                    py[b] = w2_in_level(l, static_cast<float>(acc[base + l * 2 + 1]) / k, (target - cum) / k, spread) /
                            255.0f;
                    break;
                }
                cum += k;
            }
            const uint32_t pre = kW2QPreBase + (static_cast<uint32_t>(ch) * kW2Bins + b) * kW2PreSubs;
            cum = 0;
            for (int s = 0; s < kW2PreSubs; ++s) {
                const float k = static_cast<float>(acc[pre + s]);
                if (k == 0)
                    continue;
                if (cum + k > target) {
                    px[b] = static_cast<float>(b) + (static_cast<float>(s) + (target - cum) / k) / kW2PreSubs;
                    break;
                }
                cum += k;
            }
        }
        for (int b = 0; b < kW2Bins; ++b) {
            const float centre = static_cast<float>(b) + 0.5f;
            int l = -1, r = -1;
            if (ok[b])
                (px[b] <= centre ? l : r) = b;
            for (int i = b - 1; l < 0 && i >= 0; --i)
                if (ok[i])
                    l = i;
            for (int i = b + 1; r < 0 && i < kW2Bins; ++i)
                if (ok[i])
                    r = i;
            if (l >= 0 && r >= 0)
                c.y[ch][b] = py[l] + (py[r] - py[l]) * (centre - px[l]) / (px[r] - px[l]);
            else if (l >= 0)
                c.y[ch][b] = py[l];
            else if (r >= 0)
                c.y[ch][b] = py[r];
            else
                c.y[ch][b] = std::clamp(std::exp2(kW2LogMin + centre * (kW2LogMax - kW2LogMin) / kW2Bins), 0.0f, 1.0f);
        }
        if (monotone) w2_isotonic(c.y[ch]);
    }
    return c;
}

// The fit on the CPU (tests): `pre` and `post` `n` RGB triples (post 0..1 as stored). `lowQuantile` as ac_w2_fit,
// `monotone` as ac_w2_monotone.
inline W2Curve w2_fit(const float* pre, const float* post, size_t n, bool lowQuantile = true, bool monotone = true) {
    if (lowQuantile) {
        std::vector<uint32_t> acc(kW2QAccWords, 0);
        for (size_t i = 0; i < n; ++i)
            for (int ch = 0; ch < 3; ++ch)
                w2_accumulate(acc.data(), ch, pre[i * 3 + ch], post[i * 3 + ch]);
        return w2_curve_quantile(acc.data(), monotone);
    }
    uint32_t sums[3][kW2Bins] = {}, counts[3][kW2Bins] = {};
    for (size_t i = 0; i < n; ++i)
        for (int ch = 0; ch < 3; ++ch) {
            const int b = w2_bin(pre[i * 3 + ch]);
            sums[ch][b] += static_cast<uint32_t>(std::clamp(post[i * 3 + ch], 0.0f, 1.0f) * kW2Fixed + 0.5f);
            ++counts[ch][b];
        }
    return w2_curve(sums, counts, monotone);
}

// The curve at `v`: linear between the bins' centres (flat past the first and last).
inline float w2_apply(const W2Curve& c, int ch, float v) {
    const float l = std::log2(std::max(v, 1e-7f));
    const float t = (l - kW2LogMin) / (kW2LogMax - kW2LogMin) * kW2Bins - 0.5f;
    const float tc = std::clamp(t, 0.0f, static_cast<float>(kW2Bins - 1));
    const int i0 = std::min(static_cast<int>(std::floor(tc)), kW2Bins - 2);
    const float f = tc - static_cast<float>(i0);
    return c.y[ch][i0] + (c.y[ch][i0 + 1] - c.y[ch][i0]) * f;
}

// ---- The self-checks (compare_regions's numbers) ----

// The focus picture against the eye's final over the focus rectangle (B / A, B resampled to A's size): a colour transfer
// at another density, so looser than W1's same-camera check.
inline constexpr double kW2FocusBrightness = 0.05;  // |brightness ratio - 1|
inline constexpr double kW2FocusCellMedian = 0.05;  // |cell median ratio - 1|
inline constexpr double kW2FocusDiffering = 15.0;   // cells off the brightness ratio by more than 10%, percent
// The room's scene colour (the focus camera) against the eye's over the same rectangle, before any post: the same scene
// at two densities.
inline constexpr double kW2SceneBrightness = 0.03;
inline constexpr double kW2SceneCellMedian = 0.03;
inline constexpr double kW2SceneDiffering = 10.0;

inline bool w2_compare_pass(bool focus, double brightness, double cellMedian, double differingPct, int dx, int dy) {
    const double b = focus ? kW2FocusBrightness : kW2SceneBrightness, m = focus ? kW2FocusCellMedian : kW2SceneCellMedian,
                 d = focus ? kW2FocusDiffering : kW2SceneDiffering;
    return std::isfinite(brightness) && std::isfinite(cellMedian) && std::fabs(brightness - 1.0) <= b &&
           std::fabs(cellMedian - 1.0) <= m && differingPct <= d && dx == 0 && dy == 0;
}

// One kind's compares: PASS / FAIL counts, the worst numbers, the alignments seen off 0,0.
struct W2Compares {
    uint64_t pass = 0, fail = 0, misaligned = 0;
    double worstBrightness = 1, worstCellMedian = 1, worstDiffering = 0;
    void add(double brightness, double cellMedian, double differing, int dx, int dy, bool ok) {
        (ok ? pass : fail) += 1;
        misaligned += dx != 0 || dy != 0 ? 1 : 0;
        if (std::fabs(brightness - 1.0) > std::fabs(worstBrightness - 1.0))
            worstBrightness = brightness;
        if (std::fabs(cellMedian - 1.0) > std::fabs(worstCellMedian - 1.0))
            worstCellMedian = cellMedian;
        worstDiffering = std::max(worstDiffering, differing);
    }
    std::string text(const char* what) const {
        if (!pass && !fail)
            return printf_string("%s not compared yet", what);
        return printf_string("%s %llu/%llu PASS (worst: brightness %.4f, cell median %.4f, differing %.2f%%; alignment "
                             "off 0,0 in %llu)",
                             what, static_cast<unsigned long long>(pass), static_cast<unsigned long long>(pass + fail),
                             worstBrightness, worstCellMedian, worstDiffering, static_cast<unsigned long long>(misaligned));
    }
};

// ---- The verdict ----

struct W2Tally {
    uint64_t sceneFrames = 0;
    uint64_t composed = 0;        // frames handed to the core with four views
    uint64_t notComposed = 0;     // frames the atlas was refused (each reason said in the log)
    uint64_t reused = 0;          // A/B frames composed with the focus picture of the frame before
    bool eyeOrderSeen = false;    // which eye the game submits as which view, seen from OpenComposite's copies
    bool eyeOrderAssumed = false; // ... or assumed (the first drawn eye the left)
    bool fits = true;             // the focus viewport fits the room
    uint32_t focusW = 0, focusH = 0, roomW = 0;
    double density = 0;           // the focus view's pixels per eye pixel across
    W2Compares focus, scene;
    double cpuMs = 0;             // W2's own CPU time a frame (the snapshots, the atlas, the record)
    double gpuTransferMs = 0;     // the snapshots and the transfer, a frame (timed frames)
    uint64_t gpuTransferFrames = 0;
    // W1's (the doubling it rides on)
    double coverage = 0;
    double gpuOn = 0, gpuOff = 0;
    uint64_t gpuOnFrames = 0, gpuOffFrames = 0;
    uint64_t positionNoTwin = 0;
    int projection = 0;           // the game's projection against the recorded eye edges: 0 not read, 1 match, 2 MISMATCH
};

inline constexpr double kW2MinCoverage = 99.0;
inline constexpr uint64_t kW2MinCompares = 2;

// "W2: ... -> PASS" or "-> CHECK (what failed)". PASS: the focus viewport fits, at least 99% of the scene draws doubled,
// no doubled draw reading SV_Position without its twin, the eye order seen, frames composed, and at least two compares of
// each kind, all PASS.
inline std::string w2_verdict(const W2Tally& t, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    if (!t.fits)
        fail(printf_string("the focus view %ux%u doesn't fit the room (%u wide)", t.focusW, t.focusH, t.roomW));
    if (t.coverage < kW2MinCoverage)
        fail(printf_string("%.1f%% of scene draws doubled (under %.0f%%: W1's eye-alone reasons)", t.coverage,
                           kW2MinCoverage));
    if (t.positionNoTwin)
        fail(printf_string("%llu doubled draws whose pixel shader reads SV_Position without a twin",
                           static_cast<unsigned long long>(t.positionNoTwin)));
    if (!t.eyeOrderSeen)
        fail(t.eyeOrderAssumed ? "the eye order ASSUMED (no copy of an eye's final into its swapchain seen)"
                               : "the eye order not known");
    if (!t.composed)
        fail("no frame composed with four views");
    if (t.projection == 2)
        fail("the game's projection isn't the recorded eye edges (the \"W2 projection check\" line)");
    if (t.focus.fail || t.scene.fail)
        fail(printf_string("compares failed: focus picture %llu, scene colour %llu",
                           static_cast<unsigned long long>(t.focus.fail), static_cast<unsigned long long>(t.scene.fail)));
    if (t.focus.pass < kW2MinCompares || t.scene.pass < kW2MinCompares)
        fail(printf_string("too few compares yet (focus %llu, scene %llu PASS; %llu of each wanted)",
                           static_cast<unsigned long long>(t.focus.pass), static_cast<unsigned long long>(t.scene.pass),
                           static_cast<unsigned long long>(kW2MinCompares)));
    pass = failed.empty();
    const std::string gpu =
        t.gpuOnFrames && t.gpuOffFrames
            ? printf_string("GPU: the scene parts +%.3f ms with the focus view (%.3f vs %.3f, %llu/%llu A/B frames)",
                            t.gpuOn - t.gpuOff, t.gpuOn, t.gpuOff, static_cast<unsigned long long>(t.gpuOnFrames),
                            static_cast<unsigned long long>(t.gpuOffFrames))
        : t.gpuOnFrames ? printf_string("GPU: the scene parts %.3f ms with the focus view (no A/B yet)", t.gpuOn)
                        : std::string("GPU: the scene parts not timed yet");
    return printf_string(
        "W2: the focus view %ux%u in the room (%.2fx the eye's density), %llu of %llu scene frames composed (%llu "
        "refused, %llu A/B frames with the picture of the frame before), eye order %s, doubled %.1f%% of scene draws; "
        "%s; %s; %s, the transfer %s; CPU %.3f ms a frame -> %s",
        t.focusW, t.focusH, t.density, static_cast<unsigned long long>(t.composed),
        static_cast<unsigned long long>(t.sceneFrames), static_cast<unsigned long long>(t.notComposed),
        static_cast<unsigned long long>(t.reused),
        t.eyeOrderSeen ? "seen" : t.eyeOrderAssumed ? "ASSUMED" : "unknown", t.coverage,
        t.focus.text("focus picture vs the eye's final").c_str(), t.scene.text("room vs eye scene colour").c_str(),
        gpu.c_str(),
        t.gpuTransferFrames ? printf_string("%.3f ms a frame (%llu timed)", t.gpuTransferMs,
                                            static_cast<unsigned long long>(t.gpuTransferFrames))
                                  .c_str()
                            : "not timed yet",
        t.cpuMs,
        pass ? "PASS (the focus view composed; its look a colour transfer of the eye's post)"
             : ("CHECK (" + failed + ")").c_str());
}

// ---- The FOV crop (0.9.2) ----
//
// With the core's FOV crop ([crop], GameFeatures::fovCrop) the layer locates each eye cropped (layer/views.cpp
// crop_fov): OpenComposite hands the game that narrower frustum and the layer offers the periphery's size over the kept
// share (the record's eye edges are the cropped eye). The box keeps its angular size (the core's box share is of the
// cropped view: fov_crop.h cropped_share) and, with the crop on, stays inside the cropped view: a box past an edge would
// draw focus pixels where the headset shows black.

// w2_keep_boxes_inside (W2BoxKeep): mod_box_keep.h (std only, so the core's side of the live crop uses it too).

// The self-check's crop line (ac_checks): the frustum the game drew with (its cbCamera projection's first row and column:
// P00 = 2 / (R - L), P02 = (R + L) / (R - L), P11 = 2 / (U - D), P12 = (U + D) / (U - D), sizes and signs aside as
// W2's projection check takes them) against the cropped eye the layer located (`eye`: left, right, up, down) and, from
// the launch's kept shares (`keptW` x `keptH`, 1 x 1 without a crop), the uncropped eye it was cut from. PASS: the
// game's frustum is the located one within 2% (the crop reached the game: it drew the narrower view the layer composes).
struct W2CropCheck {
    bool pass = false;
    double gameW = 0, gameH = 0, gameOx = 0, gameOy = 0;  // tangent width and height, centre offsets (signs aside)
    double eyeW = 0, eyeH = 0, eyeOx = 0, eyeOy = 0;
    double fullW = 0, fullH = 0;  // the uncropped eye's tangent width and height (eyeW / keptW ...)
};

inline W2CropCheck w2_crop_check(const float (&proj)[8], const float (&eye)[4], double keptW, double keptH) {
    W2CropCheck c;
    const double p00 = std::fabs(proj[0]), p11 = std::fabs(proj[5]);
    c.gameW = p00 > 0 ? 2.0 / p00 : 0;
    c.gameH = p11 > 0 ? 2.0 / p11 : 0;
    c.gameOx = std::fabs(proj[2]);
    c.gameOy = std::fabs(proj[6]);
    c.eyeW = static_cast<double>(eye[1]) - eye[0];
    c.eyeH = static_cast<double>(eye[2]) - eye[3];
    c.eyeOx = c.eyeW > 0 ? std::fabs((static_cast<double>(eye[1]) + eye[0]) / c.eyeW) : 0;
    c.eyeOy = c.eyeH > 0 ? std::fabs((static_cast<double>(eye[2]) + eye[3]) / c.eyeH) : 0;
    c.fullW = keptW > 0 ? c.eyeW / keptW : 0;
    c.fullH = keptH > 0 ? c.eyeH / keptH : 0;
    const auto near_ = [](double a, double b) { return std::fabs(a - b) <= 0.02 * std::fabs(b) + 1e-3; };
    c.pass = c.gameW > 0 && c.gameH > 0 && c.eyeW > 0 && c.eyeH > 0 && near_(c.gameW, c.eyeW) && near_(c.gameH, c.eyeH) &&
             near_(c.gameOx, c.eyeOx) && near_(c.gameOy, c.eyeOy);
    return c;
}

inline std::string w2_crop_check_text(const W2CropCheck& c, double keptW, double keptH) {
    return printf_string("the game drew tangents %.4f x %.4f (centre offsets %.4f, %.4f; cbCamera), the layer located the "
                         "eye %.4f x %.4f (%.4f, %.4f), the launch's crop keeping %.3f x %.3f of the uncropped eye "
                         "%.4f x %.4f -> %s",
                         c.gameW, c.gameH, c.gameOx, c.gameOy, c.eyeW, c.eyeH, c.eyeOx, c.eyeOy, keptW, keptH, c.fullW,
                         c.fullH,
                         c.pass ? "PASS (the game drew the cropped view the layer composes)"
                                : "FAIL (the game's frustum isn't the located one: the picture would be placed off)");
}

// ---- The eyes' source: the game's own eye images, not the released swapchain images ----
//
// The core hands the atlas the swapchain images after xrReleaseSwapchainImage; a runtime may already share them with
// its compositor (Varjo's read back black). The atlas reads each eye from the image OpenComposite copied into it.

enum class W2EyeSource : uint8_t { Swapchain = 0, Direct = 1, Held = 2 };

inline const char* w2_eye_source_name(W2EyeSource s) {
    return s == W2EyeSource::Direct ? "direct" : s == W2EyeSource::Held ? "held copy" : "swapchain";
}

// One copy of an eye's final into a submitted image (SqvfrCopyCall's numbers).
struct W2EyeCopy {
    bool whole = true;     // CopyResource, or CopySubresourceRegion without a box: the source's whole subresource
    uint32_t box[4] = {};  // else the source's box: left, top, right, bottom
    uint32_t dstX = 0, dstY = 0;
    uint32_t srcSub = 0, dstSub = 0;
};

// The submitted rectangle `rect` (x, y, width, height on the submitted image) as a box (left, top, right, bottom) on the
// copy's source of `srcW` x `srcH`. False when any of it wasn't copied there (or another subresource was).
inline bool w2_eye_copy_box(const W2EyeCopy& c, uint32_t srcW, uint32_t srcH, const int32_t (&rect)[4],
                            uint32_t (&out)[4]) {
    if (c.srcSub || c.dstSub || rect[0] < 0 || rect[1] < 0 || rect[2] <= 0 || rect[3] <= 0) return false;
    uint32_t l = 0, t = 0, r = srcW, b = srcH;
    if (!c.whole) {
        l = c.box[0];
        t = c.box[1];
        r = c.box[2];
        b = c.box[3];
        if (r <= l || b <= t || r > srcW || b > srcH) return false;
    }
    const int64_t x0 = static_cast<int64_t>(rect[0]) - c.dstX, y0 = static_cast<int64_t>(rect[1]) - c.dstY;
    if (x0 < 0 || y0 < 0 || x0 + rect[2] > static_cast<int64_t>(r - l) || y0 + rect[3] > static_cast<int64_t>(b - t))
        return false;
    out[0] = l + static_cast<uint32_t>(x0);
    out[1] = t + static_cast<uint32_t>(y0);
    out[2] = out[0] + static_cast<uint32_t>(rect[2]);
    out[3] = out[1] + static_cast<uint32_t>(rect[3]);
    return true;
}

// What is known about one submitted image at xrEndFrame.
struct W2EyeSourceFacts {
    uint32_t setting = 0;    // ac_w2_eye_source
    bool copySeen = false;   // a copy of the game's eye final into this image since the last xrEndFrame
    bool mapped = false;     // the submitted rectangle inside that copy (w2_eye_copy_box)
    bool formatOk = false;   // the final single-sampled, in the submitted images' format family
    bool rewritten = false;  // the final drawn, cleared or copied into after that copy
    bool heldMode = false;   // the session reads held copies (ac_w2_eye_source 2, or a rewrite seen before)
    bool heldReady = false;  // the held copy made at that copy
};

struct W2EyeSourceChoice {
    W2EyeSource source = W2EyeSource::Swapchain;
    const char* why = "";
};

// Where the atlas reads an eye: the game's final itself (direct: no GPU cost), a copy of it held at OpenComposite's
// copy (the final can't be trusted at xrEndFrame), or the swapchain image when the source isn't known.
inline W2EyeSourceChoice w2_eye_source(const W2EyeSourceFacts& f) {
    if (f.setting == 1)
        return {W2EyeSource::Swapchain, "ac_w2_eye_source 1: the swapchain images forced (the 0.9.25 read, an A/B)"};
    if (!f.copySeen)
        return {W2EyeSource::Swapchain, "no copy of the game's eye image into it seen since the last xrEndFrame"};
    if (!f.mapped) return {W2EyeSource::Swapchain, "the submitted rectangle isn't inside OpenComposite's copy"};
    if (!f.formatOk)
        return {W2EyeSource::Swapchain,
                "the game's eye image isn't single-sampled in the submitted images' format family"};
    if (f.heldMode)
        return f.heldReady
                   ? W2EyeSourceChoice{W2EyeSource::Held, f.setting == 2 ? "ac_w2_eye_source 2: the held copy forced"
                                                                         : "the game's eye image was written after "
                                                                           "OpenComposite's copy in an earlier frame"}
                   : W2EyeSourceChoice{W2EyeSource::Swapchain, "the held copy wasn't made at that copy"};
    if (f.rewritten)
        return {W2EyeSource::Swapchain,
                "the game's eye image was written after OpenComposite's copy (a held copy from "
                "the next frame on)"};
    return {W2EyeSource::Direct, "the game's eye image intact since OpenComposite's copy"};
}

}  // namespace acmod
