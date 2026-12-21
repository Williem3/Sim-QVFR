// Offline check of ACE's multi-view live focus size (games/ace/live_focus_size.h): a live change calls set_size (the
// views' output share k = box x density / periphery) then set_box, and the density must be k over the NEW box. The two
// runs of 2026-12-21 as logged, in either call order, a box or a density alone, kY/boxY 0, bad inputs and the start's
// values unchanged. Each rung prints its verdict line; the controls (the old rule: the density from the old box)
// give the runs' logged sizes.
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "games/ace/live_focus_size.h"
#include "test_util.h"

namespace {

// The focus view's size the core is asked for (eye px x box x density each way), before its room fit.
struct Asked {
    double w, h;
};
Asked asked(const ace::LiveFocusSize& s, double eyeW, double eyeH) {
    return {eyeW * s.box * s.scale, eyeH * ace::box_y_of(s) * ace::scale_y_of(s)};
}
bool near_px(double a, double b) {
    return std::fabs(a - b) <= 2.0;
}
bool near_rel(double a, double b) {
    return std::fabs(a - b) <= 1e-9 * std::max(1.0, std::fabs(b));
}
bool near_asked(const Asked& a, double w, double h) {
    return near_px(a.w, w) && near_px(a.h, h);
}

// The old rule (focus_images.cpp before this fix): set_size over the box as it was, set_box the box alone.
void old_set_size(ace::LiveFocusSize& s, double k, double kY) {
    if (k > 0 && s.box > 0) s.scale = k / s.box;
    if (kY > 0) s.scaleY = kY / (s.boxY > 0 ? s.boxY : s.box);
}
void old_set_box(ace::LiveFocusSize& s, double box, double boxY) {
    s.box = box;
    s.boxY = boxY;
}

// One live change the core's way (live_ini: set_size, then set_box), or the other way round.
void change(ace::LiveFocusSize& s, double k, double kY, double box, double boxY, bool boxFirst = false) {
    if (boxFirst) ace::live_focus_set_box(s, box, boxY);
    ace::live_focus_set_size(s, k, kY);
    if (!boxFirst) ace::live_focus_set_box(s, box, boxY);
}
void old_change(ace::LiveFocusSize& s, double k, double kY, double box, double boxY) {
    old_set_size(s, k, kY);
    old_set_box(s, box, boxY);
}

// Run 1: eye 2076 x 1667, periphery 40%, density 110% (scale 2.75), box 23% x 20%. Step 1: the box to 55% x 55% at
// 110% (k = 0.55 x 1.10 / 0.40); step 2: the density to 115%, box unchanged.
constexpr double kEye1W = 2076, kEye1H = 1667, kPeriphery1 = 0.40;

void run1_checks() {
    const double k1 = 0.55 * 1.10 / kPeriphery1, k2 = 0.55 * 1.15 / kPeriphery1;
    ace::LiveFocusSize a;
    ace::live_focus_start(a, 0.23, 0.20, 1.10 / kPeriphery1, 1.10 / kPeriphery1);
    ace::LiveFocusSize b = a, old = a;
    change(a, k1, k1, 0.55, 0.55);
    change(b, k1, k1, 0.55, 0.55, true);
    old_change(old, k1, k1, 0.55, 0.55);
    const Asked a1 = asked(a, kEye1W, kEye1H), b1 = asked(b, kEye1W, kEye1H), o1 = asked(old, kEye1W, kEye1H);
    const double s1 = a.scale;
    change(a, k2, k2, 0.55, 0.55);
    change(b, k2, k2, 0.55, 0.55, true);
    old_change(old, k2, k2, 0.55, 0.55);
    const Asked a2 = asked(a, kEye1W, kEye1H), b2 = asked(b, kEye1W, kEye1H), o2 = asked(old, kEye1W, kEye1H);
    const bool pass = near_rel(s1, 2.75) && near_rel(a.scale, 2.875) && near_rel(a.scale, b.scale) &&
                      near_rel(a.scaleY, b.scaleY) && near_asked(a1, 3139, 2521) && near_asked(b1, 3139, 2521) &&
                      near_asked(a2, 3282, 2634) && near_asked(b2, 3282, 2634);
    std::printf(
        "ace gate live-size run1: box 23x20 -> 55x55 at 110%% then 115%%: scale %.3f then %.3f; set_size,set_box "
        "%.0fx%.0f then %.0fx%.0f, set_box,set_size %.0fx%.0f then %.0fx%.0f (right 3139x2521, logged 3282x2634) -> "
        "%s\n",
        s1, a.scale, a1.w, a1.h, a2.w, a2.h, b1.w, b1.h, b2.w, b2.h,
        pass ? "PASS" : "CHECK (the density isn't k over the new box)");
    check(pass, "live size: run 1 asks 3139 x 2521 then 3282 x 2634 in either call order");
    const bool oldWrong = near_asked(o1, 7508, 6932) && near_asked(o2, 3282, 2634);
    std::printf(
        "ace gate live-size run1 control: the old rule asks %.0fx%.0f then %.0fx%.0f (logged 7508x6932 then "
        "3282x2634) -> %s\n",
        o1.w, o1.h, o2.w, o2.h, oldWrong ? "FAIL as it must" : "PASS (CHECK: the control should reproduce the run)");
    check(oldWrong, "live size control: the old rule gives the run's 7508 x 6932");
}

// Run 2: eye 1038 x 833, periphery 20%, density 120% (scale 6.0), box 25% -> 20% -> 25%.
constexpr double kEye2W = 1038, kEye2H = 833, kPeriphery2 = 0.20, kDensity2 = 1.20;

void run2_checks() {
    const double k20 = 0.20 * kDensity2 / kPeriphery2, k25 = 0.25 * kDensity2 / kPeriphery2;
    ace::LiveFocusSize s, old;
    ace::live_focus_start(s, 0.25, 0.25, kDensity2 / kPeriphery2, kDensity2 / kPeriphery2);
    old = s;
    change(s, k20, k20, 0.20, 0.20);
    old_change(old, k20, k20, 0.20, 0.20);
    const double d1 = s.scale, o1 = old.scale;
    const Asked p1 = asked(s, kEye2W, kEye2H), q1 = asked(old, kEye2W, kEye2H);
    change(s, k25, k25, 0.25, 0.25);
    old_change(old, k25, k25, 0.25, 0.25);
    const double d2 = s.scale, o2 = old.scale;
    const Asked p2 = asked(s, kEye2W, kEye2H), q2 = asked(old, kEye2W, kEye2H);
    const bool pass = near_rel(d1, 6.0) && near_rel(d2, 6.0) && near_rel(ace::scale_y_of(s), 6.0) &&
                      near_asked(p1, 1245, 999) && near_asked(p2, 1557, 1249);
    std::printf(
        "ace gate live-size run2: 25->20->25 at 120%%: scale %.2f then %.2f, asked %.0fx%.0f then %.0fx%.0f (right "
        "1245x999 then 1557x1249) -> %s\n",
        d1, d2, p1.w, p1.h, p2.w, p2.h, pass ? "PASS" : "CHECK (the density moved with the box)");
    check(pass, "live size: run 2 stays at scale 6.0 through 25 -> 20 -> 25");
    const bool oldWrong =
        near_rel(o1, 4.8) && near_rel(o2, 7.5) && near_asked(q1, 996, 798) && near_asked(q2, 1946, 1560);
    std::printf(
        "ace gate live-size run2 control: the old rule scale %.2f (%.0fx%.0f) then %.2f (%.0fx%.0f), logged 996x798 "
        "then 1946x1560 -> %s\n",
        o1, q1.w, q1.h, o2, q2.w, q2.h,
        oldWrong ? "FAIL as it must" : "PASS (CHECK: the control should reproduce the run)");
    check(oldWrong, "live size control: the old rule gives the run's 996 x 798 then 1946 x 1560");
}

void rule_checks() {
    // The start's values stay exactly as given (no division round trip).
    ace::LiveFocusSize s;
    ace::live_focus_start(s, 0.23, 0.2, 2.874, 0);
    const bool startSame = s.box == 0.23 && s.boxY == 0.2 && s.scale == 2.874 && s.scaleY == 0 && s.kY == 0;
    // The same values again change nothing (a colour change re-sends them).
    ace::LiveFocusSize same = s;
    ace::live_focus_set_box(same, 0.23, 0.2);
    ace::live_focus_set_size(same, 0.23 * 2.874, 0);
    const bool sameKept = same.box == s.box && same.scale == s.scale && same.scaleY == 0;
    // A box alone keeps the focus pixels (the replay's rule): box x scale constant.
    ace::LiveFocusSize box = s;
    ace::live_focus_set_box(box, 0.46, 0);
    const bool boxOnly = near_rel(box.box * box.scale, 0.23 * 2.874) && near_rel(box.scale, 2.874 / 2) && box.boxY == 0;
    // A density alone (same box): scale = k / box.
    ace::LiveFocusSize dens = s;
    ace::live_focus_set_size(dens, 0.23 * 3.0, 0);
    const bool densOnly = near_rel(dens.scale, 3.0) && dens.box == 0.23 && dens.scaleY == 0;
    // kY 0 leaves scaleY 0 (it follows scale); boxY 0 means the box for kY.
    ace::LiveFocusSize y;
    ace::live_focus_start(y, 0.3, 0, 2.0, 0);
    ace::live_focus_set_size(y, 0.75, 0.6);
    const bool yBox = near_rel(y.scale, 2.5) && near_rel(y.scaleY, 2.0) && near_rel(ace::box_y_of(y), 0.3);
    // Bad inputs: never a NaN or a division by 0; a bad box ignored, a bad boxY means the box, a bad k unchanged.
    ace::LiveFocusSize bad = s;
    const double nan = std::nan(""), inf = HUGE_VAL;
    ace::live_focus_set_box(bad, 0, 0.2);
    ace::live_focus_set_box(bad, -0.3, 0.2);
    ace::live_focus_set_box(bad, nan, 0.2);
    ace::live_focus_set_box(bad, inf, 0.2);
    ace::live_focus_set_size(bad, 0, 0);
    ace::live_focus_set_size(bad, -1, -1);
    ace::live_focus_set_size(bad, nan, inf);
    const bool badKept = bad.box == s.box && bad.boxY == s.boxY && bad.scale == s.scale && bad.scaleY == 0 &&
                         bad.k == s.k && bad.kY == 0;
    ace::LiveFocusSize badY = s;
    ace::live_focus_set_box(badY, 0.23, nan);
    const bool badYBox = badY.boxY == 0 && std::isfinite(badY.scale);
    ace::LiveFocusSize zero;
    ace::live_focus_start(zero, 0, 0, 1, 0);  // (a start with no box: k 0, nothing divides by 0)
    ace::live_focus_set_size(zero, 0.5, 0.5);
    const bool zeroSafe = std::isfinite(zero.scale) && std::isfinite(zero.scaleY);
    const bool pass = startSame && sameKept && boxOnly && densOnly && yBox && badKept && badYBox && zeroSafe;
    std::printf(
        "ace gate live-size rules: start=%d same=%d box-only=%d density-only=%d kY/boxY0=%d bad=%d badY=%d zero=%d -> "
        "%s\n",
        startSame, sameKept, boxOnly, densOnly, yBox, badKept, badYBox, zeroSafe,
        pass ? "PASS" : "CHECK (a rule above is 0)");
    check(pass, "live size: start values, repeats, box or density alone, kY/boxY 0 and bad inputs");
    // The log: said once per change, not again for the same size.
    ace::LiveFocusSaid said;
    const bool first = ace::live_focus_said_differs(said, s), again = ace::live_focus_said_differs(said, s);
    const bool changed = ace::live_focus_said_differs(said, box);
    check(first && !again && changed, "live size log: once per change");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    run1_checks();
    run2_checks();
    rule_checks();
    return test_result();
}
