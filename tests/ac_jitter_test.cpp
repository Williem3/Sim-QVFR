// Assetto Corsa's mod 0.9.5, the jitter-follow probe's maths (src/games/ac/mod_jitter_logic.h): the eight phases, the
// FOV moved so the picture shifts by a sub-pixel offset (its off-axis terms by minus the clip shift), and the judge: a
// game that rebuilds its projection each frame (followed, with its lag found), one that read it once (not followed), and
// a game that flips the terms' sign (followed all the same).
#include <cmath>
#include <string>
#include <vector>

#include "games/ac/mod_jitter_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

const double kEye[4] = {-1.10, 0.95, 1.05, -1.20};  // left, right, up, down tangents
const uint32_t W = 2000, H = 2100;

void phases_and_shift() {
    bool distinct = true, inside = true;
    double xs[kJitterPhases], ys[kJitterPhases];
    for (int p = 0; p < kJitterPhases; ++p) {
        jitter_phase(p, xs[p], ys[p]);
        inside = inside && std::fabs(xs[p]) <= 0.5 && std::fabs(ys[p]) <= 0.5;
        for (int q = 0; q < p; ++q)
            distinct = distinct && !(xs[q] == xs[p] && ys[q] == ys[p]);
    }
    check(distinct && inside, "jitter: eight distinct phases within half a pixel");
    double t[4], ux, uy, jx, jy;
    jitter_tangents(kEye, 0.25, -0.375, W, H, t);
    jitter_off_axis(kEye, ux, uy);
    jitter_off_axis(t, jx, jy);
    // The picture shifts by (0.25, -0.375) px: the clip shift (2 * 0.25 / W, -2 * -0.375 / H); the off-axis terms move by
    // minus it. And a point at tangent x lands 0.25 px further right through the moved frustum.
    const double cx = 2 * 0.25 / W, cy = -2 * -0.375 / H;
    const double tx = 0.3;
    const double before = (2 * tx - (kEye[1] + kEye[0])) / (kEye[1] - kEye[0]);
    const double after = (2 * tx - (t[1] + t[0])) / (t[1] - t[0]);
    check(close_to(jx - ux, -cx, 1e-9) && close_to(jy - uy, -cy, 1e-9) && close_to((after - before) * W / 2, 0.25, 1e-6),
          "jitter: the FOV moved shifts the picture by the offset; its off-axis terms by minus the clip shift");
}

// A run of frames: the locate's samples (jittered) and the measured terms of a game that follows with `lag` (or reads
// once: the window's first frame's unjittered terms throughout), `sign` the game's terms' sign.
std::vector<JitterSample> run(int lag, bool once, double sign) {
    std::vector<JitterSample> s;
    for (uint64_t f = 100; f < 100 + kJitterFrames; ++f)
        for (int e = 0; e < 2; ++e) {
            JitterSample x;
            x.frame = f;
            x.eye = e;
            x.located = true;
            x.phase = static_cast<int>(f % kJitterPhases);
            double jx, jy, t[4];
            jitter_phase(x.phase, jx, jy);
            jitter_off_axis(kEye, x.unX, x.unY);
            jitter_tangents(kEye, jx, jy, W, H, t);
            jitter_off_axis(t, x.jitX, x.jitY);
            s.push_back(x);
        }
    for (JitterSample& m : s) {
        const JitterSample* src = nullptr;
        for (const JitterSample& x : s)
            if (x.eye == m.eye && x.frame + static_cast<uint64_t>(lag) == m.frame)
                src = &x;
        m.measured = true;
        if (once || !src) {
            m.mX = sign * m.unX;
            m.mY = sign * m.unY;
        } else {
            m.mX = sign * src->jitX;
            m.mY = sign * src->jitY;
        }
    }
    return s;
}

void judge() {
    const double tol = 0.1 / W;
    const JitterResult r0 = jitter_judge(run(0, false, 1.0), tol);
    const JitterResult r2 = jitter_judge(run(2, false, -1.0), tol);
    const JitterResult once = jitter_judge(run(0, true, 1.0), tol);
    const std::string l0 = jitter_text(r0, kJitterFrames), l2 = jitter_text(r2, kJitterFrames),
                      lo = jitter_text(once, kJitterFrames);
    check(r0.rebuilds && r0.lag == 0 && r0.follow > 0.99 && r0.phases == kJitterPhases &&
              l0.find("ac probe: jitter: follow=100.0 lag_frames=0 phases=8") == 0 &&
              l0.find("-> the game rebuilds its projection each frame") != std::string::npos,
          l0.c_str());
    check(r2.rebuilds && r2.lag == 2 && r2.follow > 0.95, ("a lag of 2, the terms' sign flipped: " + l2).c_str());
    // Read once: only the phases whose offset is (near) zero look followed.
    check(!once.rebuilds && once.follow < 0.3 && lo.find("reads it once (jitter through the located FOV will not reach the "
                                                         "picture)") != std::string::npos,
          lo.c_str());
    // A game that follows on even frames only (the run's 50% at lag 0, 4 of 8 phases, no error): not "rebuilds".
    std::vector<JitterSample> half = run(0, false, 1.0);
    for (JitterSample& m : half)
        if (m.frame % 2 == 1) {
            m.mX = m.unX;
            m.mY = m.unY;
        }
    const JitterResult h = jitter_judge(half, tol);
    const std::string lh = jitter_text(h, kJitterFrames);
    check(!h.rebuilds && h.lag == 0 && close_to(h.follow, 0.5, 0.02) && h.phases == 4 && h.even > 0.99 && h.odd < 0.01 &&
              lh.find("it follows on some frames only") != std::string::npos && lh.find("even=100.0 odd=0.0") != std::string::npos,
          lh.c_str());
    check(!jitter_judge({}, tol).rebuilds && jitter_text(jitter_judge({}, tol), 0).find("not judged") != std::string::npos,
          "jitter: nothing measured: not judged");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    phases_and_shift();
    judge();
    return test_result();
}
