// The log's cap per kind of message (src/log.cpp): past the kind's limit a flood of one message, its numbers changing,
// is cut to 2 lines a second with one line saying so, while a line that comes once a second goes on for a simulated 3
// hours; the totals are said again at log_async(false); the cost of a kind's lookup, reported. Control: the cap off.
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <string>

#include "log.h"
#include "test_util.h"

namespace simqvfr {
void log_kind_cap_for_tests(bool on, uint64_t limitBytes);  // (log.cpp)
uint32_t log_kind_lookups_for_tests(const char* message, int times);
void log_kind_second_for_tests(uint64_t second);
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
    // The debug level's limit (256 MB): the 3 hours below write about 36 MB, over the info level's 32 MB, which would end
    // the log itself (the cap is the same at both levels).
    SetEnvironmentVariableW(L"SIM_QVFR_LOG_LEVEL", L"debug");
    logf("log_cap_test: begins");  // (the log opened first: a large one left by an earlier run is moved aside then)
    const size_t before = read_text(log_file()).size();  // (ctest's log may hold an earlier run's lines)
    // A simulated 3 hours (the cap's clock set a second at a time), the kind's limit 256 KB here (2 MB in a game): each
    // second a line of about 800 bytes that comes once a second, and a flood of 35 lines of about 900 bytes (AC EVO's
    // start 18), with numbers that change (decimal, 0x... and long hex) so each is one kind only by its masked text.
    log_kind_cap_for_tests(true, 256 << 10);
    const std::string once(740, 'o'), flood(840, 'x');
    constexpr int kSeconds = 3 * 3600, kFlood = 35;
    for (int sec = 1; sec <= kSeconds; ++sec) {
        log_kind_second_for_tests((uint64_t)sec);
        logf("framegen paced d3d12: frame trace, %d frames: %s", 30 + sec % 7, once.c_str());
        if (sec % 5 == 0)  // (one line a view, four at once every 5 seconds: one masked kind)
            for (int view = 0; view < 4; ++view)
                logf("d3d12 multiview: view %d drawn %d times: %s", view, sec * 3 + view, once.c_str());
        for (int i = 0; i < kFlood; ++i)
            logf("vectors: ace object motion %d at 0x%08X, %016llX %s", i, sec * 16, (unsigned long long)sec * 977,
                 flood.c_str());
    }
    log_kind_second_for_tests(0);
    for (int i = 0; i < 20; ++i) logf("a short kind %d", i);
    log_async(true);
    log_async(false);  // (the totals said again)
    const std::string log = read_text(log_file()).substr(before);
    const int onceLines = count_of(log, "framegen paced d3d12: frame trace, "),
              floodLines = count_of(log, "vectors: ace object motion"),
              said = count_of(log, "log: messages like 'vectors: ace object motion"),
              shorts = count_of(log, "a short kind"), views = count_of(log, "d3d12 multiview: view ");
    const double floodMb = (double)floodLines * 900 / (1 << 20), hours = kSeconds / 3600.0;
    gate("rate",
         onceLines == kSeconds && views == 4 * (kSeconds / 5) && floodLines > 1000 &&
             floodLines <= 1000 + 300 + 2 * kSeconds && said == 2 && shorts == 20 &&
             log.find("cut to at most 120 a minute") != std::string::npos,
         "a simulated " + std::to_string((int)hours) + " h: four views' lines every 5 s " + std::to_string(views) +
             " of " + std::to_string(4 * (kSeconds / 5)) + ", the once-a-second line " + std::to_string(onceLines) +
             " of " + std::to_string(kSeconds) + "; the flood (35 a second) " + std::to_string(floodLines) + " of " +
             std::to_string(kFlood * kSeconds) + " lines written, about " + std::to_string(floodMb).substr(0, 5) +
             " MB (" + std::to_string(floodMb / hours).substr(0, 5) +
             " MB an hour at most after its first bytes); said " + std::to_string(said) + "; a short kind " +
             std::to_string(shorts) + " of 20");

    // The cost of a kind's lookup (masking, its hash and the table), per line: reported, not judged (a busy machine).
    const std::string message = "framegen paced d3d12: the game: held to its pace 0.00 / 0.00 ms, held in begin 9.50";
    const auto from = std::chrono::steady_clock::now();
    const uint32_t found = log_kind_lookups_for_tests(message.c_str(), 1'000'000);
    const double ns =
        (double)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count() /
        1e6;
    gate("cost", found == 1'000'000, "a kind's lookup " + std::to_string(ns).substr(0, 5) + " ns a line");

    // Control: the cap off, another flood all written.
    log_kind_cap_for_tests(false, 0);
    const size_t controlFrom = read_text(log_file()).size();
    for (int i = 0; i < 4000; ++i) logf("another flood %d %s", i, flood.c_str());
    const int all = count_of(read_text(log_file()).substr(controlFrom), "another flood");
    control("rate", all == 4000, "the cap off: a flood's lines written " + std::to_string(all) + " of 4000");
    return test_result();
}
