// Offline check of ACC's render-thread CPU pieces (games/acc/rt_cpu.h): the A/B's 30 s phases ([experiment] acc_rt_ab),
// the counted skip of parameter buffers with nothing to rewrite (when it would leave a scan out, its 30-frame check, a
// new size or a rewrite starting it over), the caches' age bound (what was used this frame or the last stays) and the
// tick scale.
#include <cstdint>
#include <cstdio>
#include <unordered_map>

#include "games/acc/rt_cpu.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    using acc::rt::AbClock;
    using acc::rt::PlainStreak;

    {  // The A/B: on first, 30 s each, a switch reported once
        AbClock c;
        bool sw = false;
        check(c.at(1000, sw) == 0 && sw, "A/B: starts with the cuts on, a switch at the start");
        check(c.at(1016, sw) == 0 && !sw, "A/B: the next frame stays on, no switch");
        check(c.at(1000 + 29999, sw) == 0 && !sw, "A/B: on until 30 s");
        check(c.at(1000 + 30000, sw) == 1 && sw, "A/B: off at 30 s, one switch");
        check(c.at(1000 + 30016, sw) == 1 && !sw, "A/B: stays off");
        check(c.at(1000 + 60000, sw) == 0 && sw, "A/B: on again at 60 s");
        check(c.at(1000 + 95000, sw) == 1 && sw, "A/B: off at 95 s (the 90-120 s phase)");
    }
    {  // The skip, counted: 8 scans with nothing rewritten, then left out for 30 frames, then a check
        PlainStreak p;
        const unsigned bytes = 512;
        uint64_t f = 100;
        for (int k = 0; k < 7; ++k) {
            check(!p.would_skip(bytes, f), "skip: not before 8 plain scans");
            p.scanned(bytes, f, false, false);
        }
        check(!p.would_skip(bytes, f), "skip: not at 7 plain scans");
        p.scanned(bytes, f, false, false);  // the 8th, frame 100: the check
        check(p.would_skip(bytes, f), "skip: after 8 plain scans (same frame)");
        check(p.would_skip(bytes, f + 29), "skip: 29 frames after the last check");
        check(!p.would_skip(bytes, f + 30), "skip: not at 30 frames (a check is due)");
        check(!p.would_skip(bytes + 16, f + 1), "skip: not for another size");
        // A scan the skip would leave out doesn't count as a check
        p.scanned(bytes, f + 10, false, true);
        check(!p.would_skip(bytes, f + 30), "skip: a left-out scan isn't a check");
        // The check at 30 frames, plain: skipping again
        p.scanned(bytes, f + 30, false, false);
        check(p.would_skip(bytes, f + 31) && p.would_skip(bytes, f + 59) && !p.would_skip(bytes, f + 60),
              "skip: the check at 30 frames starts another 30");
        // A rewrite: the streak starts over
        p.scanned(bytes, f + 31, true, true);
        check(!p.would_skip(bytes, f + 32), "skip: not after a scan that rewrote something");
        for (int k = 0; k < 8; ++k)
            p.scanned(bytes, f + 40, false, false);
        check(p.would_skip(bytes, f + 41), "skip: again after 8 more plain scans");
        // A new size: the streak starts over
        p.scanned(bytes + 64, f + 42, false, false);
        check(!p.would_skip(bytes + 64, f + 42) && !p.would_skip(bytes, f + 42), "skip: a new size starts it over");
    }
    {  // The age bound: used this frame or the last stays
        std::unordered_map<int, uint64_t> m;
        for (int k = 0; k < 10; ++k)
            m[k] = static_cast<uint64_t>(k);  // entry k last used at frame k
        const size_t gone = acc::rt::evict_older(m, 9, 1, [](uint64_t last) { return last; });
        check(gone == 8 && m.size() == 2 && m.count(8) && m.count(9), "age: frames 8 and 9 stay at frame 9, 8 go");
        check(acc::rt::evict_older(m, 9, 1, [](uint64_t last) { return last; }) == 0, "age: nothing more at the same frame");
        check(acc::rt::evict_older(m, 11, 1, [](uint64_t last) { return last; }) == 2 && m.empty(),
              "age: all gone two frames on");
    }
    {  // The tick scale
        acc::rt::TickScale s;
        s.start(1000, 0);
        s.end(1000 + 3'000'000'000ull, 1000);  // 3e9 ticks in 1 s
        check(s.msPerTick > 3.33e-7 && s.msPerTick < 3.34e-7, "ticks: 3 GHz");
        check(s.ms(3'000'000) > 0.999 && s.ms(3'000'000) < 1.001, "ticks: 3e6 ticks are 1 ms");
        const double before = s.msPerTick;
        s.end(s.t0 + 10, s.ms0 + 1);  // too short a window: kept
        check(s.msPerTick == before, "ticks: a window under 100 ms keeps the scale");
        acc::rt::Laps l;
        uint64_t a = 0;
        l.lap(a);
        check(acc::rt::ticks() >= l.last, "ticks: laps move forward");
    }
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
