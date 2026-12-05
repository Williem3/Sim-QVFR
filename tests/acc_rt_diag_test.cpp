// Offline check of acccpu3's diagnostics' pure parts (games/acc/rt_cpu.h): the draw classes ("acc rt cb by class:"), the
// depth bands (UE's reversed infinite depth: near plane / depth), the light gate's band sums and their verdict ("OFF
// BY"), the band tally over a phase, the bound-state repeat runs ("acc rt state repeat:") and the changed floats
// ("acc rt boxes:").
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include "games/acc/rt_cpu.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    using namespace acc::rt;
    {  // the classes of the 2026-12-03 census
        check(draw_class(true, false, 0, 0, false) == kClassDispatch, "a dispatch");
        check(draw_class(false, true, 2376, 4, true) == kClassPair, "a two-eye draw, whatever it draws");
        check(draw_class(false, false, 3, 1, false) == kClassFullScreen, "a full-screen triangle");
        check(draw_class(false, false, 36, 0, true) == kClassBox36, "a 36-vertex depth-only box");
        check(draw_class(false, false, 576, 0, true) == kClassDepthOnly, "another depth-only draw");
        check(draw_class(false, false, 2376, 1, true) == kClassVolume, "a light sphere into scene colour");
        check(draw_class(false, false, 36, 3, true) == kClassVolume, "a decal into three GBuffer targets");
        check(draw_class(false, false, 9000, 4, true) == kClassScene, "a base pass draw");
        check(draw_class(false, false, 3, 1, true) == kClassVolume, "a three-vertex draw with depth is no full-screen pass");
    }
    {  // depth bands: near 10 cm (UE's default), depth = near / distance
        check(depth_band(0.0f, 10) == kBandSky && depth_band(-1.0f, 10) == kBandSky, "depth 0: sky");
        check(depth_band(10.0f / 80, 10) == kBandNear, "80 cm: near (the cockpit)");
        check(depth_band(10.0f / 1000, 10) == kBandMid, "10 m: mid (the track close by)");
        check(depth_band(10.0f / 50000, 10) == kBandFar, "500 m: far (scenery)");
        check(depth_band(10.0f / 149, 10) == kBandNear && depth_band(10.0f / 151, 10) == kBandMid, "the 1.5 m edge");
        check(depth_band(10.0f / 1000, 0) == kBandMid, "no near plane known: 10 cm");
    }
    {  // band sums and the verdict
        BandSums s;
        const float e[3] = {1, 1, 1}, f[3] = {1.0f, 1.08f, 0.99f}, same[3] = {1, 1, 1};
        for (int i = 0; i < 20; ++i) {
            s.add(kBandFar, f, e);
            s.add(kBandNear, same, e);
        }
        check(std::fabs(s.ratio(kBandFar, 1) - 1.08) < 1e-6 && std::fabs(s.ratio(kBandFar, 3) - 3.07 / 3) < 1e-6,
              "a band's ratio per channel and over r + g + b");
        int ch = -1;
        check(std::fabs(s.worst_off(kBandFar, &ch) - 0.08) < 1e-6 && ch == 1, "the worst channel: green, +8%");
        check(s.worst_off(kBandNear) == 0 && s.ratio(kBandMid, 3) == 0, "equal: 0; no points: ratio 0");
        BandTally t;
        t.add(s);
        BandSums few;
        few.add(kBandMid, f, e);  // (under 16 points: not counted)
        t.add(few);
        check(t.n[kBandFar] == 1 && t.n[kBandNear] == 1 && t.n[kBandMid] == 0, "the tally counts bands with 16+ points");
        check(std::fabs(t.worst[kBandFar] - 0.08) < 1e-6 && std::fabs(t.sum[kBandFar][1] - 1.08) < 1e-6, "the tally's worst and sum");
    }
    {  // repeats
        RepeatRun r;
        const uint64_t sigs[] = {1, 1, 1, 2, 2, 3, 3, 3, 3};
        for (uint64_t x : sigs)
            r.add(x);
        check(r.draws == 9 && r.repeats == 6 && r.longest == 3, "repeats and the longest run");
        r.cut();
        r.add(3);
        check(r.repeats == 6, "after a cut the same state is no repeat");
    }
    {  // changed floats
        ChangedFloats c;
        const float a[8] = {0, 1, 2, 3, 4, 5, 6, 7}, b[8] = {0, 1, 2.5f, 3, 4, 5, 6, 9};
        c.add(a, b, 8);
        c.add(a, b, 8);
        c.add(a, a, 8);
        check(c.rewrites == 3 && c.unchanged == 1 && c.floatsChanged == 4, "rewrites, unchanged ones, floats changed");
        const std::string t = c.text(1);
        check(t.find("[c0.z] 2 (2 -> 2.5)") == 0 && t.find("1 more floats") != std::string::npos, ("the text: " + t).c_str());
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
