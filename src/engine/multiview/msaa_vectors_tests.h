// [experiment] framegen_msaa_vectors: what the tests read and switch in msaa_vectors.cpp (tests/
// d3d12_multiview_framegen_test.cpp's run of the core's own path on WARP). Nothing here is called by the product.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace simqvfr::mv12 {

struct MsaaVectorsTestCounts {
    uint64_t made = 0, handed = 0, held = 0, notMade = 0, proven = 0, unknown = 0, captures = 0;
    uint64_t jitter[5] = {};             // proofs read back by the jitter's verdict (kMvvJitter*)
    uint32_t lastList = 0;               // our list slot the last frame made used
    const char* lastNotMade = nullptr;   // the last reason a frame wasn't made
    size_t graveyard = 0;                // an old device's objects still held for their fence
    std::string notMadeReasons;          // since the key went on: count and reason, as the per-second line
};
MsaaVectorsTestCounts msaa_vectors_counts_for_tests();
// The game's resolve pipeline recognised by the worker (its rows are recorded at its dispatch).
bool msaa_vectors_resolve_known_for_tests(const void* pso);
// The control: our list reads the depth room itself (as at the frame's end) instead of our copy of it.
void msaa_vectors_read_room_for_tests(bool on);

}  // namespace simqvfr::mv12
