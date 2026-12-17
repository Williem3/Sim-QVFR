// Assetto Corsa's mod 0.9.22, the player's features' pure parts (src/games/ac/mod_player_logic.h): the developer keys over
// the player's switches, the sample counts taken, the upscaler's verdict for each way it can fail to start working, the
// notices each refusal shows, and the surface gate with its control. The live path: ac_player_warp_test.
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
}

void surface() {
    SurfaceGate g;
    g.upscaler = "on";
    g.framegen = "refused:camera";
    bool pass = false;
    const std::string line = surface_gate_line(g, pass);
    std::printf("    %s\n", line.c_str());
    check(
        pass && line == "ac gate surface: defaults=1 dev_keys=0 settings=0 upscaler=on framegen=refused:camera -> PASS",
        "an empty [mod_ac]: PASS, the features' states said");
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
