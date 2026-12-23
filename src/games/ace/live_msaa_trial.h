// Live periphery under ACE's MSAA ([experiment] ace_live_msaa_trial, 1 by default: the mod's off switch; the name kept
// from the trial so the inis written for it still work). While ACE's MSAA resolves run and the core says it draws live
// eyes into multisampled rooms (SQVFR_MV12_LIVE_MSAA_OFFERED 1), the mod's MSAA hold and its "no DLSS seen" hold
// (MSAA runs without DLSS) don't apply, nor the FSR module check (game_aa_of: MSAA first); every other hold does
// (frame generation, a DLSS mode below DLAA once DLSS is back, ...). With the switch 0, or a core that doesn't offer it
// (a core before it answers 0), the inputs are left as they are: the launch size holds under MSAA as before.
// (recon: ace/multiview-msaa)
#pragma once

#include "games/ace/game_aa.h"
#include "games/ace/live_eyes.h"

namespace ace {

// Why live_msaa left the MSAA holds in place (null: they don't apply), for the mod's one line when it changes.
inline const char* live_msaa_kept(const LiveEyesInputs& in, bool on, bool coreServes) {
    if (!in.msaa) return "ACE's MSAA isn't running";
    if (!on) return "the mod's off switch (ace_live_msaa_trial=0)";
    if (!coreServes)
        return "this core doesn't draw live eyes into multisampled rooms (a core before it, or "
               "ace_multiview_live_slice1_msaa=0)";
    return nullptr;
}
inline LiveEyesInputs live_msaa(LiveEyesInputs in, bool on, bool coreServes) {
    if (live_msaa_kept(in, on, coreServes)) return in;
    in.msaa = false;
    in.dlssSeen = true;
    in.dlssBelow = false;
    in.fsr = false;
    return in;
}
// The FSR hold's input from the game's anti-aliasing as game_aa_of maps it (MSAA, then DLSS, then the FSR watch's own
// count): FSR named there, or nothing named and the weak module check (an FSR DLL loaded) as before. An MSAA session
// never reads as FSR.
inline bool live_fsr_of(int32_t gameAa, bool fsrModule) {
    // (ACE's FSR handed to the focus AA, at Native AA or below it, is its FSR too: the hold as for FSR)
    return gameAa == SQVFR_GAME_AA_FSR || gameAa == SQVFR_GAME_AA_FSR_NATIVE || gameAa == SQVFR_GAME_AA_FSR_BELOW ||
           (gameAa == SQVFR_GAME_AA_UNKNOWN && fsrModule);
}
// The trial's name for the same rule, the core taken as serving (the tests of the trial).
inline LiveEyesInputs live_msaa_trial(LiveEyesInputs in, bool trial) {
    return live_msaa(in, trial, true);
}

}  // namespace ace
