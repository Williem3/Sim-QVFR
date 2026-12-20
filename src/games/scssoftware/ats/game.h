// American Truck Simulator's identity (../../game.h). Its VR renders with D3D11 and reaches OpenXR on its own (a Khronos
// loader linked into the exe). Its QVFR runs through the OpenXR and D3D11 layers alone (../corner.h): no game code
// hooked, no game memory written.
#pragma once

#include <iterator>

#include "../../game.h"

namespace ats {

// 1.62.2.2 and 1.62.3.2 (file versions), Steam builds.
inline constexpr const char* kBuilds[] = {"63ecae85a070934530d9fd971d4d56e5479f1214d7077b403f79b8981c613e08",
                                           "5b464cd13bfe4a1602de1bb9fdad8ef23f2b7a371ae48e9bfcb3634f326291c0"};

inline constexpr simqvfr::games::GameInfo kGame = {
    "ats", L"American Truck Simulator", L"ATS", L"amtrucks.exe", L"American Truck Simulator", L"bin\\win_x64", L"270880",
    // Its own OpenXR; VR has a D3D11 binding only. The default branch turns VR off without -experimental_vr ("Experimental
    // VR is not supported in this build by default", game.log.txt).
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

}  // namespace ats
