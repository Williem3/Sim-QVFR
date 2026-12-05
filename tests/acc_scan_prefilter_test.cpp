// Offline check of ACC's prefiltered full scan ([experiment] acc_rt_scan_prefilter, 2026-12-02 accfg9): focus_cb's
// float-by-float scan of a parameter buffer, with each value set tested only where the value map's magnitude buckets
// say a float may match it, against the scan as it was (every set tested at every float), on random buffers made from
// real value maps (ACC's geometries outside the cut, in the cut, ACC's room at 200%): every float's bits, the screen
// rules found and the counts must be the same. The plain buffers' scans are timed both ways.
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
    Case cases[6];
    // Outside the cut: the eyes at 40% of a 5190 x 4170 launch, the focus views at 28% x 2 density in their twins
    cases[0].name = "outside the cut, 40% eyes";
    cases[0].g = {2076, 1668, 2076, 4300, 1730, 1454, 1168, false};
    // ACC's room at 200% (the eye's H half the targets' BH: values standing for two)
    cases[1].name = "outside the cut, room 200%";
    cases[1].g = {1557, 1250, 1557, 6232, 2500, 2594, 2083, false};
    cases[2].name = "outside the cut, the eyes filling their targets";
    cases[2].g = {2076, 834, 2076, 4152, 834, 1454, 1167, false};
    // The cut: ACC's Views at the launch size, the cut's size in the same targets
    cases[3].name = "the cut, 60%";
    cases[3].g = {2076, 1668, 2078, 4156, 1672, 1246, 1001, true};
    cases[4].name = "the cut, 40%";
    cases[4].g = {2594, 2083, 2596, 5192, 2088, 1038, 833, true};
    cases[5].name = "the cut, the eyes filling their targets";
    cases[5].g = {2076, 834, 2076, 4152, 834, 1246, 500, true};
    double off = 0, on = 0;
    uint64_t plainFloats = 0;
    for (const Case& c : cases) {
        for (unsigned seed = 1; seed <= 3; ++seed) {
            acc::ApiFocusScanCheck r;
            const bool ok = acc::api_focus_test_scan_check(c.g, seed, 3000, r);
            char line[512];
            std::snprintf(line, sizeof(line),
                          "%s, seed %u: %llu scans of %llu floats (%llu rewritten, %llu let through the prefilter), "
                          "%llu plain floats (%llu rewritten, %.1f%% let through): %llu differ%s%s [map: %zu values, %zu "
                          "pairs, %zu target values]",
                          c.name, seed, static_cast<unsigned long long>(r.buffers), static_cast<unsigned long long>(r.floats),
                          static_cast<unsigned long long>(r.changed), static_cast<unsigned long long>(r.tested),
                          static_cast<unsigned long long>(r.plainFloats), static_cast<unsigned long long>(r.plainChanged),
                          r.plainFloats ? 100.0 * static_cast<double>(r.plainTested) / static_cast<double>(r.plainFloats) : 0.0,
                          static_cast<unsigned long long>(r.mismatches), r.first.empty() ? "" : ": ", r.first.c_str(),
                          r.entries, r.pairSets, r.bufferValues);
            check(ok && r.changed > 0 && r.buffers > 0, line);
            // the cut: acc_cut_uv_rewrite's eye rectangles found, the same with the prefilter (bits and count)
            if (c.g.cut) {
                std::snprintf(line, sizeof(line), "%s, seed %u: %llu eye rectangles rewritten (acc_cut_uv_rewrite), the "
                              "same with the prefilter", c.name, seed, static_cast<unsigned long long>(r.cutUvRects));
                check(ok && r.cutUvRects > 0, line);
            }
            off += r.plainMsOff;
            on += r.plainMsOn;
            plainFloats += r.plainFloats;
        }
    }
    std::printf("timing: plain buffers' scans %.3f ms without the prefilter, %.3f ms with it (%.2f vs %.2f ns a float, "
                "%.1fx)\n", off, on, off * 1e6 / static_cast<double>(plainFloats), on * 1e6 / static_cast<double>(plainFloats),
                on > 0 ? off / on : 0.0);
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
