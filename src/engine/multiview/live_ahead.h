// What other files use from live_ahead.cpp ([experiment] ace_multiview_live_patch_ahead).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<bool> liveAheadOn;

// Each buffer's heap as it was made (the committed and placed hooks): a patch's source told by its address.
void live_buffer_heap(void* out, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE type);
// A copy in this list wrote [offset, offset + bytes) of `dst` (live_written): a default-heap source in it counts as
// written in its list from here.
void live_ahead_written(const ListState& s, ID3D12Resource* dst, UINT64 offset, UINT64 bytes);
// A patch about to be recorded (live_copy, its constants `c`): its source counted by heap; true when it goes to our
// list that runs right before the game's list (the source an upload heap, the list's key latched on, a direct list):
// `dst` our slot for it, nothing recorded in the game's list. False: in place, as before.
bool live_ahead_patch(List* l, ListState& s, D3D12_GPU_VIRTUAL_ADDRESS src, uint32_t rows, const uint32_t* c,
                      uint32_t slots, D3D12_GPU_VIRTUAL_ADDRESS& dst);
// The game's submission: our list run before each list that recorded patches ahead, in an ExecuteCommandLists of its
// own (the game's batch split around them). False: none (the caller submits the batch as given).
bool live_ahead_submit(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
// Each second: the patches by source, and how many went ahead.
void live_ahead_second();

}  // namespace impl
}  // namespace simqvfr::mv12
