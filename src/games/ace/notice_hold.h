// The hold that ACE's "wrong upscaler mode" headset notices share (DLSS below DLAA: dlaa_notice.h; FSR below Native
// AA: fsr_focus.h). Pure, tested offline (tests/ace_fsr_focus_test.cpp, tests/ace_dlaa_notice_test.cpp).
#pragma once

#include <cstdint>

namespace ace {

// Shown once the wrong mode has stood kNoticeHoldMs with the upscaler running at every check, again each minute while it
// stays, cleared only once the right mode has stood kNoticeClearMs. A check where the upscaler doesn't run (a menu or a
// load: nothing evaluates or dispatches) neither fires nor clears it, so a menu-to-track trip doesn't flap it.
inline constexpr uint64_t kNoticeHoldMs = 6000, kNoticeClearMs = 2000, kNoticeRepeatMs = 60000;
inline constexpr uint32_t kNoticeLines = 8;  // the log lines of a session, per notice
enum class HeldNoticeEvent { kNone, kFire, kRepeat, kClear };
struct HeldNoticeState {
    bool shown = false;
    uint64_t wrongSince = 0, rightSince = 0, shownAtMs = 0;
    uint64_t fired = 0;
    uint64_t stoodMs = 0;  // at kFire / kClear: how long the wrong / right mode had stood (the log's)
    uint32_t lines = 0;    // log lines said (the caller's: kNoticeLines at most)
};
inline HeldNoticeEvent held_notice_step(HeldNoticeState& s, bool running, bool wrong, uint64_t nowMs) {
    if (!running) {  // (nothing to judge: the hold and the clear start over)
        s.wrongSince = s.rightSince = 0;
        return HeldNoticeEvent::kNone;
    }
    if (wrong) {
        s.rightSince = 0;
        if (!s.wrongSince) s.wrongSince = nowMs;
        if (!s.shown && nowMs - s.wrongSince >= kNoticeHoldMs) {
            s.shown = true, s.shownAtMs = nowMs, ++s.fired, s.stoodMs = nowMs - s.wrongSince;
            return HeldNoticeEvent::kFire;
        }
        if (s.shown && nowMs - s.shownAtMs >= kNoticeRepeatMs) {
            s.shownAtMs = nowMs;
            return HeldNoticeEvent::kRepeat;
        }
        return HeldNoticeEvent::kNone;
    }
    s.wrongSince = 0;
    if (!s.shown) return HeldNoticeEvent::kNone;
    if (!s.rightSince) s.rightSince = nowMs;
    if (nowMs - s.rightSince < kNoticeClearMs) return HeldNoticeEvent::kNone;
    s.shown = false, s.stoodMs = nowMs - s.rightSince, s.rightSince = 0;
    return HeldNoticeEvent::kClear;
}

}  // namespace ace
