// Assetto Corsa's mod, 0.9.0: what a player's launch decides and says, its pure parts (the tests run them alone). Built
// with the SDK alone.
//
// Before QVFR starts (qvfr_start: refused there, the game renders as without Sim-QVFR at the native size and the headset
// shows "Sim-QVFR is off" with the reason):
//  - Custom Shaders Patch (CSP) not installed: every run of this mod was with CSP (0.2.11); stock Assetto Corsa draws
//    each eye in its own pass too (the recon's acs.pdb names) but its passes, its shaders and its post were never
//    measured, so the mod doesn't start there (`ac_without_csp`, ini only, a developer's: try it anyway).
//  - CSP's single-pass stereo on (vr_tweaks.ini [SINGLE_PASS_STEREO_REAL] ENABLED on a newer CSP, else [BASIC] ENABLED
//    and [SINGLE_PASS_STEREO] ENABLED; the player's file in Documents over CSP's defaults): one pass draws both eyes
//    by CSP's own instancing, and its vertex shaders read their eye at constant buffer slot 8, the slot the mod's twins
//    take (0.4.0: 93 of 94 refused twins were those variants).
//  - The multi-view shader service not installed (the core's log says why): no focus view can be drawn.
// During a session (QVFR given up for that session: the second view no longer drawn, nothing composed, the game's eyes
// shown as drawn, at the periphery's size until the next race start; "Sim-QVFR is off" once):
//  - the eye's scene target or its depth not widened (D3D11 refused the wider texture, low graphics memory, or the
//    textures were made before the rule was armed);
//  - eyes found but no frame composed in the session's first kGiveUpSceneFrames scene frames.
// What is NOT a give-up: a post chain W4 doesn't recognise (W3's colour transfer instead, said once per reason), NVIDIA's
// multi-view rendering refused (instancing from that draw on), the room capped by the VRAM rule (a live size that
// doesn't fit is drawn at the largest density that does).
#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>

#include "csp_setup.h"
#include "mod_w0_logic.h"

namespace acmod {

// Why QVFR can't start on this setup (empty: it can). `isGame`: the process is acs.exe (the checks read the game's
// folder; a test program isn't the game). `withoutCsp`: ac_without_csp 1. `multiView`: the service installed.
inline std::string ac_refusal(bool isGame, const CspSetup& c, bool withoutCsp, bool multiView) {
    if (!multiView)
        return "the multi-view shader service couldn't be installed (the core's log says why): no focus view can be drawn";
    if (!isGame)
        return "";
    if (!c.installed && !withoutCsp)
        return "Custom Shaders Patch isn't installed (no dwrite.dll and extension folder in the game's folder): this mod "
               "runs with CSP only (stock Assetto Corsa was never measured; ac_without_csp=1 tries it)";
    if (csp_single_pass(c))
        return printf_string(
            "Custom Shaders Patch's single-pass stereo is on (vr_tweaks.ini %s=1): one pass draws both "
            "eyes and its shaders take the slot the focus view needs; turn it off in Content Manager "
            "(Settings, Custom Shaders Patch, VR tweaks) for Sim-QVFR",
            csp_sps_key(c));
    return "";
}

// ---- Giving up during a session ----

inline constexpr uint64_t kGiveUpSceneFrames = 600;

// Why the session gives QVFR up (empty: it doesn't). `widenedKnown`: the eyes' scene was bound once (the widened state
// read); `scene` / `depth`: widened; `sceneFrames` / `composed`: the session's; `refusal`: the first reason a frame
// wasn't composed.
inline std::string ac_give_up(bool qvfr, bool widenedKnown, bool scene, bool depth, uint64_t sceneFrames,
                              uint64_t composed, const std::string& refusal) {
    if (!qvfr)
        return "";
    if (widenedKnown && scene != depth)
        return std::string("only the eye's ") + (scene ? "scene target" : "depth") +
               " was widened (D3D11 refused the other: low graphics memory?): the game's own picture may be broken "
               "this session; lower the periphery resolution or the focus density, and start the race again";
    if (widenedKnown && !scene && !depth)
        return "the eye's scene target and depth weren't widened (D3D11 refused the wider textures, or they were made "
               "before the rule was armed): no room for the focus view this session";
    if (sceneFrames >= kGiveUpSceneFrames && composed == 0)
        return printf_string("no frame composed in the session's first %llu scene frames (%s)",
                             static_cast<unsigned long long>(kGiveUpSceneFrames),
                             refusal.empty() ? "no reason said" : refusal.c_str());
    return "";
}

// ---- The health line (a player's launch: no checks, this line instead) ----

struct AcHealth {
    uint32_t session = 0;
    uint64_t frame = 0, sceneFrames = 0;
    bool sceneWidened = false, depthWidened = false;
    double widenedMiB = 0;
    std::string backend;        // "NVIDIA's multi-view rendering" / "instancing" / "none"
    std::string backendWhy;
    bool fellBack = false;      // NVIDIA's refused this session: instancing since
    uint64_t sceneDraws = 0, doubled = 0, redrawn = 0, eyeAlone = 0;
    uint64_t composed = 0, notComposed = 0;
    std::string firstRefusal;
    uint32_t focusW = 0, focusH = 0, roomW = 0;
    std::string roomBound;
    uint64_t clamps = 0;
    uint64_t views = 0, replayed = 0, transfer = 0;
    std::string transferWhy;    // the reasons, as W4 counts them
    uint64_t unhandled = 0, copiesDropped = 0;
    double boxAgeMs = 0;        // the box's locate's age at the first eye's scene start (mean)
    std::string gaveUp;         // why QVFR was given up this session (empty: not)
};

inline std::string ac_health_text(const AcHealth& h) {
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    std::string s = printf_string(
        "health (session %u, frame %llu, %llu scene frames): %s; widened %s (+%.0f MiB); multi-view %s%s%s; scene "
        "draws to the focus view %.1f%% (doubled %.1f%%, redrawn %.1f%%, eye alone %llu); composed %llu, not %llu%s; the "
        "focus view %ux%u in a room %u wide (%s), clamped frames %llu; the focus picture by the game's post %llu of %llu "
        "(the colour transfer %llu%s); the box %.1f ms old at the eye; errors: size readers without a twin %llu, copies "
        "dropped %llu",
        h.session, u(h.frame), u(h.sceneFrames), h.gaveUp.empty() ? "QVFR on" : ("QVFR GIVEN UP: " + h.gaveUp).c_str(),
        h.sceneWidened && h.depthWidened ? "yes" : h.sceneWidened || h.depthWidened ? "PARTLY" : "NO", h.widenedMiB,
        h.backend.c_str(), h.backendWhy.empty() ? "" : (" (" + h.backendWhy + ")").c_str(),
        h.fellBack ? ", NVIDIA's refused this session: instancing since" : "", pct(h.doubled + h.redrawn, h.sceneDraws),
        pct(h.doubled, h.sceneDraws), pct(h.redrawn, h.sceneDraws), u(h.eyeAlone), u(h.composed), u(h.notComposed),
        h.firstRefusal.empty() ? "" : (" (first reason: " + h.firstRefusal + ")").c_str(), h.focusW, h.focusH, h.roomW,
        h.roomBound.empty() ? "?" : h.roomBound.c_str(), u(h.clamps), u(h.replayed), u(h.views), u(h.transfer),
        h.transfer && !h.transferWhy.empty() ? (": " + h.transferWhy).c_str() : "", h.boxAgeMs, u(h.unhandled),
        u(h.copiesDropped));
    return s;
}

}  // namespace acmod
