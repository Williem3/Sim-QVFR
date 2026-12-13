// Assetto Corsa's mod, 0.9.5: the jitter-follow probe's pure parts (tests/ac_jitter_test.cpp). Built with the SDK
// alone. The probe ([mod_ac] ac_jitter_probe=1, ini only, off by default) moves each eye's located FOV
// (qvfr_jitter_views) by a known sub-pixel offset, eight phases in turn, for a window of scene frames, and reads the
// game's projection of the same frames back from cbCamera (its off-axis terms: +72 x, +88 y, as stored): a game that
// rebuilds its projection from the located FOV each frame follows the offsets (an upscaler's jitter can go through the
// located FOV), one that took it once (at the race's start) doesn't. Outside the window the FOV is untouched.
//
// The offsets: Halton (2, 3), the first eight, less 0.5: pixels, x right, y down. A frustum moved so the picture shifts
// by (jx, jy) pixels has its clip shift (2 jx / W, -2 jy / H); its edges' tangents move by -jx (R - L) / W across and by
// +jy (U - D) / H up-down (y up), and its off-axis terms ((R + L) / (R - L), (U + D) / (U - D)) by minus the clip shift.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

inline constexpr int kJitterPhases = 8;
inline constexpr uint64_t kJitterFrames = 200;  // the window's length, scene frames
inline constexpr int kJitterMaxLag = 3;

inline double jitter_halton(int index, int base) {
    double f = 1, r = 0;
    for (int i = index; i > 0; i /= base) {
        f /= base;
        r += f * (i % base);
    }
    return r;
}
// Phase p's offset in pixels (x right, y down).
inline void jitter_phase(int p, double& jx, double& jy) {
    const int i = (p % kJitterPhases + kJitterPhases) % kJitterPhases + 1;
    jx = jitter_halton(i, 2) - 0.5;
    jy = jitter_halton(i, 3) - 0.5;
}

// Tangents (left, right, up, down; x right, y up) moved so the picture shifts by (jx, jy) pixels of a W x H view.
inline void jitter_tangents(const double (&in)[4], double jx, double jy, uint32_t w, uint32_t h, double (&out)[4]) {
    const double dx = w ? -jx * (in[1] - in[0]) / w : 0, dy = h ? jy * (in[2] - in[3]) / h : 0;
    out[0] = in[0] + dx;
    out[1] = in[1] + dx;
    out[2] = in[2] + dy;
    out[3] = in[3] + dy;
}
// The off-axis terms of a frustum's tangents.
inline void jitter_off_axis(const double (&t)[4], double& ox, double& oy) {
    ox = t[1] != t[0] ? (t[1] + t[0]) / (t[1] - t[0]) : 0;
    oy = t[2] != t[3] ? (t[2] + t[3]) / (t[2] - t[3]) : 0;
}

// One frame of one eye: the off-axis terms the located FOV had unjittered and jittered (at the locate of `frame`), and
// those the game's projection had when it drew `frame` (measured; valid when read back).
struct JitterSample {
    uint64_t frame = 0;
    int eye = 0;
    int phase = -1;  // the offset's phase at the locate (-1: unjittered)
    int calls = 0;   // the stereo locates seen for this frame and view (the last one's FOV kept)
    bool located = false, measured = false;
    double unX = 0, unY = 0, jitX = 0, jitY = 0;  // expected (unjittered, jittered)
    double mX = 0, mY = 0;                        // measured (cbCamera +72, +88)
};

struct JitterResult {
    double follow = 0;     // share of judged frames that followed, at the best lag
    int lag = 0;           // frames between the locate and the frame drawn with it (the best)
    size_t judged = 0;
    double maxErr = 0;     // the largest clip-unit miss at the best lag, over the frames that followed
    int phases = 0;        // distinct phases among the judged frames
    bool rebuilds = false; // the game rebuilds its projection each frame (follow at or over kJitterRebuilds)
    double byLag[kJitterMaxLag + 1] = {};   // the share followed at each lag
    double even = 0, odd = 0;               // at the best lag, over the even and the odd frames
    double callsPerFrame = 0;               // stereo locates a frame and view, as seen
};
inline constexpr double kJitterRebuilds = 0.9;  // under it (and over a tenth): it follows on some frames only

// Each measured frame's shift from its own unjittered terms against each candidate lag's expected shift (the measured
// terms' sign taken as the game's: the comparison is of magnitudes moved the same way). A frame follows when both axes
// match within `tol` clip units.
inline JitterResult jitter_judge(const std::vector<JitterSample>& s, double tol) {
    JitterResult best;
    const auto at = [&](uint64_t frame, int eye) -> const JitterSample* {
        for (const JitterSample& x : s)
            if (x.frame == frame && x.eye == eye && x.located)
                return &x;
        return nullptr;
    };
    for (int lag = 0; lag <= kJitterMaxLag; ++lag) {
        size_t judged = 0, followed = 0, evenJ = 0, evenF = 0;
        double maxErr = 0;
        bool phaseSeen[kJitterPhases] = {};
        for (const JitterSample& m : s) {
            if (!m.measured || m.frame < static_cast<uint64_t>(lag))
                continue;
            const JitterSample* e = at(m.frame - static_cast<uint64_t>(lag), m.eye);
            const JitterSample* u = at(m.frame, m.eye);
            if (!e || !u)
                continue;
            const double sx = (m.mX < 0) == (u->unX < 0) ? 1.0 : -1.0, sy = (m.mY < 0) == (u->unY < 0) ? 1.0 : -1.0;
            const double dmX = m.mX - sx * u->unX, dmY = m.mY - sy * u->unY;
            const double deX = sx * (e->jitX - e->unX), deY = sy * (e->jitY - e->unY);
            const double err = std::max(std::fabs(dmX - deX), std::fabs(dmY - deY));
            ++judged;
            const bool even = m.frame % 2 == 0;
            evenJ += even ? 1 : 0;
            if (err <= tol)
                evenF += even ? 1 : 0;
            if (err <= tol) {
                ++followed;
                maxErr = std::max(maxErr, err);
                if (e->phase >= 0 && e->phase < kJitterPhases)
                    phaseSeen[e->phase] = true;
            }
        }
        const double follow = judged ? static_cast<double>(followed) / static_cast<double>(judged) : 0;
        best.byLag[lag] = follow;
        if (judged && (best.judged == 0 || follow > best.follow)) {
            best.even = evenJ ? static_cast<double>(evenF) / static_cast<double>(evenJ) : 0;
            best.odd = judged > evenJ ? static_cast<double>(followed - evenF) / static_cast<double>(judged - evenJ) : 0;
            best.follow = follow;
            best.lag = lag;
            best.judged = judged;
            best.maxErr = maxErr;
            best.phases = 0;
            for (bool b : phaseSeen)
                best.phases += b ? 1 : 0;
        }
    }
    best.rebuilds = best.judged && best.follow >= kJitterRebuilds;
    size_t located = 0, calls = 0;
    for (const JitterSample& x : s)
        if (x.located) {
            ++located;
            calls += static_cast<size_t>(std::max(x.calls, 1));
        }
    best.callsPerFrame = located ? static_cast<double>(calls) / static_cast<double>(located) : 0;
    return best;
}

inline std::string jitter_text(const JitterResult& r, uint64_t frames) {
    return printf_string(
        "ac probe: jitter: follow=%.1f lag_frames=%d phases=%d max_err=%.6f judged=%zu frames=%llu by_lag=%.1f/%.1f/%.1f/%.1f "
        "even=%.1f odd=%.1f locates_per_frame=%.2f -> %s",
        100.0 * r.follow, r.lag, r.phases, r.maxErr, r.judged, static_cast<unsigned long long>(frames), 100.0 * r.byLag[0],
        100.0 * r.byLag[1], 100.0 * r.byLag[2], 100.0 * r.byLag[3], 100.0 * r.even, 100.0 * r.odd, r.callsPerFrame,
        !r.judged         ? "not judged (no frame measured: ac_checks off, or the window not reached)"
        : r.rebuilds      ? "the game rebuilds its projection each frame"
        : r.follow > 0.1  ? "it follows on some frames only (by lag and even/odd frames above): jitter through the located FOV "
                            "would reach only those frames' pictures"
                          : "reads it once (jitter through the located FOV will not reach the picture)");
}

}  // namespace acmod
