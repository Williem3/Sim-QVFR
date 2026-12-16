// Offline check of the SCS games' fingerprints on an untested build (games/scssoftware/fingerprint.h): the corner's
// first 900 frames with the eyes in the corner judged from its own counters. The baseline is a tested ATS build's 900
// frames (every frame in the corner, 96% of the full-screen draws rewritten, two eye images scaled back a frame); each
// fingerprint fails alone, at its threshold's edge it passes, and a window taken after a session restart judges its
// deltas, not the totals. Frames without the eyes in the corner (loading) only lengthen the window: eye_pass fails only
// when the cornered frames never come.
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
    {  // control: no eye pass at all (an update that renamed the G-buffer's shape) must fail, once the corner gives up
        Counts w = baseline();
        w.frames = scs::fp::kEyePassGiveUpFrames;
        w.cornerFrames = 0;
        w.rewritten = w.notRewritten = w.scaledBack = 0;
        const bool failed = scs::fp::window_done(w) && fails(w, Fingerprint::eyePass);
        check(failed, "control: 27000 frames with nothing in the corner: the window is over, eye_pass fails");
        std::printf("scs gate fingerprint control: frames=27000 corner=0 -> %s\n",
                    failed ? "FAIL as it must" : "CHECK (passed)");
        w.frames = scs::fp::kEyePassGiveUpFrames - 1;
        check(!scs::fp::window_done(w), "one frame short of giving up: not judged yet");
    }
    {  // ATS 1.62.3.2's first 900 frames after the world loaded: 549 cornered, the rest loading frames passed through
        Counts w;
        w.frames = 900;
        w.cornerFrames = 549;
        w.rewritten = 29914;
        w.notRewritten = 1314;
        w.scaledBack = 1098;
        const bool notYet = !scs::fp::window_done(w);
        check(notYet, "ATS 1.62.3.2's 900 seen, 549 cornered: the window isn't over, not judged yet");
        check(fails(w, Fingerprint::none), "and nothing in it fails (rules 95.8%, eye images 2.00/frame)");
        std::printf("scs gate fingerprint ats-1.62.3.2: frames=900 corner=549 rules=95.8%% images=2.00/frame -> %s\n",
                    notYet && fails(w, Fingerprint::none) ? "PASS" : "CHECK (judged or failed on loading frames)");
        Counts longer = baseline();  // 1500 seen, 900 cornered at the baseline's ratios
        longer.frames = 1500;
        check(scs::fp::window_done(longer) && fails(longer, Fingerprint::none),
              "1500 seen with 900 cornered: the window is over and passes");
    }
    {  // each fingerprint failing alone
        Counts w = baseline();
        w.frames = scs::fp::kEyePassGiveUpFrames;
        w.cornerFrames = 899;
        check(scs::fp::window_done(w) && fails(w, Fingerprint::eyePass),
              "eye_pass: 899 cornered in 27000 seen (gave up) fails");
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
        w.scaledBack = 1620;  // 1.8 per cornered frame
        check(fails(w, Fingerprint::none), "eye_images at 1.80/frame pass");
        w.frames = scs::fp::kEyePassGiveUpFrames;  // the 900th cornered frame on the last frame before giving up
        check(scs::fp::window_done(w) && fails(w, Fingerprint::none), "900 cornered in 27000 seen pass");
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
