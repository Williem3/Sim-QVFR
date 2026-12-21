// The focus views' size on ACE's multi-view path, live: the core calls set_size (the views' output share of the eye,
// k = box x density) and set_box (the box) one after the other, in either order. The density is worked out from both
// each time, so it is never the new k over the old box (a box change alone keeps the focus pixels, as the replay
// does). Pure, tested offline (tests/ace_live_focus_size_test.cpp); focus_images.cpp holds one.
#pragma once

#include <cmath>

namespace ace {

struct LiveFocusSize {
    double box = 0, boxY = 0;      // the box's share of the eye's view (boxY 0: box)
    double scale = 1, scaleY = 0;  // focus pixels per eye pixel (scaleY 0: scale)
    double k = 0, kY = 0;          // the views' output share of the eye (kY 0: none asked, scaleY as it is)
};

inline bool live_focus_usable(double v) {
    return std::isfinite(v) && v > 0;
}

// The start's values as they are (the start's sizes unchanged), and the output shares they make.
inline void live_focus_start(LiveFocusSize& s, double box, double boxY, double scale, double scaleY) {
    s.box = box;
    s.boxY = boxY;
    s.scale = scale;
    s.scaleY = scaleY;
    s.k = live_focus_usable(box) && live_focus_usable(scale) ? box * scale : 0;
    s.kY = live_focus_usable(scaleY) ? (live_focus_usable(boxY) ? boxY : box) * scaleY : 0;
    if (!live_focus_usable(s.kY)) s.kY = 0;
}

inline void live_focus_apply(LiveFocusSize& s) {
    if (!live_focus_usable(s.box)) return;
    if (live_focus_usable(s.k)) s.scale = s.k / s.box;
    if (live_focus_usable(s.kY)) s.scaleY = s.kY / (live_focus_usable(s.boxY) ? s.boxY : s.box);
}

// set_size: 0 (or a bad value) leaves that share as it is. True when it changed.
inline bool live_focus_set_size(LiveFocusSize& s, double k, double kY) {
    bool changed = false;
    if (live_focus_usable(k) && k != s.k) {
        s.k = k;
        changed = true;
    }
    if (live_focus_usable(kY) && kY != s.kY) {
        s.kY = kY;
        changed = true;
    }
    if (changed) live_focus_apply(s);
    return changed;
}

// set_box: a bad box is ignored; a bad or 0 boxY means the box. True when it changed.
inline bool live_focus_set_box(LiveFocusSize& s, double box, double boxY) {
    if (!live_focus_usable(box)) return false;
    if (!live_focus_usable(boxY)) boxY = 0;
    if (box == s.box && boxY == s.boxY) return false;
    s.box = box;
    s.boxY = boxY;
    live_focus_apply(s);
    return true;
}

// What the log line last said: true (and remembered) when the applied size differs from it.
struct LiveFocusSaid {
    double box = 0, boxY = 0, scale = 0, scaleY = 0;
};
inline double box_y_of(const LiveFocusSize& s) {
    return s.boxY > 0 ? s.boxY : s.box;
}
inline double scale_y_of(const LiveFocusSize& s) {
    return s.scaleY > 0 ? s.scaleY : s.scale;
}
inline bool live_focus_said_differs(LiveFocusSaid& said, const LiveFocusSize& s) {
    const LiveFocusSaid now{s.box, box_y_of(s), s.scale, scale_y_of(s)};
    if (now.box == said.box && now.boxY == said.boxY && now.scale == said.scale && now.scaleY == said.scaleY)
        return false;
    said = now;
    return true;
}

}  // namespace ace
