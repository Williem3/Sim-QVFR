// Offline check of ACE's multi-view DLAA notice (games/ace/dlaa_notice.h): it fires when ACE's DLSS renders below its
// output (Quality: 1384x1111 for 2076x1667, as the f1d37 run), repeats while it stays there, clears at DLAA again, and
// says nothing while ACE's DLSS isn't evaluating. Each rung prints its verdict line; the control shows a DLAA feature
// never fires.
#include <cstdio>

#include "games/ace/dlaa_notice.h"
#include "games/ace/focus_textures_notice.h"
#include "games/ace/framegen_notice.h"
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

// Focus textures: a set made past the memory guard shows the memory notice, a failed creation the "drawn smaller" one (it
// wins when both moved), at most once a minute; nothing while the counters stay.
void focus_textures_notice_checks() {
    using N = ace::FocusTexturesNotice;
    ace::FocusTexturesNoticeState s;
    const bool ok = ace::focus_textures_notice_step(s, 0, 0, 0) == N::kNone &&
                    ace::focus_textures_notice_step(s, 1, 0, 1000) == N::kMemory &&
                    ace::focus_textures_notice_step(s, 1, 0, 2000) == N::kNone &&
                    ace::focus_textures_notice_step(s, 2, 0, 30000) == N::kNone &&    // (within the minute)
                    ace::focus_textures_notice_step(s, 2, 1, 70000) == N::kFailed &&  // (a failure)
                    ace::focus_textures_notice_step(s, 3, 2, 140000) == N::kFailed;   // (both: the failure's)
    std::printf("ace gate focus-textures-notice: memory, failure, once a minute -> %s\n", ok ? "PASS" : "CHECK");
    check(ok, "focus textures notice: past the guard and failures shown, at most once a minute");
    ace::FocusTexturesNoticeState c;  // control: a core without the counters (0 always) never shows one
    const bool none = ace::focus_textures_notice_step(c, 0, 0, 0) == N::kNone &&
                      ace::focus_textures_notice_step(c, 0, 0, 100000) == N::kNone;
    std::printf("ace gate focus-textures-notice control: counters at 0 (an older core) shown=%d -> %s\n", none ? 0 : 1,
                none ? "FAIL as it must" : "CHECK");
    check(none, "focus textures notice: an older core's 0 counters never show one");
    // The run of 12:44:12: a set past the guard made for a mode change below DLAA (not the focus size's doing): no
    // memory notice; a focus size sent then a set past the guard: shown; a failure for a mode: still shown. Control:
    // the rule before (every set past the guard): the mode change shows it.
    ace::FocusTexturesNoticeState m, z, f, o;
    const bool modeQuiet = ace::focus_textures_notice_step(m, 1, 0, 1000, 60000, false) == N::kNone;
    const bool sizeShown = ace::focus_textures_notice_step(z, 1, 0, 1000, 60000, true) == N::kMemory;
    const bool failShown = ace::focus_textures_notice_step(f, 0, 1, 1000, 60000, false) == N::kFailed;
    const bool oldShown = ace::focus_textures_notice_step(o, 1, 0, 1000) == N::kMemory;
    const bool causeOk = modeQuiet && sizeShown && failShown;
    std::printf(
        "ace gate focus-textures-notice cause: a mode's set past the guard quiet=%d, a size's shown=%d, a mode's "
        "failure shown=%d -> %s\n",
        modeQuiet ? 1 : 0, sizeShown ? 1 : 0, failShown ? 1 : 0, causeOk ? "PASS" : "CHECK");
    std::printf("ace gate focus-textures-notice cause control: the rule before: a mode's set shown=%d -> %s\n",
                oldShown ? 1 : 0, oldShown ? "FAIL as it must" : "CHECK");
    check(causeOk && oldShown, "focus textures notice: the memory notice for the focus size's own sets only");
}

// Frame generation without ACE's DLSS: the notice once when MSAA (or FSR) runs with no DLSS evaluating, nothing while it
// stays, a clear when DLSS is back, again when it comes back; nothing in menus (no multi-view drawing) or without frame
// generation. Control: the rule fired on every check while on (a per-change notice) shows it more than twice.
void framegen_notice_checks() {
    using E = ace::FramegenNoticeEvent;
    const bool msaa = ace::framegen_without_dlss(true, true, false, true, false);
    const bool fsr = ace::framegen_without_dlss(true, true, false, false, true);
    const bool dlss = ace::framegen_without_dlss(true, true, true, false, false);
    const bool menus = ace::framegen_without_dlss(true, false, false, true, true);
    const bool noFg = ace::framegen_without_dlss(false, true, false, true, false);
    ace::FramegenNoticeState s;
    const E seq[] = {ace::framegen_notice_step(s, dlss), ace::framegen_notice_step(s, msaa),
                     ace::framegen_notice_step(s, msaa), ace::framegen_notice_step(s, msaa),
                     ace::framegen_notice_step(s, dlss), ace::framegen_notice_step(s, fsr),
                     ace::framegen_notice_step(s, fsr)};
    int fires = 0, clears = 0;
    for (const E e : seq) fires += e == E::kFire, clears += e == E::kClear;
    const bool ok = msaa && fsr && !dlss && !menus && !noFg && seq[0] == E::kNone && seq[1] == E::kFire &&
                    seq[2] == E::kNone && seq[3] == E::kNone && seq[4] == E::kClear && seq[5] == E::kFire &&
                    seq[6] == E::kNone && s.fired == 2;
    std::printf(
        "ace gate framegen-notice: MSAA=%d FSR=%d DLSS=%d menus=%d no-framegen=%d; fires=%d clears=%d fired=%llu -> "
        "%s\n",
        msaa ? 1 : 0, fsr ? 1 : 0, dlss ? 1 : 0, menus ? 1 : 0, noFg ? 1 : 0, fires, clears,
        static_cast<unsigned long long>(s.fired), ok ? "PASS" : "CHECK (fired, held or cleared wrong)");
    check(ok, "framegen notice: once when DLSS stops under MSAA or FSR, again only after it cleared and came back");
    int perCheck = 0;  // (control: the same checks, a notice on every one while on, no memory of the last)
    for (const bool on : {dlss, msaa, msaa, msaa, dlss, fsr, fsr}) perCheck += on ? 1 : 0;
    std::printf("ace gate framegen-notice control: a notice per check while on shown=%d -> %s\n", perCheck,
                perCheck > 2 ? "FAIL as it must" : "CHECK");
    check(perCheck > 2 && fires == 2, "framegen notice control: per-check notices differ from the rule");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    notice_checks();
    focus_textures_notice_checks();
    framegen_notice_checks();
    return test_result();
}
