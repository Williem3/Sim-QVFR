// [experiment] ace_object_motion_log (live, 0 by default): a recorder of the game's per-draw object blocks (ACE's
// root 2: world, prevWorld, id, bounds; logic_object_motion.h), numbers only (recon: ace/object-motion). Every 10 s two
// consecutive frames: at each draw whose root parameter 2 is a CBV in an upload buffer the core follows (live eyes on),
// one CopyBufferRegion of its 192 bytes into a read-back buffer of ours, in the game's list; our fence signalled at
// each of the two frames' ends; read once it passed (never waited for), then the layout, prevWorld, space and the
// moving groups logged. Off: the draw hook's one relaxed load, nothing else.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;
extern std::atomic<uint32_t> objArmed;
// A DrawIndexedInstanced just recorded (draws.cpp): its block copied on a sampled frame.
void obj_draw(List* l, ListState& s, UINT indices, UINT instances);
inline void obj_draw_hook(List* l, ListState& s, UINT indices, UINT instances) {
    if (objArmed.load(std::memory_order_relaxed)) obj_draw(l, s, indices, instances);
}
// An ExecuteIndirect just recorded: counted on a sampled frame (its objects aren't read).
void obj_indirect();
inline void obj_indirect_hook() {
    if (objArmed.load(std::memory_order_relaxed)) obj_indirect();
}

}  // namespace impl
}  // namespace simqvfr::mv12
