// Offline check of "Sim-QVFR is off" (games/qvfr_off.h): the first report wins and queues one notice, later reports
// from any thread only log, the notice is taken once, and [experiment] qvfr_off_test's start and timed switches.
#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

#include "games/qvfr_off.h"

using namespace simqvfr::games;

namespace {

int failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", what, ok ? "ok" : "WRONG");
    failures += !ok;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // Nothing reported: no notice.
    qvfr_off_reset_for_tests();
    QvfrOffNotice n;
    expect(!qvfr_off_reported(), "fresh: nothing reported");
    expect(!qvfr_off_take_notice(&n), "fresh: no notice");

    // The first report wins; the second only logs; the notice once, with the first's reason and detail.
    expect(qvfr_off(QvfrOffReason::Rendering, "no eye pass"), "first report is the first");
    expect(!qvfr_off(QvfrOffReason::GameBuild, "exe hash"), "second report is not");
    expect(qvfr_off_reported(), "reported");
    expect(qvfr_off_take_notice(&n), "notice taken");
    expect(n.reason == QvfrOffReason::Rendering && n.detail == "no eye pass" && !n.forced, "notice is the first report's");
    expect(!qvfr_off_take_notice(&n), "notice only once");
    expect(!qvfr_off(QvfrOffReason::Rendering, "again"), "a report after the notice: no second notice");
    expect(!qvfr_off_take_notice(&n), "still no second notice");

    // A null or empty detail.
    qvfr_off_reset_for_tests();
    expect(qvfr_off(QvfrOffReason::GameBuild, nullptr), "null detail reported");
    expect(qvfr_off_take_notice(&n) && n.detail == "no detail", "null detail named");

    // Many threads at once: exactly one first report and one notice.
    for (int round = 0; round < 20; ++round) {
        qvfr_off_reset_for_tests();
        std::atomic<int> firsts{0}, notices{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t)
            threads.emplace_back([&] {
                if (qvfr_off(QvfrOffReason::Rendering, "race"))
                    ++firsts;
                QvfrOffNotice local;
                if (qvfr_off_take_notice(&local))
                    ++notices;
            });
        for (std::thread& t : threads)
            t.join();
        QvfrOffNotice late;
        if (qvfr_off_take_notice(&late))
            ++notices;
        if (firsts != 1 || notices != 1) {
            std::printf("race round %d: %d firsts, %d notices\n", round, firsts.load(), notices.load());
            expect(false, "race: one first report, one notice");
            break;
        }
    }
    expect(true, "race: one first report and one notice in 20 rounds");

    // Reasons from the mod ABI's numbers.
    expect(qvfr_off_reason_from(0) == QvfrOffReason::GameBuild, "abi 0: game build");
    expect(qvfr_off_reason_from(1) == QvfrOffReason::Rendering, "abi 1: rendering");
    expect(qvfr_off_reason_from(77) == QvfrOffReason::GameBuild, "abi unknown: game build");

    // The test switch off: never due, never at the start.
    qvfr_off_reset_for_tests();
    expect(!qvfr_off_test_start() && !qvfr_off_test_due(), "switch off: nothing forced");

    // qvfr_off_test=1: the start refuses, the timed one doesn't fire; its report says forced.
    qvfr_off_reset_for_tests();
    qvfr_off_test_set_for_tests(1);
    expect(qvfr_off_test_start(), "=1: start refused");
    expect(!qvfr_off_test_due(), "=1: not timed");
    qvfr_off(QvfrOffReason::GameBuild, "forced");
    expect(qvfr_off_take_notice(&n) && n.forced, "=1: the notice says forced");

    // qvfr_off_test=5: the clock starts at the first gate, not due before 5 s, due after (and stays due).
    qvfr_off_reset_for_tests();
    qvfr_off_test_set_for_tests(5);
    expect(!qvfr_off_test_start(), "=5: start not refused");
    expect(!qvfr_off_test_due(), "=5: first gate starts the clock");
    expect(!qvfr_off_test_due(), "=5: not yet due");
    qvfr_off_reset_for_tests();
    qvfr_off_test_set_for_tests(5, 6000);  // its clock started 6 s ago
    expect(qvfr_off_test_due(), "=5 after 6 s: due");
    expect(qvfr_off_test_due(), "=5: stays due");
    qvfr_off(QvfrOffReason::Rendering, "forced");
    expect(qvfr_off_take_notice(&n) && n.forced, "=5: the notice says forced");

    qvfr_off_reset_for_tests();
    std::printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
