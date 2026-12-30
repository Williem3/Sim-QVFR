// The vector helper's moving volumes (mod_api.h SqvfrVectorsVolume, SqvfrVectorsView::volumes): the CPU side of the
// work, header-only for tests/vectors_service_test/. A volume as handed is checked and normalised here into the
// record the shaders take (vectors_service/shaders.h); the GPU does the matrices, the pairing and the per-pixel test.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../mod_api/mod.hpp"
#include "../mod_api/mod_api.h"

namespace simqvfr::vectors {

inline void split(double d, float& hi, float& lo);

// What the core makes of one volume.
struct VolumeRecord {
    bool ok = false;
    const char* why = "";  // why not, for the log (ok false)
    int shape = 0;
    uint32_t group = 0, flags = 0;
    float centre[3] = {}, extents[3] = {}, axis[3] = {};  // axis unit length (capsule, cylinder)
    double objectVolume = 0;  // in the object's space (the world's is this times the matrix's determinant)
    double radius = 0;        // the shape's bounding radius about its centre, in the object's space
    uint32_t matrix = 0;      // the world matrix's index (resolved: SqvfrVectorsVolume::matrix - 1, or its own)
    int parent = -1;          // the parent volume's index (SqvfrVectorsVolume::parent - 1), -1 none
    int depth = 0;            // how many parents above it
};

// Every volume's parent resolved (`parent` as handed: 0 none, n index n - 1) and its depth; a parent past the
// volumes, its own, or a chain that loops or runs deeper than 4 skips that volume. The deepest depth taken returned.
constexpr int kMaxParentDepth = 4;
inline int resolve_parents(VolumeRecord* r, const uint32_t* parent, size_t n) {
    // Every volume's parent range-checked, a skipped one's too (an ok volume may name it, and the walk below follows
    // its parent): out of range or its own is none, and skips the volume when it was taken.
    for (size_t i = 0; i < n; ++i) {
        const bool inRange = parent[i] && parent[i] - 1 < n && parent[i] - 1 != i;
        r[i].parent = inRange ? static_cast<int>(parent[i] - 1) : -1;
        if (parent[i] && !inRange && r[i].ok) {
            r[i].ok = false;
            r[i].why = "a parent index past the volumes, or its own";
        }
    }
    int deepest = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!r[i].ok) continue;
        int depth = 0;
        for (int at = r[i].parent; at >= 0 && static_cast<size_t>(at) < n && depth <= kMaxParentDepth;
             at = r[at].parent)
            ++depth;
        if (depth > kMaxParentDepth) {
            r[i].ok = false;
            r[i].why = "a parent chain that loops or runs deeper than 4";
        } else {
            r[i].depth = depth;
            deepest = (std::max)(deepest, depth);
        }
    }
    return deepest;
}

// The shape's bounding radius about its centre, in its own space.
inline double shape_radius(int shape, const float (&e)[3]) {
    switch (shape) {
        case SQVFR_VOLUME_BOX:
            return std::sqrt(double(e[0]) * e[0] + double(e[1]) * e[1] + double(e[2]) * e[2]);
        case SQVFR_VOLUME_ELLIPSOID:
            return (std::max)({double(e[0]), double(e[1]), double(e[2])});
        case SQVFR_VOLUME_CAPSULE:
            return double(e[0]) + e[1];
        case SQVFR_VOLUME_CYLINDER:
            return std::sqrt(double(e[0]) * e[0] + double(e[1]) * e[1]);
        default:
            return 0;
    }
}

inline bool finite3(const float (&v)[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

// The shape's volume in its own space.
inline double shape_volume(int shape, const float (&e)[3]) {
    const double pi = 3.14159265358979323846;
    switch (shape) {
        case SQVFR_VOLUME_BOX:
            return 8.0 * e[0] * e[1] * e[2];
        case SQVFR_VOLUME_ELLIPSOID:
            return 4.0 / 3.0 * pi * e[0] * e[1] * e[2];
        case SQVFR_VOLUME_CAPSULE:
            return pi * e[0] * e[0] * (2.0 * e[1] + 4.0 / 3.0 * e[0]);
        case SQVFR_VOLUME_CYLINDER:
            return pi * e[0] * e[0] * 2.0 * e[1];
        default:
            return 0;
    }
}

// One volume checked: its shape known, its extents above 0 and finite (a capsule's half length may be 0: a sphere),
// a capsule's or cylinder's axis of some length.
inline VolumeRecord volume_record(const SqvfrVectorsVolume& v) {
    VolumeRecord r;
    r.shape = v.shape, r.group = v.group, r.flags = v.flags;
    std::memcpy(r.centre, v.centre, sizeof(r.centre));
    std::memcpy(r.extents, v.extents, sizeof(r.extents));
    if (v.shape < SQVFR_VOLUME_BOX || v.shape > SQVFR_VOLUME_CYLINDER) {
        r.why = "a shape the core doesn't know";
        return r;
    }
    if (!finite3(v.centre) || !finite3(v.extents) || !finite3(v.axis)) {
        r.why = "a centre, extent or axis that isn't finite";
        return r;
    }
    const bool round = v.shape == SQVFR_VOLUME_CAPSULE || v.shape == SQVFR_VOLUME_CYLINDER;
    const int used = round ? 2 : 3;
    for (int i = 0; i < used; ++i) {
        const bool zeroLength = v.shape == SQVFR_VOLUME_CAPSULE && i == 1;  // a capsule of length 0 is a sphere
        if (v.extents[i] < 0 || (v.extents[i] == 0 && !zeroLength)) {
            r.why = "an extent not above 0";
            return r;
        }
    }
    if (round) {
        r.extents[2] = 0;
        const double n =
            std::sqrt(double(v.axis[0]) * v.axis[0] + double(v.axis[1]) * v.axis[1] + double(v.axis[2]) * v.axis[2]);
        if (!(n > 1e-12)) {
            r.why = "a capsule's or cylinder's axis of length 0";
            return r;
        }
        for (int i = 0; i < 3; ++i) r.axis[i] = static_cast<float>(v.axis[i] / n);
    }
    r.objectVolume = shape_volume(v.shape, r.extents);
    r.radius = shape_radius(v.shape, r.extents);
    r.ok = true;
    return r;
}

// The volume's world matrix index: `matrix` 0 its own index `i`, n the matrix at n - 1. False: past `matrices`.
inline bool resolve_matrix(const SqvfrVectorsVolume& v, uint32_t i, uint32_t matrices, VolumeRecord& r) {
    r.matrix = v.matrix ? v.matrix - 1 : i;
    if (r.matrix < matrices) return true;
    r.ok = false;
    r.why = "a matrix index past the matrices handed";
    return false;
}

// The smallest-wins depth (the proxy pass's SV_Depth): log2 of the volume's world size, over 2^-20 to 2^40 cubic
// units (1e-6 to 1e12), so its precision is relative to the size; the same formula as kVolumeShader's.
inline double size_depth(double volume) {
    const double l = (std::log2((std::max)(volume, 1e-30)) + 20.0) / 61.0;
    return (std::min)(0.99999, (std::max)(0.0, l * 0.99999));
}

// The volumes' precision self-test (kVolumeShader's `selftest`, run once per device and read back late): the inputs it
// gets as constants, the answers it must give, and the check. It runs the shaders' own two_sum, two_prod and
// affine_exact on values where reassociation or fused multiply-adds give other answers, none of them a rounding tie:
// an error-free sum, an error-free product, and a point 10 km out through a rotation with its translation cancelling
// to a small offset (the objects' path).
struct SelfTest {
    float in[64] = {};  // the first 64 floats of the constants (VolConstants): headRel, headInv, post, postBefore
    double expected[16] = {};  // per output texel x = 0, 1: four values each (unused 0)
};
inline SelfTest self_test() {
    SelfTest t;
    float* k = t.in;
    // headRel row 0: two_sum(1e8, 1) (1e8 + 1 rounds to 1e8, 1 short: no tie); two_prod(1 + 3 x 2^-13, 1 + 5 x 2^-13)
    // (the product's last bits are 1.875 of a float step past the float below: no tie).
    const double a = 1.0 + 3.0 / 8192.0, b = 1.0 + 5.0 / 8192.0;
    k[0] = 1e8f, k[1] = 1.0f, k[2] = static_cast<float>(a), k[3] = static_cast<float>(b);
    t.expected[0] = 1e8, t.expected[1] = 1.0;
    t.expected[2] = static_cast<float>(a * b);
    t.expected[3] = a * b - static_cast<double>(static_cast<float>(a * b));
    // headInv rows 0-2: a rotation (30 degrees about y, as floats); row 3: a point 10 km out.
    const double c = std::cos(0.5235987755982988), s = std::sin(0.5235987755982988);
    const float A[3][3] = {{static_cast<float>(c), 0, static_cast<float>(-s)},
                           {0, 1, 0},
                           {static_cast<float>(s), 0, static_cast<float>(c)}};
    const float p[3] = {7000.123f, 19.6f, -7000.456f};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) k[16 + i * 4 + j] = A[i][j];
    k[28] = p[0], k[29] = p[1], k[30] = p[2];
    // post rows 0, 1: u (hi, lo) = -(p x A) + (1.5, -0.25, 3): the result must be that offset.
    const double off[3] = {1.5, -0.25, 3.0};
    for (int j = 0; j < 3; ++j) {
        double pa = 0;
        for (int i = 0; i < 3; ++i) pa += double(p[i]) * double(A[i][j]);
        split(off[j] - pa, k[32 + j], k[36 + j]);
        t.expected[4 + j] = off[j];
    }
    return t;
}
// The volume self-test's answers (2 texels x 4 floats used) against the expected: true when the precise arithmetic held;
// the 10 km case's error in units in `worst`.
inline bool self_test_holds(const float (&got)[16], const SelfTest& t, double& worst) {
    const bool exact = got[0] == static_cast<float>(t.expected[0]) && got[1] == static_cast<float>(t.expected[1]) &&
                       got[2] == static_cast<float>(t.expected[2]) && got[3] == static_cast<float>(t.expected[3]);
    worst = 0;
    for (int j = 0; j < 3; ++j) worst = (std::max)(worst, std::fabs(got[4 + j] - t.expected[4 + j]));
    // The two-float path keeps about a float of the small result (1e-6 units); a float sum of the kilometre terms
    // loses about 1e-3.
    return exact && worst < 2e-5;
}

// The GPU cameras' precision self-test (kShader's `selftest` with GPU_CAMERA, run once per device, read back late): it
// runs the shader's own relative_view on two views 10 km from the origin, 0.8 apart and turned 0.5 degrees, and the
// relative translation must match the one worked out here in doubles from the same floats. Without `precise` reaching
// the driver, a compiler may rewrite (tb - t) - t x D as tb - t x (I + D) and lose millimetres to the kilometres.
struct CameraSelfTest {
    float in[32] = {};  // GpuConstants' postNow (the view now) and postBefore (the view before)
    double expected[3] = {};
};
inline CameraSelfTest camera_self_test() {
    CameraSelfTest t;
    const auto view = [](double degrees, const double (&at)[3], float* m) {  // a camera's view (row vectors)
        const double a = degrees * 3.14159265358979323846 / 180, c = std::cos(a), s = std::sin(a);
        const float R[3][3] = {{static_cast<float>(c), 0, static_cast<float>(-s)},
                               {0, 1, 0},
                               {static_cast<float>(s), 0, static_cast<float>(c)}};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) m[i * 4 + j] = R[i][j];
        for (int j = 0; j < 3; ++j) {
            double tj = 0;
            for (int i = 0; i < 3; ++i) tj -= at[i] * R[i][j];
            m[12 + j] = static_cast<float>(tj);
        }
        m[15] = 1;
    };
    const double now[3] = {7000.25, 20.0, -7000.5}, before[3] = {7000.25 + 0.8, 20.0, -7000.5};
    view(30.0, now, t.in);
    view(30.5, before, t.in + 16);
    // inverse(V) x Vb's translation, in doubles from the floats: tb - t x inverse(A) x Ab.
    const float* V = t.in;
    const float* Vb = t.in + 16;
    double A[3][3], inv[3][3], Ab[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) A[i][j] = V[i * 4 + j], Ab[i][j] = Vb[i * 4 + j];
    const double det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) -
                       A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
                       A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    inv[0][0] = (A[1][1] * A[2][2] - A[1][2] * A[2][1]) / det,
    inv[0][1] = (A[0][2] * A[2][1] - A[0][1] * A[2][2]) / det;
    inv[0][2] = (A[0][1] * A[1][2] - A[0][2] * A[1][1]) / det,
    inv[1][0] = (A[1][2] * A[2][0] - A[1][0] * A[2][2]) / det;
    inv[1][1] = (A[0][0] * A[2][2] - A[0][2] * A[2][0]) / det,
    inv[1][2] = (A[0][2] * A[1][0] - A[0][0] * A[1][2]) / det;
    inv[2][0] = (A[1][0] * A[2][1] - A[1][1] * A[2][0]) / det,
    inv[2][1] = (A[0][1] * A[2][0] - A[0][0] * A[2][1]) / det;
    inv[2][2] = (A[0][0] * A[1][1] - A[0][1] * A[1][0]) / det;
    for (int j = 0; j < 3; ++j) {
        double v = Vb[12 + j];
        for (int i = 0; i < 3; ++i) {
            double m = 0;
            for (int k = 0; k < 3; ++k) m += inv[i][k] * Ab[k][j];
            v -= double(V[12 + i]) * m;
        }
        t.expected[j] = v;
    }
    return t;
}
// The cameras' self-test's answer (one texel: the relative translation, 1 when the views inverted): true when it held;
// its error in units in `worst`.
inline bool camera_self_test_holds(const float (&got)[4], const CameraSelfTest& t, double& worst) {
    worst = 0;
    for (int j = 0; j < 3; ++j) worst = (std::max)(worst, std::fabs(got[j] - t.expected[j]));
    return got[3] > 0.5f && worst < 5e-5;
}

// A world matrix as numbers usable: finite (a non-finite one skips its volume).
inline bool finite_matrix(const double* m) {
    for (int i = 0; i < 16; ++i)
        if (!std::isfinite(m[i])) return false;
    return true;
}

// A double as two floats, hi + lo, for the shaders' two-float arithmetic (a camera or object kilometres out keeps
// what its doubles say).
inline void split(double d, float& hi, float& lo) {
    hi = static_cast<float>(d);
    lo = static_cast<float>(d - static_cast<double>(hi));
}

// FNV-1a over bytes: a call's volume input, to tell whether a later call in the frame hands the same.
inline uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const auto* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

// The default for SqvfrVectorsView::volumeMaxMove (0): a pair that moved more than this many times the volume's own
// bounding radius (in the world) in a frame counts as no frame before. Relative, so it holds in any unit and at any
// speed an object of that size plausibly has: a 0.35 m wheel may move 3.5 m a frame (157 m/s at 45 calls a second),
// a 2.5 m car body 25 m; a respawn or a wrong pair across a grid of cars is further.
constexpr float kDefaultMoveRadii = 10.0f;
// The most of a volume buffer the core copies a call; the largest volume element (stride) the core walks.
constexpr unsigned kVolumeBufferMax = 1u << 20;
constexpr unsigned kVolumeElementMax = 4096;
constexpr unsigned kVolumeElementMin = 40;  // (up to `extents`: an element without `axis` is a box or ellipsoid)
constexpr unsigned kMaxVolumeSlots = SQVFR_VECTORS_MAX_VOLUMES;
// The most matrices a call takes (several volumes may share one; more than this: the volumes naming them skipped).
constexpr unsigned kMaxMatrices = 1024;

inline void matrix_floats(const double* m, float* out) {  // 4x4 as 8 float4: hi rows, then lo rows
    for (int i = 0; i < 16; ++i) split(m[i], out[i], out[16 + i]);
}

// A call's volume input as the CPU checks it, whatever the API (D3D11's and D3D12's add the buffers they hold). Nothing
// here fails the call: what is wrong skips volumes (said).
struct VolumeInputBase {
    bool active = false;
    unsigned handed = 0, skipped = 0, taken = 0, matrixCount = 0;
    int maxDepth = 0;                   // the deepest parent chain taken
    std::vector<VolumeRecord> records;  // the first min(handed, 256), ok or not (the index is the pairing's)
    bool numbers = false, beforeHanded = false, nearest = false;
    float maxMove = 0;                            // units a frame; 0: kDefaultMoveRadii times each volume's radius
    unsigned region = 0, offset = 0, stride = 0;  // bytes of the buffers copied, from `offset`
    bool columnMajor = false;
    std::vector<float> now, before;  // numbers as the shader takes them (hi rows then lo rows, 8 float4 a matrix)
    uint64_t sig = 0;
    std::vector<std::pair<std::string, std::string>> issues;  // (key, line)
};

// `in`'s volumes checked into `v`. `check(p, before, count, region, key, iface)` checks a matrix buffer (`before`:
// volumeBufferBefore) for `count` matrices: "" when it can be copied (`region` its bytes, `iface` the pointer the
// input's signature names), else the reason (`key` it without its numbers).
template <class Check>
void volume_input_common(const SqvfrVectorsView& in, VolumeInputBase& v, Check&& check) {
    char why[320];
    v.handed = in.volumeCount;
    if (in.volumeReserved) {  // (the core reads past it only when it means something; ignored)
        char text[96];
        std::snprintf(text, sizeof(text), "volumeReserved is %u, not 0: ignored", in.volumeReserved);
        v.issues.emplace_back("reserved", text);
    }
    if (!in.volumeCount) return;
    const auto none = [&](const std::string& key, const std::string& reason) {
        v.issues.emplace_back(key, reason);
        v.skipped = v.handed, v.taken = 0, v.records.clear();
    };
    if (!in.volumes) {
        std::snprintf(why, sizeof(why), "volumeCount %u but no volumes array: none taken", in.volumeCount);
        return none("no array", why);
    }
    const uint32_t element = in.volumes->size;
    if (element < kVolumeElementMin || element > kVolumeElementMax) {
        std::snprintf(why, sizeof(why),
                      "the first volume's size %u (the array's stride) is outside %u to %u bytes: none taken", element,
                      kVolumeElementMin, kVolumeElementMax);
        return none("element size", why);
    }
    const unsigned n = (std::min)(in.volumeCount, kMaxVolumeSlots);
    if (in.volumeCount > kMaxVolumeSlots) {
        std::snprintf(why, sizeof(why), "volumeCount %u is over the %u the core takes: the first %u taken",
                      in.volumeCount, kMaxVolumeSlots, kMaxVolumeSlots);
        v.issues.emplace_back("over the count", why);
        v.skipped += in.volumeCount - kMaxVolumeSlots;
    }
    if (in.volumeFlags & ~1u) v.issues.emplace_back("unknown flag", "a volume flag the core doesn't know (ignored)");
    v.nearest = (in.volumeFlags & SQVFR_VECTORS_VOLUMES_PAIR_NEAREST) != 0;
    if (in.volumeMaxMove > 0 && std::isfinite(in.volumeMaxMove))
        v.maxMove = in.volumeMaxMove;
    else if (in.volumeMaxMove != 0)
        v.issues.emplace_back("max move",
                              "volumeMaxMove below 0 or not finite: the default (10 times each volume's size) taken");
    const unsigned asked = in.volumeMatrixCount ? in.volumeMatrixCount : in.volumeCount;
    v.matrixCount = (std::min)(asked, kMaxMatrices);
    if (asked > kMaxMatrices) {
        std::snprintf(why, sizeof(why),
                      "%u matrices are over the %u the core takes: the volumes naming the others skipped", asked,
                      kMaxMatrices);
        v.issues.emplace_back("over the matrices", why);
    }
    v.records.resize(n);
    std::vector<uint32_t> parents(n);
    for (unsigned i = 0; i < n; ++i) {
        const SqvfrVectorsVolume sv = sqvfr::read_sized(sqvfr::sized_at(in.volumes, i));
        v.records[i] = volume_record(sv);
        parents[i] = sv.parent;
        if (v.records[i].ok) resolve_matrix(sv, i, v.matrixCount, v.records[i]);
    }
    v.maxDepth = resolve_parents(v.records.data(), parents.data(), n);
    for (const VolumeRecord& r : v.records)
        if (!r.ok) {
            std::snprintf(why, sizeof(why), "a volume skipped: %s", r.why);
            v.issues.emplace_back(r.why, why);
        }
    const auto skipMatrix = [&](unsigned m, const char* reason) {  // every volume naming matrix m
        for (VolumeRecord& r : v.records)
            if (r.ok && r.matrix == m) {
                r.ok = false, r.why = reason;
                v.issues.emplace_back(reason, std::string("a volume skipped: ") + reason);
            }
    };
    void* pointers[2] = {nullptr, nullptr};
    if (in.volumeMatrices) {
        v.numbers = true;
        v.beforeHanded = in.volumeMatricesBefore != nullptr;
        v.now.assign(static_cast<size_t>(v.matrixCount) * 32, 0.0f);
        if (v.beforeHanded) v.before.assign(static_cast<size_t>(v.matrixCount) * 32, 0.0f);
        for (unsigned m = 0; m < v.matrixCount; ++m) {
            const double* a = in.volumeMatrices + static_cast<size_t>(m) * 16;
            if (finite_matrix(a))
                matrix_floats(a, &v.now[static_cast<size_t>(m) * 32]);
            else
                skipMatrix(m, "a world matrix that isn't finite");
            if (v.beforeHanded) {  // one not finite: no frame before for it (left zero)
                const double* b = in.volumeMatricesBefore + static_cast<size_t>(m) * 16;
                if (finite_matrix(b)) matrix_floats(b, &v.before[static_cast<size_t>(m) * 32]);
            }
        }
    } else if (in.volumeBuffer) {
        if (in.volumeLayout & ~1u) return none("layout bit", "a volume layout bit the core doesn't know: none taken");
        std::string key;
        std::string problem = check(in.volumeBuffer, false, v.matrixCount, v.region, key, pointers[0]);
        if (!problem.empty()) return none(key, problem + ": none taken");
        v.offset = in.volumeOffset, v.stride = in.volumeStride;
        v.columnMajor = (in.volumeLayout & SQVFR_VECTORS_CAMERA_COLUMN_MAJOR) != 0;
        if (in.volumeBufferBefore) {
            unsigned regionBefore = 0;
            problem = check(in.volumeBufferBefore, true, v.matrixCount, regionBefore, key, pointers[1]);
            if (problem.empty())
                v.beforeHanded = true;
            else
                v.issues.emplace_back(key, problem + ": the core's own copy used instead"), pointers[1] = nullptr;
        }
    } else {
        return none("no matrices",
                    "volumes without world matrices (neither volumeMatrices nor volumeBuffer): none taken");
    }
    for (const VolumeRecord& r : v.records) r.ok ? ++v.taken : ++v.skipped;
    v.active = v.taken > 0;
    // What decides whether another call in the frame hands the same input.
    uint64_t h = fnv(&in.volumeCount, sizeof(in.volumeCount));
    h = fnv(&v.matrixCount, sizeof(v.matrixCount), h);
    h = fnv(&in.volumeFlags, sizeof(in.volumeFlags), h);
    h = fnv(&v.maxMove, sizeof(v.maxMove), h);
    h = fnv(&in.volumeLayout, sizeof(in.volumeLayout), h);
    h = fnv(&in.volumeOffset, sizeof(in.volumeOffset), h);
    h = fnv(&in.volumeStride, sizeof(in.volumeStride), h);
    h = fnv(pointers, sizeof(pointers), h);
    for (const VolumeRecord& r : v.records) {
        h = fnv(&r.ok, sizeof(r.ok), h), h = fnv(&r.matrix, sizeof(r.matrix), h),
        h = fnv(&r.parent, sizeof(r.parent), h);
        h = fnv(&r.shape, sizeof(r.shape), h), h = fnv(&r.group, sizeof(r.group), h);
        h = fnv(&r.flags, sizeof(r.flags), h);
        h = fnv(r.centre, sizeof(r.centre), h), h = fnv(r.extents, sizeof(r.extents), h);
        h = fnv(r.axis, sizeof(r.axis), h);
    }
    if (!v.now.empty()) h = fnv(v.now.data(), v.now.size() * sizeof(float), h);
    if (!v.before.empty()) h = fnv(v.before.data(), v.before.size() * sizeof(float), h) ^ 1;
    v.sig = h;
}

// The shapes as the shaders take them: per volume (shape, group low 16, group high 16, ok), (centre, object volume),
// (extents, 1 wins over the head box), (axis, its matrix's index), (its parent's index or -1, its depth, 0, 0).
inline void shape_floats(const std::vector<VolumeRecord>& records, std::vector<float>& out) {
    out.assign(records.size() * 20, 0.0f);
    for (size_t i = 0; i < records.size(); ++i) {
        const VolumeRecord& r = records[i];
        float* f = &out[i * 20];
        f[0] = static_cast<float>(r.shape), f[1] = static_cast<float>(r.group & 0xffffu);
        f[2] = static_cast<float>(r.group >> 16), f[3] = r.ok ? 1.0f : 0.0f;
        f[4] = r.centre[0], f[5] = r.centre[1], f[6] = r.centre[2], f[7] = static_cast<float>(r.objectVolume);
        f[8] = r.extents[0], f[9] = r.extents[1], f[10] = r.extents[2];
        f[11] = (r.flags & SQVFR_VOLUME_OVER_HEAD_BOX) ? 1.0f : 0.0f;
        f[12] = r.axis[0], f[13] = r.axis[1], f[14] = r.axis[2], f[15] = static_cast<float>(r.matrix);
        f[16] = static_cast<float>(r.parent), f[17] = static_cast<float>(r.depth);
    }
}

// How a call's volumes were handed, for the form line ("vectors: ...: volumes: N handed, ...; <this>"): said at the
// first call that hands them and at each change (the counts aren't in it).
inline std::string volume_form_key(const VolumeInputBase& vi, bool buffer) {
    char form[320];
    if (vi.numbers)
        std::snprintf(form, sizeof(form), "matrices as numbers");
    else if (buffer)
        std::snprintf(form, sizeof(form), "matrices in a GPU buffer (from byte %u, every %u bytes%s)", vi.offset,
                      vi.stride, vi.columnMajor ? ", column-major" : "");
    else
        std::snprintf(form, sizeof(form), "no matrices taken");
    std::string key = form;
    char limit[64], rest[240];
    if (vi.maxMove > 0)
        std::snprintf(limit, sizeof(limit), "%.3g units", vi.maxMove);
    else
        std::snprintf(limit, sizeof(limit), "%.0f times each volume's size", double(kDefaultMoveRadii));
    std::snprintf(rest, sizeof(rest), "; the frame before's %s; paired %s; at most %s a frame",
                  vi.beforeHanded ? "handed over" : "the core's copy (this view and purpose's last call)",
                  vi.nearest && !vi.beforeHanded ? "by nearest within a group (one to one)" : "by index", limit);
    key += rest;
    return key;
}

// The form's state as a number, without the move limit (D3D12's line gate: a limit that follows the frame time is no
// change of state; no string is built unless the line is due).
inline uint64_t volume_state_sig(const VolumeInputBase& vi, bool buffer) {
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    mix(vi.numbers), mix(buffer), mix(vi.offset), mix(vi.stride), mix(vi.columnMajor), mix(vi.beforeHanded);
    mix(vi.nearest && !vi.beforeHanded);
    return h;
}
// A per-view line's gate (D3D12): the first call logs; after that a changed key logs at most once a second (a change
// inside the second is logged once it has passed; one that went back within it may stay unlogged).
struct LineGate {
    uint64_t key = 0;
    unsigned long long atMs = 0;
    bool said = false;
};
inline bool line_due(LineGate& g, uint64_t key, unsigned long long nowMs) {
    if (g.said && (key == g.key || nowMs - g.atMs < 1000)) return false;
    g.said = true, g.key = key, g.atMs = nowMs;
    return true;
}

// The late probe's read-back (the pairing row and a view's validity row, 256 texels x 4 floats each) counted.
struct LateCounts {
    int paired = 0, jumped = 0, unpaired = 0, noInverse = 0, general = 0, throughParent = 0;
};
inline LateCounts late_counts(const float* pairing, const float* info, unsigned count,
                              const std::vector<char>& parent) {
    LateCounts c;
    for (unsigned i = 0; i < count; ++i) {
        const float why = pairing[i * 4 + 2], valid = info[i * 4];
        if (why == 3 || (why == 0 && valid < -0.5f))
            ++c.noInverse;
        else if (why == 0 && valid > 0.5f)
            ++c.paired, c.general += valid > 1.5f ? 1 : 0, c.throughParent += i < parent.size() && parent[i] ? 1 : 0;
        else if (why == 2)
            ++c.jumped;
        else if (why == 1 || why == 5 || why == 7)
            ++c.unpaired;
    }
    return c;
}
// What the late probe's line compares (a change logs again).
// The late probe's state: the form's and which kinds of pairing it found (as late_key names them).
inline uint64_t late_sig(uint64_t form, const LateCounts& c) {
    const uint64_t kinds =
        (c.noInverse ? 1u : 0u) | (c.paired ? 2u : 0u) | (c.general ? 4u : 0u) | (c.throughParent ? 8u : 0u);
    return (form ^ kinds) * 1099511628211ull;
}
inline std::string late_key(const std::string& form, const LateCounts& c) {
    return form + (c.noInverse ? "; some can't be used" : "") + (c.paired ? "; paired" : "") +
           (c.general ? "; general" : "") + (c.throughParent ? "; parents" : "");
}
// The late probe's line after its counts: the first 8 volumes each, and the move limit.
inline std::string late_details(const float* pairing, const float* info, unsigned count, const uint32_t (&groups)[8],
                                float maxMove, std::string& limitText) {
    std::string each;
    for (unsigned i = 0; i < count && i < 8; ++i) {
        const float* p = &pairing[i * 4];
        const float* f = &info[i * 4];
        const double scale = std::cbrt(std::fabs(double(p[3])));
        char one[240];
        if (p[2] == 4) {
            std::snprintf(one, sizeof(one), "; #%u skipped at the call", i);
        } else if (p[2] == 3 || f[0] < -0.5f) {
            std::snprintf(one, sizeof(one),
                          "; #%u (group %u): its world matrix can't be inverted or isn't affine, or the camera can't "
                          "be inverted (world matrix scale %.3g: "
                          "all zero? a wrong offset, stride or layout?)",
                          i, groups[i], scale);
        } else {
            char world[64] = "no frame before", camera[48] = "";
            if (p[2] != 1 && p[2] != 5 && p[2] != 7)
                std::snprintf(world, sizeof(world), "%.3f units a frame against the world", p[1]);
            if (f[3] >= 0) std::snprintf(camera, sizeof(camera), ", %.3f against the camera", f[3]);
            std::snprintf(one, sizeof(one), "; #%u (group %u): %.1f units away, %s%s, world matrix scale %.3f%s%s", i,
                          groups[i], f[2], world, camera, scale,
                          f[0] > 1.5f ? ", through a view that isn't affine (inverted whole)" : "",
                          p[2] == 2   ? " (moved further than allowed: no frame before)"
                          : p[2] == 5 ? " (no one-to-one pair)"
                          : p[2] == 7 ? " (its parent has no pair)"
                                      : "");
        }
        each += one;
    }
    char limit[64];
    if (maxMove > 0)
        std::snprintf(limit, sizeof(limit), "%.3g units", maxMove);
    else
        std::snprintf(limit, sizeof(limit), "%.0f times its size", double(kDefaultMoveRadii));
    limitText = limit;
    return each;
}

}  // namespace simqvfr::vectors
