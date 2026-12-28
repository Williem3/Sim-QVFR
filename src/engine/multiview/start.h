// What other files use from start.cpp.
#pragma once

#include "engine/multiview/common.h"

namespace simqvfr::mv12 {

extern std::atomic<bool> focusUpscaleKey, focusJitterKey, focusMipKey;  // (focus quality's keys: below)

namespace impl {

void aa_reset_for(ID3D12Device* d);  // (focus_aa's section, below)

}  // namespace impl
void log_rects();
extern DoublingMode mode;
void doubling_frame();
extern CoverageGate gate;
extern std::atomic<bool> focusOn;
void gate_frame();
void census_frame(uint64_t n);
void log_hook_times();
// Screen tiles (twin_shaders): the pixel shaders with lookups rewritten and their lookups, those with some left.
void tile_counts(uint64_t& shaders, uint64_t& lookups, uint64_t& shadersLeft, uint64_t& lookupsLeft, uint64_t& strays);

}  // namespace simqvfr::mv12
