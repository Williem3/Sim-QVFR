// What other files use from screen_reads_run.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// One run's switches: the live share (x and y alike), the focus views' home (false: slice 1 by focus culling's split
// at density 2; true: focus textures at density 3), the box centre (NDC, both eyes), ace_multiview_live_mask_fix.
struct ReadCase {
    double share = 1, density = 2;
    bool focusTextures = false, fix = true;
    float centre[2] = {};
};
struct ReadRun {
    // focus pixels whose read (offset, phi, plain) isn't the texel the launch size's eye would show, packed into
    // the region; the eyes' pixels unlike the game's own read; pixels too near a texel edge to tell (left out)
    int wrong[3] = {-1, -1, -1}, eyesWrong = -1, outside = -1, errors = -1;
    int past = 0;    // reads that landed past the region at the launch layout's UV (the clamp's work)
    int across = 0;  // offset reads that landed in the other eye
    uint32_t pixels = 0, edge = 0, liveW = 0, liveH = 0;
    bool liveOn = false, inTextures = false;
};
ReadRun screen_read_run(Run& r, const std::function<int(const char*)>& errors, const ReadCase& rc);
void screen_read_checks(Run& r, const std::function<int(const char*)>& errors);

}  // namespace mv12test
