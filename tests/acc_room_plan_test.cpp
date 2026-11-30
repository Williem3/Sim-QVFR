// Offline check of ACC's room (games/acc/room_plan.h) over the settings a player can pick: periphery 20-100% of the
// native eye, focus box 10-80%, focus density 100-400%, ACC's DLSS on (the room at most twice the eyes, the focus views
// drawn smaller past it and brought to size by Sim-QVFR's DLSS, at most 3x) and off (the room offered by the layer, at
// most four times the periphery). Each case: the planned room, the eyes cut to their size in the corner, the focus pair
// beside them as drawn; it must fit ACC's targets. Cases past both limits are listed (multi-view rendering can't keep
// the room there) and counted.
#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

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
        int followed = 0, roomed = 0, peripheryKept = 0;
        for (const auto& pr : presets) {
            const double f = pr.density * pr.box;
            const simqvfr::Views4Layout live = simqvfr::views4_live_own_focus(launch, 0.40, f, f);
            const bool same = std::fabs(live.focus - f) < 1e-9 && std::fabs(live.focusHeight - f) < 1e-9;
            followed += same ? 1 : 0;
            // the periphery the adapter reads back from it (adapter.cpp apply_live_layout): as asked, whatever the focus
            const double liveOuter = 2 * live.width[0] * live.layer_width();
            peripheryKept += std::fabs(liveOuter - 0.40) < 1e-6 ? 1 : 0;
            if (std::fabs(liveOuter - 0.40) >= 1e-6)
                std::printf("FAIL density %.0f%% x box %.0f%%: the periphery read back %.4f, asked 0.40\n", pr.density * 100,
                            pr.box * 100, liveOuter);
            const acc::RoomFactor plan = acc::plan_room_factor(live.outer, live.outer, live.focus, live.focusHeight, 4.0);
            roomed += plan.factor > 1.0 ? 1 : 0;
            if (!same)
                std::printf("FAIL density %.0f%% x box %.0f%%: live focus %.3f, asked %.3f\n", pr.density * 100, pr.box * 100,
                            live.focus, f);
        }
        check(followed == 6, "the live layout carries the focus size asked (own-target focus views, ACC)");
        check(roomed == 6, "every live preset plans a room beside the eyes");
        check(peripheryKept == 6, "every live preset keeps the periphery the adapter reads back (40% asked: 40%)");
        // the one-size layout keeps the launch's (why ACC needs its own): a guard on the difference
        const simqvfr::Views4Layout oneSize = simqvfr::views4_live_one_size(launch, 0.40, 0.90, 0.90);
        check(std::fabs(oneSize.focus - 0.90) > 1e-6, "views4_live_one_size keeps the launch size (not ACC's live path)");
    }
    // Live steps as the runs made them (2026-11-28, a 5190x4168 eye, ACC's DLSS on, our DLSS at 77%, launch 30% periphery,
    // 300% density, a 20% box): every step at or below the launch keeps the twins (nothing made again: the hitch), at the
    // density asked (not limited), drawn at one scale both ways. Past the twins (above the launch) is the only remake.
    {
        const int eyeNativeW = 5190, eyeNativeH = 4168;
        struct Step {
            double periphery, density, boxX, boxY;
        };
        const auto plan = [&](const Step& st, const acc::FocusSizing* cap) {
            acc::FocusSizingIn in;
            in.outW = acc::round_4n2(eyeNativeW * st.boxX * st.density);
            in.outH = static_cast<int>(eyeNativeH * st.boxY * st.density);
            in.focusScale = 77;
            in.room = true;
            in.bufferW = 6232;  // ACC's targets: made at launch (200% of 30%), kept
            in.bufferH = 2500;
            in.eyeOut = static_cast<int>(std::lround(eyeNativeW * st.periphery));
            in.eyeGap = 2;
            in.hzbW = in.hzbH = 2048;
            in.roomMaxW = 4 * ((6232 - acc::room_x(in.eyeOut, 2) - 2) / 2 / 4) - 2;  // as room_fits measures it
            in.roomMaxH = 2500;
            if (cap) {
                in.capW = cap->focusW;
                in.capH = cap->focusH;
                in.capOutW = cap->outW;
                in.capOutH = cap->outH;
            }
            in.upscaler = true;
            return acc::plan_focus_size(in);
        };
        std::vector<std::pair<const char*, std::vector<Step>>> runs;
        std::vector<Step> a, bw, bh, per, mixed;
        for (int d = 300; d >= 100; d -= 5)
            a.push_back({0.30, d / 100.0, 0.20, 0.20});
        for (int d = 105; d <= 300; d += 5)
            a.push_back({0.30, d / 100.0, 0.20, 0.20});
        for (int x = 20; x >= 13; --x)
            bw.push_back({0.30, 3.0, x / 100.0, 0.20});
        for (int x = 14; x <= 20; ++x)
            bw.push_back({0.30, 3.0, x / 100.0, 0.20});
        for (int y = 20; y >= 13; --y)
            bh.push_back({0.30, 3.0, 0.20, y / 100.0});
        for (int y = 14; y <= 20; ++y)
            bh.push_back({0.30, 3.0, 0.20, y / 100.0});
        for (int q = 30; q >= 10; q -= 5)
            per.push_back({q / 100.0, 3.0, 0.20, 0.20});
        for (int q = 15; q <= 30; q += 5)
            per.push_back({q / 100.0, 3.0, 0.20, 0.20});
        for (int d = 300; d >= 185; d -= 5)
            mixed.push_back({0.30, d / 100.0, 0.20, 0.20});
        for (int x = 19; x >= 16; --x)
            mixed.push_back({0.30, 1.85, x / 100.0, 0.20});
        for (int y = 19; y >= 15; --y)
            mixed.push_back({0.30, 1.85, 0.16, y / 100.0});
        mixed.push_back({0.25, 1.85, 0.16, 0.15});
        mixed.push_back({0.25, 2.50, 0.16, 0.15});
        mixed.push_back({0.25, 2.50, 0.20, 0.20});
        mixed.push_back({0.30, 3.00, 0.20, 0.20});
        runs.push_back({"density 300% -> 100% -> 300%", a});
        runs.push_back({"box width 20% -> 13% -> 20%", bw});
        runs.push_back({"box height 20% -> 13% -> 20%", bh});
        runs.push_back({"periphery 30% -> 10% -> 30%", per});
        runs.push_back({"mixed (density, box, periphery, back)", mixed});
        for (const auto& [name, steps] : runs) {
            acc::FocusSizing cap = plan({0.30, 3.0, 0.20, 0.20}, nullptr);  // the launch: the twins made for it
            int remakes = 0, limited = 0, skewed = 0, n = 0;
            double worstSkew = 0;
            for (const Step& st : steps) {
                const acc::FocusSizing z = plan(st, &cap);
                ++n;
                if (!z.withinCapacity) {
                    ++remakes;
                    cap = z;
                    std::printf("     %s: made again at periphery %.0f%% density %.0f%% box %.0f%% x %.0f%%: drawn %dx%d shown "
                                "%dx%d (twins %dx%d / %dx%d)\n", name, st.periphery * 100, st.density * 100, st.boxX * 100,
                                st.boxY * 100, z.focusW, z.focusH, z.outW, z.outH, cap.focusW, cap.focusH, cap.outW, cap.outH);
                }
                limited += z.densityLimited ? 1 : 0;
                const double skew = std::fabs(static_cast<double>(z.focusW) / z.outW - static_cast<double>(z.focusH) / z.outH);
                worstSkew = std::max(worstSkew, skew);
                skewed += skew > 0.01 ? 1 : 0;
            }
            char line[300];
            std::snprintf(line, sizeof(line), "live steps, %s: %d steps, %d made everything again (0), %d with the density "
                          "limited (0), %d drawn at two scales (0; worst %.4f)", name, n, remakes, limited, skewed, worstSkew);
            check(remakes == 0 && limited == 0 && skewed == 0, line);
        }
        // Past the launch (a bigger box or density than the twins were made for): made again, once
        acc::FocusSizing cap = plan({0.30, 3.0, 0.20, 0.20}, nullptr);
        const acc::FocusSizing up = plan({0.30, 3.0, 0.25, 0.20}, &cap);
        check(!up.withinCapacity, "a box past the launch's: made again (the twins grow)");
    }
    {  // The glass's last-frame colour rule in the cut (2026-11-28: frosted focus glass below the launch periphery). The
       // run's own values: ACC's View 3114 wide, its output 1557; at the cut's 100% (the launch periphery) the map gave
       // 0.12492 -0.5 0.12492 0.5 and the glass was right; at any lower periphery the rule must stay that (the output
       // doesn't shrink with the cut), where the cut's map took it to the cut's width (0.0627 at 50%).
        const float src[4] = {0.249840f, -0.5f, 0.249840f, 0.5f};
        float rule[4];
        acc::cut_prev_screen_rule(src, 1557, 3114, rule);
        const bool same = std::fabs(rule[0] - 0.12492f) < 1e-5f && rule[1] == -0.5f && std::fabs(rule[2] - 0.12492f) < 1e-5f &&
                          rule[3] == 0.5f;
        char line[200];
        std::snprintf(line, sizeof(line), "the cut's last-frame colour rule: %.5f %.2f %.5f %.2f at every periphery (the "
                      "launch periphery's, where the glass was right)", rule[0], rule[1], rule[2], rule[3]);
        check(same, line);
    }
    std::printf("%s\n", failures ? "RESULT: FAIL" : "RESULT: PASS");
    return failures ? 1 : 0;
}
