// Each view's own rectangle as a scissor (mvr_pass_view_clip.h): the overlays drawn after the post have their two
// viewports moved back by the DLSS jitter (mvr_pass_viewports.h unshifted), and the focus view's sits right beside the
// eye's, so a viewport moved by part of a pixel or more paints its neighbour's edge column or row. The pixels a
// viewport covers before that move, as whole pixels, clip what is drawn into it. Pure math: tested offline.
#pragma once

#include <algorithm>
#include <cmath>

namespace lmu {

struct ClipRect {
    long left = 0, top = 0, right = 0, bottom = 0;  // right and bottom exclusive (as D3D11_RECT)
};

// The pixels whose centres a viewport at x, y of w x h covers by D3D's rules (a centre on the left or top edge in, on
// the right or bottom edge out).
inline ClipRect viewport_pixels(float x, float y, float w, float h) {
    const auto edge = [](double at) { return static_cast<long>(std::ceil(at - 0.5)); };
    return {edge(x), edge(y), edge(static_cast<double>(x) + w), edge(static_cast<double>(y) + h)};
}

// Both rectangles' common part; an empty one has right <= left or bottom <= top, and stays empty.
inline ClipRect clip_intersect(const ClipRect& a, const ClipRect& b) {
    ClipRect r{std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right),
               std::min(a.bottom, b.bottom)};
    r.right = std::max(r.right, r.left);
    r.bottom = std::max(r.bottom, r.top);
    return r;
}

// A clip shift moves the viewports (MvrPassView::overlayShift): either view's.
inline bool views_moved(const double (&shift)[2][2]) {
    return shift[0][0] != 0 || shift[0][1] != 0 || shift[1][0] != 0 || shift[1][1] != 0;
}

}  // namespace lmu
