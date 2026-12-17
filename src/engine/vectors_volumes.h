// The vector helper's moving volumes (mod_api.h SqvfrVectorsVolume, SqvfrVectorsView::volumes): the CPU side of the
// work, header-only for tests/vectors_service_test.cpp. A volume as handed is checked and normalised here into the
// record the shaders take (vectors_service.cpp); the GPU does the matrices, the pairing and the per-pixel test.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

#include "../mod_api/mod_api.h"

namespace simqvfr::vectors {

// What the core makes of one volume.
struct VolumeRecord {
    bool ok = false;
    const char* why = "";  // why not, for the log (ok false)
    int shape = 0;
    uint32_t group = 0, flags = 0;
    float centre[3] = {}, extents[3] = {}, axis[3] = {};  // axis unit length (capsule, cylinder)
    double objectVolume = 0;  // in the object's space (the world's is this times the matrix's determinant)
};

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
    r.ok = true;
    return r;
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

// The default for SqvfrVectorsView::volumeMaxMove (0): metres a frame beyond which a pair counts as no frame before
// (3 m a frame: 216 m/s at 72 frames a second, 135 m/s at 45).
constexpr float kDefaultMaxMove = 3.0f;
// The most of a volume buffer the core copies a call.
constexpr unsigned kVolumeBufferMax = 1u << 20;

}  // namespace simqvfr::vectors
