// Offline check of ACE's multi-view DLAA notice (games/ace/dlaa_notice.h, the hold of notice_hold.h): it fires once ACE's
// DLSS has rendered below its output (Quality: 1384x1111 for 2076x1667, as the f1d37 run) for the hold, repeats while it
// stays there, clears once DLAA has stood, and a menu or a load (no evaluations) neither fires nor clears it. Each rung
// prints its verdict line; the control shows the rule before re-firing on each menu-to-track trip.
#include <cstdio>
#include <initializer_list>
#include <string>

#include "games/ace/dlaa_notice.h"
#include "games/ace/focus_textures_notice.h"
#include "games/ace/framegen_notice.h"
#include "games/ace/game_aa.h"
#include "games/ace/live_eyes.h"
#include "test_util.h"

namespace {

// One check every 250 ms through a list of stretches: how long, whether ACE's DLSS evaluates, whether it is below DLAA.
struct DlaaStretch {
    uint64_t ms;
    bool evaluating, below;
};
struct DlaaRun {
    int fires = 0, repeats = 0, clears = 0;
    uint64_t firstFireMs = 0, stoodMs = 0, fired = 0;
};
DlaaRun dlaa_run(std::initializer_list<DlaaStretch> run, bool oldRule = false) {
    ace::DlaaNoticeState s;
    bool oldBelow = false;
    DlaaRun out;
    uint64_t t = 1000;
    for (const DlaaStretch& st : run)
        for (uint64_t end = t + st.ms; t < end; t += 250) {
            const bool below =
                ace::dlss_below_output(true, st.below ? 1384 : 2076, st.below ? 1111 : 1667, 2076, 1667, true);
            if (oldRule) {  // (the rule before: below and evaluating from this check alone)
                const bool now = below && st.evaluating;
                if (now && !oldBelow && !out.fires++) out.firstFireMs = t;
                out.clears += !now && oldBelow;
                oldBelow = now;
                continue;
            }
            const ace::DlaaNoticeEvent e = ace::dlaa_notice_step(s, st.evaluating, below, t);
            if (e == ace::DlaaNoticeEvent::kFire) {
                if (!out.fires++) out.firstFireMs = t;
                out.stoodMs = s.stoodMs;
            }
            out.repeats += e == ace::DlaaNoticeEvent::kRepeat;
            out.clears += e == ace::DlaaNoticeEvent::kClear;
        }
    out.fired = s.fired;
    return out;
}

void notice_checks() {
    // Quality on track: shown once after the hold, again each minute while it stays; DLAA standing 3 s clears it.
    const DlaaRun held = dlaa_run({{70000, true, true}, {3000, true, false}});
    const bool heldOk = held.fires == 1 && held.firstFireMs == 1000 + ace::kNoticeHoldMs &&
                        held.stoodMs == ace::kNoticeHoldMs && held.repeats == 1 && held.clears == 1 && held.fired == 1;
    // Menu-to-track trips at Quality (3 s on track, 5 s in a menu: no evaluations), five times: never shown, never
    // cleared; shown once on track, then five trips: still once, never cleared.
    const DlaaRun trips = dlaa_run({{3000, true, true},
                                    {5000, false, false},
                                    {3000, true, true},
                                    {5000, false, false},
                                    {3000, true, true},
                                    {5000, false, false},
                                    {3000, true, true},
                                    {5000, false, false},
                                    {3000, true, true},
                                    {5000, false, false}});
    const DlaaRun shownTrips = dlaa_run({{7000, true, true},
                                         {5000, false, false},
                                         {3000, true, true},
                                         {5000, false, false},
                                         {3000, true, true},
                                         {5000, false, false},
                                         {3000, true, true}});
    const bool tripsOk = trips.fires == 0 && trips.clears == 0 && shownTrips.fires == 1 && shownTrips.clears == 0;
    // A real later change: shown, DLAA 1 s (not cleared), DLAA 3 s (cleared), Quality again 7 s: shown a second time.
    const DlaaRun later = dlaa_run(
        {{7000, true, true}, {1000, true, false}, {1000, true, true}, {3000, true, false}, {7000, true, true}});
    const bool laterOk = later.fires == 2 && later.clears == 1 && later.fired == 2;
    const bool pass = heldOk && tripsOk && laterOk;
    std::printf(
        "ace gate dlaa-notice: held Quality fires %d at %llu ms (stood %llu ms) repeats %d clears %d; menu-to-track "
        "trips fire %d clear %d, after shown fire %d clear %d; DLAA 1 s then 3 s then Quality fires %d clears %d -> "
        "%s\n",
        held.fires, static_cast<unsigned long long>(held.firstFireMs), static_cast<unsigned long long>(held.stoodMs),
        held.repeats, held.clears, trips.fires, trips.clears, shownTrips.fires, shownTrips.clears, later.fires,
        later.clears, pass ? "PASS" : "CHECK (fired, repeated or cleared wrong)");
    check(pass,
          "dlaa notice: the FSR notice's hold: a menu-to-track trip neither fires nor clears, a real change does");
    // Control: the rule before (below and evaluating from the last check) on the same trips: a notice each trip.
    const DlaaRun oldTrips = dlaa_run({{3000, true, true},
                                       {5000, false, false},
                                       {3000, true, true},
                                       {5000, false, false},
                                       {3000, true, true},
                                       {5000, false, false},
                                       {3000, true, true},
                                       {5000, false, false},
                                       {3000, true, true},
                                       {5000, false, false}},
                                      true);
    std::printf("ace gate dlaa-notice control: the rule before on the same trips fires %d clears %d -> %s\n",
                oldTrips.fires, oldTrips.clears, oldTrips.fires >= 5 ? "FAIL as it must" : "CHECK");
    check(oldTrips.fires >= 5, "dlaa notice control: the rule before re-fires on each menu-to-track trip");
    // DLAA all along never fires.
    const DlaaRun dlaa = dlaa_run({{200000, true, false}});
    check(dlaa.fires == 0 && dlaa.clears == 0, "dlaa notice: DLAA all along never fires");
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
    // The MSAA drive's timeline, checked every 250 ms: a 2112 MB set past the guard at 0 s (shown), a 2424 MB set past
    // it at 20 s that stays, the memory over the guard to the end (90 s): shown again once, at the gap's end (60 s),
    // then nothing. Variant: at 40 s a set made that isn't past the guard and the memory fine again: dropped at 60 s,
    // one notice. Control: the rule before (an event within the gap dropped for good) on the first timeline: one.
    struct Timeline {
        int shown = 0, late = 0, dropped = 0;
        uint64_t lateAtMs = 0, heldMs = 0;
    };
    const auto timeline = [](bool goneAt40, bool oldRule) {
        ace::FocusTexturesNoticeState st;
        Timeline out;
        uint64_t oldShownAt = 0;
        bool oldShown = false;
        uint64_t oldPast = 0;
        for (uint64_t t = 0; t <= 90000; t += 250) {
            ace::FocusTexturesReading r;
            r.past = t >= 20000 ? 2 : 1;
            r.made = goneAt40 && t >= 40000 ? 3 : r.past;
            r.memoryKnown = true;
            r.memoryPast = !(goneAt40 && t >= 40000);
            if (oldRule) {  // (focus_textures_notice_step before the hold)
                const bool more = r.past > oldPast;
                oldPast = r.past;
                if (more && !(oldShown && t - oldShownAt < 60000)) oldShown = true, oldShownAt = t, ++out.shown;
                continue;
            }
            const ace::FocusTexturesNotice e = ace::focus_textures_notice_step(st, r, t);
            out.shown += e == ace::FocusTexturesNotice::kMemory || e == ace::FocusTexturesNotice::kMemoryLate;
            if (e == ace::FocusTexturesNotice::kMemoryLate) ++out.late, out.lateAtMs = t, out.heldMs = st.heldMs;
            if (e == ace::FocusTexturesNotice::kMemoryDropped) ++out.dropped, out.heldMs = st.heldMs;
        }
        return out;
    };
    const Timeline stays = timeline(false, false), gone = timeline(true, false), before = timeline(false, true);
    const bool heldOk = stays.shown == 2 && stays.late == 1 && stays.lateAtMs == 60000 && stays.heldMs == 40000 &&
                        gone.shown == 1 && gone.late == 0 && gone.dropped == 1;
    std::printf(
        "ace gate focus-textures-notice held: a set past the guard 20 s after a notice, staying: shown %d (late %d at "
        "%llu ms, held %llu ms); gone by 60 s: shown %d, dropped %d -> %s\n",
        stays.shown, stays.late, static_cast<unsigned long long>(stays.lateAtMs),
        static_cast<unsigned long long>(stays.heldMs), gone.shown, gone.dropped, heldOk ? "PASS" : "CHECK");
    std::printf("ace gate focus-textures-notice held control: the rule before on the same timeline: shown %d -> %s\n",
                before.shown, before.shown == 1 ? "FAIL as it must" : "CHECK");
    check(heldOk && before.shown == 1,
          "focus textures notice: a set past the guard within the gap shown at its end if it holds, else dropped");
}

// Frame generation without ACE's DLSS or its FSR at Native AA (game_aa.h, framegen_notice.h), checked every 250 ms as
// frame_end does. A run is a list of stretches: how long, whether the multi-view draws, whether ACE's DLSS evaluates,
// frame generation on, whether ACE's FSR is handed at Native AA.
struct Stretch {
    uint64_t ms;
    bool draws, dlss, framegen;
    bool fsr = false;  // ACE's FSR handed at Native AA
    bool eyes = true;  // the core copied eye inputs lately (framegen_caps)
};
struct FgRun {
    int fires = 0, clears = 0;
    uint64_t firstFireMs = 0;
};
FgRun fg_run(std::initializer_list<Stretch> run) {
    ace::NoDlssWatch w;
    ace::FramegenNoticeState s;
    FgRun out;
    uint64_t t = 0, draws = 0, evals = 0;
    for (const Stretch& st : run)
        for (uint64_t end = t + st.ms; t < end; t += 250) {
            draws += st.draws ? 22 : 0;  // (a few frames between checks)
            evals += st.dlss ? 6 : 0;
            const ace::NoDlss n = ace::no_dlss_step(w, draws, evals, t);  // (as no_dlss_check)
            const bool wrong = (n != ace::NoDlss::kDlss && !st.fsr) || !st.eyes;
            const ace::FramegenNoticeEvent e =
                ace::framegen_notice_judge(s, st.framegen, n != ace::NoDlss::kNotDrawing, wrong, t);
            if (e == ace::FramegenNoticeEvent::kFire && !out.fires++) out.firstFireMs = t;
            out.clears += e == ace::FramegenNoticeEvent::kClear;
        }
    return out;
}
// The rule before frame generation took ACE's FSR (framegen_notice_step: ACE's DLSS only), on the same run.
int fg_dlss_only(std::initializer_list<Stretch> run) {
    ace::NoDlssWatch w;
    ace::FramegenNoticeState s;
    int fires = 0;
    uint64_t t = 0, draws = 0, evals = 0;
    for (const Stretch& st : run)
        for (uint64_t end = t + st.ms; t < end; t += 250) {
            draws += st.draws ? 22 : 0;
            evals += st.dlss ? 6 : 0;
            fires += ace::framegen_notice_step(s, st.framegen, ace::no_dlss_step(w, draws, evals, t)) ==
                     ace::FramegenNoticeEvent::kFire;
        }
    return fires;
}
// The rule before (the control): "drawing" and "DLSS seen" each a 2 s window of its own, FSR read from an FSR DLL that
// is loaded in every session (the core's focus AA loads one); a notice each time the three agree.
int fg_old_rule(std::initializer_list<Stretch> run) {
    ace::LiveSeen drawSeen, evalSeen;
    bool on = false;
    int fires = 0;
    uint64_t t = 0, draws = 0, evals = 0;
    for (const Stretch& st : run)
        for (uint64_t end = t + st.ms; t < end; t += 250) {
            draws += st.draws ? 22 : 0;
            evals += st.dlss ? 6 : 0;
            const bool drawing = ace::live_running(drawSeen, draws, t), dlss = ace::live_running(evalSeen, evals, t);
            const bool now = st.framegen && drawing && !dlss && /* the FSR DLL, loaded */ true;
            fires += now && !on;
            on = now;
        }
    return fires;
}

void framegen_notice_checks() {
    // A DLSS player: the multi-view draws first and ACE's DLSS evaluates 2 s later; and the other way round; a 3 s pause
    // (nothing drawn, nothing evaluated) in a DLSS race. None may show it.
    const FgRun drawFirst = fg_run({{2000, true, false, true}, {20000, true, true, true}});
    const FgRun dlssFirst = fg_run({{2000, false, true, true}, {20000, true, true, true}});
    const FgRun pause = fg_run({{5000, true, true, true}, {3000, false, false, true}, {10000, true, true, true}});
    const bool dlssQuiet = drawFirst.fires == 0 && dlssFirst.fires == 0 && pause.fires == 0;
    // An MSAA player: no DLSS while it draws: shown once, 6 s after the drawing started; a 3 s pause after it was shown
    // clears nothing and shows nothing again; a 3 s pause before the hold starts it over (6 s after the pause).
    const FgRun msaa = fg_run({{20000, true, false, true}, {3000, false, false, true}, {20000, true, false, true}});
    const FgRun early = fg_run({{4000, true, false, true}, {3000, false, false, true}, {10000, true, false, true}});
    const bool msaaOnce = msaa.fires == 1 && msaa.clears == 0 && msaa.firstFireMs == 250 + ace::kNoDlssHoldMs &&
                          early.fires == 1 && early.firstFireMs == 7000 + ace::kNoDlssHoldMs;
    // Off and on again with no DLSS still: cleared, then shown once more; DLSS back then gone: cleared, shown again.
    // An MSAA race of 70 s: shown once, never again while it stands (no repeat each minute).
    const FgRun offOn = fg_run({{10000, true, false, true}, {1000, true, false, false}, {1000, true, false, true}});
    const FgRun back = fg_run({{10000, true, false, true}, {2000, true, true, true}, {10000, true, false, true}});
    const FgRun longMsaa = fg_run({{70000, true, false, true}});
    const bool again = offOn.fires == 2 && offOn.clears == 1 && back.fires == 2 && back.clears == 1 &&
                       longMsaa.fires == 1 && longMsaa.clears == 0;
    const bool ok = dlssQuiet && msaaOnce && again;
    std::printf(
        "ace gate framegen-notice: DLSS draw-first/DLSS-first/pause fires %d/%d/%d; MSAA fires %d at %llu ms "
        "clears %d, an early pause fires at %llu ms; off-on fires %d clears %d; DLSS back fires %d clears %d; MSAA 70 "
        "s "
        "fires %d -> %s\n",
        drawFirst.fires, dlssFirst.fires, pause.fires, msaa.fires, static_cast<unsigned long long>(msaa.firstFireMs),
        msaa.clears, static_cast<unsigned long long>(early.firstFireMs), offOn.fires, offOn.clears, back.fires,
        back.clears, longMsaa.fires, ok ? "PASS" : "CHECK (fired, held or cleared wrong)");
    check(ok,
          "framegen notice: never for a DLSS player at a start or a pause; once for MSAA (no repeat in 70 s); again "
          "after off/on");
    const int oldDrawFirst = fg_old_rule({{2000, true, false, true}, {20000, true, true, true}});
    const int oldPause = fg_old_rule({{5000, true, true, true}, {3000, false, false, true}, {10000, true, true, true}});
    std::printf(
        "ace gate framegen-notice control: the rule before (two 2 s windows, an FSR DLL loaded): a DLSS player's "
        "draw-first start fires %d, its pause %d -> %s\n",
        oldDrawFirst, oldPause, oldDrawFirst > 0 ? "FAIL as it must" : "CHECK (the old rule stayed quiet)");
    check(oldDrawFirst > 0, "framegen notice control: the rule before shows it at a DLSS player's start");

    // ACE's FSR at Native AA hands frame generation its eyes' inputs: an FSR player sees no notice; below Native AA
    // (nothing handed, no DLSS) it shows once, 6 s on; FSR at Native AA again for 3 s clears it.
    const FgRun fsr = fg_run({{20000, true, false, true, true}});
    const FgRun fsrBelow = fg_run({{10000, true, false, true, false}, {3000, true, false, true, true}});
    const bool fsrOk = fsr.fires == 0 && fsrBelow.fires == 1 && fsrBelow.clears == 1;
    std::printf("ace gate framegen-notice fsr: FSR at Native AA fires %d; below it fires %d, back clears %d -> %s\n",
                fsr.fires, fsrBelow.fires, fsrBelow.clears, fsrOk ? "PASS" : "CHECK");
    check(fsrOk, "framegen notice: none with ACE's FSR handed at Native AA, once below it, cleared when back");
    const int dlssOnly = fg_dlss_only({{20000, true, false, true, true}});
    std::printf(
        "ace gate framegen-notice fsr control: the rule before (ACE's DLSS only) on the FSR player's run fires %d -> "
        "%s\n",
        dlssOnly, dlssOnly > 0 ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
    check(dlssOnly > 0, "framegen notice control: the DLSS-only rule shows it to an FSR player");

    // No eye inputs reach the core while ACE's DLSS evaluates (a hand-over that doesn't run): shown 6 s on, whatever
    // upscaler ACE runs; the inputs back: cleared. Control: the rule before (ACE's DLSS only) stays quiet.
    const FgRun noEyes = fg_run({{10000, true, true, true, false, false}, {1000, true, true, true, false, true}});
    const bool noEyesOk = noEyes.fires == 1 && noEyes.clears == 1 && noEyes.firstFireMs == 250 + ace::kNoDlssHoldMs;
    std::printf(
        "ace gate framegen-notice no-eyes: ACE's DLSS evaluating, no eye copies: fires %d at %llu ms, back "
        "clears %d -> %s\n",
        noEyes.fires, static_cast<unsigned long long>(noEyes.firstFireMs), noEyes.clears, noEyesOk ? "PASS" : "CHECK");
    check(noEyesOk, "framegen notice: no eye inputs reach the core: shown whatever upscaler runs");
    const int noEyesBefore = fg_dlss_only({{10000, true, true, true, false, false}});
    std::printf("ace gate framegen-notice no-eyes control: the rule before (ACE's DLSS only) fires %d -> %s\n",
                noEyesBefore, noEyesBefore == 0 ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
    check(noEyesBefore == 0, "framegen notice control: the DLSS-only rule says nothing with ACE's DLSS on");
    const bool why =
        std::string(ace::framegen_notice_why(true, false, false, false)).find("observer") != std::string::npos &&
        std::string(ace::framegen_notice_why(false, false, true, true)).find("neither") != std::string::npos &&
        std::string(ace::framegen_notice_why(true, false, true, false)).find("not copied") != std::string::npos;
    std::printf("ace gate framegen-notice why: the line names the missing hand-over=%d -> %s\n", why ? 1 : 0,
                why ? "PASS" : "CHECK");
    check(why, "framegen notice: its line says which hand-over is missing");

    // Which hand-over gives the eyes' inputs at the start (args: focus_aa_dlss on, an NVIDIA adapter, ace_focus_fsr on).
    // focus_aa_dlss=0 on an NVIDIA PC: as before (refused here: the replay by default); ACE's FSR hand-over alone only
    // on a PC with no NVIDIA adapter (ACE has no DLSS there).
    const bool eyesOk =
        !ace::framegen_eyes_missing(true, true, true) &&
        std::string(ace::framegen_eyes_missing(false, true, true) ? ace::framegen_eyes_missing(false, true, true)
                                                                  : "") == "focus_aa_dlss=0" &&
        !ace::framegen_eyes_missing(false, false, true) && ace::framegen_eyes_missing(false, false, false);
    const bool startedOk =
        ace::framegen_eyes_started(true, false, true) && !ace::framegen_eyes_started(false, true, true) &&
        ace::framegen_eyes_started(false, true, false) && !ace::framegen_eyes_started(false, false, false);
    std::printf(
        "ace gate framegen-eyes: default asked=%d; focus_aa_dlss=0 on NVIDIA refused as before=%d; no NVIDIA, FSR "
        "alone asked=%d; neither refused=%d; after the start FSR alone kept only without NVIDIA=%d -> %s\n",
        ace::framegen_eyes_missing(true, true, true) ? 0 : 1, ace::framegen_eyes_missing(false, true, true) ? 1 : 0,
        ace::framegen_eyes_missing(false, false, true) ? 0 : 1, ace::framegen_eyes_missing(false, false, false) ? 1 : 0,
        startedOk ? 1 : 0, eyesOk && startedOk ? "PASS" : "CHECK");
    check(eyesOk && startedOk,
          "framegen eyes: focus_aa_dlss=0 on an NVIDIA PC as before; FSR alone only without NVIDIA");
    // Control: 66e54f1d's rule (either hand-over, the PC's adapter not asked) asks for the inputs with focus_aa_dlss=0 on
    // an NVIDIA PC: frame generation then lost there (no eye copies under ACE's DLSS).
    const auto rule66 = [](bool dlss, bool fsr) { return dlss || fsr; };
    std::printf("ace gate framegen-eyes control: 66e54f1d's rule, focus_aa_dlss=0 on NVIDIA: asked=%d -> %s\n",
                rule66(false, true) ? 1 : 0, rule66(false, true) ? "FAIL as it must" : "PASS (CHECK)");
    check(rule66(false, true), "framegen eyes control: 66e54f1d's rule lost frame generation for focus_aa_dlss=0");
    std::printf(
        "ace gate framegen-eyes documentation: the rule before frame generation took ACE's FSR (DLSS observer "
        "only), kept as documentation: no NVIDIA, FSR alone refused=%d\n",
        ace::framegen_eyes_missing_before(false, false, true) ? 1 : 0);

    // The menu's word (game_aa_of): MSAA, DLSS, FSR only with the game's own FSR calls and no DLSS held. Control: the
    // rule before (an FSR DLL loaded and no DLSS seen) says FSR in a DLSS session's first second.
    using N = ace::NoDlss;
    const bool words = ace::game_aa_of(true, false, N::kHeld, true) == SQVFR_GAME_AA_MSAA &&
                       ace::game_aa_of(false, true, N::kDlss, true) == SQVFR_GAME_AA_DLSS &&
                       ace::game_aa_of(false, false, N::kHeld, true) == SQVFR_GAME_AA_FSR &&
                       ace::game_aa_of(false, false, N::kHeld, false) == SQVFR_GAME_AA_UNKNOWN &&
                       ace::game_aa_of(false, false, N::kWaiting, true) == SQVFR_GAME_AA_UNKNOWN &&
                       ace::game_aa_of(false, false, N::kNotDrawing, false) == SQVFR_GAME_AA_UNKNOWN;
    // (the rule before: MSAA, else DLSS seen, else FSR when an FSR DLL is loaded; in a DLSS session before its first
    // evaluation the DLL is loaded by the core's own focus AA)
    const auto oldWord = [](bool msaa, bool dlssSeen, bool fsrDll) {
        return msaa ? SQVFR_GAME_AA_MSAA : dlssSeen ? SQVFR_GAME_AA_DLSS : fsrDll ? SQVFR_GAME_AA_FSR : 0;
    };
    const bool oldSaysFsr = oldWord(false, false, true) == SQVFR_GAME_AA_FSR;
    const bool newSaysFsr = ace::game_aa_of(false, false, N::kWaiting, false) == SQVFR_GAME_AA_FSR;
    std::printf("ace gate game-aa word: MSAA, DLSS, FSR from its calls only -> %s\n", words ? "PASS" : "CHECK");
    std::printf(
        "ace gate game-aa word control: a DLSS session before its first evaluation: the rule before says FSR=%d, the "
        "rule now %d -> %s\n",
        oldSaysFsr ? 1 : 0, newSaysFsr ? 1 : 0, oldSaysFsr && !newSaysFsr ? "FAIL as it must" : "CHECK");
    check(words && oldSaysFsr && !newSaysFsr, "game aa: FSR said only from the game's own FSR calls with no DLSS held");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    notice_checks();
    focus_textures_notice_checks();
    framegen_notice_checks();
    return test_result();
}
