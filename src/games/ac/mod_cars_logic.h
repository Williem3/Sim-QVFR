// Assetto Corsa's mod, 0.9.11: the cars census, the pure parts (tests/ac_dlss_test.cpp runs them alone). Log only,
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
#include <cstring>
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
    // 0.9.12: what a draw-time rule could look at, and where its per-object buffer's copy sits in the frame's copy.
    uint32_t stride = 0;  // vertex buffer 0's stride (the input layout's own description isn't readable)
    uint32_t om = 0;      // 1 blend on (target 0), 2 depth test on, 4 depth written, 8 alpha-to-coverage (0.9.15)
    uint32_t sampleMask = 0xffffffffu;  // 0.9.15: the output merger's sample mask
    int32_t world = -1;   // the copy's index (cbPerObject at kCarsWorldBase + kCarsObjectBytes x index), -1 none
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

// ---- 0.9.12: the census's second version: which draws move, measured ----
//
// On each census pair every eye 0 scene draw's per-object buffer is copied on the GPU (cbPerObject whole, 80 bytes, into
// one staging buffer of the mod's a frame, cbCamera at its start) and read back without waiting. Each draw of the
// pair's second frame is followed to the first (the mesh alone where it is unique in both frames, else the k-th draw of
// its mesh where both frames draw it as often, else mesh + draw order: the first census's identity, which follows a
// repeated mesh shifted by one draw to its neighbour) and classed by its world matrix in both frames:
//  - static: the same matrix (translation within kCarsStillM, rotation within kCarsStillRot);
//  - the player's own car: moved, within kCarsOwnReachM of the camera and staying put against it (kCarsOwnSteadyM);
//  - another moving object: moved, and moved against the camera;
//  - unknown: not followed, or a copy missing (the cap, a buffer that isn't 80 bytes).
inline constexpr uint32_t kCarsWorldMax = 4096;               // copies a census frame (eye 0's scene draws)
inline constexpr uint32_t kCarsWorldBase = kCarsCameraBytes;  // cbCamera's copy at 0, the draws' after it
inline constexpr uint32_t kCarsPairsMax = 6;                  // census pairs a session (4 fixed, extras)
inline constexpr uint32_t kCarsExtraCars = 3;                 // an extra pair once this many other cars are near
inline constexpr double kCarsStillM = 1e-3, kCarsStillRot = 1e-4;
inline constexpr double kCarsOwnReachM = 4.0;  // the player's own car's parts from the head (the car's length)
inline constexpr double kCarsPartM = 3.0;      // parts of one car: within this of another part of it ...
inline constexpr double kCarsPartMps = 3.0;    // ... and moving within this of its velocity
inline constexpr double kCarsNearM = 30.0;     // near and far cars (their level of detail)
inline constexpr double kCarsPartDeg = 1.0;    // a part whose rotation differs from its car body's by more
inline constexpr double kCarsRulePct = 95.0;   // a draw-time rule covers this share of the other cars' draws

enum class CarsClass : int { Static = 0, Own = 1, Other = 2, Unknown = 3, Count = 4 };
inline const char* cars_class_name(CarsClass c) {
    switch (c) {
        case CarsClass::Static:
            return "static";
        case CarsClass::Own:
            return "own";
        case CarsClass::Other:
            return "other";
        default:
            return "unknown";
    }
}

// One draw's per-object buffer as read back (ksWorld: floats 4j..4j+3 output j's coefficients, translation 3, 7, 11).
struct CarsWorld {
    bool ok = false;
    float m[16] = {};
};
inline void cars_translation(const CarsWorld& w, double (&t)[3]) {
    t[0] = w.m[3];
    t[1] = w.m[7];
    t[2] = w.m[11];
}
// Its rotation with each input axis's scale taken out (columns normalised): R[j * 3 + k].
inline void cars_rotation(const CarsWorld& w, double (&r)[9]) {
    for (int k = 0; k < 3; ++k) {
        const double n = std::sqrt(w.m[k] * w.m[k] + w.m[4 + k] * w.m[4 + k] + w.m[8 + k] * w.m[8 + k]);
        for (int j = 0; j < 3; ++j) r[j * 3 + k] = n > 0 ? w.m[4 * j + k] / n : 0;
    }
}
// The angle (radians) of the rotation taking a to b.
inline double cars_angle(const double (&a)[9], const double (&b)[9]) {
    double tr = 0;
    for (int i = 0; i < 9; ++i) tr += a[i] * b[i];
    return std::acos(std::clamp((tr - 1) / 2, -1.0, 1.0));
}
// a^T b (a's frame to b's).
inline void cars_relative(const double (&a)[9], const double (&b)[9], double (&out)[9]) {
    for (int j = 0; j < 3; ++j)
        for (int k = 0; k < 3; ++k) {
            double s = 0;
            for (int i = 0; i < 3; ++i) s += a[i * 3 + j] * b[i * 3 + k];
            out[j * 3 + k] = s;
        }
}
inline bool cars_same_world(const CarsWorld& a, const CarsWorld& b) {
    for (int i = 0; i < 12; ++i) {
        const double tol = (i % 4 == 3) ? kCarsStillM : kCarsStillRot;
        if (std::fabs(static_cast<double>(a.m[i]) - b.m[i]) > tol) return false;
    }
    return true;
}

// How a draw of the second frame was followed to the first.
enum class CarsBy : int { Order = 0, Mesh = 1, MeshNth = 2, None = 3, Count = 4 };

// The census of one pair: frame a (the first), frame b (the second, the one classed), eye 1's draws of frame b.
struct CarsPairIn {
    std::vector<CarsDraw> a, b, eye1;
    std::vector<CarsWorld> wa, wb;  // by CarsDraw::world
    float camA[3] = {}, camB[3] = {};
    bool camOk = false;
    float camUpB[3] = {};  // 0.9.15: frame b's camera up in the world (cbCamera's view row 1), when camUpOk
    bool camUpOk = false;
    double dt = 0;        // seconds between the two frames
    bool capHit = false;  // a frame had more scene draws with a per-object buffer than kCarsWorldMax
};

struct CarsMoved {  // a draw of frame b that moved (own or other)
    size_t b = 0;   // its index in frame b
    CarsClass cls = CarsClass::Unknown;
    double t[3] = {}, v[3] = {};  // translation in frame b, velocity (m/s)
    double dist = 0;              // from the camera in frame b
    double rotA[9] = {}, rotB[9] = {};
};

// A draw-time feature of a draw: kind and value.
enum class CarsKind : int { Vs = 0, Ps = 1, Cb = 2, CbSet = 3, Stride = 4, Om = 5, Count = 6 };
inline const char* cars_kind_name(CarsKind k) {
    switch (k) {
        case CarsKind::Vs:
            return "vertex shader";
        case CarsKind::Ps:
            return "pixel shader";
        case CarsKind::Cb:
            return "a bound buffer (stage, slot, size)";
        case CarsKind::CbSet:
            return "the bound buffers' set";
        case CarsKind::Stride:
            return "vertex stride";
        default:
            return "blend/depth state";
    }
}
inline uint64_t cars_cb_value(const CarsCb& c) {
    return (static_cast<uint64_t>(c.stage) << 48) | (static_cast<uint64_t>(c.slot) << 32) | c.bytes;
}
inline std::string cars_value_text(CarsKind k, uint64_t v) {
    switch (k) {
        case CarsKind::Cb:
            return printf_string("%s b%u %uB", (v >> 48) ? "ps" : "vs", static_cast<unsigned>((v >> 32) & 0xffff),
                                 static_cast<unsigned>(v & 0xffffffffu));
        case CarsKind::Stride:
            return printf_string("stride %u", static_cast<unsigned>(v));
        case CarsKind::Om:
            return printf_string("blend %d depth %d write %d", static_cast<int>(v & 1), static_cast<int>((v >> 1) & 1),
                                 static_cast<int>((v >> 2) & 1));
        default:
            return printf_string("%s %016llx",
                                 k == CarsKind::Vs   ? "vs"
                                 : k == CarsKind::Ps ? "ps"
                                                     : "set",
                                 static_cast<unsigned long long>(v));
    }
}
inline std::vector<uint64_t> cars_features(const CarsDraw& d, CarsKind k) {
    switch (k) {
        case CarsKind::Vs:
            return {d.vs};
        case CarsKind::Ps:
            return {d.ps};
        case CarsKind::Cb: {
            std::vector<uint64_t> out;
            for (const CarsCb& c : d.cbs) out.push_back(cars_cb_value(c));
            return out;
        }
        case CarsKind::CbSet: {
            uint64_t h = 1469598103934665603ull;
            for (const CarsCb& c : d.cbs) h = cars_mix(h, cars_cb_value(c));
            return {h};
        }
        case CarsKind::Stride:
            return {d.stride};
        default:
            return {d.om};
    }
}

struct CarsValue {
    CarsKind kind = CarsKind::Vs;
    uint64_t value = 0;
    uint64_t n[4] = {};  // draws by class having it
};
struct CarsRule {
    CarsKind kind = CarsKind::Vs;
    bool loose = false;          // values with static draws up to 5% of their other draws allowed
    uint64_t values = 0;         // values in the rule
    uint64_t otherCovered = 0;   // other draws it marks
    uint64_t ownCovered = 0;     // own draws it marks
    uint64_t staticCovered = 0;  // static draws it marks
};

struct CarsCar {
    double c[3] = {}, v[3] = {};
    double dist = 0, speed = 0;
    uint64_t draws = 0, indices = 0;
    uint32_t matrices = 0;      // distinct world matrices
    uint32_t rotating = 0;      // parts whose rotation differs from the body's
    double maxRate = 0;         // the fastest such part's angular rate against the body (rad/s)
    std::vector<size_t> parts;  // CarsMoved indices
};

struct CarsSkin {  // a buffer with matrix-sized blocks besides the world matrix, bound by moving draws
    uint64_t value = 0;
    uint64_t own = 0, other = 0;
};

struct CarsPairOut {
    uint64_t draws = 0, copied = 0;
    uint64_t by[4] = {};             // followed by CarsBy
    uint64_t cls[4] = {};            // classed by CarsClass
    std::vector<CarsClass> classOf;  // per frame b draw
    std::vector<CarsMoved> moved;
    std::vector<CarsValue> values;  // every feature value of frame b's classed draws
    std::vector<CarsRule> rules;    // per kind, strict and loose
    std::vector<CarsCar> cars;      // the other moving objects clustered
    std::vector<CarsSkin> skins;
    // The cost of the real thing, this eye pass.
    uint64_t otherIndices = 0, otherContents = 0;
    uint64_t otherEye1Same = 0, otherDoubled = 0, eye1Draws = 0;
    uint64_t nearCars = 0, nearDraws = 0, farCars = 0, farDraws = 0;
};

inline CarsPairOut cars_pair(const CarsPairIn& in) {
    CarsPairOut out;
    const std::vector<CarsDraw>&a = in.a, &b = in.b;
    out.draws = b.size();
    out.classOf.assign(b.size(), CarsClass::Unknown);
    // Follow b's draws into a.
    std::unordered_map<uint64_t, std::pair<uint32_t, size_t>> ao, am, bo, bm;  // count, last index
    std::unordered_map<uint64_t, std::vector<size_t>> an;                      // mesh: its draws' indices in a
    for (size_t i = 0; i < a.size(); ++i) {
        auto& o = ao[cars_key(a[i], CarsId::Order, i)];
        o = {o.first + 1, i};
        auto& m = am[cars_key(a[i], CarsId::Mesh, 0)];
        m = {m.first + 1, i};
        an[cars_key(a[i], CarsId::Mesh, 0)].push_back(i);
    }
    std::unordered_map<uint64_t, uint32_t> bNth;
    for (size_t j = 0; j < b.size(); ++j) {
        auto& o = bo[cars_key(b[j], CarsId::Order, j)];
        o = {o.first + 1, j};
        auto& m = bm[cars_key(b[j], CarsId::Mesh, 0)];
        m = {m.first + 1, j};
    }
    for (size_t j = 0; j < b.size(); ++j) {
        const uint64_t ko = cars_key(b[j], CarsId::Order, j), km = cars_key(b[j], CarsId::Mesh, 0);
        const uint32_t nth = bNth[km]++;
        // (the mesh first: a mesh drawn more than once (wheels, one model's cars) shifted by one draw would follow its
        // neighbour by mesh + draw order; mesh + draw order only where the mesh's count changed between the frames)
        size_t i = SIZE_MAX;
        CarsBy by = CarsBy::None;
        const auto ma = am.find(km);
        const auto oa = ao.find(ko);
        if (ma != am.end() && ma->second.first == 1 && bm[km].first == 1) {
            i = ma->second.second;
            by = CarsBy::Mesh;
        } else if (ma != am.end() && ma->second.first == bm[km].first) {
            i = an[km][nth];
            by = CarsBy::MeshNth;
        } else if (oa != ao.end() && oa->second.first == 1 && bo[ko].first == 1) {
            i = oa->second.second;
            by = CarsBy::Order;
        }
        ++out.by[static_cast<int>(by)];
        if (by == CarsBy::None) continue;
        const int32_t wa = a[i].world, wb = b[j].world;
        if (!in.camOk || wa < 0 || wb < 0 || static_cast<size_t>(wa) >= in.wa.size() ||
            static_cast<size_t>(wb) >= in.wb.size() || !in.wa[wa].ok || !in.wb[wb].ok)
            continue;
        ++out.copied;
        const CarsWorld &A = in.wa[wa], &B = in.wb[wb];
        CarsClass cls = CarsClass::Static;
        if (!cars_same_world(A, B)) {
            double ta[3], tb[3];
            cars_translation(A, ta);
            cars_translation(B, tb);
            double relMove = 0, dist = 0;
            for (int k = 0; k < 3; ++k) {
                const double ra = ta[k] - in.camA[k], rb = tb[k] - in.camB[k];
                relMove += (rb - ra) * (rb - ra);
                dist += rb * rb;
            }
            relMove = std::sqrt(relMove);
            dist = std::sqrt(dist);
            cls = dist <= kCarsOwnReachM && relMove <= kCarsOwnSteadyM ? CarsClass::Own : CarsClass::Other;
            CarsMoved m;
            m.b = j;
            m.cls = cls;
            for (int k = 0; k < 3; ++k) {
                m.t[k] = tb[k];
                m.v[k] = in.dt > 0 ? (tb[k] - ta[k]) / in.dt : 0;
            }
            m.dist = dist;
            cars_rotation(A, m.rotA);
            cars_rotation(B, m.rotB);
            out.moved.push_back(m);
        }
        out.classOf[j] = cls;
    }
    for (CarsClass c : out.classOf) ++out.cls[static_cast<int>(c)];
    // The features: each value's draws by class; per kind the values only moving draws have (strict) and those whose
    // static draws are at most 5% of their other draws (loose), and what they mark.
    std::map<std::pair<int, uint64_t>, CarsValue> vals;
    for (size_t j = 0; j < b.size(); ++j)
        for (int k = 0; k < static_cast<int>(CarsKind::Count); ++k) {
            std::vector<uint64_t> f = cars_features(b[j], static_cast<CarsKind>(k));
            std::sort(f.begin(), f.end());
            f.erase(std::unique(f.begin(), f.end()), f.end());
            for (uint64_t v : f) {
                CarsValue& x = vals[{k, v}];
                x.kind = static_cast<CarsKind>(k);
                x.value = v;
                ++x.n[static_cast<int>(out.classOf[j])];
            }
        }
    for (auto& kv : vals) out.values.push_back(kv.second);
    const auto in_rule = [&](const CarsValue& x, bool loose) {
        const uint64_t st = x.n[0], mv = x.n[1] + x.n[2];
        return mv > 0 && (loose ? st * 20 <= x.n[2] : st == 0);
    };
    for (int k = 0; k < static_cast<int>(CarsKind::Count); ++k)
        for (int loose = 0; loose < 2; ++loose) {
            CarsRule r;
            r.kind = static_cast<CarsKind>(k);
            r.loose = loose != 0;
            std::vector<uint64_t> set;
            for (const CarsValue& x : out.values)
                if (static_cast<int>(x.kind) == k && in_rule(x, r.loose)) set.push_back(x.value);
            std::sort(set.begin(), set.end());
            r.values = set.size();
            for (size_t j = 0; j < b.size(); ++j) {
                bool hit = false;
                for (uint64_t v : cars_features(b[j], r.kind))
                    hit = hit || std::binary_search(set.begin(), set.end(), v);
                if (!hit) continue;
                const CarsClass c = out.classOf[j];
                r.otherCovered += c == CarsClass::Other;
                r.ownCovered += c == CarsClass::Own;
                r.staticCovered += c == CarsClass::Static;
            }
            out.rules.push_back(r);
        }
    // The other moving objects clustered into cars: parts within kCarsPartM of another part of it, moving alike.
    std::vector<size_t> others;
    for (size_t i = 0; i < out.moved.size(); ++i)
        if (out.moved[i].cls == CarsClass::Other) others.push_back(i);
    std::vector<size_t> parent(others.size());
    for (size_t i = 0; i < parent.size(); ++i) parent[i] = i;
    const auto find = [&](size_t x) {
        while (parent[x] != x) x = parent[x] = parent[parent[x]];
        return x;
    };
    for (size_t i = 0; i < others.size(); ++i)
        for (size_t k = i + 1; k < others.size(); ++k) {
            const CarsMoved &p = out.moved[others[i]], &q = out.moved[others[k]];
            double d = 0, dv = 0;
            for (int c = 0; c < 3; ++c) {
                d += (p.t[c] - q.t[c]) * (p.t[c] - q.t[c]);
                dv += (p.v[c] - q.v[c]) * (p.v[c] - q.v[c]);
            }
            if (d <= kCarsPartM * kCarsPartM && dv <= kCarsPartMps * kCarsPartMps) parent[find(i)] = find(k);
        }
    std::map<size_t, size_t> carOf;
    for (size_t i = 0; i < others.size(); ++i) {
        const size_t root = find(i);
        if (!carOf.count(root)) {
            carOf[root] = out.cars.size();
            out.cars.emplace_back();
        }
        out.cars[carOf[root]].parts.push_back(others[i]);
    }
    for (CarsCar& car : out.cars) {
        size_t body = car.parts.front();
        uint64_t bodyIndices = 0;
        std::vector<std::vector<int64_t>> mats;
        for (size_t m : car.parts) {
            const CarsMoved& p = out.moved[m];
            const CarsDraw& d = b[p.b];
            const uint64_t idx = static_cast<uint64_t>(d.count) * std::max<uint32_t>(1, d.instances);
            for (int c = 0; c < 3; ++c) {
                car.c[c] += p.t[c];
                car.v[c] += p.v[c];
            }
            ++car.draws;
            car.indices += idx;
            if (idx > bodyIndices) {
                bodyIndices = idx;
                body = m;
            }
            std::vector<int64_t> key;
            const CarsWorld& w = in.wb[d.world];
            for (int i = 0; i < 12; ++i) key.push_back(static_cast<int64_t>(std::llround(w.m[i] * 1000.0)));
            if (std::find(mats.begin(), mats.end(), key) == mats.end()) mats.push_back(key);
        }
        for (int c = 0; c < 3; ++c) {
            car.c[c] /= static_cast<double>(car.draws);
            car.v[c] /= static_cast<double>(car.draws);
        }
        car.matrices = static_cast<uint32_t>(mats.size());
        double dist = 0;
        for (int c = 0; c < 3; ++c) dist += (car.c[c] - in.camB[c]) * (car.c[c] - in.camB[c]);
        car.dist = std::sqrt(dist);
        car.speed = std::sqrt(car.v[0] * car.v[0] + car.v[1] * car.v[1] + car.v[2] * car.v[2]);
        const CarsMoved& bd = out.moved[body];
        for (size_t m : car.parts) {
            const CarsMoved& p = out.moved[m];
            if (cars_angle(p.rotB, bd.rotB) * 180.0 / 3.14159265358979 <= kCarsPartDeg) continue;
            ++car.rotating;
            double ra[9], rb[9];
            cars_relative(bd.rotA, p.rotA, ra);
            cars_relative(bd.rotB, p.rotB, rb);
            car.maxRate = std::max(car.maxRate, in.dt > 0 ? cars_angle(ra, rb) / in.dt : 0.0);
        }
        (car.dist <= kCarsNearM ? out.nearCars : out.farCars) += 1;
        (car.dist <= kCarsNearM ? out.nearDraws : out.farDraws) += car.draws;
    }
    std::sort(out.cars.begin(), out.cars.end(), [](const CarsCar& x, const CarsCar& y) { return x.dist < y.dist; });
    // Skinned or flexed: buffers with matrix-sized blocks besides the world matrix, bound by moving draws.
    std::map<uint64_t, CarsSkin> skins;
    std::vector<std::pair<uintptr_t, uint32_t>> contents;
    for (size_t j = 0; j < b.size(); ++j) {
        const CarsClass c = out.classOf[j];
        if (c != CarsClass::Own && c != CarsClass::Other) continue;
        for (const CarsCb& cb : b[j].cbs)
            if (cb.bytes >= 64 && cb.bytes != kCarsCameraBytes && cb.bytes != kCarsObjectBytes) {
                CarsSkin& s = skins[cars_cb_value(cb)];
                s.value = cars_cb_value(cb);
                (c == CarsClass::Own ? s.own : s.other) += 1;
            }
        if (c != CarsClass::Other) continue;
        out.otherIndices += static_cast<uint64_t>(b[j].count) * std::max<uint32_t>(1, b[j].instances);
        const std::pair<uintptr_t, uint32_t> content(b[j].object, b[j].objectMaps);
        if (b[j].object && std::find(contents.begin(), contents.end(), content) == contents.end())
            contents.push_back(content);
        out.otherDoubled += b[j].doubled ? 1 : 0;
        out.otherEye1Same +=
            j < in.eye1.size() && cars_key(in.eye1[j], CarsId::Mesh, 0) == cars_key(b[j], CarsId::Mesh, 0) ? 1 : 0;
    }
    for (auto& kv : skins) out.skins.push_back(kv.second);
    out.otherContents = contents.size();
    out.eye1Draws = in.eye1.size();
    return out;
}

// The best rule of the pair: the strict ones first, the one marking the most other draws.
inline const CarsRule* cars_best_rule(const CarsPairOut& o, bool loose) {
    const CarsRule* best = nullptr;
    for (const CarsRule& r : o.rules)
        if (r.loose == loose && (!best || r.otherCovered > best->otherCovered ||
                                 (r.otherCovered == best->otherCovered && r.staticCovered < best->staticCovered)))
            best = &r;
    return best;
}

// The pairs' tally over a session: the cost of the real thing (other draws an eye pass, min / median / max).
struct CarsMotionTally {
    uint32_t pairs = 0, extras = 0;
    std::vector<uint64_t> otherDraws;
    bool extraTaken = false;
    std::string text() const {
        if (otherDraws.empty()) return "no census pair read back";
        std::vector<uint64_t> s = otherDraws;
        std::sort(s.begin(), s.end());
        return printf_string("%u pairs (%u extra): other moving draws an eye pass min %llu median %llu max %llu", pairs,
                             extras, static_cast<unsigned long long>(s.front()),
                             static_cast<unsigned long long>(s[s.size() / 2]),
                             static_cast<unsigned long long>(s.back()));
    }
};

// ---- 0.9.13: the meshes' bounds (log only, census pairs) ----
//
// Whether a mesh's bounds can be had with what the mod already has, for the per-part volumes the core's vector helper is
// to get. What the mod sees of a draw's vertices: IAGetVertexBuffers (the buffer, its stride, its offset) and the bound
// input layout as an object only (D3D11 can't describe a layout back; the core's multi-view service stamps a layout with
// its kind, per-vertex or per-instance, nothing more; the public observers don't see CreateInputLayout). So POSITION's
// place isn't known: these bounds take it as float3 at the vertex's byte 0 (Assetto Corsa's ksVertex), judged by
// plausibility (finite, within kCarsMeshMaxM of the object's origin). On the census pair's second frame the car-like
// draws' distinct meshes (largest index counts first, at most kCarsMeshesMax, at most kCarsMeshBytesMax copied) have
// their vertex buffer (whole) and their index range copied to staging buffers through the D3D API and read back without
// waiting; the bounds are over the vertices the draw's index range uses (or its vertex range for a draw without indices).
inline constexpr uint32_t kCarsMeshesMax = 64;
inline constexpr uint64_t kCarsMeshBytesMax = 16ull << 20;
inline constexpr double kCarsMeshMaxM = 50.0;
// 0.9.14: a car part's mesh is plausible within this of its node's origin (the meshes chosen by motion class).
inline constexpr double kCarsPartMaxM = 10.0;
inline constexpr uint32_t kCarsMeshesOwnMax = 8;  // the player's car's meshes copied beside them (a comparison)
inline constexpr uint32_t kCarsBoundsCars = 6;

struct CarsBounds {
    bool ok = false;
    double mn[3] = {}, mx[3] = {};
    uint32_t vertices = 0;  // distinct-or-not vertices read (the index range's count)
    std::string why;        // not ok: what failed
    void add(const double (&p)[3]) {
        for (int k = 0; k < 3; ++k) {
            mn[k] = ok ? std::min(mn[k], p[k]) : p[k];
            mx[k] = ok ? std::max(mx[k], p[k]) : p[k];
        }
        ok = true;
    }
    void add(const CarsBounds& b) {
        if (!b.ok) return;
        add(b.mn);
        add(b.mx);
    }
    double extent(int k) const { return ok ? mx[k] - mn[k] : 0; }
};

// A mesh's bounds in its object's space: `vb` its vertex buffer's bytes from byte 0, `vbOffset` the draw's offset into it,
// `stride` the vertex's bytes, POSITION float3 at the vertex's `posOffset`; `ib` the index range's bytes (null: a draw
// without indices, `first` its first vertex) of `count` indices (`index32` 4 bytes each, else 2), `baseVertex` added.
inline CarsBounds cars_mesh_bounds(const uint8_t* vb, size_t vbBytes, uint32_t vbOffset, uint32_t stride,
                                   uint32_t posOffset, const uint8_t* ib, size_t ibBytes, bool index32,
                                   int32_t baseVertex, uint32_t first, uint32_t count, double maxM = kCarsMeshMaxM) {
    CarsBounds b;
    if (!vb || !stride || !count) {
        b.why = "no vertex buffer, stride or count";
        return b;
    }
    for (uint32_t i = 0; i < count; ++i) {
        int64_t v;
        if (ib) {
            const size_t at = static_cast<size_t>(i) * (index32 ? 4 : 2);
            if (at + (index32 ? 4 : 2) > ibBytes) {
                b.ok = false;
                b.why = "the index range past its copy";
                return b;
            }
            uint32_t x = 0;
            std::memcpy(&x, ib + at, index32 ? 4 : 2);
            v = static_cast<int64_t>(x) + baseVertex;
        } else {
            v = static_cast<int64_t>(first) + i;
        }
        const int64_t byte = static_cast<int64_t>(vbOffset) + v * stride + posOffset;
        if (v < 0 || byte < 0 || static_cast<size_t>(byte) + 12 > vbBytes) {
            b.ok = false;
            b.why = "a vertex past the vertex buffer";
            return b;
        }
        float f[3];
        std::memcpy(f, vb + byte, sizeof(f));
        double p[3] = {f[0], f[1], f[2]};
        for (double c : p)
            if (!std::isfinite(c) || std::fabs(c) > maxM) {
                b.ok = false;
                b.why = printf_string("POSITION not a float3 at the vertex's start (a value not finite or past %.0f m)",
                                      maxM);
                return b;
            }
        b.add(p);
        ++b.vertices;
    }
    return b;
}

// A point through a world matrix (CarsWorld's rows) and back through another's inverse (the body's space).
inline void cars_apply(const CarsWorld& w, const double (&p)[3], double (&out)[3]) {
    for (int j = 0; j < 3; ++j)
        out[j] = w.m[4 * j] * p[0] + w.m[4 * j + 1] * p[1] + w.m[4 * j + 2] * p[2] + w.m[4 * j + 3];
}
inline bool cars_apply_inverse(const CarsWorld& w, const double (&p)[3], double (&out)[3]) {
    const double a = w.m[0], b = w.m[1], c = w.m[2], d = w.m[4], e = w.m[5], f = w.m[6], g = w.m[8], h = w.m[9],
                 i = w.m[10];
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (std::fabs(det) < 1e-12) return false;
    const double q[3] = {p[0] - w.m[3], p[1] - w.m[7], p[2] - w.m[11]};
    const double inv[9] = {(e * i - f * h) / det, (c * h - b * i) / det, (b * f - c * e) / det,
                           (f * g - d * i) / det, (a * i - c * g) / det, (c * d - a * f) / det,
                           (d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det};
    for (int j = 0; j < 3; ++j) out[j] = inv[3 * j] * q[0] + inv[3 * j + 1] * q[1] + inv[3 * j + 2] * q[2];
    return true;
}
// Bounds `b` (part space) through the part's world and back through the body's: its 8 corners' bounds in the body's space.
inline CarsBounds cars_in_body(const CarsBounds& b, const CarsWorld& part, const CarsWorld& body) {
    CarsBounds out;
    if (!b.ok) return out;
    for (int c = 0; c < 8; ++c) {
        const double p[3] = {c & 1 ? b.mx[0] : b.mn[0], c & 2 ? b.mx[1] : b.mn[1], c & 4 ? b.mx[2] : b.mn[2]};
        double w[3], q[3];
        cars_apply(part, p, w);
        if (!cars_apply_inverse(body, w, q)) return CarsBounds();
        out.add(q);
    }
    return out;
}

// A spinning part (a wheel): its diameter the larger of its two largest extents, its width the smallest.
inline void cars_wheel_size(const CarsBounds& b, double& diameter, double& width) {
    double e[3] = {b.extent(0), b.extent(1), b.extent(2)};
    std::sort(e, e + 3);
    width = e[0];
    diameter = e[2];
}

// One car of a pair (a cluster's parts, CarsMoved indices) with its meshes' bounds (by mesh key, cars_key Mesh).
struct CarsCarBounds {
    CarsBounds body;                   // the whole car in the body's space
    uint32_t meshes = 0, missing = 0;  // parts with bounds, parts without
    uint32_t groups = 0;               // distinct world matrices
    struct Group {
        CarsBounds b;  // the union of its meshes' bounds, its own space
        uint32_t parts = 0;
        bool spinning = false;
        double rate = 0;  // its rotation's rate against the body (rad/s)
        double speedRadius = 0;
    };
    std::vector<Group> parts;  // the groups but the body's
    uint32_t wheels = 0;
    double wheelD = 0, wheelW = 0, wheelR = 0;  // means over the wheels
};
inline CarsCarBounds cars_car_bounds(const CarsPairIn& in, const CarsPairOut& o, const std::vector<size_t>& parts,
                                     double speed, const std::unordered_map<uint64_t, CarsBounds>& meshes) {
    CarsCarBounds r;
    if (parts.empty()) return r;
    size_t body = parts.front();
    uint64_t most = 0;
    for (size_t m : parts) {
        const CarsDraw& d = in.b[o.moved[m].b];
        const uint64_t n = static_cast<uint64_t>(d.count) * std::max<uint32_t>(1, d.instances);
        if (n > most) {
            most = n;
            body = m;
        }
    }
    const CarsMoved& bm = o.moved[body];
    const CarsWorld& bw = in.wb[in.b[bm.b].world];
    std::vector<std::vector<int64_t>> keys;
    std::vector<CarsCarBounds::Group> groups;
    for (size_t m : parts) {
        const CarsMoved& p = o.moved[m];
        const CarsDraw& d = in.b[p.b];
        const CarsWorld& w = in.wb[d.world];
        const auto it = meshes.find(cars_key(d, CarsId::Mesh, 0));
        const bool have = it != meshes.end() && it->second.ok;
        r.meshes += have ? 1 : 0;
        r.missing += have ? 0 : 1;
        if (have) r.body.add(cars_in_body(it->second, w, bw));
        std::vector<int64_t> key;
        for (int i = 0; i < 12; ++i) key.push_back(static_cast<int64_t>(std::llround(w.m[i] * 1000.0)));
        size_t g = std::find(keys.begin(), keys.end(), key) - keys.begin();
        if (g == keys.size()) {
            keys.push_back(key);
            groups.emplace_back();
            CarsCarBounds::Group& ng = groups.back();
            ng.spinning = cars_angle(p.rotB, bm.rotB) * 180.0 / 3.14159265358979 > kCarsPartDeg;
            double ra[9], rb[9];
            cars_relative(bm.rotA, p.rotA, ra);
            cars_relative(bm.rotB, p.rotB, rb);
            ng.rate = in.dt > 0 ? cars_angle(ra, rb) / in.dt : 0.0;
            ng.speedRadius = ng.rate > 0 ? speed / ng.rate : 0;
        }
        ++groups[g].parts;
        if (have) groups[g].b.add(it->second);
    }
    r.groups = static_cast<uint32_t>(groups.size());
    std::vector<int64_t> bk;  // (the body's group: its own matrix)
    for (int i = 0; i < 12; ++i) bk.push_back(static_cast<int64_t>(std::llround(bw.m[i] * 1000.0)));
    double sd = 0, sw = 0, sr = 0;
    for (size_t g = 0; g < groups.size(); ++g) {
        if (keys[g] == bk) continue;
        r.parts.push_back(groups[g]);
        if (groups[g].spinning && groups[g].b.ok) {
            double d, w;
            cars_wheel_size(groups[g].b, d, w);
            ++r.wheels;
            sd += d;
            sw += w;
            sr += groups[g].speedRadius;
        }
    }
    if (r.wheels) {
        r.wheelD = sd / r.wheels;
        r.wheelW = sw / r.wheels;
        r.wheelR = sr / r.wheels;
    }
    std::sort(r.parts.begin(), r.parts.end(), [](const CarsCarBounds::Group& a, const CarsCarBounds::Group& b) {
        return a.b.extent(0) * a.b.extent(1) * a.b.extent(2) > b.b.extent(0) * b.b.extent(1) * b.b.extent(2);
    });
    return r;
}

}  // namespace acmod
