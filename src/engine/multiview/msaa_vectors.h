// [experiment] framegen_msaa_vectors (live, 0 by default): frame generation's eye vectors under the game's MSAA, where
// no upscaler hands any (recon: framegen/ace-msaa-vectors). Game-agnostic: any game whose MSAA resolve mv12 recognises
// (dxil::MsaaResolveShape: an inverse view-projection of this frame and a view-projection of the frame before).
//   at the recognised resolve, on its list right after it: our pass copies its constant rows (its own root CBV
//     address) into the eye's slot of a buffer of ours, stamped with the frame, and our pass copies the eye's part of
//     the depth room it reads (mip 0) into a texture of ours (one per frame parity): what the game writes there after
//     its resolve can't reach the vectors;
//   at the frame's end (the layer's xrEndFrame, with the poses the frame was rendered with): one list of ours on the
//     session's queue, before the layer's own work, never a wait, made only when every list holding this frame's
//     copies was submitted on that queue once, before ours: per eye the proof (last frame's inverse x this frame's
//     previous = the identity), the vectors by the camera from our depth copy, the head's own motion for the cockpit
//     (nearer than a set distance) and for every pixel of an unproven frame (the warp takes it out: those pixels shown
//     as drawn), into the frame generator's eye ring. Handed only after kMvvStreak proofs in a row read back.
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
// A dispatch just recorded that is a recognised MSAA resolve: its rows and its depth copied after it, in its list.
void mvv_resolve(List* l, ListState& s);
// The game's ExecuteCommandLists, once the call returned (executeHook): the lists holding this frame's copies counted
// as submitted on `q`.
void mvv_submitted(const void* q, UINT n, ID3D12CommandList* const* cmds);
// A room texture released (erase_room): the logs' depth room forgotten; our copies go by the room's generation.
void mvv_room_released(const void* r);
// ([experiment] ace_object_motion_log) Our rows buffer of the resolve and the inverse block's first row, only if a
// resolve of frame `stamp` wrote it on this device; else null (the distance not known).
ComPtr<ID3D12Resource> mvv_rows_for_log(int& inverseRow, uint32_t stamp);
// An old device's objects let go once their fence passed, also while the key is off (no lock held).
void mvv_sweep_old();

}  // namespace impl
}  // namespace simqvfr::mv12
