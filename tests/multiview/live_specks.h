// What other files use from live_specks.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

void live_resolve_clear_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors);

}  // namespace mv12test
