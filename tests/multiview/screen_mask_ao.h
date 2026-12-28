// What other files use from screen_mask_ao.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

void ao_dispatch_checks(Run& r, const std::function<int(const char*)>& errors);
void screen_mask_checks(Run& r, const std::function<int(const char*)>& errors);

}  // namespace mv12test
