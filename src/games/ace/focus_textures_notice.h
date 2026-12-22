// Focus textures ([experiment] ace_multiview_focus_textures): the core draws a focus size past what the eye holds into
// textures of its own size, made past the memory guard (SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD) or, when a creation
// fails, falls back to slice 1's smaller size (SQVFR_MV12_FOCUS_TEXTURES_FAILED). The headset notice that says so
// (focus_images.cpp) and its pure rule, tested offline (tests/ace_dlaa_notice_test.cpp).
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

enum class FocusTexturesNotice { kNone, kMemory, kFailed };
// The core's two counters since the last check: a failure first (the focus view is smaller), else a set made past the
// guard. At most one notice every `gapMs` (a slider drag makes one set at its end; a retry fails every 300 frames).
struct FocusTexturesNoticeState {
    uint64_t past = 0, failed = 0;
    uint64_t shownAtMs = 0;
    bool shown = false;
};
inline FocusTexturesNotice focus_textures_notice_step(FocusTexturesNoticeState& s, uint64_t past, uint64_t failed,
                                                      uint64_t nowMs, uint64_t gapMs = 60000) {
    const bool morePast = past > s.past, moreFailed = failed > s.failed;
    s.past = past;
    s.failed = failed;
    if (!morePast && !moreFailed) return FocusTexturesNotice::kNone;
    if (s.shown && nowMs - s.shownAtMs < gapMs) return FocusTexturesNotice::kNone;
    s.shown = true;
    s.shownAtMs = nowMs;
    return moreFailed ? FocusTexturesNotice::kFailed : FocusTexturesNotice::kMemory;
}

}  // namespace ace
