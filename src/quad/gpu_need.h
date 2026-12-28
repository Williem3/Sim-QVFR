// What the GPU must get done inside one frame budget for the game's frame to be on time: the game's own work per game
// frame plus the rest's (the runtime's compositor and encoder, other apps) per budget. The rest runs every display
// refresh whatever the game's rate, so its busy share times a late frame (two refreshes and more) counts it more than
// once. Over the budget, the GPU cannot hold the rate however fast the CPU is. Pure (quad/osd.cpp,
// quad/session_stint.h).
#pragma once

#include <algorithm>

namespace simqvfr {

// The game's own part of gpu_need_ms: its share of the GPU times the frame (-1: the share or the frame not known).
inline double gpu_need_game_ms(double busyPercent, double gamePercent, double frameMs) {
    if (busyPercent < 0 || gamePercent < 0 || frameMs <= 0)
        return -1;
    return std::min(gamePercent, busyPercent) / 100 * frameMs;
}

// From the whole GPU's busy share and the game's own (percent; -1 not known), the game's frame interval and its budget
// (ms). -1: the busy share or the frame not known.
inline double gpu_need_ms(double busyPercent, double gamePercent, double frameMs, double budgetMs) {
    if (busyPercent < 0 || frameMs <= 0)
        return -1;
    if (gamePercent < 0 || budgetMs <= 0)
        return busyPercent / 100 * frameMs;  // the game's share not known: the whole GPU's time per frame
    const double own = std::min(gamePercent, busyPercent);
    return own / 100 * frameMs + (busyPercent - own) / 100 * budgetMs;
}

}  // namespace simqvfr
