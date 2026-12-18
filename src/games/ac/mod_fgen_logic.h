// Assetto Corsa's mod, 0.9.8: frame generation's inputs (ac_framegen, ini only, off by default), the pure parts
// (tests/ac_framegen_test.cpp runs them alone). Built with the SDK alone. For each of the four views and each frame the
// core's frame generation wants vectors, the mod hands the core's vector helper (SqvfrHost::vectors_make) the view's
// depth and its camera where it is: cbCamera on the GPU (the game writes it by Map: it never reaches the CPU in time),
// copied at the eye's first scene draw; the focus views (2, 3) through their eye's camera with the twins' clip remap as
// `postProjection`. What the helper makes goes to framegen_view as it is.
//
// cbCamera's convention (determined offline from the census of the stock game, checked at run time from a read-back):
// floats 4j..4j+3 of each matrix hold the coefficients of output j (view +12 and +44 hold the view's x and z
// translation, 207.2 and -224.0; projection +72 holds the x offset term, -0.169 in the left eye, +0.169 in the right),
// so stored as the helper's row-vector matrices transposed: SQVFR_VECTORS_CAMERA_COLUMN_MAJOR. The left eye's offset
// (R+L)/(R-L) is negative and sits as clip x's z coefficient unchanged, which only w = -z gives (w = z flips its sign):
// forward -1. The camera positions of the two eyes differ by 0.06 along the view's x: metres, as the helper wants.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

// ---- Settings ----

// The head box (left, right, down, up, front, back of the eye, metres): what moves with the head alone. A cockpit seen
// from the driver's eyes: the door, the pillars and the passenger side within 1.45 m to either side (0.9.11: the map
// showed the car's own texels under 2 m at the view's right edge classed as world with 0.9; left- or right-hand drive
// alike), the floor and the seat 1.0 m below, the roof 0.5 m above, the dash, the wheel and the windscreen's foot within
// 1.5 m ahead (the bonnet beyond takes the world's vectors), the headrest 0.6 m back.
inline constexpr float kFgenBoxDefault[6] = {1.45f, 1.45f, 1.0f, 0.5f, 1.5f, 0.6f};
inline constexpr float kFgenBoxBefore[6] = {0.9f, 0.9f, 1.0f, 0.5f, 1.5f, 0.6f};  // 0.9.8-0.9.10's default

struct FgenSettings {
    bool on = false;  // 0.9.22: the core wants vectors (the player's switch) unless ac_framegen 0 (mod_player_logic.h)
    int key = -1;     // 0.9.22: [mod_ac] ac_framegen (a developer override): -1 unset, 0 never, 1 on
    bool uncounted = false;  // 0.9.23: the player's frame generation not counted: the launch's settings not reset yet
    float box[6] = {kFgenBoxDefault[0], kFgenBoxDefault[1], kFgenBoxDefault[2],
                    kFgenBoxDefault[3], kFgenBoxDefault[4], kFgenBoxDefault[5]};
    bool boxGiven = false;  // ac_fg_box set (and valid)
    bool uiMask = true;     // 0.9.9: ac_fg_ui_mask (ini only; 0 turns only the UI mask off)
};

// "left,right,down,up,front,back": six numbers, each 0..10. False: not that (the default stays).
inline bool fgen_parse_box(const std::string& text, float (&out)[6]) {
    float v[6] = {};
    const char* p = text.c_str();
    for (int i = 0; i < 6; ++i) {
        while (*p == ' ')
            ++p;
        char* end = nullptr;
        const double x = std::strtod(p, &end);
        if (end == p || !(x >= 0) || x > 10)
            return false;
        v[i] = static_cast<float>(x);
        p = end;
        while (*p == ' ')
            ++p;
        if (i < 5) {
            if (*p != ',')
                return false;
            ++p;
        }
    }
    if (*p)
        return false;
    std::copy(v, v + 6, out);
    return true;
}

inline FgenSettings fgen_settings(int on, const std::string* box, bool* boxOk = nullptr) {
    FgenSettings s;
    s.on = on == 1;
    if (boxOk)
        *boxOk = true;
    if (box && !box->empty()) {
        s.boxGiven = fgen_parse_box(*box, s.box);
        if (boxOk)
            *boxOk = s.boxGiven;
    }
    return s;
}

inline std::string fgen_box_text(const float (&b)[6]) {
    return printf_string("left %.2f right %.2f down %.2f up %.2f front %.2f back %.2f m", b[0], b[1], b[2], b[3], b[4],
                         b[5]);
}

// ---- cbCamera's convention, from its projection's 16 floats as stored (+64..+127) ----

struct FgenConvention {
    bool known = false;
    bool columnMajor = false;  // SQVFR_VECTORS_CAMERA_COLUMN_MAJOR
    int forward = 0;           // projectionForward: 1 w = z, -1 w = -z
    // The projection as the helper reads it (row-vector, row-major): x scale and offset, y scale and offset (clip x =
    // sx x + ox z, clip y = sy y + oy z), and its own depth terms (depth = a + b / distance).
    double sx = 0, ox = 0, sy = 0, oy = 0, a = 0, b = 0;
    std::string why;
};

inline FgenConvention fgen_convention(const float (&m)[16]) {
    FgenConvention c;
    const auto zero = [](float x) { return std::fabs(x) < 1e-6f; };
    const auto unit = [](float x) { return std::fabs(std::fabs(x) - 1.0f) < 1e-3f; };
    // Floats 12..15 the clip w row (output w's coefficients): stored transposed. Floats 3, 7, 11, 15: as the helper's.
    const bool transposed = zero(m[12]) && zero(m[13]) && unit(m[14]) && zero(m[15]) && !zero(m[11]);
    const bool plain = zero(m[3]) && zero(m[7]) && unit(m[11]) && zero(m[15]) && !zero(m[14]);
    if (transposed == plain) {
        c.why = transposed ? "both layouts fit (the depth row's constant is +-1)" : "neither layout fits a projection";
        return c;
    }
    c.known = true;
    c.columnMajor = transposed;
    const float w = transposed ? m[14] : m[11];
    c.forward = w > 0 ? 1 : -1;
    c.sx = m[0];
    c.sy = m[5];
    c.ox = transposed ? m[2] : m[8];
    c.oy = transposed ? m[6] : m[9];
    c.a = m[10] / w;
    c.b = transposed ? m[11] : m[14];
    if (!(std::fabs(c.sx) > 1e-6) || !(std::fabs(c.sy) > 1e-6)) {
        c.known = false;
        c.why = "the projection's x or y scale is 0";
    }
    return c;
}

// depth = a + b / distance from near and far (AC's ordinary depth: 0 near, 1 far). False: not a frustum.
inline bool fgen_depth_terms(float n, float f, double (&t)[2]) {
    if (!(n > 0) || !(f > n) || !std::isfinite(f))
        return false;
    t[0] = static_cast<double>(f) / (static_cast<double>(f) - n);
    t[1] = -static_cast<double>(n) * f / (static_cast<double>(f) - n);
    return true;
}

// ---- The focus view's clip remap as the helper's postProjection ----

// The twins' remap (x' = a x + b w, y' = c y + d w; mod_w2_logic.h w2_remap) as a 4x4 the helper multiplies after the
// projection (clip' = clip x M, row vectors, row-major): M[0][0] = a, M[3][0] = b, M[1][1] = c, M[3][1] = d.
inline void fgen_post_projection(const float (&abcd)[4], double (&m)[16]) {
    for (double& x : m)
        x = 0;
    m[0] = abcd[0];
    m[12] = abcd[1];
    m[5] = abcd[2];
    m[13] = abcd[3];
    m[10] = 1;
    m[15] = 1;
}

// ---- The fit (the gate's fg-vectors check) ----

// One grid texel's read: this frame's luminance, the frame before's fetched through the vector and at the same texel
// (the control), the local contrast, the raw depth, the vector, and whether the vector stays on the eye. 0.9.9: the frame
// before's also fetched 1 pixel off the vector (+x, -x, +y, -y): where the vector lands among its neighbours.
struct FgenSample {
    float lNow = 0, lVec = 0, lZero = 0, contrast = 0;
    float depth = 0, vx = 0, vy = 0;
    bool inside = false;
    uint32_t px = 0, py = 0;  // the texel (eye pixels)
    float lNear[4] = {};      // the vector +1 px x, -1 px x, +1 px y, -1 px y (finite only when read)
    bool nearRead = false;
    // 0.9.10 (the misses' diagnostics): the frame before's fetched through the head-only vector (hx, hy: this frame's
    // upscaler vectors minus its frame generation ones) and through the world's vector (wx, wy: from this frame's
    // cbCamera and the check's first frame's); each only where read (on the eye).
    float lHead = 0, lWorld = 0, hx = 0, hy = 0, wx = 0, wy = 0;
    bool headRead = false, worldRead = false;
    uint32_t gi = 0, gj = 0;  // its place in the check's grid
};

// What a read needs to class its texels: the eye's size, the projection, the depth terms, the head box.
struct FgenGeometry {
    uint32_t w = 0, h = 0;
    FgenConvention cam;
    double terms[2] = {};
    float box[6] = {};
    uint32_t gx = 0, gy = 0;  // 0.9.10: the check's grid (0: the map places texels by their pixel instead)
    // 0.9.14 (ac_cars): a world texel whose helper vector differs from the mod's world vector by more than kFgenAgreePx
    // is an OBJECT texel (the helper moved it with a volume); false: no such class (the check as 0.9.13's).
    bool objects = false;
};

inline constexpr float kFgenTolRel = 0.10f;       // a fetched luminance within 10% of this frame's
inline constexpr float kFgenTolAbs = 0.02f;       // ... or this close in absolute (dark texels)
inline constexpr float kFgenContrastRel = 0.25f;  // a texel judged only with this much 3x3 contrast for its brightness
inline constexpr float kFgenMovingPx = 1.0f;      // a texel whose vector is this long moves

enum class FgenClass { Skip, World, Cockpit, Object };

// Where a texel's point lies about the eye (view axes: right, up, forward; metres) from its depth.
inline bool fgen_point(const FgenGeometry& g, const FgenSample& s, double& x, double& y, double& d) {
    const double denom = s.depth - g.terms[0];
    if (!g.cam.known || !(std::fabs(denom) > 1e-12) || !g.w || !g.h)
        return false;
    d = g.terms[1] / denom;
    if (!(d > 0) || !std::isfinite(d))
        return false;
    const double nx = (s.px + 0.5) / g.w * 2 - 1, ny = 1 - (s.py + 0.5) / g.h * 2;
    x = d * (nx - g.cam.ox * g.cam.forward) / g.cam.sx;
    y = d * (ny - g.cam.oy * g.cam.forward) / g.cam.sy;
    return true;
}

// The head box in the view's axes (the head taken as level: a check, not the helper's own test).
inline FgenClass fgen_class(const FgenGeometry& g, const FgenSample& s) {
    double x, y, d;
    if (!fgen_point(g, s, x, y, d))
        return s.depth >= 1.0f ? FgenClass::World : FgenClass::Skip;  // (the sky: as far as it gets)
    const bool in = x > -g.box[0] && x < g.box[1] && y > -g.box[2] && y < g.box[3] && d < g.box[4] && d > -g.box[5];
    return in ? FgenClass::Cockpit : FgenClass::World;
}

inline bool fgen_matches(float now, float other) {
    return std::fabs(other - now) <= kFgenTolRel * std::max(now, other) + kFgenTolAbs;
}

struct FgenFitTally {
    uint64_t checks = 0, reads = 0, judged = 0, moving = 0;  // judged: the contrasted texels on the eye (candidates)
    uint64_t worldJudged = 0, worldFit = 0, worldZeroFit = 0;
    uint64_t cockpitJudged = 0, cockpitFit = 0, cockpitZeroFit = 0;
    uint64_t worldVecBest = 0, cockpitVecBest = 0, worldNear = 0, cockpitNear = 0;  // 0.9.9: the vector the best fetch
    // 0.9.14 (FgenGeometry::objects): the object texels judged; the helper's vector fit there, the world's, zero's.
    uint64_t objectJudged = 0, objectFit = 0, objectWorldFit = 0, objectZeroFit = 0;
};

inline constexpr float kFgenObjectPx = 0.5f;  // a texel's helper vector this far from the world's: an object texel

// 0.9.14: a world texel moved by a volume (its helper vector not the world's), with the world's vector read.
inline bool fgen_object(const FgenGeometry& g, const FgenSample& s) {
    return g.objects && s.worldRead && std::hypot(s.vx - s.wx, s.vy - s.wy) > kFgenObjectPx;
}

// A candidate: on the eye through its vector, with contrast enough that a wrong place shows.
inline bool fgen_judged(const FgenSample& s) {
    return s.inside && std::isfinite(s.lNow) && std::isfinite(s.lVec) && std::isfinite(s.lZero) &&
           s.contrast >= kFgenContrastRel * std::max(s.lNow, kFgenTolAbs * 4);
}

// 0.9.9: the fetch through the vector and the one at the same texel (zero vectors) can't both match this frame: they
// differ by more than both tolerances together. Flat road and sky moved a pixel fetch the same luminance either way, so
// there zero vectors "fit" as well as true ones (0.9.8's fg-vectors control saw 87.7 against 90.1); judged only here,
// exactly one of the two can be right, and the fit says which.
inline bool fgen_distinct(const FgenSample& s) {
    const float m = std::max({s.lNow, s.lVec, s.lZero});
    return std::fabs(s.lVec - s.lZero) > 2 * (kFgenTolRel * m + kFgenTolAbs);
}

// The vector's own fetch the best (or equal best, within a quarter of the absolute tolerance) of it and the four 1 pixel
// off it: the vector's error under a pixel.
inline bool fgen_vector_best(const FgenSample& s) {
    const float own = std::fabs(s.lVec - s.lNow);
    for (float n : s.lNear)
        if (std::isfinite(n) && std::fabs(n - s.lNow) + 0.25f * kFgenTolAbs < own)
            return false;
    return true;
}

inline void fgen_fit_add(FgenFitTally& t, const FgenGeometry& g, const FgenSample& s) {
    if (!fgen_judged(s))
        return;
    const FgenClass c = fgen_class(g, s);
    if (c == FgenClass::Skip)
        return;
    ++t.judged;
    const bool moving = std::hypot(s.vx, s.vy) >= kFgenMovingPx;
    if (moving)
        ++t.moving;
    if (!moving || !fgen_distinct(s))
        return;
    const bool fit = fgen_matches(s.lNow, s.lVec), zero = fgen_matches(s.lNow, s.lZero);
    const bool best = s.nearRead && fgen_vector_best(s);
    if (c == FgenClass::World && fgen_object(g, s)) {
        ++t.objectJudged;
        t.objectFit += fit;
        t.objectWorldFit += fgen_matches(s.lNow, s.lWorld);
        t.objectZeroFit += zero;
        return;
    }
    if (c == FgenClass::World) {
        ++t.worldJudged;
        t.worldFit += fit;
        t.worldZeroFit += zero;
        t.worldNear += s.nearRead;
        t.worldVecBest += best;
    } else {
        ++t.cockpitJudged;
        t.cockpitFit += fit;
        t.cockpitZeroFit += zero;
        t.cockpitNear += s.nearRead;
        t.cockpitVecBest += best;
    }
}

inline double fgen_pct(uint64_t part, uint64_t whole) {
    return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
}

// ---- 0.9.10: where the vectors miss (diagnostics after the gate's lines; ac_checks 1 with ac_framegen 1) ----
//
// The fg-vectors check's strict texels (fgen_fit_add's world_judged / cockpit_judged) counted again by where they are on
// eye 0 (its grid folded into kFgenMapX x kFgenMapY cells), by the distance of their point and by their vector's length;
// and, for those the vectors miss, which other vector fits: for a world texel the head-only vector (a point fixed in the
// tracking space: the car's own bonnet, wings and mirrors beyond the head box would fit it), for a cockpit texel the
// world's vector. Each alternative is checked against the helper's own vector where the class says they are the same
// (`agree`): a wrong alternative shows there, not as a finding.

inline constexpr uint32_t kFgenMapX = 12, kFgenMapY = 8;
inline constexpr int kFgenDepthBands = 8;  // under 1 m, 1-2, 2-3, 3-5, 5-10, 10-30, 30-100, over 100 m (and the sky)
inline constexpr double kFgenDepthEdges[kFgenDepthBands - 1] = {1, 2, 3, 5, 10, 30, 100};
inline constexpr const char* kFgenDepthNames[kFgenDepthBands] = {"<1m",   "1-2m",   "2-3m",    "3-5m",
                                                                 "5-10m", "10-30m", "30-100m", ">100m"};
inline constexpr int kFgenLengthBands = 6;  // under 2 px, 2-4, 4-8, 8-16, 16-32, over 32 px
inline constexpr double kFgenLengthEdges[kFgenLengthBands - 1] = {2, 4, 8, 16, 32};
inline constexpr const char* kFgenLengthNames[kFgenLengthBands] = {"<2px",   "2-4px",   "4-8px",
                                                                   "8-16px", "16-32px", ">32px"};
inline constexpr float kFgenAgreePx = 0.5f;  // an alternative the helper's own vector within this (pixels)

struct FgenCell {
    uint64_t judged = 0, fit = 0, zeroFit = 0;
    uint64_t missed = 0, altRead = 0,
             altFit = 0;  // missed by the vectors; of those, the other class's vector read, fit
};

struct FgenMissTally {
    uint64_t missed = 0, altRead = 0, altFit = 0, zeroFit = 0, nearRead = 0, nearFit = 0;
    uint64_t none = 0, noneOf = 0;      // missed texels none of the three fit, of those with all three read
    uint64_t agreeRead = 0, agree = 0;  // the alternative against the helper's own where they must be the same
};

struct FgenMap {
    FgenCell cells[3][kFgenMapY][kFgenMapX];  // [0 world, 1 cockpit, 2 objects (0.9.14)][row][column]
    FgenCell depth[3][kFgenDepthBands];
    FgenCell length[3][kFgenLengthBands];
    FgenMissTally miss[3];
    uint64_t reads = 0, headReads = 0, headRemovedReads = 0, worldReads = 0;  // reads; with each alternative bound
};

// The fg-vectors check's strict texel (fgen_fit_add's judged per class), its class.
inline bool fgen_strict(const FgenGeometry& g, const FgenSample& s, FgenClass& c) {
    if (!fgen_judged(s)) return false;
    c = fgen_class(g, s);
    return c != FgenClass::Skip && std::hypot(s.vx, s.vy) >= kFgenMovingPx && fgen_distinct(s);
}

inline int fgen_band(double x, const double* edges, int n) {
    int b = 0;
    while (b < n - 1 && x >= edges[b]) ++b;
    return b;
}

inline void fgen_map_add(FgenMap& m, const FgenGeometry& g, const FgenSample& s) {
    FgenClass c = FgenClass::Skip;
    if (!fgen_strict(g, s, c) || !g.w || !g.h) return;
    const int k = c == FgenClass::World ? (fgen_object(g, s) ? 2 : 0) : 1;
    const bool fit = fgen_matches(s.lNow, s.lVec), zero = fgen_matches(s.lNow, s.lZero);
    // The other class's vector: the head-only one for a world texel, the world's for a cockpit or an object texel.
    const bool altRead = k == 0 ? s.headRead : s.worldRead;
    const bool altFit = altRead && fgen_matches(s.lNow, k == 0 ? s.lHead : s.lWorld);
    double x = 0, y = 0, d = 0;
    const double dist = fgen_point(g, s, x, y, d) ? d : 1e9;  // (the sky: the last band)
    const uint32_t row = g.gy ? s.gj * kFgenMapY / g.gy : s.py * kFgenMapY / g.h,
                   col = g.gx ? s.gi * kFgenMapX / g.gx : s.px * kFgenMapX / g.w;
    FgenCell* at[3] = {&m.cells[k][std::min<uint32_t>(kFgenMapY - 1, row)][std::min<uint32_t>(kFgenMapX - 1, col)],
                       &m.depth[k][fgen_band(dist, kFgenDepthEdges, kFgenDepthBands)],
                       &m.length[k][fgen_band(std::hypot(s.vx, s.vy), kFgenLengthEdges, kFgenLengthBands)]};
    for (FgenCell* cell : at) {
        ++cell->judged;
        cell->fit += fit;
        cell->zeroFit += zero;
        if (!fit) {
            ++cell->missed;
            cell->altRead += altRead;
            cell->altFit += altFit;
        }
    }
    // The alternative against the helper's own where they must agree: a world texel's world vector is the helper's
    // (it has no box); a cockpit texel's head-only vector is (the box moves it with the head alone).
    FgenMissTally& t = m.miss[k];
    const bool own = k == 0 ? s.worldRead : k == 1 ? s.headRead : false;  // (objects: by definition they don't)
    if (own) {
        ++t.agreeRead;
        const float ax = k == 0 ? s.wx : s.hx, ay = k == 0 ? s.wy : s.hy;
        t.agree += std::hypot(ax - s.vx, ay - s.vy) <= kFgenAgreePx;
    }
    if (fit) return;
    ++t.missed;
    t.altRead += altRead;
    t.altFit += altFit;
    t.zeroFit += zero;
    bool nearFit = false;
    for (float n : s.lNear) nearFit = nearFit || (std::isfinite(n) && fgen_matches(s.lNow, n));
    t.nearRead += s.nearRead;
    t.nearFit += s.nearRead && nearFit;
    if (altRead && s.nearRead) {
        ++t.noneOf;
        t.none += !altFit && !zero && !nearFit;
    }
}

// A cell as "fit%/zero%/alt%/judged" ('-' none judged; alt '-' with no missed texel whose alternative was read).
inline std::string fgen_cell_text(const FgenCell& c) {
    if (!c.judged) return "-";
    return printf_string("%.0f/%.0f/%s/%llu", fgen_pct(c.fit, c.judged), fgen_pct(c.zeroFit, c.judged),
                         c.altRead ? printf_string("%.0f", fgen_pct(c.altFit, c.altRead)).c_str() : "-",
                         static_cast<unsigned long long>(c.judged));
}

// The lines, after the gate's: a header, each class's rows, its distance and length bands, and the misses.
inline std::vector<std::string> fgen_map_lines(const FgenMap& m, const float (&box)[6], bool boxGiven,
                                               unsigned session) {
    std::vector<std::string> out;
    out.push_back(printf_string(
        "ac fg-vectors map (session %u): the fg-vectors check's strict texels (world_judged, cockpit_judged) where "
        "they are on eye 0: its 48x32 grid in %ux%u cells, rows top to bottom, cells left to right; a cell is "
        "fit%%/zero%%/alt%%/judged (fit: the vectors' fetch matched this frame; zero: the zero vectors' did; alt: of "
        "the texels the vectors missed, the share the other class's vector fits: the head-only vector for world "
        "texels, the world's for cockpit texels; '-' none); head box %s%s; %llu reads, the head-only vector in %llu "
        "(the head's motion taken out of the frame generation vectors in %llu: in the others it is 0, the head taken "
        "as still), the world's in %llu",
        session, kFgenMapX, kFgenMapY, fgen_box_text(box).c_str(),
        boxGiven ? " (ac_fg_box)" : " (default; 0.9.11 changed it: left and right 1.45 m, were 0.90)",
        static_cast<unsigned long long>(m.reads), static_cast<unsigned long long>(m.headReads),
        static_cast<unsigned long long>(m.headRemovedReads), static_cast<unsigned long long>(m.worldReads)));
    const char* names[2] = {"world", "cockpit"};
    for (int k = 0; k < 2; ++k)
        for (uint32_t r = 0; r < kFgenMapY; ++r) {
            std::string row = printf_string("ac fg-vectors map %s row %u:", names[k], r);
            for (uint32_t c = 0; c < kFgenMapX; ++c) row += " " + fgen_cell_text(m.cells[k][r][c]);
            out.push_back(row);
        }
    for (int k = 0; k < 2; ++k) {
        std::string d = printf_string(
            "ac fg-vectors depth %s (the texel's point, metres ahead; fit%%/zero%%/alt%%/judged):", names[k]);
        for (int b = 0; b < kFgenDepthBands; ++b)
            d += printf_string(" %s=%s", kFgenDepthNames[b], fgen_cell_text(m.depth[k][b]).c_str());
        out.push_back(d);
    }
    for (int k = 0; k < 2; ++k) {
        std::string l = printf_string(
            "ac fg-vectors length %s (the vector's length, pixels; fit%%/zero%%/alt%%/judged):", names[k]);
        for (int b = 0; b < kFgenLengthBands; ++b)
            l += printf_string(" %s=%s", kFgenLengthNames[b], fgen_cell_text(m.length[k][b]).c_str());
        out.push_back(l);
    }
    const FgenMissTally &w = m.miss[0], &c = m.miss[1];
    out.push_back(printf_string(
        "ac fg-vectors misses: world_missed=%llu world_missed_fit_as_cockpit=%.1f world_missed_zero_fit=%.1f "
        "world_missed_near_fit=%.1f world_missed_none=%.1f cockpit_missed=%llu cockpit_missed_fit_as_world=%.1f "
        "cockpit_missed_zero_fit=%.1f cockpit_missed_near_fit=%.1f cockpit_missed_none=%.1f world_vec_agree=%.1f "
        "cockpit_head_agree=%.1f (fit_as_cockpit: the head-only vector fits, over %llu misses with it read; "
        "fit_as_world: the world's vector fits, over %llu; near: a fetch 1 pixel off the vector; none: none of the "
        "three, over those with all read; world_vec_agree: the mod's world vector against the helper's on %llu world "
        "texels, cockpit_head_agree: the head-only vector against the helper's on %llu cockpit texels, within %.1f "
        "pixel: low means that alternative is wrong, not the vectors)",
        static_cast<unsigned long long>(w.missed), fgen_pct(w.altFit, w.altRead), fgen_pct(w.zeroFit, w.missed),
        fgen_pct(w.nearFit, w.nearRead), fgen_pct(w.none, w.noneOf), static_cast<unsigned long long>(c.missed),
        fgen_pct(c.altFit, c.altRead), fgen_pct(c.zeroFit, c.missed), fgen_pct(c.nearFit, c.nearRead),
        fgen_pct(c.none, c.noneOf), fgen_pct(w.agree, w.agreeRead), fgen_pct(c.agree, c.agreeRead),
        static_cast<unsigned long long>(w.altRead), static_cast<unsigned long long>(c.altRead),
        static_cast<unsigned long long>(w.agreeRead), static_cast<unsigned long long>(c.agreeRead), kFgenAgreePx));
    return out;
}

// 0.9.14 (ac_cars): the object texels' block (the helper's vector more than kFgenObjectPx from the world's: moved by a
// volume): its rows, distance and length bands; a cell is fit%/zero%/world%/judged (world: of the texels the vectors
// missed, the share the world's vector fits).
inline std::vector<std::string> fgen_map_object_lines(const FgenMap& m) {
    std::vector<std::string> out;
    for (uint32_t r = 0; r < kFgenMapY; ++r) {
        std::string row = printf_string("ac fg-vectors map objects row %u:", r);
        for (uint32_t c = 0; c < kFgenMapX; ++c) row += " " + fgen_cell_text(m.cells[2][r][c]);
        out.push_back(row);
    }
    std::string d = "ac fg-vectors depth objects (the texel's point, metres ahead; fit%/zero%/world%/judged):";
    for (int b = 0; b < kFgenDepthBands; ++b)
        d += printf_string(" %s=%s", kFgenDepthNames[b], fgen_cell_text(m.depth[2][b]).c_str());
    out.push_back(d);
    std::string l = "ac fg-vectors length objects (the vector's length, pixels; fit%/zero%/world%/judged):";
    for (int b = 0; b < kFgenLengthBands; ++b)
        l += printf_string(" %s=%s", kFgenLengthNames[b], fgen_cell_text(m.length[2][b]).c_str());
    out.push_back(l);
    const FgenMissTally& o = m.miss[2];
    out.push_back(printf_string(
        "ac fg-vectors misses objects: object_missed=%llu object_missed_fit_as_world=%.1f object_missed_zero_fit=%.1f "
        "object_missed_near_fit=%.1f (fit_as_world: the world's vector fits where the object's missed, over %llu)",
        static_cast<unsigned long long>(o.missed), fgen_pct(o.altFit, o.altRead), fgen_pct(o.zeroFit, o.missed),
        fgen_pct(o.nearFit, o.nearRead), static_cast<unsigned long long>(o.altRead)));
    return out;
}

// The gate's thresholds.
inline constexpr double kFgenFitPass = 70.0;     // % of judged texels predicted by the vectors, each class
inline constexpr double kFgenFreshPass = 95.0;   // % of frames with all four views made
inline constexpr double kFgenMovingMin = 10.0;   // % of judged texels moving: below it there's no motion to judge
inline constexpr uint64_t kFgenWorldMin = 200;   // judged world texels the verdict needs
inline constexpr uint64_t kFgenCockpitMin = 50;  // ... cockpit texels
inline constexpr double kFgenControlGap = 40.0;  // the zero vectors' world fit this far below the vectors' at least
inline constexpr double kFgenControlMax = 25.0;  // ... and at most this (0.9.9: on texels where only one can match)
inline constexpr double kFgenStaleMax = 5.0;     // % of asked frames answered 0 or not fresh

struct FgenGate {
    FgenFitTally fit;
    uint64_t frames = 0, framesAll = 0;  // frames the vectors were wanted for, and those with all four views made
    uint32_t views = 0;                  // distinct views made at least once
    uint64_t refused = 0;                // the helper's refusals
    bool live = false;                   // the key on, frame generation wanting vectors, the helper offered
    std::string off;                     // why not (live false)
    FgenMap map;                         // 0.9.10: where the vectors miss (its own lines, after the gate's)
};

inline std::string fgen_moving_text(const FgenFitTally& t) {
    return printf_string("moving=%.1f", fgen_pct(t.moving, t.judged));
}

inline bool fgen_no_motion(const FgenFitTally& t) {
    return t.judged && fgen_pct(t.moving, t.judged) < kFgenMovingMin;
}

inline std::string fgen_gate_vectors(const FgenGate& g, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    const FgenFitTally& t = g.fit;
    const double world = fgen_pct(t.worldFit, t.worldJudged), cockpit = fgen_pct(t.cockpitFit, t.cockpitJudged);
    const double fresh = fgen_pct(g.framesAll, g.frames);
    if (!g.live)
        fail("not live: " + g.off);
    else if (!g.frames)
        fail("no frame with the vectors wanted");
    if (g.live && g.frames && fresh < kFgenFreshPass)
        fail(printf_string("fresh below %.0f%%", kFgenFreshPass));
    if (g.live && g.views < 4)
        fail(printf_string("%u of 4 views made", g.views));
    if (g.live && !t.reads)
        fail("no check read back (ac_checks 0, or every frame in the cost window?)");
    else if (fgen_no_motion(t))
        fail(printf_string("no motion to judge (%s%% of judged texels' vectors %.0f pixel or longer)",
                           fgen_moving_text(t).c_str(), kFgenMovingPx));
    else if (g.live) {
        if (t.worldJudged < kFgenWorldMin)
            fail(printf_string("%llu world texels judged (moving 1 pixel or more onto a different luminance), %llu "
                               "needed",
                               static_cast<unsigned long long>(t.worldJudged),
                               static_cast<unsigned long long>(kFgenWorldMin)));
        else if (world < kFgenFitPass)
            fail(printf_string("world_fit below %.0f", kFgenFitPass));
        if (t.cockpitJudged < kFgenCockpitMin)
            fail(printf_string("%llu cockpit texels judged, %llu needed (the head box sees none?)",
                               static_cast<unsigned long long>(t.cockpitJudged),
                               static_cast<unsigned long long>(kFgenCockpitMin)));
        else if (cockpit < kFgenFitPass)
            fail(printf_string("cockpit_fit below %.0f", kFgenFitPass));
    }
    pass = failed.empty();
    return printf_string(
        "ac gate fg-vectors: world_fit=%.1f cockpit_fit=%.1f fresh=%.1f views=%u refused=%llu "
        "world_judged=%llu cockpit_judged=%llu %s checks=%llu reads=%llu world_vec_best=%.1f cockpit_vec_best=%.1f "
        "contrasted=%llu -> %s",
        world, cockpit, fresh, g.views, static_cast<unsigned long long>(g.refused),
        static_cast<unsigned long long>(t.worldJudged), static_cast<unsigned long long>(t.cockpitJudged),
        fgen_moving_text(t).c_str(), static_cast<unsigned long long>(t.checks),
        static_cast<unsigned long long>(t.reads), fgen_pct(t.worldVecBest, t.worldNear),
        fgen_pct(t.cockpitVecBest, t.cockpitNear), static_cast<unsigned long long>(t.judged),
        pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

// The control: the same texels with vectors of zero (the frame before's luminance at the same texel). On the texels
// judged only one of the two fetches can match (fgen_distinct), so zero vectors must come out far below: at most
// kFgenControlMax and kFgenControlGap under the vectors' world fit.
inline std::string fgen_gate_vectors_control(const FgenGate& g, bool& failedAsItMust) {
    const FgenFitTally& t = g.fit;
    const double world = fgen_pct(t.worldFit, t.worldJudged), zero = fgen_pct(t.worldZeroFit, t.worldJudged),
                 cockpit = fgen_pct(t.cockpitZeroFit, t.cockpitJudged);
    const bool noMotion = !t.reads || fgen_no_motion(t);
    failedAsItMust =
        !noMotion && t.worldJudged >= kFgenWorldMin && zero <= kFgenControlMax && zero <= world - kFgenControlGap;
    return printf_string(
        "ac gate fg-vectors control: world_fit=%.1f cockpit_fit=%.1f (zero vectors; the vectors' world_fit %.1f; fails "
        "as it must at %.0f or below and %.0f under the vectors') world_judged=%llu %s -> %s",
        zero, cockpit, world, kFgenControlMax, kFgenControlGap, static_cast<unsigned long long>(t.worldJudged),
        fgen_moving_text(t).c_str(),
        failedAsItMust ? "FAIL as it must"
        : noMotion ? printf_string("CHECK (no motion to judge: %s%% of judged texels' vectors %.0f pixel or longer)",
                                   fgen_moving_text(t).c_str(), kFgenMovingPx)
                         .c_str()
        : t.worldJudged < kFgenWorldMin
            ? printf_string("CHECK (%llu world texels judged, %llu needed)",
                            static_cast<unsigned long long>(t.worldJudged),
                            static_cast<unsigned long long>(kFgenWorldMin))
                  .c_str()
            : "CHECK (zero vectors fit the world about as well: the check can't tell vectors from none)");
}

// Frame generation's asks: frames the core asked for (view 0's asks), those answered fresh for both eyes, and the share
// of asked frames answered 0 or not fresh.
struct FgenAsks {
    uint64_t asked = 0, generated = 0, refusedFrames = 0;
};

inline std::string fgen_gate_on(const FgenAsks& a, bool live, bool& pass) {
    const double stale = fgen_pct(a.asked - std::min(a.generated, a.asked), a.asked);
    std::string failed;
    if (!live)
        failed = "not live";
    else if (!a.asked)
        failed =
            "frame generation never asked (is [experiment] framegen=1, and does the core's 'framegen: on' line show?)";
    else if (!a.generated)
        failed = "no frame answered fresh";
    else if (stale > kFgenStaleMax)
        failed = printf_string("stale above %.0f%%", kFgenStaleMax);
    pass = failed.empty();
    return printf_string("ac gate fg-on: generated=%llu asked=%llu stale=%.1f refused_frames=%llu -> %s",
                         static_cast<unsigned long long>(a.generated), static_cast<unsigned long long>(a.asked), stale,
                         static_cast<unsigned long long>(a.refusedFrames),
                         pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

// ---- 0.9.9: the UI mask (ac_fg_ui_mask, default 1 with ac_framegen) ----
//
// The HUD is drawn into each eye by the eye's last scene draw: a quad reading the UI target (3840x2160 R8G8B8A8 in the
// probe's run), blended SRC_ALPHA / INV_SRC_ALPHA on colour, ONE / ONE MAX on alpha, no depth test. Its pixel shader's
// alpha is therefore its coverage. The mod draws the same call again with the game's state into a coverage target of its
// own (A8, the room's layout: the eye at 0,0 and the focus view at its viewport), cleared to 0, alpha MAX, and hands the
// core 1 - coverage laid out as the atlas (R8: what qvfr_ui_mask asks).

// What a draw recognised as the HUD must be for its redraw to be its coverage: the colour blended by its own alpha (so
// the alpha is the coverage), no depth or stencil test (the redraw binds no depth), no UAV (a second call would write it
// twice). D3D11's enum values as numbers (D3D11_BLEND_SRC_ALPHA 5, D3D11_BLEND_INV_SRC_ALPHA 6).
struct FgenUiState {
    bool blendSet = false, blendEnable = false;
    int src = 0, dst = 0;
    bool depthSet = false, depthEnable = true, stencilEnable = false;
    bool uav = false;
};
inline bool fgen_ui_state_ok(const FgenUiState& s, std::string& why) {
    if (!s.blendSet || !s.blendEnable || s.src != 5 || s.dst != 6)
        why = printf_string("its colour isn't blended by its own alpha (blend %s enable=%d src=%d dst=%d; SRC_ALPHA / "
                            "INV_SRC_ALPHA wanted: its alpha is then its coverage)",
                            s.blendSet ? "set" : "default", s.blendEnable ? 1 : 0, s.src, s.dst);
    else if (!s.depthSet || s.depthEnable || s.stencilEnable)
        why = printf_string("it is depth or stencil tested (depth %s enable=%d stencil=%d; the redraw has no depth)",
                            s.depthSet ? "set" : "default", s.depthEnable ? 1 : 0, s.stencilEnable ? 1 : 0);
    else if (s.uav)
        why = "a UAV is bound to its pixel shader (a second call would write it twice)";
    else
        why.clear();
    return why.empty();
}

// 0.9.11: the HUD's pixel shaders, any number of them. Assetto Corsa draws its apps with several (a census frame showed
// three in one eye's pass, each a quad reading the UI target), and which is the pass's last changes with the apps
// shown; 0.9.9 learned one, so the mask lost the others' quads, and lost everything once that one stopped drawing. Once
// the UI target is learned, a scene draw's shader is looked up here: a shader seen for the first time has its shader
// resources read once (does it read the UI target?), the verdict kept; a HUD shader's draws are checked again (they
// must read the target at that draw). Per scene draw: one PSGetShader and one hash lookup.
struct FgenUiShaders {
    std::unordered_map<const void*, bool>
        verdict;        // shader -> reads the UI target (addresses: cleared with the caches)
    uint64_t huds = 0;  // shaders found reading it
    // 1 a HUD shader, 0 not, -1 not seen yet.
    int find(const void* ps) const {
        const auto it = verdict.find(ps);
        return it == verdict.end() ? -1 : (it->second ? 1 : 0);
    }
    void learn(const void* ps, bool hud) {
        if (verdict.size() > 8192) verdict.clear();
        verdict[ps] = hud;
        huds += hud ? 1 : 0;
    }
    void clear() {
        verdict.clear();
        huds = 0;
    }
};

// The cross-check's grid texel (eye 0, check frames): the coverage drawn there, how much the HUD's draw changed the eye's
// scene colour (sample 0, before and after the game's own draw), and over the focus view: its coverage and the eye's at
// the same point of the eye.
struct FgenUiSample {
    float cover = 0, diff = 0, mag = 0;
    float coverFocus = 0, coverEyeAt = 0;
};

inline constexpr float kFgenUiCovered = 0.02f;    // a mask texel taken as UI (5 of 255)
inline constexpr float kFgenUiChangedAbs = 2e-3f;  // a scene texel the HUD changed: by this much ...
inline constexpr float kFgenUiChangedRel = 0.01f;  // ... plus this share of its brightness

inline bool fgen_ui_changed(const FgenUiSample& s) {
    return s.diff > kFgenUiChangedAbs + kFgenUiChangedRel * s.mag;
}

struct FgenUiTally {
    uint64_t checks = 0, reads = 0, texels = 0;
    uint64_t either = 0, both = 0, changed = 0;  // the mask's UI or the picture changed; both; the picture changed
    uint64_t focusEither = 0, focusBoth = 0;      // the focus view's coverage against the eye's at the same point
    double coverSum = 0, coverFocusSum = 0;
};

inline void fgen_ui_add(FgenUiTally& t, const FgenUiSample& s) {
    if (!std::isfinite(s.cover) || !std::isfinite(s.diff) || !std::isfinite(s.coverFocus))
        return;
    ++t.texels;
    t.coverSum += s.cover;
    t.coverFocusSum += s.coverFocus;
    const bool ui = s.cover >= kFgenUiCovered, changed = fgen_ui_changed(s);
    t.changed += changed;
    t.either += ui || changed;
    t.both += ui && changed;
    const bool f = s.coverFocus >= kFgenUiCovered, e = s.coverEyeAt >= kFgenUiCovered;
    t.focusEither += f || e;
    t.focusBoth += f && e;
}

struct FgenUiGate {
    bool on = false;       // the mask looked for this session (ac_framegen live and ac_fg_ui_mask 1)
    std::string off;       // why not
    bool learned = false;  // the HUD's draw recognised at least once
    uint64_t frames = 0;   // frames composed once it was (the atlas asked for)
    uint64_t made = 0;     // ... with both eyes' HUD drawn into the mask
    uint64_t missed = 0;   // ... with an eye's HUD not recognised (that frame's mask empty for it)
    FgenUiTally t;
};

inline constexpr double kFgenUiMissedMax = 5.0;  // % of frames
inline constexpr double kFgenUiAgreePass = 70.0;
inline constexpr uint64_t kFgenUiEitherMin = 50;  // grid texels the cross-check needs

inline std::string fgen_ui_numbers(const FgenUiGate& g) {
    const FgenUiTally& t = g.t;
    return printf_string("ui=%d ui_frames=%llu ui_missed=%llu ui_cover=%.2f ui_cover_focus=%.2f ui_agree=%.1f "
                         "ui_focus_agree=%.1f ui_judged=%llu",
                         g.on ? 1 : 0, static_cast<unsigned long long>(g.made), static_cast<unsigned long long>(g.missed),
                         t.texels ? 100.0 * t.coverSum / static_cast<double>(t.texels) : 0.0,
                         t.texels ? 100.0 * t.coverFocusSum / static_cast<double>(t.texels) : 0.0,
                         fgen_pct(t.both, t.either), fgen_pct(t.focusBoth, t.focusEither),
                         static_cast<unsigned long long>(t.either));
}

// ui_agree: of the grid texels where the mask says UI or the HUD's draw changed the eye's picture, the share where both
// do. ui_focus_agree: of those where the focus view's mask or the eye's mask at the same eye point says UI, both.
inline std::string fgen_gate_masks(const FgenUiGate& g, bool& pass) {
    const char* notBuilt = "reactive and glass masks not built: smoke, spray and glass move with the vectors of what is "
                           "behind them";
    const FgenUiTally& t = g.t;
    std::string failed, note;
    if (!g.on) {
        note = "no UI mask: " + g.off;
    } else if (!g.learned) {
        note = "no HUD drawn this session (none of the eyes' last scene draws read a UI target: the HUD turned off?)";
    } else {
        const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
        if (fgen_pct(g.missed, g.frames) > kFgenUiMissedMax)
            fail(printf_string("the HUD not recognised in %.1f%% of frames (turned off mid-session?)",
                               fgen_pct(g.missed, g.frames)));
        if (!t.reads)
            fail("no cross-check read back");
        else if (t.either < kFgenUiEitherMin)
            fail(printf_string("%llu grid texels of UI to cross-check, %llu needed",
                               static_cast<unsigned long long>(t.either),
                               static_cast<unsigned long long>(kFgenUiEitherMin)));
        else {
            if (fgen_pct(t.both, t.either) < kFgenUiAgreePass)
                fail(printf_string("ui_agree below %.0f", kFgenUiAgreePass));
            if (fgen_pct(t.focusBoth, t.focusEither) < kFgenUiAgreePass)
                fail(printf_string("ui_focus_agree below %.0f", kFgenUiAgreePass));
        }
    }
    pass = failed.empty();
    return printf_string("ac gate fg-masks: %s reactive=0 glass=0 (%s%s%s) -> %s", fgen_ui_numbers(g).c_str(),
                         note.c_str(), note.empty() ? "" : "; ", notBuilt,
                         pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

// The control: the mask taken as empty. Where the HUD changed the picture, an empty mask never agrees.
inline std::string fgen_gate_masks_control(const FgenUiGate& g, bool& failedAsItMust) {
    const FgenUiTally& t = g.t;
    const double mask = fgen_pct(t.both, t.either);
    failedAsItMust = g.on && g.learned && t.changed >= kFgenUiEitherMin && mask >= kFgenUiAgreePass;
    return printf_string("ac gate fg-masks control: ui_agree=0.0 (the mask taken as empty; the mask's ui_agree %.1f) "
                         "changed=%llu -> %s",
                         mask, static_cast<unsigned long long>(t.changed),
                         failedAsItMust ? "FAIL as it must"
                         : !g.on || !g.learned
                             ? "CHECK (no UI mask this session: nothing to tell an empty one from)"
                         : t.changed < kFgenUiEitherMin
                             ? printf_string("CHECK (%llu grid texels the HUD changed, %llu needed)",
                                             static_cast<unsigned long long>(t.changed),
                                             static_cast<unsigned long long>(kFgenUiEitherMin))
                                   .c_str()
                             : "CHECK (the mask itself doesn't agree with the picture)");
}

}  // namespace acmod
