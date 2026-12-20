// Assetto Corsa Competizione's identity (../game.h): QVFR through its adapter (adapter.cpp, docs/recon-acc.md). VR
// reaches OpenXR through OpenComposite.
#pragma once

#include <iterator>

#include "../game.h"

namespace acc {

// Tested on 1.10.4, Steam build 21257365.
inline constexpr const char* kBuilds[] = {"2b2679c269ad710f61ac5c0fe84439799f770c79535378bc98983268c1f937e0"};

inline constexpr simqvfr::games::GameInfo kGame = {
    "acc", L"Assetto Corsa Competizione", L"ACC", L"AC2-Win64-Shipping.exe", L"Assetto Corsa Competizione",
    L"AC2\\Binaries\\Win64", L"805550", L"-vr hmd=SteamVR",
    L"Engine\\Binaries\\ThirdParty\\OpenVR\\OpenVRv1_5_17\\Win64\\openvr_api.dll",  // VR through OpenComposite
    // QVFR, gaze, the headset menu and overlay, the FOV crop, the helmet, live resolution, sharpening (the D3D11
    // compositor's CAS).
    // The four views (views.cpp, ACC's only method): UE's instanced stereo pairs, so no multi-view
    // rendering switch (multiViewSwitch false: the API route's MVR/SMVR, [experiment] acc_rendering_method=api only).
    // No showcase, no GPU regulator.
    {true, true, true, false, false, false, true, false, false, false, false, false, false, false, false, false, false},
    kBuilds, std::size(kBuilds),
    false,
    L"AC2\\Saved\\Crashes",  // UE4CC-Windows-<id>_0000\: UE4Minidump.dmp, CrashContext.runtime-xml, AC2.log
    // No anti-cheat, the launcher's default sizes. Only kBuilds (anyBuild false): the four views patch ACC's code at
    // addresses read from that build (abi.h), so on any other the adapter turns Sim-QVFR off for the launch and the
    // launcher says "ACC was updated ... Sim-QVFR stays off" (preflight.cpp). (Earlier the API route ran on any
    // build: true.)
    nullptr, nullptr, {}, false,
    simqvfr::games::QvfrImage::SeparateViews,  // adapter.cpp qvfr_separate_views
    false,  // quietGameOutput
    false,  // fingerprinted
    // launchExe: started as Steam starts ACC, through acc.exe in the game's root (Unreal's BootstrapPackagedGame, which
    // starts AC2-Win64-Shipping.exe with the same arguments and waits for it). Wheel software such as Simagic SimPro
    // only sees ACC running while acc.exe runs (issue 151).
    L"..\\..\\..\\acc.exe",
};

}  // namespace acc
