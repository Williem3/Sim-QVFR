// NVIDIA's optical flow in place of the car tracking (engine/nvof_flow.h): the run's decision, made at launch from the
// ini by everyone who needs it (the LMU adapter and its probe, which install the tracking or not; the layer, which
// turns Game Lighting Enhancement off for the run and says so; the headset menu, which greys its switch).
//
// The flow is there to save the CPU's tracking of the other cars (hooks on every car draw). Game Lighting Enhancement
// ([quad] car_light) needs that tracking too (its slots say which pixels are cars'), so with both the flow would save
// nothing. The flow wins: while it takes the cars' motion, the lighting is off for the run and the tracking isn't
// installed. The player's car_light stays as saved, so choosing the tracking again brings the lighting back at the
// next launch.
#pragma once

#include <windows.h>

#include "../quad/car_lighting.h"
#include "dlss_settings.h"

namespace simqvfr {

// Frame generation by extrapolation: the eyes' vectors are drawn for it, with DLSS or without.
inline bool framegen_draws_vectors(const wchar_t* ini) {
    if (!ini || GetPrivateProfileIntW(L"experiment", L"framegen", 0, ini) == 0)
        return false;
    wchar_t mode[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_mode", L"extrapolate", mode, 32, ini);
    return _wcsicmp(mode, L"copy") != 0;
}

// The flow's mode for this run: 0 off, 1 hybrid (the reprojection, the flow where something moves on its own), 2 the
// flow alone (a comparison). The player's [dlss] car_motion=flow gives 1 (dlss_flow_chosen); LMU's [experiment]
// lmu_dlss_flow=1/2 (a test, with DLSS on) overrides it. 0 in a build without the Optical Flow SDK. Never for frame
// generation's vectors alone (DLSS off): it copies pixels along them, and the flow's blocks that missed flickered
// (the framegen9 run: cars ahead, fences in the road).
inline int dlss_flow_run_mode(const wchar_t* ini) {
    if (!ini || !kOpticalFlowBuilt)
        return 0;
    const DlssSettings player = read_dlss_settings(ini);
    const int test = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"lmu_dlss_flow", 0, ini));
    if (test > 0)
        return player.on ? (test > 2 ? 2 : test) : 0;
    return dlss_flow_chosen(player) ? 1 : 0;
}

// The flow takes the other cars' motion: the tracking isn't installed and Game Lighting Enhancement is off for the run.
// [experiment] lmu_dlss_flow_keep_cars=1 (an A/B of the two) keeps the tracking, and with it the lighting.
inline bool dlss_flow_takes_cars(const wchar_t* ini) {
    return dlss_flow_run_mode(ini) > 0 &&
           GetPrivateProfileIntW(L"experiment", L"lmu_dlss_flow_keep_cars", 0, ini) == 0;
}

// Game Lighting Enhancement as this run has it: the saved values, off while the flow takes the cars' motion.
inline CarLighting read_car_lighting_for_run(const wchar_t* ini) {
    CarLighting c = read_car_lighting(ini);
    if (c.on && dlss_flow_takes_cars(ini))
        c.on = false;
    return c;
}

}  // namespace simqvfr
