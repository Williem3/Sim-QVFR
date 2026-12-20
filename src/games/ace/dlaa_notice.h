// ACE's multi-view path needs its DLSS at DLAA: below it (Quality, Balanced, Performance...) ACE draws its eyes into
// render-size targets the core makes no focus views in, so the focus view and frame generation stop. The pure rule of
// the headset notice that says so (focus_images.cpp), tested offline (tests/ace_dlaa_notice_test.cpp).
#pragma once

#include <cstdint>

#include "../../i18n.h"

namespace ace {

// The notice's text (the overlay translates each line by its English).
inline constexpr const wchar_t* kNoticeDlaaTitle = I18N(L"Focus view off: ACE's DLSS isn't at DLAA");
inline constexpr const wchar_t* kNoticeDlaaLine1 =
    I18N(L"The focus view and frame generation need ACE's DLSS at DLAA.");
inline constexpr const wchar_t* kNoticeDlaaLine2 =
    I18N(L"Set DLSS to DLAA in ACE, or turn off Four views on the launcher's Game tab.");
inline constexpr const wchar_t* kNoticeDlaaBackTitle = I18N(L"ACE's DLSS at DLAA again");
inline constexpr const wchar_t* kNoticeDlaaBackLine = I18N(L"The focus view and frame generation are back.");

// ACE's DLSS renders its eyes below its output: its last feature made smaller than its output, and its evaluations
// still running (none for 2 s: ACE's DLSS is off, nothing to say here).
inline bool dlss_below_output(bool seen, unsigned w, unsigned h, unsigned outW, unsigned outH, bool evaluating) {
    return seen && evaluating && w && h && outW && outH && (w < outW || h < outH);
}

enum class DlaaNoticeEvent { kNone, kFire, kRepeat, kClear };
struct DlaaNoticeState {
    bool below = false;
    uint64_t shownAtMs = 0;
    uint64_t fired = 0;  // times it went below (the log's count)
};
// One check: kFire when it goes below (the notice and the log line), kRepeat every `repeatMs` while it stays below (the
// notice again, no log), kClear when it is back at DLAA (a short "back" notice replaces it, and a log line).
inline DlaaNoticeEvent dlaa_notice_step(DlaaNoticeState& s, bool below, uint64_t nowMs, uint64_t repeatMs = 60000) {
    if (below && !s.below) {
        s.below = true;
        s.shownAtMs = nowMs;
        ++s.fired;
        return DlaaNoticeEvent::kFire;
    }
    if (below && nowMs - s.shownAtMs >= repeatMs) {
        s.shownAtMs = nowMs;
        return DlaaNoticeEvent::kRepeat;
    }
    if (!below && s.below) {
        s.below = false;
        return DlaaNoticeEvent::kClear;
    }
    return DlaaNoticeEvent::kNone;
}

}  // namespace ace
