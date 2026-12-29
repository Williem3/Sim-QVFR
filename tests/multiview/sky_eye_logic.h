// What other files use from sky_eye_logic.cpp.
#pragma once

#include "multiview/common.h"
#include "engine/multiview/logic_sky_eye.h"

namespace mv12test {

void sky_eye_logic_checks();
// A test eye: its tangents (left, right, up, down; signed, left and down negative), its yaw (canting, degrees) and
// whether its view looks down -z; from degrees as a headset gives them.
struct SkyEyeSpec {
    double left, right, up, down, yaw = 0;
    bool minusZ = false;
};
SkyEyeSpec sky_fov(double leftDeg, double rightDeg, double upDeg, double downDeg, double yaw = 0, bool minusZ = false);
// Its view rows and off-axis projection as a game's vertex shader holds them; the grid a game would make for it
// (texel (i, j) the direction at its centre's UV, rays scaled by k).
mv::SkyEyeProjection sky_projection(const SkyEyeSpec& e);
mv::SkyGrid sky_grid_for(const SkyEyeSpec& spec, uint32_t w, uint32_t h, double k = 1.0);

}  // namespace mv12test
