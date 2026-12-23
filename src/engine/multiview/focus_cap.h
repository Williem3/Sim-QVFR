// The focus views drawn smaller than asked: without focus textures they live in slice 1, which holds at most the eye's
// own size (logic_views.h focus_size). The pure rule of when the cap is published (the menu), when the core's log says it
// changed, and when the headset notice says it: the first cap under the game's MSAA in a session only. Tested offline
// (tests/settings_menu_test.cpp).
#pragma once

#include <cstdint>

#include "i18n.h"

namespace simqvfr::mv12 {

// The notice's text (the menu's size note says the same line).
inline constexpr const wchar_t* kFocusCapNoticeTitle = I18N(L"Focus views at the eye's own size");
inline constexpr const wchar_t* kFocusCapMsaaLine =
    I18N(L"MSAA: the focus views can't be larger than the eye's own size yet. Drawn at {size}.");

// A cap whose reason is a moment (the focus textures for a new size not made yet, no device yet) counts only once it has
// stood this long: ten times the textures' 500 ms settle (compSettleMs), so a live size change past the eye's size,
// settled and made, never reads as a cap.
inline constexpr uint64_t kFocusCapStandMs = 5000;

struct FocusCapState {
    bool capped = false, msaa = false;
    uint32_t askedW = 0, askedH = 0, drawnW = 0, drawnH = 0;
    bool noticed = false;  // the session's one notice shown
    bool waiting = false;  // a momentary cap running since waitSinceMs
    uint64_t waitSinceMs = 0;
};
struct FocusCapStep {
    bool capped = false;   // the cap as published (the menu's state)
    bool changed = false;  // the log line: on (asked, drawn, why) or off
    bool notice = false;   // the headset notice: the session's first cap under MSAA
};
inline FocusCapStep focus_cap_step(FocusCapState& s, bool capped, bool momentary, uint32_t askedW, uint32_t askedH,
                                   uint32_t drawnW, uint32_t drawnH, bool msaa, uint64_t nowMs,
                                   uint64_t standMs = kFocusCapStandMs) {
    if (capped && momentary) {
        if (!s.waiting) s.waiting = true, s.waitSinceMs = nowMs;
        capped = nowMs - s.waitSinceMs >= standMs;
    } else {
        s.waiting = false;
    }
    if (!capped) askedW = askedH = drawnW = drawnH = 0, msaa = false;
    FocusCapStep step;
    step.capped = capped;
    step.changed = capped != s.capped || msaa != s.msaa || askedW != s.askedW || askedH != s.askedH ||
                   drawnW != s.drawnW || drawnH != s.drawnH;
    s.capped = capped, s.msaa = msaa;
    s.askedW = askedW, s.askedH = askedH, s.drawnW = drawnW, s.drawnH = drawnH;
    if (capped && msaa && !s.noticed) step.notice = s.noticed = true;
    return step;
}

}  // namespace simqvfr::mv12
