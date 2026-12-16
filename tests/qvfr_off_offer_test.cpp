// Offline check of the eye size the layer offers when Sim-QVFR is off for a launch (layer/session.cpp
// layerEnumerateViewConfigurationViews, qvfr_refused_at_start): QVFR asked for and the game's start refusing it offers
// the runtime's own eye, never eye_scale's share of it; QVFR running and the modes that never asked for QVFR are
// offered what they were before.
#include <cstdio>

#include "games/qvfr_off.h"
#include "layer/layer.h"
#include "quad/fov_crop.h"
#include "quad/views4_layout.h"
#include "test_util.h"

using namespace simqvfr;
using namespace simqvfr::layer;

namespace {

// A Pimax's eye, as in the 2026-12-12 run's log (5190x4168).
constexpr uint32_t kNativeW = 5190, kNativeH = 4168;

XrResult XRAPI_CALL fakeViews(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t capacity, uint32_t* count,
                              XrViewConfigurationView* views) {
    *count = 2;
    if (!views) return XR_SUCCESS;
    for (uint32_t i = 0; i < capacity && i < 2; ++i) {
        views[i].recommendedImageRectWidth = kNativeW;
        views[i].recommendedImageRectHeight = kNativeH;
        views[i].maxImageRectWidth = views[i].maxImageRectHeight = 16384;
        views[i].recommendedSwapchainSampleCount = views[i].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}

struct Offer {
    uint32_t w = 0, h = 0;
};

Offer offer() {
    XrViewConfigurationView cfg[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t count = 0;
    layerEnumerateViewConfigurationViews(nullptr, 0, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, cfg);
    std::printf("     offered %ux%u\n", cfg[0].recommendedImageRectWidth, cfg[0].recommendedImageRectHeight);
    return {cfg[0].recommendedImageRectWidth, cfg[0].recommendedImageRectHeight};
}

// What load_experiment leaves for a launch: views4 as the ini's mode asks, eye_scale's share for it (1.0 for mode=off).
void launch(bool views4, double eyeScale, const FovCrop& crop = {}) {
    games::qvfr_off_reset_for_tests();
    experiment.views4 = views4;
    experiment.focusOnly = experiment.replayCompose = false;
    experiment.qvfrOffAtStart = false;
    experiment.eyeScale = eyeScale;
    experiment.set_crop(crop);
    experiment.views4Layout = views4_layout(0.5, 0.25, 0.25, crop.kept_width(), crop.kept_height());
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    next = Dispatch{};
    next.EnumerateViewConfigurationViews = fakeViews;

    // The 2026-12-12 fault: views4 asked, eye_scale 50, the start refused (qvfr_off_test=1 or a build the game doesn't
    // know). The game renders as without Sim-QVFR, so it gets the runtime's own eye, not a quarter of its pixels.
    {
        launch(true, 0.5);
        qvfr_refused_at_start();
        check(!experiment.views4 && experiment.qvfrOffAtStart && games::qvfr_off_reported(),
              "start refused: views4 off, the off state noted, \"Sim-QVFR is off\" reported");
        const Offer o = offer();
        check(o.w == kNativeW && o.h == kNativeH, "start refused, eye_scale 50: the runtime's own eye offered");
    }
    // The same with a launch crop: the crop still narrows the views the game locates, so the offer is its share of the
    // native eye (native pixels per degree), never eye_scale's.
    {
        const FovCrop crop{0.10, 0.10, 0.05, 0.0};
        launch(true, 0.5, crop);
        qvfr_refused_at_start();
        const Offer o = offer();
        check(o.w == static_cast<uint32_t>(kNativeW * crop.kept_width()) &&
                  o.h == static_cast<uint32_t>(kNativeH * crop.kept_height()),
              "start refused with a FOV crop: the crop's share of the native eye offered");
    }
    // QVFR running: the views4 layout's eye, as before (periphery 50%, focus 25%: outer + focus wide, the outer high).
    {
        launch(true, 0.5);
        const Offer o = offer();
        check(o.w == kNativeW * 3 / 4 && o.h == kNativeH / 2, "QVFR running: the views4 offer unchanged");
    }
    // A game that reports off after its start accepted QVFR (views4 still on): the views4 offer, as before.
    {
        launch(true, 0.5);
        games::qvfr_off(games::QvfrOffReason::Rendering, "qvfr_off_offer_test: reported after the start");
        const Offer o = offer();
        check(o.w == kNativeW * 3 / 4 && o.h == kNativeH / 2,
              "off reported after an accepted start: the views4 offer unchanged");
    }
    // mode=off with eye_scale 50 in the ini: load_experiment gives the runtime's own eye (eyeScale 1.0), as before.
    {
        launch(false, 1.0);
        const Offer o = offer();
        check(o.w == kNativeW && o.h == kNativeH, "mode=off, eye_scale 50: the runtime's own eye, unchanged");
    }
    // A scaled mode that never asked for QVFR's start (focus_only, baseline_eye_scale): eye_scale's share, as before.
    {
        launch(false, 0.5);
        const Offer o = offer();
        check(o.w == kNativeW / 2 && o.h == kNativeH / 2,
              "never asked for QVFR, eye_scale 50: eye_scale's share, unchanged");
    }
    // QVFR off reported with mode=off underneath (ACE's fingerprints: load_experiment, eyeScale 1.0): the native eye.
    {
        launch(false, 1.0);
        games::qvfr_off(games::QvfrOffReason::GameBuild, "qvfr_off_offer_test: a fingerprint");
        const Offer o = offer();
        check(o.w == kNativeW && o.h == kNativeH,
              "off reported with mode=off underneath: the runtime's own eye, unchanged");
    }

    launch(false, 1.0);
    games::qvfr_off_reset_for_tests();
    next = Dispatch{};
    return test_result();
}
