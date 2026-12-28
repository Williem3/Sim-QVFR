// What other files use from screen_reads_run.cpp.
#pragma once

#include "multiview/common.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// One run's switches: the live share (x and y alike), the focus views' home (false: slice 1 by focus culling's split
// at density 2; true: focus textures at density 3), the box centre (NDC, both eyes), ace_multiview_live_read_fix
// (fix) and _live_mask_fix (maskFix); with `masks` the screen mask rules on (the plain read at pos / size is then the
// mask rule's, the others the screen-read rule's).
struct ReadCase {
    double share = 1, density = 2;
    bool focusTextures = false, fix = true, maskFix = true, masks = false;
    // a wrapping sampler and the offset read's offset the other way (past the region's top and left edges, as ACE's
    // refraction with its wrap sampler)
    bool wrap = false;
    float centre[2] = {};
};
struct ReadRun {
    // focus pixels whose read (offset, phi, plain) isn't the texel the launch size's eye would show, packed into
    // the region; the eyes' pixels unlike the game's own read; pixels too near a texel edge to tell (left out)
    int wrong[3] = {-1, -1, -1}, eyesWrong = -1, outside = -1, errors = -1;
    int past = 0;    // reads that landed past the region at the launch layout's UV (the clamp's work)
    int across = 0;  // offset reads that landed in the other eye
    // the mip read (trilinear at LOD 1.5, its texture 1 inside the region at every mip, 0 outside): focus pixels not
    // 1; pixels whose read lands within a mip-2 texel of the region's edge (where a clamp at 2^lod instead of
    // 2^ceil(lod) reads outside); wrap: pixels the lower clamp changes (a wrap of the scaled UV would read elsewhere)
    int mipWrong = -1, mipEdge = 0, lowerTold = 0;
    uint32_t pixels = 0, edge = 0, liveW = 0, liveH = 0;
    bool liveOn = false, inTextures = false;
};
ReadRun screen_read_run(Run& r, const std::function<int(const char*)>& errors, const ReadCase& rc);
void screen_read_checks(Run& r, const std::function<int(const char*)>& errors);

}  // namespace mv12test
