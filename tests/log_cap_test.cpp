// The log's cap per kind of message (src/log.cpp): a flood of one message, its numbers changing, stops past the kind's
// limit with one line saying so; other kinds interleaved go on; a kind's first lines are never stopped; the totals are
// said again at log_async(false); the cost of a kind's lookup per line. Control: the cap off, the flood all written.
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <string>

#include "log.h"
#include "test_util.h"

namespace simqvfr {
void log_kind_cap_for_tests(bool on, uint64_t limitBytes);  // (log.cpp)
uint32_t log_kind_lookups_for_tests(const char* message, int times);
}  // namespace simqvfr

namespace {

void gate(const char* rung, bool ok, const std::string& values) {
    std::printf("log_cap gate %s: %s -> %s\n", rung, values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, rung);
}
void control(const char* rung, bool failed, const std::string& values) {
    std::printf("log_cap gate %s control: %s -> %s\n", rung, values.c_str(),
                failed ? "FAIL as it must" : "PASSED (CHECK: the check can't fail)");
    check(failed, (std::string(rung) + " control").c_str());
}

int count_of(const std::string& text, const std::string& what) {
    int n = 0;
    for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; at += what.size()) ++n;
    return n;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    using namespace simqvfr;
    // The kind's limit 256 KB here (2 MB in a game): a flood of 4000 lines of about 200 bytes (800 KB), each with other
    // numbers, between them a line of another kind every tenth.
    log_kind_cap_for_tests(true, 256 << 10);
    const size_t before = read_text(log_file()).size();  // (ctest's log may hold an earlier run's lines)
    const std::string pad(150, 'x');
    for (int i = 0; i < 4000; ++i) {
        logf("vectors: ace object motion %d of %d, slot %d %s", i, 4000, i % 7, pad.c_str());
        if (i % 10 == 0)
            logf("framegen paced d3d12: frame trace, %d frames: wait return to begin call %d ms", i, i % 30);
    }
    for (int i = 0; i < 20; ++i) logf("a short kind %d", i);  // (its first lines: never stopped)
    log_async(true);
    log_async(false);  // (the totals said again)
    const std::string log = read_text(log_file()).substr(before);
    const int flood = count_of(log, "vectors: ace object motion"),
              others = count_of(log, "framegen paced d3d12: frame trace, "),
              said = count_of(log, "log: messages like 'vectors: ace object motion"),
              shorts = count_of(log, "a short kind");
    gate("flood_stopped",
         flood > 1000 && flood < 3000 && said == 2 && others == 400 && shorts == 20 &&
             log.find("stopped after") != std::string::npos && log.find("dropped") != std::string::npos,
         "the flood's lines written " + std::to_string(flood) +
             " of 4000 (the limit 256 KB, the first 1000 never), said " + std::to_string(said) +
             " (stopped, then the totals); the other kind's " + std::to_string(others) + " of 400, a short kind's " +
             std::to_string(shorts) + " of 20");

    // The cost: a kind's lookup (its hash over 48 characters and the table), per line.
    const std::string message = "framegen paced d3d12: the game: held to its pace 0.00 / 0.00 ms, held in begin 9.50";
    const auto from = std::chrono::steady_clock::now();
    const uint32_t found = log_kind_lookups_for_tests(message.c_str(), 1'000'000);
    const double ns =
        (double)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count() /
        1e6;
    gate("cost", found == 1'000'000 && ns < 200, "a kind's lookup " + std::to_string(ns).substr(0, 5) + " ns a line");

    // Control: the cap off, another flood all written.
    log_kind_cap_for_tests(false, 0);
    const size_t controlFrom = read_text(log_file()).size();
    for (int i = 0; i < 4000; ++i) logf("another flood %d %s", i, pad.c_str());
    const int all = count_of(read_text(log_file()).substr(controlFrom), "another flood");
    control("flood_stopped", all == 4000, "the cap off: the flood's lines written " + std::to_string(all) + " of 4000");
    return test_result();
}
