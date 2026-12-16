// Offline check of the gaze filter (src/quad/gaze_filter.h): a frozen tracker (exact, and with jitter under the
// tolerance) and glitches caught (one sample, a few, held), a live gaze, real saccades and a settled jump let through.
#include <cmath>
#include <cstdio>

#include "quad/gaze_filter.h"
#include "test_util.h"

namespace {

using simqvfr::GazeFilter;
using simqvfr::GazeFilterEvent;
using simqvfr::GazeFilterSettings;
using Verdict = GazeFilter::Verdict;

void dir(float (&d)[3], double yawDeg, double pitchDeg) {
    const double y = yawDeg / 57.29577951308232, p = pitchDeg / 57.29577951308232;
    d[0] = static_cast<float>(std::sin(y) * std::cos(p));
    d[1] = static_cast<float>(std::sin(p));
    d[2] = static_cast<float>(-std::cos(y) * std::cos(p));
}

// A filter that has followed a live gaze (small noise) at (yaw, pitch) up to `t` ms.
void settle(GazeFilter& f, double yaw, double pitch, double& t, const GazeFilterSettings& s) {
    float d[3];
    for (int i = 0; i < 10; ++i, t += 4) {
        dir(d, yaw + 0.06 * (i % 3), pitch + 0.05 * (i % 2));
        f.feed(d, t, s);
    }
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const GazeFilterSettings s;  // freeze 150 ms within 0.03 deg, jump 15 deg, confirm 100 ms / 2 samples / 8 deg
    float d[3];

    {  // A live fixation: noise changes every sample, never frozen.
        GazeFilter f;
        bool allLive = true;
        for (int i = 0; i < 500; ++i) {
            dir(d, 5 + 0.05 * (i % 7), 10 + 0.04 * (i % 5));
            allLive &= f.feed(d, i * 4.0, s) == Verdict::Live;
        }
        check(allLive, "a live fixation (small noise every 4 ms for 2 s): live throughout");
    }
    {  // The same value repeated: live until freezeMs, then frozen, live again on a new value.
        GazeFilter f;
        dir(d, 4, 15);
        bool liveEarly = true;
        for (int i = 0; i <= 37; ++i)  // 0..148 ms
            liveEarly &= f.feed(d, i * 4.0, s) == Verdict::Live;
        check(liveEarly, "the same value for 148 ms: still live (a tracker's repeat, not yet a freeze)");
        check(f.feed(d, 160, s) == Verdict::Frozen, "the same value for 160 ms: frozen");
        check(f.feed(d, 3000, s) == Verdict::Frozen, "still the same value at 3 s: frozen");
        dir(d, 4.5, 15.2);
        check(f.feed(d, 3004, s) == Verdict::Live, "a new value near it: live again");
    }
    {  // A frozen value whose low bits jitter (the VIEW lookup's head pose): under the tolerance, still frozen.
        GazeFilter f;
        Verdict v = Verdict::Live;
        for (int i = 0; i <= 100; ++i) {
            dir(d, -13.6 + 0.008 * ((i * 7) % 3 - 1), 8.9 + 0.006 * ((i * 5) % 3 - 1));
            v = f.feed(d, i * 4.0, s);
        }
        check(v == Verdict::Frozen, "a value jittering 0.01 deg (under gaze_freeze_tol_deg 0.03) for 400 ms: frozen");
        GazeFilter g;
        for (int i = 0; i <= 100; ++i) {  // a slow drift, 0.004 deg a sample: the run's first value is the reference
            dir(d, -13.6 + 0.004 * i, 8.9);
            v = g.feed(d, i * 4.0, s);
        }
        check(v == Verdict::Live, "a slow drift (0.4 deg in 400 ms) is not a freeze: the run restarts past 0.03 deg");
    }
    {  // A 3-frame glitch 45 deg away, then the real gaze again: never followed, the candidate dropped.
        GazeFilter f;
        double t = 0;
        settle(f, -21, 19, t, s);
        bool held = true;
        for (int i = 0; i < 3; ++i, t += 4) {
            dir(d, 5 + 0.1 * i, -32 + 0.1 * i);
            held &= f.feed(d, t, s) == Verdict::Unconfirmed;
        }
        check(held, "a 3-sample glitch 55 deg off: unconfirmed throughout (the last gaze stands)");
        dir(d, -21.1, 19.0);
        check(f.feed(d, t, s) == Verdict::Live && f.event().kind == GazeFilterEvent::Dropped,
              "the next sample back where the eyes were: live, the candidate dropped");
    }
    {  // A far look the tracker then holds (the value repeating, a test run's 31 deg right for 2.6 s): followed after 100 ms.
        GazeFilter f;
        double t = 0;
        settle(f, -21, 11, t, s);
        const double start = t;
        double at = -1;
        for (int i = 0; i < 250 && at < 0; ++i, t += 4) {
            dir(d, 31.1 + 0.005 * (i % 2), 7.6);
            if (f.feed(d, t, s) == Verdict::Live)
                at = t - start;
        }
        std::printf("     a held far look: followed after %.0f ms\n", at);
        check(at >= 100 && at <= 108, "a far look held (repeating) for 100 ms: followed then");
    }
    {  // A still fixation with the head still: held for as long as it lasts (the Pimax repeats its value).
        GazeFilter f;
        double t = 0;
        settle(f, 18.2, 19.2, t, s);
        float world[3];
        dir(world, 40, 10);
        dir(d, 18.2, 19.2);
        bool held = true;
        for (int i = 0; i < 2500; ++i, t += 4) {  // 10 s
            const Verdict v = f.feed(d, t, s, &world);
            held &= v == Verdict::Live || v == Verdict::Frozen;
        }
        check(held && f.feed(d, t, s, &world) == Verdict::Frozen,
              "a fixation held 10 s with the head still: frozen (held), never stuck");
    }
    {  // A frozen reading through a head turn under 10 deg: held (the cockpit spot); past 10 deg: followed with the head.
        GazeFilter f;
        double t = 0;
        settle(f, -23.6, 16.9, t, s);
        float world[3];
        dir(d, -23.6, 16.9);
        bool heldUnder = true, followedEarly = false;
        Verdict v = Verdict::Live;
        for (int i = 0; i <= 150; ++i, t += 4) {  // the head turns 15 deg over 600 ms
            dir(world, -31.7 + 0.1 * i, 18.2);
            v = f.feed(d, t, s, &world);
            if (f.head_turn_deg() < 9.5 && t > 200)
                heldUnder &= v == Verdict::Frozen;
            followedEarly |= v == Verdict::Follow && f.head_turn_deg() < 9.9;
        }
        std::printf("     frozen reading followed with the head after a %.1f deg turn\n", f.head_turn_deg());
        check(heldUnder, "a frozen reading through a head turn under 10 deg: held (the box keeps its cockpit spot)");
        check(!followedEarly && v == Verdict::Follow, "past 10 deg of head turn: the frozen reading followed with the head");
        dir(d, -29.7, 17.5);
        check(f.feed(d, t, s, &world) == Verdict::Live, "the tracker catching up (a new value): live");
    }
    {  // A real saccade sampled coarsely: one leap over gaze_jump_deg, then moving on: followed within two samples.
        GazeFilter f;
        double t = 0;
        settle(f, -20, 0, t, s);
        dir(d, -3, 0);
        check(f.feed(d, t, s) == Verdict::Unconfirmed, "a 17 deg leap: a candidate");
        t += 4;
        dir(d, 5, 0);
        const Verdict a = f.feed(d, t, s);
        t += 4;
        dir(d, 12, 0);
        const Verdict b = f.feed(d, t, s);
        check(a == Verdict::Unconfirmed && b == Verdict::Live && f.event().kind == GazeFilterEvent::ConfirmedMove,
              "the samples moving on (8 deg, 7 deg): followed 8 ms later as an eye movement");
    }
    {  // A saccade in steps under gaze_jump_deg: followed sample by sample.
        GazeFilter f;
        double t = 0;
        settle(f, -20, 0, t, s);
        bool allLive = true;
        for (int i = 1; i <= 8; ++i, t += 4) {
            dir(d, -20 + 5 * i, 0);
            allLive &= f.feed(d, t, s) == Verdict::Live;
        }
        check(allLive, "a 40 deg saccade in 5 deg samples: live throughout");
    }
    {  // A 20 deg step that holds, live (noise), for 100 ms: followed then, not before.
        GazeFilter f;
        double t = 0;
        settle(f, 0, 0, t, s);
        const double start = t;
        Verdict v = Verdict::Unconfirmed;
        bool earlyHeld = true;
        double at = -1;
        for (int i = 0; i < 60 && v != Verdict::Live; ++i, t += 4) {
            dir(d, 20 + 0.07 * (i % 3), 0.05 * (i % 2));
            v = f.feed(d, t, s);
            if (t - start < 100)
                earlyHeld &= v == Verdict::Unconfirmed;
            if (v == Verdict::Live)
                at = t - start;
        }
        std::printf("     a 20 deg step held live: followed after %.0f ms\n", at);
        check(earlyHeld, "a 20 deg step: the box stays for its first 100 ms");
        check(v == Verdict::Live && f.event().kind == GazeFilterEvent::Confirmed && at >= 100 && at <= 108,
              "a 20 deg step held live for 100 ms: followed then (confirmed by time)");
    }
    {  // Smaller steps pass at once.
        GazeFilter f;
        double t = 0;
        settle(f, 0, 0, t, s);
        dir(d, 12, 0);
        check(f.feed(d, t, s) == Verdict::Live, "a 12 deg step: live at once (under gaze_jump_deg)");
    }
    {  // Off switches.
        GazeFilterSettings off;
        off.freezeMs = 0;
        off.jumpDeg = 0;
        GazeFilter f;
        dir(d, 0, 0);
        f.feed(d, 0, off);
        check(f.feed(d, 5000, off) == Verdict::Live, "freeze check off: a repeat stays live");
        dir(d, 60, 0);
        check(f.feed(d, 5004, off) == Verdict::Live, "jump check off: a far sample is live");
    }
    return test_result();
}
