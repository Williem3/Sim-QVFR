// [mirror]: the clean streaming mirror (layer/mirror.cpp). One table the layer reads now and the launcher's card will
// read later, so both show the same names, defaults and ranges. Every key is live: the layer re-reads them twice a
// second while the game runs.
#pragma once

#include "qvfr_settings.h"

namespace simqvfr {

// On or off. Off by default: no window appears unless the player asks for it.
inline constexpr IniInt kMirrorEnabled{L"mirror", L"enabled", 0, 0, 1, 1};
// The "Sim-QVFR Mirror" desktop window (for OBS Window Capture).
inline constexpr IniInt kMirrorWindow{L"mirror", L"window", 1, 0, 1, 1};
// The Spout2 feed "Sim-QVFR" (for OBS through the Spout2 plugin): full resolution, no window needed.
inline constexpr IniInt kMirrorSpout{L"mirror", L"spout", 1, 0, 1, 1};
// Which eye: 0 left, 1 right.
inline constexpr IniInt kMirrorEye{L"mirror", L"eye", 0, 0, 1, 1};
// The view's horizontal field of view, degrees (16:9). Smaller zooms in; it shrinks to fit the eye's FOV if too wide.
inline constexpr IniInt kMirrorFov{L"mirror", L"fov", 90, 50, 120, 5};
// The Spout feed's width in pixels (its height follows the 16:9 view).
inline constexpr IniInt kMirrorFeedWidth{L"mirror", L"feed_width", 1920, 640, 3840, 64};
// Colour: 1 treats an 8/10-bit UNORM eye image as already sRGB-encoded (some runtimes show it that way). 0 follows
// the OpenXR rule (UNORM is linear). Only matters for games whose swapchain isn't an _SRGB or float format.
inline constexpr IniInt kMirrorUnormSrgb{L"mirror", L"unorm_srgb", 0, 0, 1, 1};

struct MirrorSettings {
    bool on = false, window = true, spout = true, unormSrgb = false;
    int eye = 0, fov = 90, feedWidth = 1920;
    bool operator==(const MirrorSettings&) const = default;
};

inline MirrorSettings read_mirror_settings(const wchar_t* ini) {
    MirrorSettings s;
    if (!ini || !*ini)
        return s;
    s.on = ini_flag(ini, kMirrorEnabled);
    s.window = ini_flag(ini, kMirrorWindow);
    s.spout = ini_flag(ini, kMirrorSpout);
    s.unormSrgb = ini_flag(ini, kMirrorUnormSrgb);
    s.eye = ini_int(ini, kMirrorEye);
    s.fov = ini_int(ini, kMirrorFov);
    s.feedWidth = ini_int(ini, kMirrorFeedWidth) & ~1;
    return s;
}

}  // namespace simqvfr
