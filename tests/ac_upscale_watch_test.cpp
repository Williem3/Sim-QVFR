// Assetto Corsa's mod 0.9.21, the upscaler watch and the tone-map trial's numbers (src/games/ac/mod_upscale_watch_logic.h),
// with their controls: a synthetic drive at 200 km/h over a flat road, its cameras stored as the game stores cbCamera
// (column-major, forward -1, the jitter in the projection), the helper's vectors made independently (each road point
// projected through the camera before), judged by the watch: the residual about 0 and the gate PASS; the same vectors
// made against the camera two frames old: the gate CHECKs; a 500 m jump in one frame named; a standstill's changes
// counted; the tone map's round trip in FP16 within its stated bound from 0.001 to 60.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "games/ac/mod_upscale_watch_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

constexpr double kW = 1000, kH = 800, kDt = 1.0 / 72.0;
constexpr float kBox[4] = {300, 200, 400, 320};
constexpr float kRw = 800, kRh = 640;
constexpr double kNear = 0.05, kFar = 15000, kHeight = 1.2, kPitchDeg = 2.0;

struct Cam {
    float mem[80] = {};  // as cbCamera: column-vector matrices stored row by row (the helper's column-major)
    double clip[2] = {};
};

// The camera at (x, kHeight, z) pitched down, its projection drawn with clip shift (cx, cy).
Cam make_cam(double x, double z, double cx, double cy) {
    Cam c;
    const double p = -kPitchDeg * 3.14159265358979323846 / 180.0;  // (rotating the world up: the camera looks down)
    const double cp = std::cos(p), sp = std::sin(p);
    // view = Rx(-pitch) T(-C), column vectors
    double v[16] = {1, 0, 0, -x, 0, cp, -sp, 0, 0, sp, cp, 0, 0, 0, 0, 1};
    const double ty = -kHeight, tz = -z;
    v[7] = cp * ty - sp * tz;
    v[11] = sp * ty + cp * tz;
    const double A = kFar / (kFar - kNear), B = -kNear * kFar / (kFar - kNear);
    const double pr[16] = {1, 0, -cx, 0, 0, 1, -cy, 0, 0, 0, -A, B, 0, 0, -1, 0};
    for (int i = 0; i < 16; ++i) {
        c.mem[i] = static_cast<float>(v[i]);
        c.mem[16 + i] = static_cast<float>(pr[i]);
    }
    c.clip[0] = cx;
    c.clip[1] = cy;
    return c;
}

// A world point's clip (x, y, z, w) through a camera (the helper's row-vector form).
void project(const UwCamera& c, const double (&p)[3], double (&out)[4]) {
    double vp[16];
    up_mul(c.v, c.p, vp);
    const double h[4] = {p[0], p[1], p[2], 1};
    for (int j = 0; j < 4; ++j) {
        out[j] = 0;
        for (int k = 0; k < 4; ++k) out[j] += h[k] * vp[k * 4 + j];
    }
}

// The road (y = 0) under pixel place (px, py) of camera c: false above the horizon.
bool road_point(const UwCamera& c, double px, double py, double (&p)[3]) {
    double vp[16], inv[16];
    up_mul(c.v, c.p, vp);
    if (!uw_invert(vp, inv)) return false;
    const double nx = px / kW * 2 - 1, ny = 1 - py / kH * 2;
    double a[3], b[3];
    for (int t = 0; t < 2; ++t) {
        const double d = t ? 0.9999 : 0.5;
        const double cl[4] = {nx, ny, d, 1};
        double w[4] = {};
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) w[j] += cl[k] * inv[k * 4 + j];
        for (int j = 0; j < 3; ++j) (t ? b : a)[j] = w[j] / w[3];
    }
    if (!(a[1] > b[1])) return false;  // (the ray rises)
    const double s = a[1] / (a[1] - b[1]);
    for (int j = 0; j < 3; ++j) p[j] = a[j] + s * (b[j] - a[j]);
    return s > 0;
}

// The helper's vector (render pixels, without jitter) of the road point at pixel place (px, py) of `now`, against
// `before`, and its depth; false: no road there.
bool helper_vector(const Cam& now, const Cam& before, double px, double py, double (&v)[2], double& depth) {
    const UwCamera n = uw_camera(now.mem, true), b = uw_camera(before.mem, true);
    double p[3], cn[4], cb[4];
    if (!road_point(n, px, py, p)) return false;
    project(n, p, cn);
    project(b, p, cb);
    depth = cn[2] / cn[3];
    const double bx = (cb[0] / cb[3] - before.clip[0] + 1) * 0.5 * kW,
                 by = (1 - (cb[1] / cb[3] - before.clip[1])) * 0.5 * kH;
    const double ux = px - now.clip[0] * 0.5 * kW, uy = py + now.clip[1] * 0.5 * kH;  // (now without its jitter)
    v[0] = bx - ux;
    v[1] = by - uy;
    return true;
}

double terms_a() {
    return kFar / (kFar - kNear);
}
double terms_b() {
    return -kNear * kFar / (kFar - kNear);
}

// A frame's sample: the helper's vectors against `before`.
UwSample sample(uint64_t frame, const Cam& now, const Cam& before) {
    UwSample s;
    s.frame = frame;
    s.seconds = static_cast<double>(frame) * kDt;
    std::memcpy(s.cam, now.mem, sizeof(s.cam));
    s.camOk = true;
    s.columnMajor = true;
    s.terms[0] = terms_a();
    s.terms[1] = terms_b();
    s.w = kW;
    s.h = kH;
    std::memcpy(s.f, kBox, sizeof(s.f));
    std::memcpy(s.fBefore, kBox, sizeof(s.fBefore));
    s.fBeforeOk = true;
    s.rw = kRw;
    s.rh = kRh;
    s.clip[0] = now.clip[0];
    s.clip[1] = now.clip[1];
    const double sx = kRw / kBox[2], sy = kRh / kBox[3];
    for (int k = 0; k < kUwPoints; ++k) {
        const uint32_t qx = static_cast<uint32_t>(kUwAt[k][0] * kRw), qy = static_cast<uint32_t>(kUwAt[k][1] * kRh);
        const double px = kBox[0] + (qx + 0.5) * kBox[2] / kRw, py = kBox[1] + (qy + 0.5) * kBox[3] / kRh;
        double v[2], d;
        if (helper_vector(now, before, px, py, v, d)) {
            s.pts[k].vFocus[0] = static_cast<float>(v[0] * sx);
            s.pts[k].vFocus[1] = static_cast<float>(v[1] * sy);
            s.pts[k].dFocus = static_cast<float>(d);
        } else {
            s.pts[k].dFocus = 1;  // (the sky: no road there)
        }
        const double ex = std::floor(px) + 0.5, ey = std::floor(py) + 0.5;
        if (helper_vector(now, before, ex, ey, v, d)) {
            s.pts[k].vEye[0] = static_cast<float>(v[0]);
            s.pts[k].vEye[1] = static_cast<float>(v[1]);
            s.pts[k].dEye = static_cast<float>(d);
        }
        for (float& c : s.pts[k].colour) c = 20.0f;
        s.pts[k].colourOk = true;
    }
    s.viewMean = 20;
    s.viewMeanOk = true;
    s.vectorsEye = s.vectorsFocus = true;
    s.volumesFocus = 0;
    s.prevCall = frame - 1;
    s.evalEye = s.evalFocus = true;
    s.order = "V0 E0 F0 V1 E1 F1";
    return s;
}

double jitter_x(uint64_t f) {
    return 2.0 * ((static_cast<double>(f % 4) - 1.5) * 0.25) / kW;
}
double jitter_y(uint64_t f) {
    return -2.0 * ((static_cast<double>((f / 2) % 4) - 1.5) * 0.25) / kH;
}

// A drive: `frames` frames at `kmh` along -z; the helper's camera before `lag` frames old; a jump of `jump` metres at
// frame `jumpAt`.
UwWatch drive(double kmh, int frames, int lag, std::vector<UwFrameResult>* results = nullptr, int jumpAt = -1,
              double jump = 0) {
    UwWatch w;
    std::vector<Cam> cams;
    double x = 0;
    for (int f = 0; f < frames; ++f) {
        if (f == jumpAt) x += jump;
        const double z = -static_cast<double>(f) * kmh / 3.6 * kDt;
        cams.push_back(make_cam(x, z, jitter_x(static_cast<uint64_t>(f)), jitter_y(static_cast<uint64_t>(f))));
        if (f < 2) continue;
        const UwFrameResult r = uw_add(w, sample(static_cast<uint64_t>(f) + 100, cams[static_cast<size_t>(f)],
                                                 cams[static_cast<size_t>(f - lag)]));
        if (results) results->push_back(r);
    }
    return w;
}

void road_right() {
    std::vector<UwFrameResult> rs;
    const UwWatch w = drive(200, 300, 1, &rs);
    bool pass = false, ctl = false;
    const std::string gate = uw_gate_line(w, pass), control = uw_gate_control_line(w, ctl);
    std::printf("    %s\n    %s\n    %s\n", uw_summary_line(1, w, false).c_str(), gate.c_str(), control.c_str());
    const double p99 = uw_pct(w.residualAll, 0.99), speed = uw_pct(w.speedAll, 0.5);
    char what[600];
    std::snprintf(
        what, sizeof(what),
        "ac_upscale_watch gate drive: frames=%llu judged=%llu speed_median=%.1f km/h residual_p99=%.4f px "
        "events=%llu gate %s -> %s",
        static_cast<unsigned long long>(w.frames), static_cast<unsigned long long>(w.judged), speed, p99,
        static_cast<unsigned long long>(w.eventFrames), pass ? "PASS" : "CHECK",
        pass && w.judged >= 250 && p99 < 0.01 && std::fabs(speed - 200) < 1 && w.eventFrames == 0 ? "PASS" : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
    std::snprintf(what, sizeof(what), "ac_upscale_watch gate drive control: against the camera two frames old -> %s",
                  ctl ? "FAIL as it must" : "CHECK");
    std::printf("    %s\n", what);
    check(ctl, what);
}

void road_wrong_before() {
    const UwWatch w = drive(200, 300, 2);
    bool pass = true;
    const std::string gate = uw_gate_line(w, pass);
    std::printf("    %s\n", gate.c_str());
    char what[400];
    std::snprintf(what, sizeof(what),
                  "ac_upscale_watch gate wrong-before control: the helper's camera two frames old, residual median "
                  "%.3f px -> %s",
                  uw_pct(w.residualAll, 0.5), !pass && w.residualOver > 100 ? "FAIL as it must" : "CHECK");
    std::printf("    %s\n", what);
    check(!pass && w.residualOver > 100, what);
}

void road_jump() {
    std::vector<UwFrameResult> rs;
    const UwWatch w = drive(100, 120, 1, &rs, 60, 500);
    bool named = false;
    std::string line;
    for (const UwFrameResult& r : rs)
        for (const std::string& e : r.events)
            if (e.find("camera jump") != std::string::npos) {
                named = true;
                line = e;
            }
    char what[400];
    std::snprintf(what, sizeof(what), "ac_upscale_watch gate jump: a 500 m step in one frame: jumps=%llu '%s' -> %s",
                  static_cast<unsigned long long>(w.jumps), line.c_str(), named && w.jumps == 1 ? "PASS" : "CHECK");
    std::printf("    %s\n", what);
    check(named && w.jumps == 1, what);
}

void standstill() {
    UwWatch w;
    for (int f = 0; f < 120; ++f) {  // (the camera still; only its jitter changes)
        const Cam now = make_cam(3, -7, jitter_x(static_cast<uint64_t>(f)), jitter_y(static_cast<uint64_t>(f)));
        const Cam before =
            make_cam(3, -7, jitter_x(static_cast<uint64_t>(f + 3)), jitter_y(static_cast<uint64_t>(f + 3)));
        UwSample s = sample(static_cast<uint64_t>(f) + 10, now, before);
        if (f == 50) s.resetFocus = true;
        if (f == 60)
            for (UwPoint& p : s.pts) p.colour[1] = 21.5f;
        if (f >= 70) s.volumesFocus = 3;
        uw_add(w, s);
    }
    const std::string line = uw_still_line(1, w);
    std::printf("    %s\n", line.c_str());
    const UwWatch::Still& t = w.still;
    char what[500];
    const bool ok = t.frames >= 110 && t.resets == 1 && t.colourPoint == 2 && t.volumes == 1 && t.vectorsMove == 0 &&
                    t.colourView == 0 && t.notEvaluated == 0;
    std::snprintf(what, sizeof(what),
                  "ac_upscale_watch gate standstill: frames=%llu resets=%llu colour_points=%llu volumes=%llu "
                  "vectors_move=%llu -> %s",
                  static_cast<unsigned long long>(t.frames), static_cast<unsigned long long>(t.resets),
                  static_cast<unsigned long long>(t.colourPoint), static_cast<unsigned long long>(t.volumes),
                  static_cast<unsigned long long>(t.vectorsMove), ok ? "PASS" : "CHECK");
    std::printf("    %s\n", what);
    check(ok, what);
}

// The round trip as the GPU makes it: y rounded to FP16 (the mod's input), kept (an upscaler changing nothing), mapped
// back, rounded to FP16 (the view's own target), against ut_bound.
void tonemap_round_trip() {
    double worst[2] = {}, worstRatio = 0;
    const double Ls[2] = {20.0, 1.0};
    for (int li = 0; li < 2; ++li) {
        const double L = Ls[li];
        for (double x = 0.001; x <= 60.0001; x *= 1.01) {
            const float y = ut_half_round(static_cast<float>(ut_forward(x, L)));
            const double back = ut_half_round(static_cast<float>(ut_inverse(y, L)));
            const double err = std::fabs(back - x);
            worst[li] = std::max(worst[li], err / x);
            worstRatio = std::max(worstRatio, err / ut_bound(x, L));
        }
    }
    const double ceilingX = ut_inverse(kUtCeiling, 1.0);
    char what[500];
    // (rounding to nearest here: within half the bound, which allows a step a rounding)
    const bool ok = worstRatio <= 0.5 && worst[0] < 0.003 && worst[1] < 0.02 && std::fabs(ceilingX - 2047) < 1e-6 &&
                    ut_forward(1e9, 1) == kUtCeiling && ut_forward(-3, 1) == 0;
    std::snprintf(what, sizeof(what),
                  "ac_upscale_tonemap gate round-trip: x 0.001..60, L 20: worst %.4f%%, L 1: worst %.4f%%; against the "
                  "stated bound at most %.2f of it; the ceiling's x %.1f L (%.2f stops) -> %s",
                  100 * worst[0], 100 * worst[1], worstRatio, ceilingX, std::log2(ceilingX), ok ? "PASS" : "CHECK");
    std::printf("    %s\n", what);
    check(ok, what);
    // Its control: without the inverse (the map's output taken as the colour), far off.
    const double off = std::fabs(ut_forward(20, 20) - 20) / 20;
    std::snprintf(what, sizeof(what),
                  "ac_upscale_tonemap gate round-trip control: no inverse, x 20 off by %.0f%% -> %s", 100 * off,
                  off > 0.5 ? "FAIL as it must" : "CHECK");
    std::printf("    %s\n", what);
    check(off > 0.5, what);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    road_right();
    road_wrong_before();
    road_jump();
    standstill();
    tonemap_round_trip();
    return test_result();
}
