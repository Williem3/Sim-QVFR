// What other files use from slice_probe.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"

namespace simqvfr::mv12 {
namespace impl {

void probe_frame();

bool final_texture(const Geometry& g, const PlainRtv& target, PostPlan& plan, const char*& why);
void note_final(ID3D12PipelineState* pso, uint32_t roomSrv, const PlainRtv& target, const char* why);
// A kept-single pass's lineage for one room output (its mip 0): the room it read most like it, of its format first,
// then the most colour-like of one that copies into it (never itself). A draw's targets' mip isn't recorded: only an
// output of one mip.
void note_final_target(const PlainRtv& target);
ID3D12Resource* lineage_read(ID3D12Resource* output, ID3D12Resource* const* read, uint32_t n, bool draw);
void msaa_resolve_seen(const ListState& s, ID3D12Resource* ms, ID3D12Resource* out, const UINT (&groups)[3]);

}  // namespace impl
}  // namespace simqvfr::mv12
