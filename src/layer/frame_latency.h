// Frame latency on the layer's paths (the full rate, frame generation's Automatic and fixed 2x), logged every 15 s per
// mode as "latency (bridge off) <mode>: push ...; real ...; generated ..." (the label kept as it was, so
// tools/framegen_series.py reads old and new logs alike). Times are ours (xr_clock::qpc_ns), display times the
// runtime's; nothing is recorded while the runtime's clock is unknown.
#pragma once

#include <cstdint>

#include "xr.h"

namespace simqvfr::layer {

// One definition on every path: a frame's latency is the display time of the slot that shows it
// less its start, the game's xrBeginFrame returned (its content time); a pushed or generated slot less its push.
// A frame the game renders and the runtime shows as it is: the display time its xrWaitFrame gave (every wait the game
// gets the runtime's state from, 2x's included), recorded at its xrBeginFrame (frame_latency_began). `extraNs` adds
// known display-pipeline delay (e.g. +1 refresh in Picture Perfect bidirectional interpolation, where the real slot
// presents N-0.5 instead of N).
void frame_latency_waited(XrTime display, bool twoX, int64_t extraNs = 0);
// The game's xrBeginFrame returned at `beganNs` (xr_clock::qpc_ns): the frame waited for recorded as Real.
void frame_latency_began(int64_t beganNs);
// A slot the layer's 2x generated from the kept frame: its display less that frame's start, its raw age (no credit
// for the push: a generated slot carries no input newer than the frame it is made from); the push recorded beside it.
void frame_latency_generated(XrTime display, int64_t contentStartNs, int64_t pushNs);
// The session's end: the last window logged, however short.
void frame_latency_end();

}  // namespace simqvfr::layer
