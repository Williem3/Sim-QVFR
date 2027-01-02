// The shape of the eyes a game is offered when its focus views are drawn in a second slice of the eyes' own targets (AC
// EVO's multi-view): each must fit within one eye's image, so a small or cropped eye held the focus views below the
// density asked for (engine/multiview/logic_views.h focus_size). The eye made taller and as much narrower (or the other
// way round) makes the room with the same number of pixels; its projection is the same, so nothing looks stretched.
#pragma once

#include <algorithm>
#include <cmath>

namespace simqvfr {

struct EyeShape {
    double w = 1, h = 1;  // what to multiply the eye's width and height by (w x h = 1)
    bool fits = true;     // the focus view fits at the density asked for
};

inline constexpr double kEyeShapeMost = 1.6;  // the most an eye's pixels are stretched

// `eyeW` x `eyeH` one eye, `focusW` x `focusH` one focus view, in any one unit per axis (shares of the native eye).
inline EyeShape eye_shape_for_focus(double eyeW, double eyeH, double focusW, double focusH) {
    EyeShape s;
    if (!(eyeW > 0) || !(eyeH > 0) || !(focusW > 0) || !(focusH > 0) || !std::isfinite(eyeW + eyeH + focusW + focusH))
        return s;
    constexpr double kSpare = 1.005;  // (whole pixels: the rounding must not take the last one)
    const double least = focusH / eyeH * kSpare,
                 most = eyeW / focusW / kSpare;  // the stretch the height needs, the width allows
    double stretch = 1;
    if (least > most)
        stretch = std::sqrt(least * most);  // (no shape holds it: the one that holds the most of it)
    else
        stretch = std::clamp(1.0, least, most);
    stretch = std::clamp(stretch, 1 / kEyeShapeMost, kEyeShapeMost);
    s.w = 1 / stretch;
    s.h = stretch;
    s.fits = stretch >= least - 1e-9 && stretch <= most + 1e-9;
    return s;
}

}  // namespace simqvfr
