// Offline check of ACE's focus quality (games/ace/focus_quality.h): the focus views' DLSS mode changed live in four
// views. The player goes DLAA 100 -> 50 -> 67 -> 100, then moves the slider quickly through 50/58/67 and rests on 58.
// The share the frames carry follows only once it rests (kFocusModeSettleMs), the core draws at it (focus_drawn_size),
// and a stub upscaler, called each frame per eye with the drawn and the output size, makes a feature only when
// feature_sized says so: one per eye per settled change, none while the slider moves. Control: the old width/height
// test misses a mode change whose drawn size equals the old output size.
#include <cstdio>
#include <string>
#include <vector>

#include "engine/d3d12_multiview_logic.h"
#include "games/ace/focus_quality.h"
#include "test_util.h"

namespace {

struct Made {
    int eye;
    unsigned w, h, ow, oh;
};

// The frames from 0 to `endMs` every 10 ms: the asks at their times, the upscaler per eye each frame.
struct Run {
    std::vector<Made> made;
    std::vector<float> sentAt;  // the shares the frames carried, as they changed
};
Run run(const std::vector<std::pair<uint64_t, double>>& asks, uint64_t endMs, unsigned outW, unsigned outH,
        bool oldTest) {
    Run r;
    ace::FocusModeDebounce d;
    ace::FeatureSize have[2];
    size_t next = 0;
    r.sentAt.push_back(d.sent);
    for (uint64_t t = 0; t <= endMs; t += 10) {
        while (next < asks.size() && asks[next].first <= t) ace::focus_mode_ask(d, asks[next++].second, t);
        if (ace::focus_mode_step(d, t)) r.sentAt.push_back(d.sent);
        uint32_t w = 0, h = 0;
        simqvfr::mv12::focus_drawn_size(outW, outH, d.sent, w, h);
        for (int e = 0; e < 2; ++e) {
            const bool sized =
                oldTest ? have[e].w == w && have[e].h == h : ace::feature_sized(have[e], w, h, outW, outH);
            if (sized) continue;
            have[e] = {w, h, outW, outH};
            r.made.push_back({e, w, h, outW, outH});
        }
    }
    return r;
}

std::string sizes(const Run& r) {
    std::string t;
    for (const Made& m : r.made)
        if (m.eye == 0)
            t += (t.empty() ? "" : ", ") + std::to_string(m.w) + "x" + std::to_string(m.h) + "->" +
                 std::to_string(m.ow) + "x" + std::to_string(m.oh);
    return t;
}

void live_modes() {
    // 100 at 0, 50 at 1 s, 67 at 3 s, 100 at 5 s; then 50, 67, 58, 67, 50, 58 50 ms apart from 7 s (rests on 58).
    const std::vector<std::pair<uint64_t, double>> asks = {{0, 1.0},    {1000, 0.5},  {3000, 0.67}, {5000, 1.0},
                                                           {7000, 0.5}, {7050, 0.67}, {7100, 0.58}, {7150, 0.67},
                                                           {7200, 0.5}, {7250, 0.58}};
    const Run r = run(asks, 9000, 3282, 2634, false);
    const std::vector<Made> want = {{0, 3282, 2634, 3282, 2634}, {1, 3282, 2634, 3282, 2634},
                                    {0, 1640, 1316, 3282, 2634}, {1, 1640, 1316, 3282, 2634},
                                    {0, 2198, 1764, 3282, 2634}, {1, 2198, 1764, 3282, 2634},
                                    {0, 3282, 2634, 3282, 2634}, {1, 3282, 2634, 3282, 2634},
                                    {0, 1904, 1528, 3282, 2634}, {1, 1904, 1528, 3282, 2634}};
    bool same = r.made.size() == want.size();
    for (size_t i = 0; same && i < want.size(); ++i)
        same = r.made[i].eye == want[i].eye && r.made[i].w == want[i].w && r.made[i].h == want[i].h &&
               r.made[i].ow == want[i].ow && r.made[i].oh == want[i].oh;
    const std::vector<float> wantSent = {1.0f, 0.5f, 0.67f, 1.0f, 0.58f};
    const bool sentOk = r.sentAt == wantSent;
    std::printf(
        "ace gate focus-quality live modes: features made %zu (want 10: one per eye per settled change), eye 0's: %s; "
        "shares sent %zu (100 50 67 100 58: none of the slider's passing ones) -> %s\n",
        r.made.size(), sizes(r).c_str(), r.sentAt.size(), same && sentOk ? "PASS" : "CHECK (see the sizes)");
    check(same && sentOk,
          "focus quality: the mode sent once it rests; a feature per eye per settled change, its render and output "
          "sizes the core's; none while the slider moves");

    // Control: a focus size change with the mode (DLAA at a 1640 output, then 50% of 3282: drawn 1640 again). The
    // render size alone keeps the DLAA feature (its output 1640) for an output of 3282.
    ace::FeatureSize dlaa{1640, 1316, 1640, 1316};
    const bool newOk = !ace::feature_sized(dlaa, 1640, 1316, 3282, 2634);
    const bool oldKeeps = dlaa.w == 1640 && dlaa.h == 1316;
    std::printf("ace gate focus-quality live modes: DLAA 1640 then 50%% of 3282: made again=%d -> %s\n", newOk ? 1 : 0,
                newOk ? "PASS" : "CHECK");
    std::printf("ace gate focus-quality live modes control: the old width/height test, made again=%d -> %s\n",
                oldKeeps ? 0 : 1, oldKeeps ? "FAIL as it must" : "CHECK (the old test made it)");
    check(newOk && oldKeeps, "focus quality: the output size is part of the feature's test (the old test misses it)");
}

void debounce_rules() {
    ace::FocusModeDebounce d;
    ace::focus_mode_ask(d, 0, 0);  // (0: unchanged)
    const bool zero = d.pending == 1.0f;
    ace::focus_mode_ask(d, 0.3, 100);  // (clamped to 0.5)
    const bool early = !ace::focus_mode_step(d, 599), rested = ace::focus_mode_step(d, 600);
    const bool clamped = d.sent == 0.5f;
    ace::focus_mode_ask(d, 0.5, 700);  // (the same: nothing)
    const bool same = !ace::focus_mode_step(d, 2000);
    const bool pass = zero && early && rested && clamped && same;
    std::printf("ace gate focus-quality debounce: zero=%d early=%d rested=%d clamped=%d same=%d -> %s\n", zero, early,
                rested, clamped, same, pass ? "PASS" : "CHECK");
    check(pass, "focus quality debounce: 0 unchanged, held 500 ms, clamped 0.5..1, a repeat nothing");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    live_modes();
    debounce_rules();
    return test_result();
}
