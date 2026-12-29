// [experiment] framegen_msaa_vectors (live, 0 by default): frame generation's eye vectors under the game's MSAA, where
// no upscaler hands any (recon: framegen/ace-msaa-vectors). Game-agnostic: any game whose MSAA resolve mv12 recognises
// (dxil::MsaaResolveShape: an inverse view-projection of this frame and a view-projection of the frame before).
//   at the recognised resolve, on its list: our pass copies its constant rows (its own root CBV address) into the eye's
//     slot of a buffer of ours, stamped with the frame; the depth room it reads noted;
//   at the frame's end (the layer's xrEndFrame, with the poses the frame was rendered with): one list of ours on the
//     session's queue, before the layer's own work, never a wait: per eye the proof (last frame's inverse x this
//     frame's previous = the identity), the vectors by the camera from the depth room's mip 0, the head's own motion
//     for the cockpit (nearer than a set distance) and for every pixel of an unproven frame (the warp takes it out:
//     those pixels shown as drawn), into the frame generator's eye ring. Handed only after kMvvStreak proofs in a row
//     read back; the depth read only when its last writer was this frame's chain (no write or aliasing after the
//     resolve) and its state on that queue exact.
// Focus views: none handed (their rows aren't the resolve's): the paced warp moves them by the eye's vectors.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;
extern std::atomic<bool> msaaVectorsOn;
inline bool mvv_on() {
    return msaaVectorsOn.load(std::memory_order_relaxed);
}
// Every dispatch just recorded (census.cpp): a known write of the depth room after this frame's resolve.
void mvv_dispatch_after(const ListState& s);
// A dispatch just recorded that is a recognised MSAA resolve: its rows copied.
void mvv_resolve(List* l, ListState& s);
// A copy, clear, resolve or render-target binding that writes (or may write) `r` (the hooks): the depth room written
// after this frame's resolve refuses the frame.
void mvv_wrote_body(const void* r);
inline void mvv_wrote(const void* r) {
    if (mvv_on() && r) mvv_wrote_body(r);
}
// An aliasing barrier (barrierHook): one naming the depth room (or any, with no resource) after the resolve.
void mvv_aliasing(const D3D12_RESOURCE_BARRIER& b);

}  // namespace impl
}  // namespace simqvfr::mv12
