// Assetto Corsa's mod, 0.9.5: the focus mask's pure parts, no Direct3D (tests/ac_mask_test.cpp runs them alone). Built
// with the SDK alone: the mask's triangles are the core's (SqvfrHost::focus_mask_mesh, the compositor's own shape and
// margin); nothing here knows the shape's maths.
//
// The mask (rung `mask`): with [quad] focus_mask on and a shape that leaves something out (a corner radius or a custom
// outline), each eye pass draws the mesh's depth into the focus viewport of the eye's widened depth at the nearest depth
// (AC's depth isn't reversed: near 0), depth only, before the pass's first depth-tested scene draw, so the focus view's
// draws skip what the compositor never shows. It needs that draw to compare LESS or LESS_EQUAL; any other compare leaves
// that pass unmasked (said once). Its self-check, on the compare frames (ac_checks): the eye's depth read back over the
// focus viewport at the scene's end, in cells; a cell inside the shape (the margin-0 mesh covers none of it) holding the
// mask's depth is LOST (the mask cut into what is shown), one holding it where the planned mesh covers none of it is
// MISPLACED; the share of the focus view's texels holding it is what the mask SAVED. W3's compares of the room (the scene
// colour and the focus picture against the eye) count only the cells inside the shape while the mask is on.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "mod_api.h"
#include "mod_probe_logic.h"
#include "mod_w3_logic.h"

namespace acmod {

// ---- What the mask is asked for ----

// qvfr_set_focus_mask's area with the part of the box the headset shows (qvfr_set_focus_visible: 0 0 1 1 unless the
// runtime composes the views itself), as the compositor leaves it out: the area the core's mesh is asked for.
inline SqvfrFocusArea mask_area_with_visible(const SqvfrFocusArea& area, const float (&visible)[4]) {
    SqvfrFocusArea a = area;
    a.size = sizeof(SqvfrFocusArea);
    for (int i = 0; i < 4; ++i)
        a.visible[i] = visible[i];
    return a;
}

// ---- Where the mask goes ----

// A mesh vertex (the focus view's clip space: x right, y up, the box -1..1) as a pixel of the widened target, for the
// focus viewport `fv` (x, y, w, h).
inline void mask_vertex_pixel(float cx, float cy, const float (&fv)[4], float& px, float& py) {
    px = fv[0] + (cx + 1.0f) * 0.5f * fv[2];
    py = fv[1] + (1.0f - cy) * 0.5f * fv[3];
}

// The mask's scissor: the focus viewport's pixels (left, top, right, bottom), so nothing reaches the eye's part even past
// the viewport. False: the viewport starts inside the eye's part (askedW), or has no size.
inline bool mask_scissor(const float (&fv)[4], uint32_t askedW, long (&r)[4]) {
    r[0] = static_cast<long>(std::floor(fv[0]));
    r[1] = static_cast<long>(std::floor(fv[1]));
    r[2] = static_cast<long>(std::ceil(fv[0] + fv[2]));
    r[3] = static_cast<long>(std::ceil(fv[1] + fv[3]));
    return r[0] >= static_cast<long>(askedW) && r[2] > r[0] && r[3] > r[1];
}

// The focus view's size as drawn: its viewport `fv` (smaller than the focus view's own size where the upscaler draws it at
// a render scale). The mask's mesh and the check's cells are made at this size, the size MaskDraw::count reads (its
// rounding); a mesh made at the focus view's own size and laid over a smaller viewport judges every cell on the wrong grid.
inline void mask_drawn_size(const float (&fv)[4], uint32_t& w, uint32_t& h) {
    w = fv[2] > 0 ? static_cast<uint32_t>(fv[2] + 0.5f) : 0;
    h = fv[3] > 0 ? static_cast<uint32_t>(fv[3] + 0.5f) : 0;
}

// What the mask does at a draw in the eye's scene with the eye's depth bound: draw now, wait for a later draw (this one
// doesn't test depth, or the depth view is read-only), or leave the pass unmasked (a compare the mask can't hold: it
// writes the nearest depth, near 0, so only LESS and LESS_EQUAL skip it). D3D11_COMPARISON_*: LESS 2, LESS_EQUAL 4.
enum class MaskAt { Draw, Later, Skip };
inline MaskAt mask_at(bool depthEnable, bool readOnlyDepth, int depthFunc) {
    if (!depthEnable || readOnlyDepth)
        return MaskAt::Later;
    return depthFunc == 2 || depthFunc == 4 ? MaskAt::Draw : MaskAt::Skip;
}
inline const char* mask_compare_name(int f) {
    static const char* const n[] = {"?", "NEVER", "LESS", "EQUAL", "LESS_EQUAL", "GREATER", "NOT_EQUAL", "GREATER_EQUAL",
                                    "ALWAYS"};
    return f >= 1 && f <= 8 ? n[f] : "?";
}

// ---- The shape as a map ----

// A mesh's cover over the box (shares 0..1, y down), kMaskMap x kMaskMap cells: a cell is marked when a triangle's
// covers its centre, then every mark grown by one cell (so a cell a triangle only grazes is marked too: what is
// judged "untouched" is surely untouched).
inline constexpr int kMaskMap = 256;
struct MaskMap {
    std::vector<uint8_t> on;  // kMaskMap * kMaskMap, row-major; empty: no mesh (nothing covered)
    bool empty() const { return on.empty(); }
    bool at(int x, int y) const {
        return !on.empty() && x >= 0 && y >= 0 && x < kMaskMap && y < kMaskMap && on[static_cast<size_t>(y) * kMaskMap + x];
    }
    // Whether the box's rectangle [u0, u1) x [v0, v1) (shares) touches a marked cell.
    bool touches(double u0, double v0, double u1, double v1) const {
        if (on.empty())
            return false;
        const int x0 = std::clamp(static_cast<int>(std::floor(u0 * kMaskMap)), 0, kMaskMap - 1);
        const int y0 = std::clamp(static_cast<int>(std::floor(v0 * kMaskMap)), 0, kMaskMap - 1);
        const int x1 = std::clamp(static_cast<int>(std::ceil(u1 * kMaskMap)) - 1, 0, kMaskMap - 1);
        const int y1 = std::clamp(static_cast<int>(std::ceil(v1 * kMaskMap)) - 1, 0, kMaskMap - 1);
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x)
                if (on[static_cast<size_t>(y) * kMaskMap + x])
                    return true;
        return false;
    }
};

// The map of a triangle list (x, y per vertex, the focus view's clip space).
inline MaskMap mask_map(const std::vector<float>& mesh) {
    MaskMap m;
    if (mesh.size() < 6)
        return m;
    std::vector<uint8_t> hit(static_cast<size_t>(kMaskMap) * kMaskMap, 0);
    for (size_t t = 0; t + 5 < mesh.size(); t += 6) {
        // To box shares (u right, v down).
        double u[3], v[3];
        for (int k = 0; k < 3; ++k) {
            u[k] = (mesh[t + 2 * k] + 1.0) * 0.5;
            v[k] = (1.0 - mesh[t + 2 * k + 1]) * 0.5;
        }
        const double area = (u[1] - u[0]) * (v[2] - v[0]) - (u[2] - u[0]) * (v[1] - v[0]);
        if (std::fabs(area) < 1e-12)
            continue;
        const int x0 = std::clamp(static_cast<int>(std::floor(std::min({u[0], u[1], u[2]}) * kMaskMap)), 0, kMaskMap - 1);
        const int x1 = std::clamp(static_cast<int>(std::ceil(std::max({u[0], u[1], u[2]}) * kMaskMap)), 0, kMaskMap - 1);
        const int y0 = std::clamp(static_cast<int>(std::floor(std::min({v[0], v[1], v[2]}) * kMaskMap)), 0, kMaskMap - 1);
        const int y1 = std::clamp(static_cast<int>(std::ceil(std::max({v[0], v[1], v[2]}) * kMaskMap)), 0, kMaskMap - 1);
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const double px = (x + 0.5) / kMaskMap, py = (y + 0.5) / kMaskMap;
                double w[3];
                for (int k = 0; k < 3; ++k) {
                    const int a = (k + 1) % 3, b = (k + 2) % 3;
                    w[k] = (u[b] - u[a]) * (py - v[a]) - (px - u[a]) * (v[b] - v[a]);
                }
                const bool inside = area > 0 ? (w[0] >= 0 && w[1] >= 0 && w[2] >= 0) : (w[0] <= 0 && w[1] <= 0 && w[2] <= 0);
                if (inside)
                    hit[static_cast<size_t>(y) * kMaskMap + x] = 1;
            }
    }
    m.on.assign(hit.size(), 0);
    for (int y = 0; y < kMaskMap; ++y)
        for (int x = 0; x < kMaskMap; ++x) {
            bool any = false;
            for (int dy = -1; dy <= 1 && !any; ++dy)
                for (int dx = -1; dx <= 1 && !any; ++dx) {
                    const int xx = x + dx, yy = y + dy;
                    any = xx >= 0 && yy >= 0 && xx < kMaskMap && yy < kMaskMap && hit[static_cast<size_t>(yy) * kMaskMap + xx];
                }
            m.on[static_cast<size_t>(y) * kMaskMap + x] = any ? 1 : 0;
        }
    return m;
}

// ---- The check's cells, exact at any size ----

// The check's grid of `cell` x `cell` texel cells over a fw x fh focus view: a cell is marked when a triangle of the
// mesh overlaps its rectangle (a separating-axis test on the texels' own rectangle, so any sample a triangle covers
// inside a cell marks it, at any size). The map above (kMaskMap cells over the box) is coarser than the read's cells once
// the view is wider than kMaskMap x 8 texels: the thin ends of the rounded mask (where its arc meets the box's edge) can
// fall in map cells whose centres it doesn't cover, and the check then called texels the mesh does cover misplaced.
struct MaskCellGrid {
    uint32_t fw = 0, fh = 0, cell = 8, gw = 0, gh = 0;
    std::vector<uint8_t> on;  // gw * gh, row-major
    bool empty() const { return on.empty(); }
    bool at(uint32_t x, uint32_t y) const { return !on.empty() && x < gw && y < gh && on[static_cast<size_t>(y) * gw + x]; }
};

// Whether the triangle (texel coordinates) overlaps the rectangle [x0, x1] x [y0, y1].
inline bool mask_tri_rect(const double (&x)[3], const double (&y)[3], double x0, double y0, double x1, double y1) {
    if (std::max({x[0], x[1], x[2]}) < x0 || std::min({x[0], x[1], x[2]}) > x1 || std::max({y[0], y[1], y[2]}) < y0 ||
        std::min({y[0], y[1], y[2]}) > y1)
        return false;
    const double cx[4] = {x0, x1, x1, x0}, cy[4] = {y0, y0, y1, y1};
    const double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    for (int k = 0; k < 3; ++k) {  // each edge: the rectangle wholly on its outer side separates them
        const int a = k, b = (k + 1) % 3;
        bool allOut = true;
        for (int i = 0; i < 4 && allOut; ++i) {
            const double side = (x[b] - x[a]) * (cy[i] - y[a]) - (cx[i] - x[a]) * (y[b] - y[a]);
            allOut = area > 0 ? side < 0 : side > 0;
        }
        if (allOut)
            return false;
    }
    return true;
}

inline MaskCellGrid mask_cell_grid(const std::vector<float>& mesh, uint32_t fw, uint32_t fh, uint32_t cell) {
    MaskCellGrid g;
    if (!fw || !fh || !cell)
        return g;
    g.fw = fw;
    g.fh = fh;
    g.cell = cell;
    g.gw = (fw + cell - 1) / cell;
    g.gh = (fh + cell - 1) / cell;
    if (mesh.size() < 6)
        return g;
    g.on.assign(static_cast<size_t>(g.gw) * g.gh, 0);
    for (size_t t = 0; t + 5 < mesh.size(); t += 6) {
        double x[3], y[3];
        for (int k = 0; k < 3; ++k) {
            x[k] = (mesh[t + 2 * k] + 1.0) * 0.5 * fw;
            y[k] = (1.0 - mesh[t + 2 * k + 1]) * 0.5 * fh;
        }
        const double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
        if (std::fabs(area) < 1e-12)
            continue;
        const auto cellOf = [&](double v, uint32_t n) {
            return static_cast<uint32_t>(std::clamp(std::floor(v / cell), 0.0, static_cast<double>(n - 1)));
        };
        const uint32_t cx0 = cellOf(std::min({x[0], x[1], x[2]}), g.gw), cx1 = cellOf(std::max({x[0], x[1], x[2]}), g.gw);
        const uint32_t cy0 = cellOf(std::min({y[0], y[1], y[2]}), g.gh), cy1 = cellOf(std::max({y[0], y[1], y[2]}), g.gh);
        for (uint32_t cy = cy0; cy <= cy1; ++cy)
            for (uint32_t cx = cx0; cx <= cx1; ++cx) {
                uint8_t& o = g.on[static_cast<size_t>(cy) * g.gw + cx];
                if (!o && mask_tri_rect(x, y, static_cast<double>(cx) * cell, static_cast<double>(cy) * cell,
                                        std::min<double>((cx + 1.0) * cell, fw), std::min<double>((cy + 1.0) * cell, fh)))
                    o = 1;
            }
    }
    return g;
}

// ---- The check: the eye's depth read back over the focus viewport ----

// One read: `gw` x `gh` cells of `cell` x `cell` focus-view texels (the last row and column may be smaller), each the
// number of its texels holding the mask's depth and how many texels it has.
struct MaskCells {
    uint32_t gw = 0, gh = 0, cell = 8, fw = 0, fh = 0;
    std::vector<uint32_t> masked, texels;
};

struct MaskJudge {
    uint64_t cells = 0;         // cells read
    uint64_t maskedTexels = 0;  // texels holding the mask's depth
    uint64_t texels = 0;        // texels read
    uint64_t inside = 0;        // cells inside the shape (the margin-0 mesh touches none of it)
    uint64_t lost = 0;          // ... of them holding the mask's depth
    uint64_t misplaced = 0;     // cells holding it where the planned mesh touches none of it
    uint64_t control = 0;       // the control: every masked cell, as if the shape were the whole focus view
    double saved() const { return texels ? static_cast<double>(maskedTexels) / static_cast<double>(texels) : 0.0; }
};

// A read judged against the shape (`outside`: the margin-0 mesh's cells) and the plan (`planned`: the drawn mesh's),
// both on the read's own grid (mask_cell_grid at the read's size and cell).
inline MaskJudge mask_judge(const MaskCells& r, const MaskCellGrid& outside, const MaskCellGrid& planned) {
    MaskJudge j;
    if (!r.gw || !r.gh || !r.fw || !r.fh || r.masked.size() < static_cast<size_t>(r.gw) * r.gh ||
        r.texels.size() < static_cast<size_t>(r.gw) * r.gh)
        return j;
    const bool outsideFits = outside.gw == r.gw && outside.gh == r.gh;
    const bool plannedFits = planned.gw == r.gw && planned.gh == r.gh;
    for (uint32_t y = 0; y < r.gh; ++y)
        for (uint32_t x = 0; x < r.gw; ++x) {
            const size_t i = static_cast<size_t>(y) * r.gw + x;
            ++j.cells;
            j.maskedTexels += r.masked[i];
            j.texels += r.texels[i];
            const bool masked = r.masked[i] > 0;
            const bool inside = outsideFits && !outside.empty() && !outside.at(x, y);
            if (inside) {
                ++j.inside;
                j.lost += masked ? 1 : 0;
            }
            if (masked && !(plannedFits && planned.at(x, y)))
                ++j.misplaced;
            j.control += masked ? 1 : 0;
        }
    return j;
}

// ---- W3's compares while masked: the cells inside the shape only ----

// W3's grid (cells of `cell` eye pixels from the eye pixel `origin`) against the focus rectangle `f` on the eye (x, y,
// w, h): a cell whose B (the room's picture) isn't wholly inside the shape (`outside` touches it) is no longer B-valid.
// Returns the cells taken out.
inline uint64_t mask_restrict_cells(W3Cell* g, uint32_t gw, uint32_t gh, const int32_t (&origin)[2], uint32_t cell,
                                    const float (&f)[4], const MaskMap& outside) {
    if (!g || outside.empty() || !(f[2] > 0) || !(f[3] > 0))
        return 0;
    uint64_t out = 0;
    for (uint32_t y = 0; y < gh; ++y)
        for (uint32_t x = 0; x < gw; ++x) {
            W3Cell& c = g[static_cast<size_t>(y) * gw + x];
            if (!(c.bv > 0.5f))
                continue;
            const double px = origin[0] + static_cast<double>(x) * cell, py = origin[1] + static_cast<double>(y) * cell;
            const double u0 = (px - f[0]) / f[2], v0 = (py - f[1]) / f[3];
            const double u1 = (px + cell - f[0]) / f[2], v1 = (py + cell - f[1]) / f[3];
            if (outside.touches(u0, v0, u1, v1)) {
                c.bv = 0;
                ++out;
            }
        }
    return out;
}

// ---- The rung's verdict ----

struct MaskTally {
    bool on = false;               // [quad] focus_mask as the core last said
    bool offered = false;          // the core has the mesh service
    std::string shape;             // what the core's line says of it ("a box rounded 50%"...)
    uint32_t vertices = 0;         // the last mesh's
    double planned = 0;            // its share of the focus view (the core's)
    uint64_t passes = 0;           // eye passes masked
    uint64_t skipped = 0;          // eye passes left unmasked: the compare not LESS / LESS_EQUAL
    uint64_t noDraw = 0;           // eye passes whose scene had no depth-tested draw into the eye's depth
    uint64_t reads = 0;            // depth reads judged
    MaskJudge sum;                 // over them
    uint64_t comparesPass = 0, comparesFail = 0;  // W3's compares made while masked (the shape's cells only)
};

inline std::string mask_gate(const MaskTally& t, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    if (!t.offered)
        fail("this core has no focus_mask_mesh");
    else if (!t.on)
        fail("[quad] focus_mask is off");
    else if (!t.vertices)
        fail("nothing to mask: the plain box (set [quad] corner_radius_percent or a custom shape)");
    if (t.on && t.vertices && !t.passes)
        fail(t.skipped ? "every pass skipped: the depth compare isn't LESS or LESS_EQUAL" : "no eye pass masked");
    if (t.passes && !t.reads)
        fail("no depth read judged (ac_checks 0?)");
    if (t.reads && !(t.sum.saved() > 0))
        fail("the reads hold no masked texel");
    if (t.sum.lost)
        fail(printf_string("%llu cells inside the shape masked", static_cast<unsigned long long>(t.sum.lost)));
    if (t.sum.misplaced)
        fail(printf_string("%llu masked cells where the mesh isn't", static_cast<unsigned long long>(t.sum.misplaced)));
    if (t.comparesFail)
        fail(printf_string("%llu of W3's compares failed while masked", static_cast<unsigned long long>(t.comparesFail)));
    pass = failed.empty();
    return printf_string("ac gate mask: saved=%.1f planned=%.1f lost=%llu misplaced=%llu inside_cells=%llu reads=%llu "
                         "passes=%llu skipped=%llu compares_pass=%llu compares_fail=%llu vertices=%u (%s) -> %s",
                         100.0 * t.sum.saved(), 100.0 * t.planned, static_cast<unsigned long long>(t.sum.lost),
                         static_cast<unsigned long long>(t.sum.misplaced), static_cast<unsigned long long>(t.sum.inside),
                         static_cast<unsigned long long>(t.reads), static_cast<unsigned long long>(t.passes),
                         static_cast<unsigned long long>(t.skipped), static_cast<unsigned long long>(t.comparesPass),
                         static_cast<unsigned long long>(t.comparesFail), t.vertices,
                         t.shape.empty() ? "no shape asked" : t.shape.c_str(),
                         pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

// The control, wrong on purpose: the same reads judged as if the shape were the whole focus view (a mask cutting into
// it wherever it draws). It must find lost cells; none means the check can't see the mask.
inline std::string mask_gate_control(const MaskTally& t, bool& failedAsItMust) {
    failedAsItMust = t.reads && t.sum.control > 0;
    return printf_string("ac gate mask control: lost=%llu (every masked cell counted, the shape taken as the whole focus "
                         "view) reads=%llu -> %s",
                         static_cast<unsigned long long>(t.sum.control), static_cast<unsigned long long>(t.reads),
                         failedAsItMust ? "FAIL as it must"
                         : t.reads      ? "CHECK (it found no masked cell: the check can't see the mask)"
                                        : "CHECK (no read to judge)");
}

}  // namespace acmod
