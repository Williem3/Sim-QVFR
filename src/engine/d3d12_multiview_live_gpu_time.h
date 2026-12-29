// [experiment] ace_multiview_live_gpu_time (0 by default, read at launch; a diagnostic): the GPU time of the live eyes'
// own work in the game's direct lists, logged once a second (engine/multiview/live_gpu_time.cpp). Nothing is recorded
// while it is off.
#pragma once

#include <cstdint>

namespace simqvfr::mv12 {

void set_live_gpu_time(bool on);  // (at the start: the key; the lists recorded from then on)

// What was read so far (the tests).
struct LiveGpuTimeCounts {
    uint64_t pairsRead = 0, notReady = 0, listsRead = 0, lines = 0, full = 0;
};
LiveGpuTimeCounts live_gpu_time_counts();

}  // namespace simqvfr::mv12
