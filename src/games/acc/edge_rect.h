// acc_cut_uv_rewrite's eye rectangle (api_focus/eye_params.cpp's cut_edge_rect), as pure maths: a rectangle of the eye at a level
// of the targets (min x, min y, max x, max y), normalised by the targets at that level or in pixels, each edge within
// kEdgeSlack px of the eye's own edge, mapped to the cut's edges with the same offsets. `quick` (accprof2's
// acc_rt_room_inputs_once) refuses at once what no scale can take; tests/acc_edge_rect_test.cpp checks it never changes
// an answer.
#pragma once

#include <cmath>
#include <cstddef>

namespace acc::edge {

constexpr double kEdgeSlack = 4.0;

inline double halved(double v, int level) {
    for (int k = 0; k < level; ++k)
        v = std::ceil(v / 2);
    return v;
}

struct Frame {
    double bufferW = 0, bufferH = 0;  // the targets
    double eyeX = 0, eyeW = 0, eyeH = 0;  // the eye in them
    double cutX = 0, cutW = 0, cutH = 0;  // the cut's eye (cutX: 0 for the left eye, focusW + gap for the right)
};

enum class Quick { Tried, Refused };

// out[i..i+3] set when taken; `quick` refusals are counted by the caller from the second answer
inline bool rect(const float* src, std::size_t i, std::size_t n, const Frame& f, bool quick, float* out, Quick* how = nullptr) {
    if (how)
        *how = Quick::Tried;
    if (i + 3 >= n)
        return false;
    // Every rectangle taken has |min y| x sy <= kEdgeSlack with sy >= 1 (sy is 1, or the targets' height at level 0-3:
    // >= 1 when it is 8 or more), its max y within kEdgeSlack of the eye's height there (>= 16, so > 0) and max x >
    // min x (sx > 0: the targets' width > 0); a NaN fails these as it fails below.
    if (quick && f.bufferW > 0 && f.bufferH >= 8 && (!(std::fabs(src[i + 1]) <= kEdgeSlack) || !(src[i + 3] > 0) || !(src[i + 2] > src[i]))) {
        if (how)
            *how = Quick::Refused;
        return false;
    }
    for (std::size_t j = 0; j < 4; ++j)
        if (!std::isfinite(src[i + j]))
            return false;
    for (const bool norm : {true, false})
        for (int k = 0; k <= 3; ++k) {
            const double bwk = f.bufferW / (1 << k), bhk = f.bufferH / (1 << k);
            const double sx = norm ? bwk : 1.0, sy = norm ? bhk : 1.0;
            const double x0k = halved(f.eyeX, k), wk = halved(f.eyeW, k), hk = halved(f.eyeH, k);
            const double p0 = src[i] * sx, p1 = src[i + 1] * sy, p2 = src[i + 2] * sx, p3 = src[i + 3] * sy;
            const double d0 = p0 - x0k, d1 = p1, d2 = p2 - (x0k + wk), d3 = p3 - hk;
            if (std::fabs(d0) > kEdgeSlack || std::fabs(d1) > kEdgeSlack || std::fabs(d2) > kEdgeSlack ||
                std::fabs(d3) > kEdgeSlack || !(p2 > p0) || !(p3 > p1) || wk < 4 * kEdgeSlack || hk < 4 * kEdgeSlack)
                continue;
            const double cx0 = halved(f.cutX, k), cw = halved(f.cutW, k), ch = halved(f.cutH, k);
            out[i] = static_cast<float>((cx0 + d0) / sx);
            out[i + 1] = src[i + 1];
            out[i + 2] = static_cast<float>((cx0 + cw + d2) / sx);
            out[i + 3] = static_cast<float>((ch + d3) / sy);
            return true;
        }
    return false;
}

}  // namespace acc::edge
