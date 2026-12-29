// [experiment] ace_msaa_vectors_log (live, 0 by default): a recorder for frame generation's vectors under the game's
// MSAA (recon: framegen/ace-msaa-vectors). Numbers in the log only, bounded, never a wait on the game's threads; off it
// costs one relaxed load at each call below.
//   at each recognised MSAA resolve dispatch: its constant buffer's rows (the viewport, the inverse and previous
//     view-projection blocks) copied by a pass of ours into a read-back ring, 30 frames an eye, read once their stamp is
//     there; the states of the multisampled depth's and the depth room's slice 1 there (which list left them); why the
//     game's resolve isn't made again for the focus views (the skip for focus textures included);
//   at each refused MSAA depth fill: its reason, the carried state's own reason, which list left which state, counted;
//   the R16G16_UNORM rooms (fmt 35): each pipeline that binds one as a render target, an SRV or a UAV, named once.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;
extern std::atomic<bool> msaaVectorsLogOn;
inline bool mvl_on() {
    return msaaVectorsLogOn.load(std::memory_order_relaxed);
}
// A dispatch just recorded (census.cpp, before msaa_again): when it is a recognised MSAA resolve.
void mvl_resolve(List* l, ListState& s);
// The MSAA depth fill refused for `why` (mask_producers.cpp): the depth room `room` and the multisampled depth.
void mvl_fill_refused(List* l, const ListState& s, ID3D12Resource* room, ID3D12Resource* msDepth, const char* why);
// A room bound by the list's pipeline: `kind` 0 a render target, 1 an SRV, 2 a UAV (draw_binds.cpp, post_prepare.cpp).
void mvl_room_bound(const ListState& s, ID3D12Resource* room, int kind);

}  // namespace impl
}  // namespace simqvfr::mv12
