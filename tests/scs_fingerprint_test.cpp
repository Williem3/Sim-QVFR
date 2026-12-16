// Offline check of the SCS games' fingerprints on an untested build (games/scssoftware/fingerprint.h): the corner's
// first 900 frames judged from its own counters. The baseline is a tested ATS build's 900 frames (every frame in the
// corner, 96% of the full-screen draws rewritten, two eye images scaled back a frame); each fingerprint fails alone,
// at its threshold's edge it passes, and a window taken after a session restart judges its deltas, not the totals.
#include <cstdio>
#include <cstring>
#include <string>

#include "games/scssoftware/fingerprint.h"
#include "test_util.h"

namespace {

using scs::fp::Counts;
using scs::fp::Fingerprint;

// A tested ATS build's 900 frames.
Counts baseline() {
    Counts c;
    c.frames = 900;
    c.cornerFrames = 900;
    c.rewritten = 48835;
    c.notRewritten = 2040;
    c.scaledBack = 1800;
    return c;
}

bool fails(const Counts& w, Fingerprint f) {
    return scs::fp::judge(w).failed == f;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // the baseline passes, its detail names the numbers the log line shows
        const scs::fp::Verdict v = scs::fp::judge(baseline());
        check(v.failed == Fingerprint::none, "the tested build's 900 frames pass");
        check(v.detail == "eyes in the corner 900/900, rules 96.0%, eye images 2.00/frame",
              "its detail: eyes in the corner 900/900, rules 96.0%, eye images 2.00/frame");
        std::printf("scs gate fingerprint: frames=900 corner=900 rules=96.0%% images=2.00/frame -> %s\n",
                    v.failed == Fingerprint::none ? "PASS" : "CHECK (the baseline failed)");
    }
    {  // control: no eye pass at all (an update that renamed the G-buffer's shape) must fail
        Counts w = baseline();
        w.cornerFrames = 0;
        w.rewritten = w.notRewritten = w.scaledBack = 0;
        const bool failed = fails(w, Fingerprint::eyePass);
        check(failed, "control: nothing in the corner fails eye_pass");
        std::printf("scs gate fingerprint control: frames=900 corner=0 -> %s\n",
                    failed ? "FAIL as it must" : "CHECK (passed)");
    }
    {  // each fingerprint failing alone
        Counts w = baseline();
        w.cornerFrames = 809;
        check(fails(w, Fingerprint::eyePass), "eye_pass: 809/900 in the corner fails");
        w = baseline();
        w.rewritten = 20000;
        w.notRewritten = 30000;
        const scs::fp::Verdict v = scs::fp::judge(w);
        check(v.failed == Fingerprint::rules && v.detail.find("40.0%") != std::string::npos,
              "rules: 40% rewritten fails, its detail says 40.0%");
        w = baseline();
        w.rewritten = 0;
        w.notRewritten = 0;
        check(fails(w, Fingerprint::rules), "rules: no full-screen draw rewritten fails");
        w = baseline();
        w.scaledBack = 900;
        check(fails(w, Fingerprint::eyeImages), "eye_images: one image scaled back a frame fails");
        w = baseline();
        w.cutInstead = 100;
        check(fails(w, Fingerprint::eyeImages), "eye_images: 100 images cut instead of 1800 scaled back fails");
        w = baseline();
        w.fullSize = 37;
        check(fails(w, Fingerprint::eyeImages), "eye_images: 37 drawn at full size (over 2%) fails");
    }
    {  // the thresholds' edges pass
        Counts w = baseline();
        w.cornerFrames = 810;
        w.scaledBack = 1458;  // 1.8 per cornered frame
        check(fails(w, Fingerprint::none), "eye_pass at 90.0% and eye_images at 1.80/frame pass");
        w = baseline();
        w.rewritten = 85;
        w.notRewritten = 15;
        check(fails(w, Fingerprint::none), "rules at 85.0% pass");
        w.rewritten = 84;
        w.notRewritten = 16;
        check(fails(w, Fingerprint::rules), "rules at 84.0% fail");
        w = baseline();
        w.cutInstead = 20;
        w.fullSize = 16;  // 36 of 1800: 2.0%
        check(fails(w, Fingerprint::none), "eye_images with 2.0% missed pass");
        w.fullSize = 17;
        check(fails(w, Fingerprint::eyeImages), "eye_images with 2.06% missed fail");
    }
    {  // a window after a session restart: the totals carry the first session's numbers, the deltas are the window's
        Counts start;
        start.frames = 5000;
        start.cornerFrames = 1000;  // a first session mostly outside the corner (Scaling not 100%)
        start.rewritten = 1000;
        start.notRewritten = 9000;
        start.scaledBack = 100;
        start.cutInstead = 400;
        Counts end = start;
        const Counts b = baseline();
        end.frames += b.frames;
        end.cornerFrames += b.cornerFrames;
        end.rewritten += b.rewritten;
        end.notRewritten += b.notRewritten;
        end.scaledBack += b.scaledBack;
        const Counts w = scs::fp::delta(end, start);
        check(w.frames == 900 && w.cornerFrames == 900 && w.rewritten == 48835 && w.cutInstead == 0,
              "the window's deltas are the second session's alone");
        check(fails(w, Fingerprint::none), "the window passes on its deltas");
        check(!fails(end, Fingerprint::none), "the totals would have failed (why deltas)");
        Counts back = start;
        back.frames = 10;  // a counter that went backwards counts 0
        check(scs::fp::delta(back, start).frames == 0, "a counter that went backwards counts 0");
    }
    {  // forced (scs_fingerprint_fail) and the names
        const scs::fp::Verdict v = scs::fp::judge(baseline(), Fingerprint::eyeImages);
        check(
            v.failed == Fingerprint::eyeImages && v.detail.find("[forced: scs_fingerprint_fail]") != std::string::npos,
            "scs_fingerprint_fail=eye_images fails the baseline, marked forced");
        check(scs::fp::judge(baseline(), Fingerprint::rules).failed == Fingerprint::rules, "forced rules fails");
        check(scs::fp::parse("EYE_PASS") == Fingerprint::eyePass && scs::fp::parse("rules") == Fingerprint::rules &&
                  scs::fp::parse("eye_images") == Fingerprint::eyeImages &&
                  scs::fp::parse("exe") == Fingerprint::none && scs::fp::parse(nullptr) == Fingerprint::none,
              "the names parse (any case); anything else is none");
        check(std::strcmp(scs::fp::name(Fingerprint::eyeImages), "eye_images") == 0, "eye_images's name");
    }
    return test_result();
}
