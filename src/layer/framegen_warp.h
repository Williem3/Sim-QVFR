// Frame generation 2x, phase 2 (layer/framegen.h): the generated frame is real frame N extrapolated half a game frame
// on, from the game's own motion vectors, instead of a plain copy. This header is the warp's math on the CPU, the
// reference the shader (kWarpShader, below) follows and tests/framegen_test.cpp checks:
//
// - The motion map, in the composed output's pixels, made from the OUTER (periphery) view's vectors through the
//   compositor's own mapping: an output pixel's tangents in its eye's frame (the projection view's FOV it is submitted
//   with), then where those tangents fall in the outer view (its tangents, EyeComposition::outerTan). The focus area
//   takes the outer view's vectors under it too, so its edge is never motion. The outer view's vectors (the game's mod's:
//   games/adapter.h framegen_view) are in its render pixels (x right, y down) towards the frame before, with the
//   head's own motion taken out (the runtime's reprojection of the generated frame turns it with the head).
// - Half a game frame on: a pixel at p in frame N stands at p + f(p) at N + 1/2, f = -fraction x v (fraction 0.5: the
//   vectors are N-1 -> N, the generated frame sits between N and N+1), each axis scaled from the outer view's pixels to
//   the output's, its length clamped to `motionLimit` (a share of the output view's width).
// - A backward gather: for an output pixel q, the p with p + f(p) = q, by fixed-point iteration from p = q
//   (p <- q - f(p)), kWarpIterations times; the colour of frame N at p. A pixel whose own push is under kWarpStill
//   stays (the gather from it would stay at it).
// - Artifact suppression (0-100, 0 off): where the gather didn't settle (|p + f(p) - q| above a tolerance), or where p's
//   motion and q's disagree and p lies farther than q's surface (q's object moved off what was behind it: disoccluded),
//   the unwarped pixel (frame N at q) instead. Stronger suppression, tighter thresholds.
#pragma once

#include <dxgiformat.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include "xr.h"

namespace simqvfr::layer {

// [experiment] framegen_mode: what the slot between shows.
enum class FramegenMode {
    Copy,         // frame N again (phase 1)
    Extrapolate,  // frame N pushed half a game frame on along the game's vectors (Lowest Latency, the default)
    Interpolate,  // midpoint N-0.5 blended between N-1 and N, real N held for the next slot (Picture Perfect)
};

inline FramegenMode warp_mode_of(const wchar_t* text) {
    if (!text)
        return FramegenMode::Extrapolate;
    while (*text == L' ' || *text == L'\t')
        ++text;
    if (_wcsicmp(text, L"copy") == 0)
        return FramegenMode::Copy;
    if (_wcsicmp(text, L"interpolate") == 0)
        return FramegenMode::Interpolate;
    return FramegenMode::Extrapolate;
}

inline const char* warp_mode_name(FramegenMode mode) {
    switch (mode) {
    case FramegenMode::Copy: return "copy";
    case FramegenMode::Interpolate: return "interpolate";
    default: return "extrapolate";
    }
}

// Depth-aware blend weight for frame N in bidirectional interpolation (0 = 100% N-1, 0.5 = equal blend, 1 = 100% N).
// Trailing disocclusion (dNow >> dPrev: N sees background where N-1 had the moving object) -> 1.0 (use N).
// Leading occlusion (dPrev >> dNow: N-1 sees background where N now has the moving object) -> 0.0 (use N-1).
inline float warp_interp_weight(float dNow, float dPrev, float thrZ) {
    if (thrZ <= 1.0f || dNow <= 0.0f || dPrev <= 0.0f)
        return 0.5f;
    const auto smooth = [](float e0, float e1, float x) {
        if (e1 <= e0)
            return x >= e1 ? 1.0f : 0.0f;
        const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    };
    const float lo = 1.0f + (thrZ - 1.0f) * 0.5f;
    const float hi = 1.0f + (thrZ - 1.0f) * 1.5f;
    const float nowFarther = smooth(lo, hi, dNow / dPrev);
    const float prevFarther = smooth(lo, hi, dPrev / dNow);
    return std::clamp(0.5f + 0.5f * nowFarther - 0.5f * prevFarther, 0.0f, 1.0f);
}

// [experiment] framegen_* (live: read at launch for now).
struct FramegenWarpSettings {
    FramegenMode mode = FramegenMode::Extrapolate;
    int motionLimitPercent = 10;  // the longest push, percent of the output view's width (1-50)
    int suppression = 90;         // artifact suppression 0-100 (0 off)
    int debug = 0;                // 0 off, 1 tint warped (green) and suppressed (red) pixels, 2 show the motion
    // The head's motion to the generated slot drawn by the warp itself (its turn, and its move with depth) and the slot's
    // predicted pose submitted (framegen_head=1); off by default: frame N's pose submitted, the runtime reprojects. On,
    // fast head turns brought patches of wrong content (the band out of frame N's view stretched, the move with one depth
    // across near/far edges): framegen15-16 runs, gone with it off, the body shift on head turns not
    // back either. Kept for a re-do (per-side depth edges, a better out-of-view fill, the cover's prediction capped).
    bool head = false;
    // The push's fraction from the game's own frame timing (its frame starts: what its simulation advanced), held to
    // kWarpGameFractionMin-Max; false (framegen_fraction=display): from the display times the game submitted, 0.2-1
    // (framegen8-12: after a hiccup two real frames a refresh apart read 1.0, the vectors two refreshes' motion: the
    // push doubled for a frame, the framegen12 run's glitches).
    bool gameFraction = true;
    // Late-frame cover (FramegenPacer::cover): a refresh-late real frame's next slot generated from it too, pushed by
    // its time past the frame over the game's step, held to kWarpCoverFractionMin-Max. framegen_cover=0: off.
    bool cover = true;
    // The glitch capture (framegen_capture=1, a diagnostic): each slot's generated eyes and frame N's at a sixteenth of
    // their size (a larger share went over the VRAM budget at big eyes), kept for as many slots as kSnapBudgetBytes holds
    // (up to kSnapSlotsMax); written as PNGs around the slot that changed the image most when the frame capture hotkey is
    // pressed. (recon: framegen/warp)
    bool capture = false;
    // Automatic 2x (framegen_automatic=1): frame generation only while the game can't hold the full rate
    // (FramegenAutomatic); Fixed 2x always on. Its two settings (live, in the headset menu) and a test cycle
    // (framegen_auto_cycle_s: the states in turn).
    bool automatic = false;
    int autoBelowPercent = 95;    // 2x below this share of the refresh (framegen_auto_below_percent)
    int autoHeadroomPercent = 25; // the full rate again with this headroom (framegen_auto_headroom_percent)
    int autoCycleSeconds = 0;
    // The reactive mask's threshold (framegen_reactive_threshold, live): over it, frame N's own pixel kept by the mask's
    // value (warp_reactive_weight).
    float reactiveThreshold = 0.1f;
    // The reactive mask read as the game's bit flags (framegen_reactive_bits, live; warp_reactive_bits_of): 0 off
    // (nothing held), 1-255 a texel held fully where its byte has one of these bits (a one-texel bilinear feather, no
    // partial values blended in), kWarpReactiveThresholdMode the old threshold on its value (reactiveThreshold). ACE's
    // DLSS bias mask post_process_flags is a flags texture: read as a value, a flag like 0x20 gave a hold of 0.125,
    // frame N's pixel blended with the warped one (double image on a rain-covered windshield).
    // kWarpReactiveBitsUnset (the key not in the ini): the game's mod's default (FramegenView::reactiveBits: ACE's 0xff,
    // any flag held: its dash screens, side cameras and mirror), else the core's, off (warp_reactive_bits_effective).
    int reactiveBits = -2;  // kWarpReactiveBitsUnset
    // framegen_debug_reactive=1 (live): the generated frames tinted by the mask's flags, a colour per bit
    // (kWarpReactiveBitColours), half over the image, whatever reactiveBits holds; and the glass mask cyan.
    bool debugReactive = false;
    // The glass mask (games/adapter.h FramegenView::glassOpaque / glassComposed: the scene before and after its
    // translucent layers; warp_glass_value): framegen_glass_mode (live; warp_glass_mode_of) 0 warped as everything else,
    // 1 held at frame N where its value is over glassThreshold (binary, a one-texel bilinear edge), 2 two layers (the
    // scene behind warped, frame N's glass over it unwarped: not made yet, run as 1, said in the log). 0 the default.
    int glassMode = 0;
    float glassThreshold = 0.15f;  // framegen_glass_threshold (live; warp_glass_threshold_of)
    // framegen_head_removal (live; warp_head_removal_of): how the head's own motion is taken out of a game's vectors that
    // carry it (FramegenView::headRemoved false: ACE). 1 as made (head_vector subtracted), 0 off (the game's vectors
    // pushed as they are), 2-6 the conventions the head removal check weighs (y flipped, x flipped, halved, doubled, the
    // two frames' poses swapped), for an A/B in one run. The ace-framegen5 run's doubled dash display (car-attached
    // pixels pushed) is why.
    int headRemoval = 1;
    // framegen_warp_soft_blend (live): 1 (the default) frame N's own pixel blended in where the gather is unsettled or two
    // surfaces come apart (disoccluded: the suppression's blend); 0 not: the warped pixel alone there (the colour check,
    // the UI, the reactive flags and the glass still hold). Isolates that blend as the ghost's maker in one run.
    bool softBlend = true;
    // framegen_disocclusion_bg (live): 1 (the default) when a pixel is disoccluded (p lies farther than q's departed
    // foreground), keep the background sample read(p) instead of blending back to read(q) (which ghosts the foreground);
    // 0 restores the old suppression blend to read(q) for A/B comparison.
    bool disocclusionBg = true;
    // The diagnostic lines and their read-backs (framegen_diag=1, or framegen_debug over 0): the head removal check, the
    // reactive mask's read-back and its bytes over the counted pixels, the glass mask's line, each stats window. Off by
    // default so a normal log stays short; the stats, reactive and stall lines stay.
    bool diag = false;
    // The D3D12 backend's (ACE's) trims of work that changes nothing the player sees (ace-framegen-trim1), each its own
    // [experiment] switch, on by default; framegen_sweep=1 turns all of them off and on in turn (warp_sweep_step) to
    // measure them. LMU's D3D11 path never takes them.
    // - trimCounts (framegen_trim_counts): the warp's statistics (its counters' atomics: moved, suppressed, the sums, the
    //   mask's histogram) from every 16th pixel each way instead of every 4th: 16x fewer atomics on a handful of
    //   addresses, the shares in the stats lines the same within a fraction of a percent. The image is untouched.
    // - trimFlush (framegen_trim_flush): one D3D11On12 flush a slot (the slot's last commands before the output's
    //   release, no second, empty flush after it).
    // - trimGuard (framegen_trim_guard): the D3D11On12 context is the layer's own: its state cleared (ClearState) instead
    //   of saved and restored around the warp (CPU only).
    bool trimCounts = true, trimFlush = true, trimGuard = true;
};

// The warp's counted pixels (its statistics), as the shader's mask on the pixel's x | y: every 4th each way (LMU, the
// D3D11 path, as always: 0 = the shader's default 3), or every 16th (trimCounts: 15).
inline constexpr unsigned kWarpCountMaskDefault = 3, kWarpCountMaskTrimmed = 15;
inline constexpr unsigned warp_count_every(unsigned mask) { return (mask + 1) * (mask + 1); }

// framegen_head_removal's modes (warp_head_removal_of), the head removal check's variants in the same order after "off"
// and "as made": what is subtracted from the game's vector, as a factor on head_vector's x and y, or the poses swapped.
inline constexpr int kWarpHeadRemovalModes = 7;
inline constexpr const char* kWarpHeadRemovalNames[kWarpHeadRemovalModes] = {
    "off (the game's vectors as they are)", "as made (head_vector subtracted)", "head_vector's y flipped",
    "head_vector's x flipped", "head_vector halved", "head_vector doubled", "the poses swapped (N-1 as now, N as before)"};
// framegen_head_removal's text: 0-6 (held to them); "off" 0, "on" 1; missing or not a number: 1.
inline int warp_head_removal_of(const wchar_t* text) {
    if (!text)
        return 1;
    while (*text == L' ' || *text == L'\t')
        ++text;
    if (!*text)
        return 1;
    if (_wcsnicmp(text, L"off", 3) == 0)
        return 0;
    if (_wcsnicmp(text, L"on", 2) == 0)
        return 1;
    wchar_t* end = nullptr;
    const long v = std::wcstol(text, &end, 10);
    if (end == text)
        return 1;
    return static_cast<int>(std::clamp(v, 0L, static_cast<long>(kWarpHeadRemovalModes - 1)));
}
// The factor on head_vector's x and y a mode subtracts (0 for off); the swapped poses (6) subtract their own head_vector
// at 1.
inline void warp_head_removal_scale(int mode, float& sx, float& sy) {
    sx = sy = 1;
    switch (mode) {
    case 0: sx = sy = 0; break;
    case 2: sy = -1; break;
    case 3: sx = -1; break;
    case 4: sx = sy = 0.5f; break;
    case 5: sx = sy = 2; break;
    default: break;
    }
}

// framegen_sweep=1 (a test): frame generation off and on, the glass hold off and on, kWarpSweepSteps
// steps of framegen_sweep_seconds each from the first stats window with eyes warped; then step 2's settings again
// ("sweep done"). Head removal as made and the soft blend on in every step. Step k (1-based): 1 and 4 frame generation
// off (real frames only, the game at its own rate: FramegenBlock::SweepOff); 2 and 5 on, framegen_glass_mode 0 (the
// glass warped as everything else, nothing held); 3 and 6 on, framegen_glass_mode 1 (the glass held at frame N, the
// ace-framegen5/6 default). The ace-framegen6b run's windshield double image in all five of its steps: whether it is
// there with frame generation off at all, and whether the glass hold's patchwork makes it. `why` says what step k is.
// framegen_sweep's kinds: 1 (ace-framegen-trim1) the trims' A/B (FramegenWarpSettings::trimCounts and the rest): step 1
// and 4 every trim on, 2 and 5 every trim off (the work as ace-framegen-final2 did it), 3 and 6 frame generation off (the
// game's own GPU time, the baseline the slot's cost is read against); no automatic capture (its dump would stall a step);
// done: the ini's trims again. 2 the glass sweep above.
// 3 (ace-framegen-trim2) Automatic 2x's settings (warp_sweep_auto_step), kWarpSweepAutoSteps steps, Automatic on
// throughout; no capture; done: the ini's settings again.
inline constexpr int kWarpSweepTrims = 1, kWarpSweepGlass = 2, kWarpSweepAutomatic = 3;
inline constexpr int kWarpSweepSteps = 6, kWarpSweepAutoSteps = 4;
// framegen_sweep=3's step k (1-based): its kick-in ("use 2x below N%") and headroom. 1 and 3 the defaults (90 / 25: back
// under 89% of a refresh), 2 and 4 below 55 headroom 10 (the full rate while it delivers 61% or more).
struct WarpSweepAuto {
    int belowPercent = 90, headroomPercent = 25;
};
inline WarpSweepAuto warp_sweep_auto_step(int k) { return k % 2 == 0 ? WarpSweepAuto{55, 10} : WarpSweepAuto{90, 25}; }
// Each kind's step count.
inline int warp_sweep_steps(int kind) { return kind == kWarpSweepAutomatic ? kWarpSweepAutoSteps : kWarpSweepSteps; }
struct WarpSweepStep {
    bool frameGen = true;  // false: nothing generated (the step's frame generation off)
    int glassMode = 0;     // framegen_glass_mode while on (-1: left as it is)
    const char* why = "";
    int trims = -1;        // the trims: 1 all on (as the ini has them), 0 all off, -1 left as they are
};
inline constexpr int kWarpSweepHeadRemoval = 1;     // as made, every step
inline constexpr bool kWarpSweepSoftBlend = true;   // on, every step
inline WarpSweepStep warp_sweep_step(int k, int kind = kWarpSweepGlass) {
    if (kind == kWarpSweepTrims) {
        switch (k) {
        case 3:
        case 6: return {false, -1, "frame generation off: real frames only, the game at its own rate (the baseline)", -1};
        case 2:
        case 5: return {true, -1, "frame generation on, every trim off (the work as ace-framegen-final2 did it)", 0};
        default: return {true, -1, "frame generation on, every trim on (as the ini has them)", 1};
        }
    }
    switch (k) {
    case 1:
    case 4: return {false, 0, "frame generation off: real frames only, the game at its own rate"};
    case 3:
    case 6: return {true, 1, "frame generation on, the glass held at frame N (framegen_glass_mode 1)"};
    default: return {true, 0, "frame generation on, nothing held for the glass (framegen_glass_mode 0)"};
    }
}
// framegen_sweep's value: 0 off, 1 the trims (kWarpSweepTrims), 2 the glass (kWarpSweepGlass), 3 Automatic's settings
// (kWarpSweepAutomatic); others off.
inline int warp_sweep_kind_of(int value) {
    return value == kWarpSweepTrims || value == kWarpSweepGlass || value == kWarpSweepAutomatic ? value : 0;
}
// The step (1-steps; steps + 1 once done) `elapsedNs` after the sweep started, steps `stepNs` long.
inline int warp_sweep_index(int64_t elapsedNs, int64_t stepNs, int steps = kWarpSweepSteps) {
    if (stepNs <= 0 || elapsedNs < 0)
        return 1;
    return static_cast<int>(std::min<int64_t>(elapsedNs / stepNs, steps)) + 1;
}
// The automatic capture's time into each step: 30 s, or half the step when that's shorter.
inline int64_t warp_sweep_capture_ns(int64_t stepNs) { return std::min<int64_t>(30'000'000'000, stepNs / 2); }

// The head removal check (framegen: head removal check): per texel the game's vector g, head_vector h and the swapped
// poses' hs (render pixels of the view); the residual's length under each convention, in kWarpHeadRemovalNames' order
// (0: |g|, the vectors pushed as they are; 1: |g - h|; ...; 6: |g - hs|). On car-attached pixels (still against the head
// in the playspace) the right convention leaves ~0.
struct WarpHeadSample {
    float gx = 0, gy = 0, hx = 0, hy = 0, sx = 0, sy = 0;
};
inline void warp_head_residuals(const WarpHeadSample& s, float (&r)[kWarpHeadRemovalModes]) {
    for (int m = 0; m < kWarpHeadRemovalModes; ++m) {
        float fx, fy;
        warp_head_removal_scale(m, fx, fy);
        const float hx = m == 6 ? s.sx : s.hx * fx, hy = m == 6 ? s.sy : s.hy * fy;
        r[m] = std::sqrt((s.gx - hx) * (s.gx - hx) + (s.gy - hy) * (s.gy - hy));
    }
}
// The p-quantile (0-1) of `v` (reordered); 0 when empty.
inline float warp_quantile(std::vector<float>& v, double p) {
    if (v.empty())
        return 0;
    const size_t k = std::min(v.size() - 1, static_cast<size_t>(std::clamp(p, 0.0, 1.0) * static_cast<double>(v.size() - 1) + 0.5));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}
// One class of texels (car-attached, or the world far off): its samples' medians and 90th percentiles.
struct WarpHeadClass {
    size_t n = 0;
    float gx = 0, gy = 0, gP90 = 0;       // the game's vector: median x, y; its length's p90
    float hx = 0, hy = 0, hP90 = 0;       // head_vector
    float rx = 0, ry = 0;                 // the residual g - h (as made): median x, y
    float med[kWarpHeadRemovalModes] = {}, p90[kWarpHeadRemovalModes] = {};  // each convention's residual length
    int best = -1;                        // the convention with the smallest median residual (-1: no samples)
};
inline WarpHeadClass warp_head_class(const std::vector<WarpHeadSample>& samples) {
    WarpHeadClass c;
    c.n = samples.size();
    if (samples.empty())
        return c;
    std::vector<float> a, b, len;
    a.reserve(c.n), b.reserve(c.n), len.reserve(c.n);
    const auto stat = [&](auto x, auto y, float& mx, float& my, float* p90) {
        a.clear(), b.clear(), len.clear();
        for (const WarpHeadSample& s : samples) {
            const float vx = x(s), vy = y(s);
            a.push_back(vx), b.push_back(vy), len.push_back(std::sqrt(vx * vx + vy * vy));
        }
        mx = warp_quantile(a, 0.5), my = warp_quantile(b, 0.5);
        if (p90)
            *p90 = warp_quantile(len, 0.9);
    };
    stat([](const WarpHeadSample& s) { return s.gx; }, [](const WarpHeadSample& s) { return s.gy; }, c.gx, c.gy, &c.gP90);
    stat([](const WarpHeadSample& s) { return s.hx; }, [](const WarpHeadSample& s) { return s.hy; }, c.hx, c.hy, &c.hP90);
    stat([](const WarpHeadSample& s) { return s.gx - s.hx; }, [](const WarpHeadSample& s) { return s.gy - s.hy; }, c.rx, c.ry,
         nullptr);
    std::vector<float> r[kWarpHeadRemovalModes];
    for (auto& v : r)
        v.reserve(c.n);
    for (const WarpHeadSample& s : samples) {
        float one[kWarpHeadRemovalModes];
        warp_head_residuals(s, one);
        for (int m = 0; m < kWarpHeadRemovalModes; ++m)
            r[m].push_back(one[m]);
    }
    for (int m = 0; m < kWarpHeadRemovalModes; ++m) {
        c.med[m] = warp_quantile(r[m], 0.5);
        c.p90[m] = warp_quantile(r[m], 0.9);
        if (c.best < 0 || c.med[m] < c.med[c.best])
            c.best = m;
    }
    return c;
}
// A texel of a vectors texture as (x, y): R16G16_FLOAT, R32G32_FLOAT, R16G16B16A16_FLOAT (its first two). False: a
// format not read here.
inline float warp_half(uint16_t h) {
    const uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1f, man = h & 0x3ff;
    uint32_t bits;
    if (exp == 0) {
        if (man == 0) {
            bits = sign;
        } else {  // subnormal
            int e = -1;
            uint32_t m = man;
            do {
                ++e;
                m <<= 1;
            } while ((m & 0x400) == 0);
            bits = sign | static_cast<uint32_t>(127 - 15 - e) << 23 | (m & 0x3ff) << 13;
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | man << 13;
    } else {
        bits = sign | (exp + 112) << 23 | man << 13;
    }
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
inline bool warp_vector_texel(DXGI_FORMAT format, const uint8_t* p, float& x, float& y) {
    switch (format) {
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: {
        uint16_t h[2];
        std::memcpy(h, p, 4);
        x = warp_half(h[0]), y = warp_half(h[1]);
        return true;
    }
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        std::memcpy(&x, p, 4);
        std::memcpy(&y, p + 4, 4);
        return true;
    default: return false;
    }
}
inline unsigned warp_vector_texel_bytes(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R16G16_FLOAT: return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 0;
    }
}
// A depth texel as the shader reads it (R32 float, R16 unorm or float). False: a format not read here.
inline bool warp_depth_texel(DXGI_FORMAT format, const uint8_t* p, float& d, unsigned& bytes) {
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        std::memcpy(&d, p, 4);
        bytes = 4;
        return true;
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_D16_UNORM: {
        uint16_t v;
        std::memcpy(&v, p, 2);
        d = static_cast<float>(v) / 65535.0f;
        bytes = 2;
        return true;
    }
    case DXGI_FORMAT_R16_FLOAT: {
        uint16_t v;
        std::memcpy(&v, p, 2);
        d = warp_half(v);
        bytes = 2;
        return true;
    }
    default: return false;
    }
}
// The shader's distance_of: a depth value's distance along the view's forward axis from depth = t0 + t1 / distance
// (`reversed`: 1 near); 1e30: none (the sky).
inline float warp_distance_of(float d, float t0, float t1, bool reversed) {
    const float den = reversed ? d - t0 : t0 - d;
    return std::fabs(den) > 1e-12f ? std::fabs(t1 / den) : 1e30f;
}
// The head removal check's classes: car-attached nearer than this, the world farther than kWarpHeadCheckFarM.
inline constexpr float kWarpHeadCheckNearM = 1.5f, kWarpHeadCheckFarM = 20.0f;

// The glass mask (FramegenWarpSettings::glassMode): how much a pixel's colour after the scene's translucent layers
// (`composed`: the windshield, rain on it, reflections in it, smoke) differs from the opaque scene behind them
// (`opaque`), 0-1: the largest channel's change over the brighter of the two (scale-free: the same in a dark tunnel and
// in the sun; a constant exposure between them would show everywhere as the same value: the log's mean says so). Those
// pixels don't move with the vectors (the opaque scene's): warped, the drops and the reflection are dragged with the
// track behind the glass, a second shifted copy in blocks of the vectors' texels.
inline float warp_glass_value(const float (&composed)[3], const float (&opaque)[3]) {
    float d = 0, c = 0, o = 0;
    for (int i = 0; i < 3; ++i) {
        d = std::max(d, std::fabs(composed[i] - opaque[i]));
        c = std::max(c, composed[i]);
        o = std::max(o, opaque[i]);
    }
    return std::clamp(d / (std::max(c, o) + 1e-3f), 0.0f, 1.0f);
}
inline constexpr float kWarpGlassThreshold = 0.15f;
// framegen_glass_mode's text: 0, 1 or 2 (held to them); "warp" 0, "hold" 1, "layers" 2; missing or not a number: 0
// (nothing held: the ace-framegen6c sweep showed no gain from the hold, and the windshield's double image is there with
// frame generation off too).
inline int warp_glass_mode_of(const wchar_t* text) {
    if (!text)
        return 0;
    while (*text == L' ' || *text == L'\t')
        ++text;
    if (!*text)
        return 0;
    if (_wcsnicmp(text, L"warp", 4) == 0)
        return 0;
    if (_wcsnicmp(text, L"hold", 4) == 0)
        return 1;
    if (_wcsnicmp(text, L"layer", 5) == 0)
        return 2;
    wchar_t* end = nullptr;
    const long v = std::wcstol(text, &end, 10);
    if (end == text)
        return 0;
    return static_cast<int>(std::clamp(v, 0L, 2L));
}
// The mode the warp runs (2, two layers, isn't made: run as 1).
inline int warp_glass_mode_run(int mode) { return mode >= 1 ? 1 : 0; }
// framegen_glass_threshold's text: 0.01-1 (held to it); missing or not a number: 0.15.
inline float warp_glass_threshold_of(const wchar_t* text) {
    if (!text || !*text)
        return kWarpGlassThreshold;
    wchar_t* end = nullptr;
    const double v = std::wcstod(text, &end);
    if (end == text || !std::isfinite(v))
        return kWarpGlassThreshold;
    return static_cast<float>(std::clamp(v, 0.01, 1.0));
}
// The glass mask's hold between four texels (each held fully where its value is over the threshold), as
// warp_reactive_bits_hold: a one-texel ramp at its edge, never a partial value inside it.
inline float warp_glass_hold(float v00, float v10, float v01, float v11, float fx, float fy, float threshold) {
    const auto h = [threshold](float v) { return v > threshold ? 1.0f : 0.0f; };
    const float top = h(v00) + (h(v10) - h(v00)) * fx, bottom = h(v01) + (h(v11) - h(v01)) * fx;
    return top + (bottom - top) * fy;
}

// The reactive mask (games/adapter.h FramegenView::reactive: a DLSS bias mask, ACE's): particles, smoke, spray and
// water drawn transparent, with no depth or vectors of their own, so the warp would drag them with the surface behind
// (and in the periphery in blocks of its vectors' texels). Where the mask's value r is over the threshold, the generated
// pixel is frame N's own pixel by r (as the game's UI mask keeps the real frame's pixels): the particle stays where frame
// N drew it. Neither here nor where the gather came from: nothing changes.
inline constexpr float kWarpReactiveThreshold = 0.1f;
inline float warp_reactive_weight(float r, float threshold) {
    return r > threshold ? std::clamp(r, 0.0f, 1.0f) : 0.0f;
}
// At an output pixel q whose gather came from p: the mask's hold at either (a particle at q kept; one at p not pulled
// over q).
inline float warp_reactive_hold(float atQ, float atP, float threshold) {
    return std::max(warp_reactive_weight(atQ, threshold), warp_reactive_weight(atP, threshold));
}
// A reactive mask's texel's first channel as 0-1 (its read-back breadcrumb), from its bytes in `format`; false: a format
// not decoded here.
inline float warp_half_to_float(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1f, man = h & 0x3ff;
    float v;
    if (exp == 0)
        v = std::ldexp(static_cast<float>(man), -24);
    else if (exp == 31)
        v = man ? std::nanf("") : INFINITY;
    else
        v = std::ldexp(static_cast<float>(man | 0x400), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}
inline bool warp_mask_texel(DXGI_FORMAT format, const uint8_t* texel, float& out, unsigned& bytes) {
    switch (format) {
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_TYPELESS:
        bytes = 1, out = texel[0] / 255.0f;
        return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        bytes = 4, out = texel[0] / 255.0f;
        return true;
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS: {
        uint16_t v;
        std::memcpy(&v, texel, 2);
        bytes = 2, out = v / 65535.0f;
        return true;
    }
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: {
        uint16_t v;
        std::memcpy(&v, texel, 2);
        bytes = format == DXGI_FORMAT_R16_FLOAT ? 2 : format == DXGI_FORMAT_R16G16_FLOAT ? 4 : 8;
        out = warp_half_to_float(v);
        return true;
    }
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
        bytes = 4;
        std::memcpy(&out, texel, 4);
        return true;
    default:
        return false;
    }
}
// framegen_reactive_threshold's text as a threshold: a number 0-1 (held to it); missing or not a number: 0.1.
inline float warp_reactive_threshold_of(const wchar_t* text) {
    if (!text || !*text)
        return kWarpReactiveThreshold;
    wchar_t* end = nullptr;
    const double v = std::wcstod(text, &end);
    if (end == text || !std::isfinite(v))
        return kWarpReactiveThreshold;
    return static_cast<float>(std::clamp(v, 0.0, 1.0));
}

// framegen_reactive_bits's text as reactiveBits: a byte, decimal or 0x hex (held to 0-255); "threshold" or a negative
// number: kWarpReactiveThresholdMode; missing or not a number: kWarpReactiveBitsUnset (the mod's default, else the
// core's: warp_reactive_bits_effective). "0" turns it off.
inline constexpr int kWarpReactiveThresholdMode = -1;
inline constexpr int kWarpReactiveBitsUnset = -2;
inline constexpr int kWarpReactiveBitsDefault = 0;  // the core's, for a mod that says nothing: the mask off
inline int warp_reactive_bits_of(const wchar_t* text) {
    if (!text)
        return kWarpReactiveBitsUnset;
    while (*text == L' ' || *text == L'\t')
        ++text;
    if (!*text)
        return kWarpReactiveBitsUnset;
    if (_wcsnicmp(text, L"threshold", 9) == 0)
        return kWarpReactiveThresholdMode;
    wchar_t* end = nullptr;
    const long v = std::wcstol(text, &end, 0);
    if (end == text)
        return kWarpReactiveBitsUnset;
    return v < 0 ? kWarpReactiveThresholdMode : static_cast<int>(std::min(v, 255L));
}
// The reactive bits the warp runs: the ini's (`iniBits`, unless kWarpReactiveBitsUnset), else the game's mod's default
// (`modBits`, games/adapter.h FramegenView::reactiveBits: 1-255 its flags, -1 the threshold, 0 none said), else the
// core's (kWarpReactiveBitsDefault: off).
inline int warp_reactive_bits_effective(int iniBits, int modBits) {
    if (iniBits != kWarpReactiveBitsUnset)
        return iniBits;
    if (modBits == kWarpReactiveThresholdMode || (modBits > 0 && modBits <= 255))
        return modBits;
    return kWarpReactiveBitsDefault;
}
// A texel's byte as the bit-flag hold reads it: held (1) where it has one of `bits`.
inline float warp_reactive_bit_hold(unsigned byte, int bits) {
    return bits > 0 && (byte & static_cast<unsigned>(bits)) ? 1.0f : 0.0f;
}
// The bit-flag hold at a point between four texels (h00 its top-left's hold, fx, fy its place between them): bilinear,
// so a held region's edge is a one-texel ramp, never a partial value inside it.
inline float warp_reactive_bits_hold(float h00, float h10, float h01, float h11, float fx, float fy) {
    const float top = h00 + (h10 - h00) * fx, bottom = h01 + (h11 - h01) * fx;
    return top + (bottom - top) * fy;
}
// A mask's bytes (count[v]: texels or counted pixels of byte v, of `total`) as the log has them: the `top` commonest,
// most first, each "v (0xvv) share%" with its bits; "none" without any.
inline std::string warp_mask_top_bytes(const uint64_t (&count)[256], uint64_t total, int top) {
    if (!total)
        return "none";
    int order[256];
    for (int v = 0; v < 256; ++v)
        order[v] = v;
    std::stable_sort(order, order + 256, [&](int a, int b) { return count[a] > count[b]; });
    std::string out;
    for (int k = 0; k < top && count[order[k]]; ++k) {
        const int v = order[k];
        char part[96];
        int n = std::snprintf(part, sizeof(part), "%s%d (0x%02x", k ? ", " : "", v, v);
        if (v) {
            n += std::snprintf(part + n, sizeof(part) - n, ": bit");
            for (int b = 0; b < 8; ++b)
                if ((v >> b) & 1)
                    n += std::snprintf(part + n, sizeof(part) - n, " %d", b);
        }
        std::snprintf(part + n, sizeof(part) - n, ") %.2f%%", 100.0 * static_cast<double>(count[v]) / static_cast<double>(total));
        out += part;
    }
    return out.empty() ? "none" : out;
}
// framegen_debug_reactive's colours, bit 0 to 7 (several bits: their mean), half over the generated image.
inline constexpr const char* kWarpReactiveBitNames[8] = {"red", "green", "blue", "yellow", "cyan", "magenta", "white", "orange"};
// The warp's counts buffer: 16 counters, then the mask's byte histogram of the counted pixels (outside the focus box,
// then in it: 256 each), then the glass mask's 8 (kWarpGlass*: outside the focus box, in it).
inline constexpr unsigned kWarpCounters = 16, kWarpHistogramOffset = kWarpCounters, kWarpGlassOffset = kWarpCounters + 512,
                          kWarpCountsTotal = kWarpGlassOffset + 8;
// The glass counters, each a pair (outside the focus box, in it), from kWarpGlassOffset: the counted pixels with glass
// inputs, of those held (the hold at least 0.5), the sum of the glass value there (x 255), with any glass (over 0.02).
inline constexpr unsigned kWarpGlassCounted = 0, kWarpGlassHeld = 2, kWarpGlassValueSum = 4, kWarpGlassAny = 6;
static_assert(kWarpGlassOffset * 4 == 2112, "the warp shader's glass counters start at byte 2112");

inline constexpr float kWarpFraction = 0.5f;  // half a game frame: the generated frame between N and N+1

inline constexpr float kWarpGameFractionMin = 0.35f, kWarpGameFractionMax = 0.65f;

// The glitch capture (FramegenWarpSettings::capture): slots kept for eyes of outW x outH, each slot two images of both
// eyes at a sixteenth of their size each way (4 bytes a texel): as many as kWarpSnapBudgetBytes holds, 8 to
// kWarpSnapSlotsMax (4 s at 36 slots a second).
inline constexpr uint64_t kWarpSnapBudgetBytes = 200ull << 20;
inline constexpr unsigned kWarpSnapSlotsMax = 144;
inline unsigned warp_snap_slots(unsigned outW, unsigned outH) {
    const uint64_t sw = std::max(1u, (outW + 15) / 16), sh = std::max(1u, (outH + 15) / 16);
    const uint64_t perSlot = 2 * (2 * sw * sh * 4);
    return static_cast<unsigned>(std::clamp<uint64_t>(kWarpSnapBudgetBytes / perSlot, 8, kWarpSnapSlotsMax));
}
// The glitch capture's full-resolution crops: kWarpCropW x kWarpCropH of each eye around the focus box's centre (the
// image's centre without a focus view), generated and frame N, both eyes side by side, for the last kWarpCropSlots slots
// (12 x 2 x 2048 x 640 x 4 bytes: 126 MB).
inline constexpr unsigned kWarpCropW = 1024, kWarpCropH = 640, kWarpCropSlots = 12;
// Its diagnostic images per crop (framegen_capture): the game's vectors, head_vector, the push, the path map (warp_ps
// debug 3), at half the crop's size each way (12 x 4 x 1024 x 320 x 4 bytes: 63 MB).
inline constexpr unsigned kWarpDiagImages = 4;
inline constexpr const wchar_t* kWarpDiagNames[kWarpDiagImages] = {L"vectors", L"head", L"push", L"path"};
// A crop's part of an eye (u0, v0, du, dv of its uv) around the point at uv (cx, cy), kept inside the eye; the whole eye
// along an axis it is smaller than the crop on.
inline void warp_crop_part(float cx, float cy, float eyeW, float eyeH, float (&part)[4]) {
    const float du = eyeW > kWarpCropW ? static_cast<float>(kWarpCropW) / eyeW : 1.0f;
    const float dv = eyeH > kWarpCropH ? static_cast<float>(kWarpCropH) / eyeH : 1.0f;
    part[0] = std::clamp(cx - du / 2, 0.0f, 1.0f - du);
    part[1] = std::clamp(cy - dv / 2, 0.0f, 1.0f - dv);
    part[2] = du;
    part[3] = dv;
}
inline constexpr float kWarpCoverFractionMin = 0.5f, kWarpCoverFractionMax = 1.0f;

// A late-frame cover's fraction: the slot's time past real frame N over the game's step, held to [0.5, 1]; 0.75 without
// the game's step.
inline float warp_fraction_cover(int64_t slotPastN, int64_t gameInterval) {
    if (slotPastN <= 0 || gameInterval <= 0)
        return 0.75f;
    const double f = static_cast<double>(slotPastN) / static_cast<double>(gameInterval);
    return static_cast<float>(std::clamp(f, static_cast<double>(kWarpCoverFractionMin),
                                         static_cast<double>(kWarpCoverFractionMax)));
}

// The push's fraction from the game's own timing: the slot's time past real frame N (display times, ns) over the time
// between the game's starts of frames N-1 and N (ns, its simulation's step), held to [0.35, 0.65]; 0.5 without both.
inline float warp_fraction_game(int64_t slotPastN, int64_t gameInterval) {
    if (slotPastN <= 0 || gameInterval <= 0)
        return kWarpFraction;
    const double f = static_cast<double>(slotPastN) / static_cast<double>(gameInterval);
    return static_cast<float>(std::clamp(f, static_cast<double>(kWarpGameFractionMin),
                                         static_cast<double>(kWarpGameFractionMax)));
}

// A 5-sample median of the game's xrBeginFrame intervals (ns), rejecting non-positive values and long stalls (> 250 ms)
// so a single irregular frame on split threads doesn't bounce the push fraction.
struct WarpIntervalMedian {
    static constexpr int kWindow = 5;
    static constexpr int64_t kMaxValidNs = 250'000'000;
    int64_t samples[kWindow] = {};
    int count = 0;
    int next = 0;

    void reset() {
        count = next = 0;
    }
    void push(int64_t ns) {
        if (ns <= 0 || ns > kMaxValidNs)
            return;
        samples[next] = ns;
        next = (next + 1) % kWindow;
        if (count < kWindow)
            ++count;
    }
    int64_t median() const {
        if (count <= 0)
            return 0;
        int64_t tmp[kWindow];
        for (int i = 0; i < count; ++i)
            tmp[i] = samples[i];
        std::nth_element(tmp, tmp + count / 2, tmp + count);
        return tmp[count / 2];
    }
};

// The simulation step (ns) that produced frame N's motion vectors: the mod's own frameTimeMs when valid (2-100 ms, e.g.
// ACE's NGX FrameTimeDeltaInMsec), else the smoothed xrBeginFrame median.
inline int64_t warp_game_interval_ns(float modFrameTimeMs, int64_t medianBeginNs) {
    if (std::isfinite(modFrameTimeMs) && modFrameTimeMs >= 2.0f && modFrameTimeMs <= 100.0f)
        return static_cast<int64_t>(static_cast<double>(modFrameTimeMs) * 1e6);
    return medianBeginNs;
}

// The push's fraction of the vectors for a generated frame at `slotTime`: its time past real frame N over the time the
// vectors span (N-1 -> N, their display times). 0.5 at half rate; a third after a frame that took three periods (the
// vectors then span three periods, the slot is one on). Clamped to [0.2, 1]; 0.5 without both frames.
inline float warp_fraction(XrTime slotTime, XrTime realTime, XrTime previousRealTime) {
    if (realTime <= previousRealTime || previousRealTime <= 0 || slotTime <= realTime)
        return kWarpFraction;
    const double f = static_cast<double>(slotTime - realTime) / static_cast<double>(realTime - previousRealTime);
    return static_cast<float>(std::clamp(f, 0.2, 1.0));
}
inline constexpr int kWarpIterations = 5;
// A push this short: the pixel stays (the gather from q stays at q). A hundredth of a pixel: the read at q and at q
// moved by this are the same, so there is no edge where it starts. (0.05 px with the colour check from 1 px drew an oval
// about the point driven towards, where the far road and the sky move less than that: frame N's own pixels inside, the
// warped and checked ones outside; debug runs, untinted ovals on the road ahead.)
inline constexpr float kWarpStill = 0.01f;

struct Vec2 {
    float x = 0, y = 0;
};

// The mapping from the outer view's vectors to the output's pixels (one eye).
struct WarpGeometry {
    float outTan[4] = {};    // the output view's tangents: left, right, up, down (its projection view's FOV)
    float outerTan[4] = {};  // the outer view's: left, right, up, down (EyeComposition::outerTan)
    float outW = 0, outH = 0;  // the output view's pixels
    float vecW = 0, vecH = 0;  // the outer view's vectors' (its render size)
};

inline void fov_tangents_of(const XrFovf& fov, float (&t)[4]) {
    t[0] = std::tan(fov.angleLeft);
    t[1] = std::tan(fov.angleRight);
    t[2] = std::tan(fov.angleUp);
    t[3] = std::tan(fov.angleDown);
}

// Output pixel (x, y) (its centre at +0.5) -> the outer view's uv (0..1 across it; outside: no vectors there).
inline Vec2 warp_outer_uv(const WarpGeometry& g, float x, float y) {
    const float tx = g.outTan[0] + x / g.outW * (g.outTan[1] - g.outTan[0]);
    const float ty = g.outTan[2] - y / g.outH * (g.outTan[2] - g.outTan[3]);
    return {(tx - g.outerTan[0]) / (g.outerTan[1] - g.outerTan[0]), (g.outerTan[2] - ty) / (g.outerTan[2] - g.outerTan[3])};
}

// An outer view vector (its pixels) -> output pixels: the tangents per pixel of each.
inline Vec2 warp_vector_scale(const WarpGeometry& g) {
    return {((g.outerTan[1] - g.outerTan[0]) / g.vecW) * (g.outW / (g.outTan[1] - g.outTan[0])),
            ((g.outerTan[2] - g.outerTan[3]) / g.vecH) * (g.outH / (g.outTan[2] - g.outTan[3]))};
}

// The push f for a vector v (output pixels, towards the frame before): -fraction v, at most `limitPx` long.
inline Vec2 warp_push(Vec2 v, float limitPx) {
    Vec2 f{-kWarpFraction * v.x, -kWarpFraction * v.y};
    const float len = std::sqrt(f.x * f.x + f.y * f.y);
    if (limitPx > 0 && len > limitPx) {
        f.x *= limitPx / len;
        f.y *= limitPx / len;
    }
    return f;
}

// The thresholds for a suppression strength (0-100; 0: none).
struct WarpThresholds {
    bool on = false;
    float residualPx = 0;  // the gather unsettled by more: suppressed
    float motionPx = 0;    // p's push and q's apart by more ...
    float depthRatio = 0;  // ... with p this many times farther than q: disoccluded, suppressed
};
inline WarpThresholds warp_thresholds(int suppression) {
    WarpThresholds t;
    const float s = static_cast<float>(std::clamp(suppression, 0, 100)) / 100.0f;
    t.on = s > 0;
    t.residualPx = 6.0f + (0.75f - 6.0f) * s;
    t.motionPx = 48.0f + (2.0f - 48.0f) * s;
    t.depthRatio = 3.0f + (1.1f - 3.0f) * s;
    return t;
}

// A reversed depth (1 near) -> distance: depth = terms[0] + terms[1] / distance.
inline float warp_distance(float depth, const float (&terms)[2]) {
    const float den = depth - terms[0];
    return den > 1e-12f ? terms[1] / den : 1e30f;
}

struct WarpSample {
    Vec2 from;            // where frame N is read (the output's pixels): the gather's pixel, or q where held
    bool suppressed = false;  // blend at least a half (counted, and the debug's red)
    bool moved = false;   // pushed by more than a tenth of a pixel
    float residual = 0;
    float blend = 0;      // the unwarped pixel's share (0: the gather's pixel, 1: frame N's own at q), soft
};

inline float warp_smoothstep(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

// Soft suppression (the shader's): the unwarped pixel's share by how unsettled the gather is (a ramp around the
// residual threshold) and by how disoccluded (motions apart around the motion threshold, times p farther than q
// around the depth ratio). No hard cut where the shares cross: the edge of the held area blends. With `disocclusionBg`,
// disoccluded pixels keep the farther background sample `p` instead of blending back to `q` (ghosting the foreground).
inline float warp_blend(float residual, float motionApart, float depthRatio, const WarpThresholds& t,
                        bool disocclusionBg = false) {
    if (!t.on)
        return 0;
    const float unsettled = warp_smoothstep(t.residualPx * 0.5f, t.residualPx * 1.5f, residual);
    const float apart = warp_smoothstep(t.motionPx * 0.5f, t.motionPx * 1.5f, motionApart);
    const float farther = warp_smoothstep(1.0f + (t.depthRatio - 1.0f) * 0.5f, 1.0f + (t.depthRatio - 1.0f) * 1.5f,
                                          depthRatio);
    const float disocc = apart * farther;
    return disocclusionBg ? unsettled * (1.0f - disocc) : std::max(unsettled, disocc);
}

// The gather for output pixel q (its centre), `push(p)` the push at p (the output's pixels) and `distance(p)` the
// surface's distance there.
template <class Push, class Distance>
WarpSample warp_gather(Vec2 q, const Push& push, const Distance& distance, const WarpThresholds& t,
                       bool disocclusionBg = false) {
    if (const Vec2 f0 = push(q); std::hypot(f0.x, f0.y) < kWarpStill) {  // still (the shader's early way out)
        WarpSample still;
        still.from = q;
        return still;
    }
    Vec2 p = q;
    for (int i = 0; i < kWarpIterations; ++i) {
        const Vec2 f = push(p);
        p = {q.x - f.x, q.y - f.y};
    }
    const Vec2 fp = push(p), fq = push(q);
    WarpSample s;
    s.from = p;
    s.residual = std::hypot(p.x + fp.x - q.x, p.y + fp.y - q.y);
    s.moved = std::hypot(fp.x, fp.y) > 0.1f;
    if (t.on) {
        const float apart = std::hypot(fp.x - fq.x, fp.y - fq.y);
        const float ratio = apart > t.motionPx * 0.5f ? distance(p) / std::max(distance(q), 1e-6f) : 1.0f;
        s.blend = warp_blend(s.residual, apart, ratio, t, disocclusionBg);
        s.suppressed = s.blend >= 0.5f;
        if (s.suppressed)
            s.from = q;
    }
    return s;
}

// The focus view's place for an output pixel's tangents (tx, ty) in its eye's frame: the direction turned into the
// focus camera's frame (rotation, row-major: EyeComposition::rotation), its tangents there over the focus view's
// (left, right, up, down): uv 0..1 across it.
inline Vec2 warp_focus_uv(const float (&rotation)[9], const float (&focusTan)[4], float tx, float ty) {
    const float d[3] = {tx, ty, -1};
    float f[3];
    for (int r = 0; r < 3; ++r)
        f[r] = rotation[r * 3] * d[0] + rotation[r * 3 + 1] * d[1] + rotation[r * 3 + 2] * d[2];
    const float z = f[2] < -1e-6f ? -f[2] : 1e-6f;
    const float fx = f[0] / z, fy = f[1] / z;
    return {(fx - focusTan[0]) / (focusTan[1] - focusTan[0]), (focusTan[2] - fy) / (focusTan[2] - focusTan[3])};
}

// The focus view's share of the push there: 1 well inside its box, 0 outside, ramped over the feather (a share of the
// box) inside its edge, as the compositor blends the focus view over the periphery.
inline float warp_focus_weight(Vec2 uv, float feather) {
    const float edge = std::min(std::min(uv.x, 1 - uv.x), std::min(uv.y, 1 - uv.y));
    if (edge <= 0)
        return 0;
    return feather > 1e-4f ? std::clamp(edge / feather, 0.0f, 1.0f) : 1.0f;
}

// The colour check's start: a luma mismatch (|now - before| over the brighter, plus 0.02) from which frame N's pixel is
// held, all of it from twice this. A car's shadow on lit asphalt is well over a half; the 20% periphery's shimmer on
// detail mostly under a quarter.
inline constexpr float kWarpColourMismatch = 0.25f;

// A unit quaternion (x, y, z, w) as a rotation matrix (rows): the eye's frame -> the space its pose is in.
inline void warp_quat_matrix(const float q[4], float m[9]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z), m[1] = 2 * (x * y - z * w), m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w), m[4] = 1 - 2 * (x * x + z * z), m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w), m[7] = 2 * (y * z + x * w), m[8] = 1 - 2 * (x * x + y * y);
}

// The head's turn between two real frames: frame N's eye frame -> the frame before's (rows), from their eyes'
// orientations in the same space: before^T x now.
inline void warp_turn(const float before[4], const float now[4], float m[9]) {
    float b[9], n[9];
    warp_quat_matrix(before, b);
    warp_quat_matrix(now, n);
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            m[r * 3 + c] = b[0 * 3 + r] * n[0 * 3 + c] + b[1 * 3 + r] * n[1 * 3 + c] + b[2 * 3 + r] * n[2 * 3 + c];
}

// Head-only reprojection (a game whose vectors carry the head's own motion: FramegenView::headRemoved false, ACE's DLSS
// vectors). The warp extrapolates the world's motion only (the runtime reprojects the head), so before the push each
// texel's vector has the head's part taken out: where a still world point drawn there stood in the frame before's view,
// from the two real frames' view poses (and the frame before's tangents), as a vector in the view's render pixels
// towards it, the same convention as the game's. The turn needs no depth; the move takes the texel's distance (its depth
// through the depth terms; none, at the sky: the turn alone). A pure head motion leaves no residual: the world stands
// still in the generated frame, as it should. A game that takes the head out itself (LMU) never runs this.
struct WarpHead {
    bool on = false;
    float turn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // this view's frame -> the frame before's view frame (rows)
    float move[3] = {};                          // this view's position in the frame before's view frame (m)
    float prevTan[4] = {};                       // the frame before's view tangents: left, right, up, down
};

// A view's frame -> the space its pose is in (rows), from its orientation (x, y, z, w); for a focus view whose frame is
// turned against its eye by `rotation` (EyeComposition::rotation: the eye's frame -> the focus view's), that turn too.
inline void warp_view_frame(const float q[4], const float* rotation, float m[9]) {
    float e[9];
    warp_quat_matrix(q, e);
    if (!rotation) {
        for (int i = 0; i < 9; ++i)
            m[i] = e[i];
        return;
    }
    for (int r = 0; r < 3; ++r)  // E R^T: the focus frame -> the eye's -> the space
        for (int c = 0; c < 3; ++c)
            m[r * 3 + c] = e[r * 3 + 0] * rotation[c * 3 + 0] + e[r * 3 + 1] * rotation[c * 3 + 1] + e[r * 3 + 2] * rotation[c * 3 + 2];
}

// The head's motion between two real frames for one view: its frame now (`mc`, position `pc`) and the frame before's
// (`mp`, `pp`), both in the same space, and the frame before's tangents.
inline WarpHead warp_head(const float mc[9], const float pc[3], const float mp[9], const float pp[3], const float (&prevTan)[4]) {
    WarpHead h;
    h.on = true;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            h.turn[r * 3 + c] = mp[0 * 3 + r] * mc[0 * 3 + c] + mp[1 * 3 + r] * mc[1 * 3 + c] + mp[2 * 3 + r] * mc[2 * 3 + c];
    const float d[3] = {pc[0] - pp[0], pc[1] - pp[1], pc[2] - pp[2]};
    for (int r = 0; r < 3; ++r)
        h.move[r] = mp[0 * 3 + r] * d[0] + mp[1 * 3 + r] * d[1] + mp[2 * 3 + r] * d[2];
    for (int i = 0; i < 4; ++i)
        h.prevTan[i] = prevTan[i];
    return h;
}

// The head's own motion at render pixel (x, y) of a view (its tangents `tan`, `w` x `h` render pixels; the pixel's
// distance along the view's forward axis, 1e30 or more: none), as the game's vector for a still world point there would
// be: towards the frame before, in render pixels, x right and y down. The shader's head_vector.
inline Vec2 warp_head_vector(const WarpHead& hm, const float (&tan)[4], float w, float h, float x, float y, float distance) {
    if (!hm.on)
        return {};
    const float d[3] = {tan[0] + x / w * (tan[1] - tan[0]), tan[2] - y / h * (tan[2] - tan[3]), -1};
    float r[3];
    for (int i = 0; i < 3; ++i) {
        r[i] = hm.turn[i * 3] * d[0] + hm.turn[i * 3 + 1] * d[1] + hm.turn[i * 3 + 2] * d[2];
        if (distance < 1e29f)
            r[i] += hm.move[i] / distance;
    }
    if (r[2] > -1e-6f)
        return {};  // behind the frame before's view: nothing to take out
    const float tx = r[0] / -r[2], ty = r[1] / -r[2];
    const float px = (tx - hm.prevTan[0]) / (hm.prevTan[1] - hm.prevTan[0]) * w;
    const float py = (hm.prevTan[2] - ty) / (hm.prevTan[2] - hm.prevTan[3]) * h;
    return {px - x, py - y};
}

// Constant buffer layout shared by kWarpShader (D3D11 in framegen.cpp and native D3D12 in framegen_d3d12.cpp).
struct WarpConstants {
    float outTan[4], outerTan[4], size[4], src[4], dst[4], thr[4], misc[4], misc2[4], dsz[4];
    float focusTan[4], rot0[4], rot1[4], rot2[4], focus[4];
    float jit[4];
    float hist[4], hrot0[4], hrot1[4], hrot2[4];
    float ui[4], uiOuter[4], uiFocus[4];
    float hrel0[4], hrel1[4], hrel2[4], head[4];
    float snap[4];
    float hm0[4], hm1[4], hm2[4], hmTan[4], hmPrev[4], hmSize[4], hmMisc[4];  // push_ps: WarpHead (head_vector)
    float react[4];   // the reactive mask: the outer view's on, the focus view's on, the threshold, its bits
    float react2[4];  // framegen_debug_reactive on
    float glass[4];   // the glass mask: the outer view's inputs on, the focus view's on, the threshold, the mode run
    float hmVar[4];   // push_ps: head_vector's factor x, y (framegen_head_removal), z 1 subtracted
    float diag[4];    // diag_ps: the image (0 the game's vectors, 1 head_vector, 2 the push), the view (0 outer, 1 focus)
    float cnt[4];     // ps: x counted pixels' mask; y framegen_disocclusion_bg
};

}  // namespace simqvfr::layer

#include "framegen_warp_shader.h"
#include "framegen_interp_shader.h"
