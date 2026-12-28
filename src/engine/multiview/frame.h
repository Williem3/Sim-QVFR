// What other files use from frame.cpp.
#pragma once

#include "engine/multiview/common.h"

namespace simqvfr::mv12 {

extern LiveHold liveHoldNow;
bool focus_below(const Geometry& g);
void frame(const Geometry& given);

}  // namespace simqvfr::mv12
