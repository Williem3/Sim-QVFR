// Assetto Corsa's mod, 0.9.14: other cars' own motion through the core's vector helper (moving volumes), the pure parts
// (tests/ac_cars_test.cpp runs them alone). Built with the SDK alone: what a car is, is learned from late read-backs of
// the game's per-object constant buffer (GPU copies made at the draws, never the game's memory), as the cars census
// (mod_cars_logic.h) measured it:
//  - a LEARNING pair of frames copies every eye 0 scene draw's cbPerObject (its world matrix at +0, stored as cbCamera's:
//    floats 4j..4j+3 output j's coefficients) and reads them back without waiting; each draw of the second frame is
//    followed to the first by its mesh and the NEAREST place among that mesh's draws (the census's k-th draw of a mesh
//    swaps identical cars), and classed static, the player's own car or another moving object;
//  - the other moving draws are grouped by their exact world matrix (a node: the body, a wheel, a door, the driver);
//    nodes that don't spin against the world are body candidates (a wheel spins at tens of rad/s, a body turns at a few),
//    each body candidate a car unless a candidate with more than twice its indices lies within kCarsBodyNearM; every
//    other node joins the nearest car moving alike;
//  - per car: the BODY (the candidate), its WHEELS (nodes spinning against the body about an axis through a point
//    outside the body's centre line: rate, axle, hub in the body's space, radius = the body's travel over the spin
//    angle while rolling, clamped and averaged over learnings), the rest left to the body's volume;
//  - what is learned is keyed by MESH (vertex buffer, index buffer, index count, first index, base vertex): "this mesh is
//    model M's body's representative draw", "this mesh is a wheel's representative draw (radius, axle, hub)", so a draw
//    is told by one hash lookup. A model's box in its body's space comes from its hubs (wheelbase, track, the ground =
//    the hubs' height less the radius; the floor kCarsFloorM above it); far models (no wheels) get a generic box placed
//    by the convention the near models show (where the body's origin sits against the hubs and the ground).
// Per frame (mod_cars_live.cpp): at each representative draw of eye 0's scene pass one 64-byte GPU copy of the world
// matrix into the mod's own buffer and one volume record; at the eye's scene end the records become the helper's
// volumes (cars_volumes below): a box per body, a cylinder per wheel with its body as parent when the session's
// measurement says a car's draws come together (contiguous).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mod_api.h"
#include "mod_cars_logic.h"
#include "mod_fgen_logic.h"

namespace acmod {

// ---- Settings: [mod_ac] ac_cars (ini only): unset = on with ac_framegen=1 or ac_upscale=1; 0 off; 1 on ----
struct CarsLiveSettings {
    bool on = false;
    bool given = false;  // the key set in the ini
};
inline CarsLiveSettings cars_live_settings(int key, bool framegen, bool upscale) {
    CarsLiveSettings s;
    s.given = key >= 0;
    s.on = key == 1 || (key < 0 && (framegen || upscale));
    return s;
}

// ---- When to learn ----
inline constexpr uint64_t kCarsLearnFirst = 90;       // scene frames before the first learning
inline constexpr double kCarsLearnGapS = 2.0;         // never two learnings closer than this
inline constexpr double kCarsRetryS = 8.0;            // while no car model is known: a learning this often
inline constexpr uint32_t kCarsUncoveredMin = 8;      // moving-candidate draws of unknown meshes in a frame ...
inline constexpr uint32_t kCarsUncoveredFrames = 30;  // ... for this many frames in a row: learn again
inline constexpr uint64_t kCarsLiveEvery = 600;       // the summary line, scene frames

// ---- What a car is ----
inline constexpr double kCarsSpinRate = 8.0;     // rad/s against the world: a node above it spins (a wheel)
inline constexpr double kCarsBodyNearM = 2.0;    // a body candidate within this of a much larger one is a part of it
inline constexpr double kCarsJoinM = 3.5;        // a part joins the nearest car within this ...
inline constexpr double kCarsJoinMps = 4.0;      // ... moving within this of it
inline constexpr double kCarsSpinMinRad = 0.02;  // a wheel's spin against its body a frame: at least ...
inline constexpr double kCarsSpinMaxRad = 2.0;   // ... and at most (beyond: aliasing near half a turn)
inline constexpr double kCarsTravelMinM = 0.02;  // the body's travel a frame for a radius (rolling)
inline constexpr double kCarsRadiusRawMin = 0.12, kCarsRadiusRawMax = 0.8;  // a spin's radius taken as a wheel's
inline constexpr double kCarsRadiusMin = 0.2, kCarsRadiusMax = 0.5;         // ... clamped to
inline constexpr double kCarsHubSideMin = 0.4;       // a hub this far to the side of the body's centre line
inline constexpr double kCarsUpMin = 0.9;            // the body's up axis this close to the world's up (y)
inline constexpr double kCarsFloorM = 0.04;          // the box's floor above the ground under the hubs
inline constexpr double kCarsTopM = 1.5;             // its top above the ground
inline constexpr double kCarsOverhangM = 1.1;        // beyond the front and rear hubs
inline constexpr double kCarsSideM = 0.3;            // beyond the hubs to either side
inline constexpr double kCarsWheelHalfWidth = 0.45;  // a wheel cylinder's half width, times its radius
inline constexpr double kCarsWheelMargin = 1.03;     // its radius, times the learned one
inline constexpr double kCarsGenericBase = 2.7, kCarsGenericTrack = 1.6;  // a far model's generic hubs
inline constexpr uint32_t kCarsMaxVolumes = SQVFR_VECTORS_MAX_VOLUMES;

// ---- Affine matrices of the census's read-backs (CarsWorld: floats 4j..4j+3 output j's coefficients) ----
struct CarsAff {
    double r[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // r[3j + k]: output j's coefficient of input k
    double t[3] = {};
};
inline CarsAff cars_aff(const CarsWorld& w) {
    CarsAff a;
    for (int j = 0; j < 3; ++j) {
        for (int k = 0; k < 3; ++k) a.r[3 * j + k] = w.m[4 * j + k];
        a.t[j] = w.m[4 * j + 3];
    }
    return a;
}
inline CarsAff cars_aff_mul(const CarsAff& a, const CarsAff& b) {  // a after b
    CarsAff o;
    for (int j = 0; j < 3; ++j) {
        for (int k = 0; k < 3; ++k) {
            double s = 0;
            for (int i = 0; i < 3; ++i) s += a.r[3 * j + i] * b.r[3 * i + k];
            o.r[3 * j + k] = s;
        }
        o.t[j] = a.t[j] + a.r[3 * j] * b.t[0] + a.r[3 * j + 1] * b.t[1] + a.r[3 * j + 2] * b.t[2];
    }
    return o;
}
inline bool cars_inv3(const double (&m)[9], double (&o)[9]) {
    const double a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (!(std::fabs(det) > 1e-12)) return false;
    const double v[9] = {e * i - f * h, c * h - b * i, b * f - c * e, f * g - d * i, a * i - c * g,
                         c * d - a * f, d * h - e * g, b * g - a * h, a * e - b * d};
    for (int k = 0; k < 9; ++k) o[k] = v[k] / det;
    return true;
}
inline bool cars_aff_inv(const CarsAff& a, CarsAff& o) {
    if (!cars_inv3(a.r, o.r)) return false;
    for (int j = 0; j < 3; ++j) o.t[j] = -(o.r[3 * j] * a.t[0] + o.r[3 * j + 1] * a.t[1] + o.r[3 * j + 2] * a.t[2]);
    return true;
}
inline void cars_aff_apply(const CarsAff& a, const double (&p)[3], double (&o)[3]) {
    for (int j = 0; j < 3; ++j) o[j] = a.r[3 * j] * p[0] + a.r[3 * j + 1] * p[1] + a.r[3 * j + 2] * p[2] + a.t[j];
}
inline void cars_rot_apply(const double (&r)[9], const double (&p)[3], double (&o)[3]) {
    for (int j = 0; j < 3; ++j) o[j] = r[3 * j] * p[0] + r[3 * j + 1] * p[1] + r[3 * j + 2] * p[2];
}
// The rotation part's angle (scale taken out per column) and its axis (unit; 0 when the angle is ~0).
inline double cars_rot_angle_axis(const double (&m)[9], double (&axis)[3]) {
    double r[9];
    for (int k = 0; k < 3; ++k) {
        const double n = std::sqrt(m[k] * m[k] + m[3 + k] * m[3 + k] + m[6 + k] * m[6 + k]);
        for (int j = 0; j < 3; ++j) r[3 * j + k] = n > 0 ? m[3 * j + k] / n : 0;
    }
    const double tr = r[0] + r[4] + r[8];
    const double angle = std::acos(std::clamp((tr - 1) / 2, -1.0, 1.0));
    double a[3] = {r[7] - r[5], r[2] - r[6], r[3] - r[1]};
    double n = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (n < 1e-9 && angle > 1.0) {  // (near half a turn: the axis from the symmetric part's largest column)
        int k = r[0] >= r[4] && r[0] >= r[8] ? 0 : r[4] >= r[8] ? 1 : 2;
        for (int j = 0; j < 3; ++j) a[j] = r[3 * j + k] + (j == k ? 1.0 : 0.0);
        n = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    }
    for (int j = 0; j < 3; ++j) axis[j] = n > 1e-12 ? a[j] / n : 0;
    return angle;
}
inline double cars_len(const double (&v)[3]) {
    return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

// ---- What is learned (kept for the session) ----
enum class CarsMeshKind : uint8_t { None = 0, Static = 1, Own = 2, Part = 3, Body = 4, Wheel = 5, Unclassed = 6 };
struct CarsMeshInfo {
    CarsMeshKind kind = CarsMeshKind::None;
    uint32_t model = 0;  // body / wheel: the model's index + 1
    uint32_t group = 0;  // body / wheel: the helper's group
    // A wheel: its cylinder in its own space (radius the mean over the learnings), the axle and the hub.
    double radiusSum = 0;
    uint32_t radiusN = 0;
    float radius = 0, axis[3] = {1, 0, 0}, centre[3] = {};
    double hubOffset = 0;  // the hub's distance from the node's origin (the log's)
};
struct CarsModel {
    uint64_t bodyMesh = 0;
    uint32_t group = 0;
    bool wheels = false;  // learned with wheels at least once
    bool boxed = false;   // a box from its own hubs
    double mnSum[3] = {}, mxSum[3] = {};
    uint32_t boxN = 0;
    float centre[3] = {}, extents[3] = {};   // the body's volume in its space (boxed, or the convention's generic box)
    uint32_t sideAfter = 0, sideBefore = 0;  // learnings with its wheel draws after / before its body's
    uint32_t span = 0;                       // the longest run of one car's draws seen (draws)
    std::vector<uint64_t> bodyMeshes, wheelMeshes;  // (the census's bounds line)
    uint32_t learnings = 0;
    double hubs[4][3] = {};  // the last learning's hubs in the body's space (up to 4)
    uint32_t hubCount = 0;
    double radius = 0;           // its wheels' mean radius at the last learning
    bool sharedWithOwn = false;  // its body mesh is drawn by the player's car too: never handed
    // the side its wheels come: 1 after the body, -1 before, 0 not known or mixed
    int side() const { return sideAfter && !sideBefore ? 1 : sideBefore && !sideAfter ? -1 : 0; }
};
// Where a body's origin sits, from the near models: the hubs' centroid in the body's space, which axis is up (and its
// sign), forward and to the side, and the ground's height on the up axis.
struct CarsConvention {
    bool known = false;
    double c[3] = {}, ground = 0;  // sums until `n`, then means (cars_convention_mean)
    int up = 1, upSign = 1, fwd = 2, lat = 0;
    uint32_t n = 0;
    double cSum[3] = {}, groundSum = 0;
};
enum class CarsWheelMode { Unknown = 0, Parented = 1, OwnGroups = 2, None = 3 };
inline const char* cars_wheel_mode_name(CarsWheelMode m) {
    switch (m) {
        case CarsWheelMode::Parented:
            return "with their body as parent (a car's draws come together)";
        case CarsWheelMode::OwnGroups:
            return "without a parent, a group per wheel mesh (a car's draws interleave, each wheel position its own "
                   "mesh)";
        case CarsWheelMode::None:
            return "none: the body's volume moves the wheels (a car's draws interleave and wheel meshes repeat on a "
                   "car)";
        default:
            return "not measured yet";
    }
}
struct CarsKnowledge {
    std::unordered_map<uint64_t, CarsMeshInfo> meshes;
    std::vector<CarsModel> models;
    std::unordered_set<uint64_t> cbSets;  // the bound-buffer sets only moving draws had (the draw-time rule)
    CarsConvention conv;
    uint32_t objectSlot = 1;  // cbPerObject's vertex slot
    bool slotKnown = false;
    uint32_t nextGroup = 1;
    int contiguous = -1;    // -1 not measured, 0 no, 1 yes (every learning so far)
    int wheelsUnique = -1;  // each car's wheel meshes all different (every learning so far)
    uint32_t learnings = 0;
    CarsWheelMode mode() const {
        if (contiguous == 1) return CarsWheelMode::Parented;
        if (contiguous == 0) return wheelsUnique == 1 ? CarsWheelMode::OwnGroups : CarsWheelMode::None;
        return CarsWheelMode::Unknown;
    }
};

// The bound-buffer set of a recorded draw (cars_features' CbSet).
inline uint64_t cars_cbset(const CarsDraw& d) {
    return cars_features(d, CarsKind::CbSet).front();
}

// ---- One learning ----
struct CarsLearnCar {
    size_t body = SIZE_MAX;  // node index
    std::vector<size_t> nodes;
    double t[3] = {}, v[3] = {};
    double dist = 0;
    uint32_t wheels = 0;
    bool repBody = false;
    uint64_t bodyMesh = 0;
    uint32_t model = 0;                 // index + 1
    size_t first = SIZE_MAX, last = 0;  // its draws' place in the pass
    size_t bodyAt = SIZE_MAX;           // its body's representative draw
    std::vector<size_t> wheelAt;        // its wheels' representative draws
    std::vector<uint64_t> wheelMeshes;
    bool boxed = false;
    double track = 0, base = 0;
};
struct CarsLearnOut {
    uint64_t draws = 0, cls[4] = {};
    uint32_t nodes = 0, cars = 0, nearCars = 0, farCars = 0, modelsKnown = 0, modelsNew = 0;
    uint32_t bodies = 0, wheels = 0, wheelsRejected = 0, sharedWithOwn = 0, farModels = 0, boxedCars = 0;
    double radiusSum = 0, speedSum = 0, rateSum = 0;
    uint32_t radiusN = 0;
    double trackSum = 0, baseSum = 0, hubUpSum = 0, hubOffsetMax = 0;
    uint32_t boxN = 0;
    uint32_t contiguousCars = 0, checkedCars = 0, interleaved = 0, sideAfter = 0, sideBefore = 0, sideMixed = 0;
    uint32_t wheelCarsUnique = 0, wheelCars = 0;
    uint64_t ruleValues = 0, ruleOther = 0, otherDraws = 0, ruleStatic = 0;
    uint32_t slot = 0;
    std::string why;  // nothing learned: why
    std::vector<CarsLearnCar> carList;
};

inline uint64_t cars_mesh_key(const CarsDraw& d) {
    return cars_key(d, CarsId::Mesh, 0);
}
inline uint64_t cars_indices(const CarsDraw& d) {
    return static_cast<uint64_t>(d.count) * std::max<uint32_t>(1, d.instances);
}

inline void cars_convention_mean(CarsConvention& c) {
    if (!c.n) return;
    for (int k = 0; k < 3; ++k) c.c[k] = c.cSum[k] / c.n;
    c.ground = c.groundSum / c.n;
    c.known = true;
}

// A model's volume from its box sums, or the convention's generic box.
inline void cars_model_box(CarsModel& m, const CarsConvention& conv) {
    if (m.boxN) {
        for (int k = 0; k < 3; ++k) {
            const double mn = m.mnSum[k] / m.boxN, mx = m.mxSum[k] / m.boxN;
            m.centre[k] = static_cast<float>((mn + mx) / 2);
            m.extents[k] = static_cast<float>((mx - mn) / 2);
        }
        m.boxed = true;
        return;
    }
    m.boxed = false;
    if (!conv.known) {
        for (int k = 0; k < 3; ++k) m.centre[k] = m.extents[k] = 0;
        return;
    }
    double mn[3], mx[3];
    for (int k = 0; k < 3; ++k) mn[k] = mx[k] = conv.c[k];
    mn[conv.fwd] -= kCarsGenericBase / 2 + kCarsOverhangM;
    mx[conv.fwd] += kCarsGenericBase / 2 + kCarsOverhangM;
    mn[conv.lat] -= kCarsGenericTrack / 2 + kCarsSideM;
    mx[conv.lat] += kCarsGenericTrack / 2 + kCarsSideM;
    const double lo = conv.ground + kCarsFloorM, hi = conv.ground + kCarsTopM;  // (in the up axis's sign)
    mn[conv.up] = conv.upSign > 0 ? lo : -hi;
    mx[conv.up] = conv.upSign > 0 ? hi : -lo;
    for (int k = 0; k < 3; ++k) {
        m.centre[k] = static_cast<float>((mn[k] + mx[k]) / 2);
        m.extents[k] = static_cast<float>((mx[k] - mn[k]) / 2);
    }
}

// The learning: `in` the pair (a the first frame, b the second; their eye 0 scene draws, the world matrices by
// CarsDraw::world, cbCamera's positions, dt), `k` what is known (updated).
inline CarsLearnOut cars_learn(const CarsPairIn& in, CarsKnowledge& k) {
    CarsLearnOut out;
    const std::vector<CarsDraw>&a = in.a, &b = in.b;
    out.draws = b.size();
    const auto ok = [](const std::vector<CarsWorld>& w, int32_t i) {
        return i >= 0 && static_cast<size_t>(i) < w.size() && w[static_cast<size_t>(i)].ok;
    };
    // 1. Follow each draw of b to a: its mesh's draw in a nearest to it; class it.
    std::unordered_map<uint64_t, std::vector<size_t>> inA;
    for (size_t i = 0; i < a.size(); ++i)
        if (ok(in.wa, a[i].world)) inA[cars_mesh_key(a[i])].push_back(i);
    std::vector<CarsClass> cls(b.size(), CarsClass::Unknown);
    std::vector<CarsAff> affA(b.size()), affB(b.size());
    std::vector<std::array<double, 3>> vel(b.size());
    // (its mesh's draw in a nearest to `p`; SIZE_MAX none)
    const auto follow = [&](size_t j, const double (&p)[3]) {
        const auto it = inA.find(cars_mesh_key(b[j]));
        size_t best = SIZE_MAX;
        double bestD = 0;
        if (it == inA.end()) return best;
        for (size_t i : it->second) {
            double ta[3];
            cars_translation(in.wa[static_cast<size_t>(a[i].world)], ta);
            const double d =
                (ta[0] - p[0]) * (ta[0] - p[0]) + (ta[1] - p[1]) * (ta[1] - p[1]) + (ta[2] - p[2]) * (ta[2] - p[2]);
            if (best == SIZE_MAX || d < bestD) {
                best = i;
                bestD = d;
            }
        }
        return best;
    };
    std::vector<size_t> from(b.size(), SIZE_MAX);
    for (size_t j = 0; j < b.size(); ++j) {
        if (!in.camOk || !ok(in.wb, b[j].world)) continue;
        double tb[3];
        cars_translation(in.wb[static_cast<size_t>(b[j].world)], tb);
        from[j] = follow(j, tb);
    }
    // A moving draw again, from where the largest moving draw within kCarsPartM (its car's body, as a rule) came: a
    // repeated part (a front and a rear wheel of one mesh) moving more than half its spacing a frame then follows right.
    {
        std::vector<size_t> moving;
        for (size_t j = 0; j < b.size(); ++j)
            if (from[j] != SIZE_MAX &&
                !cars_same_world(in.wa[static_cast<size_t>(a[from[j]].world)], in.wb[static_cast<size_t>(b[j].world)]))
                moving.push_back(j);
        std::vector<size_t> again(b.size(), SIZE_MAX);
        for (size_t j : moving) {
            double tj[3];
            cars_translation(in.wb[static_cast<size_t>(b[j].world)], tj);
            size_t ref = j;
            for (size_t r : moving) {
                double tr[3];
                cars_translation(in.wb[static_cast<size_t>(b[r].world)], tr);
                const double d = (tr[0] - tj[0]) * (tr[0] - tj[0]) + (tr[1] - tj[1]) * (tr[1] - tj[1]) +
                                 (tr[2] - tj[2]) * (tr[2] - tj[2]);
                if (d <= kCarsPartM * kCarsPartM && cars_indices(b[r]) > cars_indices(b[ref])) ref = r;
            }
            double rb[3], ra[3], p[3];
            cars_translation(in.wb[static_cast<size_t>(b[ref].world)], rb);
            cars_translation(in.wa[static_cast<size_t>(a[from[ref]].world)], ra);
            for (int c = 0; c < 3; ++c) p[c] = tj[c] - (rb[c] - ra[c]);
            again[j] = follow(j, p);
        }
        for (size_t j : moving) from[j] = again[j];
    }
    for (size_t j = 0; j < b.size(); ++j) {
        if (from[j] == SIZE_MAX) continue;
        const size_t best = from[j];
        const CarsWorld& B = in.wb[static_cast<size_t>(b[j].world)];
        double tb[3];
        cars_translation(B, tb);
        const CarsWorld& A = in.wa[static_cast<size_t>(a[best].world)];
        affA[j] = cars_aff(A);
        affB[j] = cars_aff(B);
        if (cars_same_world(A, B)) {
            cls[j] = CarsClass::Static;
            continue;
        }
        double ta[3], relMove = 0, dist = 0;
        cars_translation(A, ta);
        for (int c = 0; c < 3; ++c) {
            const double ra = ta[c] - in.camA[c], rb = tb[c] - in.camB[c];
            relMove += (rb - ra) * (rb - ra);
            dist += rb * rb;
            vel[j][c] = in.dt > 0 ? (tb[c] - ta[c]) / in.dt : 0;
        }
        cls[j] = std::sqrt(dist) <= kCarsOwnReachM && std::sqrt(relMove) <= kCarsOwnSteadyM ? CarsClass::Own
                                                                                            : CarsClass::Other;
    }
    for (CarsClass c : cls) ++out.cls[static_cast<int>(c)];
    out.otherDraws = out.cls[static_cast<int>(CarsClass::Other)];
    // 2. The draw-time rule: the bound-buffer sets only moving draws have (strict: no static draw has them).
    {
        std::unordered_map<uint64_t, std::array<uint64_t, 4>> n;
        for (size_t j = 0; j < b.size(); ++j) ++n[cars_cbset(b[j])][static_cast<int>(cls[j])];
        for (const auto& kv : n)
            if (!kv.second[0] && kv.second[2]) {
                k.cbSets.insert(kv.first);
                ++out.ruleValues;
                out.ruleOther += kv.second[2];
            }
        for (size_t j = 0; j < b.size(); ++j)
            out.ruleStatic += cls[j] == CarsClass::Static && k.cbSets.count(cars_cbset(b[j])) ? 1 : 0;
    }
    // cbPerObject's slot: the vertex slot of the 80-byte buffer the moving draws bind most.
    {
        uint32_t votes[16] = {};
        for (size_t j = 0; j < b.size(); ++j)
            if (cls[j] == CarsClass::Other || cls[j] == CarsClass::Own)
                for (const CarsCb& c : b[j].cbs)
                    if (c.stage == 0 && c.bytes == kCarsObjectBytes && c.slot < 16) {
                        ++votes[c.slot];
                        break;
                    }
        uint32_t best = 0;
        for (uint32_t s = 1; s < 16; ++s) best = votes[s] > votes[best] ? s : best;
        if (votes[best]) {
            k.objectSlot = best;
            k.slotKnown = true;
        }
        out.slot = k.objectSlot;
    }
    // 3. Every mesh of b known from now on: its class (a mesh with own draws is the player's: never a representative).
    std::unordered_map<uint64_t, uint32_t> ownMesh;
    for (size_t j = 0; j < b.size(); ++j) {
        const uint64_t key = cars_mesh_key(b[j]);
        CarsMeshInfo& m = k.meshes[key];
        if (cls[j] == CarsClass::Own) ++ownMesh[key];
        if (m.kind == CarsMeshKind::Body || m.kind == CarsMeshKind::Wheel) continue;  // (learned before: kept)
        const CarsMeshKind now = cls[j] == CarsClass::Static  ? CarsMeshKind::Static
                                 : cls[j] == CarsClass::Own   ? CarsMeshKind::Own
                                 : cls[j] == CarsClass::Other ? CarsMeshKind::Part
                                                              : CarsMeshKind::Unclassed;
        if (m.kind == CarsMeshKind::None || m.kind == CarsMeshKind::Unclassed || now == CarsMeshKind::Own ||
            (now == CarsMeshKind::Part && m.kind == CarsMeshKind::Static))
            m.kind = now;
    }
    // 4. Nodes: other moving draws sharing one exact world matrix.
    struct Node {
        std::vector<size_t> draws;
        uint64_t indices = 0;
        CarsAff A, B;
        double t[3] = {}, v[3] = {};
        double rate = 0;  // rad/s against the world
        bool spinning = false;
        size_t car = SIZE_MAX;
    };
    std::vector<Node> nodes;
    {
        std::unordered_map<uint64_t, size_t> at;
        for (size_t j = 0; j < b.size(); ++j) {
            if (cls[j] != CarsClass::Other) continue;
            const CarsWorld& w = in.wb[static_cast<size_t>(b[j].world)];
            uint64_t h = 1469598103934665603ull;
            for (int i = 0; i < 12; ++i) {
                uint32_t u;
                std::memcpy(&u, &w.m[i], 4);
                h = cars_mix(h, u);
            }
            auto it = at.find(h);
            if (it == at.end()) {
                Node n;
                n.A = affA[j];
                n.B = affB[j];
                for (int c = 0; c < 3; ++c) {
                    n.t[c] = n.B.t[c];
                    n.v[c] = vel[j][c];
                }
                double rel[9], inv[9], ax[3];
                cars_inv3(n.A.r, inv);
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c) {
                        double s = 0;
                        for (int i = 0; i < 3; ++i) s += n.B.r[3 * r + i] * inv[3 * i + c];
                        rel[3 * r + c] = s;
                    }
                n.rate = in.dt > 0 ? cars_rot_angle_axis(rel, ax) / in.dt : 0;
                n.spinning = n.rate > kCarsSpinRate;
                nodes.push_back(n);
                it = at.emplace(h, nodes.size() - 1).first;
            }
            nodes[it->second].draws.push_back(j);
            nodes[it->second].indices += cars_indices(b[j]);
        }
    }
    out.nodes = static_cast<uint32_t>(nodes.size());
    const auto d2 = [](const double* p, const double* q) {
        return (p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]);
    };
    // 5. Cars: non-spinning nodes not dwarfed by a much larger one nearby; every node joins the nearest car moving alike.
    std::vector<CarsLearnCar>& cars = out.carList;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].spinning) continue;
        bool dwarfed = false;
        for (size_t o = 0; o < nodes.size() && !dwarfed; ++o)
            dwarfed = o != i && !nodes[o].spinning && nodes[o].indices > 2 * nodes[i].indices &&
                      d2(nodes[o].t, nodes[i].t) <= kCarsBodyNearM * kCarsBodyNearM;
        if (dwarfed) continue;
        CarsLearnCar c;
        c.body = i;
        for (int q = 0; q < 3; ++q) {
            c.t[q] = nodes[i].t[q];
            c.v[q] = nodes[i].v[q];
        }
        const double cam[3] = {in.camB[0], in.camB[1], in.camB[2]};
        c.dist = std::sqrt(d2(c.t, cam));
        nodes[i].car = cars.size();
        cars.push_back(c);
    }
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].car != SIZE_MAX) continue;
        size_t best = SIZE_MAX;
        double bestD = 0;
        for (size_t c = 0; c < cars.size(); ++c) {
            const double d = d2(nodes[i].t, cars[c].t), dv = d2(nodes[i].v, cars[c].v);
            if (d > kCarsJoinM * kCarsJoinM || dv > kCarsJoinMps * kCarsJoinMps) continue;
            if (best == SIZE_MAX || d < bestD) {
                best = c;
                bestD = d;
            }
        }
        nodes[i].car = best;
    }
    for (size_t i = 0; i < nodes.size(); ++i)
        if (nodes[i].car != SIZE_MAX) cars[nodes[i].car].nodes.push_back(i);
    out.cars = static_cast<uint32_t>(cars.size());
    // Rep: of a node's meshes, the one with the most indices drawn once in the node (not instanced).
    const auto rep = [&](const Node& n, size_t& at) {
        std::unordered_map<uint64_t, uint32_t> count;
        for (size_t j : n.draws) ++count[cars_mesh_key(b[j])];
        uint64_t most = 0, key = 0;
        at = SIZE_MAX;
        for (size_t j : n.draws) {
            const uint64_t mk = cars_mesh_key(b[j]);
            if (count[mk] != 1 || b[j].instances > 1 || ownMesh.count(mk)) continue;
            if (cars_indices(b[j]) > most) {
                most = cars_indices(b[j]);
                key = mk;
                at = j;
            }
        }
        return key;
    };
    // 6. Per car: its wheels, its representatives, its box.
    const double upW[3] = {0, 1, 0};
    std::vector<uint32_t> seenModel(k.models.size() + cars.size() + 1, 0);
    for (CarsLearnCar& car : cars) {
        const Node& body = nodes[car.body];
        for (size_t n : car.nodes)
            for (size_t j : nodes[n].draws) {
                car.first = std::min(car.first, j);
                car.last = std::max(car.last, j);
            }
        car.bodyMesh = rep(body, car.bodyAt);
        car.repBody = car.bodyAt != SIZE_MAX;
        if (!car.repBody) continue;
        CarsAff bodyInvA, bodyInvB;
        if (!cars_aff_inv(body.A, bodyInvA) || !cars_aff_inv(body.B, bodyInvB)) {
            car.repBody = false;
            continue;
        }
        // The body's up axis (world y in its space).
        double ub[3];
        cars_rot_apply(bodyInvB.r, upW, ub);
        const double ul = cars_len(ub);
        int up = 0;
        for (int q = 1; q < 3; ++q) up = std::fabs(ub[q]) > std::fabs(ub[up]) ? q : up;
        const bool level = ul > 0 && std::fabs(ub[up]) / ul >= kCarsUpMin;
        const int upSign = ub[up] >= 0 ? 1 : -1;
        const double travel = std::sqrt(d2(body.A.t, body.B.t));
        struct Wheel {
            double hub[3], axisW[3], centreW[3], axisB[3], radius, angle, offset;
            uint64_t mesh;
            size_t at;
        };
        std::vector<Wheel> wheels;
        for (size_t n : car.nodes) {
            if (n == car.body) continue;
            const Node& p = nodes[n];
            const CarsAff relA = cars_aff_mul(bodyInvA, p.A), relB = cars_aff_mul(bodyInvB, p.B);
            CarsAff relAInv;
            if (!cars_aff_inv(relA, relAInv)) continue;
            const CarsAff D = cars_aff_mul(relB, relAInv);  // the part's motion in the body's space between the frames
            double axB[3];
            const double angle = cars_rot_angle_axis(D.r, axB);
            if (!(angle >= kCarsSpinMinRad)) continue;
            if (angle > kCarsSpinMaxRad || travel < kCarsTravelMinM) {
                ++out.wheelsRejected;
                continue;
            }
            const double radius = travel / angle;
            // The axle in the part's own space, and the point of it nearest the part's origin: (RB - RA) x = tA - tB.
            double M[9], rhs[3], MtM[9], Mtb[3], inv[9], x[3];
            for (int q = 0; q < 9; ++q) M[q] = relB.r[q] - relA.r[q];
            for (int q = 0; q < 3; ++q) rhs[q] = relA.t[q] - relB.t[q];
            for (int r = 0; r < 3; ++r) {
                Mtb[r] = 0;
                for (int i = 0; i < 3; ++i) Mtb[r] += M[3 * i + r] * rhs[i];
                for (int c = 0; c < 3; ++c) {
                    double s = 0;
                    for (int i = 0; i < 3; ++i) s += M[3 * i + r] * M[3 * i + c];
                    MtM[3 * r + c] = s + (r == c ? 1e-9 : 0);
                }
            }
            if (!cars_inv3(MtM, inv)) continue;
            cars_rot_apply(inv, Mtb, x);
            double hub[3];
            cars_aff_apply(relB, x, hub);
            // The axle across the body (to its side), and the hub off its centre line: a road wheel.
            int lat = 0;
            for (int q = 1; q < 3; ++q) lat = std::fabs(axB[q]) > std::fabs(axB[lat]) ? q : lat;
            if (!level || lat == up || std::fabs(hub[lat]) < kCarsHubSideMin || radius < kCarsRadiusRawMin ||
                radius > kCarsRadiusRawMax) {
                ++out.wheelsRejected;
                continue;
            }
            Wheel w;
            for (int q = 0; q < 3; ++q) {
                w.hub[q] = hub[q];
                w.centreW[q] = x[q];
                w.axisB[q] = axB[q];
            }
            double relBInv[9];
            if (!cars_inv3(relB.r, relBInv)) continue;
            cars_rot_apply(relBInv, axB, w.axisW);
            const double al = cars_len(w.axisW);
            for (double& q : w.axisW) q = al > 0 ? q / al : 0;
            w.radius = radius;
            w.angle = angle;
            w.offset = cars_len(x);
            w.mesh = rep(p, w.at);
            if (w.at == SIZE_MAX) continue;
            out.speedSum += in.dt > 0 ? travel / in.dt : 0;
            out.rateSum += in.dt > 0 ? angle / in.dt : 0;
            wheels.push_back(w);
        }
        // The model (by the body's representative mesh); a body mesh the player's car draws too: never handed.
        uint32_t mi = 0;
        for (size_t m = 0; m < k.models.size(); ++m)
            if (k.models[m].bodyMesh == car.bodyMesh) mi = static_cast<uint32_t>(m + 1);
        if (!mi) {
            CarsModel nm;
            nm.bodyMesh = car.bodyMesh;
            nm.group = k.nextGroup++;
            k.models.push_back(nm);
            mi = static_cast<uint32_t>(k.models.size());
            ++out.modelsNew;
        }
        car.model = mi;
        CarsModel& model = k.models[mi - 1];
        if (seenModel.size() < k.models.size() + 1) seenModel.resize(k.models.size() + 1, 0);
        ++seenModel[mi];
        CarsMeshInfo& bm = k.meshes[car.bodyMesh];
        bm.kind = CarsMeshKind::Body;
        bm.model = mi;
        bm.group = model.group;
        ++out.bodies;
        if (std::find(model.bodyMeshes.begin(), model.bodyMeshes.end(), car.bodyMesh) == model.bodyMeshes.end())
            for (size_t j : body.draws) {
                const uint64_t mk = cars_mesh_key(b[j]);
                if (model.bodyMeshes.size() < 64 &&
                    std::find(model.bodyMeshes.begin(), model.bodyMeshes.end(), mk) == model.bodyMeshes.end())
                    model.bodyMeshes.push_back(mk);
            }
        // Wheels: each representative mesh's cylinder (the radius averaged over the learnings).
        double hubs[8][3];
        uint32_t nh = 0;
        double rsum = 0;
        for (const Wheel& w : wheels) {
            CarsMeshInfo& wm = k.meshes[w.mesh];
            if (wm.kind != CarsMeshKind::Wheel) {
                wm = CarsMeshInfo();
                wm.kind = CarsMeshKind::Wheel;
                wm.model = mi;
                wm.group = k.nextGroup++;
            }
            const double r = std::clamp(w.radius, kCarsRadiusMin, kCarsRadiusMax);
            wm.radiusSum += r;
            ++wm.radiusN;
            wm.radius = static_cast<float>(wm.radiusSum / wm.radiusN);
            for (int q = 0; q < 3; ++q) {
                wm.axis[q] = static_cast<float>(w.axisW[q]);
                wm.centre[q] = static_cast<float>(w.centreW[q]);
            }
            wm.hubOffset = w.offset;
            out.hubOffsetMax = std::max(out.hubOffsetMax, w.offset);
            if (std::find(model.wheelMeshes.begin(), model.wheelMeshes.end(), w.mesh) == model.wheelMeshes.end() &&
                model.wheelMeshes.size() < 16)
                model.wheelMeshes.push_back(w.mesh);
            if (nh < 8) {
                for (int q = 0; q < 3; ++q) hubs[nh][q] = w.hub[q];
                ++nh;
            }
            rsum += r;
            out.radiusSum += r;
            ++out.radiusN;
            ++out.wheels;
            car.wheelAt.push_back(w.at);
            car.wheelMeshes.push_back(w.mesh);
        }
        car.wheels = static_cast<uint32_t>(wheels.size());
        model.learnings += seenModel[mi] == 1 ? 1 : 0;
        if (!car.wheels) {
            ++out.farCars;
            continue;
        }
        ++out.nearCars;
        model.wheels = true;
        const double radius = rsum / car.wheels;
        model.radius = radius;
        // The box from the hubs: the axle across (lat), the wheelbase along the other level axis (fwd).
        int lat = 0;
        double axSum[3] = {};
        for (const Wheel& w : wheels)
            for (int q = 0; q < 3; ++q) axSum[q] += std::fabs(w.axisB[q]);
        for (int q = 1; q < 3; ++q) lat = axSum[q] > axSum[lat] ? q : lat;
        const int fwd = 3 - up - lat;
        double mn[3], mx[3], hubUp = 0, cen[3] = {};
        for (int q = 0; q < 3; ++q) {
            mn[q] = 1e30;
            mx[q] = -1e30;
        }
        for (uint32_t h = 0; h < nh; ++h) {
            for (int q = 0; q < 3; ++q) {
                mn[q] = std::min(mn[q], hubs[h][q]);
                mx[q] = std::max(mx[q], hubs[h][q]);
                cen[q] += hubs[h][q] / nh;
            }
            hubUp += upSign * hubs[h][up] / nh;
        }
        model.hubCount = std::min<uint32_t>(nh, 4);
        for (uint32_t h = 0; h < model.hubCount; ++h)
            for (int q = 0; q < 3; ++q) model.hubs[h][q] = hubs[h][q];
        car.track = mx[lat] - mn[lat];
        car.base = mx[fwd] - mn[fwd];
        if (nh < 3 || car.track < 1.0 || car.base < 1.5 || fwd == up) continue;  // (no box from these hubs)
        car.boxed = true;
        ++out.boxedCars;
        const double ground = hubUp - radius;
        double bmn[3], bmx[3];
        bmn[fwd] = mn[fwd] - kCarsOverhangM;
        bmx[fwd] = mx[fwd] + kCarsOverhangM;
        bmn[lat] = mn[lat] - kCarsSideM;
        bmx[lat] = mx[lat] + kCarsSideM;
        bmn[up] = upSign > 0 ? ground + kCarsFloorM : -(ground + kCarsTopM);
        bmx[up] = upSign > 0 ? ground + kCarsTopM : -(ground + kCarsFloorM);
        for (int q = 0; q < 3; ++q) {
            model.mnSum[q] += bmn[q];
            model.mxSum[q] += bmx[q];
        }
        ++model.boxN;
        out.trackSum += car.track;
        out.baseSum += car.base;
        out.hubUpSum += hubUp - ground;
        ++out.boxN;
        // The convention: the hubs' centroid and the ground against the body's origin.
        CarsConvention& cv = k.conv;
        for (int q = 0; q < 3; ++q) cv.cSum[q] += cen[q];
        cv.groundSum += ground;
        cv.up = up;
        cv.upSign = upSign;
        cv.fwd = fwd;
        cv.lat = lat;
        ++cv.n;
    }
    // 7. Contiguity: a car's draws between its first and last hold no other car's representative draws; its wheels'
    // side of its body; and whether a car's wheel meshes are all different.
    std::vector<std::pair<size_t, size_t>> reps;  // (draw, car)
    for (size_t c = 0; c < cars.size(); ++c) {
        if (cars[c].bodyAt != SIZE_MAX) reps.emplace_back(cars[c].bodyAt, c);
        for (size_t w : cars[c].wheelAt) reps.emplace_back(w, c);
    }
    for (size_t c = 0; c < cars.size(); ++c) {
        CarsLearnCar& car = cars[c];
        if (!car.wheels || !car.repBody) continue;
        ++out.checkedCars;
        bool alone = true;
        for (const auto& r : reps) alone = alone && !(r.second != c && r.first > car.first && r.first < car.last);
        out.contiguousCars += alone ? 1 : 0;
        out.interleaved += alone ? 0 : 1;
        bool after = true, before = true;
        for (size_t w : car.wheelAt) {
            after = after && w > car.bodyAt;
            before = before && w < car.bodyAt;
        }
        CarsModel& m = k.models[car.model - 1];
        if (after)
            ++m.sideAfter, ++out.sideAfter;
        else if (before)
            ++m.sideBefore, ++out.sideBefore;
        else
            ++out.sideMixed, ++m.sideAfter, ++m.sideBefore;
        m.span = std::max<uint32_t>(m.span, static_cast<uint32_t>(car.last - car.first + 1));
        ++out.wheelCars;
        std::vector<uint64_t> ws = car.wheelMeshes;
        std::sort(ws.begin(), ws.end());
        out.wheelCarsUnique += std::unique(ws.begin(), ws.end()) == ws.end() ? 1 : 0;
    }
    if (out.checkedCars) {
        const bool contiguous = out.interleaved == 0 && out.sideMixed == 0;
        k.contiguous = k.contiguous == 0 ? 0 : (contiguous ? 1 : 0);
        const bool unique = out.wheelCarsUnique == out.wheelCars;
        k.wheelsUnique = k.wheelsUnique == 0 ? 0 : (unique ? 1 : 0);
    }
    // 8. The models' volumes (the convention for those without a box of their own).
    cars_convention_mean(k.conv);
    for (CarsModel& m : k.models) {
        cars_model_box(m, k.conv);
        m.sharedWithOwn = ownMesh.count(m.bodyMesh) != 0 || m.sharedWithOwn;
    }
    for (const CarsModel& m : k.models) {
        out.farModels += m.wheels ? 0 : 1;
        out.sharedWithOwn += m.sharedWithOwn ? 1 : 0;
    }
    out.modelsKnown = static_cast<uint32_t>(k.models.size());
    ++k.learnings;
    if (!out.otherDraws)
        out.why = "no other moving draw";
    else if (!out.bodies)
        out.why = "no car's body had a representative draw";
    return out;
}

// ---- Per frame: the representative draws into the helper's volumes ----
struct CarsRec {
    bool wheel = false;
    uint64_t mesh = 0;
    uint32_t slot = 0;  // its world matrix's place in the mod's buffer
    uint32_t draw = 0;  // its place in eye 0's scene pass
};
struct CarsVolStats {
    uint32_t bodies = 0, wheels = 0, parented = 0, droppedNoParent = 0, droppedCap = 0, droppedUnboxed = 0;
    uint32_t droppedOwn = 0, droppedMode = 0;
};
// `recs` in draw order. Bodies first (draw order), then wheels; at most kCarsMaxVolumes; matrix = slot + 1.
inline std::vector<SqvfrVectorsVolume> cars_volumes(const std::vector<CarsRec>& recs, const CarsKnowledge& k,
                                                    CarsVolStats& st) {
    std::vector<SqvfrVectorsVolume> out;
    std::vector<int> bodyIndex(recs.size(), -1);  // a body rec's volume index
    const CarsWheelMode mode = k.mode();
    const auto info = [&](uint64_t mesh) -> const CarsMeshInfo* {
        const auto it = k.meshes.find(mesh);
        return it == k.meshes.end() ? nullptr : &it->second;
    };
    for (size_t i = 0; i < recs.size(); ++i) {
        if (recs[i].wheel) continue;
        const CarsMeshInfo* m = info(recs[i].mesh);
        if (!m || m->kind != CarsMeshKind::Body || !m->model || m->model > k.models.size()) continue;
        const CarsModel& model = k.models[m->model - 1];
        if (model.sharedWithOwn) {
            ++st.droppedOwn;
            continue;
        }
        if (model.extents[0] <= 0 || model.extents[1] <= 0 || model.extents[2] <= 0) {
            ++st.droppedUnboxed;
            continue;
        }
        if (out.size() >= kCarsMaxVolumes) {
            ++st.droppedCap;
            continue;
        }
        SqvfrVectorsVolume v = {};
        v.size = sizeof(SqvfrVectorsVolume);
        v.shape = SQVFR_VOLUME_BOX;
        v.group = model.group;
        for (int q = 0; q < 3; ++q) {
            v.centre[q] = model.centre[q];
            v.extents[q] = model.extents[q];
        }
        v.axis[0] = 1;
        v.matrix = recs[i].slot + 1;
        bodyIndex[i] = static_cast<int>(out.size());
        out.push_back(v);
        ++st.bodies;
    }
    for (size_t i = 0; i < recs.size(); ++i) {
        if (!recs[i].wheel) continue;
        const CarsMeshInfo* m = info(recs[i].mesh);
        if (!m || m->kind != CarsMeshKind::Wheel || !m->model || m->model > k.models.size() || m->radius <= 0) continue;
        const CarsModel& model = k.models[m->model - 1];
        if (mode != CarsWheelMode::Parented && mode != CarsWheelMode::OwnGroups) {
            ++st.droppedMode;
            continue;
        }
        if (model.sharedWithOwn) {
            ++st.droppedOwn;
            continue;
        }
        uint32_t parent = 0;
        if (mode == CarsWheelMode::Parented) {
            // Its body: the body draw of its own run (the side the learnings saw), of its model, within the run's span.
            const int side = model.side();
            int found = -1;
            if (side > 0) {
                for (size_t p = i; p-- > 0;)
                    if (!recs[p].wheel) {
                        found = static_cast<int>(p);
                        break;
                    }
            } else if (side < 0) {
                for (size_t p = i + 1; p < recs.size(); ++p)
                    if (!recs[p].wheel) {
                        found = static_cast<int>(p);
                        break;
                    }
            }
            const CarsMeshInfo* pm = found >= 0 ? info(recs[static_cast<size_t>(found)].mesh) : nullptr;
            const uint32_t gap = found >= 0 ? (recs[static_cast<size_t>(found)].draw > recs[i].draw
                                                   ? recs[static_cast<size_t>(found)].draw - recs[i].draw
                                                   : recs[i].draw - recs[static_cast<size_t>(found)].draw)
                                            : 0;
            if (!pm || pm->model != m->model || bodyIndex[static_cast<size_t>(found)] < 0 ||
                gap > model.span + model.span / 2 + 8) {
                ++st.droppedNoParent;
                continue;
            }
            parent = static_cast<uint32_t>(bodyIndex[static_cast<size_t>(found)]) + 1;
        }
        if (out.size() >= kCarsMaxVolumes) {
            ++st.droppedCap;
            continue;
        }
        SqvfrVectorsVolume v = {};
        v.size = sizeof(SqvfrVectorsVolume);
        v.shape = SQVFR_VOLUME_CYLINDER;
        v.group = m->group;
        for (int q = 0; q < 3; ++q) {
            v.centre[q] = m->centre[q];
            v.axis[q] = m->axis[q];
        }
        v.extents[0] = static_cast<float>(m->radius * kCarsWheelMargin);
        v.extents[1] = static_cast<float>(m->radius * kCarsWheelHalfWidth);
        v.extents[2] = v.extents[0];
        v.matrix = recs[i].slot + 1;
        v.parent = parent;
        out.push_back(v);
        ++st.wheels;
        st.parented += parent ? 1 : 0;
    }
    return out;
}

// ---- When to learn ----
struct CarsTrigger {
    double lastS = -1e9;  // the last learning's start (seconds)
    uint32_t streak = 0;  // frames in a row with kCarsUncoveredMin uncovered draws or more
};
// A learning now? `why` says what asked for it.
inline bool cars_should_learn(CarsTrigger& t, uint64_t sceneFrame, double nowS, uint32_t uncovered,
                              const CarsKnowledge& k, bool busy, std::string& why) {
    t.streak = uncovered >= kCarsUncoveredMin ? t.streak + 1 : 0;
    if (busy || sceneFrame < kCarsLearnFirst || nowS - t.lastS < kCarsLearnGapS) return false;
    if (!k.learnings) {
        why = "the session's first";
    } else if (k.models.empty()) {
        if (nowS - t.lastS < kCarsRetryS) return false;
        why = printf_string("no car model known yet (every %.0f s until one is)", kCarsRetryS);
    } else if (t.streak >= kCarsUncoveredFrames) {
        why = printf_string("%u moving-candidate draws of meshes not known yet in each of %u frames", uncovered,
                            t.streak);
    } else {
        return false;
    }
    t.lastS = nowS;
    t.streak = 0;
    return true;
}

// ---- The session's tallies ----
struct CarsHist {  // a median over frames, counts 0..1023
    std::vector<uint32_t> n = std::vector<uint32_t>(1024, 0);
    uint64_t frames = 0;
    void add(uint32_t v) {
        ++n[std::min<uint32_t>(v, 1023)];
        ++frames;
    }
    uint32_t median() const {
        uint64_t seen = 0;
        for (uint32_t v = 0; v < n.size(); ++v) {
            seen += n[v];
            if (seen * 2 > frames) return v;
        }
        return 0;
    }
};
struct CarsTally {
    CarsHist volumes, wheels, uncovered;
    uint64_t calls[2] = {}, callsWithVolumes[2] = {}, taken[2] = {}, skipped[2] = {};
    uint64_t lateCalls = 0, paired = 0, jumped = 0, unpaired = 0, noInverse = 0, throughParent = 0;
    uint64_t copies = 0, lookups = 0, ruleChecks = 0, framesOn = 0, framesLearning = 0;
    double cpuMs = 0;
    uint64_t cpuPasses = 0;
    uint32_t lastCars = 0;  // other cars at the last learning
    double pairedPct() const {
        const uint64_t all = paired + jumped + unpaired + noInverse;
        return all ? 100.0 * static_cast<double>(paired) / static_cast<double>(all) : 0.0;
    }
};

inline constexpr double kCarsObjectFitPass = 60.0;    // % of object texels the helper's vectors fit
inline constexpr uint64_t kCarsObjectJudgedMin = 30;  // object texels the verdict needs
inline constexpr double kCarsPairedPass = 50.0;       // % of volumes paired (the helper's late counts)
inline constexpr double kCarsControlGap = 20.0;       // the world's fit there at least this far below the objects'
inline constexpr double kCarsControlMax = 50.0;       // ... and at most this

inline const char* cars_contiguous_text(int c) {
    return c == 1 ? "yes" : c == 0 ? "no" : "unknown";
}

inline std::string cars_gate_objects(const CarsKnowledge& k, const CarsTally& t, const FgenFitTally& f, bool& pass) {
    const double obj = fgen_pct(f.objectFit, f.objectJudged), wld = fgen_pct(f.objectWorldFit, f.objectJudged);
    std::string failed, note;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    const bool noCar = k.learnings && !t.lastCars && k.models.empty();
    if (!k.learnings)
        fail("no learning ran (a session shorter than the first learning?)");
    else if (noCar)
        note = " (no other car moved in this session: nothing to judge)";
    else {
        if (k.models.empty()) fail("no car model learned");
        if (!t.volumes.frames || !t.volumes.median()) fail("no volumes handed in most frames");
        if (t.lateCalls && t.pairedPct() < kCarsPairedPass) fail(printf_string("paired below %.0f%%", kCarsPairedPass));
        if (f.objectJudged < kCarsObjectJudgedMin)
            fail(printf_string("%llu object texels judged, %llu needed",
                               static_cast<unsigned long long>(f.objectJudged),
                               static_cast<unsigned long long>(kCarsObjectJudgedMin)));
        else if (obj < kCarsObjectFitPass)
            fail(printf_string("object_fit below %.0f", kCarsObjectFitPass));
    }
    pass = failed.empty();
    return printf_string(
        "ac gate fg-objects: models=%zu cars_seen=%u volumes=%u paired=%.1f wheels=%u object_fit=%.1f "
        "world_fit_there=%.1f object_judged=%llu contiguous=%s uncovered=%u -> %s%s",
        k.models.size(), t.lastCars, t.volumes.median(), t.pairedPct(), t.wheels.median(), obj, wld,
        static_cast<unsigned long long>(f.objectJudged), cars_contiguous_text(k.contiguous), t.uncovered.median(),
        pass ? "PASS" : ("CHECK (" + failed + ")").c_str(), pass ? note.c_str() : "");
}

// The control: the world's vectors on the same texels must fit clearly worse.
inline std::string cars_gate_objects_control(const CarsKnowledge& k, const CarsTally& t, const FgenFitTally& f,
                                             bool& failedAsItMust) {
    const double obj = fgen_pct(f.objectFit, f.objectJudged), wld = fgen_pct(f.objectWorldFit, f.objectJudged);
    const bool noCar = k.learnings && !t.lastCars && k.models.empty();
    failedAsItMust = f.objectJudged >= kCarsObjectJudgedMin && wld <= kCarsControlMax && wld <= obj - kCarsControlGap;
    return printf_string(
        "ac gate fg-objects control: world_fit_there=%.1f (the world's vectors on the object texels; the objects' fit "
        "%.1f; fails as it must at %.0f or below and %.0f under the objects') object_judged=%llu -> %s",
        wld, obj, kCarsControlMax, kCarsControlGap, static_cast<unsigned long long>(f.objectJudged),
        failedAsItMust ? "FAIL as it must"
        : noCar        ? "SKIP (no other car moved in this session)"
        : f.objectJudged < kCarsObjectJudgedMin
            ? printf_string("CHECK (%llu object texels judged, %llu needed)",
                            static_cast<unsigned long long>(f.objectJudged),
                            static_cast<unsigned long long>(kCarsObjectJudgedMin))
                  .c_str()
            : "CHECK (the world's vectors fit the moving cars about as well: the volumes add nothing there)");
}

}  // namespace acmod
