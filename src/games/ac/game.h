// Assetto Corsa's identity (../game.h): D3D11, VR through OpenVR and the player's own OpenComposite in system\x64.
// Players start it from Content Manager, never from the launcher (externalStart): the layer loads through its implicit
// registration and sets itself up in acs.exe alone (layer/implicit_start.h). Its QVFR is its mod's
// (mods\ac\sim-qvfr-ac.dll, built with the SDK alone): separate views with the focus views the mod's own
// (qvfr_focus_own_targets: the layer offers the periphery's size alone). Since mod 0.9.0 it draws the focus view in each
// eye's pass by multi-view (NVIDIA's where the service has it, else instancing) into a room of its own beside the eye,
// and hands the core an atlas of the four views (qvfr_views_atlas_rects), composed by the core's D3D11 compositor
// (views4_d3d11.cpp, separate views). The core's focus layer ([quad] focus_layer_on) isn't Assetto Corsa's in 2.0.3
// (quad/focus_layer_pick.h: ACE and ACC only; ac_release_test holds it off): only [experiment] focus_layer=1, a test,
// submits the atlas as the runtime's layers (FocusLayerPS).
//
// What it has beyond QVFR (GameFeatures, decided from the code 2026-12-09):
//  - sharpening, and colour correction with it: CAS in the compose shader (and FocusLayerPS), fed by views4_eye
//    from [quad] sharpen_percent, nothing of the game's (ac_w2_warp_test composes the mod's atlas with it);
//  - helmet: the compositor's, from the layer's own located views (views.cpp) and the atlas's periphery;
//  - liveResolution with peripheryNextStart: the mod answers qvfr_live_resolution 1 (the focus view's size live inside
//    its room) and qvfr_periphery_next_start 1 (the game makes its eye targets once, at each race's start);
//  - multiViewSwitch: the focus view by multi-view in the game's own passes, always on, no player switch (the
//    launcher's Rendering card says the way, the overlay's badge what each frame drew: qvfr_multi_view);
//  - fovCrop (mod 0.9.2), at the next race start: the layer locates each eye cropped (layer/views.cpp), which
//    OpenComposite passes on to the game (its GetProjectionRaw locates anew at each call; the game takes it at the
//    race's start) and into the submitted layer, and offers the periphery's size over the kept share; the mod's room,
//    box and atlas follow from the cropped eye and the launch's layout, its boxes kept inside the cropped view. The
//    game takes its projection once per start, so with peripheryNextStart the layer holds the launch's crop until the
//    next race (live_ini.cpp crop_held), the headset menu and the launcher say so;
//  - upscalerService (mod 0.9.22): the mod's views through the core's upscaler service, driven by the player's [dlss]
//    on: the launcher's DLSS (or FSR) card, the game's first settings copy with DLSS off;
//  - frameGen (mod 0.9.22): Sim-QVFR's frame generation from the mod's vectors, driven by [experiment] framegen: the
//    launcher's Frame generation card and the headset menu's section, as for LMU and ACE;
//  - noTextureSharpening (mod 0.9.23): the mod applies no mip bias (it hooks no sampler state), so no Texture sharpening
//    row is offered for it.
// Not multiView (the layer's room beside each eye, LMU's layout: the mod's own room replaces it), nativeQuadViews (the
// runtime's composition, untried with this mod), eyeOff, focusMask, showcase or gpuRegulator (each needs the mod's
// passes to change), nor the features tied to another game's code.
#pragma once

#include "../game.h"

namespace ac {

inline constexpr simqvfr::games::GameInfo kGame = {
    "ac",
    L"Assetto Corsa",
    L"AC",
    L"acs.exe",
    L"assettocorsa",
    L"",
    L"244210",
    L"",
    L"system\\x64\\openvr_api.dll",
    // features (above): the helmet, live resolution (the focus; the periphery at the next race), the FOV crop (at the
    // next race), sharpening (with colour correction), the Rendering card's multi-view, DLSS / FSR, frame generation.
    {.helmet = true, .liveResolution = true, .fovCrop = true, .objectDetail = false, .sharpening = true,
     .multiViewSwitch = true, .peripheryNextStart = true, .upscalerService = true, .frameGen = true,
     .noTextureSharpening = true},
    nullptr,  // builds: none pinned (anyBuild)
    0,
    false,    // earlyLoad
    nullptr,  // crashReports
    nullptr,  // antiCheat
    nullptr,  // antiCheatStart
    {},       // defaults
    true,     // anyBuild: nothing of the game's code is used
    simqvfr::games::QvfrImage::SeparateViews,
    false,    // quietGameOutput (the launcher never starts it)
    false,    // fingerprinted
    nullptr,  // launchExe
    true,     // externalStart: Content Manager starts it
};

}  // namespace ac
