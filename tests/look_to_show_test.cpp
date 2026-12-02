// Offline check of look to show (src/quad/look_to_show.h): where a gaze ray falls against a head-locked card, the
// reveal's hysteresis, hold and fades, the fallbacks (no eye gaze, the menu open), the upload levels and the faded pixels.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "quad/look_to_show.h"
#include "test_util.h"

using namespace simqvfr;

namespace {

constexpr double kDeg = 3.14159265358979323846 / 180;

LookVec dir(double yawDeg, double pitchDeg) {
    const double y = yawDeg * kDeg, p = pitchDeg * kDeg;
    return {std::sin(y) * std::cos(p), std::sin(p), -std::cos(y) * std::cos(p)};
}

// The overlay's default card (yaw 0, pitch -25, 19 degrees wide, 1024 x 496) as menu_pose sizes it.
LookCard osd_card(double yaw = 0, double pitch = -25, double widthDeg = 19, double aspect = 496.0 / 1024) {
    const double w = 2 * 0.8 * std::tan(widthDeg * kDeg / 2);
    return {yaw, pitch, w, w * aspect, 0.8};
}

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

// Runs `ms` of frames at 90 Hz from `t`, the gaze `off` degrees from the card; returns the last opacity.
double run(LookState& s, int64_t& t, int64_t ms, double off, bool gaze = true, bool menu = false, double dim = 0) {
    double o = s.opacity;
    for (int64_t end = t + ms; t < end;) {
        t += 11;
        LookInput in;
        in.nowMs = t;
        in.gazeValid = gaze;
        in.menuOpen = menu;
        in.offDeg = off;
        in.dim = dim;
        o = look_step(s, in);
    }
    return o;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // The gaze against the card
        const LookCard card = osd_card();
        check(look_off_card_deg(card, dir(0, -25)) == 0, "hit: the card's centre is on it");
        check(look_off_card_deg(card, dir(5, -27)) == 0, "hit: inside the card's rect");
        const double halfHeight = std::atan(card.heightM / 2 / 0.8) / kDeg;
        check(near(look_off_card_deg(card, dir(0, 0)), 25 - halfHeight, 0.3),
              "hit: straight ahead is the pitch less half the card's height away");
        const double side = look_off_card_deg(osd_card(0, 0), dir(12, 0));
        check(side > 2.3 && side < 2.7, "hit: 12 degrees right of a 19-degree card at eye level is 2.5 degrees off its edge");
        // Low down the same yaw is less of a turn across the card (about 12 x cos 25 = 10.9 degrees): 1.4 off.
        const double low = look_off_card_deg(card, dir(12, -25));
        check(low > 1.0 && low < 1.8, "hit: at 25 degrees down, 12 degrees of yaw is about 1.4 degrees off the edge");
        check(look_off_card_deg(card, {0, 0, 1}) == 180, "hit: a ray backwards never reaches the card");
        check(look_off_card_deg(card, {0, 0, 0}) == 180, "hit: no direction, no hit");
        const LookCard clock = osd_card(22, -23, 8, 112.0 / 320);
        check(look_off_card_deg(clock, dir(22, -23)) == 0 && look_off_card_deg(clock, dir(0, -23)) > 10,
              "hit: the clock's card to the right, on and off");
        // An unnormalised ray reads as its direction.
        const LookVec d = dir(1, -24);
        check(look_off_card_deg(card, {d.x * 3, d.y * 3, d.z * 3}) == 0, "hit: the ray's length doesn't matter");
    }
    {  // Starts shown, fades after the hold, back in when looked at
        LookState s;
        int64_t t = 1000;
        double o = run(s, t, 300, 20);  // looking away from the start: still within the hold
        check(o == 1 && s.looking, "reveal: a new card shows first, within the hold");
        o = run(s, t, 150, 20);  // past the 400 ms hold: fading
        check(!s.looking && o < 1 && o > 0, "reveal: past the hold it fades out");
        o = run(s, t, 300, 20);
        check(o == 0, "reveal: faded out within the fade-out time");
        // A glance near the card (within the leave margin, outside the enter margin) doesn't bring it back.
        o = run(s, t, 200, 4.5);
        check(o == 0 && !s.looking, "hysteresis: 4.5 degrees off doesn't reveal a hidden card");
        // Within the enter margin: in, quickly.
        LookState in = s;
        int64_t ti = t;
        double oi = run(in, ti, 66, 2.5);
        check(in.looking && oi > 0.4 && oi < 1, "reveal: within 3 degrees it fades in");
        oi = run(in, ti, 66, 2.5);
        check(oi == 1, "reveal: fully in within the fade-in time (about 120 ms)");
        // Shown, the gaze resting 5 degrees off (between the margins): stays.
        oi = run(in, ti, 1000, 5);
        check(oi == 1 && in.looking, "hysteresis: a shown card stays while the gaze is within 6 degrees");
        // A short look away (under the hold) and back: no flicker.
        oi = run(in, ti, 300, 30);
        check(oi == 1, "hold: 300 ms away keeps it fully shown");
        oi = run(in, ti, 100, 0);
        check(oi == 1 && in.looking, "hold: back on it in time, never faded");
    }
    {  // Fade timings
        LookState s;
        int64_t t = 0;
        run(s, t, 1000, 20);  // hidden
        LookInput in;
        in.gazeValid = true;
        in.offDeg = 0;
        in.nowMs = t + 60;
        const double half = look_step(s, in);
        check(near(half, 0.5, 0.02), "fade in: half way at 60 ms of 120");
        in.nowMs = t + 120;
        check(look_step(s, in) == 1, "fade in: full at 120 ms");
        in.offDeg = 30;
        in.nowMs = t + 120 + kLookHoldMs;
        look_step(s, in);
        in.nowMs += 150;
        check(near(look_step(s, in), 0.5, 0.02), "fade out: half way at 150 ms of 300 (after the hold)");
        in.nowMs += 150;
        check(look_step(s, in) == 0, "fade out: gone at 300 ms");
    }
    {  // The dim opacity
        LookState s;
        int64_t t = 0;
        const double o = run(s, t, 1500, 20, true, false, 0.2);
        check(near(o, 0.2, 1e-9), "dim: not looked at, the card rests at look_to_show_dim");
        LookInput in;
        in.gazeValid = true;
        in.offDeg = 0;
        in.dim = 0.2;
        in.nowMs = t + 60;
        check(near(look_step(s, in), 0.6, 0.02), "dim: fading in from 20% takes the same 120 ms");
    }
    {  // Fallbacks: lost gaze, the menu open
        LookState s;
        int64_t t = 0;
        run(s, t, 1000, 20);
        check(s.opacity == 0, "fallback: hidden while the gaze is off the card");
        double o = run(s, t, 150, 20, false);
        check(o == 1, "fallback: no eye gaze (lost, or tracking off): fully visible, never stuck hidden");
        o = run(s, t, 300, 20, true);
        check(o == 1, "fallback: gaze back, the hold runs again before any fade");
        o = run(s, t, 1000, 20, true);
        check(o == 0, "fallback: then it hides again");
        o = run(s, t, 150, 20, true, true);
        check(o == 1, "menu open: every card fully shown, wherever the gaze is");
        o = run(s, t, 300, 20, true, true);
        check(o == 1 && s.looking, "menu open: stays shown while it is open");
    }
    {  // The hold's end inside a frame: the fade runs only from it
        LookState s;
        LookInput in;
        in.gazeValid = true;
        in.offDeg = 20;
        in.nowMs = 0;
        look_step(s, in);
        in.nowMs = kLookHoldMs + 30;  // one long frame past the hold's end
        const double o = look_step(s, in);
        check(!s.looking && near(o, 0.9, 1e-9), "hold: a frame ending 30 ms past the hold fades 30 ms' worth");
        in.nowMs = 60000;  // a long hitch: a second's worth at most, no less than hidden
        check(look_step(s, in) == 0, "hitch: a long gap ends faded out, never below 0");
    }
    {  // Upload levels: dim and full exact, a few steps between
        check(look_upload_level(1, 0) == 1 && look_upload_level(0, 0) == 0 && look_upload_level(0.2, 0.2) == 0.2,
              "levels: full and dim exact");
        check(look_upload_level(0.5, 0) == 0.5 && look_upload_level(0.6, 0) == 0.5 && look_upload_level(0.9, 0) == 1,
              "levels: quarters between hidden and full");
        check(near(look_upload_level(0.55, 0.2), 0.6, 1e-9), "levels: quarters of the span from the dim opacity");
        int changes = 0;
        double last = look_upload_level(0, 0);
        for (int i = 0; i <= 100; ++i) {
            const double l = look_upload_level(i / 100.0, 0);
            changes += l != last;
            last = l;
        }
        check(changes == kLookUploadSteps, "levels: a whole fade uploads kLookUploadSteps times, not every frame");
    }
    {  // Faded pixels: premultiplied, scaled in linear light
        const std::vector<uint32_t> px = {0xffffffffu, 0x00000000u, 0xd9808080u};
        const std::vector<uint32_t> half = look_fade_pixels(px, 0.5);
        check(half.size() == 3 && (half[0] >> 24) == 128 && near(half[0] & 0xff, 188, 1),
              "fade pixels: white at 50% is alpha 128, colour sRGB 188 (half the light)");
        check(half[1] == 0, "fade pixels: transparent stays transparent");
        check(look_fade_pixels(px, 1) == px, "fade pixels: full opacity is the drawing as it is");
        const std::vector<uint32_t> none = look_fade_pixels(px, 0);
        check(none[0] == 0 && none[2] == 0, "fade pixels: 0% is nothing");
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
