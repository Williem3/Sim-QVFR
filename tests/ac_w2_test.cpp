// Assetto Corsa's mod, W2's pure parts (src/games/ac/mod_w2_logic.h, 0.5.0): its settings; the focus view's geometry
// (the box's edges, its picture on the eye, the focus viewport in the room, the twins' remap against the SDK's
// multi_view_remap and against the pixel mapping it must make, for the eye's whole viewport and another one, the
// scissor mapped and clamped, the fit's rectangle); the atlas the core composes from; the colour transfer's reference
// (a known per-channel tone curve recovered within an 8-bit step, empty bins filled, nothing fitted = the identity); the
// compare rule and the verdict (PASS, and each CHECK reason).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "games/ac/mod_w2_logic.h"
#include "mod_api/mod_multi_view.hpp"
#include "test_util.h"

using namespace acmod;

int SIM_QVFR_TEST_MAIN() {
    char what[512];
    // ---- Settings ----
    {
        const W2Settings d = w2_settings(-1);
        check(d.on && !d.follow && d.residualPercent == 100 && !d.ab && d.compareEvery == 150 && d.lowQuantile,
              "unset (0.9.0): on (the shipped behaviour), the box fixed without W3, the residual at 100%, no A/B frames, "
              "compares every 150 scene frames (with ac_checks), the low-quantile fit");
        const W2Settings s = w2_settings(1, 1, 999, 0);
        check(s.on && s.follow && s.residualPercent == W2Settings::kMaxResidualPercent && !s.ab && s.lowQuantile,
              "set: as given, the residual clamped to 200%");
        check(!w2_settings(-1, -1, -1, -1, 0).lowQuantile && w2_settings(-1, -1, -1, -1, 1).lowQuantile,
              "ac_w2_fit 0: the mean fit (0.9.3's); 1: the low-quantile fit");
        check(d.monotone && !w2_settings(-1, -1, -1, -1, -1, 0).monotone && w2_settings(-1, -1, -1, -1, -1, 1).monotone,
              "ac_w2_monotone: unset 1 (the curves made non-decreasing), 0 the curves as fitted (0.9.13's)");
    }
    // ---- Geometry ----
    {
        // An off-axis eye (this headset's kind), 2595x2084 at the periphery's 50%; the box 35% of its tangents, centred
        // on the view axis; the focus view 1817x1459 (the native 5190x4168 x 0.35).
        const float eye[4] = {-1.2f, 0.9f, 1.0f, -1.1f};
        float focus[4];
        w2_focus_tan(eye, 0, 0, 0.35, 0.35, focus);
        check(close_to(focus[0], -0.3675, 1e-5) && close_to(focus[1], 0.3675, 1e-5) && close_to(focus[2], 0.3675, 1e-5) &&
                  close_to(focus[3], -0.3675, 1e-5),
              "the box's edges: 0.35 of the eye's tangent width and height round the centre");
        const W2Rect f = w2_on_eye(eye, focus, 2595, 2084);
        std::snprintf(what, sizeof(what), "the focus picture on the eye: %.2f,%.2f %.2fx%.2f", f.x, f.y, f.w, f.h);
        check(close_to(f.x, (1.2 - 0.3675) / 2.1 * 2595, 1e-2) && close_to(f.w, 0.735 / 2.1 * 2595, 1e-2) &&
                  close_to(f.y, (1.0 - 0.3675) / 2.1 * 2084, 1e-2) && close_to(f.h, 0.735 / 2.1 * 2084, 1e-2),
              what);
        const W2Rect fv = w2_focus_viewport(2595, 1817, 1459);
        check(fv.x == 2595 + kW2Gap && fv.y == 0 && fv.w == 1817 && fv.h == 1459 && w2_fits(fv, 2595 + 1840, 2084) &&
                  !w2_fits(fv, 2595 + 1800, 2084) && !w2_fits(fv, 2595 + 1840, 1400),
              "the focus viewport: beside the eye past the gap, its own size; it fits the 1840 room, not 1800 or a lower one");
        // The remap for the eye's whole viewport is the SDK's from the edges.
        float abcd[4];
        check(w2_remap({0, 0, 2595, 2084}, f, abcd), "the remap for the whole eye");
        const sqvfr::MultiViewRemap r = sqvfr::multi_view_remap(eye, focus);
        std::snprintf(what, sizeof(what), "the remap from pixels (%.5f %.5f %.5f %.5f) = multi_view_remap from the edges "
                                          "(%.5f %.5f %.5f %.5f)",
                      abcd[0], abcd[1], abcd[2], abcd[3], r.a, r.b, r.c, r.d);
        check(close_to(abcd[0], r.a, 1e-4) && close_to(abcd[1], r.b, 1e-4) && close_to(abcd[2], r.c, 1e-4) &&
                  close_to(abcd[3], r.d, 1e-4),
              what);
        // Any viewport: a point drawn in viewport v at NDC (x, y) lands, through the remap and the focus viewport, where
        // the eye pixel it shows maps to in the focus view.
        const W2Rect vps[2] = {{0, 0, 2595, 2084}, {100, 50, 1200, 900}};
        double worst = 0;
        for (const W2Rect& v : vps) {
            float k[4];
            w2_remap(v, f, k);
            for (float x = -1; x <= 1.001f; x += 0.25f)
                for (float y = -1; y <= 1.001f; y += 0.25f) {
                    const float px = v.x + (x + 1) / 2 * v.w, py = v.y + (1 - y) / 2 * v.h;  // the eye pixel
                    float qx, qy;
                    w2_eye_to_focus(px, py, f, fv, qx, qy);
                    const float x2 = k[0] * x + k[1], y2 = k[2] * y + k[3];
                    const float sx = fv.x + (x2 + 1) / 2 * fv.w, sy = fv.y + (1 - y2) / 2 * fv.h;  // drawn there
                    worst = std::fmax(worst, std::fmax(std::fabs(sx - qx), std::fabs(sy - qy)));
                }
        }
        std::snprintf(what, sizeof(what), "the remap puts every eye pixel where the focus view shows it, for the eye's "
                                          "viewport and another (worst %.5f pixels)",
                      worst);
        check(worst < 0.02, what);
        // The pixel-position remap from the same rectangles reads a focus pixel as the eye pixel it shows.
        sqvfr::MultiViewPixelRemap pr;
        const float vpf[4] = {fv.x, fv.y, fv.w, fv.h}, onEye[4] = {f.x, f.y, f.w, f.h};
        sqvfr::multi_view_pixel_remap(pr, 0, vpf, onEye);
        float qx, qy;
        w2_eye_to_focus(1000.5f, 800.5f, f, fv, qx, qy);
        const float ex = qx * pr.area[0].scaleOffset[0] + pr.area[0].scaleOffset[2],
                    ey = qy * pr.area[0].scaleOffset[1] + pr.area[0].scaleOffset[3];
        check(close_to(ex, 1000.5, 1e-2) && close_to(ey, 800.5, 1e-2), "the pixel remap undoes the focus mapping");
        // The scissor: the eye's whole rect -> the focus viewport (clamped); a part of it -> its part; one outside -> empty.
        long out[4];
        w2_scissor({0, 0, 2595, 2084}, f, fv, out);
        check(out[0] == 2603 && out[1] == 0 && out[2] == 2603 + 1817 && out[3] == 1459, "the whole eye's scissor: the focus viewport");
        w2_scissor({1200, 900, 1400, 1100}, f, fv, out);
        float ax, ay, bx, by;
        w2_eye_to_focus(1200, 900, f, fv, ax, ay);
        w2_eye_to_focus(1400, 1100, f, fv, bx, by);
        check(out[0] == static_cast<long>(std::floor(ax)) && out[1] == static_cast<long>(std::floor(ay)) &&
                  out[2] == static_cast<long>(std::ceil(bx)) && out[3] == static_cast<long>(std::ceil(by)),
              "a part of the eye's scissor: the same part of the focus view, outward");
        w2_scissor({0, 0, 50, 50}, f, fv, out);
        check(out[2] == out[0] || out[3] == out[1], "a scissor outside the box: empty in the focus view");
        uint32_t fit[4];
        check(w2_fit_rect(f, 2595, 2084, fit) && fit[0] == static_cast<uint32_t>(std::floor(f.x)) &&
                  fit[2] == static_cast<uint32_t>(std::ceil(f.x + f.w)) - fit[0],
              "the fit's rectangle: the focus picture's, whole pixels outward");
        const W2Rect edge = {2500, 2000, 400, 300};
        check(w2_fit_rect(edge, 2595, 2084, fit) && fit[0] == 2500 && fit[2] == 95 && fit[3] == 84,
              "clipped to the eye where the box runs off it");
        check(!w2_fit_rect({2590, 2080, 400, 300}, 2595, 2084, fit), "too little of it on the eye: no fit");
        // The self-checks' rectangles: A the eye's whole pixels inside the focus rectangle, B the matching part of the
        // focus view, inside it (from the focus viewport's origin, or 0,0).
        int32_t ca[4], cb[4];
        check(w2_compare_rects(f, fv, 2595, 2084, fv.x, fv.y, ca, cb) && ca[0] == static_cast<int32_t>(std::ceil(f.x)) &&
                  ca[2] == static_cast<int32_t>(std::floor(f.x + f.w)) - ca[0] && cb[0] >= static_cast<int32_t>(fv.x) &&
                  cb[0] + cb[2] <= static_cast<int32_t>(fv.x + fv.w) && cb[1] + cb[3] <= static_cast<int32_t>(fv.h) &&
                  std::abs(cb[2] - ca[2] * 2) <= 2 && std::abs(cb[3] - ca[3] * 2) <= 2,
              "the compares' rectangles: inside the focus picture on the eye, B inside the focus view, twice A's size");
        check(w2_compare_rects(f, fv, 2595, 2084, 0, 0, ca, cb) && cb[0] >= 0 && cb[0] + cb[2] <= 1817,
              "B from the focus picture's own origin");
    }
    // ---- The atlas ----
    {
        const uint32_t ew[2] = {2595, 2595}, eh[2] = {2084, 2084};
        const W2Atlas a = w2_atlas_layout(ew, eh, 1817, 1459);
        check(a.cw == 2595 && a.ch == 2084 && a.w == 5190 && a.h == 4168, "the atlas: two cells across, two down");
        check(close_to(a.uv[1][0], 0.5, 1e-6) && close_to(a.uv[1][2], 0.5, 1e-6) && close_to(a.uv[2][1], 0.5, 1e-6) &&
                  close_to(a.uv[3][0], 0.5, 1e-6) && close_to(a.uv[3][2], 1817.0 / 5190, 1e-6) &&
                  close_to(a.uv[3][3], 1459.0 / 4168, 1e-6),
              "each view's region: the eyes on top, each focus picture under its eye, at its own size");
        const W2Atlas b = w2_atlas_layout(ew, eh, 3000, 2500);
        check(b.cw == 3000 && b.ch == 2500, "a focus view larger than the eye: the cells its size");
        // 0.9.1: the cell held at the room's largest focus view (2976 x 2084): one atlas size whatever the live focus
        // size, the focus pictures still at their own size in it.
        const W2Atlas c = w2_atlas_layout(ew, eh, 1817, 1459, 2976, 2084);
        const W2Atlas d = w2_atlas_layout(ew, eh, 2520, 2024, 2976, 2084);
        check(c.cw == 2976 && c.ch == 2084 && c.w == 5952 && c.h == 4168 && d.w == c.w && d.h == c.h &&
                  close_to(c.uv[1][0], 0.5, 1e-6) && close_to(c.uv[0][2], 2595.0 / 5952, 1e-6) &&
                  close_to(c.uv[3][0], 0.5, 1e-6) && close_to(c.uv[3][1], 0.5, 1e-6) &&
                  close_to(c.uv[3][2], 1817.0 / 5952, 1e-6) && close_to(d.uv[2][2], 2520.0 / 5952, 1e-6),
              "the cell held at the room's largest focus view: one atlas size, each region at its own size");
    }
    // ---- The transfer's reference ----
    {
        // A per-channel tone curve (x / (1 + x), gamma 1 / 2.2, each channel scaled differently) over HDR colours spread
        // over 12 stops: recovered at 200 test colours within an 8-bit step.
        std::vector<float> pre, post;
        const auto tone = [](float x, int ch) {
            const float s = ch == 0 ? 1.0f : ch == 1 ? 0.9f : 0.75f;
            return std::pow(s * x / (1 + s * x), 1 / 2.2f);
        };
        for (int i = 0; i < 20000; ++i) {
            const float t = static_cast<float>(i) / 20000;
            const float base = std::exp2(-8 + 12 * t);
            const float c[3] = {base, base * (0.5f + 0.5f * std::sin(i * 0.37f) * 0.5f + 0.25f), base * 0.6f};
            for (int ch = 0; ch < 3; ++ch) {
                pre.push_back(c[ch]);
                post.push_back(tone(c[ch], ch));
            }
        }
        for (int quantile = 0; quantile < 2; ++quantile) {
            const W2Curve c = w2_fit(pre.data(), post.data(), pre.size() / 3, quantile != 0);
            double worst = 0;
            for (int i = 0; i < 200; ++i) {
                const float x = std::exp2(-7 + 10 * static_cast<float>(i) / 200);
                for (int ch = 0; ch < 3; ++ch)
                    worst = std::fmax(worst, std::fabs(w2_apply(c, ch, x) - tone(x, ch)));
            }
            std::snprintf(what, sizeof(what), "the %s fit recovers a per-channel tone curve (worst %.4f, an 8-bit step "
                                              "%.4f; bins used %u/%u/%u)",
                          quantile ? "low-quantile (ac_w2_fit 1)" : "mean (ac_w2_fit 0)", worst, 1 / 255.0, c.used[0],
                          c.used[1], c.used[2]);
            check(worst < 1.0 / 255 && c.used[0] > 20, what);
        }
        {
            // No glow, a neutral scene (the post a tone curve of the scene, every pixel): the low-quantile fit agrees
            // with the mean fit within an 8-bit step over the fitted range (no change on an ordinary frame).
            const W2Curve m = w2_fit(pre.data(), post.data(), pre.size() / 3, false);
            const W2Curve q = w2_fit(pre.data(), post.data(), pre.size() / 3, true);
            double diff = 0;
            for (int i = 0; i < 200; ++i) {
                const float x = std::exp2(-7 + 10 * static_cast<float>(i) / 200);
                for (int ch = 0; ch < 3; ++ch)
                    diff = std::fmax(diff, std::fabs(w2_apply(q, ch, x) - w2_apply(m, ch, x)) * 255);
            }
            std::snprintf(what, sizeof(what), "no glow: the low-quantile fit = the mean fit within %.2f 8-bit steps "
                                              "(at most 1)",
                          diff);
            check(diff <= 1.0, what);
        }
        // Empty bins filled between their neighbours; nothing fitted at all: the colour as it is.
        uint32_t sums[3][kW2Bins] = {}, counts[3][kW2Bins] = {};
        sums[0][10] = static_cast<uint32_t>(0.2f * kW2Fixed * 10);
        counts[0][10] = 10;
        sums[0][20] = static_cast<uint32_t>(0.6f * kW2Fixed * 10);
        counts[0][20] = 10;
        counts[0][30] = 1;  // too few: unused
        const W2Curve e = w2_curve(sums, counts);
        check(close_to(e.y[0][15], 0.4, 1e-3) && close_to(e.y[0][5], 0.2, 1e-3) && close_to(e.y[0][40], 0.6, 1e-3) &&
                  e.used[0] == 2,
              "a bin without pixels: interpolated between its used neighbours, flat past the ends");
        const float mid = std::exp2(kW2LogMin + 40.5f * (kW2LogMax - kW2LogMin) / kW2Bins);
        check(e.used[1] == 0 && close_to(e.y[1][40], std::fmin(mid, 1.0f), 1e-5) && w2_bin(1e-9f) == 0 &&
                  w2_bin(1e9f) == kW2Bins - 1,
              "a channel with nothing fitted: the colour as it is (clamped); the bins' ends catch the rest");
        // The low-quantile fit's fill: two bins with one value each (their "before" at the bins' centres): the bins
        // between interpolated, flat past the ends; a bin with too few pixels unused; nothing fitted: as it is.
        std::vector<uint32_t> acc(kW2QAccWords, 0);
        const float c10 = std::exp2(kW2LogMin + 10.5f * (kW2LogMax - kW2LogMin) / kW2Bins);
        const float c20 = std::exp2(kW2LogMin + 20.5f * (kW2LogMax - kW2LogMin) / kW2Bins);
        for (int i = 0; i < 10; ++i) {
            w2_accumulate(acc.data(), 0, c10, 51 / 255.0f);
            w2_accumulate(acc.data(), 0, c20, 153 / 255.0f);
        }
        w2_accumulate(acc.data(), 0, std::exp2(kW2LogMin + 30.5f * (kW2LogMax - kW2LogMin) / kW2Bins), 1.0f);
        const W2Curve qe = w2_curve_quantile(acc.data());
        std::snprintf(what, sizeof(what),
                      "the low-quantile fit's fill: bins 10 and 20 at %.4f and %.4f, 15 at %.4f, 5 at %.4f, 40 at %.4f "
                      "(used %u)",
                      qe.y[0][10], qe.y[0][20], qe.y[0][15], qe.y[0][5], qe.y[0][40], qe.used[0]);
        check(close_to(qe.y[0][10], 0.2, 0.5 / 255) && close_to(qe.y[0][20], 0.6, 0.5 / 255) &&
                  close_to(qe.y[0][15], 0.4, 0.5 / 255) && close_to(qe.y[0][5], 0.2, 0.5 / 255) &&
                  close_to(qe.y[0][40], 0.6, 0.5 / 255) && qe.used[0] == 2 && qe.used[1] == 0 &&
                  close_to(qe.y[1][40], std::fmin(mid, 1.0f), 1e-5),
              what);
    }
    // ---- The monotone curves (ac_w2_monotone 1, the default; recon: ac/pure-exposure) ----
    {
        // A curve with a violating run (a channel bent down in a bright sky): non-decreasing after, the run pooled at
        // its mean, the rest and the total kept.
        float y[kW2Bins];
        for (int b = 0; b < kW2Bins; ++b) y[b] = static_cast<float>(b) / (kW2Bins - 1);
        y[30] = 0.70f;
        y[31] = 0.30f;
        y[32] = 0.40f;  // (30..32 pooled: 0.4667, over bin 29's 0.4603 and under bin 33's 0.5238)
        float before = 0;
        for (float v : y) before += v;
        float r[kW2Bins];
        std::memcpy(r, y, sizeof(r));
        w2_isotonic(r);
        bool up = true, rest = true;
        float after = 0;
        for (int b = 0; b < kW2Bins; ++b) {
            up = up && (b == 0 || r[b] >= r[b - 1]);
            rest = rest && ((b >= 30 && b <= 32) || r[b] == y[b]);
            after += r[b];
        }
        const float pooled = (0.70f + 0.30f + 0.40f) / 3;
        std::snprintf(what, sizeof(what),
                      "a violating run (bins 30-32: 0.70, 0.30, 0.40): non-decreasing after (%s), "
                      "pooled at %.4f %.4f %.4f (its mean %.4f), the rest kept (%s), the total %.4f "
                      "-> %.4f",
                      up ? "yes" : "NO", r[30], r[31], r[32], pooled, rest ? "yes" : "NO", before, after);
        check(up && rest && close_to(r[30], pooled, 1e-6) && close_to(r[31], pooled, 1e-6) &&
                  close_to(r[32], pooled, 1e-6) && close_to(after, before, 1e-4),
              what);
        // A run whose mean falls under the bin before: the pool grows back over it (still the block's mean).
        float z[kW2Bins];
        for (int b = 0; b < kW2Bins; ++b) z[b] = 0.5f;
        z[10] = 0.6f;
        z[11] = 0.1f;  // 0.6, 0.1 pool to 0.35 < 0.5 before: pooled back to bin 0 at the block's mean
        w2_isotonic(z);
        bool zUp = true;
        for (int b = 1; b < kW2Bins; ++b) zUp = zUp && z[b] >= z[b - 1];
        const float zMean = (10 * 0.5f + 0.6f + 0.1f) / 12;
        std::snprintf(what, sizeof(what),
                      "a deep dip pooled back over the bins before it: bins 0..11 at %.4f (the "
                      "block's mean %.4f), bin 12 %.4f, non-decreasing %s",
                      z[0], zMean, z[12], zUp ? "yes" : "NO");
        check(zUp && close_to(z[0], zMean, 1e-6) && close_to(z[11], zMean, 1e-6) && z[12] == 0.5f, what);
        // An already non-decreasing curve (with flats): unchanged, bit for bit.
        float m[kW2Bins], m0[kW2Bins];
        for (int b = 0; b < kW2Bins; ++b) m[b] = m0[b] = std::fmin(1.0f, static_cast<float>(b / 4) * 0.07f);
        w2_isotonic(m);
        check(std::memcmp(m, m0, sizeof(m)) == 0, "an already non-decreasing curve: unchanged");
        // The fits: ac_w2_monotone 0 keeps the bend, 1 (the default) removes it, on both fits (here the flat fill past
        // the ends pools the whole channel at its mean).
        uint32_t sums[3][kW2Bins] = {}, counts[3][kW2Bins] = {};
        const float vals[3] = {0.8f, 0.2f, 0.6f};
        for (int i = 0; i < 3; ++i) {
            sums[0][20 + i] = static_cast<uint32_t>(vals[i] * kW2Fixed * 10);
            counts[0][20 + i] = 10;
        }
        const W2Curve bent = w2_curve(sums, counts, false), fixed = w2_curve(sums, counts);
        std::vector<uint32_t> acc(kW2QAccWords, 0);
        for (int i = 0; i < 3; ++i) {
            const float c = std::exp2(kW2LogMin + (20.5f + i) * (kW2LogMax - kW2LogMin) / kW2Bins);
            for (int k = 0; k < 10; ++k) w2_accumulate(acc.data(), 0, c, vals[i]);
        }
        const W2Curve qBent = w2_curve_quantile(acc.data(), false), qFixed = w2_curve_quantile(acc.data());
        const auto non_decreasing = [](const W2Curve& c) {
            for (int ch = 0; ch < 3; ++ch)
                for (int b = 1; b < kW2Bins; ++b)
                    if (c.y[ch][b] < c.y[ch][b - 1]) return false;
            return true;
        };
        std::snprintf(what, sizeof(what),
                      "the fits: bins 20-22 at 0.8, 0.2, 0.6: as fitted (ac_w2_monotone 0) %.3f %.3f "
                      "%.3f, made non-decreasing (1) %.3f %.3f %.3f; the quantile fit %.3f %.3f %.3f "
                      "-> %.3f %.3f %.3f",
                      bent.y[0][20], bent.y[0][21], bent.y[0][22], fixed.y[0][20], fixed.y[0][21], fixed.y[0][22],
                      qBent.y[0][20], qBent.y[0][21], qBent.y[0][22], qFixed.y[0][20], qFixed.y[0][21],
                      qFixed.y[0][22]);
        check(!non_decreasing(bent) && non_decreasing(fixed) && !non_decreasing(qBent) && non_decreasing(qFixed) &&
                  fixed.y[0][0] == fixed.y[0][63] && close_to(fixed.y[0][21], (21 * 0.8 + 0.2 + 41 * 0.6) / 63, 1e-3),
              what);
    }
    // ---- Glow: a strong additive green glow over 30% of a neutral scene (issue 126: Custom Shaders Patch's emissive
    // rev LEDs, YEBIS's glare screen-blended over the eye's final) ----
    {
        const auto tone = [](float x) { return std::pow(x / (1 + x), 1 / 2.2f); };
        std::vector<float> pre, post;
        uint32_t seed = 12345;
        const auto rnd = [&]() {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<float>(seed >> 8) / 16777216.0f;
        };
        for (int i = 0; i < 40000; ++i) {
            const float x = std::exp2(-8 + 12 * rnd());
            const bool glow = rnd() < 0.30f;
            for (int ch = 0; ch < 3; ++ch) {
                pre.push_back(x);
                post.push_back(std::fmin(tone(x) + (glow && ch == 1 ? 0.30f : 0.0f), 1.0f));
            }
        }
        double tint[2] = {}, lift[2] = {};
        for (int quantile = 0; quantile < 2; ++quantile) {
            const W2Curve c = w2_fit(pre.data(), post.data(), pre.size() / 3, quantile != 0);
            // An unglowed neutral pixel's predicted colour: its green over its red and blue, in 8-bit steps.
            for (int i = 0; i < 200; ++i) {
                const float x = std::exp2(-7 + 9 * static_cast<float>(i) / 200);
                const double g = w2_apply(c, 1, x), r = w2_apply(c, 0, x), b = w2_apply(c, 2, x);
                tint[quantile] = std::fmax(tint[quantile], (g - std::fmin(r, b)) * 255);
            }
            lift[quantile] = (w2_apply(c, 1, 0.5f) - tone(0.5f)) * 255;
        }
        std::snprintf(what, sizeof(what),
                      "glow over 30%% of the box: the mean fit (ac_w2_fit 0) lifts green at a mid bin by %.1f 8-bit "
                      "steps and tints an unglowed neutral pixel green by up to %.1f; the low-quantile fit "
                      "(ac_w2_fit 1) by %.2f and %.2f",
                      lift[0], tint[0], lift[1], tint[1]);
        check(lift[0] > 10 && tint[0] > 10 && std::fabs(lift[1]) < 1.5 && tint[1] < 1.5, what);
    }
    // ---- The compare rule and the verdict ----
    {
        check(w2_compare_pass(true, 1.03, 0.97, 12, 0, 0) && !w2_compare_pass(true, 1.07, 1, 0, 0, 0) &&
                  !w2_compare_pass(true, 1, 1, 20, 0, 0) && !w2_compare_pass(true, 1, 1, 0, 1, 0) &&
                  w2_compare_pass(false, 1.02, 1.02, 8, 0, 0) && !w2_compare_pass(false, 1.04, 1, 0, 0, 0),
              "the compare rule: the focus picture within 5% (15% of the cells), the room within 3% (10%), aligned");
        W2Tally t;
        t.sceneFrames = 600;
        t.composed = 598;
        t.notComposed = 1;
        t.eyeOrderSeen = true;
        t.focusW = 1817;
        t.focusH = 1459;
        t.roomW = 1840;
        t.density = 2.0;
        t.coverage = 100;
        t.projection = 1;
        for (int i = 0; i < 4; ++i) {
            t.focus.add(1.01, 0.99, 3, 0, 0, true);
            t.scene.add(1.0, 1.0, 1, 0, 0, true);
        }
        t.gpuOn = 3.9;
        t.gpuOff = 2.4;
        t.gpuOnFrames = 50;
        t.gpuOffFrames = 3;
        t.gpuTransferMs = 0.4;
        t.gpuTransferFrames = 50;
        bool pass = false;
        const std::string line = w2_verdict(t, pass);
        check(pass && line.find("W2: the focus view 1817x1459 in the room (2.00x the eye's density), 598 of 600 scene "
                                "frames composed") == 0 &&
                  line.find("-> PASS (the focus view composed") != std::string::npos &&
                  line.find("+1.500 ms with the focus view") != std::string::npos,
              ("the verdict PASSes: " + line).c_str());
        const auto fails = [&](W2Tally u, const char* why) {
            bool p = true;
            const std::string l = w2_verdict(u, p);
            return !p && l.find(why) != std::string::npos;
        };
        W2Tally u = t;
        u.eyeOrderSeen = false;
        u.eyeOrderAssumed = true;
        check(fails(u, "the eye order ASSUMED"), "CHECK: the eye order only assumed");
        u = t;
        u.fits = false;
        check(fails(u, "doesn't fit the room"), "CHECK: the focus view doesn't fit");
        u = t;
        u.coverage = 90;
        check(fails(u, "90.0% of scene draws doubled"), "CHECK: too few draws doubled");
        u = t;
        u.focus.add(1.2, 1, 0, 0, 0, false);
        check(fails(u, "compares failed: focus picture 1"), "CHECK: a focus compare failed");
        u = t;
        u.scene = W2Compares();
        check(fails(u, "too few compares yet"), "CHECK: too few compares");
        u = t;
        u.composed = 0;
        check(fails(u, "no frame composed"), "CHECK: nothing composed");
        u = t;
        u.projection = 2;
        check(fails(u, "the game's projection isn't the recorded eye edges"), "CHECK: the projection mismatch");
    }
    // ---- The eyes' source (0.9.26): the game's own eye images, not the released swapchain images ----
    {
        check(w2_settings(-1).eyeSource == 0 && w2_settings(-1, -1, -1, -1, -1, -1, 1).eyeSource == 1 &&
                  w2_settings(-1, -1, -1, -1, -1, -1, 2).eyeSource == 2 &&
                  w2_settings(-1, -1, -1, -1, -1, -1, 7).eyeSource == 0,
              "ac_w2_eye_source: unset 0 (the game's own images), 1 the swapchain images, 2 the held copy, others 0");
        const int32_t eye[4] = {0, 0, 2595, 2084};
        uint32_t b[4] = {};
        // CopyResource (and CopySubresourceRegion without a box): the submitted rectangle at the same place.
        W2EyeCopy whole;
        check(w2_eye_copy_box(whole, 2595, 2084, eye, b) && b[0] == 0 && b[1] == 0 && b[2] == 2595 && b[3] == 2084,
              "a whole copy: the eye read at the same place");
        // A box copied to an offset: the submitted rectangle mapped back onto the source.
        W2EyeCopy boxed;
        boxed.whole = false;
        boxed.box[0] = 10;
        boxed.box[1] = 20;
        boxed.box[2] = 10 + 2595;
        boxed.box[3] = 20 + 2084;
        boxed.dstX = 4;
        boxed.dstY = 6;
        const int32_t inner[4] = {4, 6, 2595, 2084};
        check(w2_eye_copy_box(boxed, 3000, 2200, inner, b) && b[0] == 10 && b[1] == 20 && b[2] == 2605 && b[3] == 2104,
              "a box copied to 4,6: the submitted 4,6 2595x2084 is the source's 10,20 2595x2084");
        check(!w2_eye_copy_box(boxed, 3000, 2200, eye, b), "a rectangle starting before the copy's offset: not mapped");
        const int32_t wider[4] = {4, 6, 2596, 2084};
        check(!w2_eye_copy_box(boxed, 3000, 2200, wider, b), "a rectangle past the copied box: not mapped");
        check(!w2_eye_copy_box(boxed, 2600, 2200, inner, b),
              "a box past the source's edge (D3D11 drops it): not mapped");
        W2EyeCopy sub;
        sub.srcSub = 1;
        check(!w2_eye_copy_box(sub, 2595, 2084, eye, b), "another subresource: not mapped");

        W2EyeSourceFacts f;
        f.copySeen = f.mapped = f.formatOk = true;
        const W2EyeSourceChoice direct = w2_eye_source(f);
        W2EyeSourceFacts g = f;
        g.rewritten = true;
        const W2EyeSourceChoice rewritten = w2_eye_source(g);
        g.heldMode = true;
        g.heldReady = true;
        const W2EyeSourceChoice held = w2_eye_source(g);
        g.heldReady = false;
        const W2EyeSourceChoice heldMissing = w2_eye_source(g);
        W2EyeSourceFacts forced = f;
        forced.setting = 1;
        W2EyeSourceFacts unknown;
        W2EyeSourceFacts badFormat = f;
        badFormat.formatOk = false;
        W2EyeSourceFacts unmapped = f;
        unmapped.mapped = false;
        W2EyeSourceFacts forcedHeld = f;
        forcedHeld.setting = 2;
        forcedHeld.heldMode = forcedHeld.heldReady = true;
        const bool ok = direct.source == W2EyeSource::Direct && rewritten.source == W2EyeSource::Swapchain &&
                        held.source == W2EyeSource::Held && heldMissing.source == W2EyeSource::Swapchain &&
                        w2_eye_source(forced).source == W2EyeSource::Swapchain &&
                        w2_eye_source(unknown).source == W2EyeSource::Swapchain &&
                        w2_eye_source(badFormat).source == W2EyeSource::Swapchain &&
                        w2_eye_source(unmapped).source == W2EyeSource::Swapchain &&
                        w2_eye_source(forcedHeld).source == W2EyeSource::Held;
        std::snprintf(
            what, sizeof(what),
            "ac_w2 gate eye-source: known=%s rewritten=%s held=%s held_missing=%s forced=%s unknown=%s "
            "format=%s unmapped=%s forced_held=%s -> %s",
            w2_eye_source_name(direct.source), w2_eye_source_name(rewritten.source), w2_eye_source_name(held.source),
            w2_eye_source_name(heldMissing.source), w2_eye_source_name(w2_eye_source(forced).source),
            w2_eye_source_name(w2_eye_source(unknown).source), w2_eye_source_name(w2_eye_source(badFormat).source),
            w2_eye_source_name(w2_eye_source(unmapped).source), w2_eye_source_name(w2_eye_source(forcedHeld).source),
            ok ? "PASS" : "CHECK (a read misplaced)");
        std::printf("%s\n", what);
        check(ok, what);
        // The control: the old read (ac_w2_eye_source 1) never reads the game's own image.
        const bool controlOwn = w2_eye_source(forced).source != W2EyeSource::Swapchain;
        std::printf("ac_w2 gate eye-source control: ac_w2_eye_source=1 reads the game's own image=%s -> %s\n",
                    controlOwn ? "yes" : "no", controlOwn ? "PASS (wrong)" : "FAIL as it must");
        check(!controlOwn, "ac_w2 gate eye-source control: the forced swapchain read -> FAIL as it must");
    }
    return test_result();
}
