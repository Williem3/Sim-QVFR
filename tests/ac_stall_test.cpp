// Assetto Corsa's mod 0.9.16, the stall watch (src/games/ac/mod_stall_logic.h), with its control: a frame whose section
// sleeps 300 ms is a stall line naming that section and its time; a section inside another counts in its own figure and
// once in the sum; with the key off nothing is timed and no line comes.
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "games/ac/mod_stall_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void stall_named() {
    StallWatch w;
    w.on = true;
    w.frame_start(1, stall_now_ms());
    {
        const StallScope outer(w, "the outer section");
        const StallScope inner(w, "test sleep");
        sleep_ms(300);
    }
    {
        const StallScope quick(w, "a quick one");
    }
    const std::string line = w.frame_start(2, stall_now_ms());
    const std::string quiet = w.frame_start(3, stall_now_ms());
    const std::string end = w.session_line(7);
    std::printf("    %s\n    %s\n", line.c_str(), end.c_str());
    const size_t at = line.find("then test sleep ");
    const size_t at2 = line.find("the largest, a section inside another counted in both: the outer section ");
    double inside = 0, took = 0, slept = 0;
    sscanf_s(line.c_str(), "ac stall: scene frame 1 took %lf ms", &took);
    const size_t in = line.find("inside the mod's own sections ");
    if (in != std::string::npos) sscanf_s(line.c_str() + in, "inside the mod's own sections %lf ms", &inside);
    if (at != std::string::npos) sscanf_s(line.c_str() + at, "then test sleep %lf ms", &slept);
    char what[400];
    std::snprintf(
        what, sizeof(what),
        "ac_stall gate sleep: the frame %.1f ms, inside %.1f ms (counted once), the section 'test sleep' %.1f "
        "ms, entries in the line, the next frame quiet, the session line names it -> %s",
        took, inside, slept,
        line.find("ac stall: scene frame 1 took ") == 0 && at != std::string::npos && at2 != std::string::npos &&
                slept >= 290 && took >= slept && inside >= slept && inside < 1.5 * slept &&
                line.find("timed section entries that frame: 3") != std::string::npos && quiet.empty() &&
                end.find("1 frames over 250 ms") != std::string::npos && end.find("test sleep 3") != std::string::npos
            ? "PASS"
            : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
}

void stall_off() {
    StallWatch w;
    w.frame_start(1, stall_now_ms());
    {
        const StallScope s(w, "test sleep");
        sleep_ms(300);
    }
    const std::string line = w.frame_start(2, stall_now_ms());
    char what[300];
    std::snprintf(what, sizeof(what),
                  "ac_stall gate sleep control: the key off: sections known %d, entries %u, line '%s' -> %s", w.n,
                  w.entries, line.c_str(), w.n == 0 && line.empty() ? "FAIL as it must (nothing timed)" : "CHECK");
    std::printf("    %s\n", what);
    check(w.n == 0 && line.empty(), what);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    stall_named();
    stall_off();
    return test_result();
}
