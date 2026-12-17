// The vector helper's moving volumes (mod_api.h SqvfrVectorsVolume, SqvfrVectorsView::volumes): the CPU side of the
// work, header-only for tests/vectors_service_test.cpp. A volume as handed is checked and normalised here into the
// record the shaders take (vectors_service.cpp); the GPU does the matrices, the pairing and the per-pixel test.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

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
    for (size_t i = 0; i < n; ++i) {
        r[i].parent = parent[i] ? static_cast<int>(parent[i] - 1) : -1;
        if (r[i].ok && r[i].parent >= 0 && (parent[i] - 1 >= n || parent[i] - 1 == i)) {
            r[i].ok = false;
            r[i].why = "a parent index past the volumes, or its own";
        }
    }
    int deepest = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!r[i].ok) continue;
        int depth = 0;
        for (int at = r[i].parent; at >= 0 && depth <= kMaxParentDepth; at = r[at].parent) ++depth;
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

// The precision self-test (kVolumeShader's `selftest`, run once per device and read back late): the inputs it gets
// as constants, the answers it must give, and the check. Values chosen so that reassociation or fused
// multiply-adds give other answers: an error-free sum and product, a point 10 km out through a rotation with its
// translation cancelling to a small offset (the objects' path), and the GPU cameras' relative translation.
struct SelfTest {
    float in[64] = {};  // the first 64 floats of the constants (VolConstants): headRel, headInv, post, postBefore
    double expected[16] = {};  // per output texel x = 0..3, four values each (unused 0)
};
inline SelfTest self_test() {
    SelfTest t;
    float* k = t.in;
    // headRel row 0: two_sum(1e8, 1); two_prod(1 + 2^-12, 1 + 2^-12).
    k[0] = 1e8f, k[1] = 1.0f, k[2] = k[3] = 1.0f + 1.0f / 4096.0f;
    t.expected[0] = 1e8, t.expected[1] = 1.0;
    const double a = 1.0 + 1.0 / 4096.0;
    t.expected[2] = static_cast<float>(a * a);
    t.expected[3] = a * a - static_cast<double>(static_cast<float>(a * a));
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
    // post row 2: tb, row 3: t (a camera 10 km out and 0.8 m on); postBefore rows 0-2: D (a small turn's difference).
    const float tb[3] = {7000.25f + 0.8f, 20.0f, -7000.5f}, tt[3] = {7000.25f, 20.0f, -7000.5f};
    const float D[3][3] = {{-3.8e-5f, 0, -8.7e-3f}, {0, 0, 0}, {8.7e-3f, 0, -3.8e-5f}};
    for (int j = 0; j < 3; ++j) k[40 + j] = tb[j], k[44 + j] = tt[j];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) k[48 + i * 4 + j] = D[i][j];
    for (int j = 0; j < 3; ++j) {  // T = (tb - t) - t x D
        double tD = 0;
        for (int i = 0; i < 3; ++i) tD += double(tt[i]) * double(D[i][j]);
        t.expected[8 + j] = (double(tb[j]) - double(tt[j])) - tD;
    }
    return t;
}
// The self-test's answers (4 texels x 4 floats) against the expected: true when the precise arithmetic held; the worst
// error of the two 10 km cases in units (metres at metre scale) in `worst`.
inline bool self_test_holds(const float (&got)[16], const SelfTest& t, double& worst) {
    const bool exact = got[0] == static_cast<float>(t.expected[0]) && got[1] == static_cast<float>(t.expected[1]) &&
                       got[2] == static_cast<float>(t.expected[2]) && got[3] == static_cast<float>(t.expected[3]);
    worst = 0;
    for (int j = 0; j < 3; ++j) {
        worst = (std::max)(worst, std::fabs(got[4 + j] - t.expected[4 + j]));
        worst = (std::max)(worst, std::fabs(got[8 + j] - t.expected[8 + j]));
    }
    // The two-float path keeps about a float of the small result (1e-6 units); a float sum of the kilometre terms
    // loses about 1e-3.
    return exact && worst < 2e-5;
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

}  // namespace simqvfr::vectors
