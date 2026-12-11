// Offline proof that round 5's logging runs before any headset run (games/acc/api_focus/test_hooks.cpp
// api_focus_test_round5_dry_run): acc_rt_ab=3's three phases switch and report apart, each round 5 line is written
// ("acc rt round 5:", "acc rt dispatch cut:", "acc rt per-eye redraw:", "acc rt load buckets:", "acc rt per 1000 draws:",
// "acc rt light gates:", "acc rt exact:" with a buffer that differs), and the self-check says "acc rt test:" valid (with
// DLSS built in) or names only the DLSS check. Read back from the log file.
#include <windows.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "games/acc/api_focus.h"
#include "engine/ngx_dlss.h"
#include "log.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    const std::wstring path = simqvfr::log_file();
    std::string before;
    {
        std::ifstream in(path, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        before = ss.str();
    }
    acc::api_focus_test_round5_dry_run();
    std::string log;
    {
        std::ifstream in(path, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        log = ss.str().substr(before.size() <= ss.str().size() ? before.size() : 0);
    }
    const auto has = [&log](const char* text) { return log.find(text) != std::string::npos; };
    check(has("acc rt ab: Round 5 (cut) from frame"), "the A/B starts at \"Round 5 (cut)\"");
    check(has("acc rt ab: plus fog keep from frame"), "then \"plus fog keep\"");
    check(has("acc rt ab: plus state once from frame"), "then \"plus state once\"");
    check(has("fog keep saves 1.000 ms a frame") && has("state once 1.000 ms more"),
          "\"so far\" reports what fog keep and state once save apart");
    check(has("acc rt round 5: keys now"), "\"acc rt round 5:\" written");
    check(has("acc rt dispatch cut: 40.0 dispatch hooks a frame"), "\"acc rt dispatch cut:\" written");
    check(has("acc rt per-eye redraw: 300.0 a frame") && has("lights 4.0"), "\"acc rt per-eye redraw:\" with its kinds");
    check(has("acc rt load buckets: this window") && has("<600 draws: "), "\"acc rt load buckets:\" for the window");
    check(has("acc rt load buckets: by A/B phase since the start: Round 5 (cut): "), "\"acc rt load buckets:\" by phase");
    check(has("acc rt per 1000 draws: since the start, by A/B phase: Round 5 (cut): 300 frames"),
          "\"acc rt per 1000 draws:\" by phase");
    check(has("acc rt light gates: since the start: Round 5 (cut): 1 gate frames; depth 1 runs, agree mean 99.90%"),
          "\"acc rt light gates:\" by phase");
    check(has("acc rt exact: since the start: Round 5 (cut): 1 exact frames, 1200 buffers compared"), "\"acc rt exact:\" by phase");
    check(has("acc rt exact: differs (1 of the first 10): a focus view, lights, eye 0, 8 bytes, path layout (plus state once): "
              "1 floats differ: [1] exact 2 bound 2.5"),
          "\"acc rt exact: differs\" names the buffer, its path, its phase and the floats");
    check(has("acc rt check: round5"), "\"acc rt check: round5\" written");
    // a test run's lines
    check(has("acc rt state once: 700.0 draws a frame") && has("500.0 reused") && has("450.0 with the slot work left out") &&
              has("600.0 put-backs left out (the old way 700.0, made 100.0: a new signature 60.0, the focus views' redraw 40.0)") &&
              has("2.0 fell back (exact frame 2.0") && has("check: 1 compared, differ 0"),
          "\"acc rt state once:\" draws, reused, put-backs left out with reasons, fallbacks, the check");
    check(has("uses by phase, clock_lean/dispatch_cut/upload_ring/upload_topup/layout_fast/fog_twin_keep/state_once"),
          "\"acc rt test:\" lists state_once's uses");
    check(has("acc rt test: valid"), "\"acc rt test:\" valid for the dry run's phases");
    check(has("acc rt fog twins: 4.00 made a frame, 2.00 kept"), "\"acc rt fog twins:\" made and kept a frame");
    check(has("acc rt own room census: 1 gate frames; draws with the cut on 3.0 a frame: MVR 1.0, redrawn per eye 1.0, "
              "pair draws redrawn 0.0, neither 1.0; 2 targets (1 MVR wrote); write-then-read 2.0 a frame (1.0 after an MVR "
              "write") &&
              has(": per target a frame: depth 2080x832 f19: binds 1.0 (touching MVR-written 0.0") &&
              has("2080x832 f26: binds 1.0") && has("ACC's DLSS reads yes"),
          "\"acc rt own room census:\" draws by kind, the targets MVR wrote first, copy-backs, DLSS reads");
    check(has("acc rt focus passes: AO: ACC drew it for the eyes 2.00 times a frame; the focus views got it resampled from the eye 2.00"),
          "\"acc rt focus passes:\" AO drawn for the eyes and resampled into the focus views");
    check(has("acc rt cb by class: a frame") && has("the cut's slots: 36-vertex depth-only boxes 355.0 calls (355.0 rewritten)"),
          "\"acc rt cb by class:\" the cut's boxes");
    check(has("acc rt boxes: (the 36-vertex depth-only boxes' parameter buffers, 3 gate frames) a frame: 355 focus_cb calls, 355 distinct contents in") &&
              has("[c1.y] 1065 (6 -> 6.5)"),
          "\"acc rt boxes:\" distinct contents and the float the rewrite changes");
    check(has("acc rt state repeat: (the cut's draws, 3 gate frames") && has("one-eye: 10 draws a frame, 6 the same bound state"),
          "\"acc rt state repeat:\" repeats and runs");
    check(has("depth agree by band far 90.00%"), "\"acc rt light gates:\" the depth agreement by band");
    check(has("light by band (focus/eye r/g/b mean, the worst channel's, eyes) far 1.050/1.050/1.050 worst +5.0% (1)"),
          "\"acc rt light gates:\" the light by band and channel, the worst");
    if (simqvfr::ngx::built_in())
        check(has("acc rt test: valid (this window: the whole check (each phase had a gate and an exact compare)"),
              "\"acc rt test: valid\" (DLSS built in)");
    else
        check(has("acc rt test: INVALID (DLSS not built in (NGX stubs))"), "\"acc rt test: INVALID\": only the DLSS check");
    if (failures)
        std::printf("--- the log written:\n%s\n", log.c_str());
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
