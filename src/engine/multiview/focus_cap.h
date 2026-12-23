// The focus views drawn smaller than asked: without focus textures they live in slice 1, which holds at most the eye's
// own size (logic_views.h focus_size). The pure rule of when the core's log says the cap changed and when the headset
// notice says it: the first cap under the game's MSAA in a session only (a cap while focus textures are being made is
// a moment, not worth a notice). Tested offline (tests/settings_menu_test.cpp).
#pragma once

#include <cstdint>

#include "i18n.h"

namespace simqvfr::mv12 {

// The notice's text (the menu's size note says the same line).
inline constexpr const wchar_t* kFocusCapNoticeTitle = I18N(L"Focus views at the eye's own size");
inline constexpr const wchar_t* kFocusCapMsaaLine =
    I18N(L"MSAA: the focus views can't be larger than the eye's own size yet. Drawn at {size}.");

struct FocusCapState {
    bool capped = false, msaa = false;
    uint32_t askedW = 0, askedH = 0, drawnW = 0, drawnH = 0;
    bool noticed = false;  // the session's one notice shown
};
struct FocusCapStep {
    bool changed = false;  // the log line: on (asked, drawn, why) or off
    bool notice = false;   // the headset notice: the session's first cap under MSAA
};
inline FocusCapStep focus_cap_step(FocusCapState& s, bool capped, uint32_t askedW, uint32_t askedH, uint32_t drawnW,
                                   uint32_t drawnH, bool msaa) {
    if (!capped) askedW = askedH = drawnW = drawnH = 0, msaa = false;
    FocusCapStep step;
    step.changed = capped != s.capped || msaa != s.msaa || askedW != s.askedW || askedH != s.askedH ||
                   drawnW != s.drawnW || drawnH != s.drawnH;
    s.capped = capped, s.msaa = msaa;
    s.askedW = askedW, s.askedH = askedH, s.drawnW = drawnW, s.drawnH = drawnH;
    if (capped && msaa && !s.noticed) step.notice = s.noticed = true;
    return step;
}

}  // namespace simqvfr::mv12
