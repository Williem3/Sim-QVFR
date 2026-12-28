// Assetto Corsa's mod 0.9.22, the player's features' pure parts (src/games/ac/mod_player_logic.h): the developer keys over
// the player's switches, the sample counts taken, the upscaler's verdict for each way it can fail to start working, the
// notices each refusal shows, and the surface gate with its control. The live path: ac_player_warp_test.
// 0.9.23: the player's switches counted only in reset settings; both refusals' notices in one card; the surface gate's
// PASS saying what it doesn't judge.
#include <cstdio>
#include <string>

#include "games/ac/mod_player_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

void switches() {
    // Unset: the player's switch; 0: never; 1: on whatever the player's.
    check(player_feature_on(-1, true) && !player_feature_on(-1, false), "unset: the player's switch decides");
    check(!player_feature_on(0, true) && !player_feature_on(0, false), "0: never, even with the player's switch on");
    check(player_feature_on(1, false) && player_feature_on(1, true), "1: on, the developer path");
    std::string why;
    check(std::string(player_feature_why(-1, true, "ac_upscale", "the player's", "off", why)) == "the player's" &&
              std::string(player_feature_why(0, true, "ac_upscale", "the player's", "off", why)) ==
                  "ac_upscale=0 (a developer key: never)",
          "the reasons said");
    // 0.9.23: a switch counts only once the launcher has reset this game's switches ([launcher] switches_reset_ac=1).
    check(
        player_switch_counted(true, true) && !player_switch_counted(true, false) && !player_switch_counted(false, true),
        "the player's switch counted only in reset settings");
    check(player_feature_on(-1, player_switch_counted(true, false)) == false &&
              player_feature_on(1, player_switch_counted(false, false)),
          "un-reset settings: the player's switch off; a developer key (1) still on");
    const std::string both = player_uncounted_line(3, true, true), none = player_uncounted_line(3, false, false);
    std::printf("    %s\n", both.c_str());
    check(both.find("ac player: session 3: the player's [dlss] on=1 and frame generation not counted: the launch's "
                    "settings lack [launcher] switches_reset_ac=1") != std::string::npos &&
              both.find("the headset's notice says so") != std::string::npos && none.empty() &&
              player_uncounted_line(3, false, true).find("player's frame generation not counted") != std::string::npos,
          "the uncounted line names the switches held back, none when nothing is");
    // 0.9.24: its notice: the title of what was held back, the launcher's step; nothing held back: no card.
    const PlayerCard all = player_uncounted_card(true, true), dlss = player_uncounted_card(true, false),
                     fg = player_uncounted_card(false, true), held = player_uncounted_card(false, false);
    check(all.title == kNoticeBothTitle && all.lines == kNoticeUncounted && dlss.title == kNoticeUpTitle &&
              fg.title == kNoticeFgTitle && fg.lines == kNoticeUncounted,
          "the uncounted notice: the combined title for both, each feature's own for one, the launcher's step");
    std::printf("    ac_player gate uncounted-notice control: nothing held back: %s -> %s\n",
                held.title.empty() ? "no card" : "A CARD", held.title.empty() ? "FAIL as it must" : "CHECK");
    check(held.title.empty(), "its control: switches counted (or off): no card (FAIL as it must)");
}

void samples() {
    check(msaa_supported(2) && msaa_supported(4) && msaa_supported(8), "2x, 4x and 8x taken");
    check(!msaa_supported(1) && !msaa_supported(0) && !msaa_supported(16), "1x (MSAA off), none and 16x refused");
}

void verdicts() {
    UpWatchdog w;
    check(up_watchdog_verdict(w) == UpRefusal::None, "never asked (every view off from the start): no refusal");
    w.eyeScenes = 1200;
    check(up_watchdog_verdict(w) == UpRefusal::Resolve, "eye scenes but no resolve recognised: resolve");
    w.resolves = 1200;
    w.colourBad = 1200;
    check(up_watchdog_verdict(w) == UpRefusal::Colour, "every resolve's colour not usable in place: colour");
    w.colourBad = 0;
    w.inputsMissing = 1200;
    check(up_watchdog_verdict(w) == UpRefusal::Inputs, "depth or vectors never made: inputs");
    w.inputsMissing = 10;
    w.serviceZero = 1190;
    check(up_watchdog_verdict(w) == UpRefusal::Failing, "the service answering 0 every time: failing");
    w.evals = 1;
    check(up_watchdog_verdict(w) == UpRefusal::None, "one evaluation: running, never refused");
    // The eyes left out on purpose (ac_upscale_eyes 0): the focus views' evaluations say it runs.
    UpWatchdog left;
    left.eyeScenes = left.resolves = 1200;
    left.focusEvals = left.focusJittered = 1100;
    check(up_watchdog_verdict(left) == UpRefusal::Failing, "its control: no eye evaluated, not left out: failing");
    left.eyesLeftOut = true;
    check(up_watchdog_verdict(left) == UpRefusal::None, "the eyes left out, the focus views evaluated: running");
    check(up_watchdog_text(left).find("the focus views evaluated 1100, jittered 1100") != std::string::npos,
          "the verdict's line counts the focus views");
    left.focusEvals = 0;
    check(up_watchdog_verdict(left) == UpRefusal::Failing, "the eyes left out, no focus view evaluated: failing");
    // The notice of each refusal; the log-only ones (an older core, QVFR off for the session) show none of their own.
    check(up_refusal_notice(UpRefusal::Msaa).line == kNoticeMsaa &&
              up_refusal_notice(UpRefusal::Resolve).line == kNoticeResolve &&
              up_refusal_notice(UpRefusal::Colour).line == kNoticeColour &&
              up_refusal_notice(UpRefusal::Inputs).line == kNoticeInputs &&
              up_refusal_notice(UpRefusal::Service).line == kNoticeService &&
              up_refusal_notice(UpRefusal::Failing).line == kNoticeService &&
              up_refusal_notice(UpRefusal::Service).title == kNoticeUpTitle,
          "each upscaler refusal its notice, under DLSS and FSR's title");
    check(!up_refusal_notice(UpRefusal::NoService).title && !up_refusal_notice(UpRefusal::NotWidened).title &&
              !fg_refusal_notice(FgRefusal::NoHelper).title,
          "an older core and QVFR off: no notice of their own (no card there; Sim-QVFR's own notice)");
    check(fg_refusal_notice(FgRefusal::Msaa).title == kNoticeFgTitle &&
              fg_refusal_notice(FgRefusal::Camera).line == kNoticeInputs,
          "frame generation's refusals: their notices");
    // 0.9.23: the card keeps only the latest notice: both refusals still showing are one card, each line once.
    const PlayerCard both = player_card(up_refusal_notice(UpRefusal::Inputs), fg_refusal_notice(FgRefusal::Camera)),
                     two = player_card(up_refusal_notice(UpRefusal::Service), fg_refusal_notice(FgRefusal::Msaa)),
                     upOnly = player_card(up_refusal_notice(UpRefusal::Resolve), PlayerNotice()),
                     fgOnly = player_card(PlayerNotice(), fg_refusal_notice(FgRefusal::Msaa));
    check(both.title == kNoticeBothTitle && both.lines == kNoticeInputs,
          "both refused for the same cause: one card under the combined title, its line once");
    check(two.title == kNoticeBothTitle && two.lines == std::wstring(kNoticeService) + L"\n" + kNoticeMsaa,
          "both refused for different causes: one card, the upscaler's line then frame generation's");
    check(upOnly.title == kNoticeUpTitle && upOnly.lines == kNoticeResolve && fgOnly.title == kNoticeFgTitle &&
              fgOnly.lines == kNoticeMsaa && player_card(PlayerNotice(), PlayerNotice()).title.empty(),
          "one refusal alone: its own card; none: nothing");
    // Control: the card the core showed before 0.9.23 for the same two refusals (the latest alone) names only frame
    // generation, so DLSS reads as still on.
    const PlayerCard latest = player_card(PlayerNotice(), fg_refusal_notice(FgRefusal::Camera));
    const bool hides = latest.title == kNoticeFgTitle && latest.title.find(L"DLSS") == std::wstring::npos;
    std::printf("    ac_player gate notice-both control: the latest notice alone, titled '%ls' -> %s\n",
                latest.title.c_str(), hides ? "FAIL as it must" : "CHECK");
    check(hides, "the control: the latest card alone doesn't say DLSS is off (FAIL as it must)");
}

void surface() {
    SurfaceGate g;
    g.upscaler = "on";
    g.framegen = "refused:camera";
    bool pass = false;
    const std::string line = surface_gate_line(g, pass);
    std::printf("    %s\n", line.c_str());
    check(pass && line ==
                      "ac gate surface: defaults=1 dev_keys=0 settings=0 upscaler=on framegen=refused:camera -> PASS: "
                      "no developer key set (the features' own lines say whether they run)",
          "an empty [mod_ac]: PASS, the features' states said, and what PASS doesn't judge");
    bool failed = false;
    const std::string control = surface_gate_control(g, failed);
    std::printf("    %s\n", control.c_str());
    check(failed && control.find("-> FAIL as it must") != std::string::npos,
          "its control: a developer key named fails");
    g.devKeys = {"ac_checks=1", "ac_upscale=1"};
    g.settings = 1;
    const std::string dev = surface_gate_line(g, pass);
    std::printf("    %s\n", dev.c_str());
    check(!pass && dev.find("defaults=0 dev_keys=2 settings=1 ") != std::string::npos &&
              dev.find("-> CHECK (developer keys set: ac_checks=1, ac_upscale=1)") != std::string::npos,
          "developer keys set: CHECK, each named; the player's own setting counted, not a developer key");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    switches();
    samples();
    verdicts();
    surface();
    return test_result();
}
