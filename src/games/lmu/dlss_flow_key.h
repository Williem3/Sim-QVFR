// [experiment] lmu_dlss_flow (engine/nvof_flow.h): NVIDIA's optical flow for the other cars' motion in DLSS's vectors,
// in place of the CPU's tracking of them (car_motion.h: hooks on ~7,000 per-draw calls a frame on track, about 0.5 ms
// of the render thread in a full field). Read where the cars' tracking is decided (adapter.cpp, mvr_probe.cpp) and
// where DLSS's run is made (adapter.cpp).
//   lmu_dlss_flow=1 hybrid (the reprojection, the flow where something moves on its own), 2 the flow alone (a
//     comparison); 0 off (the shipped default).
//   lmu_dlss_flow_keep_cars=1: the CPU's tracking kept beside the flow (an A/B of the two; the flow then only adds
//     what the tracking missed). 0: the flow takes the cars' place, the tracking isn't installed.
//   The flow's own tuning (adapter.cpp): lmu_dlss_flow_downscale (2), lmu_dlss_flow_perf (2 fast, 1 medium, 0 slow),
//     lmu_dlss_flow_grid (4), lmu_dlss_flow_hints (1), lmu_dlss_flow_near_cm (250), lmu_dlss_flow_threshold_x10 (15:
//     1.5 px), lmu_dlss_flow_max_cost (160; 255 no test).
#pragma once

#include <windows.h>

#include "../../engine/nvof_flow.h"

namespace lmu {

// 0 off, 1 hybrid, 2 the flow alone. 0 in a build without the Optical Flow SDK (the cars keep their tracking).
inline int dlss_flow_mode(const wchar_t* ini) {
    if (!ini || !simqvfr::flow::built_in())
        return 0;
    const int m = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"lmu_dlss_flow", 0, ini));
    return m < 0 ? 0 : m > 2 ? 2 : m;
}

// The flow takes the other cars' motion for DLSS: the CPU's tracking of them isn't needed for it. Night car lighting
// still installs it (its slots say which pixels are cars'), so with the lighting on the flow saves no CPU: it adds its
// own (~0.3 ms a frame measured) beside a tracking that runs anyway.
inline bool dlss_flow_replaces_cars(const wchar_t* ini) {
    return dlss_flow_mode(ini) > 0 && GetPrivateProfileIntW(L"experiment", L"lmu_dlss_flow_keep_cars", 0, ini) == 0;
}

}  // namespace lmu
