// What other files use from live_eyes_dlaa_quality.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

void live_eyes_gate(Run& r, ID3D12Resource* colour, const mv::Geometry& g, const std::function<void()>& stereoPass,
                    const std::function<int(const char*)>& errors);
void live_dlaa_gate(Run& r, ID3D12Resource* colour, const mv::Geometry& g, const std::function<void()>& stereoPass,
                    const std::function<int(const char*)>& errors);
void live_quality_gate(Run& r, ID3D12Resource* colour, const mv::Geometry& g, const std::function<void()>& stereoPass,
                       const std::function<int(const char*)>& errors);

}  // namespace mv12test
