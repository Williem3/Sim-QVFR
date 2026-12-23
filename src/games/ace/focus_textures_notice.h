// Focus textures ([experiment] ace_multiview_focus_textures): the core draws a focus size past what the eye holds into
// textures of its own size, made past the memory guard (SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD) or, when a creation
// fails, falls back to slice 1's smaller size (SQVFR_MV12_FOCUS_TEXTURES_FAILED). The headset notice that says so
// (focus_images.cpp) and its pure rule, tested offline (tests/ace_dlaa_notice_test.cpp). A set past the guard within the
// once-a-minute gap is held, then shown at the gap's end if it still holds.
#pragma once

#include <cstdint>

#include "../../i18n.h"

namespace ace {

// The notices' text (the overlay translates each line by its English).
inline constexpr const wchar_t* kNoticeFocusMemoryTitle = I18N(L"Focus size needs more video memory");
inline constexpr const wchar_t* kNoticeFocusMemoryLine =
    I18N(L"The focus size needs more video memory than is free: it may stutter. A lower focus density helps.");
inline constexpr const wchar_t* kNoticeFocusFailedTitle = I18N(L"Focus size too large for video memory");
inline constexpr const wchar_t* kNoticeFocusFailedLine =
    I18N(L"The focus view is drawn smaller: there wasn't enough video memory. Lower the focus density.");

// kMemoryLate: a set made past the guard while the gap held the notice back, shown once the gap ended because the focus
// textures are still past it; kMemoryDropped: the same, no longer past it then (nothing shown, a log line).
enum class FocusTexturesNotice { kNone, kMemory, kFailed, kMemoryLate, kMemoryDropped };
// The core's counters, read a few times a second, and the memory now (focus_images.cpp).
struct FocusTexturesReading {
    uint64_t past = 0, failed = 0;
    uint64_t made = 0;  // focus texture sets made (SQVFR_MV12_FOCUS_TEXTURES_MADE)
    // sizeCause (appended 2026-12-22): the set past the guard was the focus size's doing (a size just sent, or at
    // DLAA); false (a mode below DLAA made its own set): no memory notice, the failure's still said.
    bool sizeCause = true;
    bool memoryKnown = false, memoryPast = false;  // the process's usage over the guard (or the OS's budget) now
};
// The core's two counters since the last check: a failure first (the focus view is smaller), else a set made past the
// guard. At most one notice every `gapMs` (a slider drag makes one set at its end; a retry fails every 300 frames). A
// set past the guard within the gap is held, not dropped: at the gap's end it is shown once if the focus textures are
// still past the guard (no set made since without a past one, and the memory, when known, still over the guard), else
// dropped. Nothing again while nothing changes; a later set past the guard follows the same rule.
struct FocusTexturesNoticeState {
    uint64_t past = 0, failed = 0;
    uint64_t shownAtMs = 0;
    bool shown = false;
    bool held = false;
    uint64_t heldSinceMs = 0, heldMade = 0;
    uint64_t heldMs = 0;  // at kMemoryLate / kMemoryDropped: how long the gap held it (the log's)
};
constexpr uint64_t kNoticeSizeCauseMs = 5000;
inline FocusTexturesNotice focus_textures_notice_step(FocusTexturesNoticeState& s, const FocusTexturesReading& r,
                                                      uint64_t nowMs, uint64_t gapMs = 60000) {
    const bool morePast = r.past > s.past && r.sizeCause, moreFailed = r.failed > s.failed;
    s.past = r.past;
    s.failed = r.failed;
    const bool inGap = s.shown && nowMs - s.shownAtMs < gapMs;
    if (morePast || moreFailed) {
        if (!inGap) {
            s.shown = true, s.held = false;
            s.shownAtMs = nowMs;
            return moreFailed ? FocusTexturesNotice::kFailed : FocusTexturesNotice::kMemory;
        }
        if (morePast) {  // (held for the gap's end, the set it came with remembered)
            if (!s.held) s.heldSinceMs = nowMs;
            s.held = true, s.heldMade = r.made;
        }
        return FocusTexturesNotice::kNone;
    }
    if (!s.held || inGap) return FocusTexturesNotice::kNone;
    s.held = false;
    s.heldMs = nowMs - s.heldSinceMs;
    const bool stillPast = r.made == s.heldMade && (!r.memoryKnown || r.memoryPast);
    if (!stillPast) return FocusTexturesNotice::kMemoryDropped;
    s.shown = true;
    s.shownAtMs = nowMs;
    return FocusTexturesNotice::kMemoryLate;
}
// (the counters alone, as before the reading: no sets counted, the memory not known)
inline FocusTexturesNotice focus_textures_notice_step(FocusTexturesNoticeState& s, uint64_t past, uint64_t failed,
                                                      uint64_t nowMs, uint64_t gapMs = 60000, bool sizeCause = true) {
    FocusTexturesReading r;
    r.past = past, r.failed = failed, r.sizeCause = sizeCause;
    return focus_textures_notice_step(s, r, nowMs, gapMs);
}

}  // namespace ace
