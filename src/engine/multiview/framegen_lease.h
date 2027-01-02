// Frame generation's input rings (framegen.cpp, framegen_view) leased by a reader on another queue. The ring entries are
// written again without asking a reader; the paced D3D12 frame generator (layer/framegen_paced_d3d12/) reads one up to
// a few refreshes after it was handed. A copy into a ring skips the entries that are leased and whose reader's fence has
// not passed its value; with none free it copies nothing that frame (refused, counted). Without a lease (the core
// engine) every copy goes where it went before.
#pragma once

#include <d3d12.h>

#include <cstdint>

namespace simqvfr::mv12 {

inline constexpr uint64_t kFgLeaseHeld = UINT64_MAX;  // read until a later call names the fence value

// `resource` (a texture framegen_view handed) read on another queue until `fence` reaches `value`: kFgLeaseHeld until a
// matching return on that reader's fence, 0 when unused. Readers may overlap. A new lease is refused on a write since
// framegen_view handed it (a copy of the next frame came in between): its vectors would go with the wrong frame.
enum class FgLeaseResult {
    Leased,
    NotRing,    // not one of the rings' textures (the reader copies it itself)
    Rewritten,  // the entry holds another frame now than the one handed: no lease, the frame goes without
};
// `frame` (optional): the multiview frame the ring entry holds, when leased (the picture's own frame number).
FgLeaseResult framegen_lease(ID3D12Resource* resource, ID3D12Fence* fence, uint64_t value, uint64_t* frame = nullptr);
// Reclaim only returned leases whose reader has retired. Device removal is not retirement.
inline bool fg_lease_retired(uint64_t held, uint64_t value, uint64_t done) {
    return !held && done != UINT64_MAX && done >= value;
}
void framegen_leases_end();

struct FgLeaseCounts {
    uint64_t leases = 0;     // framegen_lease calls that named a ring texture
    uint64_t skipped = 0;    // copies that went past a leased entry into a free one
    uint64_t noneFree = 0;   // copies not made: every entry leased
    uint64_t rewritten = 0;  // leases refused: the entry written again since it was handed
};
FgLeaseCounts framegen_lease_counts();  // since the process started

// (the tests) view `view`'s ring made of 3 entries on `device` (8x8, seq 1-3), its next copy at `next`; a null device
// lets the ring go. A copy into it as fg_eye_copies chooses the entry (its index, -1: none free). The seq check off: the
// control.
void framegen_ring_for_tests(int view, ID3D12Device* device, int next);
int framegen_copy_for_tests(int view);
void set_lease_check_for_tests(bool on);

// The entry a copy goes into: from `next` on, the first that is not busy; -1 when all are.
inline int fg_free_entry(const bool* busy, int count, int next) {
    for (int k = 0; k < count; ++k) {
        const int i = (next + k) % count;
        if (!busy[i]) return i;
    }
    return -1;
}

}  // namespace simqvfr::mv12
