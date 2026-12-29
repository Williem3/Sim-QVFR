// What other files use from live_consts_dispatch.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

void live_consts_gate(Run& r, ID3D12Resource* colour, D3D12_CPU_DESCRIPTOR_HANDLE rtv, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                      ID3D12Resource* vb, const mv::Geometry& g, const std::function<int(const char*)>& errors);
void live_dispatch_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors);
void live_whole_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors);
void live_copy_gate(Run& r, const mv::Geometry& g,
                    const std::function<int(const char*)>& errors);  // (live_copy_holds.cpp)
void focus_hold_gate(Run& r, const mv::Geometry& g);  // (focus_hold.cpp)
void live_ahead_gate(Run& r, const mv::Geometry& g,
                     const std::function<int(const char*)>& errors);  // (live_ahead.cpp)
void live_mirror_gate(Run& r, const mv::Geometry& g,
                      const std::function<int(const char*)>& errors);  // (live_mirror.cpp)
void focus_corners_gate(Run& r, const mv::Geometry& g,
                        const std::function<int(const char*)>& errors);  // (focus_corners.cpp)

}  // namespace mv12test
