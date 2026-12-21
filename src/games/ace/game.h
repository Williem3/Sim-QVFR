// Assetto Corsa EVO's identity (../game.h). The build below is the one Sim-QVFR was tested on: a label in the log and the
// launcher's checks. Whether QVFR runs on another build is decided by its fingerprints at the start (fingerprint.h).
#pragma once

#include <iterator>

#include "../game.h"

namespace ace {

// 0.9 (2026-11), 0.10 (the API path's headset runs, parity1/2), 0.10's later build (2026-12-12 headset runs), the
// Steam build of 2026-12-17 (the four views' headset runs and 2.0.6's)
inline constexpr const char* kBuilds[] = {"ab11fc2a35ef9c2c61c6e0bcbdeb755b0d7787d101c3fdebfee12df3eadedbcb",
                                          "182ac4960e9fddda4cd1bc4b1231583c276436e4f5f40957e365cfdafa19f4e4",
                                          "3f92e5da45c940868adde809c1aed837bbf3f8dabf923ce87cddc6d0b84199d3",
                                          "a8d671543a04dbe0797c00e762be70a70bd52400d491074c874dea899ce4b3a1"};

inline constexpr simqvfr::games::GameInfo kGame = {
    "ace", L"Assetto Corsa EVO", L"ACE", L"AssettoCorsaEVO.exe", L"Assetto Corsa EVO", L"", L"3058630", L"-vr",
    nullptr,                   // OpenXR of its own
        // Everything but object detail (X-Plane's) and the LMU-only multi-view rendering and runtime composition (its own
        // focus DLSS on the API path). The focus mask on the API path's focus views (replay_focus.cpp: drawn after their
        // clear; a small GPU saving for a 30% trapezoid; recon: ace/api-path).
        // Periphery texture match (replay_eye_live.cpp: the eyes' pass constants with a mip bias).
        // Quad views offered (0.10 renders them itself when the runtime has XR_VARJO_quad_views; layer/offered_quad.cpp).
        // Lower periphery texture detail (its multi-view path's twins: the core's d3d12_multiview peripheryMip).
    {true, true, true, false, false, false, true, false, false, false, true, false, false, true, true, false, false,
     true, false, false, true, false, true},  // ..., quad views offered, frame generation, periphery detail
    kBuilds, std::size(kBuilds),
    false,    // earlyLoad
    nullptr,  // crashReports
    nullptr,  // antiCheat
    nullptr,  // antiCheatStart
    {},       // defaults
    true,     // anyBuild: nothing at one build's addresses (its stereo flag is found by name) ...
    simqvfr::games::QvfrImage::DoubleWide,
    false,  // quietGameOutput
    true,   // fingerprinted: ... and runs on any build whose fingerprints match (fingerprint.h)
};

}  // namespace ace
