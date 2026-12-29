// [experiment] multiview_focus_mask: the focus views' corners the compositor never shows, as rectangles of whole cells
// for a second depth clear at the near value right after the game's own focus depth clear, so the scene's draws skip
// them; before an upscaler reads the focus views, the core's own copies of them get those texels filled from the
// nearest texel the scene drew (recon: ace/four-views-focus-corner-mask). A cell is masked only when every texel of it
// lies more than the margin outside the rounded box (quad/focus_mask.h's measure, the compositor's), so nothing shown,
// nor what an effect or the upscaler reads next to it within the margin, changes. Pure logic (no D3D12 calls).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "quad/focus_mask.h"

namespace simqvfr::mv12 {

struct CornerRect {
    uint32_t l = 0, t = 0, r = 0, b = 0;
    bool operator==(const CornerRect&) const = default;
};
inline constexpr uint32_t kCornerCell = 8;
// The upscaler's reach: DLSS and FSR read about this many input texels around each output texel at the lowest focus
// scale; the margin is never narrower, so no shown texel's inputs reach a masked one.
inline constexpr uint32_t kFocusUpscalerReach = 8;

// The margin in drawn texels: the player's [quad] focus_mask_margin, at least 16 eye texels at the focus views' density
// (an effect's reach in the eye's texels grows with it), and at least the upscaler's reach.
inline uint32_t focus_corner_margin(int marginTexels, double density) {
    const double d = std::isfinite(density) && density > 0 ? density : 1.0;
    const uint32_t least = std::max(static_cast<uint32_t>(std::ceil(16.0 * d)), kFocusUpscalerReach);
    return std::max<uint32_t>(marginTexels > 0 ? static_cast<uint32_t>(marginTexels) : 0u, least);
}

// The rounded box of a w x h view in the shader's measure (the shorter side 1): its half sizes and the corner radius.
struct CornerShape {
    double sx = 1, sy = 1, r = 0;
};
inline CornerShape corner_shape(float radius, uint32_t w, uint32_t h) {
    CornerShape c;
    const double aspect = static_cast<double>(w) / h;
    c.sx = aspect >= 1 ? aspect : 1.0, c.sy = aspect >= 1 ? 1.0 : 1.0 / aspect;
    c.r = std::clamp(static_cast<double>(radius), 0.0, 1.0) * std::min(c.sx, c.sy) / 2;
    return c;
}
// How far outside the rounded box the point (fx, fy) (0..1 across the view) lies, in the shorter side's shares
// (focus_area_inside's negative): > 0 outside.
inline double corner_outside(const CornerShape& c, double fx, double fy) {
    const double qx = std::fabs((fx - 0.5) * c.sx) - (c.sx / 2 - c.r),
                 qy = std::fabs((fy - 0.5) * c.sy) - (c.sy / 2 - c.r);
    return std::hypot(std::max(qx, 0.0), std::max(qy, 0.0)) + std::min(std::max(qx, qy), 0.0) - c.r;
}
// Whether texel (x, y) lies in a masked cell: the cell's centre more than the margin plus half its diagonal outside.
inline bool corner_masked(const CornerShape& c, uint32_t w, uint32_t h, uint32_t marginTexels, uint32_t x, uint32_t y,
                          uint32_t cell = kCornerCell) {
    const double shorter = std::min(w, h);
    const uint32_t x0 = x / cell * cell, y0 = y / cell * cell, x1 = std::min(x0 + cell, w), y1 = std::min(y0 + cell, h);
    const double half = std::hypot((x1 - x0) / 2.0, (y1 - y0) / 2.0) / shorter;
    return corner_outside(c, (x0 + x1) / 2.0 / w, (y0 + y1) / 2.0 / h) > marginTexels / shorter + half;
}

// The masked cells of one w x h focus view (its own pixels, from its top left), in runs along each row, rows with the
// same runs as one rectangle. Empty: the plain box, a custom outline (not served: the corners only), or a margin that
// covers the corners.
inline std::vector<CornerRect> focus_corner_rects(const FocusArea& a, uint32_t w, uint32_t h, uint32_t marginTexels,
                                                  uint32_t cell = kCornerCell) {
    std::vector<CornerRect> out;
    if (!w || !h || !cell || a.outline() || a.radius <= 0) return out;
    const CornerShape c = corner_shape(a.radius, w, h);
    const uint32_t cols = (w + cell - 1) / cell, rows = (h + cell - 1) / cell;
    std::vector<std::pair<uint32_t, uint32_t>> open, row;  // runs [first, last + 1) of cells, the rows since openRow
    uint32_t openRow = 0;
    const auto flush = [&](uint32_t endRow) {
        for (const auto& [x0, x1] : open)
            out.push_back({x0 * cell, openRow * cell, std::min(x1 * cell, w), std::min(endRow * cell, h)});
    };
    for (uint32_t y = 0; y < rows; ++y) {
        row.clear();
        uint32_t start = UINT32_MAX;
        for (uint32_t x = 0; x <= cols; ++x) {
            const bool masked = x < cols && corner_masked(c, w, h, marginTexels, x * cell, y * cell, cell);
            if (masked && start == UINT32_MAX) start = x;
            if (!masked && start != UINT32_MAX) row.emplace_back(start, x), start = UINT32_MAX;
        }
        if (row != open) {
            flush(y);
            open = row;
            openRow = y;
        }
    }
    flush(rows);
    return out;
}

// The fill's source for a masked texel (x, y): along the line from its corner's arc centre, half the margin outside the
// rounded edge (a texel the scene drew: never in a masked cell), as the fill shader takes it.
inline void corner_fill_source(const CornerShape& c, uint32_t w, uint32_t h, uint32_t marginTexels, uint32_t x,
                               uint32_t y, uint32_t& sx, uint32_t& sy) {
    const double shorter = std::min(w, h);
    const double px = ((x + 0.5) / w - 0.5) * c.sx, py = ((y + 0.5) / h - 0.5) * c.sy;
    const double kx = c.sx / 2 - c.r, ky = c.sy / 2 - c.r;
    const double cx = px < 0 ? -kx : kx, cy = py < 0 ? -ky : ky;
    double dx = px - cx, dy = py - cy;
    const double len = std::hypot(dx, dy);
    if (len > 1e-9) dx /= len, dy /= len;
    const double at = c.r + 0.5 * marginTexels / shorter;
    const double qx = (cx + dx * at) / c.sx + 0.5, qy = (cy + dy * at) / c.sy + 0.5;
    sx = static_cast<uint32_t>(std::clamp(std::floor(qx * w), 0.0, w - 1.0));
    sy = static_cast<uint32_t>(std::clamp(std::floor(qy * h), 0.0, h - 1.0));
}

// The near value for a depth the game cleared to `clear`: reversed depth (0 far) takes 1, normal (1 far) takes 0. -1:
// any other clear value (not a far plane: the mask stays off).
inline float focus_corner_near(float clear) {
    return clear == 0.0f ? 1.0f : clear == 1.0f ? 0.0f : -1.0f;
}

}  // namespace simqvfr::mv12
