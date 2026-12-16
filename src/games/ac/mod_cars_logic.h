// Assetto Corsa's mod, 0.9.11: the cars census, the pure parts (tests/ac_cars_test.cpp runs them alone). Log only,
// with the frame generation probe ([mod_ac] ac_fg_probe=1): nothing drawn, nothing of the game's changed.
//
// What it answers, for the per-object motion the core's vector helper is to get (object slots): how eye 0's scene draws
// divide by what identifies an object, whether an object can be followed from one frame to the next without reading the
// game's memory, what keeping each car draw's per-object constant buffer on the GPU would cost, and which buffers hold
// more than one matrix (wheels, drivers, flex: what one rigid matrix per object would miss).
//
// The facts it works from (the 0.9.4 probe's census): cbPerObject is an 80-byte vertex constant buffer (ksWorld at 0,
// stored like cbCamera: floats 4j..4j+3 the coefficients of output j, so the translation is floats 3, 7, 11), written by
// Map(WRITE_DISCARD) before each object's draws; cbCamera is 320 bytes (the camera's position at +192). The mod sees no
// shader reflection (no buffer names): buffers are told apart by their stage, slot and size.
//
// Census frames: kCarsAt (scene frames of the session) and each one's next frame (the pair a follow and a speed need).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

inline constexpr uint64_t kCarsAt[4] = {900, 1800, 2700, 3600};
inline constexpr uint64_t kCarsEvery = 600;        // the summary line, scene frames
inline constexpr uint32_t kCarsObjectBytes = 80;   // cbPerObject
inline constexpr uint32_t kCarsCameraBytes = 320;  // cbCamera
inline constexpr uint32_t kCarsCopiesMax = 16;     // per-object buffers copied on a census frame
inline constexpr uint32_t kCarsGroupsShown = 12;
inline constexpr uint32_t kCarsBigIndices = 1500;  // a group drawn with this many indices or more: a copy candidate

// A census frame (0-3) and whether it is the pair's second, for a session's scene frame (1-based); -1 none.
inline int cars_census_frame(uint64_t sceneFrame, bool& second) {
    second = false;
    for (int i = 0; i < 4; ++i) {
        if (sceneFrame == kCarsAt[i]) return i;
        if (sceneFrame == kCarsAt[i] + 1) {
            second = true;
            return i;
        }
    }
    return -1;
}

// One constant buffer bound to a draw: its stage (0 vertex, 1 pixel), slot, size and address (compared only).
struct CarsCb {
    int stage = 0;
    uint32_t slot = 0, bytes = 0;
    uintptr_t ptr = 0;
    uint32_t maps = 0;  // its Map count in this frame when the draw was made
};

// One scene draw of a census frame (in its eye pass's order).
struct CarsDraw {
    uintptr_t vb = 0, ib = 0;
    uint32_t count = 0, start = 0, instances = 1;
    int32_t baseVertex = 0;
    uint64_t vs = 0, ps = 0;  // the shaders' fingerprints (the service's hashes; else their addresses)
    std::vector<CarsCb> cbs;
    bool doubled = false;  // drawn into the focus view too by the same call (W1's doubling)
    // The draw's per-object buffer (an 80-byte VS one): its address and Map count at the draw; 0 none.
    uintptr_t object = 0;
    uint32_t objectMaps = 0;
};

// Identities an object could be followed by.
enum class CarsId { Mesh = 0, MeshShader = 1, Order = 2, Object = 3, Count = 4 };
inline const char* cars_id_name(CarsId k) {
    switch (k) {
        case CarsId::Mesh:
            return "mesh (vertex buffer, index buffer, index count, first index, base vertex)";
        case CarsId::MeshShader:
            return "mesh + pixel shader";
        case CarsId::Order:
            return "draw order + mesh";
        default:
            return "per-object buffer address + Map count";
    }
}
inline uint64_t cars_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}
inline uint64_t cars_key(const CarsDraw& d, CarsId k, size_t index) {
    uint64_t h = 1469598103934665603ull;
    h = cars_mix(h, d.vb);
    h = cars_mix(h, d.ib);
    h = cars_mix(h, d.count);
    h = cars_mix(h, d.start);
    h = cars_mix(h, static_cast<uint32_t>(d.baseVertex));
    if (k == CarsId::MeshShader) h = cars_mix(h, d.ps);
    if (k == CarsId::Order) h = cars_mix(h, index);
    if (k == CarsId::Object) h = cars_mix(cars_mix(1, d.object), d.objectMaps);
    return h;
}

// A draw that looks like a car's: it binds a constant buffer beyond cbCamera (320) and cbPerObject (80) that the frame's
// draws bind only for a minority of draws (a car's own buffer, such as the census's _cbCarFlex), by stage, slot and size.
struct CarsSignature {
    int stage = 0;
    uint32_t slot = 0, bytes = 0;
    uint64_t draws = 0;
    uint64_t multiMatrix = 0;  // bytes >= 128: more than one 64-byte matrix fits
};
inline std::vector<CarsSignature> cars_signatures(const std::vector<CarsDraw>& draws) {
    std::map<std::tuple<int, uint32_t, uint32_t>, CarsSignature> m;
    for (const CarsDraw& d : draws)
        for (const CarsCb& c : d.cbs) {
            CarsSignature& s = m[std::make_tuple(c.stage, c.slot, c.bytes)];
            s.stage = c.stage;
            s.slot = c.slot;
            s.bytes = c.bytes;
            ++s.draws;
        }
    std::vector<CarsSignature> out;
    for (auto& kv : m) {
        kv.second.multiMatrix = kv.second.bytes >= 128 ? 1 : 0;
        out.push_back(kv.second);
    }
    std::sort(out.begin(), out.end(), [](const CarsSignature& a, const CarsSignature& b) { return a.draws > b.draws; });
    return out;
}
// The signatures that mark a car draw: not cbCamera's or cbPerObject's size, bound by under half of the draws and by at
// least 2.
inline bool cars_marker(const CarsSignature& s, size_t drawCount) {
    return s.bytes != kCarsCameraBytes && s.bytes != kCarsObjectBytes && s.draws >= 2 && s.draws * 2 < drawCount;
}
inline bool cars_is_car(const CarsDraw& d, const std::vector<CarsSignature>& sig, size_t drawCount) {
    for (const CarsCb& c : d.cbs)
        for (const CarsSignature& s : sig)
            if (s.stage == c.stage && s.slot == c.slot && s.bytes == c.bytes && cars_marker(s, drawCount)) return true;
    return false;
}

// A group of draws with one identity (the mesh by default).
struct CarsGroup {
    uint64_t key = 0;
    uint64_t draws = 0, indices = 0;
    uint64_t vs = 0, ps = 0;
    uintptr_t vb = 0, ib = 0;
    bool car = false;
    uint64_t rewrites = 0;    // consecutive draws of the group between which its per-object buffer was Mapped again
    uint64_t firstIndex = 0;  // the first draw's place in the pass
};
inline std::vector<CarsGroup> cars_groups(const std::vector<CarsDraw>& draws, CarsId id) {
    const std::vector<CarsSignature> sig = cars_signatures(draws);
    std::unordered_map<uint64_t, size_t> at;
    std::unordered_map<uint64_t, uint32_t> lastMaps;
    std::vector<CarsGroup> out;
    for (size_t i = 0; i < draws.size(); ++i) {
        const CarsDraw& d = draws[i];
        const uint64_t k = cars_key(d, id, i);
        auto it = at.find(k);
        if (it == at.end()) {
            CarsGroup g;
            g.key = k;
            g.vs = d.vs;
            g.ps = d.ps;
            g.vb = d.vb;
            g.ib = d.ib;
            g.firstIndex = i;
            out.push_back(g);
            it = at.emplace(k, out.size() - 1).first;
        } else if (d.object && lastMaps.count(k) && lastMaps[k] != d.objectMaps) {
            ++out[it->second].rewrites;
        }
        lastMaps[k] = d.objectMaps;
        CarsGroup& g = out[it->second];
        ++g.draws;
        g.indices += static_cast<uint64_t>(d.count) * std::max<uint32_t>(1, d.instances);
        g.car = g.car || cars_is_car(d, sig, draws.size());
    }
    return out;
}

// Following frame N's groups into N + 1 by an identity: found (the key once in each frame), ambiguous (the key more than
// once in either), lost.
struct CarsFollow {
    uint64_t groups = 0, found = 0, ambiguous = 0, lost = 0;
};
inline CarsFollow cars_follow(const std::vector<CarsDraw>& a, const std::vector<CarsDraw>& b, CarsId id,
                              bool carsOnly) {
    const std::vector<CarsSignature> sa = cars_signatures(a), sb = cars_signatures(b);
    std::unordered_map<uint64_t, uint32_t> ca, cb;
    for (size_t i = 0; i < a.size(); ++i)
        if (!carsOnly || cars_is_car(a[i], sa, a.size())) ++ca[cars_key(a[i], id, i)];
    for (size_t i = 0; i < b.size(); ++i)
        if (!carsOnly || cars_is_car(b[i], sb, b.size())) ++cb[cars_key(b[i], id, i)];
    CarsFollow f;
    for (const auto& kv : ca) {
        ++f.groups;
        const auto it = cb.find(kv.first);
        if (it == cb.end())
            ++f.lost;
        else if (kv.second > 1 || it->second > 1)
            ++f.ambiguous;
        else
            ++f.found;
    }
    return f;
}

// The same groups in the same order in two passes (the eyes): the draws' mesh keys equal one for one.
inline uint64_t cars_same_order(const std::vector<CarsDraw>& a, const std::vector<CarsDraw>& b) {
    uint64_t same = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); ++i)
        same += cars_key(a[i], CarsId::Mesh, 0) == cars_key(b[i], CarsId::Mesh, 0) ? 1 : 0;
    return same;
}

// A per-object buffer's copy read back: ksWorld's translation (floats 3, 7, 11) against the camera's position.
struct CarsObject {
    uint64_t group = 0;
    float t[3] = {};
    float cam[3] = {};
    bool second = false;  // the pair's second frame
};
inline double cars_distance(const CarsObject& o) {
    return std::sqrt((o.t[0] - o.cam[0]) * (o.t[0] - o.cam[0]) + (o.t[1] - o.cam[1]) * (o.t[1] - o.cam[1]) +
                     (o.t[2] - o.cam[2]) * (o.t[2] - o.cam[2]));
}
// The player's own car: within 3 m of the camera, and moving with it (its distance to the camera changing under
// 0.05 m between the pair's frames while it moves).
inline constexpr double kCarsOwnM = 3.0, kCarsOwnSteadyM = 0.05;
struct CarsSpeed {
    uint64_t group = 0;
    double distance = 0, speed = 0, relSpeed = 0;  // m, m/s, m/s against the camera
    bool own = false;
};
inline std::vector<CarsSpeed> cars_speeds(const std::vector<CarsObject>& objs, double dt) {
    std::vector<CarsSpeed> out;
    for (const CarsObject& a : objs) {
        if (a.second) continue;
        for (const CarsObject& b : objs)
            if (b.second && b.group == a.group) {
                CarsSpeed s;
                s.group = a.group;
                s.distance = cars_distance(b);
                const double dx = b.t[0] - a.t[0], dy = b.t[1] - a.t[1], dz = b.t[2] - a.t[2];
                const double cx = b.cam[0] - a.cam[0], cy = b.cam[1] - a.cam[1], cz = b.cam[2] - a.cam[2];
                s.speed = dt > 0 ? std::sqrt(dx * dx + dy * dy + dz * dz) / dt : 0;
                s.relSpeed =
                    dt > 0 ? std::sqrt((dx - cx) * (dx - cx) + (dy - cy) * (dy - cy) + (dz - cz) * (dz - cz)) / dt : 0;
                s.own = s.distance <= kCarsOwnM && std::fabs(cars_distance(b) - cars_distance(a)) <= kCarsOwnSteadyM;
                out.push_back(s);
                break;
            }
    }
    return out;
}

// The session's tally (the summary line).
struct CarsCensus {
    uint32_t frames = 0;  // census frames taken
    uint64_t lastDraws = 0, lastCars = 0, lastGroups = 0;
    double cpuMs = 0;  // the census's own CPU time on its frames
    uint64_t cpuFrames = 0;
    uint64_t otherFrameWork = 0;  // census work seen outside its frames (must stay 0)
};

}  // namespace acmod
