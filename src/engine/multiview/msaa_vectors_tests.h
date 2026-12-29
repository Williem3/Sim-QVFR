// [experiment] framegen_msaa_vectors: what the tests read and switch in msaa_vectors.cpp (tests/
// d3d12_multiview_framegen_test.cpp's run of the core's own path on WARP). Nothing here is called by the product.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct ID3D12Resource;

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
// Why the depth room's state on `queue` isn't taken from its book (null: taken), and the closed-list path's answer for
// a list recorded now (`list`: the one we'd record into; null: taken).
const char* msaa_vectors_book_why_for_tests(ID3D12Resource* room, const void* queue);
const char* msaa_vectors_closed_why_for_tests(ID3D12Resource* room, const void* list);
// Called in msaa_vectors_frame between our list's recording and its submission: `where` 0 before the queue's
// submission lock is taken, 1 inside it after the last check.
void msaa_vectors_seam_for_tests(void (*fn)(int where, void* ctx), void* ctx);
// The controls: the last check before our submission skipped; our submission and the game's not ordered.
void msaa_vectors_late_check_off_for_tests(bool off);
void msaa_vectors_no_order_for_tests(bool on);

}  // namespace simqvfr::mv12
