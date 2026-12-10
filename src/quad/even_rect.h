// focus_layer (layer/views4.cpp, views4_d3d11.cpp): a projection view's rect made an even number of texels each way, its
// FOV cut by exactly the texel left off, so the FOV still spans the rect's texels edge to edge. A Pimax showed a step and a
// wobble at the focus layer's edge with ACE's odd 833-row periphery, gone at 832 (Willie's T4 run, 2026-12-09):
// [experiment] focus_layer_even_rows (default 1) applies it to the periphery's and the focus layer's views.
#pragma once

#include <cstdint>

namespace simqvfr {

// `w` x `h` texels over tangents `tan` (left, right, up, down): an odd width loses its rightmost column (the right
// tangent moves left by one column's tangent width), an odd height its bottom row (the down tangent moves up by one row's).
// True when either changed. A side of 1 texel is left as it is.
inline bool even_rect(int32_t& w, int32_t& h, float (&tan)[4]) {
    bool changed = false;
    if (w > 1 && (w & 1)) {
        tan[1] = tan[0] + (tan[1] - tan[0]) * static_cast<float>(w - 1) / static_cast<float>(w);
        --w;
        changed = true;
    }
    if (h > 1 && (h & 1)) {
        tan[3] = tan[2] - (tan[2] - tan[3]) * static_cast<float>(h - 1) / static_cast<float>(h);
        --h;
        changed = true;
    }
    return changed;
}

}  // namespace simqvfr
