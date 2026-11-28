// ACC's room (api_focus.h, R2): the focus views drawn beside the eyes in ACC's own targets, so NVIDIA's multi-view
// rendering (or instancing) draws each eye and its focus view in one pass. ACC's targets are made larger than its eyes
// (its render size above its output with its DLSS on, or a larger size offered by the layer with it off), the eyes
// drawn at their output size in the corner, the focus pair beside them. Pure maths, tested over the settings' range
// (tests/acc_room_plan_test.cpp): every periphery, focus box and density a player can pick keeps the room (2026-11-28:
// a fixed 200% cap dropped MVR at a low periphery or a big focus box).
#pragma once

#include <algorithm>
#include <cmath>

namespace acc {

// The room's size: ACC's targets as a multiple of its eyes (both axes: UE scales them together), from the layout's
// fractions of the native eye (`outer*` the periphery, `focus*` each focus view as drawn), at most `maxFactor`. Beside
// the pair of eyes: room for the pair of focus views (5% more, for the box or density raised live) and a few pixels;
// the focus view's height within the targets' height.
struct RoomFactor {
    double factor = 1;    // ACC's targets / its eyes
    double asked = 1;     // what the layout asked for
    bool capped = false;  // asked above maxFactor: the focus views are drawn smaller to fit (room_fit_scale)
};
inline RoomFactor plan_room_factor(double outerW, double outerH, double focusW, double focusH, double maxFactor) {
    RoomFactor r;
    if (!(outerW > 0) || !(outerH > 0) || !(focusW > 0) || !(focusH > 0))
        return r;
    double f = std::max(1.0 + 1.05 * focusW / outerW + 0.01, 1.05 * focusH / outerH);
    f = std::ceil(f * 100) / 100;
    r.asked = f;
    r.capped = f > maxFactor;
    r.factor = std::max(1.0, std::min(f, maxFactor));
    return r;
}

constexpr int kRoomAlign = 16;  // the room's left edge on a 16-pixel step (api_focus.cpp mvr_room_x)
// The room's left edge in ACC's targets: past both eyes (drawn at `eyeW`, `gap` apart) and a margin.
inline int room_x(int eyeW, int gap) { return (2 * eyeW + gap + 16 + kRoomAlign - 1) / kRoomAlign * kRoomAlign; }

// How much the focus views' drawn size (each `focusW` x `focusH`, `pairGap` apart) must shrink to fit the room in
// targets of `bufferW` x `bufferH` holding eyes of `eyeW` (`gap` apart): 1 when they fit as they are. The focus
// views' upscaler (Sim-QVFR's DLSS on them) brings them to their shown size.
inline double room_fit_scale(double bufferW, double bufferH, int eyeW, int gap, int focusW, int focusH, int pairGap) {
    if (!(bufferW > 0) || !(bufferH > 0) || focusW <= 0 || focusH <= 0)
        return 1;
    const double availW = bufferW - room_x(eyeW, gap) - pairGap;
    const double s = std::min({1.0, availW / (2.0 * focusW), bufferH / focusH});
    return s > 0 ? s : 0;
}

}  // namespace acc
