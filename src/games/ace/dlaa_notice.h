// ACE's multi-view path needs its DLSS at DLAA: below it (Quality, Balanced, Performance...) ACE draws its eyes into
// render-size targets the core makes no focus views in, so the focus view and frame generation stop. The pure rule of
// the headset notice that says so (focus_images.cpp), tested offline (tests/ace_dlaa_notice_test.cpp).
#pragma once

#include <cstdint>

#include "../../i18n.h"
#include "notice_hold.h"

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
// still running (none for 2 s: ACE's DLSS is off, nothing to say here; the notice passes `evaluating` true and judges
// running on its own).
inline bool dlss_below_output(bool seen, unsigned w, unsigned h, unsigned outW, unsigned outH, bool evaluating) {
    return seen && evaluating && w && h && outW && outH && (w < outW || h < outH);
}

// The notice's rule: the hold the FSR notice shares (notice_hold.h), `wrong` ACE's DLSS below its output and `running`
// its evaluations (a menu or a load, where nothing evaluates, neither fires nor clears it: no flapping on a
// menu-to-track trip). kFire once below has stood the hold (the notice and a log line), kRepeat each minute while it
// stays (the notice again, no log), kClear once DLAA has stood kNoticeClearMs (a short "back" notice and a log line).
using DlaaNoticeEvent = HeldNoticeEvent;
using DlaaNoticeState = HeldNoticeState;
inline DlaaNoticeEvent dlaa_notice_step(DlaaNoticeState& s, bool running, bool below, uint64_t nowMs) {
    return held_notice_step(s, running, below, nowMs);
}

}  // namespace ace
