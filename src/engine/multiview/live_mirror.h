// What other files use from live_mirror.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

// [experiment] ace_multiview_live_mirror_fix (live, 1 by default).
extern std::atomic<bool> liveMirrorFix;
// While live, the game's whole copy of a submitted swapchain image into a texture of that size (its desktop mirror)
// replaced in `l` by our pass: the live region stretched over the whole. True: done (the game's copy not issued);
// false: the game's copy goes as given (each reason said once).
bool live_mirror_copy(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                      const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box);

}  // namespace impl
}  // namespace simqvfr::mv12
