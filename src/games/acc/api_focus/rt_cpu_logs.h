// ACC's API route: the render-thread CPU logs (A/B, rounds 4 and 5, windows) and their test facts.
// What the rest of the route (src/games/acc/api_focus/) uses from rt_cpu_logs.cpp.
#pragma once

#include <windows.h>

#include <string>
#include <cstdint>

#include "games/acc/rt_cpu.h"
#include "games/acc/api_focus/common.h"

namespace acc {

// [experiment] acc_rt_ab: the ended frame into its phase's totals (frames without a gate or a census, the first 30 after
// a switch left out), then the next frame's phase: at a switch the phase just ended logged and the headset told.
struct RtAbTotals {
    uint64_t frames = 0;
    double wallMs = 0, cpuMs = 0;
};

extern RtAbTotals rtAbTotals[3];

// Round 5's per-phase totals (acc_rt_ab=3): counted frames, the game's draws and MVR draws, hooks CPU, frame time and
// the load buckets; the window's load buckets (every frame without a gate, a census, an exact compare or a picture)
struct Rt5Totals {
    uint64_t frames = 0, draws = 0, mvrDraws = 0;
    double hooksMs = 0, wallMs = 0;
    rt::LoadBuckets buckets;
};

extern Rt5Totals rt5Totals[3];
extern rt::LoadBuckets rtWindowBuckets;
void rt_ab_switch(int phase);
void rt_frame_end();
rt::Round5TestFacts rt5_test_facts(bool full);
void rt5_test_log(const rt::Round5TestFacts& f, const char* when);
void rt_round4_log(double n);

void log_long(const std::string& s);  // below: a line past the log's 2048 bytes written as several

void rt_round5_log(double n);
void rt_window_log(double n);

}  // namespace acc
