// Assetto Corsa's mod, 0.9.14 (0.9.16: see cars_spin_pick): other cars' own motion through the core's vector helper (moving volumes), the pure parts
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
//    is told by one hash lookup.
// 0.9.15: models do NOT share one axis convention (some are y-up and long along z, others z-up and long along y), so
// nothing is carried from one model to another. A model's body volume comes, in this order, from the union of its body
// node's meshes' bounds (read back by the mod, mod_cars_live.cpp), else from its own hubs, else it has none (the world's
// vectors). Its up axis is the object axis its body's world matrix maps closest to world up (+y); the box's floor sits
// kCarsFloorM above the ground (the wheels' lowest point, else the bounds' lowest). Wheels: found by spin at any
// learning (merged over learnings) or by shape once their node's bounds are read (a cylinder of a wheel's size at a
// corner of the body, mirrored); one volume per hub position (the largest: a brake disc inside a wheel is left out).
// Learnings repeat every kCarsCompleteS while a model seen isn't complete (its body's bounds read, four wheels or the
// same answer three times), capped after the first minute.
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
inline constexpr double kCarsCompleteS = 5.0;         // while a model seen is incomplete: a learning this often ...
inline constexpr double kCarsBurstS = 60.0;           // ... freely for this long after the first model was found,
inline constexpr uint32_t kCarsCompleteMax = 12;      // ... then at most this many more a session
// 0.9.22, the budget's other two ends: with no model known (a session alone on track) a retry every kCarsRetryS at most
// kCarsRetryMax times, then only on unknown moving draws; those (a car the mod can't measure stays unknown) at most
// kCarsUncoveredMax times outside the first minute's burst. After that a session learns nothing more.
inline constexpr uint32_t kCarsRetryMax = 8;
inline constexpr uint32_t kCarsUncoveredMax = 12;
inline constexpr uint32_t kCarsSettle = 3;            // learnings giving a model the same wheels: settled
inline constexpr uint32_t kCarsPartTriggerMax = 6;    // an incomplete model's parts count as uncovered until then
inline constexpr double kCarsNoVolumeAfterS = 20.0;   // the gate's no_volume counts from this long after a model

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
inline constexpr uint32_t kCarsMaxVolumes = SQVFR_VECTORS_MAX_VOLUMES;
// 0.9.15: volumes from the meshes' bounds (metres; a model's own units are these over its world matrix's scale).
inline constexpr double kCarsPadM = 0.03;        // a body box from its meshes, padded on every side but the floor
inline constexpr double kCarsWheelPadM = 0.02;   // a wheel cylinder's half width, padded
inline constexpr double kCarsShareMin = 0.8;     // the body node's indices read for a box from its meshes ...
inline constexpr double kCarsShareAllMin = 0.5;  // ... or this once every mesh of it was tried
inline constexpr double kCarsAxleDot = 0.9;      // the bounds' thinnest axis this close to the spin's axle
inline constexpr double kCarsHubSameM = 0.15;    // two wheel nodes this close: one hub position (a disc in a wheel)
inline constexpr double kCarsHubHeightM = 0.25;  // a spinning node's hub this far off the car's other hubs: not one
inline constexpr double kCarsWheelDMin = 0.5, kCarsWheelDMax = 0.85;  // a wheel by shape: its diameter ...
inline constexpr double kCarsWheelWMin = 0.15, kCarsWheelWMax = 0.5;  // ... its width
inline constexpr double kCarsRoundTol = 0.15;                         // its two large extents within this of each other
inline constexpr double kCarsCornerFwdM = 0.6;   // its hub this far from the body's middle along it ...
inline constexpr double kCarsGroundTolM = 0.12;  // ... at its radius above the ground within this
inline constexpr double kCarsMirrorM = 0.3;      // a mirror wheel at the same place along the car within this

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

// ---- 0.9.16: a spinning part's true spin a frame and its radius ----
// The angle read from two frames' matrices lies in [0, pi]: a wheel turning more than that a frame (about 20 m/s at 30
// frames a second for a 0.33 m wheel) reads aliased, and 0.9.14's rule (at most kCarsSpinMaxRad, travel over it within
// the raw range) refused every wheel of a car at speed. Rolling fixes the sense of the spin: the axle points along up x
// travel (body space), so the angle about that axis is theta or 2 pi - theta, plus whole turns; the turns are the ones
// whose radius falls in the clamp's range (the one nearest kCarsRadiusTypical when several do). Unclear sense (the axle
// along the travel) or no turn fitting: 0.9.14's rule as it was.
inline constexpr double kCarsRollDirMin = 0.5;      // |cos| of the axle against up x travel for a sense
inline constexpr double kCarsRadiusTypical = 0.33;  // a road wheel (only to choose between turns)
inline constexpr int kCarsTurnsMax = 4;             // whole turns a frame tried
enum class CarsSpinWhy : uint8_t { Ok = 0, Fast = 1, Radius = 2 };
struct CarsSpinPick {
    bool ok = false;
    bool unwrapped = false;  // the angle from the rolling sense (else 0.9.14's rule)
    double angle = 0, radius = 0;
    int turns = 0, fits = 0;  // whole turns added; turns whose radius fitted
    CarsSpinWhy why = CarsSpinWhy::Ok;
};
// `theta` the angle read (0..pi), `dirDot` the cosine of the read axis against up x travel (0: unknown), `travel` the
// body's travel a frame (metres).
inline CarsSpinPick cars_spin_pick(double theta, double dirDot, double travel) {
    constexpr double kTwoPi = 6.283185307179586;
    CarsSpinPick p;
    if (std::fabs(dirDot) >= kCarsRollDirMin && travel > 0) {
        const double base = dirDot > 0 ? theta : kTwoPi - theta;
        double best = 0;
        for (int n = 0; n <= kCarsTurnsMax; ++n) {
            const double a = base + kTwoPi * n;
            if (a <= 0) continue;
            const double r = travel / a;
            if (r < kCarsRadiusMin || r > kCarsRadiusMax) continue;
            ++p.fits;
            if (!p.unwrapped || std::fabs(r - kCarsRadiusTypical) < std::fabs(best - kCarsRadiusTypical)) {
                p.unwrapped = true;
                p.angle = a;
                p.turns = n;
                best = r;
            }
        }
        if (p.unwrapped) {
            p.ok = true;
            p.radius = best;
            return p;
        }
    }
    // 0.9.14's rule
    if (theta > kCarsSpinMaxRad) {
        p.why = CarsSpinWhy::Fast;
        return p;
    }
    p.angle = theta;
    p.radius = theta > 0 ? travel / theta : 0;
    if (p.radius < kCarsRadiusRawMin || p.radius > kCarsRadiusRawMax) {
        p.why = CarsSpinWhy::Radius;
        return p;
    }
    p.ok = true;
    return p;
}

// ---- What is learned (kept for the session) ----
enum class CarsMeshKind : uint8_t { None = 0, Static = 1, Own = 2, Part = 3, Body = 4, Wheel = 5, Unclassed = 6 };
// 0.9.15: a mesh's bounds as the reader has them (mod_cars_live.cpp).
enum class CarsBoundsState : uint8_t { None = 0, Wanted = 1, InFlight = 2, Ok = 3, Failed = 4 };
struct CarsMeshInfo {
    CarsMeshKind kind = CarsMeshKind::None;
    uint32_t model = 0;  // body / wheel (0.9.15: and any part of a car): the model's index + 1
    uint32_t group = 0;  // body / wheel: the helper's group
    // A wheel: its cylinder in its own space (radius the mean over the learnings), the axle and the hub.
    double radiusSum = 0;
    uint32_t radiusN = 0;
    float radius = 0, axis[3] = {1, 0, 0}, centre[3] = {};
    double hubOffset = 0;  // the hub's distance from the node's origin (the log's)
    // 0.9.15
    CarsBoundsState bounds = CarsBoundsState::None;
    uint64_t indices = 0;     // its draw's index count (the share of a node's indices read)
    float halfWidth = 0;      // a wheel from its meshes: the cylinder's half width (0: radius x kCarsWheelHalfWidth)
    bool fromMeshes = false;  // a wheel's cylinder from its node's bounds
};
enum class CarsVolSource : uint8_t { None = 0, Hubs = 1, Meshes = 2 };
inline const char* cars_source_name(CarsVolSource s) {
    return s == CarsVolSource::Meshes ? "its meshes" : s == CarsVolSource::Hubs ? "its hubs" : "none";
}
struct CarsNodeMesh {
    uint64_t mesh = 0, indices = 0;
};
// A node of a car's other than its body (a wheel, a disc, a door, the driver, the steering wheel), by its
// representative mesh, merged over learnings: its meshes and its place in the body's space at the last learning.
struct CarsPartNode {
    uint64_t rep = 0;
    std::vector<CarsNodeMesh> meshes;
    CarsAff rel;                        // the node's space into the body's
    bool spin = false;                  // a wheel by spin at a learning
    bool shape = false;                 // a wheel by shape and place
    bool dup = false;                   // a second wheel node at one hub position (the smaller): not handed
    bool hasHub = false;                // its hub known (spin: the axle's point; shape: its bounds' centre)
    double hub[3] = {}, axisB[3] = {};  // body space
    double speedRadius = 0;             // metres (speed over spin)
    bool unwrapped = false;             // 0.9.16: its spin's angle from the rolling sense (aliased at speed)
    bool wheel() const { return (spin || shape) && !dup; }
};
struct CarsModel {
    uint64_t bodyMesh = 0;
    uint32_t group = 0;
    bool wheels = false;  // learned with wheels at least once
    bool boxed = false;   // it has a volume (0.9.15: from its meshes or its hubs: `source`)
    float centre[3] = {}, extents[3] = {};   // the body's volume in its space
    uint32_t sideAfter = 0, sideBefore = 0;  // learnings with its wheel draws after / before its body's
    uint32_t span = 0;                       // the longest run of one car's draws seen (draws)
    std::vector<uint64_t> bodyMeshes, wheelMeshes;  // (the census's bounds line)
    uint32_t learnings = 0;
    double hubs[4][3] = {};  // its wheels' hubs in the body's space (up to 4)
    uint32_t hubCount = 0;
    double radius = 0;           // its wheels' mean radius (metres)
    bool sharedWithOwn = false;  // its body mesh is drawn by the player's car too: never handed
    // the side its wheels come: 1 after the body, -1 before, 0 not known or mixed
    int side() const { return sideAfter && !sideBefore ? 1 : sideBefore && !sideAfter ? -1 : 0; }
    // 0.9.15: its own meshes and axes.
    std::vector<CarsNodeMesh> body;  // the body node's meshes
    std::vector<CarsPartNode> parts;
    double scaleSum = 0;          // its body's world matrix's scale (the mean of its columns' lengths) summed ...
    uint32_t scaleN = 0;          // ... over learnings
    uint32_t upVotes[3][2] = {};  // learnings voting each object axis (and sign) closest to world up
    int up = -1, upSign = 1, fwd = -1, lat = -1;
    CarsVolSource source = CarsVolSource::None;
    double share = 0, tried = 0;  // the body node's indices read / tried (failed too)
    uint32_t meshesOk = 0;
    double ground = 0, floor = 0;  // on the up axis (signed by upSign: height), object units
    bool groundFromWheels = false;
    double mn[3] = {}, mx[3] = {};                // the volume's box (object space)
    uint32_t sameWheels = 0, lastWheelCount = 0;  // learnings in a row giving it the same wheels
    bool complete = false;
    uint64_t drawn = 0;  // frames its body was drawn (the reader's priority)
    uint32_t bySpin = 0, byShape = 0, dups = 0, notByPlace = 0, axleDisagree = 0;
    std::string said;  // its volumes' source as last said (the change line)
    double scale() const { return scaleN ? scaleSum / scaleN : 1.0; }
    uint32_t wheel_count() const {
        uint32_t n = 0;
        for (const CarsPartNode& p : parts) n += p.wheel() ? 1 : 0;
        return n;
    }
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
    std::unordered_map<uint64_t, CarsBounds> bounds;  // 0.9.15: meshes' bounds in their node's space (read back)
    uint64_t ordAgree = 0, ordAll = 0;  // the k-th draw of a wheel mesh on the k-th body of its model (logged only)
    bool othersMoving = false;          // the last learning saw other moving draws
    bool spinAsBefore = false;          // 0.9.16 (tests' control only): the spin read as 0.9.14 read it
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
    // 0.9.15
    uint32_t wheelsOffHeight = 0;  // spinning nodes whose hub is off the car's other hubs' height (not wheels)
    uint64_t ordAgree = 0, ordAll = 0;
    double camUpDeg = -1;     // the camera's up against world +y (-1 not read)
    double hubPlaneDeg = -1;  // the hubs' planes' normals against world +y (median over cars, -1 none)
    uint32_t modelsComplete = 0, withMeshes = 0, withHubs = 0, withoutVolume = 0, bySpin = 0, byShape = 0;
    // 0.9.16: why spinning parts weren't taken (they sum to wheelsRejected), and how the taken ones' spin was read
    uint32_t rejNoTravel = 0, rejFast = 0, rejNotLevel = 0, rejAxleUp = 0, rejCentre = 0, rejRadius = 0;
    uint32_t wheelsDirect = 0, wheelsUnwrapped = 0;
    uint32_t shapeWheelCars = 0;  // cars whose wheels the contiguity saw only by their known wheel meshes
};

inline uint64_t cars_mesh_key(const CarsDraw& d) {
    return cars_key(d, CarsId::Mesh, 0);
}
inline uint64_t cars_indices(const CarsDraw& d) {
    return static_cast<uint64_t>(d.count) * std::max<uint32_t>(1, d.instances);
}

// ---- 0.9.15: a model's volumes from its own meshes, hubs and axes ----

// The union of a node's meshes' bounds read back; the share of its indices read (ok) and tried (ok or failed).
inline CarsBounds cars_node_bounds(const CarsKnowledge& k, const std::vector<CarsNodeMesh>& ms, double* share = nullptr,
                                   double* tried = nullptr, uint32_t* okN = nullptr) {
    CarsBounds b;
    uint64_t all = 0, ok = 0, done = 0;
    uint32_t n = 0;
    for (const CarsNodeMesh& m : ms) {
        all += m.indices;
        const auto it = k.meshes.find(m.mesh);
        const CarsBoundsState st = it == k.meshes.end() ? CarsBoundsState::None : it->second.bounds;
        const auto bi = k.bounds.find(m.mesh);
        if (st == CarsBoundsState::Ok && bi != k.bounds.end() && bi->second.ok) {
            b.add(bi->second);
            ok += m.indices;
            done += m.indices;
            ++n;
        } else if (st == CarsBoundsState::Failed) {
            done += m.indices;
        }
    }
    if (share) *share = all ? static_cast<double>(ok) / static_cast<double>(all) : 0.0;
    if (tried) *tried = all ? static_cast<double>(done) / static_cast<double>(all) : 0.0;
    if (okN) *okN = n;
    return b;
}
// A point's height on the model's up axis (object units).
inline double cars_height(const CarsModel& m, const double (&p)[3]) {
    return m.up >= 0 ? m.upSign * p[m.up] : 0.0;
}
// A node's size for "the largest at a hub position": its bounds' diameter, else its indices (bounds win).
inline double cars_node_size(const CarsKnowledge& k, const CarsPartNode& p) {
    const CarsBounds b = cars_node_bounds(k, p.meshes);
    if (b.ok) return 1e12 + std::max({b.extent(0), b.extent(1), b.extent(2)});
    double n = 0;
    for (const CarsNodeMesh& m : p.meshes) n += static_cast<double>(m.indices);
    return n;
}

// The model's volumes again from what is known of it: wheels' cylinders from their nodes' bounds, one wheel per hub
// position, its axes, the ground, its body box (meshes, else hubs, else none), wheels by shape and place, completeness.
// `shapePass` (internal): the second pass after wheels by shape were added.
inline void cars_model_refresh(CarsKnowledge& k, CarsModel& m, bool shapePass = false) {
    const double s = m.scale() > 1e-6 ? m.scale() : 1.0, u = 1.0 / s;  // metres -> object units
    {                                                                  // the up axis: the vote of the learnings
        uint32_t best = 0;
        for (int a = 0; a < 3; ++a)
            for (int sg = 0; sg < 2; ++sg)
                if (m.upVotes[a][sg] > best) {
                    best = m.upVotes[a][sg];
                    m.up = a;
                    m.upSign = sg ? -1 : 1;
                }
    }
    m.axleDisagree = m.dups = 0;
    // 1. Wheels' cylinders from their nodes' bounds: the axle the thinnest axis (if it agrees with the spin's), the
    //    radius half the larger of the others.
    for (CarsPartNode& p : m.parts) {
        if (!p.spin && !p.shape) continue;
        CarsMeshInfo& info = k.meshes[p.rep];
        const CarsBounds nb = cars_node_bounds(k, p.meshes);
        if (!nb.ok) continue;
        const double e[3] = {nb.extent(0), nb.extent(1), nb.extent(2)};
        const int thin = e[0] <= e[1] && e[0] <= e[2] ? 0 : e[1] <= e[2] ? 1 : 2;
        const bool agree = !p.spin || std::fabs(info.axis[thin]) >= kCarsAxleDot;
        if (!agree) {
            ++m.axleDisagree;
            info.fromMeshes = false;
            info.halfWidth = 0;
            continue;
        }
        double c[3];
        for (int q = 0; q < 3; ++q) {
            c[q] = (nb.mn[q] + nb.mx[q]) / 2;
            info.centre[q] = static_cast<float>(c[q]);
            info.axis[q] = q == thin ? 1.0f : 0.0f;
        }
        info.radius = static_cast<float>(std::max(e[(thin + 1) % 3], e[(thin + 2) % 3]) / 2);
        info.halfWidth = static_cast<float>(e[thin] / 2 + kCarsWheelPadM * u);
        info.fromMeshes = true;
        if (p.shape || !p.hasHub) {
            cars_aff_apply(p.rel, c, p.hub);
            const double ax[3] = {thin == 0 ? 1.0 : 0.0, thin == 1 ? 1.0 : 0.0, thin == 2 ? 1.0 : 0.0};
            cars_rot_apply(p.rel.r, ax, p.axisB);
            const double l = cars_len(p.axisB);
            for (double& q : p.axisB) q = l > 0 ? q / l : 0;
            p.hasHub = true;
        }
    }
    // 2. One wheel per hub position: the largest (a brake disc inside a wheel left out).
    for (CarsPartNode& p : m.parts) p.dup = false;
    for (size_t i = 0; i < m.parts.size(); ++i)
        for (size_t j = i + 1; j < m.parts.size(); ++j) {
            CarsPartNode &a = m.parts[i], &b = m.parts[j];
            if (!(a.spin || a.shape) || !(b.spin || b.shape) || !a.hasHub || !b.hasHub || a.dup || b.dup) continue;
            double d[3];
            for (int q = 0; q < 3; ++q) d[q] = a.hub[q] - b.hub[q];
            if (cars_len(d) * s > kCarsHubSameM) continue;
            (cars_node_size(k, a) >= cars_node_size(k, b) ? b : a).dup = true;
            ++m.dups;
        }
    // 3. The axes across and along: the wheels' axles' majority (else the body bounds' longer level axis below).
    m.lat = m.fwd = -1;
    std::vector<const CarsPartNode*> wheels;
    for (const CarsPartNode& p : m.parts)
        if (p.wheel() && p.hasHub) wheels.push_back(&p);
    if (m.up >= 0 && !wheels.empty()) {
        double ax[3] = {};
        for (const CarsPartNode* p : wheels)
            for (int q = 0; q < 3; ++q) ax[q] += std::fabs(p->axisB[q]);
        int lat = -1;
        for (int q = 0; q < 3; ++q)
            if (q != m.up && (lat < 0 || ax[q] > ax[lat])) lat = q;
        m.lat = lat;
        m.fwd = 3 - m.up - lat;
    }
    // 4. The ground: the wheels' lowest point (hub height less radius), else the body bounds' lowest.
    const auto wheel_radius = [&](const CarsPartNode& p) {
        const auto it = k.meshes.find(p.rep);
        return it == k.meshes.end() ? p.speedRadius * u : static_cast<double>(it->second.radius);
    };
    m.groundFromWheels = false;
    if (m.up >= 0 && !wheels.empty()) {
        double g = 0, r = 0;
        for (const CarsPartNode* p : wheels) {
            g += cars_height(m, p->hub) - wheel_radius(*p);
            r += wheel_radius(*p);
        }
        m.ground = g / static_cast<double>(wheels.size());
        m.radius = r / static_cast<double>(wheels.size()) * s;
        m.groundFromWheels = true;
    }
    m.hubCount = 0;
    for (const CarsPartNode* p : wheels)
        if (m.hubCount < 4) {
            for (int q = 0; q < 3; ++q) m.hubs[m.hubCount][q] = p->hub[q];
            ++m.hubCount;
        }
    // 5. The body's box: its meshes' bounds (enough of its indices read, spanning its hubs), else its hubs, else none.
    const CarsBounds nb = cars_node_bounds(k, m.body, &m.share, &m.tried, &m.meshesOk);
    bool meshOk = nb.ok && m.up >= 0 && (m.share >= kCarsShareMin || (m.tried >= 0.999 && m.share >= kCarsShareAllMin));
    if (meshOk && !m.groundFromWheels) m.ground = m.upSign > 0 ? nb.mn[m.up] : -nb.mx[m.up];
    if (meshOk && m.lat < 0) {  // (no wheels: the longer level axis is along the car)
        const int a = (m.up + 1) % 3, b = (m.up + 2) % 3;
        m.fwd = nb.extent(a) >= nb.extent(b) ? a : b;
        m.lat = 3 - m.up - m.fwd;
    }
    m.floor = m.ground + kCarsFloorM * u;
    // (a box shorter than its wheelbase isn't this car's body, whatever node was taken for it: its hubs' box instead)
    if (meshOk && wheels.size() >= 3 && m.fwd >= 0)
        for (const CarsPartNode* p : wheels) {
            const double r = wheel_radius(*p);
            if (p->hub[m.fwd] < nb.mn[m.fwd] - r || p->hub[m.fwd] > nb.mx[m.fwd] + r) meshOk = false;
        }
    double mn[3] = {}, mx[3] = {};
    CarsVolSource src = CarsVolSource::None;
    if (meshOk) {
        for (int q = 0; q < 3; ++q) {
            mn[q] = nb.mn[q] - kCarsPadM * u;
            mx[q] = nb.mx[q] + kCarsPadM * u;
        }
        if (m.upSign > 0)
            mn[m.up] = std::max(mn[m.up], m.floor);
        else
            mx[m.up] = std::min(mx[m.up], -m.floor);
        if (mx[m.up] - mn[m.up] >= 0.2 * u) src = CarsVolSource::Meshes;
    }
    if (src == CarsVolSource::None && wheels.size() >= 3 && m.up >= 0 && m.lat >= 0 && m.fwd != m.up) {
        double hm[3], hx[3];
        for (int q = 0; q < 3; ++q) {
            hm[q] = 1e30;
            hx[q] = -1e30;
        }
        for (const CarsPartNode* p : wheels)
            for (int q = 0; q < 3; ++q) {
                hm[q] = std::min(hm[q], p->hub[q]);
                hx[q] = std::max(hx[q], p->hub[q]);
            }
        if ((hx[m.lat] - hm[m.lat]) * s >= 1.0 && (hx[m.fwd] - hm[m.fwd]) * s >= 1.5) {
            mn[m.fwd] = hm[m.fwd] - kCarsOverhangM * u;
            mx[m.fwd] = hx[m.fwd] + kCarsOverhangM * u;
            mn[m.lat] = hm[m.lat] - kCarsSideM * u;
            mx[m.lat] = hx[m.lat] + kCarsSideM * u;
            const double top = m.ground + kCarsTopM * u;
            mn[m.up] = m.upSign > 0 ? m.floor : -top;
            mx[m.up] = m.upSign > 0 ? top : -m.floor;
            src = CarsVolSource::Hubs;
        }
    }
    m.source = src;
    m.boxed = src != CarsVolSource::None;
    for (int q = 0; q < 3; ++q) {
        m.mn[q] = m.boxed ? mn[q] : 0;
        m.mx[q] = m.boxed ? mx[q] : 0;
        m.centre[q] = static_cast<float>(m.boxed ? (mn[q] + mx[q]) / 2 : 0);
        m.extents[q] = static_cast<float>(m.boxed ? (mx[q] - mn[q]) / 2 : 0);
    }
    // 6. Wheels by shape and place: a node not taken by spin whose bounds are a wheel's cylinder, its centre at a corner
    //    of the body at its radius above the ground, mirrored across the car by a wheel of its size and with another at
    //    the other end. (A brake disc sits inside a wheel: one per hub position; a steering wheel isn't at a corner.)
    if (!shapePass && m.boxed && m.up >= 0 && m.lat >= 0 && m.fwd >= 0) {
        if (!shapePass) m.notByPlace = 0;
        struct Cand {
            CarsPartNode* p;
            double c[3], d;
            bool known;
        };
        std::vector<Cand> cands;
        double mid[3];
        for (int q = 0; q < 3; ++q) mid[q] = (m.mn[q] + m.mx[q]) / 2;
        for (CarsPartNode& p : m.parts) {
            if (p.dup) continue;
            if (p.wheel() && p.hasHub) {
                cands.push_back({&p, {p.hub[0], p.hub[1], p.hub[2]}, 2 * wheel_radius(p) * s, true});
                continue;
            }
            if (p.spin || p.shape) continue;
            const CarsBounds b = cars_node_bounds(k, p.meshes);
            if (!b.ok) continue;
            double e[3] = {b.extent(0) * s, b.extent(1) * s, b.extent(2) * s};
            std::sort(e, e + 3);
            if (!(e[2] >= kCarsWheelDMin && e[2] <= kCarsWheelDMax && e[0] >= kCarsWheelWMin &&
                  e[0] <= kCarsWheelWMax && e[1] >= e[2] * (1 - kCarsRoundTol)))
                continue;
            const double bc[3] = {(b.mn[0] + b.mx[0]) / 2, (b.mn[1] + b.mx[1]) / 2, (b.mn[2] + b.mx[2]) / 2};
            Cand c{&p, {}, e[2], false};
            cars_aff_apply(p.rel, bc, c.c);
            const double hAbove = (cars_height(m, c.c) - m.ground) * s;
            const bool corner = std::fabs(c.c[m.lat] - mid[m.lat]) * s >= kCarsHubSideMin &&
                                std::fabs(c.c[m.fwd] - mid[m.fwd]) * s >= kCarsCornerFwdM &&
                                std::fabs(hAbove - e[2] / 2) <= kCarsGroundTolM;
            if (!corner) {
                ++m.notByPlace;
                continue;
            }
            cands.push_back(c);
        }
        bool added = false;
        for (Cand& c : cands) {
            if (c.known) continue;
            bool mirror = false, otherEnd = false, inWheel = false;
            for (const Cand& o : cands) {
                if (&o == &c) continue;
                double d[3];
                for (int q = 0; q < 3; ++q) d[q] = (o.c[q] - c.c[q]) * s;
                if (cars_len(d) <= kCarsHubSameM) inWheel = inWheel || o.known;
                const bool sameSize = std::fabs(o.d - c.d) <= kCarsRoundTol * c.d;
                if (sameSize && (o.c[m.lat] - mid[m.lat]) * (c.c[m.lat] - mid[m.lat]) < 0 &&
                    std::fabs(d[m.fwd]) <= kCarsMirrorM)
                    mirror = true;
                if ((o.c[m.fwd] - mid[m.fwd]) * (c.c[m.fwd] - mid[m.fwd]) < 0) otherEnd = true;
            }
            if (!mirror || !otherEnd) {
                ++m.notByPlace;
                continue;
            }
            c.p->shape = true;
            c.p->hasHub = false;  // (its hub from its bounds' centre in the second pass)
            (void)inWheel;        // (a disc inside a known wheel: the second pass keeps the larger of the two)
            added = true;
        }
        if (added) {
            cars_model_refresh(k, m, true);
            return;
        }
    }
    // 7. The wheels' meshes' kinds (a second node at a hub position not handed) and groups.
    m.bySpin = m.byShape = 0;
    std::unordered_set<uint64_t> wheelReps;  // (a mesh drawn at several places: a wheel if any of them is one)
    for (const CarsPartNode& p : m.parts)
        if (p.wheel()) wheelReps.insert(p.rep);
    for (CarsPartNode& p : m.parts) {
        if (!p.spin && !p.shape) continue;
        CarsMeshInfo& info = k.meshes[p.rep];
        if (wheelReps.count(p.rep)) {
            if (info.kind != CarsMeshKind::Wheel || !info.group) {
                info.kind = CarsMeshKind::Wheel;
                if (!info.group) info.group = k.nextGroup++;
            }
            if (info.radius <= 0) info.radius = static_cast<float>(0.3 * u);
            if (p.wheel()) (p.spin ? m.bySpin : m.byShape) += 1;
        } else {
            info.kind = CarsMeshKind::Part;
        }
        info.model = info.model ? info.model : static_cast<uint32_t>(&m - k.models.data() + 1);
    }
    // 8. Complete: its body's bounds read (or every mesh of it tried) and four wheels (or the same wheels settled).
    const bool bodyDone = m.source == CarsVolSource::Meshes || m.tried >= 0.999;
    m.complete = bodyDone && (m.wheel_count() >= 4 || m.sameWheels + 1 >= kCarsSettle);
}
inline bool cars_all_complete(const CarsKnowledge& k) {
    if (k.models.empty()) return false;
    for (const CarsModel& m : k.models)
        if (!m.complete) return false;
    return true;
}
inline uint32_t cars_complete_count(const CarsKnowledge& k) {
    uint32_t n = 0;
    for (const CarsModel& m : k.models) n += m.complete ? 1 : 0;
    return n;
}
// The model's volumes in words (its change line's body, and what "was:" quotes).
inline std::string cars_model_text(const CarsKnowledge& k, const CarsModel& m) {
    const char axes[3] = {'x', 'y', 'z'};
    std::string body;
    if (m.source == CarsVolSource::Meshes)
        body = printf_string(
            "body box from its meshes min %.2f %.2f %.2f max %.2f %.2f %.2f (%u of %zu meshes, %.0f%% of "
            "its indices)",
            m.mn[0], m.mn[1], m.mn[2], m.mx[0], m.mx[1], m.mx[2], m.meshesOk, m.body.size(), m.share * 100);
    else if (m.source == CarsVolSource::Hubs)
        body = printf_string(
            "body box from its hubs min %.2f %.2f %.2f max %.2f %.2f %.2f (its meshes: %u of %zu read, "
            "%.0f%% of its indices)",
            m.mn[0], m.mn[1], m.mn[2], m.mx[0], m.mx[1], m.mx[2], m.meshesOk, m.body.size(), m.share * 100);
    else
        body = printf_string("no body volume (its meshes: %u of %zu read, %.0f%% of its indices; %s)", m.meshesOk,
                             m.body.size(), m.share * 100,
                             m.up < 0 ? "no up axis" : "no box from its hubs either: the world's vectors");
    std::string wheels;
    double r = 0, w = 0;
    uint32_t n = 0, fromMeshes = 0, unwrapped = 0;
    for (const CarsPartNode& p : m.parts) {
        if (!p.wheel()) continue;
        const auto it = k.meshes.find(p.rep);
        if (it == k.meshes.end()) continue;
        ++n;
        unwrapped += p.spin && p.unwrapped ? 1 : 0;
        r += it->second.radius * m.scale();
        w +=
            2 * (it->second.halfWidth > 0 ? it->second.halfWidth : it->second.radius * kCarsWheelHalfWidth) * m.scale();
        fromMeshes += it->second.fromMeshes ? 1 : 0;
    }
    if (n)
        wheels = printf_string(
            "wheels %u: %.3f x %.3f m (radius x width) from %s (by spin %u: %u read directly, %u unwrapped from "
            "the rolling sense; by shape %u; a second node at a hub left out %u; not wheels by place %u; axle "
            "disagreed %u)",
            n, r / n, w / n,
            fromMeshes == n ? "meshes"
            : fromMeshes    ? "meshes and speed over spin"
                            : "speed over spin",
            m.bySpin, m.bySpin >= unwrapped ? m.bySpin - unwrapped : 0, unwrapped, m.byShape, m.dups, m.notByPlace,
            m.axleDisagree);
    else
        wheels = printf_string("wheels 0 (not wheels by place %u)", m.notByPlace);
    return printf_string("%s, up axis %c (%s), floor at %.3f (the ground from %s, scale %.3f); %s", body.c_str(),
                         m.up >= 0 ? axes[m.up] : '?', m.upSign > 0 ? "+" : "-", m.upSign * m.floor,
                         m.groundFromWheels ? "its wheels" : "its bounds", m.scale(), wheels.c_str());
}

// The model's part of representative mesh `rep` whose node's origin sits within kCarsHubSameM of `t` (body space, the
// model's units); null none.
inline CarsPartNode* cars_part_at(CarsModel& m, uint64_t rep, const double (&t)[3]) {
    CarsPartNode* best = nullptr;
    double bestD = 0;
    const double lim = kCarsHubSameM / (m.scale() > 1e-6 ? m.scale() : 1.0);
    for (CarsPartNode& x : m.parts) {
        if (x.rep != rep) continue;
        double d[3];
        for (int q = 0; q < 3; ++q) d[q] = x.rel.t[q] - t[q];
        const double l = cars_len(d);
        if (l <= lim && (!best || l < bestD)) {
            best = &x;
            bestD = l;
        }
    }
    return best;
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
    // 6. Per car: its wheels, its representatives, its parts (0.9.15: the world's up is +y: the learning line checks it
    // against the camera's up and the hubs' planes).
    const double upW[3] = {0, 1, 0};
    std::vector<double> hubPlane;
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
        // 0.9.16: the rolling axle's direction in the body's space (up x travel), the spin's sense from it
        double rollAx[3] = {};
        {
            double tw[3], tb[3];
            for (int q = 0; q < 3; ++q) tw[q] = body.B.t[q] - body.A.t[q];
            cars_rot_apply(bodyInvB.r, tw, tb);
            const double c[3] = {ub[1] * tb[2] - ub[2] * tb[1], ub[2] * tb[0] - ub[0] * tb[2],
                                 ub[0] * tb[1] - ub[1] * tb[0]};
            const double l = cars_len(c);
            for (int q = 0; q < 3; ++q) rollAx[q] = l > 1e-12 ? c[q] / l : 0;
        }
        struct Wheel {
            double hub[3], axisW[3], centreW[3], axisB[3], radius, angle, offset;
            uint64_t mesh;
            size_t at, node;
            bool unwrapped;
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
            const double theta = cars_rot_angle_axis(D.r, axB);
            if (!(theta >= kCarsSpinMinRad)) continue;
            if (travel < kCarsTravelMinM) {
                ++out.wheelsRejected;
                ++out.rejNoTravel;
                continue;
            }
            const CarsSpinPick pick = cars_spin_pick(
                theta, k.spinAsBefore ? 0.0 : axB[0] * rollAx[0] + axB[1] * rollAx[1] + axB[2] * rollAx[2], travel);
            if (!pick.ok) {
                ++out.wheelsRejected;
                ++(pick.why == CarsSpinWhy::Fast ? out.rejFast : out.rejRadius);
                continue;
            }
            const double angle = pick.angle, radius = pick.radius;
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
                ++(!level                                  ? out.rejNotLevel
                   : lat == up                             ? out.rejAxleUp
                   : std::fabs(hub[lat]) < kCarsHubSideMin ? out.rejCentre
                                                           : out.rejRadius);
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
            w.node = n;
            w.unwrapped = pick.unwrapped;
            w.mesh = rep(p, w.at);
            if (w.at == SIZE_MAX) continue;
            ++(pick.unwrapped ? out.wheelsUnwrapped : out.wheelsDirect);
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
        // 0.9.15: its own meshes (wanted by the bounds reader), its scale and the object axis closest to world up.
        const auto note_mesh = [&](std::vector<CarsNodeMesh>& list, size_t j) {
            const uint64_t mk = cars_mesh_key(b[j]);
            for (const CarsNodeMesh& x : list)
                if (x.mesh == mk) return;
            if (list.size() >= 256 || ownMesh.count(mk)) return;
            list.push_back({mk, cars_indices(b[j])});
            CarsMeshInfo& mi2 = k.meshes[mk];
            mi2.indices = cars_indices(b[j]);
            if (!mi2.model) mi2.model = mi;
            if (mi2.bounds == CarsBoundsState::None) mi2.bounds = CarsBoundsState::Wanted;
        };
        for (size_t j : body.draws) note_mesh(model.body, j);
        {
            double sc = 0;
            for (int q = 0; q < 3; ++q)
                sc += std::sqrt(body.B.r[q] * body.B.r[q] + body.B.r[3 + q] * body.B.r[3 + q] +
                                body.B.r[6 + q] * body.B.r[6 + q]) /
                      3;
            if (seenModel[mi] == 1 && sc > 1e-6) {
                model.scaleSum += sc;
                ++model.scaleN;
                ++model.upVotes[up][upSign > 0 ? 0 : 1];
            }
        }
        // Every other node of the car: a part of the model, merged over learnings by its representative mesh and its
        // place on the body (one mesh may be drawn at several places of a car: four wheels of one mesh).
        for (size_t n : car.nodes) {
            if (n == car.body) continue;
            size_t at = SIZE_MAX;
            const uint64_t r = rep(nodes[n], at);
            if (at == SIZE_MAX) continue;
            const CarsAff rel = cars_aff_mul(bodyInvB, nodes[n].B);
            CarsPartNode* pn = cars_part_at(model, r, rel.t);
            if (!pn) {
                if (model.parts.size() >= 48) continue;
                model.parts.emplace_back();
                pn = &model.parts.back();
                pn->rep = r;
            }
            pn->rel = rel;
            for (size_t j : nodes[n].draws) note_mesh(pn->meshes, j);
        }
        // Wheels: a spinning node whose hub sits off the height of the car's other hubs isn't a road wheel (a steering
        // wheel, a spinning part high on the body).
        if (wheels.size() >= 3) {
            std::vector<double> hs;
            for (const Wheel& w : wheels) hs.push_back(upSign * w.hub[up]);
            std::sort(hs.begin(), hs.end());
            const double med = hs[hs.size() / 2];
            const double sc = model.scale();
            const size_t before = wheels.size();
            wheels.erase(std::remove_if(wheels.begin(), wheels.end(),
                                        [&](const Wheel& w) {
                                            return std::fabs(upSign * w.hub[up] - med) * sc > kCarsHubHeightM;
                                        }),
                         wheels.end());
            out.wheelsOffHeight += static_cast<uint32_t>(before - wheels.size());
        }
        // Each representative mesh's cylinder (the radius averaged over the learnings, in the model's own units),
        // merged into the model's wheel nodes (a wheel found at any learning stays).
        const double invScale = 1.0 / (model.scale() > 1e-6 ? model.scale() : 1.0);
        double hubs[8][3];
        uint32_t nh = 0;
        double rsum = 0;
        for (const Wheel& w : wheels) {
            CarsMeshInfo& wm = k.meshes[w.mesh];
            if (wm.kind != CarsMeshKind::Wheel) {  // (what the reader knows of it kept)
                const CarsBoundsState bs = wm.bounds;
                const uint64_t idx = wm.indices;
                wm = CarsMeshInfo();
                wm.bounds = bs == CarsBoundsState::None ? CarsBoundsState::Wanted : bs;
                wm.indices = idx;
                wm.kind = CarsMeshKind::Wheel;
                wm.model = mi;
                wm.group = k.nextGroup++;
            }
            const double r = std::clamp(w.radius, kCarsRadiusMin, kCarsRadiusMax);
            wm.radiusSum += r;
            ++wm.radiusN;
            if (!wm.fromMeshes) {
                wm.radius = static_cast<float>(wm.radiusSum / wm.radiusN * invScale);
                for (int q = 0; q < 3; ++q) {
                    wm.axis[q] = static_cast<float>(w.axisW[q]);
                    wm.centre[q] = static_cast<float>(w.centreW[q]);
                }
            }
            wm.hubOffset = w.offset;
            out.hubOffsetMax = std::max(out.hubOffsetMax, w.offset);
            const CarsAff wrel = cars_aff_mul(bodyInvB, nodes[w.node].B);
            if (CarsPartNode* found = cars_part_at(model, w.mesh, wrel.t))
                for (CarsPartNode& pn : model.parts) {
                    if (&pn != found) continue;
                    pn.spin = true;
                    pn.unwrapped = w.unwrapped;
                    pn.hasHub = true;
                    for (int q = 0; q < 3; ++q) {
                        pn.hub[q] = w.hub[q];
                        pn.axisB[q] = w.axisB[q];
                    }
                    pn.speedRadius = wm.radiusSum / wm.radiusN;
                }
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
        // 0.9.16: a car without a wheel by spin this learning (at rest, or its wheels' spin unreadable) still shows where
        // its known wheel meshes (by shape, or by spin at an earlier learning) are drawn: the contiguity below measures
        // it, so the wheel mode can open for wheels found by shape alone.
        if (!car.wheels)
            for (size_t n : car.nodes) {
                if (n == car.body) continue;
                size_t at = SIZE_MAX;
                const uint64_t r = rep(nodes[n], at);
                const auto wi = k.meshes.find(r);
                if (at == SIZE_MAX || wi == k.meshes.end() || wi->second.kind != CarsMeshKind::Wheel ||
                    wi->second.model != mi)
                    continue;
                car.wheelAt.push_back(at);
                car.wheelMeshes.push_back(r);
            }
        out.shapeWheelCars += !car.wheels && !car.wheelAt.empty() ? 1 : 0;
        if (!car.wheels) {
            ++out.farCars;
            continue;
        }
        ++out.nearCars;
        model.wheels = true;
        const double radius = rsum / car.wheels;
        // This learning's hubs (the log's track, wheelbase, and the hubs' plane against world up).
        int lat = 0;
        double axSum[3] = {};
        for (const Wheel& w : wheels)
            for (int q = 0; q < 3; ++q) axSum[q] += std::fabs(w.axisB[q]);
        for (int q = 1; q < 3; ++q) lat = axSum[q] > axSum[lat] ? q : lat;
        const int fwd = 3 - up - lat;
        double mn[3], mx[3], hubUp = 0;
        for (int q = 0; q < 3; ++q) {
            mn[q] = 1e30;
            mx[q] = -1e30;
        }
        for (uint32_t h = 0; h < nh; ++h) {
            for (int q = 0; q < 3; ++q) {
                mn[q] = std::min(mn[q], hubs[h][q]);
                mx[q] = std::max(mx[q], hubs[h][q]);
            }
            hubUp += upSign * hubs[h][up] / nh;
        }
        car.track = mx[lat] - mn[lat];
        car.base = mx[fwd] - mn[fwd];
        if (nh < 3 || car.track < 1.0 || car.base < 1.5 || fwd == up) continue;  // (no box from these hubs)
        car.boxed = true;
        ++out.boxedCars;
        out.trackSum += car.track;
        out.baseSum += car.base;
        out.hubUpSum += radius;
        ++out.boxN;
        {  // the hubs' plane's normal in the world against +y
            double e1[3], e2[3], nb[3], nw[3];
            for (int q = 0; q < 3; ++q) {
                e1[q] = hubs[1][q] - hubs[0][q];
                e2[q] = hubs[2][q] - hubs[0][q];
            }
            nb[0] = e1[1] * e2[2] - e1[2] * e2[1];
            nb[1] = e1[2] * e2[0] - e1[0] * e2[2];
            nb[2] = e1[0] * e2[1] - e1[1] * e2[0];
            cars_rot_apply(body.B.r, nb, nw);
            const double l = cars_len(nw);
            if (l > 1e-9) hubPlane.push_back(std::acos(std::min(1.0, std::fabs(nw[1]) / l)) * 180.0 / 3.14159265358979);
        }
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
        if (car.wheelAt.empty() || !car.repBody) continue;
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
    // 8. Ordinal agreement (logged only): the k-th draw of a wheel mesh on the k-th body of its model in this frame.
    {
        std::unordered_map<uint32_t, std::vector<size_t>> bodiesOf;  // model -> its cars in body draw order
        std::vector<std::pair<size_t, size_t>> order;
        for (size_t c = 0; c < cars.size(); ++c)
            if (cars[c].model && cars[c].bodyAt != SIZE_MAX) order.emplace_back(cars[c].bodyAt, c);
        std::sort(order.begin(), order.end());
        for (const auto& o : order) bodiesOf[cars[o.second].model].push_back(o.second);
        std::unordered_map<size_t, size_t> wheelCar;  // wheel draw -> its car
        for (size_t c = 0; c < cars.size(); ++c)
            for (size_t w : cars[c].wheelAt) wheelCar[w] = c;
        // (a wheel mesh drawn r times a car: its k-th draw on body k / r)
        std::unordered_map<uint64_t, uint32_t> nth, count;
        for (size_t j = 0; j < b.size(); ++j) ++count[cars_mesh_key(b[j])];
        for (size_t j = 0; j < b.size(); ++j) {
            const uint64_t mk = cars_mesh_key(b[j]);
            const auto wi = k.meshes.find(mk);
            if (wi == k.meshes.end() || wi->second.kind != CarsMeshKind::Wheel) continue;
            const uint32_t kth = nth[mk]++;
            const auto wc = wheelCar.find(j);
            const std::vector<size_t>& bl = bodiesOf[wi->second.model];
            const uint32_t per = bl.empty() ? 1 : std::max<uint32_t>(1, count[mk] / static_cast<uint32_t>(bl.size()));
            ++out.ordAll;
            out.ordAgree += wc != wheelCar.end() && kth / per < bl.size() && bl[kth / per] == wc->second ? 1 : 0;
        }
        k.ordAgree += out.ordAgree;
        k.ordAll += out.ordAll;
    }
    // 9. The models' volumes, each from its own data; whether each model seen gave the same wheels again.
    for (size_t m = 0; m < k.models.size(); ++m) {
        CarsModel& model = k.models[m];
        if (m + 1 < seenModel.size() && seenModel[m + 1]) {
            const uint32_t n = model.wheel_count();
            model.sameWheels = model.learnings > 1 && n == model.lastWheelCount ? model.sameWheels + 1 : 0;
            model.lastWheelCount = n;
        }
        cars_model_refresh(k, model);
        model.sharedWithOwn = ownMesh.count(model.bodyMesh) != 0 || model.sharedWithOwn;
    }
    for (const CarsModel& m : k.models) {
        out.farModels += m.wheels ? 0 : 1;
        out.sharedWithOwn += m.sharedWithOwn ? 1 : 0;
        out.modelsComplete += m.complete ? 1 : 0;
        out.withMeshes += m.source == CarsVolSource::Meshes ? 1 : 0;
        out.withHubs += m.source == CarsVolSource::Hubs ? 1 : 0;
        out.withoutVolume += m.source == CarsVolSource::None ? 1 : 0;
        out.bySpin += m.bySpin;
        out.byShape += m.byShape;
    }
    if (!hubPlane.empty()) {
        std::sort(hubPlane.begin(), hubPlane.end());
        out.hubPlaneDeg = hubPlane[hubPlane.size() / 2];
    }
    if (in.camUpOk) {
        const double l = std::sqrt(static_cast<double>(in.camUpB[0]) * in.camUpB[0] + in.camUpB[1] * in.camUpB[1] +
                                   in.camUpB[2] * in.camUpB[2]);
        if (l > 1e-6) out.camUpDeg = std::acos(std::clamp(in.camUpB[1] / l, -1.0, 1.0)) * 180.0 / 3.14159265358979;
    }
    k.othersMoving = out.otherDraws > 0;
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
        if (model.source == CarsVolSource::None || model.extents[0] <= 0 || model.extents[1] <= 0 ||
            model.extents[2] <= 0) {  // (0.9.15: no volume of its own yet: the world's vectors there)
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
        v.extents[1] = static_cast<float>(m->halfWidth > 0 ? m->halfWidth : m->radius * kCarsWheelHalfWidth);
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
    double firstModelS = -1;  // 0.9.15: when the learning that found the first model started (-1 not yet)
    uint32_t completion = 0;  // completion learnings after the first minute's burst
    uint32_t retries = 0;     // 0.9.22: learnings with no model known yet (at most kCarsRetryMax)
    uint32_t uncovered = 0;  // 0.9.22: learnings for unknown moving draws outside the burst (at most kCarsUncoveredMax)
};
// A learning now? `why` says what asked for it. `busy`: a learning runs, or the cost window is open (none in it).
// `uncovered`: this frame's moving-candidate draws of meshes not known, and (0.9.15) of parts of incomplete models.
inline bool cars_should_learn(CarsTrigger& t, uint64_t sceneFrame, double nowS, uint32_t uncovered,
                              const CarsKnowledge& k, bool busy, std::string& why) {
    t.streak = uncovered >= kCarsUncoveredMin ? t.streak + 1 : 0;
    if (!k.models.empty() && t.firstModelS < 0) t.firstModelS = t.lastS;
    if (busy || sceneFrame < kCarsLearnFirst || nowS - t.lastS < kCarsLearnGapS) return false;
    const bool burst = t.firstModelS >= 0 && nowS < t.firstModelS + kCarsBurstS;
    const auto uncovered_why = [&] {
        return printf_string(
            "%u moving-candidate draws of meshes not known yet (or parts of incomplete models) in each "
            "of %u frames%s",
            uncovered, t.streak,
            burst ? "" : printf_string(" (%u of %u outside the first minute)", t.uncovered, kCarsUncoveredMax).c_str());
    };
    if (!k.learnings) {
        why = "the session's first";
    } else if (k.models.empty() && t.retries < kCarsRetryMax) {
        if (nowS - t.lastS < kCarsRetryS) return false;
        ++t.retries;
        why = printf_string("no car model known yet (every %.0f s, %u of %u)", kCarsRetryS, t.retries, kCarsRetryMax);
    } else if (t.streak >= kCarsUncoveredFrames && (burst || t.uncovered < kCarsUncoveredMax)) {
        if (!burst) ++t.uncovered;
        why = uncovered_why();
    } else if (k.models.empty()) {
        return false;  // (0.9.22: the retries spent, nothing unknown moving: none)
    } else if (!cars_all_complete(k) && k.othersMoving && nowS - t.lastS >= kCarsCompleteS &&
               (burst || t.completion < kCarsCompleteMax)) {
        if (!burst) ++t.completion;
        why = printf_string(
            "models incomplete: %u of %zu complete (every %.0f s; %s)", cars_complete_count(k), k.models.size(),
            kCarsCompleteS,
            burst ? "the first minute's burst"
                  : printf_string("%u of %u after the first minute", t.completion, kCarsCompleteMax).c_str());
    } else {
        return false;
    }
    t.lastS = nowS;
    t.streak = 0;
    return true;
}

// ---- 0.9.15: the bounds reader's budget ----
// Each frame the wanted meshes drawn in eye 0's scene pass are candidates; at its end the chosen ones (the most drawn
// models first, the largest meshes first within) have their vertex buffer (whole; one copy for every mesh of the batch
// sharing it) and their index range copied to staging and read back without waiting. Never on a learning or census
// frame, never in the cost window; at most kCarsBoundsMeshes meshes and kCarsBoundsBytes a frame, kCarsBoundsBatches
// batches in flight.
inline constexpr uint32_t kCarsBoundsMeshes = 8;
inline constexpr uint64_t kCarsBoundsBytes = 4ull << 20;
inline constexpr uint32_t kCarsBoundsBatches = 4;
inline constexpr uint32_t kCarsBoundsCandMax =
    64;  // candidates held a frame (the game's buffers referenced until its end)
struct CarsBoundsCand {
    uint64_t mesh = 0;
    uintptr_t vb = 0;
    uint64_t vbBytes = 0, ibBytes = 0;
    uint64_t modelDrawn = 0, indices = 0;
};
// The candidates chosen (indices into `c`), within the budget; none when not `allowed`. A mesh too large for the
// budget on its own is never chosen (the caller counts it failed).
inline std::vector<size_t> cars_bounds_pick(const std::vector<CarsBoundsCand>& c, bool allowed,
                                            uint64_t* bytes = nullptr) {
    std::vector<size_t> order, out;
    if (bytes) *bytes = 0;
    if (!allowed) return out;
    for (size_t i = 0; i < c.size(); ++i) order.push_back(i);
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return c[a].modelDrawn != c[b].modelDrawn ? c[a].modelDrawn > c[b].modelDrawn : c[a].indices > c[b].indices;
    });
    std::vector<uintptr_t> vbs;
    uint64_t used = 0;
    for (size_t i : order) {
        if (out.size() >= kCarsBoundsMeshes) break;
        const bool shared = std::find(vbs.begin(), vbs.end(), c[i].vb) != vbs.end();
        const uint64_t cost = c[i].ibBytes + (shared ? 0 : c[i].vbBytes);
        if (used + cost > kCarsBoundsBytes) continue;
        used += cost;
        if (!shared) vbs.push_back(c[i].vb);
        out.push_back(i);
    }
    if (bytes) *bytes = used;
    return out;
}
// A mesh's bounds plausible: finite (cars_mesh_bounds checked it, within kCarsPartMaxM of its node's origin after the
// model's scale) and not a point.
inline bool cars_bounds_plausible(const CarsBounds& b) {
    return b.ok && std::max({b.extent(0), b.extent(1), b.extent(2)}) > 1e-4;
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
    CarsHist wheelVolumes;  // 0.9.16: wheel volumes handed a frame (with a parent or not)
    uint64_t calls[2] = {}, callsWithVolumes[2] = {}, taken[2] = {}, skipped[2] = {};
    uint64_t lateCalls = 0, paired = 0, jumped = 0, unpaired = 0, noInverse = 0, throughParent = 0;
    uint64_t copies = 0, lookups = 0, ruleChecks = 0, framesOn = 0, framesLearning = 0;
    double cpuMs = 0;
    uint64_t cpuPasses = 0;
    uint32_t lastCars = 0;  // other cars at the last learning
    // 0.9.15: per frame from kCarsNoVolumeAfterS after the first model: cars drawn (bodies of known models) and those
    // without a volume; the bounds reader's counts.
    CarsHist carsSeen, noVolume;
    uint64_t boundsCopied = 0, boundsOk = 0, boundsFailedRange = 0, boundsFailedPoint = 0, boundsFailedCopy = 0,
             boundsNotBack = 0, boundsTooLarge = 0, boundsBytes = 0, boundsBatches = 0, boundsSkippedFrames = 0;
    double boundsMs = 0;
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
    const uint32_t seen = t.carsSeen.median(), without = t.noVolume.median();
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
        if (t.carsSeen.frames && without * 10 > seen)
            fail(printf_string("cars without a volume %u of %u a frame (median), above a tenth", without, seen));
    }
    pass = failed.empty();
    return printf_string(
        "ac gate fg-objects: models=%zu cars_seen=%u volumes=%u paired=%.1f wheels=%u wheel_volumes=%u object_fit=%.1f "
        "world_fit_there=%.1f object_judged=%llu contiguous=%s uncovered=%u complete=%u/%zu no_volume=%u -> %s%s",
        k.models.size(), t.lastCars, t.volumes.median(), t.pairedPct(), t.wheels.median(), t.wheelVolumes.median(), obj,
        wld, static_cast<unsigned long long>(f.objectJudged), cars_contiguous_text(k.contiguous), t.uncovered.median(),
        cars_complete_count(k), k.models.size(), without, pass ? "PASS" : ("CHECK (" + failed + ")").c_str(),
        pass ? note.c_str() : "");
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
