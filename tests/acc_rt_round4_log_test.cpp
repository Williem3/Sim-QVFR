// Offline proof that round 4's logging runs before any headset run (games/acc/api_focus/test_hooks.cpp
// api_focus_test_round4_dry_run): the A/B's three phases switch and report apart, each 900-frame line is written, the
// "acc mvr no twin:" line lists a shader, and the self-check says "acc rt test:" valid (with DLSS built in) or names
// only the DLSS check (a build without NVIDIA's SDK). Read back from the log file.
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
    acc::api_focus_test_round4_dry_run();
    std::string log;
    {
        std::ifstream in(path, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        log = ss.str().substr(before.size() <= ss.str().size() ? before.size() : 0);
    }
    const auto has = [&log](const char* text) { return log.find(text) != std::string::npos; };
    check(has("acc rt ab: Round 4 OFF from frame"), "the A/B starts at \"Round 4 OFF\"");
    check(has("acc rt ab: Round 4 ON, MVR per draw from frame"), "then \"Round 4 ON, MVR per draw\", the phase before reported");
    check(has("acc rt ab: Round 4 ON from frame"), "then \"Round 4 ON\"");
    check(has("acc rt ab: so far: Round 4 OFF") && has("round 4 saves"), "\"so far\" reports the three phases apart");
    check(has("Round 4 OFF 900 frames, frame time 30.00 ms, render-thread CPU 13.000 ms; Round 4 ON, MVR per draw 900 frames, "
              "frame time 30.00 ms, render-thread CPU 12.000 ms; Round 4 ON 900 frames, frame time 30.00 ms, render-thread "
              "CPU 11.000 ms; round 4 saves 2.000 ms a frame (15.4%), of it MVR per draw to sticky 1.000 ms"),
          "each phase's numbers land in its own totals (OFF 13, per draw 12, ON 11 ms)");
    check(has("acc rt round 4: keys now"), "\"acc rt round 4:\" written");
    check(has("acc rt check: since the start"), "\"acc rt check:\" written");
    check(has("acc rt layout verify failures:") && has("25-50% of the floats changed"),
          "\"acc rt layout verify failures:\" with its reasons");
    check(has("acc rt cut hooks besides:"), "\"acc rt cut hooks besides:\" written");
    check(has("acc rt two-eye recording:"), "\"acc rt two-eye recording:\" written");
    check(has("acc mvr no twin: 1 vertex shaders") && has("layout unknown (made before our hook)"),
          "\"acc mvr no twin:\" lists the shader with its layout and why");
    if (simqvfr::ngx::built_in())
        check(has("acc rt test: valid"), "\"acc rt test: valid\" (DLSS built in)");
    else
        check(has("acc rt test: INVALID (DLSS not built in (NGX stubs))"), "\"acc rt test: INVALID\": only the DLSS check");
    if (failures)
        std::printf("--- the log written:\n%s\n", log.c_str());
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
