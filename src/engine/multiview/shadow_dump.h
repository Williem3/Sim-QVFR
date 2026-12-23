// What other files use from shadow_dump.cpp ([experiment] ace_multiview_shadow_dump).
#pragma once

#include "engine/multiview/common.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::atomic<bool> shadowDumpOn;
// A texture a mask producer's focus redraw writes (0: its mask room), reads at t0 (1: the depth) or reads at the
// eye-atlas UV unmapped (2: the normals).
void shadow_dump_note(int kind, ID3D12Resource* r);
// Each frame: the dump due (10 s after the launch size's focus views, 3 s after the eyes stand live below 90%).
void shadow_dump_frame(const Geometry& g);

}  // namespace impl
}  // namespace simqvfr::mv12
