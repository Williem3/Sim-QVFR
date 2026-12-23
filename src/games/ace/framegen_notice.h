// Frame generation on ACE's multi-view path takes its inputs at ACE's DLSS call: under ACE's MSAA or its FSR no DLSS
// evaluates, so no frames are generated. The pure rule of the headset notice that says so (focus_images.cpp): shown
// when it starts, again only after it cleared and came back. Tested offline (tests/ace_dlaa_notice_test.cpp).
#pragma once

#include <cstdint>

#include "../../i18n.h"

namespace ace {

// The notice's text (the overlay translates each line by its English).
inline constexpr const wchar_t* kNoticeFramegenTitle = I18N(L"Frame generation: no frames now");
inline constexpr const wchar_t* kNoticeFramegenLine =
    I18N(L"Frame generation needs the game's DLSS (DLAA): no frames are generated now.");

// Frame generation asked, the multi-view drawing, no DLSS of ACE's evaluating, and its MSAA or its FSR seen running.
inline bool framegen_without_dlss(bool framegen, bool drawing, bool dlssSeen, bool msaa, bool fsr) {
    return framegen && drawing && !dlssSeen && (msaa || fsr);
}

enum class FramegenNoticeEvent { kNone, kFire, kClear };
struct FramegenNoticeState {
    bool on = false;
    uint64_t fired = 0;  // times it started (the log's count)
};
// kFire when it starts (the notice and a log line), kClear when it ends (a log line, no notice).
inline FramegenNoticeEvent framegen_notice_step(FramegenNoticeState& s, bool on) {
    if (on == s.on) return FramegenNoticeEvent::kNone;
    s.on = on;
    if (!on) return FramegenNoticeEvent::kClear;
    ++s.fired;
    return FramegenNoticeEvent::kFire;
}

}  // namespace ace
