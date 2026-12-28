// The run's car tracking and car slots (qvfr_frame.h carTrack, carSlots) from its ini, as the adapter's start decides
// them; the probe's install asks for the dash digits' screen mark twins by the same rule (mvr_pass_live.h): only where
// the slots can feed DLSS's vectors (level 2) can the screens ever be watched.
#pragma once

#include <windows.h>

#include "../../engine/dlss_settings.h"
#include "../../engine/framegen_wanted.h"
#include "../../quad/car_lighting.h"
#include "dlss_flow_key.h"

namespace lmu {

struct CarSlotsRule {
    bool framegenVectors = false;  // frame generation's vectors wanted (engine/framegen_wanted.h)
    bool playerCars = false;       // the player's [dlss] car_vectors with DLSS or frame generation on, no optical flow
    bool carLight = false;         // night car lighting on at launch
    int track = 0, slots = 0;      // [experiment] lmu_car_track, lmu_car_vectors (diagnostics; 0: as the player's)
    int carSlots = 0;              // 0 none, 1 slots without DLSS's motion, 2 slots feeding DLSS's vectors
};

inline CarSlotsRule car_slots_rule(const wchar_t* ini) {
    CarSlotsRule r;
    if (!ini) return r;
    const simqvfr::DlssSettings player = simqvfr::read_dlss_settings(ini);
    r.framegenVectors = simqvfr::framegen_wanted(ini);
    r.playerCars = (player.on || r.framegenVectors) && player.carVectors && !dlss_flow_replaces_cars(ini);
    r.track = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"lmu_car_track", 0, ini));
    r.slots = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"lmu_car_vectors", 0, ini));
    r.carLight = simqvfr::read_car_lighting_for_run(ini).on;
    r.carSlots = r.slots > 0 ? r.slots : r.playerCars ? 2 : r.carLight ? 1 : 0;
    return r;
}

}  // namespace lmu
