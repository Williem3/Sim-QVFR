// Offline check of the eye's shape that makes room for the focus views (quad/focus_room.h).
#include <cmath>

#include "quad/focus_room.h"
#include "test_util.h"

using namespace simqvfr;

int SIM_QVFR_TEST_MAIN() {
    const auto near_to = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
    EyeShape s = eye_shape_for_focus(0.35, 0.35, 0.2, 0.2);
    check(s.w == 1 && s.h == 1 && s.fits, "focus room: a focus view that fits leaves the eye alone");
    // A Pimax Dream Air at periphery 35% with the top and bottom cropped, a 23% box at 115% (the log's run).
    const double eyeW = 1671, eyeH = 758, focusW = 1193, focusH = 958;
    s = eye_shape_for_focus(eyeW, eyeH, focusW, focusH);
    check(s.fits && s.h > 1 && near_to(s.w * s.h, 1),
          "focus room: a cropped eye made taller, its pixels the same number");
    check(eyeH * s.h >= focusH && eyeW * s.w >= focusW, "focus room: the focus view fits it each way");
    check(eyeH * s.h < focusH * 1.01, "focus room: no taller than it must be");
    s = eye_shape_for_focus(800, 1600, 1000, 800);
    check(s.fits && s.w > 1 && 800 * s.w >= 1000, "focus room: a narrow eye made wider");
    s = eye_shape_for_focus(1000, 500, 1000, 1000);
    check(!s.fits && near_to(1000 * s.w / 1000, 500 * s.h / 1000),
          "focus room: too big for any shape: held alike each way");
    s = eye_shape_for_focus(4000, 100, 200, 1000);
    check(!s.fits && near_to(s.h, kEyeShapeMost), "focus room: the stretch has a limit");
    s = eye_shape_for_focus(0, 1, 1, std::nan(""));
    check(s.w == 1 && s.h == 1, "focus room: nothing known, nothing changed");
    return test_result();
}
