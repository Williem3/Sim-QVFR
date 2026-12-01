// Offline check of the gaze filter (src/quad/gaze_filter.h): a frozen tracker and a one-sample glitch caught, a live
// gaze and a real saccade let through.
#include <cmath>
#include <cstdio>

#include "quad/gaze_filter.h"
#include "test_util.h"

namespace {

using simqvfr::GazeFilter;
using simqvfr::GazeFilterSettings;
using Verdict = GazeFilter::Verdict;

void dir(float (&d)[3], double yawDeg, double pitchDeg) {
    const double y = yawDeg / 57.29577951308232, p = pitchDeg / 57.29577951308232;
    d[0] = static_cast<float>(std::sin(y) * std::cos(p));
    d[1] = static_cast<float>(std::sin(p));
    d[2] = static_cast<float>(-std::cos(y) * std::cos(p));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const GazeFilterSettings s;
    float d[3];

    {  // A live fixation: noise changes every sample, never frozen.
        GazeFilter f;
        bool allLive = true;
        for (int i = 0; i < 500; ++i) {
            dir(d, 5 + 0.05 * (i % 7), 10 + 0.03 * (i % 5));
            allLive &= f.feed(d, i * 4.0, s) == Verdict::Live;
        }
        check(allLive, "a live fixation (small noise every 4 ms for 2 s): live throughout");
    }
    {  // The same value repeated: live until freezeMs, then frozen, live again on a new value.
        GazeFilter f;
        dir(d, 4, 15);
        Verdict v = Verdict::Live;
        bool liveEarly = true;
        for (int i = 0; i <= 37; ++i) {  // 0..148 ms
            v = f.feed(d, i * 4.0, s);
            liveEarly &= v == Verdict::Live;
        }
        check(liveEarly, "the same value for 148 ms: still live (a tracker's repeat, not yet a freeze)");
        check(f.feed(d, 160, s) == Verdict::Frozen, "the same value for 160 ms: frozen");
        check(f.feed(d, 3000, s) == Verdict::Frozen, "still the same value at 3 s: frozen");
        dir(d, 4.5, 15.2);
        check(f.feed(d, 3004, s) == Verdict::Live, "a new value near it: live again");
    }
    {  // A one-sample glitch 45 deg away, then the real gaze again: never taken.
        GazeFilter f;
        dir(d, -21, 19);
        f.feed(d, 0, s);
        dir(d, -21.2, 19.1);
        f.feed(d, 4, s);
        dir(d, 5, -32);
        check(f.feed(d, 8, s) == Verdict::Unconfirmed, "one sample 55 deg off: unconfirmed (the last gaze stands)");
        dir(d, -21.1, 19.0);
        check(f.feed(d, 12, s) == Verdict::Live, "the next sample back where the eyes were: live");
    }
    {  // A glitch that then holds: unconfirmed, then frozen.
        GazeFilter f;
        dir(d, -21, 19);
        f.feed(d, 0, s);
        dir(d, -21.3, 19.2);
        f.feed(d, 4, s);
        dir(d, 5, -32);
        bool neverLive = true;
        for (int i = 2; i < 100; ++i) {
            const Verdict v = f.feed(d, i * 4.0, s);
            neverLive &= v != Verdict::Live;
        }
        check(neverLive, "a far sample that then repeats: never followed (unconfirmed, then frozen)");
        check(f.feed(d, 400, s) == Verdict::Frozen, "and frozen once it has held past freezeMs");
    }
    {  // A real 40 deg saccade sampled in one step: taken on its second sample.
        GazeFilter f;
        dir(d, -20, 0);
        f.feed(d, 0, s);
        dir(d, 20, 0);
        check(f.feed(d, 4, s) == Verdict::Unconfirmed, "a 40 deg step: its first sample waits");
        dir(d, 20.3, 0.2);
        check(f.feed(d, 8, s) == Verdict::Live, "its second sample close by: live (a real move, one sample late)");
    }
    {  // Smaller saccades pass at once.
        GazeFilter f;
        dir(d, 0, 0);
        f.feed(d, 0, s);
        dir(d, 25, 0);
        check(f.feed(d, 4, s) == Verdict::Live, "a 25 deg step: live at once (under jumpDeg)");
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
