// Frame generation on ACE's multi-view path takes its eyes' inputs at ACE's DLSS call or at its FSR dispatch at Native
// AA: with neither (its MSAA, its anti-aliasing off), or with no eye inputs reaching the core, no frames are generated.
// The pure rules of the headset notice that says so (focus_images.cpp) and of which hand-over gives the inputs at the
// start. Tested offline (tests/ace_dlaa_notice_test.cpp).
#pragma once

#include <cstdint>

#include "../../i18n.h"
#include "game_aa.h"

namespace ace {

// The notice's text (the overlay translates each line by its English).
inline constexpr const wchar_t* kNoticeFramegenTitle = I18N(L"Frame generation: no frames now");
inline constexpr const wchar_t* kNoticeFramegenLine =
    I18N(L"Frame generation needs the game's DLSS at DLAA or its FSR at Native AA: no frames are generated now.");

// Which hand-over gives frame generation its eyes' inputs at the start. Our observer after ACE's DLSS (`dlssKey`:
// focus_aa_dlss on) carries them as before. With it off by the key on a PC with an NVIDIA adapter, where it could run,
// the multi-view path can't hand vectors under ACE's DLSS: the start stays as before (the replay by default, its NGX
// hooks copying ACE's DLSS vectors). ACE's FSR hand-over (`fsrKey`: ace_focus_fsr) carries them alone only on a PC with
// no NVIDIA adapter (`nvidiaPresent` false: ACE has no DLSS there, so our observer can never run). Null: asked; else why
// not (the start's line).
inline const char* framegen_eyes_missing(bool dlssKey, bool nvidiaPresent, bool fsrKey) {
    if (dlssKey) return nullptr;
    if (nvidiaPresent) return "focus_aa_dlss=0";
    return fsrKey ? nullptr : "focus_aa_dlss=0 and ace_focus_fsr=0 (no hand-over for this PC's FSR)";
}
// ... the rule before it (the tests' control, kept as documentation): our observer after ACE's DLSS only.
inline const char* framegen_eyes_missing_before(bool dlssKey, bool, bool) {
    return dlssKey ? nullptr : "focus_aa_dlss=0";
}
// After the start: the inputs stay asked while our observer after ACE's DLSS started, or ACE's FSR hand-over started on
// a PC with no NVIDIA adapter (the only case it carries them alone).
inline bool framegen_eyes_started(bool dlssObserver, bool fsrHandOver, bool nvidiaPresent) {
    return dlssObserver || (fsrHandOver && !nvidiaPresent);
}

// The notice's rule: what it judges each check (a few times a second), shown once the wrong state has stood the hold.
// `wrong`: no DLSS of ACE's evaluating and its FSR not handed at Native AA, or no eye inputs copied by the core lately
// (framegen_caps: whatever upscaler ACE runs). Not repeated while it stands; cleared at once when the state is right
// again or frame generation is off (a log line, no notice), so turning it on again with the state still wrong shows it
// once more. The hold counts drawing checks with the state wrong, frame generation on or off; a check with no drawing
// (a pause, a load) starts it over and neither fires nor clears.
enum class FramegenNoticeEvent { kNone, kFire, kClear };
struct FramegenNoticeState {
    bool shown = false;
    uint64_t fired = 0;       // times it was shown (the log's count)
    uint64_t wrongSince = 0;  // the first drawing check with the state wrong (0: none)
};
inline FramegenNoticeEvent framegen_notice_judge(FramegenNoticeState& s, bool framegen, bool drawing, bool wrong,
                                                 uint64_t nowMs, uint64_t holdMs = kNoDlssHoldMs) {
    if (!drawing || !wrong)
        s.wrongSince = 0;
    else if (!s.wrongSince)
        s.wrongSince = nowMs;
    if (!framegen || (drawing && !wrong)) {
        if (!s.shown) return FramegenNoticeEvent::kNone;
        s.shown = false;
        return FramegenNoticeEvent::kClear;
    }
    if (!drawing || s.shown || !s.wrongSince || nowMs - s.wrongSince < holdMs) return FramegenNoticeEvent::kNone;
    s.shown = true;
    ++s.fired;
    return FramegenNoticeEvent::kFire;
}
// What is wrong, for the log line (`dlss` ACE's DLSS evaluating, `fsrNative` its FSR handed at Native AA, `dlssObserver`
// our observer after it running, `eyesCopied` the core's eye copies within its window).
inline const char* framegen_notice_why(bool dlss, bool fsrNative, bool dlssObserver, bool eyesCopied) {
    if (!dlss && !fsrNative) return "neither ACE's DLSS evaluating nor its FSR handed at Native AA (its MSAA, or off)";
    if (dlss && !dlssObserver)
        return "ACE's DLSS evaluates but our observer after it doesn't run: its eye inputs never reach the core";
    if (!eyesCopied)
        return "no eye inputs copied by the core (its \"framegen: eye E's inputs not copied\" lines say why)";
    return "none";
}

// The rule before it (the tests' control): ACE's DLSS only, its hold from no_dlss_step.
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
