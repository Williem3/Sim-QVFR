// What other files use from post_prepare.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"

namespace simqvfr::mv12 {
namespace impl {


// Focus textures: the ones a pass made again reads, moved in this list to a pixel shader read (kCompRest again at its
// close).
inline void comp_reads_ready(List* l, ListState& s, const PostPlan& plan) {
    for (uint32_t i = 0; i < plan.nCompReads; ++i)
        comp_need(l, s, *plan.compReads[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

}  // namespace impl
}  // namespace simqvfr::mv12
