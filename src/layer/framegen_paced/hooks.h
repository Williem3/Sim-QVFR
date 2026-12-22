// The paced frame generator ([experiment] framegen_engine; engine.h) in the layer: which engine a launch and a
// session run, and its place in the calls to the runtime.
//
// PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include "layer/state.h"

namespace simqvfr::layer::framegen_paced {

// The launch's engine, logged. Le Mans Ultimate and Assetto Corsa, the games its inputs were checked with: this one, or
// core (layer/framegen.h's) with [experiment] framegen_engine=core. Every other game (`info` null: none known): core,
// whatever the ini says, and nothing of this engine is put in place.
bool selected(const wchar_t* ini, const games::GameInfo* info);
// The runtime's calls answered by the engine for the sessions it runs, passed on for all others. Before any other
// wrapper: it is what everything above takes for the runtime. A session it can't run is layer/framegen.h's
// (experiment.framegen stays on for it, off for its own).
void wrap_dispatch(Dispatch& d, const LiveSettings& settings);
// The ini's framegen keys, live. Nothing without wrap_dispatch.
void live(const LiveSettings& settings);
// The overlay's line: the game's frames and the refreshes that showed something new, a second. False: no session of the
// engine, or nothing generated since the last call.
bool osd(double& realFps, double& totalFps, double& generatedGpuMs, double& refreshMs);
// The headset menu's frame generation section: the engine has the session, and the headset's refresh (0: not known yet).
bool has_session();
double refresh_hz();

}  // namespace simqvfr::layer::framegen_paced
