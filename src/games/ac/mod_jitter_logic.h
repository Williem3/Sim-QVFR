// Assetto Corsa's mod, 0.9.6: the jitter-follow probe's pure parts (tests/ac_jitter_test.cpp). Built with the SDK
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
#include <cstring>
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
    // 0.9.9: at the best lag, each eye's share followed, each phase's (-1: none judged), and the sign taken per eye and
    // axis (+1 the located FOV's own, -1 flipped, 0: no sample matched under either).
    double eye[2] = {};
    double byPhase[kJitterPhases] = {};
    int sign[2][2] = {};  // [eye][x, y]
};
inline constexpr double kJitterRebuilds = 0.9;  // under it (and over a tenth): it follows on some frames only

// One measured frame against the locate `lag` frames before it: its shift from its own unjittered terms (dm) and the
// locate's jitter (de), both under the sign `s` per axis taken as the game's.
struct JitterPair {
    const JitterSample* m = nullptr;  // measured
    const JitterSample* e = nullptr;  // the locate drawn with (lag frames before)
    const JitterSample* u = nullptr;  // the measured frame's own locate (its unjittered terms)
};
inline void jitter_shift(const JitterPair& p, int axis, double s, double& dm, double& de) {
    const double mv = axis ? p.m->mY : p.m->mX, un = axis ? p.u->unY : p.u->unX;
    const double ej = axis ? p.e->jitY : p.e->jitX, eu = axis ? p.e->unY : p.e->unX;
    dm = mv - s * un;
    de = s * (ej - eu);
}

inline std::vector<JitterPair> jitter_pairs(const std::vector<JitterSample>& s, int lag) {
    const auto at = [&](uint64_t frame, int eye) -> const JitterSample* {
        for (const JitterSample& x : s)
            if (x.frame == frame && x.eye == eye && x.located)
                return &x;
        return nullptr;
    };
    std::vector<JitterPair> out;
    for (const JitterSample& m : s) {
        if (!m.measured || m.frame < static_cast<uint64_t>(lag) || m.eye < 0 || m.eye > 1)
            continue;
        JitterPair p;
        p.m = &m;
        p.e = at(m.frame - static_cast<uint64_t>(lag), m.eye);
        p.u = at(m.frame, m.eye);
        if (p.e && p.u)
            out.push_back(p);
    }
    return out;
}

// The sign per eye and axis under which most of the window's samples match (one sign for the window, never one taken
// from a value that can be 0: a symmetric FOV's off-axis term is exactly 0, and its measured term then carries the
// jitter's own sign). Ties and no match at all: +1 (reported 0 when nothing matched).
inline void jitter_signs(const std::vector<JitterPair>& pairs, double tol, int (&sign)[2][2]) {
    for (int eye = 0; eye < 2; ++eye)
        for (int axis = 0; axis < 2; ++axis) {
            size_t plus = 0, minus = 0;
            for (const JitterPair& p : pairs) {
                if (p.m->eye != eye)
                    continue;
                double dm, de;
                jitter_shift(p, axis, 1.0, dm, de);
                plus += std::fabs(dm - de) <= tol ? 1 : 0;
                jitter_shift(p, axis, -1.0, dm, de);
                minus += std::fabs(dm - de) <= tol ? 1 : 0;
            }
            sign[eye][axis] = !plus && !minus ? 0 : minus > plus ? -1 : 1;
        }
}

// The miss of one pair (clip units, the larger axis) under the signs taken.
inline double jitter_error(const JitterPair& p, const int (&sign)[2][2]) {
    double err = 0;
    for (int axis = 0; axis < 2; ++axis) {
        double dm, de;
        jitter_shift(p, axis, sign[p.m->eye][axis] < 0 ? -1.0 : 1.0, dm, de);
        err = std::max(err, std::fabs(dm - de));
    }
    return err;
}

// Each measured frame's shift from its own unjittered terms against each candidate lag's expected shift, the sign per
// eye and axis settled over the window (jitter_signs). A frame follows when both axes match within `tol` clip units.
inline JitterResult jitter_judge(const std::vector<JitterSample>& s, double tol) {
    JitterResult best;
    for (int lag = 0; lag <= kJitterMaxLag; ++lag) {
        const std::vector<JitterPair> pairs = jitter_pairs(s, lag);
        int sign[2][2];
        jitter_signs(pairs, tol, sign);
        size_t judged = 0, followed = 0, evenJ = 0, evenF = 0;
        size_t eyeJ[2] = {}, eyeF[2] = {}, phaseJ[kJitterPhases] = {}, phaseF[kJitterPhases] = {};
        double maxErr = 0;
        bool phaseSeen[kJitterPhases] = {};
        for (const JitterPair& p : pairs) {
            const double err = jitter_error(p, sign);
            const bool follows = err <= tol;
            const bool even = p.m->frame % 2 == 0;
            const int ph = p.e->phase;
            const bool phased = ph >= 0 && ph < kJitterPhases;
            ++judged;
            evenJ += even ? 1 : 0;
            ++eyeJ[p.m->eye];
            if (phased)
                ++phaseJ[ph];
            if (follows) {
                ++followed;
                evenF += even ? 1 : 0;
                ++eyeF[p.m->eye];
                maxErr = std::max(maxErr, err);
                if (phased) {
                    ++phaseF[ph];
                    phaseSeen[ph] = true;
                }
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
            for (int e = 0; e < 2; ++e)
                best.eye[e] = eyeJ[e] ? static_cast<double>(eyeF[e]) / static_cast<double>(eyeJ[e]) : 0;
            for (int p = 0; p < kJitterPhases; ++p)
                best.byPhase[p] = phaseJ[p] ? static_cast<double>(phaseF[p]) / static_cast<double>(phaseJ[p]) : -1;
            std::memcpy(best.sign, sign, sizeof(sign));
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
    std::string phases;
    for (int p = 0; p < kJitterPhases; ++p)
        phases += (p ? "/" : "") + (r.byPhase[p] < 0 ? std::string("-") : printf_string("%.1f", 100.0 * r.byPhase[p]));
    return printf_string(
        "ac probe: jitter: follow=%.1f lag_frames=%d phases=%d max_err=%.6f judged=%zu frames=%llu by_lag=%.1f/%.1f/%.1f/%.1f "
        "even=%.1f odd=%.1f locates_per_frame=%.2f eye0=%.1f eye1=%.1f by_phase=%s sign_x=%+d/%+d sign_y=%+d/%+d -> %s",
        100.0 * r.follow, r.lag, r.phases, r.maxErr, r.judged, static_cast<unsigned long long>(frames), 100.0 * r.byLag[0],
        100.0 * r.byLag[1], 100.0 * r.byLag[2], 100.0 * r.byLag[3], 100.0 * r.even, 100.0 * r.odd, r.callsPerFrame,
        100.0 * r.eye[0], 100.0 * r.eye[1], phases.c_str(), r.sign[0][0], r.sign[1][0], r.sign[0][1], r.sign[1][1],
        !r.judged         ? "not judged (no frame measured: ac_checks off, or the window not reached)"
        : r.rebuilds      ? "the game rebuilds its projection each frame"
        : r.follow > 0.1  ? "it follows on some frames only (by lag and even/odd frames above): jitter through the located FOV "
                            "would reach only those frames' pictures"
                          : "reads it once (jitter through the located FOV will not reach the picture)");
}

inline constexpr size_t kJitterDumpMax = 400;

// 0.9.9: the window's judged samples at the judge's lag and signs, one compact line each (at most kJitterDumpMax),
// whatever the summary says: frame, eye, phase, the expected and measured shifts in pixels of a `w` x `h` view (x right,
// y down: the clip shift's -dx W / 2, dy H / 2), followed 0/1.
inline std::vector<std::string> jitter_dump(const std::vector<JitterSample>& s, const JitterResult& r, double tol,
                                            uint32_t w, uint32_t h) {
    std::vector<std::string> out;
    if (!r.judged)
        return out;
    for (const JitterPair& p : jitter_pairs(s, r.lag)) {
        if (out.size() >= kJitterDumpMax)
            break;
        double px[2][2];  // [expected, measured][x, y]
        for (int axis = 0; axis < 2; ++axis) {
            double dm, de;
            jitter_shift(p, axis, r.sign[p.m->eye][axis] < 0 ? -1.0 : 1.0, dm, de);
            const double scale = axis ? h / 2.0 : -(w / 2.0);
            px[0][axis] = de * scale;
            px[1][axis] = dm * scale;
        }
        out.push_back(printf_string("ac probe: jitter sample: frame=%llu eye=%d phase=%d expected=%.4f,%.4f "
                                    "measured=%.4f,%.4f followed=%d",
                                    static_cast<unsigned long long>(p.m->frame), p.m->eye, p.e->phase, px[0][0], px[0][1],
                                    px[1][0], px[1][1], jitter_error(p, r.sign) <= tol ? 1 : 0));
    }
    return out;
}

}  // namespace acmod
