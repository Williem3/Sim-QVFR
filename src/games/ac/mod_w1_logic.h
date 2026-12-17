// Assetto Corsa's mod: W1's pure parts, no Direct3D (the tests run them alone). Built with the SDK alone.
//
// W1, "a second view into the room, same camera": W0's widened multisampled scene targets (the eye drawn as stock over
// the asked width, the room of the extra width beside it) get a second view of every scene draw, drawn by the
// multi-view service's vertex twins (NVIDIA's multi-view rendering, or instancing), into viewport 1: the game's own
// viewport moved right by the asked width. The second view keeps the eye's camera (the twins' remap is the identity),
// so the room holds the eye's own picture, pixel for pixel, from its left edge on (as much of it as the room is wide):
// what the self-check compares. The eye's own part, and everything the game reads from it, stays the game's.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "mod_probe_logic.h"

namespace acmod {

// ---- Settings ----

struct W1Settings {
    bool on = false;            // ac_w1: the second view drawn into the room (default 0: W0 alone)
    bool instancing = false;    // ac_w1_instancing: instancing even where NVIDIA's multi-view rendering is there
    bool ab = false;            // ac_w1_ab (ini only, with ac_checks; 0.9.0 default 0): every 20th frame without the
                                // second view, for the GPU A/B
    bool viewsPerDraw = false;  // ac_w1_views_per_draw (ini only): NVIDIA's two views turned on and off around each
                                // doubled draw (0: kept on across a run of doubled draws, off at the next other call)
    bool pixelTwins = true;     // ac_w1_pixel_twins (ini only, a check of the check): 0 draws the second view with the
                                // game's own pixel shaders (SV_Position not moved: the compares must FAIL where it's read)
    uint32_t compareEvery = 150;  // the session's scene frames between the room-vs-eye compares (both eyes)
};

inline W1Settings w1_settings(int on, int instancing = -1, int ab = -1, int viewsPerDraw = -1, int pixelTwins = -1) {
    W1Settings s;
    if (pixelTwins >= 0)
        s.pixelTwins = pixelTwins != 0;
    if (on >= 0)
        s.on = on != 0;
    if (instancing >= 0)
        s.instancing = instancing != 0;
    if (ab >= 0)
        s.ab = ab != 0;
    if (viewsPerDraw >= 0)
        s.viewsPerDraw = viewsPerDraw != 0;
    return s;
}

// ---- Which draws ----

// Why a scene draw (one in an eye's scene part into widened targets alone) is drawn into the eye alone.
enum class W1Skip : uint32_t {
    None = 0,
    OffFrame,     // an A/B frame without the second view (ac_w1_ab): not counted against the coverage
    NoBackend,    // the service has no way to draw two views on this device
    Indirect,     // an indirect draw or DrawAuto with instancing (its instance count can't be doubled)
    Stages,       // a geometry, hull or domain shader bound (the twins are vertex shaders feeding the rasterizer)
    Viewports,    // not exactly one viewport bound
    NoVs,         // no vertex shader bound
    VsUnseen,     // a vertex shader the service never saw made (made before it adopted the device): no twin
    VsRefused,    // a vertex shader the service saw and couldn't convert (its log says why: a remap slot in use)
    Layout,       // instancing: an input layout of per-instance data without its twin (0.8.1: measured so too)
    PixelSwapped, // W0 already drew this draw with a pixel shader of its own (a twin or a copy)
    NvapiFailed,  // NVIDIA's two views refused at this draw, and no instanced twin to fall back on
    NoFocus,      // W2: no focus view geometry for this eye this frame (the views' edges not known yet, or it doesn't fit)
    LayoutUnknown, // instancing (0.8.1): an input layout made before the device was seen, its kind not measured (yet)
    FenceEyeOnly,  // 0.9.17, the fence cycle's phase h: an alpha-to-coverage draw left to the eye
    FenceRedraw,   // 0.9.17, the fence cycle's phase c: redrawn by W5 instead of the multi-view backend
    Count
};

inline const char* w1_skip_name(W1Skip s) {
    switch (s) {
        case W1Skip::OffFrame: return "an A/B frame without it";
        case W1Skip::NoBackend: return "no multi-view backend";
        case W1Skip::Indirect: return "indirect or DrawAuto with instancing";
        case W1Skip::Stages: return "a geometry, hull or domain shader bound";
        case W1Skip::Viewports: return "not one viewport";
        case W1Skip::NoVs: return "no vertex shader";
        case W1Skip::VsUnseen: return "a vertex shader made before the service saw the device";
        case W1Skip::VsRefused: return "a vertex shader the service refused a twin";
        case W1Skip::Layout: return "an input layout instancing can't double";
        case W1Skip::PixelSwapped: return "W0 drew it with a pixel shader of its own";
        case W1Skip::NvapiFailed: return "NVIDIA's two views refused";
        case W1Skip::NoFocus: return "W2: no focus view geometry";
        case W1Skip::LayoutUnknown: return "an input layout made before the device was seen, not measured";
        case W1Skip::FenceEyeOnly: return "the fence cycle's phase h (alpha-to-coverage to the eye alone)";
        case W1Skip::FenceRedraw: return "the fence cycle's phase c (redrawn, no multi-view)";
        default: return "doubled";
    }
}

// The draw's kind (SQVFR_D3D11_*) as W1 doubles it: NVIDIA's two views double any draw as it is (indirect ones and
// DrawAuto too); instancing only the four draws whose instance count it can double (Draw, DrawIndexed, and their
// instanced forms: entries 2-5).
inline bool w1_instancing_doubles(int32_t entry) { return entry >= 2 && entry <= 5; }

// The second view's viewport: the game's moved right by the eye's asked width (its pixels then land at the same place
// of the room as the eye's own in the eye's part, pixel for pixel). x, y, width, height.
inline void w1_shift(const float (&in)[4], uint32_t askedW, float (&out)[4]) {
    out[0] = in[0] + static_cast<float>(askedW);
    out[1] = in[1];
    out[2] = in[2];
    out[3] = in[3];
}
// The same for a scissor rect (left, top, right, bottom).
inline void w1_shift_rect(const long (&in)[4], uint32_t askedW, long (&out)[4]) {
    out[0] = in[0] + static_cast<long>(askedW);
    out[1] = in[1];
    out[2] = in[2] + static_cast<long>(askedW);
    out[3] = in[3];
}

// The width compared: the room's, at most the eye's (the second view shows the eye from its left edge on).
inline uint32_t w1_compare_width(uint32_t askedW, uint32_t realW) {
    return realW > askedW ? std::min(realW - askedW, askedW) : 0;
}

// ---- The room against the eye's part (compare_regions's numbers) ----

// The same camera drawn twice: the room must match the eye's part closely. Within these the compare PASSes.
inline constexpr double kW1Brightness = 0.01;   // |brightness ratio - 1|
inline constexpr double kW1CellMedian = 0.01;   // |cell median ratio - 1|
inline constexpr double kW1Differing = 2.0;     // cells off the brightness ratio by more than 10%, percent

inline bool w1_compare_pass(double brightness, double cellMedian, double differingPct, int dx, int dy) {
    return std::isfinite(brightness) && std::isfinite(cellMedian) && std::fabs(brightness - 1.0) <= kW1Brightness &&
           std::fabs(cellMedian - 1.0) <= kW1CellMedian && differingPct <= kW1Differing && dx == 0 && dy == 0;
}

// One kind's compares (the scene colour, the depth): PASS / FAIL counts and the worst numbers seen.
struct W1Compares {
    uint64_t pass = 0, fail = 0;
    double worstBrightness = 1, worstCellMedian = 1, worstDiffering = 0;
    void add(double brightness, double cellMedian, double differing, bool ok) {
        (ok ? pass : fail) += 1;
        if (std::fabs(brightness - 1.0) > std::fabs(worstBrightness - 1.0))
            worstBrightness = brightness;
        if (std::fabs(cellMedian - 1.0) > std::fabs(worstCellMedian - 1.0))
            worstCellMedian = cellMedian;
        worstDiffering = std::max(worstDiffering, differing);
    }
    std::string text(const char* what) const {
        if (!pass && !fail)
            return printf_string("%s not compared yet", what);
        return printf_string("%s %llu/%llu PASS (worst: brightness %.4f, cell median %.4f, differing %.2f%%)", what,
                             static_cast<unsigned long long>(pass), static_cast<unsigned long long>(pass + fail),
                             worstBrightness, worstCellMedian, worstDiffering);
    }
};

// ---- The verdict ----

struct W1Tally {
    bool nvidia = false;           // the backend: NVIDIA's multi-view rendering (else instancing)
    bool fellBack = false;         // NVIDIA's refused in the session: instancing since
    uint64_t sceneFrames = 0;
    uint64_t sceneDraws = 0;       // scene draws into widened targets, A/B frames without W1 left out
    uint64_t doubled = 0;
    uint64_t skips[static_cast<uint32_t>(W1Skip::Count)] = {};
    uint64_t positionTwins = 0;    // doubled draws drawn with their pixel shader's pixel-position twin
    uint64_t positionNoTwin = 0;   // doubled draws whose pixel shader reads SV_Position and has no twin
    uint64_t pixelUnknown = 0;     // doubled draws whose pixel shader the service never saw (its reads not known)
    uint64_t outside = 0;          // draws into widened targets outside the eyes' scene parts (left alone)
    W1Compares colour, depth;
    double cpuMs = 0;              // W1's own CPU time a frame
    double gpuOn = 0, gpuOff = 0;  // the eyes' scene parts' GPU time a frame, with and without the second view
    uint64_t gpuOnFrames = 0, gpuOffFrames = 0;
    double toggles = 0;            // NVIDIA's two-view switches a frame
};

inline constexpr double kW1MinCoverage = 99.0;  // percent of scene draws doubled
inline constexpr uint64_t kW1MinCompares = 2;    // of each kind

inline std::string w1_skips_text(const W1Tally& t) {
    std::string s;
    for (uint32_t i = 1; i < static_cast<uint32_t>(W1Skip::Count); ++i)
        if (t.skips[i])
            s += printf_string("%s%s %llu", s.empty() ? "" : ", ", w1_skip_name(static_cast<W1Skip>(i)),
                               static_cast<unsigned long long>(t.skips[i]));
    return s.empty() ? "none" : s;
}

// "W1: <backend>, doubled X% of scene draws (...), position twins ..., compares colour ..., depth ..., cost ... -> PASS"
// or "-> CHECK (what failed)". PASS: at least 99% of the scene draws doubled, no doubled draw whose pixel shader reads
// SV_Position without its twin, and at least two compares of each kind, all PASS.
inline std::string w1_verdict(const W1Tally& t, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    const double coverage = t.sceneDraws ? 100.0 * static_cast<double>(t.doubled) / static_cast<double>(t.sceneDraws) : 0;
    if (!t.sceneDraws)
        fail("no scene draw into widened targets seen (W0 not widening?)");
    else if (coverage < kW1MinCoverage)
        fail(printf_string("%.1f%% of scene draws doubled (under %.0f%%: the eye-alone reasons above)", coverage,
                           kW1MinCoverage));
    if (t.positionNoTwin)
        fail(printf_string("%llu doubled draws whose pixel shader reads SV_Position without a twin",
                           static_cast<unsigned long long>(t.positionNoTwin)));
    if (t.colour.fail || t.depth.fail)
        fail(printf_string("room vs eye compares failed: colour %llu, depth %llu",
                           static_cast<unsigned long long>(t.colour.fail), static_cast<unsigned long long>(t.depth.fail)));
    if (t.colour.pass < kW1MinCompares || t.depth.pass < kW1MinCompares)
        fail(printf_string("too few compares yet (colour %llu, depth %llu PASS; %llu of each wanted)",
                           static_cast<unsigned long long>(t.colour.pass), static_cast<unsigned long long>(t.depth.pass),
                           static_cast<unsigned long long>(kW1MinCompares)));
    pass = failed.empty();
    const std::string gpu =
        t.gpuOnFrames && t.gpuOffFrames
            ? printf_string("GPU (the eyes' scene parts) %.3f ms a frame with it, %.3f without (+%.3f ms, %llu/%llu A/B "
                            "frames)",
                            t.gpuOn, t.gpuOff, t.gpuOn - t.gpuOff, static_cast<unsigned long long>(t.gpuOnFrames),
                            static_cast<unsigned long long>(t.gpuOffFrames))
        : t.gpuOnFrames ? printf_string("GPU (the eyes' scene parts) %.3f ms a frame with it (no A/B)", t.gpuOn)
                        : std::string("GPU not timed yet");
    return printf_string(
        "W1: %s%s, doubled %.1f%% of scene draws (%llu of %llu; eye alone: %s), pixel-position twins on %llu doubled "
        "draws (SV_Position without a twin %llu, pixel shaders never seen %llu), draws into widened targets outside the "
        "scene parts %llu; %s, %s; CPU %.3f ms a frame, %s, NVIDIA two-view switches %.1f a frame -> %s",
        t.nvidia ? "NVIDIA's multi-view rendering" : "instancing", t.fellBack ? " (NVIDIA's refused: fell back)" : "",
        coverage, static_cast<unsigned long long>(t.doubled), static_cast<unsigned long long>(t.sceneDraws),
        w1_skips_text(t).c_str(), static_cast<unsigned long long>(t.positionTwins),
        static_cast<unsigned long long>(t.positionNoTwin), static_cast<unsigned long long>(t.pixelUnknown),
        static_cast<unsigned long long>(t.outside), t.colour.text("compares colour").c_str(),
        t.depth.text("depth").c_str(), t.cpuMs, gpu.c_str(), t.toggles,
        pass ? "PASS (the room is the eye's own picture; the eye's part stock)" : ("CHECK (" + failed + ")").c_str());
}

}  // namespace acmod
