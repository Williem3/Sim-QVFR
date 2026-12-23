// Live periphery under ACE's MSAA ([experiment] ace_live_msaa_trial, 1 by default: the mod's off switch, read live; the
// name kept from the trial so the inis written for it still work). While ACE's MSAA resolves run and the switch is on,
// the mod's MSAA hold and its "no DLSS seen" hold don't apply (MSAA runs without DLSS; the FSR hold doesn't either:
// game_aa_of names MSAA first). Every other hold stands, and the core's own (its ace_multiview_live_slice1_msaa=0,
// frame generation, focus textures it can't make) shows through its hold reason. With the switch 0 the inputs are left
// as they are: the launch size holds under MSAA as before. (recon: ace/multiview-msaa)
#pragma once

#include <cstdint>

#include "games/ace/game_aa.h"
#include "games/ace/live_eyes.h"

namespace ace {

// Why live_msaa left the MSAA holds in place (null: they don't apply), for the mod's one line when it changes.
inline const char* live_msaa_kept(const LiveEyesInputs& in, bool on) {
    if (!in.msaa) return "ACE's MSAA isn't running";
    if (!on) return "the mod's off switch (ace_live_msaa_trial=0)";
    return nullptr;
}
// Only what MSAA explains is lifted: its own hold and "no DLSS seen". A DLSS mode below DLAA or the FSR reading are
// left as read (aa_newest ends an MSAA reading at once when a DLSS evaluation is newer than its last resolve).
inline LiveEyesInputs live_msaa(LiveEyesInputs in, bool on) {
    if (live_msaa_kept(in, on)) return in;
    in.msaa = false;
    in.dlssSeen = true;
    return in;
}
// Both readings running (each counted within its 2 s window): the newer one stands, so a switch from MSAA to DLSS (or
// back) is read at once and not after the older window runs out. `atMs`: each counter's last rise.
inline void aa_newest(bool& msaa, uint64_t msaaAtMs, bool& dlss, uint64_t dlssAtMs) {
    if (!msaa || !dlss) return;
    if (dlssAtMs >= msaaAtMs)
        msaa = false;
    else
        dlss = false;
}
// The FSR hold's input from the game's anti-aliasing as game_aa_of maps it (MSAA, then DLSS, then the FSR watch's own
// count): FSR named there, or nothing named and the weak module check (an FSR DLL loaded) as before. An MSAA session
// never reads as FSR.
inline bool live_fsr_of(int32_t gameAa, bool fsrModule) {
    // (ACE's FSR handed to the focus AA, at Native AA or below it, is its FSR too: the hold as for FSR)
    return gameAa == SQVFR_GAME_AA_FSR || gameAa == SQVFR_GAME_AA_FSR_NATIVE || gameAa == SQVFR_GAME_AA_FSR_BELOW ||
           (gameAa == SQVFR_GAME_AA_UNKNOWN && fsrModule);
}
// The trial's name for the same rule (the tests of the trial).
inline LiveEyesInputs live_msaa_trial(LiveEyesInputs in, bool trial) {
    return live_msaa(in, trial);
}

}  // namespace ace
