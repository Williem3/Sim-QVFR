// Lower periphery texture detail's live value, for the layer (no D3D12 headers): the D3D12 multi-view service's setter
// (d3d12_multiview.h set_periphery_mip, Options::peripheryMip).
#pragma once

namespace simqvfr::mv12 {

// The mip levels the eyes' implicit-LOD samples go down by from the next frame on (0: the game's detail). Logged on a
// change ("d3d12 multiview: periphery texture detail: ...").
void set_periphery_mip(float eyeLevels);

}  // namespace simqvfr::mv12
