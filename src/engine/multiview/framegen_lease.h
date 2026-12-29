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
// later call, 0 or a null fence free now. False: not one of the rings' textures (the reader copies it itself).
bool framegen_lease(ID3D12Resource* resource, ID3D12Fence* fence, uint64_t value);
void framegen_leases_end();  // every lease let go (the reader's session ends)

struct FgLeaseCounts {
    uint64_t leases = 0;    // framegen_lease calls that named a ring texture
    uint64_t skipped = 0;   // copies that went past a leased entry into a free one
    uint64_t noneFree = 0;  // copies not made: every entry leased
};
FgLeaseCounts framegen_lease_counts();  // since the process started

// The entry a copy goes into: from `next` on, the first that is not busy; -1 when all are.
inline int fg_free_entry(const bool* busy, int count, int next) {
    for (int k = 0; k < count; ++k) {
        const int i = (next + k) % count;
        if (!busy[i]) return i;
    }
    return -1;
}

}  // namespace simqvfr::mv12
