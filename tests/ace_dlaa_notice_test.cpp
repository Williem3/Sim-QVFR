// Offline check of ACE's multi-view DLAA notice (games/ace/dlaa_notice.h): it fires when ACE's DLSS renders below its
// output (Quality: 1384x1111 for 2076x1667, as the f1d37 run), repeats while it stays there, clears at DLAA again, and
// says nothing while ACE's DLSS isn't evaluating. Each rung prints its verdict line; the control shows a DLAA feature
// never fires.
#include <cstdio>

#include "games/ace/dlaa_notice.h"
#include "test_util.h"

namespace {

void notice_checks() {
    ace::DlaaNoticeState s;
    using E = ace::DlaaNoticeEvent;
    // DLAA running: nothing; Quality: fires once; repeats a minute on; back at DLAA: clears.
    const bool dlaa = ace::dlss_below_output(true, 2076, 1667, 2076, 1667, true);
    const bool quality = ace::dlss_below_output(true, 1384, 1111, 2076, 1667, true);
    const E e0 = ace::dlaa_notice_step(s, dlaa, 1000);
    const E e1 = ace::dlaa_notice_step(s, quality, 2000);
    const E e2 = ace::dlaa_notice_step(s, quality, 2250);
    const E e3 = ace::dlaa_notice_step(s, quality, 62000);
    const E e4 = ace::dlaa_notice_step(s, dlaa, 63000);
    const E e5 = ace::dlaa_notice_step(s, dlaa, 64000);
    const bool pass = !dlaa && quality && e0 == E::kNone && e1 == E::kFire && e2 == E::kNone && e3 == E::kRepeat &&
                      e4 == E::kClear && e5 == E::kNone && s.fired == 1;
    std::printf(
        "ace gate dlaa-notice: DLAA=%d Quality=%d; events none/fire/none/repeat/clear/none = %d/%d/%d/%d/%d/%d "
        "fired=%llu -> %s\n",
        dlaa ? 1 : 0, quality ? 1 : 0, static_cast<int>(e0), static_cast<int>(e1), static_cast<int>(e2),
        static_cast<int>(e3), static_cast<int>(e4), static_cast<int>(e5), static_cast<unsigned long long>(s.fired),
        pass ? "PASS" : "CHECK (fired, repeated or cleared wrong)");
    check(pass, "dlaa notice: fires below DLAA, repeats each minute while there, clears at DLAA again");
    // Control: a DLAA feature (render = output) all along never fires.
    ace::DlaaNoticeState c;
    bool anyFire = false;
    for (uint64_t t = 0; t < 200000; t += 250)
        anyFire = ace::dlaa_notice_step(c, ace::dlss_below_output(true, 2076, 1667, 2076, 1667, true), t) !=
                      ace::DlaaNoticeEvent::kNone ||
                  anyFire;
    std::printf("ace gate dlaa-notice control: DLAA all along fired=%d -> %s\n", anyFire ? 1 : 0,
                anyFire ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(!anyFire, "dlaa notice control: DLAA never fires");
    // Not evaluating (ACE's DLSS off: FSR, MSAA) or no feature seen: not below; a Balanced/Performance feature: below.
    check(
        !ace::dlss_below_output(true, 1384, 1111, 2076, 1667, false) &&
            !ace::dlss_below_output(false, 1384, 1111, 2076, 1667, true) &&
            ace::dlss_below_output(true, 1204, 967, 2076, 1667, true) &&
            ace::dlss_below_output(true, 1038, 834, 2076, 1667, true),
        "dlaa notice: nothing while ACE's DLSS isn't evaluating or no feature was seen; Balanced and Performance fire");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    notice_checks();
    return test_result();
}
