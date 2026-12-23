// ACE's own FSR handed to the core's focus AA ([experiment] ace_focus_fsr, off by default): with ACE's FSR at Native AA
// each of its upscale dispatches (probe/game_fsr.h's observer) arms the core's FSR on that eye's focus view, so the
// Focus views modes (Native AA down to Performance) are the player's, as under ACE's DLSS at DLAA. Below Native AA the
// focus views stop (ACE's render-size targets get none), with a headset notice. The pure rules (focus_images.cpp uses
// them), tested offline (tests/ace_fsr_focus_test.cpp).
#pragma once

#include <cstdint>

#include "../../i18n.h"
#include "../../probe/game_fsr_focus.h"
#include "game_aa.h"

namespace ace {

// The notice's text, as the DLSS one (dlaa_notice.h; the overlay translates each line by its English).
inline constexpr const wchar_t* kNoticeFsrTitle = I18N(L"Focus view off: ACE's FSR isn't at Native AA");
inline constexpr const wchar_t* kNoticeFsrLine1 =
    I18N(L"Set FSR to Native AA in ACE: the Focus views setting then sets the focus views' own performance.");
inline constexpr const wchar_t* kNoticeFsrLine2 = I18N(L"Or turn off Four views on the launcher's Game tab.");
inline constexpr const wchar_t* kNoticeFsrBackTitle = I18N(L"ACE's FSR at Native AA again");
inline constexpr const wchar_t* kNoticeFsrBackLine = I18N(L"The focus view is back.");

// What became of one of ACE's FSR upscale dispatches (each a line once when it changes, focus_images.cpp).
enum class FsrHand : uint8_t {
    kHanded,     // the core's focus AA armed for that eye
    kBelow,      // ACE's FSR renders below its output: the focus views stop (the notice)
    kFramegen,   // frame generation is on: its inputs under ACE's FSR aren't built yet, nothing handed
    kNoEye,      // which eye the context serves can't be told (its line says why)
    kBadValues,  // its jitter or vector scale not usable (not finite, a zero scale)
    kNotArmed,   // the core didn't arm it (its own lines say why)
};
inline const char* fsr_hand_name(FsrHand h) {
    switch (h) {
        case FsrHand::kHanded:
            return "handed to the core's focus AA";
        case FsrHand::kBelow:
            return "not handed: ACE's FSR renders below its output (not Native AA): the focus views stop";
        case FsrHand::kFramegen:
            return "not handed: frame generation is on (its inputs under ACE's FSR aren't built yet)";
        case FsrHand::kNoEye:
            return "not handed: which eye its context serves can't be told";
        case FsrHand::kBadValues:
            return "not handed: its jitter or vector scale isn't usable";
        case FsrHand::kNotArmed:
            return "not armed by the core (its focus aa lines say why)";
    }
    return "?";
}
// The rule before the handover (ace_focus_fsr off, or a build without it): nothing of ACE's FSR is handed.
inline FsrHand fsr_hand_before(bool, bool, int, bool) {
    return FsrHand::kNotArmed;
}
// The decision before the core is asked (kHanded: ask it).
inline FsrHand fsr_hand(bool below, bool framegen, int eye, bool valuesOk) {
    if (below) return FsrHand::kBelow;
    if (framegen) return FsrHand::kFramegen;
    if (eye < 0) return FsrHand::kNoEye;
    if (!valuesOk) return FsrHand::kBadValues;
    return FsrHand::kHanded;
}

// Which of ACE's upscalers runs now (its DLSS evaluations, its FSR dispatches: each counted running within the window),
// and when it changed from one to the other: the core's focus AA is told then (focus_aa_restart), once per change. A
// stretch with neither keeps the last one known, so DLSS -> nothing (a menu, a load) -> DLSS is no change.
enum class GameUpscaler : uint8_t { kNone, kDlss, kFsr };
struct UpscalerWatch {
    GameUpscaler last = GameUpscaler::kNone;  // the last one seen running
    uint64_t changes = 0;
};
inline GameUpscaler upscaler_now(bool dlssRunning, bool fsrRunning) {
    return dlssRunning ? GameUpscaler::kDlss : fsrRunning ? GameUpscaler::kFsr : GameUpscaler::kNone;
}
// True once per change between two known ones (not the first one seen: nothing ran before it).
inline bool upscaler_changed(UpscalerWatch& w, GameUpscaler now) {
    if (now == GameUpscaler::kNone || now == w.last) return false;
    const bool change = w.last != GameUpscaler::kNone;
    w.last = now;
    w.changes += change ? 1 : 0;
    return change;
}

// The one NGX budget is only for our DLSS features: with ACE's FSR the focus views' upscaler (the core's FSR), a
// focus size or mode is sent without a reservation (its rest still kept).
inline bool ngx_budget_needed(bool ourDlss, bool fsrUpscales) {
    return ourDlss && !fsrUpscales;
}
// ... the rule before it: our DLSS on was enough to reserve.
inline bool ngx_budget_needed_before(bool ourDlss, bool) {
    return ourDlss;
}

// The inputs one of ACE's FSR upscale dispatches hands the core's focus_aa_after_upscaler (its textures as the
// dispatch names them, the told values made the core's, the render size its region). ACE's FSR create flags 0x9 (HDR,
// depth 1 near) are its DLSS's: the start's flags; the reactive mask and exposure stay with ACE's FSR.
inline SqvfrFocusAaInputs fsr_focus_inputs(const simqvfr::game_fsr::DispatchSnap& d, int eye,
                                           const simqvfr::game_fsr::CoreTold& told) {
    SqvfrFocusAaInputs in{sizeof(SqvfrFocusAaInputs)};
    in.list = d.commandList;
    in.eye = eye;
    in.colour = d.resources[0].pointer;
    in.depth = d.resources[1].pointer;
    in.motion = d.resources[2].pointer;
    in.gameOutput = d.resources[6].pointer;
    in.flags = SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_DEPTH_INVERTED | SQVFR_FOCUS_AA_GAME_FSR;
    in.jitter[0] = told.jitter[0], in.jitter[1] = told.jitter[1];
    in.motionScale[0] = told.motionScale[0], in.motionScale[1] = told.motionScale[1];
    in.frameMs = d.frameTimeDelta;
    in.cameraNear = d.cameraNear, in.cameraFar = d.cameraFar, in.fovY = d.fov;
    in.inputSize[0] = d.render.width, in.inputSize[1] = d.render.height;
    return in;
}

// The headset notice while ACE's FSR runs below Native AA: shown once below has stood kFsrNoticeHoldMs with ACE's FSR
// dispatching at every check, again each minute while it stays, cleared only once Native AA has stood
// kFsrNoticeClearMs (a menu or a load, where nothing dispatches, neither fires nor clears it). Its log lines bounded.
inline constexpr uint64_t kFsrNoticeHoldMs = 6000, kFsrNoticeClearMs = 2000, kFsrNoticeRepeatMs = 60000;
inline constexpr uint32_t kFsrNoticeLines = 8;
enum class FsrNoticeEvent { kNone, kFire, kRepeat, kClear };
struct FsrNoticeState {
    bool shown = false;
    uint64_t belowSince = 0, nativeSince = 0, shownAtMs = 0;
    uint64_t fired = 0;
    uint32_t lines = 0;  // log lines said (the caller's: kFsrNoticeLines at most)
};
inline FsrNoticeEvent fsr_notice_step(FsrNoticeState& s, bool running, bool below, uint64_t nowMs) {
    if (!running) {  // (nothing to judge: the hold and the clear start over)
        s.belowSince = s.nativeSince = 0;
        return FsrNoticeEvent::kNone;
    }
    if (below) {
        s.nativeSince = 0;
        if (!s.belowSince) s.belowSince = nowMs;
        if (!s.shown && nowMs - s.belowSince >= kFsrNoticeHoldMs) {
            s.shown = true, s.shownAtMs = nowMs, ++s.fired;
            return FsrNoticeEvent::kFire;
        }
        if (s.shown && nowMs - s.shownAtMs >= kFsrNoticeRepeatMs) {
            s.shownAtMs = nowMs;
            return FsrNoticeEvent::kRepeat;
        }
        return FsrNoticeEvent::kNone;
    }
    s.belowSince = 0;
    if (!s.shown) return FsrNoticeEvent::kNone;
    if (!s.nativeSince) s.nativeSince = nowMs;
    if (nowMs - s.nativeSince < kFsrNoticeClearMs) return FsrNoticeEvent::kNone;
    s.shown = false, s.nativeSince = 0;
    return FsrNoticeEvent::kClear;
}

// The handover's state for the menu (game_aa_of): off with the key off; else from the dispatches seen within the
// window: below when the last ones ran below Native AA, native when they were handed (or would be).
inline FsrFocus fsr_focus_state(bool keyOn, bool running, bool below) {
    if (!keyOn || !running) return FsrFocus::kOff;
    return below ? FsrFocus::kBelow : FsrFocus::kNative;
}

}  // namespace ace
