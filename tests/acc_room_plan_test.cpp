// Offline check of ACC's room (games/acc/room_plan.h) over the settings a player can pick: periphery 20-100% of the
// native eye, focus box 10-80%, focus density 100-400%, ACC's DLSS on (the room at most twice the eyes, the focus views
// drawn smaller past it and brought to size by Sim-QVFR's DLSS, at most 3x) and off (the room offered by the layer, at
// most four times the periphery). Each case: the planned room, the eyes cut to their size in the corner, the focus pair
// beside them as drawn; it must fit ACC's targets. Cases past both limits are listed (multi-view rendering can't keep
// the room there) and counted.
#include <cmath>
#include <cstdio>

#include "games/acc/room_plan.h"
#include "quad/views4_layout.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    const int nativeW = 2900, nativeH = 2800;  // a high-resolution headset's eye
    const double peripheries[] = {0.20, 0.25, 0.30, 0.40, 0.50, 0.70, 1.00};
    const double boxes[] = {0.10, 0.20, 0.25, 0.31, 0.40, 0.60, 0.80};
    const double densities[] = {1.00, 1.29, 1.50, 2.00, 2.50, 3.00, 4.00};
    int cases = 0, fitted = 0, shrunk = 0, beyond = 0, overTexture = 0;
    double worstLimit = 1;
    for (int dlss = 0; dlss < 2; ++dlss)
        for (const double p : peripheries)
            for (const double b : boxes)
                for (const double d : densities) {
                    ++cases;
                    const double focusFrac = b * d;  // each focus view's size, a fraction of the native eye
                    const double maxFactor = dlss ? 2.0 : 4.0;
                    const acc::RoomFactor plan = acc::plan_room_factor(p, p, focusFrac, focusFrac, maxFactor);
                    const int eyeW = static_cast<int>(std::lround(nativeW * p)), eyeH = static_cast<int>(std::lround(nativeH * p));
                    const int gap = 3;
                    // (the layer keeps ACC's double-wide image within the GPU's 16384 pixels: session.cpp)
                    const double factor = std::min(plan.factor, 16384.0 / (2.0 * eyeW + gap));
                    const double bufferW = std::floor((2.0 * eyeW + gap) * factor), bufferH = std::floor(eyeH * factor);
                    if (bufferW > 16384 || bufferH > 16384)
                        ++overTexture;
                    int fw = 4 * static_cast<int>(std::lround((nativeW * focusFrac - 2) / 4.0)) + 2;
                    int fh = static_cast<int>(std::lround(nativeH * focusFrac));
                    const int outW = fw, outH = fh;
                    const double s = acc::room_fit_scale(bufferW, bufferH, eyeW, gap + 16, fw, fh, 2);
                    if (s < 0.999) {
                        fw = 4 * static_cast<int>(std::floor((fw * s - 2) / 4.0)) + 2;
                        fh = static_cast<int>(std::floor(fh * s));
                    }
                    // past 3x (ACC's DLSS on: ours brings them up) or 1x (off) the shown size comes down with them
                    const int maxUp = dlss ? 3 : 1;
                    const int shownW = std::min(outW, maxUp * fw), shownH = std::min(outH, maxUp * fh);
                    const double limit = static_cast<double>(shownW) / outW;
                    if (limit < 0.999) {
                        ++beyond;
                        worstLimit = std::min(worstLimit, limit);
                    }
                    const bool fits = acc::room_x(eyeW, gap) + 2 * fw + 2 <= bufferW && fh <= bufferH && fw >= 16 && fh >= 16;
                    if (fits)
                        ++fitted;
                    else
                        std::printf("FAIL periphery %.0f%%, box %.0f%%, density %.0f%%, DLSS %s: pair %dx%d at x %d in %gx%g\n",
                                    p * 100, b * 100, d * 100, dlss ? "on" : "off", 2 * fw + 2, fh, acc::room_x(eyeW, gap),
                                    bufferW, bufferH);
                    (void)shownH;
                    shrunk += s < 0.999 ? 1 : 0;
                }
    std::printf("     %d cases: %d keep the room and multi-view rendering (%d with the focus views drawn smaller, %d of them "
                "with the focus density limited, down to %.0f%% of the chosen), %d with targets over 16384 px\n",
                cases, fitted, shrunk, beyond, worstLimit * 100, overTexture);
    check(fitted == cases, "every setting keeps the room (multi-view rendering)");
    check(overTexture == 0, "no targets over the GPU's 16384-pixel limit");
    // the room itself: no fixed 200% refusal
    const acc::RoomFactor big = acc::plan_room_factor(0.2, 0.2, 0.52, 0.52, 2.0);
    check(big.factor == 2.0 && big.capped, "a room past ACC's DLSS limit is capped, not dropped");
    // Live focus density (2026-11-28: ACC never followed it): the live layout an own-targets game gets carries the
    // focus size asked, below and above the launch's, for every preset; the room planned from it fits.
    {
        simqvfr::Views4Layout launch;
        launch.outer = 0.40;
        launch.focus = launch.focusHeight = 0.20 * 1.29;
        const struct { double density, box; } presets[] = {{2.0, 0.25}, {2.5, 0.40}, {1.5, 0.80}, {3.0, 0.30}, {4.0, 0.31}, {1.0, 0.10}};
        int followed = 0, roomed = 0;
        for (const auto& pr : presets) {
            const double f = pr.density * pr.box;
            const simqvfr::Views4Layout live = simqvfr::views4_live_own_focus(launch, 0.40, f, f);
            const bool same = std::fabs(live.focus - f) < 1e-9 && std::fabs(live.focusHeight - f) < 1e-9;
            followed += same ? 1 : 0;
            const acc::RoomFactor plan = acc::plan_room_factor(live.outer, live.outer, live.focus, live.focusHeight, 4.0);
            roomed += plan.factor > 1.0 ? 1 : 0;
            if (!same)
                std::printf("FAIL density %.0f%% x box %.0f%%: live focus %.3f, asked %.3f\n", pr.density * 100, pr.box * 100,
                            live.focus, f);
        }
        check(followed == 6, "the live layout carries the focus size asked (own-target focus views, ACC)");
        check(roomed == 6, "every live preset plans a room beside the eyes");
        // the one-size layout keeps the launch's (why ACC needs its own): a guard on the difference
        const simqvfr::Views4Layout oneSize = simqvfr::views4_live_one_size(launch, 0.40, 0.90, 0.90);
        check(std::fabs(oneSize.focus - 0.90) > 1e-6, "views4_live_one_size keeps the launch size (not ACC's live path)");
    }
    std::printf("%s\n", failures ? "RESULT: FAIL" : "RESULT: PASS");
    return failures ? 1 : 0;
}
