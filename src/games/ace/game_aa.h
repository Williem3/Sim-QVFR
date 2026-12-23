// ACE's own anti-aliasing as the mod reads it from counters a few times a second (focus_images.cpp): whether ACE's DLSS
// stopped evaluating while the multi-view draws, and the word the headset menu gets (SqvfrFocusDlssState::gameAa). Pure,
// tested offline (tests/ace_dlaa_notice_test.cpp).
#pragma once

#include <cstdint>

#include "../../mod_api/mod_api.h"

namespace ace {

// How long no DLSS of ACE's may evaluate, the multi-view drawing at every check, before it counts: three times the 2 s
// window the mod's other reads call "running" (live_eyes.h live_running), so a start, a load or a pause where the
// multi-view draws a few seconds before ACE's DLSS evaluates again doesn't count.
inline constexpr uint64_t kNoDlssHoldMs = 6000;

enum class NoDlss : uint8_t {
    kDlss,        // ACE's DLSS evaluated since the last check
    kNotDrawing,  // the multi-view drew nothing since the last check (a pause, a load, the first reading)
    kWaiting,     // drawing with no DLSS, for less than the hold
    kHeld,        // drawing with no DLSS, at every check for the hold or longer
};
struct NoDlssWatch {
    bool any = false, timing = false;
    uint64_t draws = 0, evals = 0, sinceMs = 0;
};
// One check: the multi-view's doubled draws and ACE's DLSS evaluations as counted now (each a running total). The first
// reading is a baseline; any evaluation, or a check with no draws, starts the hold over.
inline NoDlss no_dlss_step(NoDlssWatch& w, uint64_t draws, uint64_t evals, uint64_t nowMs,
                           uint64_t holdMs = kNoDlssHoldMs) {
    if (!w.any) {
        w = {true, false, draws, evals, 0};
        return NoDlss::kNotDrawing;
    }
    const bool drew = draws != w.draws, evaluated = evals != w.evals;
    w.draws = draws, w.evals = evals;
    if (evaluated || !drew) {
        w.timing = false;
        return evaluated ? NoDlss::kDlss : NoDlss::kNotDrawing;
    }
    if (!w.timing) w.timing = true, w.sinceMs = nowMs;
    return nowMs - w.sinceMs >= holdMs ? NoDlss::kHeld : NoDlss::kWaiting;
}

// ACE's FSR as the focus FSR handover ([experiment] ace_focus_fsr, fsr_focus.h) reads it: off (the key, or no
// handover running), its dispatches at Native AA, or below it (the focus views stop).
enum class FsrFocus : uint8_t { kOff, kNative, kBelow };

// The menu's word: MSAA while its resolves are counted, DLSS while it evaluates; the FSR handover's own state (ACE's FSR
// dispatches seen within 2 s, no DLSS of ACE's: direct evidence, no hold) says Native AA or below it; else FSR only when
// the game's own FSR upscale dispatches are seen (the FSR hook: ace_fsr_watch=1) with no DLSS held; else not said (an
// FSR DLL loaded proves nothing: the core's own focus AA loads one).
inline int32_t game_aa_of(bool msaa, bool dlssSeen, NoDlss noDlss, bool gameFsrCalls, FsrFocus fsr = FsrFocus::kOff) {
    if (msaa) return SQVFR_GAME_AA_MSAA;
    if (dlssSeen) return SQVFR_GAME_AA_DLSS;
    if (fsr == FsrFocus::kNative) return SQVFR_GAME_AA_FSR_NATIVE;
    if (fsr == FsrFocus::kBelow) return SQVFR_GAME_AA_FSR_BELOW;
    if (gameFsrCalls && noDlss == NoDlss::kHeld) return SQVFR_GAME_AA_FSR;
    return SQVFR_GAME_AA_UNKNOWN;
}

}  // namespace ace
