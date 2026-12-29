// What other files use from sky_eye_run.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

void sky_eye_run_checks(Run& r, const std::function<int(const char*)>& errors);

}  // namespace mv12test
