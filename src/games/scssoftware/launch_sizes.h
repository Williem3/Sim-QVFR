// The SCS games' QVFR sizes at launch (adapter.cpp): the corner (the periphery), the focus box and its density, from
// the keys the launcher writes and the headset menu edits ([experiment] periphery_scale, focus_percent,
// focus_height_percent, focus_density, eye_scale), as the menu's live sizes read them (layer views4_sizes) and fitted by
// the same rule (quad/corner_fit.h). Before, the launch read only scs_corner / scs_focus and fell back to the game's
// defaults, so the launcher's sizes took effect only once the headset menu was opened.
// [experiment] scs_corner and scs_focus, when present, still set the launch's sizes as before (the test keys).
#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>

#include "../../quad/corner_fit.h"
#include "../../quad/qvfr_settings.h"

namespace scs {

struct LaunchSizes {
    int corner = 0;              // percent of the eye each way; 0: the corner path off
    int focusX = 0, focusY = 0;  // the box, percent of the eye; 0: no focus view
    int density = 100;           // the focus view's, percent of native
    bool fitted = false;         // from the launcher's keys through corner_fit: the menu's sizes to hand to the corner
    bool raised = false;         // periphery asked below the corner's floor (kCornerMinPeriphery)
    const char* cornerFrom = "";  // for the log: where the corner came from
    const char* focusFrom = "";   // and the box
};

// The game's fresh-install sizes (GameInfo::Defaults, percent; 0: none) for an ini without the launcher's keys.
struct LaunchDefaults {
    int corner = 40, focus = 25, density = 150;
};

inline LaunchSizes launch_sizes(const wchar_t* ini, const LaunchDefaults& d) {
    using simqvfr::ini_raw;
    LaunchSizes s;
    constexpr int kMissing = -1;
    const int scsCorner = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"scs_corner", kMissing, ini));
    const int scsFocus = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"scs_focus", kMissing, ini));
    if (scsCorner != kMissing) {  // the test key, as before: taken as written (1..99), anything else turns the path off
        s.corner = scsCorner > 0 && scsCorner < 100 ? scsCorner : 0;
        s.cornerFrom = "scs_corner";
        if (!s.corner)
            return s;
        s.focusX = scsFocus != kMissing ? scsFocus : (d.focus > 0 ? d.focus : 30);
        if (s.focusX < 0 || s.focusX + s.corner > 100)
            s.focusX = s.corner <= 90 ? std::min(30, 100 - s.corner) : 0;
        s.focusY = s.focusX;
        s.focusFrom = scsFocus != kMissing ? "scs_focus" : "the game's default";
        return s;
    }
    // The menu's sizes (views4_sizes): periphery_scale, else eye_scale; the density focus_density, else eye_scale over
    // the box. Neither key: the game's defaults.
    const int periphery = ini_raw(ini, simqvfr::kPeripheryScale, 0);
    const int eyeScale = ini_raw(ini, simqvfr::kEyeScale, 0);
    int asked;
    if (periphery > 0) {
        asked = simqvfr::kPeripheryScale.clamp(periphery);
        s.cornerFrom = "periphery_scale";
    } else if (eyeScale > 0) {
        asked = simqvfr::kEyeScale.clamp(eyeScale);
        s.cornerFrom = "eye_scale";
    } else {
        asked = d.corner > 0 ? d.corner : 70;
        s.cornerFrom = "the game's default";
    }
    int focusX = 0, focusY = 0, density = 100;
    if (scsFocus != kMissing) {  // the test key for the box: its old square box at the targets' density
        focusX = focusY = std::max(0, scsFocus);
        s.focusFrom = "scs_focus";
    } else {
        const int fx = ini_raw(ini, simqvfr::kFocusPercent, 0);
        focusX = fx > 0 ? simqvfr::kFocusPercent.clamp(fx) : (d.focus > 0 ? d.focus : 30);
        const int fy = ini_raw(ini, simqvfr::kFocusHeightPercent, 0);
        focusY = fy > 0 ? simqvfr::kFocusHeightPercent.clamp(fy) : focusX;
        const int dens = ini_raw(ini, simqvfr::kFocusDensity, 0);
        if (dens > 0)
            density = simqvfr::kFocusDensity.clamp(dens);
        else if (eyeScale > 0)  // unset: eye_scale over the box (equal quarters), as views4_sizes
            density = static_cast<int>(std::lround(simqvfr::kEyeScale.clamp(eyeScale) * 100.0 / focusX));
        else
            density = d.density > 0 ? d.density : 100;
        s.focusFrom = fx > 0 ? "focus_percent" : "the game's default";
    }
    const simqvfr::CornerFit fit = simqvfr::corner_fit(asked, focusX, focusY, density);
    s.corner = fit.periphery;
    s.focusX = fit.focusX;
    s.focusY = fit.focusY;
    s.density = static_cast<int>(std::lround(fit.density * 100));
    s.raised = fit.peripheryRaised;
    s.fitted = scsFocus == kMissing;
    return s;
}

}  // namespace scs
