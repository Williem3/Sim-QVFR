// NVIDIA's optical flow for the other cars' motion in DLSS's vectors (engine/nvof_flow.h, engine/flow_cars.h), in place
// of the CPU's tracking of them (car_motion.h: hooks on ~7,000 per-draw calls a frame on track, about 0.5 ms of the
// render thread in a full field). Read where the cars' tracking is decided (adapter.cpp, mvr_probe.cpp) and where
// DLSS's run is made (adapter.cpp).
//   The player's [dlss] car_motion=flow (the launcher's DLSS card, "Cars' motion from": Optical flow): hybrid.
//   Tests: [experiment] lmu_dlss_flow=1 hybrid (the reprojection, the flow where something moves on its own), 2 the
//     flow alone (a comparison); lmu_dlss_flow_keep_cars=1: the CPU's tracking kept beside the flow (an A/B of the
//     two; the flow then only adds what the tracking missed, and Game Lighting Enhancement stays).
//   The flow's own tuning (adapter.cpp): lmu_dlss_flow_downscale (2), lmu_dlss_flow_perf (2 fast, 1 medium, 0 slow),
//     lmu_dlss_flow_grid (4), lmu_dlss_flow_hints (1), lmu_dlss_flow_near_cm (250), lmu_dlss_flow_threshold_x10 (15:
//     1.5 px), lmu_dlss_flow_max_cost (160; 255 no test).
//   lmu_dlss_flow_diag=1 (log only): what NvOFExecute's CPU time is, 900-frame blocks with and without a Flush first
//     (engine/nvof_flow.h Config::diag).
#pragma once

#include <windows.h>

#include "../../engine/flow_cars.h"
#include "../../engine/nvof_flow.h"

namespace lmu {

// 0 off, 1 hybrid, 2 the flow alone. 0 in a build without the Optical Flow SDK (the cars keep their tracking).
inline int dlss_flow_mode(const wchar_t* ini) { return simqvfr::flow::built_in() ? simqvfr::dlss_flow_run_mode(ini) : 0; }

// The flow takes the other cars' motion for DLSS: the CPU's tracking of them isn't installed, and Game Lighting
// Enhancement, which needs it, is off for the run (engine/flow_cars.h).
inline bool dlss_flow_replaces_cars(const wchar_t* ini) {
    return simqvfr::flow::built_in() && simqvfr::dlss_flow_takes_cars(ini);
}

// Frame generation's extrapolation asks for the eyes' vectors ([experiment] framegen=1 with framegen_mode=extrapolate,
// layer/framegen.h): with DLSS off too, so the other cars' motion (the player's [dlss] car_vectors) goes into them as
// it would into DLSS's. Without it every car is warped as if it stood still beside the track (the framegen5 run's
// doubled cars).
inline bool framegen_wants_vectors(const wchar_t* ini) {
    if (!ini || GetPrivateProfileIntW(L"experiment", L"framegen", 0, ini) == 0)
        return false;
    wchar_t mode[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_mode", L"extrapolate", mode, 32, ini);
    return _wcsicmp(mode, L"copy") != 0;
}

}  // namespace lmu
