// Le Mans Ultimate's identity (../game.h). Known by its identity alone so far: the layer only logs there
// (docs/recon-lmu.md). It renders with D3D11 and reaches OpenXR on its own (+XR, a Khronos loader linked into the exe).
#pragma once

#include <iterator>

#include "../game.h"

namespace lmu {

// 1.4.2.0 (Core\Version.txt 1.4200), Steam build; 1.5 (Steam build of early December 2026, its hash from a
// user's 2.0.1 log, where its YEBIS copy and composite matched by checksum: issue 66); 1.5.0.0 (Steam build of
// 2026-12-16, in players' hands with 2.0.5).
inline constexpr const char* kBuilds[] = {"66942337813b301b87d12edfa330f33354a2a4b8cd9b048885cbf77eb6f940cf",
                                          "24cb5ac908a0c377b95853385f86f073cd4170109dbd34ccbbc1d2a40bc603c0",
                                          "1cfbeb123d0314589e18e4bb406278d0112754d6604fca8c3bab11417ad9eccc"};

// Steam starts LMU through EasyAntiCheat's bootstrapper. Sim-QVFR starts the exe itself (offline sessions only), and the
// layer only logs while either of these runs, unless the user chose to run with EAC ([launcher] anticheat=1): then the
// launcher starts the bootstrapper and the layer runs as usual.
inline constexpr const wchar_t* kAntiCheat[] = {L"start_protected_game.exe", L"EasyAntiCheat_EOS.exe", nullptr};

inline constexpr simqvfr::games::GameInfo kGame = {
    "lmu", L"Le Mans Ultimate", L"LMU", L"Le Mans Ultimate.exe", L"Le Mans Ultimate", L"", L"2399420",
    L"+XR",   // its own OpenXR (Steam's "openxr" launch option); +VR is OpenVR
    nullptr,  // OpenXR of its own
    // The helmet overlay (the layer's, over the composed views: crop-aware), the FOV crop (through the located FOV) and
    // NVIDIA multi-view rendering (mvr_pass.h), runtime-composed quad views on a Pimax or Varjo runtime, sharpening, and
    // Sim-QVFR's own DLSS on its views (engine/dlss_views.h; with multi-view), and one eye off (qvfr_frame.cpp: that
    // eye's pass with no focus view, its scene cut to a few pixels, no DLSS), and the focus mask (mvr_pass_focus_mask.h).
    // Live resolution on (the adapter's qvfr_live_resolution: every QVFR run), so the launcher's Resolution and Foveation
    // cards say what the launch size allows, as for the other games. Road focus (mvr_pass_corridor.h).
    {true, true, true, false, true, true, true, true, false, true, true, true, true, false, true, true, false, false,
     false, false, true},  // ..., road focus, the showcase, ..., Sim-QVFR's frame generation
    kBuilds, std::size(kBuilds),
    false,
    nullptr,  // crash reports: BugSplat's, not looked at yet
    kAntiCheat,
    L"start_protected_game.exe",
    {},
    // QVFR on any build (qvfr_frame.cpp "any build"): a game update or the studio's beta and alpha branches run it, and
    // Sim-QVFR's DLSS, from what OpenXR and Direct3D show (nothing read in the game on any build).
    true,
    simqvfr::games::QvfrImage::SeparateViews,  // adapter.cpp qvfr_separate_views
};

}  // namespace lmu
