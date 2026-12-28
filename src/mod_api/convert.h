// The core's own types to the mod ABI's plain structs (mod_api.h) and back, field by field. Core only: a mod sees just
// the C structs. Both directions live here so a field added to one side is added to the other (mod_api_test checks
// that a round trip keeps every field).
#pragma once

#include <cmath>
#include <cstring>

#include "../xr.h"

#include "../engine/dlss_settings.h"
#include "../engine/nr_settings.h"
#include "../games/adapter.h"
#include "../quad/focus_images.h"
#include "../quad/focus_mask.h"
#include "../quad/views4_layout.h"
#include "mod.hpp"
#include "mod_ext.h"

namespace simqvfr::mod_api {

static_assert(SQVFR_FOCUS_POINTS_MAX == kFocusPointsMax, "mod_api.h's focus points follow quad/focus_shape.h");

inline int32_t to_c(bool v) { return v ? 1 : 0; }

inline SqvfrLayout to_c(const Views4Layout& l) {
    SqvfrLayout c = sqvfr::sized<SqvfrLayout>();
    c.outer = l.outer;
    c.focus = l.focus;
    c.focusHeight = l.focusHeight;
    c.cropWidth = l.cropWidth;
    c.cropHeight = l.cropHeight;
    for (int v = 0; v < 4; ++v) {
        c.width[v] = l.width[v];
        c.height[v] = l.height[v];
    }
    c.layerFloor = l.layerFloor;
    c.live = to_c(l.live);
    c.sharedColumnWidth = to_c(l.sharedColumnWidth);
    c.secondViewRoom = to_c(l.secondViewRoom);
    c.secondViewBeside = to_c(l.secondViewBeside);
    return c;
}

inline Views4Layout from_c(const SqvfrLayout& c) {
    Views4Layout l;
    l.outer = c.outer;
    l.focus = c.focus;
    l.focusHeight = c.focusHeight;
    l.cropWidth = c.cropWidth;
    l.cropHeight = c.cropHeight;
    for (int v = 0; v < 4; ++v) {
        l.width[v] = c.width[v];
        l.height[v] = c.height[v];
    }
    l.layerFloor = c.layerFloor;
    l.live = c.live != 0;
    l.sharedColumnWidth = c.sharedColumnWidth != 0;
    l.secondViewRoom = c.secondViewRoom != 0;
    l.secondViewBeside = c.secondViewBeside != 0;
    return l;
}

// `layout`: the start's layout as to_c gave it, which the caller keeps alive while the start is.
inline SqvfrQvfrStart to_c(const games::QvfrStart& s, const SqvfrLayout* layout) {
    SqvfrQvfrStart c = sqvfr::sized<SqvfrQvfrStart>();
    c.layout = layout;
    c.focusFraction = s.focusFraction;
    c.focusFractionY = s.focusFractionY;
    c.dlssLive = to_c(s.dlssLive);
    c.focusCull = to_c(s.focusCull);
    c.focusCullScale = s.focusCullScale;
    c.focusCullGaze = to_c(s.focusCullGaze);
    c.ini = s.ini;
    return c;
}

inline games::QvfrStart from_c(const SqvfrQvfrStart& c) {
    games::QvfrStart s;
    if (c.layout)
        s.layout = from_c(*c.layout);
    s.focusFraction = c.focusFraction;
    s.focusFractionY = c.focusFractionY;
    s.dlssLive = c.dlssLive != 0;
    s.focusCull = c.focusCull != 0;
    s.focusCullScale = c.focusCullScale;
    s.focusCullGaze = c.focusCullGaze != 0;
    s.ini = c.ini;
    return s;
}

inline SqvfrViews4Frame to_c(const Views4Frame& f) {
    SqvfrViews4Frame c = sqvfr::sized<SqvfrViews4Frame>();
    for (int e = 0; e < 2; ++e) {
        for (int i = 0; i < 4; ++i) {
            c.outerTan[e][i] = f.outerTan[e][i];
            c.focusTan[e][i] = f.focusTan[e][i];
        }
        c.turn[e][0] = f.turn[e].x;
        c.turn[e][1] = f.turn[e].y;
        c.turn[e][2] = f.turn[e].z;
        c.turn[e][3] = f.turn[e].w;
    }
    c.live = to_c(f.live);
    for (int v = 0; v < 4; ++v) {
        c.width[v] = f.width[v];
        c.height[v] = f.height[v];
        c.renderWidth[v] = f.renderWidth[v];
        c.renderHeight[v] = f.renderHeight[v];
    }
    c.eyesOnly = to_c(f.eyesOnly);
    return c;
}

inline Views4Frame from_c(const SqvfrViews4Frame& c) {
    Views4Frame f = {};
    for (int e = 0; e < 2; ++e) {
        for (int i = 0; i < 4; ++i) {
            f.outerTan[e][i] = c.outerTan[e][i];
            f.focusTan[e][i] = c.focusTan[e][i];
        }
        f.turn[e] = {c.turn[e][0], c.turn[e][1], c.turn[e][2], c.turn[e][3]};
    }
    f.live = c.live != 0;
    for (int v = 0; v < 4; ++v) {
        f.width[v] = c.width[v];
        f.height[v] = c.height[v];
        f.renderWidth[v] = c.renderWidth[v];
        f.renderHeight[v] = c.renderHeight[v];
    }
    f.eyesOnly = c.eyesOnly != 0;
    return f;
}

inline SqvfrFocusArea to_c(const FocusArea& a) {
    SqvfrFocusArea c = sqvfr::sized<SqvfrFocusArea>();
    for (int i = 0; i < 2 * kFocusPointsMax; ++i)
        c.point[i] = a.point[i];
    c.points = a.points;
    c.radius = a.radius;
    c.aspect = a.aspect;
    for (int i = 0; i < 4; ++i)
        c.visible[i] = a.visible[i];
    return c;
}

inline FocusArea from_c(const SqvfrFocusArea& c) {
    FocusArea a;
    for (int i = 0; i < 2 * kFocusPointsMax; ++i)
        a.point[i] = c.point[i];
    a.points = c.points;
    a.radius = c.radius;
    a.aspect = c.aspect;
    for (int i = 0; i < 4; ++i)
        a.visible[i] = c.visible[i];
    return a;
}

// The folder string stays the caller's: valid while `d` is.
inline SqvfrDlssSettings to_c(const DlssSettings& d) {
    SqvfrDlssSettings c = sqvfr::sized<SqvfrDlssSettings>();
    c.on = to_c(d.on);
    c.folder = d.folder.c_str();
    c.focusScale = d.focusScale;
    c.focusPreset = d.focusPreset;
    c.eyePreset = d.eyePreset;
    c.textureSharpening = d.textureSharpening;
    c.carVectors = to_c(d.carVectors);
    c.upscaler = d.upscaler;
    c.lightGlow = d.lightGlow;
    c.carMotion = d.carMotion;
    c.fsrVersion = d.fsrVersion;
    return c;
}

inline DlssSettings from_c(const SqvfrDlssSettings& c) {
    DlssSettings d;
    d.on = c.on != 0;
    d.folder = c.folder ? c.folder : L"";
    d.focusScale = c.focusScale;
    d.focusPreset = c.focusPreset;
    d.eyePreset = c.eyePreset;
    d.textureSharpening = c.textureSharpening;
    d.carVectors = c.carVectors != 0;
    d.upscaler = c.upscaler;
    d.lightGlow = c.lightGlow;
    d.carMotion = c.carMotion;
    d.fsrVersion = c.fsrVersion;
    return d;
}

inline SqvfrNrSettings to_c(const NrSettings& n) {
    SqvfrNrSettings c = sqvfr::sized<SqvfrNrSettings>();
    c.on = to_c(n.on);
    c.folder = n.folder.c_str();
    c.preset = n.preset;
    c.style = n.style;
    c.intensity = n.intensity;
    c.localTone = n.localTone;
    c.localStructure = n.localStructure;
    c.autoMask = to_c(n.autoMask);
    c.periphery = to_c(n.periphery);
    c.focusScale = n.focusScale;
    c.peripheryScale = n.peripheryScale;
    c.workingLimit = n.workingLimit;
    c.peripheryCoverage = n.peripheryCoverage;
    c.edgeBlend = n.edgeBlend;
    c.beforeDlss = to_c(n.beforeDlss);
    c.exposure = n.exposure;
    c.inputGamma = to_c(n.inputGamma);
    c.autoExposure = to_c(n.autoExposure);
    c.maxGain = n.maxGain;
    c.saveFrames = n.saveFrames;
    return c;
}

inline NrSettings from_c(const SqvfrNrSettings& c) {
    NrSettings n;
    n.on = c.on != 0;
    n.folder = c.folder ? c.folder : L"";
    n.preset = c.preset;
    n.style = c.style;
    n.intensity = c.intensity;
    n.localTone = c.localTone;
    n.localStructure = c.localStructure;
    n.autoMask = c.autoMask != 0;
    n.periphery = c.periphery != 0;
    n.focusScale = c.focusScale;
    n.peripheryScale = c.peripheryScale;
    n.workingLimit = c.workingLimit;
    n.peripheryCoverage = c.peripheryCoverage;
    n.edgeBlend = c.edgeBlend;
    n.beforeDlss = c.beforeDlss != 0;
    n.exposure = c.exposure;
    n.inputGamma = c.inputGamma != 0;
    n.autoExposure = c.autoExposure != 0;
    n.maxGain = c.maxGain;
    n.saveFrames = c.saveFrames;
    return n;
}

inline SqvfrLiveView to_c(const games::GameAdapter::LiveView& v) {
    SqvfrLiveView c = sqvfr::sized<SqvfrLiveView>();
    c.periphery = v.periphery;
    c.focusX = v.focusX;
    c.focusY = v.focusY;
    c.density = v.density;
    c.feather = v.feather;
    c.cornerRadius = v.cornerRadius;
    c.border = to_c(v.border);
    for (int i = 0; i < 4; ++i)
        c.borderColor[i] = v.borderColor[i];
    c.gaze = to_c(v.gaze);
    c.sharpness = v.sharpness;
    for (int i = 0; i < 3; ++i)
        c.grade[i] = v.grade[i];
    return c;
}

inline games::GameAdapter::LiveView from_c(const SqvfrLiveView& c) {
    games::GameAdapter::LiveView v;
    v.periphery = c.periphery;
    v.focusX = c.focusX;
    v.focusY = c.focusY;
    v.density = c.density;
    v.feather = c.feather;
    v.cornerRadius = c.cornerRadius;
    v.border = c.border != 0;
    for (int i = 0; i < 4; ++i)
        v.borderColor[i] = c.borderColor[i];
    v.gaze = c.gaze != 0;
    v.sharpness = c.sharpness;
    for (int i = 0; i < 3; ++i)
        v.grade[i] = c.grade[i];
    return v;
}

// The pose and FOV of an XrView; its type and next are the caller's to keep.
inline SqvfrView to_c(const XrView& x) {
    SqvfrView c = sqvfr::sized<SqvfrView>();
    c.orientation[0] = x.pose.orientation.x;
    c.orientation[1] = x.pose.orientation.y;
    c.orientation[2] = x.pose.orientation.z;
    c.orientation[3] = x.pose.orientation.w;
    c.position[0] = x.pose.position.x;
    c.position[1] = x.pose.position.y;
    c.position[2] = x.pose.position.z;
    c.fov[0] = x.fov.angleLeft;
    c.fov[1] = x.fov.angleRight;
    c.fov[2] = x.fov.angleUp;
    c.fov[3] = x.fov.angleDown;
    return c;
}

inline void from_c(const SqvfrView& c, XrView& x) {
    x.pose.orientation = {c.orientation[0], c.orientation[1], c.orientation[2], c.orientation[3]};
    x.pose.position = {c.position[0], c.position[1], c.position[2]};
    x.fov = {c.fov[0], c.fov[1], c.fov[2], c.fov[3]};
}

inline XrView xr_view_from_c(const SqvfrView& c) {
    XrView x = {XR_TYPE_VIEW};
    from_c(c, x);
    return x;
}

inline SqvfrFocusImagesStart to_c(const FocusImagesStart& s) {
    SqvfrFocusImagesStart c = sqvfr::sized<SqvfrFocusImagesStart>();
    c.device = s.device;
    c.queue = s.queue;
    c.ini = s.ini;
    c.mode = s.mode;
    c.compose = to_c(s.compose);
    c.apiPath = to_c(s.apiPath);
    c.boxFraction = s.boxFraction;
    c.boxFractionY = s.boxFractionY;
    c.pixelScale = s.pixelScale;
    c.pixelScaleY = s.pixelScaleY;
    c.post = to_c(s.post);
    c.dlss = s.dlss;
    c.dlssScale = s.dlssScale;
    return c;
}

// Fields beyond the core's `size` keep FocusImagesStart's defaults.
inline FocusImagesStart from_c(const SqvfrFocusImagesStart& c) {
    FocusImagesStart s;
    SqvfrFocusImagesStart full = to_c(s);
    std::memcpy(&full, &c, c.size < sizeof(full) ? c.size : sizeof(full));
    s.device = static_cast<ID3D12Device*>(full.device);
    s.queue = static_cast<ID3D12CommandQueue*>(full.queue);
    s.ini = full.ini ? full.ini : L"";
    s.mode = full.mode;
    s.compose = full.compose != 0;
    s.apiPath = full.apiPath != 0;
    s.boxFraction = full.boxFraction;
    s.boxFractionY = full.boxFractionY;
    s.pixelScale = full.pixelScale;
    s.pixelScaleY = full.pixelScaleY;
    s.post = full.post != 0;
    s.dlss = full.dlss;
    s.dlssScale = full.dlssScale;
    return s;
}

inline SqvfrFocusImage to_c(const FocusImage& f) {
    SqvfrFocusImage c = sqvfr::sized<SqvfrFocusImage>();
    c.image = f.image;
    c.state = f.state;
    c.box = f.box;
    c.boxY = f.boxY;
    std::memcpy(c.offset, f.offset, sizeof(c.offset));
    c.serial = f.serial;
    c.drawnBox = f.drawnBox;
    c.drawnBoxY = f.drawnBoxY;
    return c;
}

inline FocusImage from_c(const SqvfrFocusImage& c) {
    FocusImage f;
    f.image = static_cast<ID3D12Resource*>(c.image);
    f.state = c.state;
    f.box = c.box;
    f.boxY = c.boxY;
    std::memcpy(f.offset, c.offset, sizeof(f.offset));
    f.serial = c.serial;  // (0 from a mod built before it: not checked)
    // (read only within the size the struct says: a mod built before them leaves them 0, the image as it is)
    if (c.size >= offsetof(SqvfrFocusImage, drawnBoxY) + sizeof(c.drawnBoxY))
        f.drawnBox = c.drawnBox, f.drawnBoxY = c.drawnBoxY;
    return f;
}

inline SqvfrFocusDlssState to_c(const FocusDlssState& d) {
    SqvfrFocusDlssState c = sqvfr::sized<SqvfrFocusDlssState>();
    c.seen = to_c(d.seen);
    c.forcedDlaa = to_c(d.forcedDlaa);
    c.gameQuality = d.gameQuality;
    c.width = d.width;
    c.height = d.height;
    c.outWidth = d.outWidth;
    c.outHeight = d.outHeight;
    c.eyePreset = d.eyePreset;
    c.focusPreset = d.focusPreset;
    c.focusRunning = to_c(d.focusRunning);
    c.focusRefusedScale = d.focusRefusedScale;
    c.liveHold = d.liveHold;
    c.focusWaitScale = d.focusWaitScale;
    c.focusWaitWhy = d.focusWaitWhy;
    c.gameAa = d.gameAa;
    return c;
}

inline FocusDlssState from_c(const SqvfrFocusDlssState& c) {
    FocusDlssState d;
    d.seen = c.seen != 0;
    d.forcedDlaa = c.forcedDlaa != 0;
    d.gameQuality = c.gameQuality;
    d.width = c.width;
    d.height = c.height;
    d.outWidth = c.outWidth;
    d.outHeight = c.outHeight;
    d.eyePreset = c.eyePreset;
    d.focusPreset = c.focusPreset;
    d.focusRunning = c.focusRunning != 0;
    // (0 from a mod built before it: the core's struct starts zeroed and the mod writes only its own size)
    d.focusRefusedScale = std::isfinite(c.focusRefusedScale) && c.focusRefusedScale > 0 ? c.focusRefusedScale : 0;
    d.liveHold = c.liveHold;  // (0 from an older mod, as above; a code the core doesn't know: the menu's general words)
    const bool waits = std::isfinite(c.focusWaitScale) && c.focusWaitScale > 0 && c.focusWaitScale <= 1;
    d.focusWaitScale = waits ? c.focusWaitScale : 0;
    const int why = c.focusWaitWhy & ~4;  // (+4: the focus size waits, not the mode)
    d.focusWaitWhy = waits && (why == 1 || why == 2) ? c.focusWaitWhy : 0;
    // (0 from an older mod, as above; a value the core doesn't know: not said)
    d.gameAa =
        c.gameAa >= SQVFR_GAME_AA_UNKNOWN && c.gameAa <= SQVFR_GAME_AA_FSR_BELOW ? c.gameAa : SQVFR_GAME_AA_UNKNOWN;
    return d;
}

}  // namespace simqvfr::mod_api
