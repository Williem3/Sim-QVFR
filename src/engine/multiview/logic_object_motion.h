// [experiment] ace_object_motion_log: the rules of the object motion recorder that need no device (tests/
// object_motion_test.cpp). A direct draw's per-object block as ACE's November census found it (recon:
// ace/32-api-level-qvfr-for-ace-scoping--35: root 2, 192 B): world at 0, prevWorld at 64, objectFlagsAndId at 128,
// lodId, batchId, numBones after it, localBoundsMin at 160, localBoundsMax at 176. Every offset is a claim the
// recorder checks on the blocks it reads, never assumed.
#pragma once

#include <algorithm>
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

// Two consecutive frames: does prevWorld hold the frame before's world?
struct ObjPrevVerdict {
    uint32_t matched = 0, ambiguous = 0;       // draws found once in both frames (by key), keys seen more than once
    uint32_t prevIsBefore = 0, prevIsOwn = 0;  // N+1's prevWorld == N's world; == its own world while it moved
    uint32_t movingMatched = 0, movingPrevIsBefore = 0, neither = 0, zero = 0;
};
inline ObjPrevVerdict obj_prev_verdict(const std::vector<ObjDraw>& a, const std::vector<ObjDraw>& b) {
    ObjPrevVerdict v;
    std::unordered_map<uint64_t, int> inA, countA, countB;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].landed) {
            const uint64_t k = obj_key(a[i], obj_block(a[i].f));
            inA[k] = static_cast<int>(i), ++countA[k];
        }
    for (const ObjDraw& d : b)
        if (d.landed) ++countB[obj_key(d, obj_block(d.f))];
    for (const ObjDraw& d : b) {
        if (!d.landed) continue;
        const ObjBlock nb = obj_block(d.f);
        const uint64_t k = obj_key(d, nb);
        const auto it = inA.find(k);
        if (it == inA.end()) continue;
        if (countA[k] != 1 || countB[k] != 1) {
            ++v.ambiguous;
            continue;
        }
        ++v.matched;
        const ObjBlock ab = obj_block(a[it->second].f);
        bool allZero = true;
        for (int i = 16; i < 32; ++i) allZero = allZero && d.f[i] == 0;
        const bool before = obj_matrix_diff(nb.prev, ab.world) < 1e-4f;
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
    std::unordered_map<uint64_t, int> inA, countA;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].landed) {
            const uint64_t k = obj_key(a[i], obj_block(a[i].f));
            inA[k] = static_cast<int>(i), ++countA[k];
        }
    std::vector<float> lengths, dx, dy, dz;
    for (const ObjDraw& d : b) {
        if (!d.landed) continue;
        const ObjBlock nb = obj_block(d.f);
        const auto it = inA.find(obj_key(d, nb));
        if (it == inA.end() || countA[it->first] != 1 || obj_moving(nb)) continue;
        const ObjBlock ab = obj_block(a[it->second].f);
        if (obj_moving(ab)) continue;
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
        for (ObjGroup& x : g)
            if (obj_matrix_diff(x.world, b.world) < 1e-6f) at = &x;
        if (!at) {
            g.push_back({});
            at = &g.back();
            at->world = b.world, at->prev = b.prev;
            at->moved = obj_moved(b.world, b.prev), at->turned = obj_turned_deg(b.world, b.prev);
        }
        ++at->draws;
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
    const float(&r)[4][4] = m.m;
    const float det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) -
                      r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
                      r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
    if (!std::isfinite(det) || std::fabs(det) < 1e-12f) return false;
    float inv[3][3];
    inv[0][0] = (r[1][1] * r[2][2] - r[1][2] * r[2][1]) / det, inv[0][1] = (r[0][2] * r[2][1] - r[0][1] * r[2][2]) / det;
    inv[0][2] = (r[0][1] * r[1][2] - r[0][2] * r[1][1]) / det, inv[1][0] = (r[1][2] * r[2][0] - r[1][0] * r[2][2]) / det;
    inv[1][1] = (r[0][0] * r[2][2] - r[0][2] * r[2][0]) / det, inv[1][2] = (r[0][2] * r[1][0] - r[0][0] * r[1][2]) / det;
    inv[2][0] = (r[1][0] * r[2][1] - r[1][1] * r[2][0]) / det, inv[2][1] = (r[0][1] * r[2][0] - r[0][0] * r[2][1]) / det;
    inv[2][2] = (r[0][0] * r[1][1] - r[0][1] * r[1][0]) / det;
    const float d[3] = {p[0] - r[3][0], p[1] - r[3][1], p[2] - r[3][2]};
    for (int j = 0; j < 3; ++j) q[j] = d[0] * inv[0][j] + d[1] * inv[1][j] + d[2] * inv[2][j];
    return true;
}
// The moving matrix groups joined into objects (cars), by geometry alone (no size, class or name decides): groups
// taken largest first; one whose place lies inside an object's first box (in that box's own space, grown by `grow`;
// inside several: the one it sits deepest in) joins that object, else starts one. For the log: what each object has and lacks.
struct ObjCar {
    size_t body = 0;  // its first (largest) group: an index into the groups
    uint32_t parts = 0, draws = 0, bones = 0, oneInstance = 0, noShape = 0;
    float extent[3] = {};  // its first group's box, sorted smallest first (0: no bounds)
    float place[3] = {};   // its first group's world place
};
inline std::vector<ObjCar> obj_cars(const std::vector<ObjGroup>& g, float grow = 0.3f) {
    std::vector<ObjCar> cars;
    for (size_t i = 0; i < g.size(); ++i) {
        const ObjGroup& x = g[i];
        const float p[3] = {x.world.m[3][0], x.world.m[3][1], x.world.m[3][2]};
        ObjCar* in = nullptr;
        float best = 1e30f;  // (inside several boxes: the one it sits deepest in, by its box's half sizes)
        for (ObjCar& c : cars) {
            const ObjGroup& body = g[c.body];
            float q[3];
            if (body.hi[0] < body.lo[0] || !obj_to_local(body.world, p, q)) continue;
            bool inside = true;
            float depth = 0;
            for (int k = 0; k < 3; ++k) {
                inside = inside && q[k] >= body.lo[k] - grow && q[k] <= body.hi[k] + grow;
                const float half = std::max(0.5f * (body.hi[k] - body.lo[k]), 1e-3f);
                depth = std::max(depth, std::fabs(q[k] - 0.5f * (body.lo[k] + body.hi[k])) / half);
            }
            if (inside && depth < best) best = depth, in = &c;
        }
        if (!in) {
            cars.push_back({});
            in = &cars.back();
            in->body = i;
            for (int k = 0; k < 3; ++k) in->extent[k] = x.hi[k] >= x.lo[k] ? x.hi[k] - x.lo[k] : 0, in->place[k] = p[k];
            std::sort(in->extent, in->extent + 3);
        }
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
    uint32_t lastSeen = 0;   // the frame stamp of that read-back
    uint32_t lastMoved = 0;  // ... of the last one where world != prevWorld
    uint32_t ownSeen = 0;    // ... of the last one where it moved with the camera, near it (our own car's)
    bool bounds = false;
};
// A mesh's volume in its own space: a cylinder for a wheel (two extents a diameter alike, the axis along the third),
// else the box of its bounds. Shape as SQVFR_VOLUME_* (0 box, 3 cylinder).
struct ObjVolumeShape {
    int shape = 0;
    float centre[3] = {}, extents[3] = {}, axis[3] = {};
};
inline ObjVolumeShape obj_volume_shape(const float (&lo)[3], const float (&hi)[3]) {
    ObjVolumeShape v;
    float e[3];
    for (int k = 0; k < 3; ++k) v.centre[k] = 0.5f * (lo[k] + hi[k]), e[k] = 0.5f * (hi[k] - lo[k]);
    const float full[3] = {2 * e[0], 2 * e[1], 2 * e[2]};
    if (std::strcmp(obj_kind(full), "a wheel") == 0) {
        int a = 0;  // (the axis: the smallest extent)
        for (int k = 1; k < 3; ++k)
            if (e[k] < e[a]) a = k;
        v.shape = 3;
        v.axis[a] = 1;
        v.extents[0] = std::max(e[(a + 1) % 3], e[(a + 2) % 3]);  // radius
        v.extents[1] = e[a];                                      // half its width along the axis
        return v;
    }
    for (int k = 0; k < 3; ++k) v.extents[k] = std::max(e[k], 0.01f);
    return v;
}
// The draws of this frame that become volumes: those whose mesh moved within `recent` frames and has bounds, nearest
// to the camera and largest first (size over distance), at most `most`. `slots` this frame's draws' meshes by slot;
// the result their slot numbers in that order.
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

}  // namespace simqvfr::mv12
