// What other files use from msaa_census.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

void msaa_census_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors);
// A pipeline made at a released one's address, with the stages and census off: none of the released one's hashes.
void pipeline_entry_gate(Run& r);
// A compute pipeline stored in a pipeline library and loaded back as a stream (LoadPipeline): noted as a made one.
void library_compute_gate(Run& r);

}  // namespace mv12test
