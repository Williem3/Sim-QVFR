// Offline check of ACC's layout-keyed scan ([experiment] acc_rt_layout_ops, 2026-12-02 accfg11): a parameter buffer
// scanned again from its last scan for the same eye, size, value map, cut state and box, running again only the scan's
// steps near the floats that changed, against the full scan every frame: buffers of the value map's values at fixed
// floats and floats that change every frame (a car's transform), the gaze moving, now and then the layout moving (the
// contents shifted, the buffer refilled whole). Every float's bits, the screen rules and the count changed must be the
// full scan's; the entry must be used (hits) and must give up where the layout moved (failures, then the full scan).
#include <cstdint>
#include <cstdio>

#include "games/acc/api_focus.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    struct Case {
        const char* name;
        acc::ApiFocusTestGeometry g;
    };
    // The geometries of acc_scan_prefilter_test
    Case cases[6];
    cases[0].name = "outside the cut, 40% eyes";
    cases[0].g = {2076, 1668, 2076, 4300, 1730, 1454, 1168, false};
    cases[1].name = "outside the cut, room 200%";
    cases[1].g = {1557, 1250, 1557, 6232, 2500, 2594, 2083, false};
    cases[2].name = "outside the cut, the eyes filling their targets";
    cases[2].g = {2076, 834, 2076, 4152, 834, 1454, 1167, false};
    cases[3].name = "the cut, 60%";
    cases[3].g = {2076, 1668, 2078, 4156, 1672, 1246, 1001, true};
    cases[4].name = "the cut, 40%";
    cases[4].g = {2594, 2083, 2596, 5192, 2088, 1038, 833, true};
    cases[5].name = "the cut, the eyes filling their targets";
    cases[5].g = {2076, 834, 2076, 4152, 834, 1246, 500, true};
    uint64_t hits = 0, fails = 0, rerun = 0, floats = 0, frames = 0, fastHits = 0;
    double msFull = 0, msLayout = 0, hitMs4 = 0, hitMs5 = 0;
    for (const Case& c : cases) {
        for (unsigned seed = 1; seed <= 3; ++seed) {
            acc::ApiFocusScanCheck r;
            const bool ok = acc::api_focus_test_scan_check(c.g, seed, 0, r, 400);
            char line[512];
            std::snprintf(line, sizeof(line),
                          "%s, seed %u: %llu frames, %llu from the layout entry (%.1f%% of their floats run again), %llu "
                          "gave up (the full scan): %llu differ from the full scan%s%s",
                          c.name, seed, static_cast<unsigned long long>(r.layoutFrames),
                          static_cast<unsigned long long>(r.layoutHits),
                          r.layoutFloats ? 100.0 * static_cast<double>(r.layoutRerun) / static_cast<double>(r.layoutFloats) : 0.0,
                          static_cast<unsigned long long>(r.layoutFails),
                          static_cast<unsigned long long>(r.layoutMismatches), r.first.empty() ? "" : ": ", r.first.c_str());
            check(ok && r.layoutMismatches == 0 && r.layoutHits > 0 && r.layoutFails > 0, line);
            check(r.layoutFastMismatches == 0 && r.layoutFastHits > 0, "  acc_rt_layout_fast: the same output as the full scan");
            {  // acccpu3: focus_cb's own scan stage, asked first with a stale scratch: held, and gave up (hit then fail)
                char stage[200];
                std::snprintf(stage, sizeof(stage),
                              "  scan_stage (the live code): %llu asked first and held, %llu asked first and gave up: %llu "
                              "differ from the full scan", static_cast<unsigned long long>(r.stageFirstHits),
                              static_cast<unsigned long long>(r.stageFirstFails), static_cast<unsigned long long>(r.stageMismatches));
                check(r.stageMismatches == 0 && r.stageFirstHits > 0 && r.stageFirstFails > 0, stage);
            }
            fastHits += r.layoutFastHits;
            hitMs4 += r.layoutHitMsRound4;
            hitMs5 += r.layoutHitMsRound5;
            hits += r.layoutHits;
            fails += r.layoutFails;
            rerun += r.layoutRerun;
            floats += r.layoutFloats;
            frames += r.layoutFrames;
            msFull += r.layoutMsFull;
            msLayout += r.layoutMsLayout;
        }
    }
    std::printf("in all: %llu scans from the layout entry, %.1f%% of their floats run again; %llu gave up\n",
                static_cast<unsigned long long>(hits), floats ? 100.0 * static_cast<double>(rerun) / static_cast<double>(floats) : 0.0,
                static_cast<unsigned long long>(fails));
    std::printf("timing: %llu frames, the full scan %.3f ms (%.2f us each), the layout path %.3f ms (%.2f us each, its "
                "full scans included)\n", static_cast<unsigned long long>(frames), msFull,
                frames ? msFull * 1000 / static_cast<double>(frames) : 0.0, msLayout,
                frames ? msLayout * 1000 / static_cast<double>(frames) : 0.0);
    std::printf("acc_rt_layout_fast: a layout hit %.2f us round 4's way (key hash, scratch copy, word-by-word compare), "
                "%.2f us round 5's (%llu hits)\n", fastHits ? hitMs4 * 1000 / static_cast<double>(fastHits) : 0.0,
                fastHits ? hitMs5 * 1000 / static_cast<double>(fastHits) : 0.0, static_cast<unsigned long long>(fastHits));
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
