// [experiment] ace_object_motion_log: the rules of the object motion recorder that need no device (tests/
// object_motion_test.cpp). A direct draw's per-object block as ACE's November census found it (recon:
// ace/32-api-level-qvfr-for-ace-scoping--35: root 2, 192 B): world at 0, prevWorld at 64, objectFlagsAndId at 128,
// lodId, batchId, numBones after it, localBoundsMin at 160, localBoundsMax at 176. Every offset is a claim the
// recorder checks on the blocks it reads, never assumed.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace simqvfr::mv12 {

inline constexpr uint32_t kObjBlockBytes = 192;  // what the recorder copies of each block
inline constexpr uint32_t kObjSlotBytes = 256;   // a block's place in our read-back buffer

// What the hook knew at the draw, beside the block read back.
struct ObjDraw {
    uint64_t vs = 0, ps = 0;  // its pipeline's shader hashes
    uint32_t indices = 0, instances = 0;
    float f[48] = {};     // the block as read back (192 B)
    bool landed = false;  // (a block of all zeros: its copy never ran before our read-back)
    bool eyePass = true;  // drawn in a pass that binds the eye rooms (false: a shadow, mirror or other pass)
};

// A block's matrix (16 floats as stored) as rows of a row-vector transform (point x M), whatever way it is stored:
// `rows` a stored row-vector matrix (translation at 12-14, last column 0 0 0 1), else column-stored (translation at
// 3, 7, 11, last row 0 0 0 1).
struct ObjMatrix {
    float m[4][4] = {};
};
inline ObjMatrix obj_matrix(const float* s, bool rows) {
    ObjMatrix r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r.m[i][j] = rows ? s[i * 4 + j] : s[j * 4 + i];
    return r;
}
// 0: neither; 1: stored as rows (affine last column); 2: stored as columns (affine last row).
inline int obj_orientation(const float* s) {
    const auto z = [](float v) { return std::isfinite(v) && std::fabs(v) < 1e-4f; };
    const auto one = [](float v) { return std::isfinite(v) && std::fabs(v - 1) < 1e-4f; };
    if (z(s[3]) && z(s[7]) && z(s[11]) && one(s[15])) return 1;
    if (z(s[12]) && z(s[13]) && z(s[14]) && one(s[15])) return 2;
    return 0;
}

// The block's fields at their claimed places.
struct ObjBlock {
    ObjMatrix world, prev;
    uint32_t flagsId = 0, lodId = 0, batchId = 0, bones = 0;
    float boundsMin[3] = {}, boundsMax[3] = {};
    int orientation = 0;  // the world's (the frame before's must agree)
    bool boundsOk = false, scaleOk = false, prevOk = false;
};
inline ObjBlock obj_block(const float* f) {
    ObjBlock b;
    b.orientation = obj_orientation(f);
    const int po = obj_orientation(f + 16);
    const bool rows = b.orientation != 2;
    b.world = obj_matrix(f, rows);
    b.prev = obj_matrix(f + 16, rows);
    b.prevOk = po == b.orientation && b.orientation != 0;
    std::memcpy(&b.flagsId, f + 32, 4), std::memcpy(&b.lodId, f + 33, 4);
    std::memcpy(&b.batchId, f + 34, 4), std::memcpy(&b.bones, f + 35, 4);
    bool ok = true;
    for (int k = 0; k < 3; ++k) {
        b.boundsMin[k] = f[40 + k], b.boundsMax[k] = f[44 + k];
        const float e = b.boundsMax[k] - b.boundsMin[k];
        ok = ok && std::isfinite(b.boundsMin[k]) && std::isfinite(b.boundsMax[k]) && e >= 0 && e < 1e4f;
    }
    b.boundsOk = ok && (b.boundsMax[0] - b.boundsMin[0]) + (b.boundsMax[1] - b.boundsMin[1]) +
                               (b.boundsMax[2] - b.boundsMin[2]) >
                           1e-4f;
    float most = 0, least = 1e30f;  // (the rotation-scale part's rows: plausible sizes)
    for (int i = 0; i < 3; ++i) {
        const float n = std::sqrt(b.world.m[i][0] * b.world.m[i][0] + b.world.m[i][1] * b.world.m[i][1] +
                                  b.world.m[i][2] * b.world.m[i][2]);
        most = std::max(most, n), least = std::min(least, n);
    }
    b.scaleOk = std::isfinite(most) && least > 1e-3f && most < 1e3f;
    return b;
}
inline float obj_matrix_diff(const ObjMatrix& a, const ObjMatrix& b) {
    float d = 0;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) d = std::max(d, std::fabs(a.m[i][j] - b.m[i][j]) / (1.0f + std::fabs(a.m[i][j])));
    return d;
}
inline bool obj_moving(const ObjBlock& b) {
    return obj_matrix_diff(b.world, b.prev) > 1e-5f;
}
// A block's world and prevWorld alone, as obj_block makes them (no bounds, scale or fields).
struct ObjPose {
    ObjMatrix world, prev;
};
inline ObjPose obj_pose(const float* f) {
    const bool rows = obj_orientation(f) != 2;
    return {obj_matrix(f, rows), obj_matrix(f + 16, rows)};
}
// obj_moving(obj_block(f)) from the two matrices alone: the same answer. A world equal to prevWorld bit for bit
// differs by nothing.
inline bool obj_moving_at(const float* f) {
    if (std::memcmp(f, f + 16, 64) == 0) return false;
    const ObjPose p = obj_pose(f);
    return obj_matrix_diff(p.world, p.prev) > 1e-5f;
}
inline float obj_moved(const ObjMatrix& a, const ObjMatrix& b) {  // translation between them
    const float d[3] = {a.m[3][0] - b.m[3][0], a.m[3][1] - b.m[3][1], a.m[3][2] - b.m[3][2]};
    return std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
}
inline float obj_turned_deg(const ObjMatrix& a, const ObjMatrix& b) {  // the largest angle between their axes
    float worst = 1;
    for (int i = 0; i < 3; ++i) {
        float na = 0, nb = 0, dot = 0;
        for (int j = 0; j < 3; ++j)
            na += a.m[i][j] * a.m[i][j], nb += b.m[i][j] * b.m[i][j], dot += a.m[i][j] * b.m[i][j];
        if (na > 0 && nb > 0) worst = std::min(worst, dot / std::sqrt(na * nb));
    }
    return std::acos(std::max(-1.0f, std::min(1.0f, worst))) * 57.2957795f;
}

// The layout's verdict over a frame's blocks: recognised when nearly every landed block is affine one way (both
// matrices), has bounds with min <= max and plausible sizes. Null: recognised; else why not.
struct ObjLayout {
    uint32_t landed = 0, rows = 0, columns = 0, neither = 0, prevAgrees = 0, bounds = 0, scale = 0;
};
inline ObjLayout obj_layout(const std::vector<ObjDraw>& draws) {
    ObjLayout l;
    for (const ObjDraw& d : draws) {
        if (!d.landed) continue;
        ++l.landed;
        const ObjBlock b = obj_block(d.f);
        b.orientation == 1 ? ++l.rows : b.orientation == 2 ? ++l.columns : ++l.neither;
        l.prevAgrees += b.prevOk ? 1 : 0;
        l.bounds += b.boundsOk ? 1 : 0;
        l.scale += b.scaleOk ? 1 : 0;
    }
    return l;
}
inline const char* obj_layout_refusal(const ObjLayout& l) {
    if (l.landed < 8) return "fewer than 8 blocks read back";
    const uint32_t affine = std::max(l.rows, l.columns);
    if (affine * 100 < l.landed * 95) return "under 95% of the world matrices affine one way";
    if (l.prevAgrees * 100 < l.landed * 95) return "under 95% of the previous world matrices affine the same way";
    if (l.bounds * 100 < l.landed * 90) return "under 90% of the bounds with min <= max and plausible sizes";
    if (l.scale * 100 < l.landed * 90) return "under 90% of the world matrices of plausible scale";
    return nullptr;
}

// A draw's identity across two frames: what the draw itself carries (its id word, lod, batch, bounds, its mesh's
// index count and shaders), never its order in the frame.
inline uint64_t obj_key(const ObjDraw& d, const ObjBlock& b) {
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    mix(b.flagsId), mix(b.lodId), mix(b.batchId), mix(d.indices), mix(d.vs), mix(d.ps);
    for (int k = 0; k < 3; ++k) {
        uint32_t u, v;
        std::memcpy(&u, &b.boundsMin[k], 4), std::memcpy(&v, &b.boundsMax[k], 4);
        mix(u), mix(v);
    }
    return h;
}
// obj_key(d, obj_block(d.f)) from the block's words as stored (no block made): the same key.
inline uint64_t obj_key_of(const ObjDraw& d) {
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    const auto word = [&](int at) {
        uint32_t u;
        std::memcpy(&u, d.f + at, 4);
        return u;
    };
    mix(word(32)), mix(word(33)), mix(word(34)), mix(d.indices), mix(d.vs), mix(d.ps);
    for (int k = 0; k < 3; ++k) mix(word(40 + k)), mix(word(44 + k));
    return h;
}
// A frame's landed draws by key, sorted (key, index): a key's draws are one run (obj_space, obj_prev_verdict).
inline void obj_keys_sorted(const std::vector<ObjDraw>& a, std::vector<std::pair<uint64_t, uint32_t>>& out) {
    out.clear();
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].landed) out.push_back({obj_key_of(a[i]), static_cast<uint32_t>(i)});
    std::sort(out.begin(), out.end());
}
// The run of `key` in sorted keys: its first entry and its length (0: not there).
inline size_t obj_key_run(const std::vector<std::pair<uint64_t, uint32_t>>& keys, uint64_t key,
                          const std::pair<uint64_t, uint32_t>*& first) {
    const auto lo = std::lower_bound(keys.begin(), keys.end(), std::pair<uint64_t, uint32_t>{key, 0});
    const auto hi = std::upper_bound(lo, keys.end(), std::pair<uint64_t, uint32_t>{key, UINT32_MAX});
    first = lo != hi ? &*lo : nullptr;
    return static_cast<size_t>(hi - lo);
}

// Two consecutive frames: does prevWorld hold the frame before's world?
struct ObjPrevVerdict {
    uint32_t matched = 0, ambiguous = 0;       // draws found once in both frames (by key), keys seen more than once
    uint32_t prevIsBefore = 0, prevIsOwn = 0;  // N+1's prevWorld == N's world; == its own world while it moved
    uint32_t movingMatched = 0, movingPrevIsBefore = 0, neither = 0, zero = 0;
};
// `offset`: the camera's step between the frames for worlds relative to each frame's camera (prevWorld about the
// camera now: the frame before's world is prevWorld moved by the step); null: absolute worlds.
// Two worlds alike: their axes within `axes` (unitless) and their places within `metres`.
inline bool obj_matrix_close(const ObjMatrix& a, const ObjMatrix& b, float axes, float metres) {
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            if (!(std::fabs(a.m[i][j] - b.m[i][j]) <= axes)) return false;
    for (int j = 0; j < 3; ++j)
        if (!(std::fabs(a.m[3][j] - b.m[3][j]) <= metres)) return false;
    return true;
}
inline ObjPrevVerdict obj_prev_verdict(const std::vector<ObjDraw>& a, const std::vector<ObjDraw>& b,
                                       const float* offset = nullptr) {
    ObjPrevVerdict v;
    // (each frame's keys sorted, kept per thread between read-backs: no map, no allocation; the matrices made only
    // for a draw matched)
    static thread_local std::vector<std::pair<uint64_t, uint32_t>> keysA, keysB;
    obj_keys_sorted(a, keysA), obj_keys_sorted(b, keysB);
    for (const ObjDraw& d : b) {
        if (!d.landed) continue;
        const uint64_t k = obj_key_of(d);
        const std::pair<uint64_t, uint32_t>*inA = nullptr, *inB = nullptr;
        const size_t countA = obj_key_run(keysA, k, inA);
        if (!countA) continue;
        if (countA != 1 || obj_key_run(keysB, k, inB) != 1) {
            ++v.ambiguous;
            continue;
        }
        ++v.matched;
        const ObjPose nb = obj_pose(d.f), ab = obj_pose(a[inA->second].f);
        bool allZero = true;
        for (int i = 16; i < 32; ++i) allZero = allZero && d.f[i] == 0;
        ObjMatrix prev = nb.prev;
        if (offset)
            for (int c = 0; c < 3; ++c) prev.m[3][c] += offset[c];
        // (the places within 1 cm with the camera's step put in, as the rows' floats allow far from the origin;
        // within 0.1 mm without it)
        const bool before = obj_matrix_close(prev, ab.world, 1e-4f, offset ? 0.01f : 1e-4f);
        const bool own = obj_matrix_diff(nb.prev, nb.world) < 1e-6f;
        const bool moved = obj_matrix_diff(nb.world, ab.world) > 1e-5f;
        if (allZero) ++v.zero;
        if (before) ++v.prevIsBefore;
        if (own && moved) ++v.prevIsOwn;
        if (!before && !(own && !moved) && !allZero) ++v.neither;
        if (moved) ++v.movingMatched, v.movingPrevIsBefore += before ? 1 : 0;
    }
    return v;
}

// The world's space: static draws (world == prevWorld in both frames) matched across the frames: the same world in
// both (absolute, or a camera that didn't move), or all moved by one translation (camera-relative).
struct ObjSpace {
    uint32_t statics = 0, same = 0, shifted = 0;
    float shift[3] = {};          // the common translation (of the shifted ones)
    float medianTranslation = 0;  // |translation| of the static draws (absolute worlds: large)
};
inline ObjSpace obj_space(const std::vector<ObjDraw>& a, const std::vector<ObjDraw>& b) {
    ObjSpace s;
    // (a's keys sorted and the working vectors kept per thread between read-backs: no map, no allocation; the
    // matrices made only for a draw matched once and static)
    static thread_local std::vector<std::pair<uint64_t, uint32_t>> keysA;
    static thread_local std::vector<float> lengths, dx, dy, dz;
    obj_keys_sorted(a, keysA);
    lengths.clear(), dx.clear(), dy.clear(), dz.clear();
    for (const ObjDraw& d : b) {
        if (!d.landed) continue;
        const std::pair<uint64_t, uint32_t>* inA = nullptr;
        if (obj_key_run(keysA, obj_key_of(d), inA) != 1 || obj_moving_at(d.f)) continue;
        if (obj_moving_at(a[inA->second].f)) continue;
        const ObjPose nb = obj_pose(d.f), ab = obj_pose(a[inA->second].f);
        ++s.statics;
        lengths.push_back(std::sqrt(nb.world.m[3][0] * nb.world.m[3][0] + nb.world.m[3][1] * nb.world.m[3][1] +
                                    nb.world.m[3][2] * nb.world.m[3][2]));
        if (obj_matrix_diff(nb.world, ab.world) < 1e-6f) {
            ++s.same;
        } else {
            ++s.shifted;
            dx.push_back(nb.world.m[3][0] - ab.world.m[3][0]), dy.push_back(nb.world.m[3][1] - ab.world.m[3][1]);
            dz.push_back(nb.world.m[3][2] - ab.world.m[3][2]);
        }
    }
    const auto median = [](std::vector<float>& v) {
        if (v.empty()) return 0.0f;
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    };
    s.medianTranslation = median(lengths);
    s.shift[0] = median(dx), s.shift[1] = median(dy), s.shift[2] = median(dz);
    return s;
}

// A frame's moving draws grouped by their world matrix (a part of an object: a body, a wheel), each group's local
// bounds joined, its move and turn a frame, and a guess at what it is by its size alone.
struct ObjGroup {
    ObjMatrix world, prev;
    uint32_t draws = 0, bones = 0, oneInstance = 0, noShape = 0;  // (noShape: no usable bounds)
    uint32_t otherPass = 0;                                       // its draws in passes that don't bind the eye rooms
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    float moved = 0, turned = 0;
    const char* kind = "other";
};
inline const char* obj_kind(const float (&e)[3]) {
    float s[3] = {e[0], e[1], e[2]};
    std::sort(s, s + 3);  // smallest first
    if (s[0] > 0.6f && s[0] < 2.2f && s[1] > 1.2f && s[1] < 2.6f && s[2] > 3.0f && s[2] < 6.5f) return "a car body";
    // (a wheel: two extents a diameter alike, the third a width)
    if (s[1] > 0.4f && s[2] < 1.0f && std::fabs(s[1] - s[2]) < 0.15f * s[2] && s[0] > 0.1f && s[0] < 0.5f)
        return "a wheel";
    return "other";
}
inline std::vector<ObjGroup> obj_groups(const std::vector<ObjDraw>& draws) {
    std::vector<ObjGroup> g;
    for (const ObjDraw& d : draws) {
        if (!d.landed) continue;
        const ObjBlock b = obj_block(d.f);
        if (b.orientation == 0 || !obj_moving(b)) continue;
        ObjGroup* at = nullptr;
        for (ObjGroup& x : g) {
            if (std::fabs(x.world.m[3][0] - b.world.m[3][0]) > 1e-3f ||
                std::fabs(x.world.m[3][2] - b.world.m[3][2]) > 1e-3f)
                continue;  // (the place first: cheap)
            if (obj_matrix_diff(x.world, b.world) < 1e-6f) {
                at = &x;
                break;
            }
        }
        if (!at) {
            g.push_back({});
            at = &g.back();
            at->world = b.world, at->prev = b.prev;
            at->moved = obj_moved(b.world, b.prev), at->turned = obj_turned_deg(b.world, b.prev);
        }
        ++at->draws;
        at->otherPass += d.eyePass ? 0 : 1;
        at->bones += b.bones ? 1 : 0;
        at->oneInstance += d.instances == 1 ? 1 : 0;
        if (b.boundsOk)
            for (int k = 0; k < 3; ++k)
                at->lo[k] = std::min(at->lo[k], b.boundsMin[k]), at->hi[k] = std::max(at->hi[k], b.boundsMax[k]);
        else
            ++at->noShape;
    }
    for (ObjGroup& x : g) {
        float e[3];
        for (int k = 0; k < 3; ++k) e[k] = x.hi[k] >= x.lo[k] ? x.hi[k] - x.lo[k] : 0;
        x.kind = obj_kind(e);
    }
    std::sort(g.begin(), g.end(), [](const ObjGroup& a, const ObjGroup& b) {
        const auto vol = [](const ObjGroup& x) {
            float v = 1;
            for (int k = 0; k < 3; ++k) v *= x.hi[k] >= x.lo[k] ? x.hi[k] - x.lo[k] : 0;
            return v;
        };
        return vol(a) > vol(b);
    });
    return g;
}

// A point through an affine row-vector matrix's inverse (p = q x M: q = (p - T) x inverse(R)); false: not invertible.
inline bool obj_to_local(const ObjMatrix& m, const float (&p)[3], float (&q)[3]) {
    const float (&r)[4][4] = m.m;
    const float det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) -
                      r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
                      r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
    if (!std::isfinite(det) || std::fabs(det) < 1e-12f) return false;
    float inv[3][3];
    inv[0][0] = (r[1][1] * r[2][2] - r[1][2] * r[2][1]) / det,
    inv[0][1] = (r[0][2] * r[2][1] - r[0][1] * r[2][2]) / det;
    inv[0][2] = (r[0][1] * r[1][2] - r[0][2] * r[1][1]) / det,
    inv[1][0] = (r[1][2] * r[2][0] - r[1][0] * r[2][2]) / det;
    inv[1][1] = (r[0][0] * r[2][2] - r[0][2] * r[2][0]) / det,
    inv[1][2] = (r[0][2] * r[1][0] - r[0][0] * r[1][2]) / det;
    inv[2][0] = (r[1][0] * r[2][1] - r[1][1] * r[2][0]) / det,
    inv[2][1] = (r[0][1] * r[2][0] - r[0][0] * r[2][1]) / det;
    inv[2][2] = (r[0][0] * r[1][1] - r[0][1] * r[1][0]) / det;
    const float d[3] = {p[0] - r[3][0], p[1] - r[3][1], p[2] - r[3][2]};
    for (int j = 0; j < 3; ++j) q[j] = d[0] * inv[0][j] + d[1] * inv[1][j] + d[2] * inv[2][j];
    return true;
}
// The moving matrix groups joined into objects (cars), by geometry alone (no size, class or name decides): groups
// taken largest first; one whose place lies inside an object's first box (in that box's own space, grown by `grow`;
// inside several: the one it sits deepest in) joins that object, else starts one. For the log: what each object has and lacks.
struct ObjCar {
    size_t body = 0;                  // its first (largest) group: an index into the groups
    float inv[3][3] = {}, t[3] = {};  // (its first box's inverse, made once: the joins test against it)
    bool invOk = false;
    uint32_t parts = 0, draws = 0, bones = 0, oneInstance = 0, noShape = 0;
    float extent[3] = {};  // its first group's box, sorted smallest first (0: no bounds)
    float place[3] = {};   // its first group's world place
    float lo[3] = {}, hi[3] = {}, mid[3] = {}, half[3] = {};  // (its first box grown, its centre and half sizes: once)
    bool box = false;                                         // (its first box usable for joins)
};
inline std::vector<ObjCar> obj_cars(const std::vector<ObjGroup>& g, float grow = 0.3f,
                                    std::vector<size_t>* carOf = nullptr) {
    std::vector<ObjCar> cars;
    cars.reserve(g.size());
    if (carOf) carOf->assign(g.size(), 0);
    for (size_t i = 0; i < g.size(); ++i) {
        const ObjGroup& x = g[i];
        const float p[3] = {x.world.m[3][0], x.world.m[3][1], x.world.m[3][2]};
        ObjCar* in = nullptr;
        float best = 1e30f;  // (inside several boxes: the one it sits deepest in, by its box's half sizes)
        for (ObjCar& c : cars) {
            if (!c.box) continue;
            float q[3];
            const float d[3] = {p[0] - c.t[0], p[1] - c.t[1], p[2] - c.t[2]};
            for (int j = 0; j < 3; ++j) q[j] = d[0] * c.inv[0][j] + d[1] * c.inv[1][j] + d[2] * c.inv[2][j];
            if (!(q[0] >= c.lo[0] && q[0] <= c.hi[0] && q[1] >= c.lo[1] && q[1] <= c.hi[1] && q[2] >= c.lo[2] &&
                  q[2] <= c.hi[2]))
                continue;
            float depth = 0;  // (only for a box it lies inside: the only case it decides)
            for (int k = 0; k < 3; ++k) depth = std::max(depth, std::fabs(q[k] - c.mid[k]) / c.half[k]);
            if (depth < best) best = depth, in = &c;
        }
        if (!in) {
            cars.push_back({});
            in = &cars.back();
            in->body = i;
            for (int k = 0; k < 3; ++k) in->extent[k] = x.hi[k] >= x.lo[k] ? x.hi[k] - x.lo[k] : 0, in->place[k] = p[k];
            std::sort(in->extent, in->extent + 3);
            // (the inverse once: unit vectors through it give its rows)
            float e[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
            ObjMatrix noT = x.world;
            noT.m[3][0] = noT.m[3][1] = noT.m[3][2] = 0;
            in->invOk = true;
            for (int r = 0; r < 3 && in->invOk; ++r) in->invOk = obj_to_local(noT, e[r], in->inv[r]);
            for (int k = 0; k < 3; ++k) in->t[k] = x.world.m[3][k];
            in->box = !(x.hi[0] < x.lo[0]) && in->invOk;
            for (int k = 0; k < 3; ++k) {
                in->lo[k] = x.lo[k] - grow, in->hi[k] = x.hi[k] + grow;
                in->mid[k] = 0.5f * (x.lo[k] + x.hi[k]), in->half[k] = std::max(0.5f * (x.hi[k] - x.lo[k]), 1e-3f);
            }
        }
        if (carOf) (*carOf)[i] = static_cast<size_t>(in - cars.data());
        ++in->parts, in->draws += x.draws, in->bones += x.bones, in->oneInstance += x.oneInstance;
        in->noShape += x.noShape;
    }
    return cars;
}

// ---- [experiment] ace_object_motion: the moving draws as volumes for the vectors (object_volumes.cpp)

// Whether the worlds are the camera rows' world: on two read-backs with the camera moved (more than 1 cm), the static
// draws keep their world (90% or more of at least 8). A shift shared by them (half or more) is camera-relative.
// Null: they fit; else why not.
// `landed` and `moving` the later read-back's draws: nearly all of them moving as the camera moves is camera-relative
// too (each frame's worlds about its own camera).
inline const char* obj_space_refusal(const ObjSpace& s, float camMoved, uint32_t landed = 0, uint32_t moving = 0) {
    if (camMoved > 0.01f && landed >= 50 && moving * 10 >= landed * 9)
        return "nearly every draw's world moves as the camera moves: camera-relative, not the camera rows' world";
    if (s.statics < 8) return "fewer than 8 static draws matched in two read-backs: the space not proven yet";
    if (s.shifted * 2 >= s.statics)
        return "the static draws' worlds shift together as the camera moves: camera-relative, not the camera rows' "
               "world";
    if (camMoved <= 0.01f) return "the camera hasn't moved between two read-backs: the space not proven yet";
    if (s.same * 10 < s.statics * 9) return "the static draws' worlds don't stay put: the space not recognised";
    return nullptr;
}

// The worlds' space from two read-backs, the camera moved `camMoved` (the rows' world) between them: absolute (the
// static draws keep their world), relative to the camera of each frame (they all shift by minus the camera's step,
// within 5 cm: the game's camera-relative worlds, ACE's), not proven yet, or refused. `why` says which.
struct ObjSpaceKind {
    int kind = 0;  // 0 not proven yet, 1 absolute, 2 relative to the camera now, -1 refused
    const char* why = "";
};
inline ObjSpaceKind obj_space_kind(const ObjSpace& s, const float (&camMoved)[3], uint32_t landed, uint32_t moving) {
    const float cm = std::sqrt(camMoved[0] * camMoved[0] + camMoved[1] * camMoved[1] + camMoved[2] * camMoved[2]);
    if (cm > 0.01f && landed >= 50 && moving * 10 >= landed * 9)
        return {-1,
                "nearly every draw's world moves as the camera moves: worlds about each frame's camera with "
                "prevWorld about the frame before's (not ACE's way)"};
    if (s.statics < 8) return {0, "fewer than 8 static draws matched in two read-backs: the space not proven yet"};
    if (cm <= 0.01f) return {0, "the camera hasn't moved between two read-backs: the space not proven yet"};
    if (s.shifted * 2 >= s.statics) {
        const float off = std::sqrt((s.shift[0] + camMoved[0]) * (s.shift[0] + camMoved[0]) +
                                    (s.shift[1] + camMoved[1]) * (s.shift[1] + camMoved[1]) +
                                    (s.shift[2] + camMoved[2]) * (s.shift[2] + camMoved[2]));
        if (off <= 0.05f)
            return {2, "relative to the camera of the frame now (the static draws shift by minus its step)"};
        return {-1, "the static draws' worlds shift together, not by the camera's step: the space not recognised"};
    }
    if (s.same * 10 < s.statics * 9) return {-1, "the static draws' worlds don't stay put: the space not recognised"};
    return {1, "the rows' world (the static draws keep their world)"};
}
// A draw's mesh, from what the hook sees at the draw (its index buffer place, first index, count, base vertex and its
// shaders): the same mesh of two cars of one model is one mesh, and so are its local bounds.
inline uint64_t obj_mesh_key(uint64_t ibVa, uint32_t startIndex, uint32_t indices, int32_t baseVertex, uint64_t vs,
                             uint64_t ps) {
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    mix(ibVa), mix(startIndex), mix(indices), mix(static_cast<uint32_t>(baseVertex)), mix(vs), mix(ps);
    return h;
}
// What the read-backs taught about a mesh: its local bounds, where it was last and whether it moved lately.
struct ObjMesh {
    float lo[3] = {}, hi[3] = {};
    float place[3] = {};     // its world translation at its last read-back
    ObjMatrix world;         // its world at its last read-back (the joined boxes' space)
    uint32_t lastSeen = 0;   // the frame stamp of that read-back
    uint32_t lastMoved = 0;  // ... of the last one where world != prevWorld
    uint32_t spinSeen = 0;   // ... of the last one where it turned about its narrow axis (a wheel, a disc)
    uint64_t group = 0;      // its matrix group at that read-back (meshes drawn with one world)
    uint64_t object = 0;     // its object at that read-back: its first box's mesh (0: none, or shared)
    uint32_t occurrences = 0, worlds = 0;  // its draws in that read-back, and their distinct worlds
    bool shared = false;  // drawn with several worlds (one car model several times): no object, a slot each
    bool bounds = false;
};
// A world's bits as a key (draws of one matrix group share them exactly).
inline uint64_t obj_matrix_key(const float* m) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 16; ++i) {
        uint32_t u;
        std::memcpy(&u, m + i, 4);
        h = (h ^ u) * 1099511628211ull;
    }
    return h;
}
// Whether a part turned about its own narrowest axis between the frames (more than `minDeg` a frame, the turn's axis
// within 25 degrees of it), round about that axis: a wheel or a disc spinning, told by its motion. `lo`/`hi` its
// bounds. (A wheel's turn a frame aliases past 180 degrees at speed; any frame seen spinning keeps it a cylinder for
// the recent frames.)
inline bool obj_spins(const ObjMatrix& now, const ObjMatrix& before, const float (&lo)[3], const float (&hi)[3],
                      float minDeg = 3.0f) {
    int k = 0;
    for (int j = 1; j < 3; ++j)
        if (hi[j] - lo[j] < hi[k] - lo[k]) k = j;
    // (round about that axis: the other two sizes within 20%; a long body yawing about its height isn't)
    const float s1 = hi[(k + 1) % 3] - lo[(k + 1) % 3], s2 = hi[(k + 2) % 3] - lo[(k + 2) % 3];
    if (std::fabs(s1 - s2) > 0.2f * std::max(s1, s2)) return false;
    // (the turn in the part's own space: M = R_now x inverse(R_before), the rows normalised)
    float a[3][3], c[3][3];
    for (int i = 0; i < 3; ++i) {
        float ln = 0, lb = 0;
        for (int j = 0; j < 3; ++j) ln += now.m[i][j] * now.m[i][j], lb += before.m[i][j] * before.m[i][j];
        ln = std::sqrt(ln), lb = std::sqrt(lb);
        if (ln < 1e-6f || lb < 1e-6f) return false;
        for (int j = 0; j < 3; ++j) a[i][j] = now.m[i][j] / ln, c[i][j] = before.m[i][j] / lb;
    }
    float m[3][3];  // a x transpose(c) (c orthonormal: its inverse)
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) m[i][j] = a[i][0] * c[j][0] + a[i][1] * c[j][1] + a[i][2] * c[j][2];
    const float cosA = std::clamp((m[0][0] + m[1][1] + m[2][2] - 1) * 0.5f, -1.0f, 1.0f);
    const float deg = std::acos(cosA) * 57.29578f;
    if (!(deg > minDeg)) return false;
    const float ax[3] = {m[1][2] - m[2][1], m[2][0] - m[0][2], m[0][1] - m[1][0]};
    const float n = std::sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
    return n > 1e-6f && std::fabs(ax[k]) / n > 0.906f;  // (cos 25 degrees)
}
// A read-back learnt: each mesh's bounds, place, world and motion; the moving draws' matrix groups (by their world's
// bits, hashed) joined into objects (obj_cars); a mesh drawn with several worlds marked shared (its slots each their
// own object: one car model several times); repeats of one world (other passes) counted. Returns the groups found.
struct ObjLearnt {
    size_t groups = 0, objects = 0, shared = 0;
};
// The tests' clock on obj_learn's steps (us): the moving draws found, grouped, groups ordered, objects joined, meshes'
// worlds counted, object ids, meshes updated.
struct ObjLearnSteps {
    static constexpr int kSteps = 7;
    double us[kSteps] = {};
};
inline ObjLearnt obj_learn(const std::vector<ObjDraw>& draws, const std::vector<uint64_t>& mesh, uint32_t stamp,
                           std::unordered_map<uint64_t, ObjMesh>& meshes, ObjLearnSteps* steps = nullptr) {
    ObjLearnt out;
    // (the working vectors kept per thread between read-backs: no allocation or construction a read-back)
    struct Scratch {
        std::vector<ObjGroup> g, sorted;
        std::vector<int> groupOf;
        std::vector<uint64_t> keyOf;
        std::vector<ObjBlock> blocks;
        std::vector<std::pair<uint64_t, uint32_t>> moving;
        std::vector<uint8_t> look;
        std::vector<size_t> order, rank, carOf;
        std::vector<std::pair<uint64_t, uint64_t>> mw;
    };
    static thread_local Scratch scratch;
    auto at = std::chrono::steady_clock::now();
    const auto step = [&](int s) {
        if (!steps) return;
        const auto t = std::chrono::steady_clock::now();
        steps->us[s] = std::chrono::duration<double, std::micro>(t - at).count();
        at = t;
    };
    std::vector<ObjGroup>& g = scratch.g;
    g.clear();
    std::vector<int>& groupOf = scratch.groupOf;
    groupOf.assign(draws.size(), -1);
    std::vector<uint64_t>& keyOf = scratch.keyOf;
    keyOf.assign(draws.size(), 0);
    std::vector<ObjBlock>& blocks = scratch.blocks;  // (an entry read only where this read-back wrote it)
    if (blocks.size() < draws.size()) blocks.resize(draws.size());
    std::vector<std::pair<uint64_t, uint32_t>>& moving = scratch.moving;  // (world key, draw): sorted, a group a key
    moving.clear();
    std::vector<uint8_t>& look = scratch.look;  // (only the moving draws looked at: a static one never becomes one)
    look.assign(draws.size(), 0);
    for (size_t i = 0; i < draws.size(); ++i) {
        if (!draws[i].landed || std::memcmp(draws[i].f, draws[i].f + 16, 64) == 0) continue;
        const ObjBlock& k = blocks[i] = obj_block(draws[i].f);
        if (!k.orientation || !obj_moving(k)) continue;
        keyOf[i] = obj_matrix_key(draws[i].f), look[i] = 1;
        moving.push_back({keyOf[i], static_cast<uint32_t>(i)});
    }
    step(0);
    std::sort(moving.begin(), moving.end());
    g.reserve(moving.size());
    for (size_t n = 0; n < moving.size(); ++n) {
        const size_t i = moving[n].second;
        const ObjBlock& k = blocks[i];
        if (n == 0 || moving[n].first != moving[n - 1].first) {
            g.push_back({});
            g.back().world = k.world, g.back().prev = k.prev;  // (moved, turned: the recorder's lines only)
        }
        ObjGroup& x = g.back();
        groupOf[i] = static_cast<int>(g.size() - 1);
        ++x.draws, x.bones += k.bones ? 1 : 0, x.oneInstance += draws[i].instances == 1 ? 1 : 0;
        if (k.boundsOk)
            for (int c = 0; c < 3; ++c)
                x.lo[c] = std::min(x.lo[c], k.boundsMin[c]), x.hi[c] = std::max(x.hi[c], k.boundsMax[c]);
        else
            ++x.noShape;
    }
    step(1);
    // (the groups largest first, as obj_cars takes them)
    std::vector<size_t>&order = scratch.order, &rank = scratch.rank;
    order.resize(g.size()), rank.resize(g.size());
    for (size_t i = 0; i < g.size(); ++i) order[i] = i;
    const auto vol = [&](size_t i) {
        float v = 1;
        for (int k = 0; k < 3; ++k) v *= g[i].hi[k] >= g[i].lo[k] ? g[i].hi[k] - g[i].lo[k] : 0;
        return v;
    };
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b2) { return vol(a) > vol(b2); });
    std::vector<ObjGroup>& sorted = scratch.sorted;
    sorted.resize(g.size());
    for (size_t r = 0; r < order.size(); ++r) sorted[r] = g[order[r]], rank[order[r]] = r;
    step(2);
    std::vector<size_t>& carOf = scratch.carOf;
    const std::vector<ObjCar> cars = obj_cars(sorted, 0.3f, &carOf);
    step(3);
    // (each mesh's draws and distinct worlds in this read-back)
    struct Seen {
        uint32_t draws = 0, worlds = 0;
    };
    std::vector<std::pair<uint64_t, Seen>> seenList;  // (sorted by mesh: a binary search, no map)
    {  // (mesh, world) pairs sorted: each mesh's draws and distinct worlds
        std::vector<std::pair<uint64_t, uint64_t>>& mw = scratch.mw;
        mw.clear();
        for (size_t i = 0; i < draws.size(); ++i)
            if (look[i]) mw.push_back({mesh[i], keyOf[i]});
        std::sort(mw.begin(), mw.end());
        for (size_t i = 0; i < mw.size(); ++i) {
            if (seenList.empty() || seenList.back().first != mw[i].first) seenList.push_back({mw[i].first, {}});
            Seen& s = seenList.back().second;
            ++s.draws;
            if (i == 0 || mw[i] != mw[i - 1]) ++s.worlds;
        }
    }
    const auto seen = [&](uint64_t m) -> Seen {
        const auto it = std::lower_bound(seenList.begin(), seenList.end(), m,
                                         [](const std::pair<uint64_t, Seen>& e, uint64_t k) { return e.first < k; });
        return it != seenList.end() && it->first == m ? it->second : Seen{};
    };
    step(4);
    // (an object's id: its first box's mesh, when that mesh isn't shared)
    std::vector<uint64_t> carId(cars.size(), 0);
    for (size_t i = 0; i < draws.size(); ++i)
        if (groupOf[i] >= 0) {
            const size_t r = rank[static_cast<size_t>(groupOf[i])], c = carOf[r];
            if (cars[c].body == r && !carId[c] && seen(mesh[i]).worlds == 1) carId[c] = mesh[i];
        }
    step(5);
    for (size_t i = 0; i < draws.size(); ++i) {
        if (!look[i]) continue;
        const ObjBlock& k = blocks[i];
        if (!k.boundsOk || !k.orientation) continue;
        ObjMesh& m = meshes[mesh[i]];
        std::memcpy(m.lo, k.boundsMin, sizeof(m.lo)), std::memcpy(m.hi, k.boundsMax, sizeof(m.hi));
        m.bounds = true;
        for (int c = 0; c < 3; ++c) m.place[c] = k.world.m[3][c];
        m.world = k.world;
        m.lastSeen = stamp;
        const Seen s = seen(mesh[i]);
        m.occurrences = s.draws, m.worlds = s.worlds, m.shared = m.worlds > 1;
        m.group = mesh[i], m.object = 0;
        if (groupOf[i] < 0) continue;
        m.lastMoved = stamp;  // (our own car's parts too: their true motion against the camera)
        if (obj_spins(k.world, k.prev, m.lo, m.hi)) m.spinSeen = stamp;  // (games with wheel matrices; ACE has none)
        if (!m.shared) {
            const size_t r = rank[static_cast<size_t>(groupOf[i])];
            m.group = keyOf[i], m.object = carId[carOf[r]];
        }
    }
    out.groups = g.size(), out.objects = cars.size();
    for (const auto& s : seenList) out.shared += s.second.worlds > 1 ? 1 : 0;
    step(6);
    return out;
}
// The resolve's inverse block x its current block (row vectors, 16 floats each) against the identity. Multiplied in
// double about the camera (the inverse's camera row: inverse x T(-camera) and T(camera) x current), so no large offset
// enters the arithmetic. What stays is the rounding the float inputs already hold: each element is judged against it,
// float's epsilon times its terms |inverse| x |current| as stored, times kObjRoundingUlps, plus a small floor. ACE's
// blocks 900-1200 m from the origin round by 1e-4 to 1e-3, 0.3 to 1.4 of one epsilon; a wrong block (the frame
// before's, the other eye's, a moved row) lies thousands of bounds away. `ratio`: the worst element's residual over its
// bound (1 at the limit).
inline constexpr double kObjRoundingUlps = 8, kObjRoundingFloor = 1e-6;
inline bool obj_current_check(const float* inv, const float* cur, double* ratio = nullptr, double* worst = nullptr) {
    double a[4][4], c[4][4], cam[3] = {};
    for (int i = 0; i < 16; ++i) a[i / 4][i % 4] = inv[i], c[i / 4][i % 4] = cur[i];
    if (std::fabs(a[2][3]) > 1e-30)
        for (int k = 0; k < 3; ++k) cam[k] = a[2][k] / a[2][3];
    double ar[4][4], cr[4][4];  // (inverse x T(-camera); T(camera) x current)
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            ar[i][j] = a[i][j] - (j < 3 ? a[i][3] * cam[j] : 0);
            cr[i][j] = c[i][j] + (i == 3 ? cam[0] * c[0][j] + cam[1] * c[1][j] + cam[2] * c[2][j] : 0);
        }
    double pr[4][4] = {}, terms[4][4] = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) pr[i][j] += ar[i][k] * cr[k][j], terms[i][j] += std::fabs(a[i][k] * c[k][j]);
    const double s = pr[3][3];
    double r = 0, w = 0;
    bool ok = s != 0 && std::isfinite(s);
    for (int i = 0; i < 4 && ok; ++i)
        for (int j = 0; j < 4; ++j) {
            const double res = std::fabs(pr[i][j] / s - (i == j ? 1.0 : 0.0));
            const double bound =
                kObjRoundingUlps * 1.1920928955078125e-7 * terms[i][j] / std::fabs(s) + kObjRoundingFloor;
            if (!std::isfinite(res)) ok = false;
            r = std::max(r, res / bound), w = std::max(w, res);
        }
    if (ratio) *ratio = ok ? r : INFINITY;
    if (worst) *worst = ok ? w : INFINITY;
    return ok && r <= 1;
}
// A part's volume in its own space: the box of its bounds; a cylinder about its narrowest axis only for a part seen
// spinning about it (`spins`), its radius enclosing the round outline (the larger of the other two half sizes) and
// its half width the narrow one. Shape as SQVFR_VOLUME_* (0 box, 3 cylinder).
// The margin every volume gets past its part's bounds: a surface lying on its bounds (a box-like body's faces) is
// unprojected from the depth with float and depth error, half of it just outside without one.
inline constexpr float kObjVolumeMargin = 0.02f;  // metres (the part's own units)
// With worlds about the camera now: their single origin for both eyes isn't known (an eye, or between them); each eye's
// own camera is taken, so a volume may sit up to half the eyes' distance off: this much more margin (half of 7 cm).
inline constexpr float kObjRelativeMargin = 0.035f;
// The most a car's world may move in a frame and still be paired with its prevWorld: this speed over the frame's time
// (a racing car's top speed with room; a further jump, a reset or a teleport, takes no volume that frame).
inline constexpr float kObjMaxSpeedMps = 120.0f;
// The frame's time it is taken over: the game's measured frame, held to these bounds (a stall counts as the longest).
inline constexpr float kObjFrameSecondsMin = 1.0f / 240, kObjFrameSecondsMax = 1.0f / 15;
// A frame's most move in metres: the speed over the frame's time, 1.5 times for a frame that came late.
inline float obj_max_move(float frameSeconds) {
    const float s = std::isfinite(frameSeconds) ? frameSeconds : kObjFrameSecondsMax;
    return kObjMaxSpeedMps * 1.5f * std::clamp(s, kObjFrameSecondsMin, kObjFrameSecondsMax);
}
// The floor cut: a volume's floor raised this far above its bounds' floor (the side down along the world's up, y), so
// the road under a car keeps the road's motion (a whole-car box reaches below the tyres' contact). Measured on ACE's
// dumped frames at speed: the road lies 3.4 to 6.0 cm above the bounds floor (Ferrari 296, F1, Morgan, Caterham, a GT
// beside); 5 cm left 17-33% of a box's pixels road, 8 cm none, with every car pixel kept (the floor then 2.0 to 4.6 cm
// over the road: below it only tyre contact and a few pixels of an F1's floor). Seen from behind and beside, not from
// the front (splitters, front wings unmeasured). (recon: ace/object-motion)
inline constexpr float kObjFloorCut = 0.08f;  // metres
// The volume's box with its floor cut: the local axis most along the world's up (y) found from `world`, its lower end
// raised by kObjFloorCut (and by the margin obj_volume_shape adds back). Returns the axis (-1: none cut).
inline int obj_floor_cut(const ObjMatrix& world, float (&lo)[3], float (&hi)[3], float cut = kObjFloorCut) {
    int k = -1;
    float best = 0;
    for (int a = 0; a < 3; ++a) {
        const float n =
            std::sqrt(world.m[a][0] * world.m[a][0] + world.m[a][1] * world.m[a][1] + world.m[a][2] * world.m[a][2]);
        const float up = n > 1e-6f ? world.m[a][1] / n : 0;
        if (std::fabs(up) > std::fabs(best)) best = up, k = a;
    }
    if (k < 0 || std::fabs(best) < 0.7f) return -1;  // (no axis near the up: lying on its side, left as it is)
    const float raise = cut + kObjVolumeMargin;
    if (best > 0)
        lo[k] = std::min(lo[k] + raise, hi[k]);
    else
        hi[k] = std::max(hi[k] - raise, lo[k]);
    return k;
}
struct ObjVolumeShape {
    int shape = 0;
    float centre[3] = {}, extents[3] = {}, axis[3] = {};
};
inline ObjVolumeShape obj_volume_shape(const float (&lo)[3], const float (&hi)[3], bool spins = false) {
    ObjVolumeShape v;
    float e[3];
    for (int k = 0; k < 3; ++k) v.centre[k] = 0.5f * (lo[k] + hi[k]), e[k] = 0.5f * (hi[k] - lo[k]);
    if (spins) {
        int a = 0;  // (the axis: the smallest extent)
        for (int k = 1; k < 3; ++k)
            if (e[k] < e[a]) a = k;
        v.shape = 3;
        v.axis[a] = 1;
        v.extents[0] = std::max(e[(a + 1) % 3], e[(a + 2) % 3]) * 1.02f + kObjVolumeMargin;  // radius (round)
        v.extents[1] = std::max(e[a], 0.01f) + kObjVolumeMargin;  // half its width along the axis
        return v;
    }
    for (int k = 0; k < 3; ++k) v.extents[k] = std::max(e[k], 0.01f) + kObjVolumeMargin;
    return v;
}
// The draws of this frame that become volumes, one per draw: by size on screen over distance, at most `most` (the
// per-draw level of obj_plan; kept for the tests' order checks).
inline std::vector<uint32_t> obj_pick(const std::vector<uint64_t>& slots,
                                      const std::unordered_map<uint64_t, ObjMesh>& meshes, uint32_t now,
                                      uint32_t recent, const float (&camera)[3], uint32_t most) {
    struct Score {
        float score;
        uint32_t slot;
    };
    std::vector<Score> s;
    for (uint32_t i = 0; i < slots.size(); ++i) {
        const auto it = meshes.find(slots[i]);
        if (it == meshes.end() || !it->second.bounds || !it->second.lastMoved || now - it->second.lastMoved > recent)
            continue;
        const ObjMesh& m = it->second;
        float size = 0, d2 = 0;
        for (int k = 0; k < 3; ++k) {
            size = std::max(size, m.hi[k] - m.lo[k]);
            d2 += (m.place[k] - camera[k]) * (m.place[k] - camera[k]);
        }
        s.push_back({size / std::max(std::sqrt(d2), 0.5f), i});
    }
    std::sort(s.begin(), s.end(), [](const Score& a, const Score& b) { return a.score > b.score; });
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size() && out.size() < most; ++i) out.push_back(s[i].slot);
    return out;
}
// A box's corners through `m` (row vectors) into `into`'s space: the box in `into`'s space that holds them.
inline void obj_box_into(const ObjMatrix& m, const float (&lo)[3], const float (&hi)[3], const ObjMatrix& into,
                         float (&outLo)[3], float (&outHi)[3]) {
    for (int c = 0; c < 8; ++c) {
        const float p[3] = {(c & 1) ? hi[0] : lo[0], (c & 2) ? hi[1] : lo[1], (c & 4) ? hi[2] : lo[2]};
        float w[3], q[3];
        for (int j = 0; j < 3; ++j) w[j] = p[0] * m.m[0][j] + p[1] * m.m[1][j] + p[2] * m.m[2][j] + m.m[3][j];
        if (!obj_to_local(into, w, q)) continue;
        for (int j = 0; j < 3; ++j) outLo[j] = std::min(outLo[j], q[j]), outHi[j] = std::max(outHi[j], q[j]);
    }
}

// The draws of this frame that become volumes, by budget. Candidates: draws whose mesh moved within `recent` frames
// and has bounds. Objects (their meshes' last object) ordered by their size on screen (largest extent over distance;
// behind the camera, along `forward`, last). Object by object, while the parts' share `perPart` lasts: a volume per
// draw; then a volume per matrix group (its meshes' boxes joined in that matrix's space); then one per object (every
// part's box joined into its first box's space, on its first box's matrix, which must be drawn this frame); past
// `most`, left out. No size, class or name decides.
struct ObjPlanVolume {
    uint32_t slot = 0;  // the draw whose matrix it takes
    float lo[3] = {}, hi[3] = {};
    bool spins = false;
    uint32_t object = 0;  // (its object in the plan: the floor cut is decided against that object's lowest floor)
};
// A box's lowest point along the world's up (y) through its world (row vectors).
inline float obj_world_floor(const ObjMatrix& world, const float (&lo)[3], const float (&hi)[3]) {
    float y = world.m[3][1];
    for (int k = 0; k < 3; ++k) y += std::min(lo[k] * world.m[k][1], hi[k] * world.m[k][1]);
    return y;
}
// A volume's floor raised to one height per object: `target` (the object's lowest floor + kObjFloorCut, the world's y)
// along its local axis most along up (the same choice as obj_floor_cut), so its world floor becomes max(its own,
// target); `extra` the margin added back later (as obj_floor_cut's). Returns -1 no axis near up (left as it is), 0
// above the height (untouched), 1 raised, 2 wholly below the height (to be dropped: a slab there reaches the road).
inline int obj_floor_raise(const ObjMatrix& world, float (&lo)[3], float (&hi)[3], float target, float extra = 0) {
    int k = -1;
    float best = 0;
    for (int a = 0; a < 3; ++a) {
        const float n =
            std::sqrt(world.m[a][0] * world.m[a][0] + world.m[a][1] * world.m[a][1] + world.m[a][2] * world.m[a][2]);
        const float up = n > 1e-6f ? world.m[a][1] / n : 0;
        if (std::fabs(up) > std::fabs(best)) best = up, k = a;
    }
    if (k < 0 || std::fabs(best) < 0.7f) return -1;
    const float floor = obj_world_floor(world, lo, hi);
    if (!(floor < target)) return 0;
    float top = world.m[3][1];  // (its highest point along up)
    for (int a = 0; a < 3; ++a) top += std::max(lo[a] * world.m[a][1], hi[a] * world.m[a][1]);
    if (!(top > target)) return 2;
    const float local = (target - floor) / std::fabs(world.m[k][1]) + kObjVolumeMargin + extra;
    if (world.m[k][1] > 0)
        lo[k] = std::min(lo[k] + local, hi[k]);
    else
        hi[k] = std::max(hi[k] - local, lo[k]);
    return 1;
}
struct ObjPlan {
    std::vector<ObjPlanVolume> v;
    uint32_t objects = 0, inView = 0, perPart = 0, perPartDraws = 0, perGroup = 0, groups = 0, perObject = 0;
    uint32_t leftOut = 0, leftOutDraws = 0;
    uint32_t repeats = 0, inCockpit = 0, levelChanges = 0;  // (other passes' repeats, nearer than the cockpit)
    uint32_t sameBox = 0, floorCut = 0;  // (draws of one matrix and one box after the first; volumes with a floor cut)
    uint32_t raisedKept = 0;             // (volumes above their object's road height: kept whole)
    uint32_t belowDropped = 0;           // (volumes wholly below it: dropped, the road's motion there)
};
// What a plan keeps of an object for the next frames (its level held a while: no flipping between levels).
struct ObjLevelMemo {
    int level = 0;  // 1 per part, 2 per group, 3 one box
    uint32_t since = 0;
};
inline ObjPlan obj_plan(const std::vector<uint64_t>& slots, const std::unordered_map<uint64_t, ObjMesh>& meshes,
                        uint32_t now, uint32_t recent, const float (&camera)[3], const float (&forward)[3],
                        uint32_t most, uint32_t perPart, float cockpit = 0,
                        std::unordered_map<uint64_t, ObjLevelMemo>* memo = nullptr, uint32_t hold = 15,
                        float floorExtra = 0) {
    struct Obj {
        uint64_t id = 0;
        float score = 0;
        bool inView = false;
        std::vector<uint32_t> slots;
    };
    std::unordered_map<uint64_t, size_t> at;
    std::unordered_map<uint64_t, uint32_t> taken;  // (a mesh's slots taken: no more than its distinct worlds)
    std::vector<Obj> objs;
    uint32_t repeats = 0, inCockpit = 0;
    for (uint32_t i = 0; i < slots.size(); ++i) {
        const auto it = meshes.find(slots[i]);
        if (it == meshes.end() || !it->second.bounds || !it->second.lastMoved || now - it->second.lastMoved > recent)
            continue;
        const ObjMesh& m = it->second;
        if (m.worlds && taken[slots[i]]++ >= m.worlds) {  // (another pass drawing the same part again)
            ++repeats;
            continue;
        }
        if (cockpit > 0) {  // (the route's cockpit: nearer than it, the head's vectors)
            float d2 = 0;
            for (int k = 0; k < 3; ++k) d2 += (m.place[k] - camera[k]) * (m.place[k] - camera[k]);
            if (d2 < cockpit * cockpit) {
                ++inCockpit;
                continue;
            }
        }
        const uint64_t id = m.shared ? (0x8000000000000000ull | i) : m.object ? m.object : slots[i];
        auto o = at.find(id);
        if (o == at.end()) o = at.emplace(id, objs.size()).first, objs.push_back({}), objs.back().id = id;
        Obj& x = objs[o->second];
        x.slots.push_back(i);
        float size = 0, d2 = 0, ahead = 0;
        for (int k = 0; k < 3; ++k) {
            size = std::max(size, m.hi[k] - m.lo[k]);
            d2 += (m.place[k] - camera[k]) * (m.place[k] - camera[k]);
            ahead += (m.place[k] - camera[k]) * forward[k];
        }
        const float dist = std::max(std::sqrt(d2), 0.5f);
        const bool view = ahead > -size;  // (in front, or near enough to reach into the view)
        const float score = (view ? 1.0f : 0.01f) * size / dist;
        x.score = std::max(x.score, score), x.inView = x.inView || view;
    }
    std::sort(objs.begin(), objs.end(), [](const Obj& a, const Obj& b) { return a.score > b.score; });
    ObjPlan p;
    p.objects = static_cast<uint32_t>(objs.size());
    p.repeats = repeats, p.inCockpit = inCockpit;
    const auto meshOf = [&](uint32_t s) -> const ObjMesh& { return meshes.at(slots[s]); };
    for (size_t oi = 0; oi < objs.size(); ++oi) {
        const Obj& o = objs[oi];
        const size_t first = p.v.size();
        p.inView += o.inView ? 1 : 0;
        const uint32_t left = most - static_cast<uint32_t>(std::min<size_t>(p.v.size(), most));
        // (its matrix groups: one volume each, the meshes' boxes joined; the group's first draw gives the matrix)
        std::vector<std::pair<uint64_t, ObjPlanVolume>> groups;
        for (uint32_t s : o.slots) {
            const ObjMesh& m = meshOf(s);
            auto g = std::find_if(groups.begin(), groups.end(), [&](const auto& x) { return x.first == m.group; });
            if (g == groups.end()) {
                ObjPlanVolume v;
                v.slot = s;
                for (int k = 0; k < 3; ++k) v.lo[k] = 1e30f, v.hi[k] = -1e30f;
                groups.push_back({m.group, v});
                g = groups.end() - 1;
            }
            for (int k = 0; k < 3; ++k)
                g->second.lo[k] = std::min(g->second.lo[k], m.lo[k]),
                g->second.hi[k] = std::max(g->second.hi[k], m.hi[k]);
        }
        // (its level: the order's; a level held fewer than `hold` frames kept while it still fits)
        int want = o.slots.size() <= left && p.v.size() + o.slots.size() <= perPart ? 1
                   : groups.size() <= left && groups.size() > 1                     ? 2
                   : left >= 1                                                      ? 3
                                                                                    : 0;
        if (memo) {
            const auto m = memo->find(o.id);
            if (m != memo->end() && now - m->second.since < hold && want && m->second.level != want) {
                const int was = m->second.level;
                const bool fits = was == 1   ? o.slots.size() <= left && p.v.size() + o.slots.size() <= perPart + 32
                                  : was == 2 ? groups.size() <= left && groups.size() > 1
                                             : left >= 1;
                if (fits) want = was;
            }
            ObjLevelMemo& slot = (*memo)[o.id];
            if (slot.level != want) p.levelChanges += slot.level ? 1 : 0, slot.level = want, slot.since = now;
        }
        if (want == 1) {
            std::vector<std::pair<uint64_t, uint64_t>> same;  // (one matrix and one box: one volume, ACE's whole car)
            for (uint32_t s : o.slots) {
                const ObjMesh& m = meshOf(s);
                uint64_t bk = m.group;
                for (int k = 0; k < 3; ++k) {
                    uint32_t u, w;
                    std::memcpy(&u, &m.lo[k], 4), std::memcpy(&w, &m.hi[k], 4);
                    bk = (bk ^ u) * 1099511628211ull, bk = (bk ^ w) * 1099511628211ull;
                }
                if (!m.shared && std::find(same.begin(), same.end(), std::make_pair(m.group, bk)) != same.end()) {
                    ++p.sameBox;
                    continue;
                }
                same.push_back({m.group, bk});
                ObjPlanVolume v;
                v.slot = s, v.spins = m.spinSeen && now - m.spinSeen <= recent;
                std::memcpy(v.lo, m.lo, sizeof(v.lo)), std::memcpy(v.hi, m.hi, sizeof(v.hi));
                p.v.push_back(v);
            }
            ++p.perPart, p.perPartDraws += static_cast<uint32_t>(o.slots.size());
        } else if (want == 2) {
            for (auto& g : groups) p.v.push_back(g.second);
            ++p.perGroup, p.groups += static_cast<uint32_t>(groups.size());
        } else if (want == 3) {
            // (one box: every part's box into its largest group's space; that group's first draw this frame)
            size_t big = 0;
            float bigVol = -1;
            for (size_t i = 0; i < groups.size(); ++i) {
                float vv = 1;
                for (int k = 0; k < 3; ++k) vv *= std::max(groups[i].second.hi[k] - groups[i].second.lo[k], 0.0f);
                if (vv > bigVol) bigVol = vv, big = i;
            }
            ObjPlanVolume v = groups[big].second;
            const ObjMatrix& into = meshOf(v.slot).world;
            const uint32_t seen = meshOf(v.slot).lastSeen;
            for (size_t i = 0; i < groups.size(); ++i)
                if (i != big && meshOf(groups[i].second.slot).lastSeen == seen)  // (one read-back's poses only)
                    obj_box_into(meshOf(groups[i].second.slot).world, groups[i].second.lo, groups[i].second.hi, into,
                                 v.lo, v.hi);
            p.v.push_back(v);
            ++p.perObject;
        } else {
            ++p.leftOut, p.leftOutDraws += static_cast<uint32_t>(o.slots.size());
        }
        for (size_t i = first; i < p.v.size(); ++i) p.v[i].object = static_cast<uint32_t>(oi);
    }
    // (the floor raised above the road only for volumes at their object's lowest floor: a general rule, nothing per
    // model; a part above keeps its whole box)
    std::vector<float> lowest(objs.size(), 1e30f), floorOf(p.v.size());
    for (size_t i = 0; i < p.v.size(); ++i) {
        const ObjPlanVolume& v = p.v[i];
        floorOf[i] = obj_world_floor(meshOf(v.slot).world, v.lo, v.hi);
        lowest[v.object] = std::min(lowest[v.object], floorOf[i]);
    }
    // (one height per object: every non-spinning volume's floor raised to its object's lowest + kObjFloorCut)
    std::vector<ObjPlanVolume> kept;
    kept.reserve(p.v.size());
    for (size_t i = 0; i < p.v.size(); ++i) {
        ObjPlanVolume& v = p.v[i];
        const int r =
            v.spins ? 0
                    : obj_floor_raise(meshOf(v.slot).world, v.lo, v.hi, lowest[v.object] + kObjFloorCut, floorExtra);
        if (r == 2) {
            ++p.belowDropped;
            continue;
        }
        p.floorCut += r == 1 ? 1 : 0, p.raisedKept += r == 0 && !v.spins ? 1 : 0;
        kept.push_back(v);
    }
    p.v.swap(kept);
    return p;
}

}  // namespace simqvfr::mv12
