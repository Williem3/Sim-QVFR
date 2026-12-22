// What other files use from frame_checks.cpp.
#pragma once

#include "engine/multiview/common.h"

namespace simqvfr::mv12 {

void post_frame();
std::string vram_footprint();
void vram_frame();
void focus_home_frame(const Geometry& g);

}  // namespace simqvfr::mv12
