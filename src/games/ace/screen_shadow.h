// The focus views' screen-space shadow (replay_screen_shadow): the setting, the A/B and the resample's mapping, pure
// (tests/ace_screen_shadow_test.cpp). ACE's lighting reads its screen-space shadow map (renderPassData
// screenSpaceShadowMapIndex, row R_MAPS + 1 .x) at the pixel's screen position; read from a focus view it took the eye's
// whole map squeezed into the box (other people's contact shadows on the floor in the middle of it, GitHub issue 86).
// Ours is ACE's map resampled through each focus box (kScreenShadowShader, replay_shaders.h).
#pragma once

#include <cmath>
#include <cstdint>

namespace simqvfr::replay_detail {

// [experiment] replay_screen_shadow: 0 ACE's map (as before the fix), 1 ours (the default), 2 an A/B (ours at samples
// 1, 3, ..., ACE's at 2, 4, ...). Anything else: the default.
inline int screen_shadow_mode(unsigned raw) {
    return raw <= 2 ? static_cast<int>(raw) : 1;
}

// Whether the focus constants name ours this sample (`samples`: focus.samplesTaken), as replay_shadows=2 does.
inline bool screen_shadow_ours(int mode, uint32_t samples) {
    return mode == 1 || (mode == 2 && samples % 2 == 0);
}

// ACE's map holds both eyes side by side (like its deferred shadow) when its shape is nearer the stereo target's (row
// 38: both eyes) than one eye's (row R_VP .zw). Unknown sizes: by the width against twice the height times the eye's.
inline bool screen_shadow_stereo(double w, double h, double targetW, double targetH, double eyeW, double eyeH) {
    if (w <= 0 || h <= 0) return false;
    const double a = std::log(w / h);
    if (targetW > 0 && targetH > 0 && eyeW > 0 && eyeH > 0)
        return std::fabs(a - std::log(targetW / targetH)) < std::fabs(a - std::log(eyeW / eyeH));
    return w > 1.5 * h;
}

// Whether ACE's map is a screen map worth resampling: each eye's part at least half an eye each way. ACE names a 1x1
// placeholder (black_pixel) there when its screen-space shadows are off; that one stays ACE's. Unknown eye size: 64
// texels each way.
inline bool screen_shadow_screen_shaped(double w, double h, bool stereo, double eyeW, double eyeH) {
    const double perEyeW = stereo ? w / 2 : w;
    if (eyeW > 0 && eyeH > 0) return perEyeW >= eyeW / 2 && h >= eyeH / 2;
    return perEyeW >= 64 && h >= 64;
}

// The resample (kScreenShadowShader's arithmetic): a texel of ours at (u, v) in [0, 1] -> where it reads ACE's map.
// Each focus view's NDC maps into its eye's as centre + box x focus NDC; a stereo map's halves each through their own
// eye's box. `ux`, `uy` (the live periphery): the share of ACE's map in use (0: all of it).
struct ScreenShadowMapping {
    float box = 0, boxY = 0;
    float cx[2] = {}, cy[2] = {};
    bool stereo = false;
    float ux = 0, uy = 0;
};
inline void screen_shadow_source_uv(const ScreenShadowMapping& m, float u, float v, float& su, float& sv) {
    int eye = 0;
    if (m.stereo) {
        eye = u >= 0.5f ? 1 : 0;
        u = u * 2 - static_cast<float>(eye);
    }
    const float nx = m.cx[eye] + m.box * (u * 2 - 1), ny = m.cy[eye] + m.boxY * (1 - v * 2);
    su = nx * 0.5f + 0.5f;
    sv = 0.5f - ny * 0.5f;
    if (m.stereo) su = (su + static_cast<float>(eye)) * 0.5f;
    if (m.ux > 0) {
        su *= m.ux;
        sv *= m.uy;
    }
}

}  // namespace simqvfr::replay_detail
