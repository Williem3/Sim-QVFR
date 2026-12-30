// The D3D12 paced frame generator (engine.h) in the layer: whether a launch runs it, and its place in the calls to the
// runtime.
//
// PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include "layer/state.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

// The launch's engine, logged: this one only if the game's mod asks for it (SqvfrMod::framegen_paced_d3d12, appended to
// ABI 1 on 2026-12-29) and [experiment] framegen_engine_d3d12=paced (default core). Otherwise nothing of it is put in
// place and every call reaches the runtime as before.
bool selected(const wchar_t* ini, const games::GameAdapter* adapter);
// The runtime's calls answered by the engine for the sessions it runs, passed on for all others. Below everything else
// of the layer's. A session it can't run is layer/framegen.h's.
void wrap_dispatch(Dispatch& d, const LiveSettings& settings);
// Both, as xrCreateInstance does it: `d` left exactly as it was when the launch didn't select the engine.
bool wrap_if_selected(Dispatch& d, const wchar_t* ini, const games::GameAdapter* adapter, const LiveSettings& settings);
// The ini's framegen keys, live. Nothing without wrap_dispatch.
void live(const LiveSettings& settings);
// For the overlay, the menu, turbo: the engine has the session; its overlay line; the headset's refresh (0: not known).
bool has_session();
bool moves_pictures();  // framegen_paced_picture=paced: generated pictures (Picture Perfect offered), not copies
bool osd(double& realFps, double& totalFps, double& refreshMs);
double refresh_hz();
namespace trace {
// The frame trace for a D3D12 session the paced engine doesn't run (trace_wrap.cpp), above the engine's calls: only with
// [experiment] framegen_paced_d3d12_frame_trace not 0 at the launch; at 0 `d` is left as it is.
void wrap_trace_only(Dispatch& d, const wchar_t* ini);
}  // namespace trace

}  // namespace simqvfr::layer::framegen_paced_d3d12
