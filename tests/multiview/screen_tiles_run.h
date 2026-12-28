// What other files use from screen_tiles_run.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// One run's switches: the live share (and the share stepped down from first, 0: none), the focus views' home (false:
// slice 1 by focus culling's split, at a density the eye holds; true: focus textures past it) and density, the box
// centre (NDC, both eyes), ace_multiview_live_tile_fix and _live_tile_wipe.
struct TileCase {
    double share = 1, from = 0, density = 2;
    bool focusTextures = false, fix = true, wipe = false;
    bool floatForm = false;  // the material's float form, one draw an eye (a per-eye twin); else stereo, integer
    // the writer's list recorded before the frame() that may publish a resize, the material's after it (a resize's
    // mixed frame: the line "live share: ..." told)
    bool split = false;
    float centre[2] = {};
};
struct TileRun {
    int focusWrong = -1, eyesWrong = -1, leftoverReads = -1, emptyReads = -1, errors = -1;
    uint32_t pixels = 0, liveW = 0, liveH = 0;
    int outside = 0, outsideBad = 0;  // focus pixels mapped past the eye's edge, and those that read no live entry
    bool liveOn = false;
    bool inTextures = false;  // the focus views measured in a focus texture (else slice 1)
};
TileRun screen_tile_run(Run& r, const std::function<int(const char*)>& errors, const TileCase& tc);
void screen_tile_checks(Run& r, const std::function<int(const char*)>& errors);

}  // namespace mv12test
