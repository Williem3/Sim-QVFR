// Field-of-view crop (QVFR, [crop]): each eye's located FOV loses a share of its tangent extent at
// each side before ACE sees it, so ACE never renders what a helmet (or anything else in front of the
// eyes) would cover. The sides are independent: top and bottom are shares of the eye's tangent height,
// outer (the temple side, mirrored per eye) and inner (the nose side) shares of its width. The outer
// views shrink by the kept share on each axis, so their pixel density stays the same and the cropped
// pixels are not rendered at all; the headset shows black outside the cropped FOV.
#pragma once

#include <algorithm>
#include <cmath>

#include "../xr.h"

namespace simqvfr {

// Each side's most, so every axis keeps at least 1 - 2 x kCropMax of the view.
inline constexpr double kCropMax = 0.40;

struct FovCrop {
    double top = 0, bottom = 0, outer = 0, inner = 0;  // shares removed at each side (0..kCropMax)
    double kept_width() const { return 1 - outer - inner; }
    double kept_height() const { return 1 - top - bottom; }
    bool on() const { return top > 0 || bottom > 0 || outer > 0 || inner > 0; }
};

// From percents (each side clamped on its own: changing one leaves the others as they are).
inline FovCrop fov_crop(int top, int bottom, int outer, int inner) {
    const auto share = [](int percent) { return std::clamp(percent, 0, static_cast<int>(kCropMax * 100)) / 100.0; };
    return {share(top), share(bottom), share(outer), share(inner)};
}

// Eye `eye`'s FOV (0 left, 1 right) with the crop's sides removed, in tangent space.
inline XrFovf crop_fov(const XrFovf& fov, const FovCrop& c, int eye) {
    if (!c.on())
        return fov;
    double l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
    double u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
    const double w = r - l, h = u - d;
    const double cutLeft = eye == 0 ? c.outer : c.inner, cutRight = eye == 0 ? c.inner : c.outer;
    l += cutLeft * w;
    r -= cutRight * w;
    u -= c.top * h;
    d += c.bottom * h;
    return {static_cast<float>(std::atan(l)), static_cast<float>(std::atan(r)), static_cast<float>(std::atan(u)),
            static_cast<float>(std::atan(d))};
}

// The inverse, in tangents (left, right, up, down): the uncropped eye a cropped view `tan` was cut from.
inline void uncrop_tangents(const float (&tan)[4], const FovCrop& c, int eye, float (&full)[4]) {
    const double w = (tan[1] - tan[0]) / c.kept_width(), h = (tan[2] - tan[3]) / c.kept_height();
    const double cutLeft = eye == 0 ? c.outer : c.inner;
    full[0] = static_cast<float>(tan[0] - cutLeft * w);
    full[1] = static_cast<float>(full[0] + w);
    full[2] = static_cast<float>(tan[2] + c.top * h);
    full[3] = static_cast<float>(full[2] - h);
}

// The crop in effect for a live change: `asked` (the ini's now), or the launch's `launch` for a game that takes its field
// of view once per start (`heldAtLaunch`: GameFeatures fovCrop with peripheryNextStart, Assetto Corsa), until its next
// start.
inline FovCrop held_crop(const FovCrop& asked, const FovCrop& launch, bool heldAtLaunch) {
    return heldAtLaunch ? launch : asked;
}

// A game that takes its field of view once per start (held_crop): the crop asked live is shown at once as a mask over
// what the game renders with the launch's crop, wherever it is tighter. Each side shows the larger of the two: a side
// asked looser than the launch's stays at the launch's until the game's next start (the game never rendered more).
inline FovCrop shown_crop(const FovCrop& asked, const FovCrop& launch) {
    return {std::max(asked.top, launch.top), std::max(asked.bottom, launch.bottom), std::max(asked.outer, launch.outer),
            std::max(asked.inner, launch.inner)};
}
// Some side asked looser than the launch's: it waits for the game's next start.
inline bool crop_waits(const FovCrop& asked, const FovCrop& launch) {
    return asked.top < launch.top - 1e-9 || asked.bottom < launch.bottom - 1e-9 || asked.outer < launch.outer - 1e-9 ||
           asked.inner < launch.inner - 1e-9;
}
// The shown crop masks something beyond the launch's (some side tighter).
inline bool crop_masks(const FovCrop& shown, const FovCrop& launch) {
    return shown.top > launch.top + 1e-9 || shown.bottom > launch.bottom + 1e-9 || shown.outer > launch.outer + 1e-9 ||
           shown.inner > launch.inner + 1e-9;
}

// Eye `eye`'s view with `shown` instead of `launch`, in tangents (left, right, up, down): `tan` is the view cropped by
// `launch` (as located), the uncropped eye read back from it, then cropped by `shown`.
inline void shown_tangents(const float (&tan)[4], const FovCrop& launch, const FovCrop& shown, int eye, float (&out)[4]) {
    float full[4];
    uncrop_tangents(tan, launch, eye, full);
    const double w = full[1] - full[0], h = full[2] - full[3];
    const double cutLeft = eye == 0 ? shown.outer : shown.inner, cutRight = eye == 0 ? shown.inner : shown.outer;
    out[0] = static_cast<float>(full[0] + cutLeft * w);
    out[1] = static_cast<float>(full[1] - cutRight * w);
    out[2] = static_cast<float>(full[2] - shown.top * h);
    out[3] = static_cast<float>(full[3] + shown.bottom * h);
}

// The part of a composed eye image to submit so the runtime shows only `shown` (left, right, up, down tangents inside
// `image`'s, the tangents the image covers, linear across its `width` x `height` pixels): its pixel rect, rounded
// inward, and the tangents that rect covers exactly (so nothing is stretched). Empty (w or h 0) when nothing is left.
struct ShownRect {
    int x = 0, y = 0, w = 0, h = 0;
    float tan[4] = {};  // left, right, up, down
};
inline ShownRect shown_rect(const float (&image)[4], int width, int height, const float (&shown)[4]) {
    ShownRect r;
    const double iw = image[1] - image[0], ih = image[2] - image[3];
    if (!(iw > 0) || !(ih > 0) || width <= 0 || height <= 0)
        return r;
    constexpr double kSlack = 1e-3;  // a pixel edge within a thousandth of a pixel counts as on it
    const int x0 = std::clamp(static_cast<int>(std::ceil((shown[0] - image[0]) / iw * width - kSlack)), 0, width);
    const int x1 = std::clamp(static_cast<int>(std::floor((shown[1] - image[0]) / iw * width + kSlack)), 0, width);
    const int y0 = std::clamp(static_cast<int>(std::ceil((image[2] - shown[2]) / ih * height - kSlack)), 0, height);
    const int y1 = std::clamp(static_cast<int>(std::floor((image[2] - shown[3]) / ih * height + kSlack)), 0, height);
    if (x1 <= x0 || y1 <= y0)
        return r;
    r.x = x0;
    r.y = y0;
    r.w = x1 - x0;
    r.h = y1 - y0;
    r.tan[0] = static_cast<float>(image[0] + iw * x0 / width);
    r.tan[1] = static_cast<float>(image[0] + iw * x1 / width);
    r.tan[2] = static_cast<float>(image[2] - ih * y0 / height);
    r.tan[3] = static_cast<float>(image[2] - ih * y1 / height);
    return r;
}

// Map the rendered projection into this eye's full image. A tighter live mask trims the
// visible rectangle without changing the projection submitted to the runtime.
inline ShownRect stereo_crop_rect(const float (&full)[4], const float (&rendered)[4], int width, int height,
                                  int eye, const FovCrop& launch, const FovCrop* mask) {
    if (!mask)
        return shown_rect(full, width, height, rendered);
    float visible[4];
    shown_tangents(rendered, launch, *mask, eye, visible);
    return shown_rect(full, width, height, visible);
}

// A focus box given as a share of the uncropped view, as a share of the cropped view ACE renders (at
// most all of it): the focus box keeps its size, and its density, whatever the crop.
inline double cropped_share(double fraction, double kept) { return std::min(1.0, fraction / kept); }

}  // namespace simqvfr
