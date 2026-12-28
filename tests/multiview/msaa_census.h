// What other files use from msaa_census.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

void msaa_census_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors);

}  // namespace mv12test
