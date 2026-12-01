// Look to show ([osd] and [clock] look_to_show, look_to_show_dim; osd.h): the always-on info cards (the performance
// overlay's and the clock's, each its own switch and opacity) fade out until the player looks at them, then fade in.
// Not the settings menu, not a notice (Sim-QVFR is off): those always show.
//
// The pure part, for the layer (layer/overlay.cpp) and tests/look_to_show_test.cpp: where a gaze ray falls against a
// card, the reveal's state machine (hysteresis, hold, fades, the fallbacks), the coarse opacity levels the layer uploads,
// and the faded pixels for those uploads.
//
// The cards are head-locked (an OpenXR VIEW space): the head's forward axis never moves against them, so with no eye
// gaze (eye tracking off, not offered, or no sample for kLookGazeLostMs) the cards simply stay fully visible.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace simqvfr {

// look_to_show_dim: a card's opacity while not looked at, percent (0: hidden). The headset menu steps it.
inline constexpr int kLookDimMax = 60, kLookDimStep = 10;

// A card shows when the gaze comes within kLookEnterDeg of its edge, and stays while the gaze is within kLookLeaveDeg
// (hysteresis: a gaze resting on the edge doesn't flicker it), then kLookHoldMs more once the gaze has left.
inline constexpr double kLookEnterDeg = 3.0, kLookLeaveDeg = 6.0;
inline constexpr int64_t kLookHoldMs = 400;
// Fades: in quickly (the player wants the numbers now), out more slowly (less distracting), each over its whole span.
inline constexpr int64_t kLookFadeInMs = 120, kLookFadeOutMs = 300;
// No eye gaze sample for this long: the fallback (fully visible), never a card stuck hidden.
inline constexpr int64_t kLookGazeLostMs = 500;
// The levels between the dim opacity and full that the layer uploads during a fade (without the runtime's colour
// scale): a few re-uploads per fade, never one per frame.
inline constexpr int kLookUploadSteps = 4;

// A direction in head space: x right, y up, -z forward (OpenXR's VIEW space).
struct LookVec {
    double x = 0, y = 0, z = -1;
};

// A card as the layer places it (settings_menu.cpp's menu_pose): its centre `yawDeg` right and `pitchDeg` up of
// straight ahead at `distanceM`, facing the eye, `widthM` x `heightM`.
struct LookCard {
    double yawDeg = 0, pitchDeg = 0, widthM = 0, heightM = 0, distanceM = 0.8;
};

// How far the gaze ray falls outside the card, in degrees (as seen from the eye): 0 on the card, 180 for a ray that
// never reaches the card's plane.
inline double look_off_card_deg(const LookCard& card, LookVec g) {
    constexpr double kRad = 3.14159265358979323846 / 180;
    const double n = std::sqrt(g.x * g.x + g.y * g.y + g.z * g.z);
    if (n < 1e-9 || card.distanceM <= 0)
        return 180;
    g = {g.x / n, g.y / n, g.z / n};
    const double yaw = card.yawDeg * kRad, pitch = card.pitchDeg * kRad;
    // The card's axes (menu_pose's orientation: about Y by -yaw, then about X by pitch): towards its centre, right, up.
    const double cx = std::sin(yaw) * std::cos(pitch), cy = std::sin(pitch), cz = -std::cos(yaw) * std::cos(pitch);
    const double rx = std::cos(yaw), rz = std::sin(yaw);
    const double ux = -std::sin(pitch) * std::sin(yaw), uy = std::cos(pitch), uz = std::sin(pitch) * std::cos(yaw);
    const double along = g.x * cx + g.y * cy + g.z * cz;
    if (along <= 1e-6)
        return 180;
    // Where the ray meets the card's plane, in the card's own metres from its centre.
    const double t = card.distanceM / along;
    const double px = t * (g.x * rx + g.z * rz), py = t * (g.x * ux + g.y * uy + g.z * uz);
    const double dx = std::max(0.0, std::abs(px) - card.widthM / 2), dy = std::max(0.0, std::abs(py) - card.heightM / 2);
    if (dx <= 0 && dy <= 0)
        return 0;
    // The nearest point of the card's edge against the hit point, as an angle from the eye.
    const double ex = std::clamp(px, -card.widthM / 2, card.widthM / 2), ey = std::clamp(py, -card.heightM / 2, card.heightM / 2);
    const auto dir = [&](double x, double y) {  // a point of the plane as a unit ray from the eye
        const double vx = cx * card.distanceM + rx * x + ux * y, vy = cy * card.distanceM + uy * y,
                     vz = cz * card.distanceM + rz * x + uz * y;
        const double l = std::sqrt(vx * vx + vy * vy + vz * vz);
        return LookVec{vx / l, vy / l, vz / l};
    };
    const LookVec a = dir(px, py), b = dir(ex, ey);
    const double c = std::clamp(a.x * b.x + a.y * b.y + a.z * b.z, -1.0, 1.0);
    return std::acos(c) / kRad;
}

// One frame's look at one card.
struct LookInput {
    int64_t nowMs = 0;
    bool menuOpen = false;   // the settings menu shows: every card fully (so the player can place them)
    bool gazeValid = false;  // an eye gaze sample younger than kLookGazeLostMs; false: the fallback, fully visible
    double offDeg = 180;     // look_off_card_deg for this card
    double dim = 0;          // the opacity while not looked at, 0..1 (look_to_show_dim / 100)
};

// A card's reveal. Starts shown: a card that just turned on (or a session that just started) shows where it is, then
// fades kLookHoldMs after the gaze isn't on it.
struct LookState {
    bool started = false;
    bool looking = true;  // shown (or fading in): the gaze is (or was, within the hold) on the card
    int64_t seenMs = 0;   // the gaze last within kLookLeaveDeg (or the fallback held the card)
    int64_t lastMs = 0;
    double opacity = 1;
};

// The card's opacity this frame (0..1), its state stepped.
inline double look_step(LookState& s, const LookInput& in) {
    if (!s.started) {
        s = LookState{};
        s.started = true;
        s.seenMs = s.lastMs = in.nowMs;
    }
    const double dt = static_cast<double>(std::clamp<int64_t>(in.nowMs - s.lastMs, 0, 1000));
    s.lastMs = in.nowMs;
    const double dim = std::clamp(in.dim, 0.0, 1.0);
    double fadeMs = dt;  // of this frame's time, how much the fade runs (from the hold's end, when it ends now)
    if (in.menuOpen || !in.gazeValid) {  // the menu open, or no eye gaze to go by: fully visible
        s.looking = true;
        s.seenMs = in.nowMs;
    } else if (s.looking) {
        if (in.offDeg <= kLookLeaveDeg) {
            s.seenMs = in.nowMs;
        } else if (in.nowMs - s.seenMs >= kLookHoldMs) {
            s.looking = false;
            fadeMs = std::min(dt, static_cast<double>(in.nowMs - s.seenMs - kLookHoldMs));
        }
    } else if (in.offDeg <= kLookEnterDeg) {
        s.looking = true;
        s.seenMs = in.nowMs;
    }
    const double target = s.looking ? 1.0 : dim, span = std::max(1e-6, 1.0 - dim);
    if (s.opacity < target)
        s.opacity = std::min(target, s.opacity + fadeMs * span / kLookFadeInMs);
    else
        s.opacity = std::max(target, s.opacity - fadeMs * span / kLookFadeOutMs);
    return s.opacity;
}

// The opacity the layer uploads for `opacity` (re-upload path): the dim opacity, full, or one of kLookUploadSteps - 1
// levels between them, the nearest.
inline double look_upload_level(double opacity, double dim) {
    dim = std::clamp(dim, 0.0, 1.0);
    if (opacity >= 1 - 1e-6 || dim >= 1)
        return 1;
    if (opacity <= dim + 1e-6)
        return dim;
    const double t = std::round((opacity - dim) / (1 - dim) * kLookUploadSteps) / kLookUploadSteps;
    return dim + t * (1 - dim);
}

// A panel's pixels (osd.h's panel_rgba: RGBA8, premultiplied in linear light, sRGB-encoded) at `opacity`: each colour
// channel scaled in linear light and encoded again, alpha scaled. A 256-entry table per call: the pixels cost a few
// table reads each (the layer runs it on a worker).
inline std::vector<uint32_t> look_fade_pixels(const std::vector<uint32_t>& pixels, double opacity) {
    opacity = std::clamp(opacity, 0.0, 1.0);
    if (opacity >= 1)
        return pixels;
    uint8_t colour[256], alpha[256];
    for (int v = 0; v < 256; ++v) {
        const double c = v / 255.0;
        const double linear = (c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4)) * opacity;
        const double s = linear <= 0.0031308 ? linear * 12.92 : 1.055 * std::pow(linear, 1 / 2.4) - 0.055;
        colour[v] = static_cast<uint8_t>(std::lround(std::clamp(s, 0.0, 1.0) * 255));
        alpha[v] = static_cast<uint8_t>(std::lround(v * opacity));
    }
    std::vector<uint32_t> out(pixels.size());
    for (size_t i = 0; i < pixels.size(); ++i) {
        const uint32_t p = pixels[i];
        out[i] = colour[p & 0xff] | (static_cast<uint32_t>(colour[(p >> 8) & 0xff]) << 8) |
                 (static_cast<uint32_t>(colour[(p >> 16) & 0xff]) << 16) | (static_cast<uint32_t>(alpha[p >> 24]) << 24);
    }
    return out;
}

}  // namespace simqvfr
