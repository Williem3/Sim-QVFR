// What other files use from live_gpu_time.cpp ([experiment] ace_multiview_live_gpu_time: d3d12_multiview_live_gpu_time.h).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<bool> liveGpuTimeOn;  // (every entry below returns at once while it is false)

// What a pair times: the live eyes' own work in the game's direct lists.
enum LiveGpuKind : uint8_t {
    kLgPatch,         // a constant patch (live_copy: its two barriers and its dispatch)
    kLgAfterPatch,    // from a patch's end to the end of the game's call it serves
    kLgTargetClear,   // a room target's outside cleared (rect clears)
    kLgUavClear,      // a compute room's outside cleared (copies of zeros)
    kLgEyeTexClear,   // an eye texture's outside cleared (copies of zeros)
    kLgMovedCopy,     // a copy of the game's moved into the region (the game's copy, moved)
    kLgCutDispatch,   // an eye dispatch cut to the region (the game's dispatch, with its patches before it)
    kLgTwinDispatch,  // ... run by its eyes' twin
    kLgKinds
};

// A pair on a direct list: `lg_begin`'s token (0: nothing recorded), then `lg_end` with it.
uint32_t lg_begin(List* l);
void lg_end(List* l, uint32_t token, LiveGpuKind kind);
// A patch's end (live_copy): the game's call after it ends the kLgAfterPatch pair (lg_call_done, after each call).
void lg_patch_end(List* l, uint32_t token);
void lg_call_done(List* l);
// The list's whole recording (its first call we see after a reset, to its close: the game's direct lists by the
// patches in them; `recordGen` tells a new recording), its submission, and each frame's read (pairs whose frames have
// passed), logged once a second.
void lg_list_open(List* l, uint64_t recordGen);
void lg_list_close(List* l);
void lg_submitted(UINT n, ID3D12CommandList* const* cmds);
void lg_frame();

}  // namespace impl
}  // namespace simqvfr::mv12
