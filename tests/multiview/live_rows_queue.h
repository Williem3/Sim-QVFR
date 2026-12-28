// What other files use from live_rows_queue.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

void live_rowadd_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors);
void live_divisor_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors);
void live_queue_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors);

}  // namespace mv12test
