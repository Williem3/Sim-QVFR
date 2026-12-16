// Offline check of the report pictures' helpers (quad/report_images.h): which frames, the shrink factor, the byte
// budget, and the box filter with its channel order.
#include "quad/report_images.h"
#include "test_util.h"

int SIM_QVFR_TEST_MAIN() {
    using namespace simqvfr::report_images;
    check(due(600) && due(1800) && due(3600), "frames 600, 1800 and 3600 are saved");
    check(!due(0) && !due(599) && !due(601) && !due(7200), "no other frame is");

    check(shrink_factor(640, 640) == 1, "640 wide: as it is");
    check(shrink_factor(641, 640) == 2, "641 wide: halved");
    check(shrink_factor(2448, 640) == 4, "a 2448-wide eye: a quarter (612)");
    check(shrink_factor(100, 0) == 1, "no limit: as it is");

    check(fits(0, kReportImageBytes), "a picture of the whole budget fits an empty one");
    check(!fits(1, kReportImageBytes), "one byte over: doesn't fit");
    check(fits(3ull << 20, 1ull << 20) && !fits((3ull << 20) + 1, 1ull << 20), "the budget's edge");
    check(!fits(0, kReportImageBytes + 1), "a picture larger than the budget never fits");
    check(!fits(kReportImageBytes + 5, 1), "past the budget: nothing more fits");

    // 4x2 RGBA, rows 20 bytes apart (padding), shrunk by 2: two pixels, each the average of a 2x2 block.
    const uint8_t rgba[2][20] = {
        {10, 20, 30, 0, 30, 40, 50, 0, 100, 0, 0, 0, 200, 0, 0, 0, 9, 9, 9, 9},
        {10, 20, 30, 0, 30, 40, 50, 0, 100, 0, 0, 0, 200, 0, 0, 0, 9, 9, 9, 9},
    };
    unsigned w = 0, h = 0;
    std::vector<uint8_t> out = shrink_bgra(&rgba[0][0], 4, 2, 20, 2, true, w, h);
    check(w == 2 && h == 1 && out.size() == 8, "4x2 shrunk by 2 is 2x1");
    check(out.size() == 8 && out[0] == 40 && out[1] == 30 && out[2] == 20 && out[3] == 255,
          "RGBA source: the first block averaged, written B, G, R, opaque");
    check(out.size() == 8 && out[4] == 0 && out[5] == 0 && out[6] == 150,
          "the second block: red 150 in BGRA's third byte");
    out = shrink_bgra(&rgba[0][0], 4, 2, 20, 1, false, w, h);
    check(w == 4 && h == 2 && out.size() == 32 && out[0] == 10 && out[2] == 30 && out[3] == 255,
          "BGRA source, factor 1: copied as it is, opaque");
    out = shrink_bgra(&rgba[0][0], 3, 2, 20, 2, false, w, h);
    check(w == 1 && h == 1, "an odd width drops the partial block");
    return test_result();
}
