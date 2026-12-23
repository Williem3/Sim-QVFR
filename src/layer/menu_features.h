// What the headset menu offers for a game's features (layer/menu.cpp menu_launch_sizes takes it first, then the run's
// own refinements: ACE's API path, the D3D11 layer's path, an adapter's QVFR). Pure, so the tests read a game's menu from
// its GameFeatures as the layer does (settings_menu_test: Assetto Corsa).
#pragma once

#include "games/game.h"
#include "quad/settings_menu.h"

namespace simqvfr::layer {

// `features` as game_features() gives it (its liveResolution the adapter's answer for this run); `peripheryNextStart`
// the adapter's or mod's qvfr_periphery_next_start.
inline void menu_game_features(MenuLaunch& m, const games::GameFeatures& features, bool peripheryNextStart) {
    m.cropPage = features.fovCrop;
    m.helmetPage = features.helmet;
    m.objectDetail = features.objectDetail;  // X-Plane only
    m.sharpening = features.sharpening;      // and the Color page with it (a game whose compositor runs)
    m.eyeOff = features.eyeOff;
    m.showcase = features.showcase;
    m.focusMask = features.focusMask;  // the pixels saved leave out what it skips (LMU)
    m.regulator = features.gpuRegulator;  // the overlay's Regulator gauges switch (RF2)
    m.liveResolution = features.liveResolution;
    m.optimize = features.liveResolution;
    // A game whose periphery waits for its next start while its focus sizes are live (its adapter or mod says so).
    m.peripheryNextStart = m.liveResolution && peripheryNextStart;
    // The crop held at the launch's until the game's next start (GameFeatures::peripheryNextStart with fovCrop; the
    // layer's crop_held): the View page says so.
    m.cropNextStart = features.fovCrop && features.peripheryNextStart;
}

// Lower periphery texture detail's rows: a game with the feature whose bias something applies (`multiViewBias`: the
// D3D12 multi-view service running with the mod's opt-in; AC Evo's classic replay applies none).
inline bool menu_texture_detail(const games::GameFeatures& f, bool multiViewBias) {
    return f.peripheryTextureDetail && multiViewBias;
}

// What the DLSS page's flags are computed from (layer/menu.cpp menu_open), so the tests run the same computation.
struct MenuDlssInputs {
    bool views4Room = false;          // QVFR on the multi-view path with room beside each eye (views4's layout)
    bool ngxBuilt = false;            // a build with the NGX SDK
    bool fsrBuilt = false;            // a build with AMD's FSR SDK
    bool servicePage = false;         // a mod called upscale_start this session (engine/upscale_service.h page_offered)
    bool lmuFsr = false;              // [experiment] lmu_fsr=1 (LMU's FSR experiment)
    bool rtx = false;                 // an NVIDIA RTX card (nvapi::two_views_gpu)
    bool sharpeningAtLaunch = false;  // texture sharpening on at launch (its hook made)
};

// The DLSS page's flags: Sim-QVFR's own DLSS for a game with it (sideLoadedDlss: LMU, the SCS games), or the upscaler
// service's for a game a mod brings (its controls only: no light glow, no DLSS-NR).
inline void menu_dlss_flags(MenuLaunch& m, const games::GameFeatures& f, const MenuDlssInputs& in) {
    m.ownDlss = f.sideLoadedDlss && (in.views4Room || f.layerMultiView) && in.ngxBuilt;
    m.serviceDlss = !m.ownDlss && !f.sideLoadedDlss && in.servicePage && (in.ngxBuilt || in.fsrBuilt);
    m.ownDlss = m.ownDlss || m.serviceDlss;
    m.noTextureSharpening = m.ownDlss && f.noTextureSharpening;  // (the mod applies no mip bias)
    m.dlssInGameChain = m.ownDlss && games::dlss_in_game_chain(f);
    // (the service's mip bias is the mod's to apply, live)
    m.sharpeningReady = m.ownDlss && (in.sharpeningAtLaunch || m.serviceDlss);
    // AMD FSR in DLSS's place: the Upscaler row. The SCS games offer it to every player (their DLSS and FSR run in the
    // game's TAA chain alike); LMU as an experiment; the service where the build has FSR.
    m.fsr = m.ownDlss && (m.dlssInGameChain || (m.serviceDlss && in.fsrBuilt) || in.lmuFsr);
    m.fsrPc = m.ownDlss && !in.rtx;  // no NVIDIA RTX card: AMD FSR runs those views, the page is FSR's
    m.nrPage = m.ownDlss && !m.dlssInGameChain && !m.fsrPc && !m.serviceDlss;  // DLSS-NR's page
}

}  // namespace simqvfr::layer
