// Offline check of the SCS games' sizes at launch (games/scssoftware/launch_sizes.h): the launcher's keys
// (periphery_scale and the focus box) set the corner from the first frame, fitted as the headset menu fits them
// (quad/corner_fit.h); [experiment] scs_corner / scs_focus still override as before; an ini with neither takes the
// game's defaults. (The bug: the launch read only scs_corner, so ATS/ETS2 ran the game's 40% until the menu was opened.)
#include <cstdio>
#include <string>

#include <windows.h>

#include "games/scssoftware/launch_sizes.h"
#include "test_util.h"

namespace {

const std::wstring kIni = temp_path(L"sim-qvfr-scs-launch-sizes-test.ini");
const scs::LaunchDefaults kGame{40, 25, 150};  // ATS's and ETS2's fresh-install sizes

void fresh() { DeleteFileW(kIni.c_str()); }

void put(const wchar_t* section, const wchar_t* key, const wchar_t* value) {
    WritePrivateProfileStringW(section, key, value, kIni.c_str());
}

scs::LaunchSizes sizes() { return scs::launch_sizes(kIni.c_str(), kGame); }

bool from(const scs::LaunchSizes& s, const char* key) { return std::string(s.cornerFrom) == key; }

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // the launcher's outer 25% (the run that drew 40%): 25% from launch, the box and density as the menu has them
        fresh();
        put(L"experiment", L"periphery_scale", L"25");
        put(L"experiment", L"eye_scale", L"25");
        put(L"experiment", L"focus_percent", L"25");
        put(L"experiment", L"focus_height_percent", L"25");
        put(L"experiment", L"focus_density", L"150");
        const scs::LaunchSizes s = sizes();
        check(s.corner == 25 && from(s, "periphery_scale"), "periphery_scale=25: the corner 25% at launch");
        check(s.focusX == 25 && s.focusY == 25 && s.density == 150 && s.fitted, "the box 25x25 at 150%, for the menu's path");
        check(!s.raised, "25% not raised");
    }
    {  // the launch and the menu fit alike: a box and density that leave less room than asked
        fresh();
        put(L"experiment", L"periphery_scale", L"80");
        put(L"experiment", L"focus_percent", L"40");
        put(L"experiment", L"focus_height_percent", L"35");
        put(L"experiment", L"focus_density", L"140");
        const scs::LaunchSizes s = sizes();
        const simqvfr::CornerFit fit = simqvfr::corner_fit(80, 40, 35, 140);
        check(s.corner == fit.periphery && s.corner == 44, "80% asked beside a 40% box at 140%: held to the room (44%)");
        check(s.focusX == 40 && s.focusY == 35 && s.density == 140, "the box and density as asked");
    }
    {  // below the floor: raised as the menu raises it
        fresh();
        put(L"experiment", L"periphery_scale", L"20");
        put(L"experiment", L"focus_percent", L"25");
        const scs::LaunchSizes s = sizes();
        check(s.corner == simqvfr::kCornerMinPeriphery && s.raised, "periphery_scale=20: raised to 25%");
    }
    {  // eye_scale alone (an older ini): the periphery and the density from it, as views4_sizes
        fresh();
        put(L"experiment", L"eye_scale", L"50");
        put(L"experiment", L"focus_percent", L"25");
        const scs::LaunchSizes s = sizes();
        check(s.corner == 50 && from(s, "eye_scale"), "eye_scale=50 alone: the corner 50%");
        check(s.density == 200, "the density eye_scale over the box (50 / 25: 200%)");
    }
    {  // neither key: the game's defaults (40% beside a 25% box at 150%), as before
        fresh();
        put(L"experiment", L"mode", L"views4");
        const scs::LaunchSizes s = sizes();
        check(s.corner == 40 && from(s, "the game's default"), "no sizes in the ini: the game's 40%");
        check(s.focusX == 25 && s.focusY == 25 && s.density == 150, "and its box 25x25 at 150%");
    }
    {  // scs_corner set: it overrides periphery_scale, taken as written (no fit), as before
        fresh();
        put(L"experiment", L"periphery_scale", L"25");
        put(L"experiment", L"scs_corner", L"70");
        const scs::LaunchSizes s = sizes();
        check(s.corner == 70 && from(s, "scs_corner") && !s.fitted, "scs_corner=70 overrides periphery_scale=25");
        check(s.focusX == 25, "its box the game's default (25%)");
    }
    {  // scs_corner with scs_focus, the old test pair: both as written, a box too big for the corner cut as before
        fresh();
        put(L"experiment", L"scs_corner", L"80");
        put(L"experiment", L"scs_focus", L"30");
        const scs::LaunchSizes s = sizes();
        check(s.corner == 80 && s.focusX == 20, "scs_corner=80, scs_focus=30: the box cut to 20% (as before)");
    }
    {  // scs_corner=0 or 100: the corner path off, as before
        fresh();
        put(L"experiment", L"periphery_scale", L"25");
        put(L"experiment", L"scs_corner", L"0");
        check(sizes().corner == 0, "scs_corner=0: off");
        put(L"experiment", L"scs_corner", L"100");
        check(sizes().corner == 0, "scs_corner=100: off");
    }
    {  // scs_focus alone with the launcher's periphery: the corner fitted beside the old square box at 100%
        fresh();
        put(L"experiment", L"periphery_scale", L"30");
        put(L"experiment", L"scs_focus", L"30");
        const scs::LaunchSizes s = sizes();
        check(s.corner == 30 && s.focusX == 30 && s.focusY == 30 && s.density == 100 && !s.fitted,
              "scs_focus=30 with periphery_scale=30: the box as written, left to the menu after");
    }
    fresh();
    return test_result();
}
