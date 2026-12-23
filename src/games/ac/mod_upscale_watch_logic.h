// Assetto Corsa's mod, 0.9.21: the upscaler watch (ac_upscale_watch) and the tone-map trial (ac_upscale_tonemap), the pure
// parts (tests/ac_upscale_watch_test.cpp runs them alone). Built with the SDK alone.
//
// The watch, eye 0 and its focus view, every frame outside the cost window: five fixed road-like points of the focus view
// (its lower middle), each with the helper's vector of the focus view and of the eye at the same place, the depth there
// (the mod's copy, as the service reads it), the focus colour handed; eye 0's cbCamera copy. Read back frames later
// (never waited for), then judged here against the vector a static point at that depth has between this frame's camera
// and the frame before's (the same matrices, the jitter taken out as the helper does). What it tells:
//  - at speed: whether the world's vectors (the road) are right, frame by frame (the residual), and the frames whose
//    camera jumped, whose helper call didn't follow the frame before, whose vectors weren't made, or whose history went;
//  - at a standstill (the camera stepped under 1 mm): what of the inputs still changes from frame to frame.
//
// The tone-map trial: every view's colour handed through y = x / (x + L) per channel (x clamped at 0, y at kUtCeiling),
// the service started for colour in 0..1 (SQVFR_UPSCALE_COLOUR_LDR: no auto exposure), and the output taken back
// through x = L y / (1 - y). L is the scene's slow log-average luminance (the clamp's measure: a 64 x 36 grid's
// log-average, kept 5% a frame) times kUtScale, computed once a frame at its first view and read on the GPU by every
// view of that frame, its forward map and its inverse alike.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "mod_upscale_logic.h"

namespace acmod {

// ---- The watch ----
inline constexpr int kUwPoints = 5;
// The points in the focus view (its render size, 0..1): its lower middle, where the road ahead usually is.
inline constexpr float kUwAt[kUwPoints][2] = {{0.5f, 0.75f}, {0.3f, 0.8f}, {0.7f, 0.8f}, {0.5f, 0.9f}, {0.5f, 0.62f}};
inline constexpr int kUwGrid = 8;                     // the focus colour's mean: an 8 x 8 grid of texels
inline constexpr double kUwNearM = 5, kUwFarM = 150;  // a point is road-like at these distances (metres)
inline constexpr double kUwStillM = 0.001;            // a standstill frame: the camera stepped under 1 mm
inline constexpr double kUwJumpM = 3.0;               // a camera step over this is a jump (a teleport, an origin shift)
inline constexpr double kUwJumpTimes = 3.0;           // ... or over this times the last ten frames' median step
inline constexpr double kUwJumpFloorM = 0.05;         // ... when it is over this (a standstill's median is about 0)
inline constexpr double kUwResidualEvent = 1.0;       // focus pixels: a frame's residual over this is an event
inline constexpr double kUwResidualPass = 0.5;        // the gate: the residual's p99 outside event frames (a guess)
inline constexpr double kUwEventsPerMinute = 1.0;     // the gate: no event kind above this (a guess)
inline constexpr uint64_t kUwJudgedMin = 100;         // the gate needs this many judged frames
inline constexpr uint64_t kUwLineEvery = 600;         // frames a summary line
inline constexpr uint64_t kUwEventLines = 100;        // event lines a session at most (then counted)
inline constexpr double kUwStillVector = 0.25;  // focus pixels: a road point's vector at a standstill over this "moves"
inline constexpr double kUwColourChange = 0.01;  // a colour's (luminance) change over 1% between frames
inline constexpr double kUwDepthChange = 0.10;   // a road point's distance changing by over 10% (a jitter step moves a
                                                 // grazing road point's distance a few %)
inline constexpr double kUwJitterOff = 0.01;     // render pixels: the jitter handed against the drawn offset

// The two matrices of a cbCamera copy (80 floats: view at +0, projection at +64) as the helper reads them: row vectors,
// row-major (stored transposed when `columnMajor`).
struct UwCamera {
    bool ok = false;
    double v[16] = {}, p[16] = {};
};
inline UwCamera uw_camera(const float* cam, bool columnMajor) {
    UwCamera c;
    if (!cam) return c;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            c.v[i * 4 + j] = columnMajor ? cam[j * 4 + i] : cam[i * 4 + j];
            c.p[i * 4 + j] = columnMajor ? cam[16 + j * 4 + i] : cam[16 + i * 4 + j];
        }
    c.ok = true;
    for (int i = 0; i < 16; ++i) c.ok = c.ok && std::isfinite(c.v[i]) && std::isfinite(c.p[i]);
    return c;
}
// A 4x4 inverse (Gauss-Jordan with pivoting); false: none.
inline bool uw_invert(const double (&m)[16], double (&out)[16]) {
    double a[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int piv = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[piv][c])) piv = r;
        if (!(std::fabs(a[piv][c]) > 1e-300)) return false;
        if (piv != c)
            for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[piv][j]);
        const double k = 1.0 / a[c][c];
        for (int j = 0; j < 8; ++j) a[c][j] *= k;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = a[r][c];
            for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
        }
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) out[i * 4 + j] = a[i][j + 4];
    return true;
}
// The camera's place in the world: p_view = p A + t, so C = -t inverse(A).
inline bool uw_position(const UwCamera& c, double (&pos)[3]) {
    if (!c.ok) return false;
    double m[16], inv[16];
    std::memcpy(m, c.v, sizeof(m));
    if (!uw_invert(m, inv)) return false;
    for (int j = 0; j < 3; ++j) pos[j] = inv[12 + j];  // (row 4 of the inverse: the origin of view space in the world)
    return std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]);
}
// The turn between two cameras (degrees): the angle of A_before^-1 A_now (their 3x3 parts taken as rotations).
inline double uw_turn_deg(const UwCamera& now, const UwCamera& before) {
    if (!now.ok || !before.ok) return 0;
    double t = 0;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) t += before.v[i * 4 + j] * now.v[i * 4 + j];  // trace(A_b^T A_n)
    const double c = std::clamp((t - 1.0) / 2.0, -1.0, 1.0);
    return std::acos(c) * 180.0 / 3.14159265358979323846;
}
// Distance (metres) of a depth value: depth = a + b / distance.
inline double uw_distance(double d, const double (&terms)[2]) {
    const double den = d - terms[0];
    return den != 0 ? terms[1] / den : 0.0;
}
// The vector (render pixels, x right, y down, now to before, without jitter) a static point drawn at pixel place
// (px, py) (a pixel's centre is x + 0.5) with depth d has between camera `now` (drawn with clip shift clipNow) and
// `before` (clip shift clipBefore), in a w x h view: the helper's world path (vectors_service/shaders.h, kShader).
inline bool uw_expected(const UwCamera& now, const UwCamera& before, double px, double py, double d, double w, double h,
                        const double (&clipNow)[2], const double (&clipBefore)[2], double (&v)[2]) {
    if (!now.ok || !before.ok || !(w > 0) || !(h > 0)) return false;
    double vp[16], inv[16], vpb[16];
    up_mul(now.v, now.p, vp);
    if (!uw_invert(vp, inv)) return false;
    up_mul(before.v, before.p, vpb);
    const double nx = px / w * 2 - 1, ny = 1 - py / h * 2;
    const double c[4] = {nx, ny, d, 1};
    double wp[4] = {};
    for (int j = 0; j < 4; ++j)
        for (int k = 0; k < 4; ++k) wp[j] += c[k] * inv[k * 4 + j];
    double cb[4] = {};
    for (int j = 0; j < 4; ++j)
        for (int k = 0; k < 4; ++k) cb[j] += wp[k] * vpb[k * 4 + j];
    if (!(std::fabs(cb[3]) > 1e-12)) return false;
    const double bx = cb[0] / cb[3] - clipBefore[0], by = cb[1] / cb[3] - clipBefore[1];
    v[0] = (bx - (nx - clipNow[0])) * 0.5 * w;
    v[1] = (by - (ny - clipNow[1])) * -0.5 * h;
    return std::isfinite(v[0]) && std::isfinite(v[1]);
}
inline double uw_luma(const float (&c)[3]) {
    return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
}

// One point as read back.
struct UwPoint {
    float vEye[2] = {}, vFocus[2] = {};  // the helper's vectors (eye pixels, focus render pixels)
    float dEye = 0, dFocus = 0;          // depth (the mod's copy) at the eye's texel and the focus view's
    float colour[3] = {};                // the focus colour handed (linear, before any tone map)
    bool colourOk = false;
};
// One frame of eye 0 and its focus view.
struct UwSample {
    uint64_t frame = 0;
    double seconds = 0;  // when its vectors were made (the session's clock)
    float cam[80] = {};
    bool camOk = false, columnMajor = true;
    double terms[2] = {};
    double w = 0, h = 0;               // the eye's size
    float f[4] = {}, fBefore[4] = {};  // the focus box on the eye, now and at the helper's call before
    bool fBeforeOk = false;
    float rw = 0, rh = 0;  // the focus view's render size
    double clip[2] = {};   // the eye's clip shift as drawn (its jitter)
    UwPoint pts[kUwPoints];
    double viewMean = 0;  // the focus colour's mean luminance (8 x 8 texels)
    bool viewMeanOk = false;
    bool vectorsEye = false, vectorsFocus = false;  // the helper's vectors made this frame
    int volumesFocus = -1;                          // volumes the helper took for the focus view (-1: none handed)
    uint64_t prevCall = UINT64_MAX;                 // the focus view's UPSCALER call before this frame's
    bool evalEye = false, evalFocus = false;        // evaluated (the service answered 1)
    bool resetEye = false, resetFocus = false;      // reset handed by the mod
    bool coreHistory = true;              // the focus view's jitter answer: 0 = the core resets its history too
    float handed[2] = {}, drawn[2] = {};  // the focus view's jitter handed and its drawn offset (render pixels)
    bool hwResolve = false;               // eye 0 resolved by ResolveSubresource (0.9.19's path)
    std::string order;                    // the frame's order of the mod's work
};

struct UwFrameResult {
    bool judged = false;  // a road residual was made (the camera before known, road points found)
    double residual = 0;  // focus pixels: the median over the road points
    double residualMax = 0;
    double residualEye = 0;                  // eye pixels, same points
    double control = -1;                     // against the camera two frames old (-1: none)
    double step = -1, turn = 0, speed = -1;  // metres, degrees, km/h (-1: not known)
    double vMedian = 0, vMax = 0;            // the focus view's vectors at the road points (focus pixels)
    int roadPoints = 0;
    bool still = false;
    std::vector<std::string> events;
};

// The session's tally and the frame before's state.
struct UwWatch {
    // the frames before
    bool havePrev = false, havePrev2 = false;
    uint64_t prevFrame = 0, prev2Frame = 0;
    UwCamera prevCam, prev2Cam;
    double prevClip[2] = {}, prev2Clip[2] = {};
    double prevSeconds = 0;
    double prevPos[3] = {};
    bool prevPosOk = false;
    UwSample last;  // the frame before as read (the standstill's changes)
    bool haveLast = false;
    std::deque<double> steps;  // the last ten steps
    // the session
    uint64_t frames = 0, judged = 0, eventLines = 0, eventFrames = 0;
    double firstSeconds = -1, lastSeconds = 0;
    std::vector<double> stepAll, speedAll, residualQuiet, residualAll, controlAll;
    uint64_t jumps = 0, notBefore = 0, skipped = 0, residualOver = 0, resets = 0, coreResets = 0, hw = 0,
             notEvaluated = 0;
    struct Band {
        uint64_t frames = 0;
        std::vector<double> res;
    } bands[4];
    // the standstill (the camera stepped under 1 mm): how often each input changed from the frame before
    struct Still {
        uint64_t frames = 0, vectorsMove = 0, residualOver = 0, volumes = 0, resets = 0, coreResets = 0, jitterOff = 0,
                 depth = 0, colourPoint = 0, colourView = 0, notEvaluated = 0, order = 0, noVectors = 0, hw = 0;
        std::vector<double> vMax;
    } still;
    std::map<std::string, uint64_t> orders;
    // the window (kUwLineEvery frames)
    uint64_t winFrames = 0;
    std::vector<double> winResidual, winStep, winSpeed;
    uint64_t winEvents = 0, winStill = 0;
};

inline double uw_pct(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size() - 1) + 0.5));
    return v[i];
}

// The road points' residual of `s` against cameras `now` and `before` (clip shifts), the box's move taken in as the
// helper's postProjectionBefore does (up_motion_sample's convention).
inline bool uw_residual(const UwSample& s, const UwCamera& now, const UwCamera& before, const double (&clipNow)[2],
                        const double (&clipBefore)[2], std::vector<double>& focusRes, std::vector<double>& eyeRes,
                        std::vector<double>& vmag) {
    focusRes.clear();
    eyeRes.clear();
    vmag.clear();
    if (!(s.rw > 0) || !(s.rh > 0) || !(s.f[2] > 0) || !(s.f[3] > 0)) return false;
    const double sx = s.rw / s.f[2], sy = s.rh / s.f[3];
    const float* fb = s.fBeforeOk ? s.fBefore : s.f;
    const double dx = (static_cast<double>(s.f[0]) - fb[0]) * sx, dy = (static_cast<double>(s.f[1]) - fb[1]) * sy;
    for (int k = 0; k < kUwPoints; ++k) {
        const UwPoint& p = s.pts[k];
        const double dist = uw_distance(p.dFocus, s.terms);
        if (!(dist >= kUwNearM && dist <= kUwFarM)) continue;
        const uint32_t qx = std::min(static_cast<uint32_t>(s.rw) - 1, static_cast<uint32_t>(kUwAt[k][0] * s.rw)),
                       qy = std::min(static_cast<uint32_t>(s.rh) - 1, static_cast<uint32_t>(kUwAt[k][1] * s.rh));
        const double px = s.f[0] + (qx + 0.5) * s.f[2] / s.rw, py = s.f[1] + (qy + 0.5) * s.f[3] / s.rh;
        double v[2];
        if (!uw_expected(now, before, px, py, p.dFocus, s.w, s.h, clipNow, clipBefore, v)) continue;
        focusRes.push_back(std::hypot(p.vFocus[0] - (v[0] * sx + dx), p.vFocus[1] - (v[1] * sy + dy)));
        vmag.push_back(std::hypot(p.vFocus[0], p.vFocus[1]));
        double ve[2];
        const double ex = std::floor(px) + 0.5, ey = std::floor(py) + 0.5;
        if (uw_expected(now, before, ex, ey, p.dEye, s.w, s.h, clipNow, clipBefore, ve))
            eyeRes.push_back(std::hypot(p.vEye[0] - ve[0], p.vEye[1] - ve[1]));
    }
    return !focusRes.empty();
}

// One frame in (frames in order). Its events are named in the result; the tallies kept.
inline UwFrameResult uw_add(UwWatch& w, const UwSample& s) {
    UwFrameResult r;
    ++w.frames;
    ++w.winFrames;
    if (w.firstSeconds < 0) w.firstSeconds = s.seconds;
    w.lastSeconds = s.seconds;
    const UwCamera cam = s.camOk ? uw_camera(s.cam, s.columnMajor) : UwCamera();
    double pos[3] = {};
    const bool posOk = uw_position(cam, pos);
    const bool prevIsBefore = w.havePrev && w.prevFrame + 1 == s.frame;
    if (posOk && w.prevPosOk && prevIsBefore) {
        r.step = std::sqrt((pos[0] - w.prevPos[0]) * (pos[0] - w.prevPos[0]) +
                           (pos[1] - w.prevPos[1]) * (pos[1] - w.prevPos[1]) +
                           (pos[2] - w.prevPos[2]) * (pos[2] - w.prevPos[2]));
        r.turn = uw_turn_deg(cam, w.prevCam);
        const double dt = s.seconds - w.prevSeconds;
        if (dt > 1e-4) r.speed = r.step / dt * 3.6;
    }
    // Events
    if (r.step >= 0) {
        double median = 0;
        if (!w.steps.empty()) median = uw_pct(std::vector<double>(w.steps.begin(), w.steps.end()), 0.5);
        if (r.step > kUwJumpM || (w.steps.size() >= 5 && r.step > kUwJumpFloorM && r.step > kUwJumpTimes * median)) {
            ++w.jumps;
            r.events.push_back(
                printf_string("camera jump (%.3f m, the last ten frames' median %.3f m)", r.step, median));
        }
        w.steps.push_back(r.step);
        if (w.steps.size() > 10) w.steps.pop_front();
        w.stepAll.push_back(r.step);
        w.winStep.push_back(r.step);
        r.still = r.step < kUwStillM;
    }
    if (r.speed >= 0) {
        w.speedAll.push_back(r.speed);
        w.winSpeed.push_back(r.speed);
    }
    if (s.prevCall != UINT64_MAX && s.prevCall + 1 != s.frame) {
        ++w.notBefore;
        r.events.push_back(printf_string("the helper's call before was frame %llu, not the frame before",
                                         static_cast<unsigned long long>(s.prevCall)));
    }
    if (!s.vectorsEye || !s.vectorsFocus) {
        ++w.skipped;
        r.events.push_back(printf_string("the helper's vectors not made this frame (eye %d, focus view %d)",
                                         s.vectorsEye ? 1 : 0, s.vectorsFocus ? 1 : 0));
    }
    if (s.resetEye || s.resetFocus) {
        ++w.resets;
        r.events.push_back(
            printf_string("reset handed (eye %d, focus view %d)", s.resetEye ? 1 : 0, s.resetFocus ? 1 : 0));
    }
    if (!s.coreHistory && s.evalFocus) {
        ++w.coreResets;
        r.events.push_back("the core's jitter answer 0 for the focus view: its history goes there");
    }
    if (!s.evalEye || !s.evalFocus) {
        ++w.notEvaluated;
        r.events.push_back(
            printf_string("not evaluated (eye %d, focus view %d)", s.evalEye ? 1 : 0, s.evalFocus ? 1 : 0));
    }
    if (s.hwResolve) {
        ++w.hw;
        r.events.push_back("eye 0 resolved by ResolveSubresource");
    }
    // The road's residual
    std::vector<double> fr, er, vm;
    if (prevIsBefore && cam.ok && w.prevCam.ok && uw_residual(s, cam, w.prevCam, s.clip, w.prevClip, fr, er, vm)) {
        r.judged = true;
        r.residual = uw_pct(fr, 0.5);
        r.residualMax = uw_pct(fr, 1.0);
        r.residualEye = er.empty() ? 0 : uw_pct(er, 0.5);
        r.vMedian = uw_pct(vm, 0.5);
        r.vMax = uw_pct(vm, 1.0);
        r.roadPoints = static_cast<int>(fr.size());
        ++w.judged;
        w.residualAll.push_back(r.residual);
        w.winResidual.push_back(r.residual);
        if (r.residual > kUwResidualEvent) {
            ++w.residualOver;
            r.events.push_back(printf_string("road residual %.3f px", r.residual));
        }
        std::vector<double> cr, ce, cv;
        if (w.havePrev2 && w.prev2Frame + 2 == s.frame && w.prev2Cam.ok &&
            uw_residual(s, cam, w.prev2Cam, s.clip, w.prev2Clip, cr, ce, cv)) {
            r.control = uw_pct(cr, 0.5);
            w.controlAll.push_back(r.control);
        }
        const int band = r.speed < 0 ? -1 : r.still ? 0 : r.speed < 50 ? 1 : r.speed < 150 ? 2 : 3;
        if (band >= 0) {
            ++w.bands[band].frames;
            w.bands[band].res.push_back(r.residual);
        }
    }
    if (!r.events.empty()) {
        ++w.eventFrames;
        ++w.winEvents;
    } else if (r.judged) {
        w.residualQuiet.push_back(r.residual);
    }
    // The standstill: what changed from the frame before
    if (r.still) {
        UwWatch::Still& t = w.still;
        ++t.frames;
        ++w.winStill;
        if (r.judged) {
            t.vMax.push_back(r.vMax);
            t.vectorsMove += r.vMax > kUwStillVector;
            t.residualOver += r.residual > kUwStillVector;
        }
        t.resets += s.resetEye || s.resetFocus;
        t.coreResets += !s.coreHistory && s.evalFocus;
        t.jitterOff += std::hypot(s.handed[0] - s.drawn[0], s.handed[1] - s.drawn[1]) > kUwJitterOff;
        t.notEvaluated += !s.evalEye || !s.evalFocus;
        t.noVectors += !s.vectorsEye || !s.vectorsFocus;
        t.hw += s.hwResolve;
        if (w.haveLast && w.last.frame + 1 == s.frame) {
            const UwSample& b = w.last;
            t.volumes += s.volumesFocus != b.volumesFocus;
            bool depth = false, colour = false;
            for (int k = 0; k < kUwPoints; ++k) {
                const double d0 = uw_distance(b.pts[k].dFocus, b.terms), d1 = uw_distance(s.pts[k].dFocus, s.terms);
                if (d0 > 0 && std::fabs(d1 - d0) > kUwDepthChange * d0) depth = true;
                if (s.pts[k].colourOk && b.pts[k].colourOk) {
                    const double l0 = uw_luma(b.pts[k].colour), l1 = uw_luma(s.pts[k].colour);
                    if (std::fabs(l1 - l0) > kUwColourChange * std::max(l0, 1e-6)) colour = true;
                }
            }
            t.depth += depth;
            t.colourPoint += colour;
            t.colourView += s.viewMeanOk && b.viewMeanOk &&
                            std::fabs(s.viewMean - b.viewMean) > kUwColourChange * std::max(b.viewMean, 1e-6);
            t.order += s.order != b.order;
        }
    }
    ++w.orders[s.order];
    // The frame before for the next
    w.havePrev2 = w.havePrev;
    w.prev2Frame = w.prevFrame;
    w.prev2Cam = w.prevCam;
    std::memcpy(w.prev2Clip, w.prevClip, sizeof(w.prevClip));
    w.havePrev = cam.ok;
    w.prevFrame = s.frame;
    w.prevCam = cam;
    std::memcpy(w.prevClip, s.clip, sizeof(s.clip));
    w.prevSeconds = s.seconds;
    w.prevPosOk = posOk;
    std::memcpy(w.prevPos, pos, sizeof(pos));
    w.last = s;
    w.haveLast = true;
    return r;
}

// An event frame's line.
inline std::string uw_event_line(unsigned session, const UwSample& s, const UwFrameResult& r, int view) {
    std::string what;
    for (const std::string& e : r.events) what += (what.empty() ? "" : "; ") + e;
    return printf_string(
        "ac upscale watch: scene frame %llu view %d: %s: camera step %.4f m (turn %.3f deg), speed %.1f km/h, road "
        "residual %.3f px (largest %.3f, eye %.3f; %d road points; vectors median %.3f largest %.3f px), previous = "
        "%s, reset %d|%d, core history %d, evaluated %d|%d, jitter handed %.4f,%.4f drawn %.4f,%.4f, volumes "
        "%d, order %s [session %u]",
        static_cast<unsigned long long>(s.frame), view, what.c_str(), r.step, r.turn, r.speed, r.residual,
        r.residualMax, r.residualEye, r.roadPoints, r.vMedian, r.vMax,
        s.prevCall == UINT64_MAX ? "none (the first call)"
                                 : printf_string("frame %llu", static_cast<unsigned long long>(s.prevCall)).c_str(),
        s.resetEye ? 1 : 0, s.resetFocus ? 1 : 0, s.coreHistory ? 1 : 0, s.evalEye ? 1 : 0, s.evalFocus ? 1 : 0,
        s.handed[0], s.handed[1], s.drawn[0], s.drawn[1], s.volumesFocus, s.order.c_str(), session);
}

inline double uw_minutes(const UwWatch& w) {
    return w.firstSeconds >= 0 && w.lastSeconds > w.firstSeconds ? (w.lastSeconds - w.firstSeconds) / 60.0 : 0.0;
}

// The summary line (a window's, or the session's).
inline std::string uw_summary_line(unsigned session, const UwWatch& w, bool window) {
    const char* bandName[4] = {"0", "0-50", "50-150", "over 150"};
    std::string bands;
    for (int b = 0; b < 4; ++b)
        bands += printf_string("%s%s km/h %llu frames residual median %.3f", b ? ", " : "", bandName[b],
                               static_cast<unsigned long long>(w.bands[b].frames), uw_pct(w.bands[b].res, 0.5));
    std::string usual;
    uint64_t usualN = 0;
    for (const auto& o : w.orders)
        if (o.second > usualN) usual = o.first, usualN = o.second;
    if (window)
        return printf_string(
            "ac upscale watch: session %u, %llu frames: camera step median %.4f m max %.4f; speed median %.1f km/h max "
            "%.1f; road residual median %.3f p99 %.3f max %.3f px; event frames %llu; standstill frames %llu",
            session, static_cast<unsigned long long>(w.winFrames), uw_pct(w.winStep, 0.5), uw_pct(w.winStep, 1.0),
            uw_pct(w.winSpeed, 0.5), uw_pct(w.winSpeed, 1.0), uw_pct(w.winResidual, 0.5), uw_pct(w.winResidual, 0.99),
            uw_pct(w.winResidual, 1.0), static_cast<unsigned long long>(w.winEvents),
            static_cast<unsigned long long>(w.winStill));
    return printf_string(
        "ac upscale watch: session %u: frames %llu (%.1f min, judged %llu); camera step median %.4f p99 %.4f max %.4f "
        "m; speed median %.1f max %.1f km/h; road residual median %.3f p99 %.3f max %.3f px; events: teleports %llu, "
        "previous not the frame before %llu, helper skipped %llu, residual over 1 px %llu, resets %llu, the core's "
        "history gone %llu, not evaluated %llu, ResolveSubresource %llu; by speed band: %s; the usual order %s (%llu "
        "frames, %llu other)",
        session, static_cast<unsigned long long>(w.frames), uw_minutes(w), static_cast<unsigned long long>(w.judged),
        uw_pct(w.stepAll, 0.5), uw_pct(w.stepAll, 0.99), uw_pct(w.stepAll, 1.0), uw_pct(w.speedAll, 0.5),
        uw_pct(w.speedAll, 1.0), uw_pct(w.residualAll, 0.5), uw_pct(w.residualAll, 0.99), uw_pct(w.residualAll, 1.0),
        static_cast<unsigned long long>(w.jumps), static_cast<unsigned long long>(w.notBefore),
        static_cast<unsigned long long>(w.skipped), static_cast<unsigned long long>(w.residualOver),
        static_cast<unsigned long long>(w.resets), static_cast<unsigned long long>(w.coreResets),
        static_cast<unsigned long long>(w.notEvaluated), static_cast<unsigned long long>(w.hw), bands.c_str(),
        usual.c_str(), static_cast<unsigned long long>(usualN), static_cast<unsigned long long>(w.frames - usualN));
}
inline void uw_window_clear(UwWatch& w) {
    w.winFrames = w.winEvents = w.winStill = 0;
    w.winResidual.clear();
    w.winStep.clear();
    w.winSpeed.clear();
}

// The standstill line: what still changed from frame to frame while the camera stepped under 1 mm.
inline std::string uw_still_line(unsigned session, const UwWatch& w) {
    const UwWatch::Still& t = w.still;
    return printf_string(
        "ac upscale watch: standstill (session %u, the camera under 1 mm a frame): frames %llu; changed from the frame "
        "before (or off) in: road vectors over %.2f px %llu (their largest median %.3f, max %.3f px), residual over "
        "%.2f px %llu, the focus view's volumes taken %llu, reset handed %llu, the core's history gone %llu, jitter "
        "handed against drawn over %.2f px %llu, road depth over %.1f%% %llu, colour at the road points over %.0f%% "
        "%llu, the focus colour's mean over %.0f%% %llu, not evaluated %llu, vectors not made %llu, the order of the "
        "mod's work %llu, ResolveSubresource %llu",
        session, static_cast<unsigned long long>(t.frames), kUwStillVector,
        static_cast<unsigned long long>(t.vectorsMove), uw_pct(t.vMax, 0.5), uw_pct(t.vMax, 1.0), kUwStillVector,
        static_cast<unsigned long long>(t.residualOver), static_cast<unsigned long long>(t.volumes),
        static_cast<unsigned long long>(t.resets), static_cast<unsigned long long>(t.coreResets), kUwJitterOff,
        static_cast<unsigned long long>(t.jitterOff), 100 * kUwDepthChange, static_cast<unsigned long long>(t.depth),
        100 * kUwColourChange, static_cast<unsigned long long>(t.colourPoint), 100 * kUwColourChange,
        static_cast<unsigned long long>(t.colourView), static_cast<unsigned long long>(t.notEvaluated),
        static_cast<unsigned long long>(t.noVectors), static_cast<unsigned long long>(t.order),
        static_cast<unsigned long long>(t.hw));
}

// The verdict: the road's residual p99 outside event frames at or under kUwResidualPass, and no event kind more often
// than kUwEventsPerMinute.
inline std::string uw_gate_line(const UwWatch& w, bool& pass) {
    const double minutes = uw_minutes(w);
    const double p99 = uw_pct(w.residualQuiet, 0.99);
    std::string why;
    const auto rate = [&](uint64_t n) { return minutes > 0 ? static_cast<double>(n) / minutes : 0.0; };
    const struct {
        const char* name;
        uint64_t n;
    } kinds[] = {{"teleports", w.jumps},
                 {"previous not the frame before", w.notBefore},
                 {"helper skipped", w.skipped},
                 {"residual over 1 px", w.residualOver},
                 {"resets", w.resets},
                 {"the core's history gone", w.coreResets},
                 {"not evaluated", w.notEvaluated}};
    if (w.judged < kUwJudgedMin)
        why = printf_string("%llu judged frames, %llu needed", static_cast<unsigned long long>(w.judged),
                            static_cast<unsigned long long>(kUwJudgedMin));
    else if (!(p99 <= kUwResidualPass))
        why = printf_string("road residual p99 %.3f px over %.2f outside event frames", p99, kUwResidualPass);
    else
        for (const auto& k : kinds)
            if (rate(k.n) > kUwEventsPerMinute) {
                why += printf_string("%s%s %.1f a minute", why.empty() ? "" : ", ", k.name, rate(k.n));
            }
    pass = why.empty();
    std::string rates;
    for (const auto& k : kinds) rates += printf_string("%s%s=%.2f", rates.empty() ? "" : " ", k.name, rate(k.n));
    return printf_string(
        "ac gate dlss-road-motion: judged=%llu residual_p99_quiet=%.3f (pass at or under %.2f px, a guess) "
        "minutes=%.2f "
        "per minute: %s (pass at or under %.1f each, a guess) -> %s",
        static_cast<unsigned long long>(w.judged), p99, kUwResidualPass, minutes, rates.c_str(), kUwEventsPerMinute,
        pass ? "PASS" : ("CHECK (" + why + ")").c_str());
}
// Its control: the same frames judged against the camera two frames old must miss, when the car moved enough to tell.
inline std::string uw_gate_control_line(const UwWatch& w, bool& failedAsItMust) {
    const double c = uw_pct(w.controlAll, 0.5), speed = uw_pct(w.speedAll, 0.5);
    failedAsItMust = w.controlAll.size() >= kUwJudgedMin && c > kUwResidualPass;
    return printf_string(
        "ac gate dlss-road-motion control: road residual against the camera two frames old median %.3f px (%zu "
        "frames, speed median %.1f km/h) -> %s",
        c, w.controlAll.size(), speed,
        failedAsItMust                       ? "FAIL as it must"
        : w.controlAll.size() < kUwJudgedMin ? "CHECK (too few frames)"
                                             : "CHECK (the camera two frames old fits too: the car too still to tell)");
}

// ---- The tone-map trial (ac_upscale_tonemap) ----
inline constexpr double kUtScale = 4.0;  // L = the scene's level x this: the level maps to 0.2 (mid grey)
inline constexpr double kUtCeiling = 1.0 - 1.0 / 2048.0;  // y's ceiling: FP16's largest value under 1
inline constexpr double kUtFallback = 1.0;                // L before the level was ever measured
inline double ut_forward(double x, double L) {
    const double c = std::max(x, 0.0);
    return std::min(c / (c + L), kUtCeiling);
}
inline double ut_inverse(double y, double L) {
    const double t = std::clamp(y, 0.0, kUtCeiling);
    return L * t / (1.0 - t);
}
// The round trip's bound (absolute) in FP16: each rounding within one step (2^-10 relative at most; half that where the
// GPU rounds to nearest); y's error grows by 1 / (1 - y) = 1 + x / L through the inverse, the result's own rounding adds
// one; under FP16's normal range (y < 2^-14) y's step is 2^-24.
inline double ut_bound(double x, double L) {
    return std::ldexp(1.0, -10) * (2 + x / L) * x + L * std::ldexp(1.0, -23);
}
// A float rounded to FP16 (round to nearest even; subnormals kept), for the precision's tests.
inline float ut_half_round(float f) {
    if (!std::isfinite(f) || f == 0) return f;
    const float a = std::fabs(f);
    int e = 0;
    (void)std::frexp(a, &e);               // a = m 2^e, m in [0.5, 1) (only e is wanted)
    const int ex = std::max(e - 11, -24);  // 11 significant bits; subnormals step 2^-24
    const float step = std::ldexp(1.0f, ex);
    const float r = std::nearbyint(a / step) * step;
    return f < 0 ? -r : r;
}

}  // namespace acmod
