// The queue probe's three phases. A: the "game" queue in the session binding, one thread draws into the runtime's
// images (the normal loop). B: our own high-priority queue in the binding; the game draws into plain textures on its
// queue, a presenter thread copies the newest finished one on our queue, an xrWaitFrame helper thread paces both; also
// with the runtime's frame loop paused, as the baseline. C: as B, the game at half the display rate.
#pragma once

#include "probe_gpu.h"
#include "probe_stats.h"
#include "probe_xr.h"

#include <atomic>
#include <string>
#include <vector>

namespace simqvfr::queue_probe {

struct Options {
    std::vector<double> loadsMs = {6, 11};
    double segmentSeconds = 6;
    double pausedSeconds = 3;
    std::string phases = "ABC";
};

// CPU times of the runtime calls and what was shown, over one segment.
struct DisplaySummary {
    size_t frames = 0, ended = 0, endFailed = 0, rendered = 0, repeated = 0, blank = 0;
    size_t gameFramesShown = 0, shownTwice = 0, wentBack = 0;  // C wants every game frame twice, none going back
    uint64_t missed = 0;
    double periodMs = 0;
    double waitP50 = 0, waitP90 = 0, beginP50 = 0, beginP90 = 0, acquireP50 = 0, acquireP90 = 0;
    double imageWaitP50 = 0, imageWaitP90 = 0, releaseP50 = 0, releaseP90 = 0, endP50 = 0, endP90 = 0;
    double pickWaitP90 = 0, copyGpuP50 = 0, copyStartP90 = 0;
    double marginP10 = 0;  // predicted display time - xrEndFrame's return, ms (0 without the time conversion)
    bool haveMargin = false;
};

struct Segment {
    std::string name;
    char phase = 'A';
    double loadMs = 0;
    uint32_t iterations = 0;
    bool paused = false;
    double startMs = 0, endMs = 0;
    WaitSummary game;
    DisplaySummary display;
};

struct PhaseResult {
    char phase = 'A';
    bool made = false, begun = false, abandoned = false;
    std::string createResult;
    uint64_t framesTried = 0, framesEnded = 0, beginsFailed = 0;
    std::vector<Segment> segments;
};

// iterations[i]: the compute load for options.loadsMs[i].
PhaseResult run_phase(char phase, Xr& xr, Gpu& gpu, const Options& options, const std::vector<uint32_t>& iterations);

// Set by Ctrl+C or closing the window: the phase ends its session the normal way.
std::atomic<bool>& cancelled();

// What the wearer should see in a phase, in plain words.
const char* what_to_see(char phase);

}  // namespace simqvfr::queue_probe
