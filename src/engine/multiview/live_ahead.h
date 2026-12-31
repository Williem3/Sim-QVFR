// What other files use from live_ahead.cpp ([experiment] ace_multiview_live_patch_ahead).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<bool> liveAheadOn;

// Each buffer's heap as it was made (the committed and placed hooks, after live_buffer_made: live_consts.cpp), kept
// with its liveBufs range and forgotten with it (its sentinel, or a newer buffer overlapping it). Buffers made
// otherwise (CreatePlacedResource1/2, reserved ones) aren't seen: not known, their patches in place.
void live_buffer_heap(void* out, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE type);
// A copy in this list wrote [offset, offset + bytes) of `dst` (live_written): a default-heap source in it counts as
// written in its list from here (kept only for a recording begun with the key on).
void live_ahead_written(const ListState& s, ID3D12Resource* dst, UINT64 offset, UINT64 bytes);
// A patch about to be recorded (live_copy, its constants `c`, its source's heap as live_buffer_left knew it, 0 not
// known): counted by heap; true when it is recorded in our list that runs right before the game's list (the source an
// upload heap known whole, the list's recording begun with the key on, a direct list, our list had at its first
// patch): `dst` our slot for it, nothing recorded in the game's list. False: in place, as before.
bool live_ahead_patch(List* l, ListState& s, D3D12_GPU_VIRTUAL_ADDRESS src, uint8_t heap, uint32_t rows,
                      const uint32_t* c, uint32_t slots, D3D12_GPU_VIRTUAL_ADDRESS& dst);
// The game's submission: our list (closed here if still open) run before each list that has one, in an
// ExecuteCommandLists of its own (the game's batch split around them). False: none (the caller submits the batch as
// given; with none of ours anywhere it returns at once).
bool live_ahead_submit(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds, UINT beforeWriter = UINT_MAX);
// Each second: the patches by source, and how many went ahead; recordings gone let go, another device's lists freed.
void live_ahead_second();

}  // namespace impl
}  // namespace simqvfr::mv12
