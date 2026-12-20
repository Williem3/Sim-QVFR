// Assetto Corsa's mod, 0.9.13: the look probe's pure parts, no Direct3D (tests/ac_look_test.cpp runs them alone). Built
// with the SDK alone.
//
// [mod_ac] ac_look_probe (ini only, a developer's key, default 0): is the picture different with Sim-QVFR on? Numbers and
// pictures that compare between launches of one standstill view: the stock game ([experiment] qvfr_off_test=1: QVFR not
// started, the mod only observing), and QVFR at any periphery size, with or without the upscaler. Per eye, from a grid
// of kLookGridW x kLookGridH points the GPU reads (never waited for):
//  - the eye's FINAL (the eye-size 8-bit target its post's last 8-bit pass drew into: what the game hands on), as stored
//    (8-bit codes): luminance (Rec. 709 weights on the codes) mean, median, 95th and 99th percentile, the share of points
//    at or above 250 in any channel (clipped) and at or below 5 in every channel (crushed), the mean saturation
//    ((max - min) / max); the same over the top third (the sky) and the bottom third;
//  - the eye's SCENE colour before the post (sample 0 of the eye's multisampled scene colour over the eye's part: the
//    image the game's resolve reads), linear luminance mean, median, 99th percentile, maximum; and the same target's
//    mean over the whole texture (with QVFR: the eye's part, the room's focus view and what is left), where a measure of
//    the whole widened target would differ from the eye's own;
//  - the post's small float targets (under kLookSmallW texels wide: an exposure or luminance pyramid), their mean, and
//    W4's brightness pass's target when its chain names one: the game's own exposure measure.
// A line every kLookEvery scene frames per eye, a summary at the session's end (each number's mean and spread), and the
// flicker windows: every kLookFlickerEvery scene frames, kLookFlickerFrames frames of eye 0's final and scene means, per
// window the largest frame-to-frame change, the standard deviation and the alternations (the change flipping its sign,
// both changes over kLookFlickerEps of the mean): a still scene whose final flickers while its scene doesn't points at
// the post; both flickering, at something before it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

inline constexpr uint32_t kLookGridW = 96, kLookGridH = 64;  // the grid's points across and down
inline constexpr uint64_t kLookEvery = 300;                  // scene frames between two samples
inline constexpr uint64_t kLookFlickerEvery = 600;           // scene frames between two flicker windows' starts
inline constexpr uint64_t kLookFlickerFrames = 120;          // frames a window
inline constexpr double kLookFlickerEps = 0.002;             // a change counted for an alternation: 0.2% of the mean
inline constexpr uint32_t kLookSmallW = 512;                 // a "small" target: under this wide
inline constexpr uint64_t kLookStillAfter = 300;             // the first save: the first still moment after this frame
inline constexpr uint64_t kLookStillGiveUp = 600;            // ... or, none still, this many frames later anyway
inline constexpr uint64_t kLookSecondSave = 600;             // the second save this many scene frames after the first
inline constexpr int kLookSavesMax = 2;                      // save moments a session

struct LookSettings {
    bool on = false;  // [mod_ac] ac_look_probe (ini only, default 0)
};
inline LookSettings look_settings(int on) {
    LookSettings s;
    s.on = on == 1;
    return s;
}

// Rec. 709 luminance of three values (8-bit codes for the final, linear for the scene).
inline double look_luma(double r, double g, double b) {
    return 0.2126 * r + 0.7152 * g + 0.0722 * b;
}

// The value at share q (0..1) of a sorted list (nearest rank); 0 for none.
inline double look_quantile(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0;
    const double at = std::clamp(q, 0.0, 1.0) * static_cast<double>(sorted.size() - 1);
    return sorted[static_cast<size_t>(std::lround(at))];
}

// A final picture's numbers over grid rows [y0, y1) (`rgba` gw x gh points, 4 floats each, the stored values 0..1).
// Luminance and its percentiles in 8-bit steps (0..255), shares 0..1.
struct LookPicture {
    uint32_t n = 0;
    double mean = 0, median = 0, p95 = 0, p99 = 0, clipped = 0, crushed = 0, saturation = 0;
};
inline LookPicture look_picture(const float* rgba, uint32_t gw, uint32_t gh, uint32_t y0, uint32_t y1) {
    LookPicture p;
    if (!rgba || !gw || !gh) return p;
    y1 = std::min(y1, gh);
    std::vector<double> luma;
    luma.reserve(static_cast<size_t>(gw) * (y1 > y0 ? y1 - y0 : 0));
    double clipped = 0, crushed = 0, sat = 0;
    for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = 0; x < gw; ++x) {
            const float* c = rgba + (static_cast<size_t>(y) * gw + x) * 4;
            const double r = std::clamp(static_cast<double>(c[0]), 0.0, 1.0) * 255.0,
                         g = std::clamp(static_cast<double>(c[1]), 0.0, 1.0) * 255.0,
                         b = std::clamp(static_cast<double>(c[2]), 0.0, 1.0) * 255.0;
            const double hi = std::max({r, g, b}), lo = std::min({r, g, b});
            luma.push_back(look_luma(r, g, b));
            clipped += hi >= 249.5 ? 1 : 0;  // (250/255 and over as stored: 249.5 takes the code's rounding)
            crushed += hi <= 5.5 ? 1 : 0;
            sat += hi > 0 ? (hi - lo) / hi : 0;
        }
    p.n = static_cast<uint32_t>(luma.size());
    if (!p.n) return p;
    double sum = 0;
    for (double v : luma) sum += v;
    std::sort(luma.begin(), luma.end());
    p.mean = sum / p.n;
    p.median = look_quantile(luma, 0.5);
    p.p95 = look_quantile(luma, 0.95);
    p.p99 = look_quantile(luma, 0.99);
    p.clipped = clipped / p.n;
    p.crushed = crushed / p.n;
    p.saturation = sat / p.n;
    return p;
}

// A scene colour's numbers (linear) over the points whose sample place (the grid's point centre over a texW x texH
// texture) lies inside `rect` (x, y, w, h texels); `inside` false: the points outside it.
struct LookScene {
    uint32_t n = 0;
    double mean = 0, median = 0, p99 = 0, max = 0;
};
inline LookScene look_scene(const float* rgba, uint32_t gw, uint32_t gh, uint32_t texW, uint32_t texH,
                            const uint32_t (&rect)[4], bool inside = true) {
    LookScene s;
    if (!rgba || !gw || !gh || !texW || !texH) return s;
    std::vector<double> luma;
    double sum = 0;
    for (uint32_t y = 0; y < gh; ++y)
        for (uint32_t x = 0; x < gw; ++x) {
            const double px = (x + 0.5) * texW / gw, py = (y + 0.5) * texH / gh;
            const bool in = px >= rect[0] && px < static_cast<double>(rect[0]) + rect[2] && py >= rect[1] &&
                            py < static_cast<double>(rect[1]) + rect[3];
            if (in != inside) continue;
            const float* c = rgba + (static_cast<size_t>(y) * gw + x) * 4;
            const double l = look_luma(std::max(0.0f, c[0]), std::max(0.0f, c[1]), std::max(0.0f, c[2]));
            if (!std::isfinite(l)) continue;
            luma.push_back(l);
            sum += l;
        }
    s.n = static_cast<uint32_t>(luma.size());
    if (!s.n) return s;
    std::sort(luma.begin(), luma.end());
    s.mean = sum / s.n;
    s.median = look_quantile(luma, 0.5);
    s.p99 = look_quantile(luma, 0.99);
    s.max = luma.back();
    return s;
}

// The mean of every point of a grid (any colour, its luminance as stored): a small target's.
inline double look_mean(const float* rgba, uint32_t gw, uint32_t gh) {
    if (!rgba || !gw || !gh) return 0;
    double sum = 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < gw * gh; ++i) {
        const float* c = rgba + static_cast<size_t>(i) * 4;
        const double l = look_luma(c[0], c[1], c[2]);
        if (std::isfinite(l)) {
            sum += l;
            ++n;
        }
    }
    return n ? sum / n : 0;
}

// ---- The flicker measure ----

struct LookFlicker {
    uint32_t n = 0;             // frames measured
    double mean = 0;            // the series' mean
    double maxStep = 0;         // the largest change between consecutive frames
    double sd = 0;              // the standard deviation
    uint32_t alternations = 0;  // the change flipping its sign, both changes over eps x the mean
};
// `v` the series of one window's frames, consecutive (a missing frame splits nothing: the caller drops the window).
inline LookFlicker look_flicker(const std::vector<double>& v, double eps = kLookFlickerEps) {
    LookFlicker f;
    f.n = static_cast<uint32_t>(v.size());
    if (v.empty()) return f;
    double sum = 0;
    for (double x : v) sum += x;
    f.mean = sum / f.n;
    double var = 0;
    for (double x : v) var += (x - f.mean) * (x - f.mean);
    f.sd = std::sqrt(var / f.n);
    const double floor = std::fabs(f.mean) * eps;
    double before = 0;
    for (size_t i = 1; i < v.size(); ++i) {
        const double d = v[i] - v[i - 1];
        f.maxStep = std::max(f.maxStep, std::fabs(d));
        if (i >= 2 && std::fabs(d) > floor && std::fabs(before) > floor && (d > 0) != (before > 0)) ++f.alternations;
        before = d;
    }
    return f;
}

// ---- A number's spread over the session ----

struct LookSpread {
    uint64_t n = 0;
    double sum = 0, sumSq = 0, lo = 0, hi = 0;
    void add(double x) {
        if (!std::isfinite(x)) return;
        lo = n ? std::min(lo, x) : x;
        hi = n ? std::max(hi, x) : x;
        ++n;
        sum += x;
        sumSq += x * x;
    }
    double mean() const { return n ? sum / n : 0; }
    double sd() const {
        if (n < 2) return 0;
        const double m = mean();
        return std::sqrt(std::max(0.0, sumSq / n - m * m));
    }
    std::string text(const char* format = "%.3g") const {
        if (!n) return "none";
        return printf_string(format, mean()) + " sd " + printf_string(format, sd()) + " (" + printf_string(format, lo) +
               ".." + printf_string(format, hi) + ")";
    }
};

// ---- Stillness for the saves: cbCamera's view matrix and position between two frames ----

// `a`, `b` cbCamera's first 52 floats (the view matrix at 0, the position at 48): still when no entry moved more than
// `tol` (the rotation's unitless entries and the translations' metres alike: a millimetre, a sixteenth of a degree).
inline bool look_camera_still(const float* a, const float* b, double tol = 1e-3) {
    if (!a || !b) return false;
    for (int i : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 48, 49, 50})
        if (!(std::fabs(static_cast<double>(a[i]) - b[i]) <= tol)) return false;
    return true;
}

// ---- The gate ----

struct LookTally {
    bool on = false;
    bool stock = false;                       // the off test's launch (QVFR not started)
    uint64_t finals[2] = {}, scenes[2] = {};  // samples read back, per eye
    uint64_t windows = 0;                     // flicker windows complete
    uint32_t saved = 0;                       // save moments queued
    uint64_t dropped = 0;                     // reads never back
};
inline std::string look_gate(const LookTally& t, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    if (!t.on)
        fail("ac_look_probe is off");
    else {
        for (int e = 0; e < 2; ++e)
            if (!t.finals[e] || !t.scenes[e])
                fail(printf_string("eye %d: %llu finals, %llu scenes read", e,
                                   static_cast<unsigned long long>(t.finals[e]),
                                   static_cast<unsigned long long>(t.scenes[e])));
        if (!t.windows) fail("no flicker window complete (a session under 720 scene frames?)");
        if (!t.saved) fail("nothing saved");
    }
    pass = failed.empty();
    return printf_string(
        "ac gate look: launch=%s finals=%llu/%llu scenes=%llu/%llu flicker_windows=%llu saved=%u "
        "dropped=%llu -> %s",
        t.stock ? "stock" : "qvfr", static_cast<unsigned long long>(t.finals[0]),
        static_cast<unsigned long long>(t.finals[1]), static_cast<unsigned long long>(t.scenes[0]),
        static_cast<unsigned long long>(t.scenes[1]), static_cast<unsigned long long>(t.windows), t.saved,
        static_cast<unsigned long long>(t.dropped), pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}
// The control, a picture made up to flicker: 120 frames alternating between two levels 2% apart. The measure must count
// it alternating nearly every frame; none means it can't see a flicker.
inline std::string look_gate_control(bool& failedAsItMust) {
    std::vector<double> v;
    for (uint64_t i = 0; i < kLookFlickerFrames; ++i) v.push_back(i % 2 ? 102.0 : 100.0);
    const LookFlicker f = look_flicker(v);
    failedAsItMust = f.alternations + 4 >= kLookFlickerFrames - 2;
    return printf_string(
        "ac gate look control: the flicker measure on a made-up picture alternating 100 / 102 over %llu "
        "frames: alternations=%u of %llu, largest change %.2f -> %s",
        static_cast<unsigned long long>(kLookFlickerFrames), f.alternations,
        static_cast<unsigned long long>(kLookFlickerFrames - 2), f.maxStep,
        failedAsItMust ? "FAIL as it must" : "CHECK (the measure didn't see it flicker)");
}

}  // namespace acmod
