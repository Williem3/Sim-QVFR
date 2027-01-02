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

// [experiment] ace_msaa_depth_fill_own_list's decisions (mask_producers.cpp; tests/msaa_vectors_log_test.cpp).
// D3D12_RESOURCE_STATES' values, so this header needs no D3D12 (mask_producers.cpp checks them).
inline constexpr uint32_t kMvlStateUav = 0x8, kMvlStateCopyDest = 0x400, kMvlStateGenericRead = 0xac3;
// A dispatch is the depth room's writer: it read the multisampled depth and wrote a one-sample R32F room with mips.
inline bool mvl_depth_writer(bool readsMsDepth, uint32_t samples, uint32_t mips, bool r32) {
    return readsMsDepth && samples == 1 && mips > 1 && r32;
}
// The room's slice 1 takes our copy from this state: a copy destination or read states; in its writer's list also the
// UAV state its write left it in (our barrier waits for that write).
inline bool mvl_room_takes_fill(uint32_t state, bool inWriter) {
    return state == kMvlStateCopyDest || !(state & ~kMvlStateGenericRead) || (inWriter && state == kMvlStateUav);
}
// A producer reads slice 1 as filled when its writer filled that very room this frame or in the two before. ACE records
// its lists on several threads: a producer's list is often recorded before the writer's of the same frame, which fills
// it too and is submitted first. Only this frame's fill taken, most of them were refused, other ones each time.
inline constexpr uint64_t kMvlWriterFrames = 2;
inline bool mvl_filled_by_writer(bool on, const void* room, const void* writerRoom, uint64_t writerFrame,
                                 uint64_t frame) {
    return on && room && room == writerRoom && writerFrame + kMvlWriterFrames >= frame;
}
// A stale slice 1 of the multisampled depth refuses the fill in a producer's list only. Freshness goes by the order of
// recording: with the depth's own draws recorded on other threads it says nothing about what the writer's dispatch
// reads on the GPU, and there the game's own dispatch has just read that depth.
inline bool mvl_stale_refuses(bool stale, bool inWriter) {
    return stale && !inWriter;
}

}  // namespace simqvfr::mv12
