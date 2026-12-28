// [experiment] ace_multiview_live_tile_wipe (tile_wipe.cpp): while live, the entries of a screen-tile list outside the
// live grid set to 0 after each eye dispatch of its writer, so a focus view that reads a leftover shows it.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<bool> liveTileWipe;
// After the game's dispatch of x by y groups, cut to lx by ly for the live region: a tile list's writer gets its
// entries of the launch grid outside the live one set to 0 (its own root signature and bindings, our shader).
void live_tile_wipe(List* l, ListState& s, UINT x, UINT y, UINT lx, UINT ly);

}  // namespace impl
}  // namespace simqvfr::mv12
