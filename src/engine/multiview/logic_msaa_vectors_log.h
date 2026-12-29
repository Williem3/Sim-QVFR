// [experiment] ace_msaa_vectors_log's rules that need no device (tests/msaa_vectors_log_test.cpp): which eye a resolve's
// viewport names, a read-back slot's validity by its stamp, and the table of refusal reasons counted per second.
// recon: framegen/ace-msaa-vectors
#pragma once

#include <cstdint>
#include <cstring>

namespace simqvfr::mv12 {

// A slot of the matrices' read-back ring: a stamp, then rows of 4 floats. Written by our pass on the GPU, read on the
// CPU only once its stamp is the one asked (never waited for).
inline constexpr uint32_t kMvlRows = 32;
inline constexpr uint32_t kMvlSlotBytes = 16 + kMvlRows * 16;
inline bool mvl_slot_ready(const uint8_t* slot, uint32_t stamp) {
    uint32_t have = 0;
    std::memcpy(&have, slot, sizeof(have));
    return stamp != 0 && have == stamp;
}

// The eye a resolve's viewport (offset x, size x in pixels, from its constants' row) covers in an atlas `atlasW` wide:
// 0 left, 1 right, -1 neither (a viewport over both, or none).
inline int mvl_eye_of(float offsetX, float sizeX, uint32_t atlasW) {
    if (!atlasW || sizeX <= 0) return -1;
    const float half = atlasW * 0.5f;
    if (offsetX + sizeX <= half + 0.5f) return 0;
    if (offsetX >= half - 0.5f) return 1;
    return -1;
}

// Distinct reasons counted (pointers to static texts: the same text, the same entry), at most kMvlReasons.
inline constexpr int kMvlReasons = 16;
struct MvlReasons {
    const char* why[kMvlReasons] = {};
    uint64_t n[kMvlReasons] = {};
    uint64_t overflow = 0;
    // The entry for `w` (made if new): true when it is new.
    bool add(const char* w) {
        for (int i = 0; i < kMvlReasons; ++i) {
            if (why[i] == w) return ++n[i], false;
            if (!why[i]) return why[i] = w, n[i] = 1, true;
        }
        ++overflow;
        return false;
    }
};

}  // namespace simqvfr::mv12
