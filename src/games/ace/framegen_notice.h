// Frame generation on ACE's multi-view path takes its inputs at ACE's DLSS call: with no DLSS of ACE's evaluating (its
// MSAA, its FSR, or its anti-aliasing off) no frames are generated. The pure rule of the headset notice that says so
// (focus_images.cpp): shown once the no-DLSS hold stands (game_aa.h), again only after it cleared and came back. Tested
// offline (tests/ace_dlaa_notice_test.cpp).
#pragma once

#include <cstdint>

#include "../../i18n.h"
#include "game_aa.h"

namespace ace {

// The notice's text (the overlay translates each line by its English).
inline constexpr const wchar_t* kNoticeFramegenTitle = I18N(L"Frame generation: no frames now");
inline constexpr const wchar_t* kNoticeFramegenLine =
    I18N(L"Frame generation needs the game's DLSS (DLAA): no frames are generated now.");

enum class FramegenNoticeEvent { kNone, kFire, kClear };
struct FramegenNoticeState {
    bool shown = false;
    uint64_t fired = 0;  // times it was shown (the log's count)
};
// kFire when the hold stands with frame generation on; kClear (a log line, no notice) when ACE's DLSS evaluates again
// or frame generation is off, so turning it on again with the hold still standing shows it once more. A check with no
// drawing (a pause) clears nothing.
inline FramegenNoticeEvent framegen_notice_step(FramegenNoticeState& s, bool framegen, NoDlss now) {
    if (!framegen || now == NoDlss::kDlss) {
        if (!s.shown) return FramegenNoticeEvent::kNone;
        s.shown = false;
        return FramegenNoticeEvent::kClear;
    }
    if (now != NoDlss::kHeld || s.shown) return FramegenNoticeEvent::kNone;
    s.shown = true;
    ++s.fired;
    return FramegenNoticeEvent::kFire;
}

}  // namespace ace
