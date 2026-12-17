// Assetto Corsa's mod 0.9.13, the look probe's pure parts (src/games/ac/mod_look_logic.h): a final's numbers on a known
// picture (its luminance, percentiles, clipped and crushed shares, saturation, by thirds), a scene's linear numbers and
// the whole target split at the eye's part, the flicker measure (a still series, one alternating between two levels, a
// drift), the stillness rule, the spreads and the gate's lines with their control.
#include <cmath>
#include <string>
#include <vector>

#include "games/ac/mod_look_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

void set(std::vector<float>& g, uint32_t gw, uint32_t x, uint32_t y, float r, float gr, float b) {
    float* c = g.data() + (static_cast<size_t>(y) * gw + x) * 4;
    c[0] = r, c[1] = gr, c[2] = b, c[3] = 1;
}

void picture() {
    // 10 x 6 points: the top two rows white (clipped), the middle two mid grey, the bottom two black (crushed); one red
    // point in the middle rows (saturation 1).
    const uint32_t gw = 10, gh = 6;
    std::vector<float> g(gw * gh * 4);
    for (uint32_t y = 0; y < gh; ++y)
        for (uint32_t x = 0; x < gw; ++x) {
            const float v = y < 2 ? 1.0f : y < 4 ? 0.5f : 0.0f;
            set(g, gw, x, y, v, v, v);
        }
    set(g, gw, 3, 2, 1.0f, 0.0f, 0.0f);
    const LookPicture all = look_picture(g.data(), gw, gh, 0, gh);
    const double grey = 0.5 * 255, red = 0.2126 * 255;
    const double mean = (20 * 255.0 + 19 * grey + red) / 60;
    check(all.n == 60 && close_to(all.mean, mean, 1e-6), "look: the mean luminance of a known picture");
    check(close_to(all.median, grey, 1e-6) && close_to(all.p99, 255, 1e-6) && close_to(all.p95, 255, 1e-6),
          "look: median and the high percentiles");
    check(close_to(all.clipped, 21.0 / 60, 1e-9) && close_to(all.crushed, 20.0 / 60, 1e-9),
          "look: clipped (any channel at 250 or over: the white and the red) and crushed (every channel 5 or under)");
    check(close_to(all.saturation, 1.0 / 60, 1e-9), "look: the mean saturation");
    const LookPicture top = look_picture(g.data(), gw, gh, 0, gh / 3),
                      bottom = look_picture(g.data(), gw, gh, gh - gh / 3, gh);
    check(top.n == 20 && close_to(top.mean, 255, 1e-9) && close_to(top.clipped, 1, 1e-9) && bottom.n == 20 &&
              close_to(bottom.mean, 0, 1e-9) && close_to(bottom.crushed, 1, 1e-9),
          "look: the top third and the bottom third");
}

void scene() {
    // A 4 x 2 grid over an 800 x 200 texture: the left half (the eye's part, 400 wide) at 2.0, the right at 10.0.
    const uint32_t gw = 4, gh = 2;
    std::vector<float> g(gw * gh * 4);
    for (uint32_t y = 0; y < gh; ++y)
        for (uint32_t x = 0; x < gw; ++x)
            set(g, gw, x, y, x < 2 ? 2.0f : 10.0f, x < 2 ? 2.0f : 10.0f, x < 2 ? 2.0f : 10.0f);
    const uint32_t eye[4] = {0, 0, 400, 200};
    const LookScene in = look_scene(g.data(), gw, gh, 800, 200, eye, true),
                    out = look_scene(g.data(), gw, gh, 800, 200, eye, false);
    check(in.n == 4 && close_to(in.mean, 2, 1e-6) && out.n == 4 && close_to(out.mean, 10, 1e-6) &&
              close_to(out.max, 10, 1e-6),
          "look: the scene's mean over the eye's part and over the rest of a widened target");
    const uint32_t whole[4] = {0, 0, 800, 200};
    const LookScene all = look_scene(g.data(), gw, gh, 800, 200, whole);
    check(all.n == 8 && close_to(all.mean, 6, 1e-6) && close_to(all.median, 10, 1e-6) && close_to(all.p99, 10, 1e-6),
          "look: the whole target's numbers");
    check(close_to(look_mean(g.data(), gw, gh), 6, 1e-6), "look: a small target's mean");
}

void flicker() {
    std::vector<double> still(kLookFlickerFrames, 80.0), alt, drift;
    for (uint64_t i = 0; i < kLookFlickerFrames; ++i) {
        alt.push_back(i % 2 ? 82.0 : 80.0);
        drift.push_back(80.0 + 0.1 * static_cast<double>(i));
    }
    const LookFlicker s = look_flicker(still), a = look_flicker(alt), d = look_flicker(drift);
    check(s.n == kLookFlickerFrames && s.maxStep == 0 && s.sd == 0 && s.alternations == 0,
          "look: a still series: no flicker");
    check(close_to(a.maxStep, 2, 1e-9) && close_to(a.sd, 1, 1e-9) && a.alternations == kLookFlickerFrames - 2 &&
              close_to(a.mean, 81, 1e-9),
          "look: a series alternating between two levels: every change flips (118 of 118), sd 1, largest change 2");
    check(d.alternations == 0 && close_to(d.maxStep, 0.1, 1e-9),
          "look: a drift (exposure moving one way) doesn't alternate");
    std::vector<double> tiny = still;
    for (size_t i = 0; i < tiny.size(); ++i) tiny[i] += i % 2 ? 0.01 : 0;  // (under 0.2% of the mean: noise)
    check(look_flicker(tiny).alternations == 0, "look: changes under the floor aren't counted as alternations");
}

void rules() {
    float a[52] = {}, b[52] = {};
    a[0] = b[0] = 1;
    a[48] = 1.0f, b[48] = 1.0005f;
    check(look_camera_still(a, b), "look: cbCamera moved half a millimetre: still");
    b[48] = 1.01f;
    check(!look_camera_still(a, b), "look: cbCamera moved a centimetre: not still");
    b[48] = 1.0f, b[2] = 0.01f;
    check(!look_camera_still(a, b), "look: the view turned: not still");
    LookSpread sp;
    for (double x : {1.0, 2.0, 3.0}) sp.add(x);
    check(close_to(sp.mean(), 2, 1e-12) && close_to(sp.sd(), std::sqrt(2.0 / 3), 1e-12) && sp.lo == 1 && sp.hi == 3,
          "look: a number's spread over the session");
    LookTally t;
    t.on = true;
    t.stock = true;
    t.finals[0] = t.finals[1] = t.scenes[0] = t.scenes[1] = 3;
    t.windows = 1;
    t.saved = 1;
    bool pass = false;
    std::string l = look_gate(t, pass);
    check(
        pass &&
            l.find("ac gate look: launch=stock finals=3/3 scenes=3/3 flicker_windows=1 saved=1 dropped=0 -> PASS") == 0,
        l.c_str());
    t.finals[1] = 0;
    t.windows = 0;
    l = look_gate(t, pass);
    check(!pass && l.find("eye 1: 0 finals") != std::string::npos && l.find("no flicker window") != std::string::npos,
          l.c_str());
    bool failed = false;
    l = look_gate_control(failed);
    check(failed && l.find("alternations=118 of 118") != std::string::npos &&
              l.find("FAIL as it must") != std::string::npos,
          l.c_str());
    check(look_settings(1).on && !look_settings(0).on && !look_settings(-1).on,
          "look: ac_look_probe 1 only (default off)");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    picture();
    scene();
    flicker();
    rules();
    return test_result();
}
