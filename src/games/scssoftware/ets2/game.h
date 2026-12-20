// Euro Truck Simulator 2's identity (../../game.h). SCS Software's engine, as American Truck Simulator's
// (../ats/game.h): its VR renders with D3D11 and reaches OpenXR on its own, and its QVFR runs through the OpenXR and
// D3D11 layers alone (../corner.h): no game code hooked, no game memory written.
#pragma once

#include <iterator>

#include "../../game.h"

namespace ets2 {

// 1.62.3.3 and 1.62.4.2 (file versions), Steam builds.
inline constexpr const char* kBuilds[] = {"055ec5343d53bd427de54b06eca74937f0d348dbb0c5d71862edddcf45e2db66",
                                           "a94f930a4321ec4f1e984e4550b72667af50e8ae0a0cb9057c22dfa69755c485"};

inline constexpr simqvfr::games::GameInfo kGame = {
    "ets2", L"Euro Truck Simulator 2", L"ETS2", L"eurotrucks2.exe", L"Euro Truck Simulator 2", L"bin\\win_x64", L"227300",
    // Its own OpenXR; VR has a D3D11 binding only. The default branch turns VR off without -experimental_vr.
    L"-openxr -experimental_vr -rdevice dx11 -nointro",  // -nointro: straight to the menu, no logo videos
    nullptr,                   // OpenXR of its own
    // QVFR through the D3D11 layer, the focus view by multi-view rendering (layerMultiView); Sim-QVFR's own DLSS
    // in the game's anti-aliasing chain (sideLoadedDlss: scssoftware/corner.h CornerDlss).
    {false, false, false, false, false, false, true, true, true, false, false, false, false, false, true},  // ..., sharpening (and colour correction, composed by the corner), ..., the showcase
    kBuilds, std::size(kBuilds),
    false,                     // no early load
    nullptr, nullptr, nullptr, // no crash reporter of its own, no anti-cheat
    {40, 150, 25, 25},         // a fresh install: periphery 40%, focus density 150%, focus box 25% x 25%
    true,                      // anyBuild: nothing at one build's addresses (the corner works from D3D11 binds) ...
    simqvfr::games::QvfrImage::DoubleWide,
    false,                     // quietGameOutput
    true,                      // fingerprinted: ... and runs on any build whose fingerprints pass (../fingerprint.h)
};

}  // namespace ets2
