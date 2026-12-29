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
//     resolve) and its state on that queue exact: the queue's book of what the game's submitted lists left (every
//     game submission ordered with ours while the key is on), looked at again under the queue's submission lock
//     right before ours goes, so no game list moves it between.
//   the jitter's change between the frames taken out of the camera's vectors only when the matrices carry it (read
//     from them each frame and matched against the drawn jitter), else they are left as they are.
// Nothing at all with frame generation off (the mod's opt-in: Options::framegen).
// Focus views: none handed (their rows aren't the resolve's): the paced warp moves them by the eye's vectors.
// A limit: a camera switch that moves less than framegen_msaa_vectors_cut_cm and turns less than _cut_deg, where the
// game chains its previous block across the switch (its previous is the old camera's frame), passes the proof and the
// cut check: that one frame's vectors are the move between the two cameras (one generated frame may smear).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;
extern std::atomic<bool> msaaVectorsOn;
inline bool mvv_on() {
    return msaaVectorsOn.load(std::memory_order_relaxed) && opts.framegen;
}
// The game's submissions ordered with ours (executeHook takes the queue's submission lock while this holds, or while
// one of ours is between its check and its submission); mvvUnordered: game submissions in flight without it. Both
// read sequentially consistent: a submission that missed the key going on is always seen in flight.
extern std::atomic<int> mvvUnordered, mvvSubmitting;
extern std::atomic<bool> mvvNoOrderForTests;
inline bool mvv_orders_submits() {
    if (mvvNoOrderForTests.load(std::memory_order_relaxed)) return false;
    return (msaaVectorsOn.load() && opts.framegen) || mvvSubmitting.load() > 0;
}
// Every dispatch just recorded (census.cpp): a known write of the depth room after this frame's resolve, or one whose
// writes aren't all known (each shader named once with its groups and its place against the resolve).
void mvv_dispatch_after(List* l, const ListState& s, const UINT (&groups)[3]);
// A dispatch just recorded that is a recognised MSAA resolve: its rows copied.
void mvv_resolve(List* l, ListState& s);
// A copy, clear, resolve or render-target binding that writes (or may write) `r` (the hooks): the depth room written
// after this frame's resolve refuses the frame.
void mvv_wrote_body(const void* r, List* l, const char* what);
inline void mvv_wrote(const void* r, List* l, const char* what) {
    if (mvv_on() && r) mvv_wrote_body(r, l, what);
}
// A list submitted on `q` that the core doesn't follow cleared that queue's book (deferred_capture.cpp): counted,
// the first ones named. (under closedLock)
void mvv_book_cleared(const void* q, const void* list);
// An old device's objects let go once their fence passed, also while the key is off (no lock held).
void mvv_sweep_old();
// An aliasing barrier (barrierHook): one naming the depth room (or any, with no resource) after the resolve.
void mvv_aliasing(const D3D12_RESOURCE_BARRIER& b);

}  // namespace impl
}  // namespace simqvfr::mv12
