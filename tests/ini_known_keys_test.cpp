// The unknown-key check (src/ini_known_keys.cpp): keys the code reads are known, the misspelt keys a launch file wrote
// (a test run's gate_first for acc_api_gate_first) are not, and the list is sorted as the lookup needs.
#include <cstdio>

#include "ini_known_keys.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    using simqvfr::ini_key_known;
    check(simqvfr::ini_known_word_count() > 500, "the generated list holds the sources' words");
    check(ini_key_known("acc_api_gate_first") && ini_key_known("acc_api_gate_every") && ini_key_known("acc_api_gate_samples"),
          "ACC's gate keys are known");
    check(ini_key_known("focus_percent") && ini_key_known("periphery_scale") && ini_key_known("baseline_eye_scale"),
          "the common [experiment] keys are known");
    check(ini_key_known("acc_rendering_method"), "ACC's developer key for the API route is known");
    check(ini_key_known("acc_rt_ab") && ini_key_known("acc_rt_light_crop_every"), "the round 5 keys are known");
    // (gate_first / gate_every / gate_samples are real keys again since the four views' focus gate came back,
    // games/acc/gates.cpp: a misspelling of the API route's is the check now)
    check(!ini_key_known("acc_api_gate_frist") && !ini_key_known("acc_api_gate_evry") && !ini_key_known("acc_gate_samples"),
          "misspelt gate keys are unknown");
    check(!ini_key_known("") && !ini_key_known(nullptr) && !ini_key_known("acc_rt_no_such_key"), "empty and made-up keys");
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
