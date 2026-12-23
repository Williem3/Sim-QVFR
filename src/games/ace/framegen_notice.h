// Frame generation on ACE's multi-view path takes its eyes' inputs at ACE's DLSS call or at its FSR dispatch at Native
// AA: with neither (its MSAA, its anti-aliasing off) no frames are generated. The pure rules of the headset notice that
// says so (focus_images.cpp), on the hold the other notices share (notice_hold.h), and of which hand-over can give the
// inputs at the start. Tested offline (tests/ace_dlaa_notice_test.cpp).
#pragma once

#include <cstdint>

#include "../../i18n.h"
#include "game_aa.h"
#include "notice_hold.h"

namespace ace {

// The notice's text (the overlay translates each line by its English).
inline constexpr const wchar_t* kNoticeFramegenTitle = I18N(L"Frame generation: no frames now");
inline constexpr const wchar_t* kNoticeFramegenLine =
    I18N(L"Frame generation needs the game's DLSS at DLAA or its FSR at Native AA: no frames are generated now.");

// Which hand-over can give frame generation its eyes' inputs: our observer after ACE's DLSS (focus_aa_dlss) or ACE's
// FSR's (ace_focus_fsr). Null: one of them; else why neither.
inline const char* framegen_eyes_missing(bool dlssObserver, bool fsrHandOver) {
    return dlssObserver || fsrHandOver
               ? nullptr
               : "neither our observer after ACE's DLSS (focus_aa_dlss) nor ACE's FSR hand-over "
                 "(ace_focus_fsr) runs";
}
// ... the rule before it (the tests' control): our observer after ACE's DLSS only.
inline const char* framegen_eyes_missing_before(bool dlssObserver, bool) {
    return dlssObserver ? nullptr : "focus_aa_dlss=0";
}

// The notice on the shared hold: judged only while frame generation's inputs are asked and the multi-view draws
// (`now` not kNotDrawing: a pause or a load neither fires nor clears it); wrong while no DLSS of ACE's evaluates and its
// FSR isn't handed at Native AA (`fsrNative`).
inline HeldNoticeEvent framegen_notice_held(HeldNoticeState& s, bool framegen, NoDlss now, bool fsrNative,
                                            uint64_t nowMs) {
    return held_notice_step(s, framegen && now != NoDlss::kNotDrawing, now != NoDlss::kDlss && !fsrNative, nowMs);
}

// The rule before it (the tests' control): ACE's DLSS only, shown once.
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
