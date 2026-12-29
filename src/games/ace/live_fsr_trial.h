// Live periphery under ACE's FSR ([experiment] ace_live_fsr_trial, 1 by default, 0 turns it off; read live). ACE's FSR
// at Native AA runs per eye over the launch-size halves it copies out of its atlas and copies its result back at the
// same half, so with the eyes packed into the region the round trip is an identity, as under its DLAA. What the trial
// needs besides: the FSR hook telling ACE's FSR the region's values on a copy of its description
// (probe/game_fsr_live.h) and the core letting ACE's FSR passes through (SqvfrD3D12MultiView::live_upscaler_scope).
// Only then are the mod's FSR hold and its "no DLSS seen" hold lifted; below Native AA, FSR not handed, frame
// generation and the rest stay held. Tested offline (tests/ace_live_eyes_test.cpp). (recon: ace/fsr-focus-and-live)
#pragma once

#include "games/ace/live_eyes.h"

namespace ace {

// The key as the mod reads it ([experiment] ace_live_fsr_trial, read with this default when missing): on unless 0.
inline constexpr unsigned kLiveFsrTrialDefault = 1;
inline bool live_fsr_trial_on(unsigned read) {
    return read != 0;
}

struct LiveFsrFacts {
    bool native = false;         // ACE's FSR at Native AA, its dispatches handed (SQVFR_GAME_AA_FSR_NATIVE)
    bool key = false;            // [experiment] ace_live_fsr_trial not 0 (live_fsr_trial_on)
    bool editor = false;         // the FSR hook's editor in (ace_focus_fsr on, the core's list_eye_region)
    bool scope = false;          // the core offers live_upscaler_scope
    bool regionUnknown = false;  // a dispatch of ACE's FSR in the last second on a list the core had no region for
    bool notNative = false;      // ... or not at the launch eye's native size (render, upscale), within the last second
    bool mvUnknown = false;      // ACE's FSR vector scale neither 1,1 nor its launch eye while live
};

// Why the FSR holds stay (null: lifted), for the mod's one line when it changes.
inline const char* live_fsr_kept(const LiveEyesInputs& in, const LiveFsrFacts& f) {
    if (!in.fsr) return "ACE's FSR isn't running";
    if (!f.native) return "ACE's FSR isn't at Native AA with its dispatches handed to the focus AA";
    if (!f.key) return "the trial key is off (ace_live_fsr_trial=0)";
    if (!f.editor)
        return "the FSR hook can't tell ACE's FSR the region (ace_focus_fsr=0, or this core has no list_eye_region)";
    if (!f.scope) return "this core has no live_upscaler_scope (ACE's FSR passes would hold)";
    if (f.regionUnknown)
        return "an FSR call of ACE's in the last second on a list the core had no region for (or no copy possible)";
    if (f.notNative) return "an FSR call of ACE's in the last second not at the launch eye's native size";
    return nullptr;
}
// Only what the trial serves is lifted: the FSR hold and "no DLSS seen" (no DLSS runs under ACE's FSR). A vector scale
// not understood (the last dispatch's) holds as for DLSS (its code 1), only under ACE's FSR with the key on; frame
// generation and the rest are left as read.
inline LiveEyesInputs live_fsr(LiveEyesInputs in, const LiveFsrFacts& f) {
    if (f.mvUnknown && in.fsr && f.key) in.mvUnknown = true;
    if (live_fsr_kept(in, f)) return in;
    in.fsr = false;
    in.dlssSeen = true;
    return in;
}

}  // namespace ace
