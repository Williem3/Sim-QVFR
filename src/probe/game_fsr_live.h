// Live periphery with the game's own FSR at its native size (the eyes drawn packed into a smaller region of the
// launch-size atlas, the game's per-eye FSR run over its launch-size halves as it copied them): what the game tells FSR
// for one dispatch put right for the region, as live_dlss.h does for its DLSS (the jitter in the region's pixels, the
// vectors' scale when it is uv of the launch eye, a reset when the drawn region changes), on a copy of the game's
// description handed to AMD (game_fsr.h's editor). The render size stays as told: the round trip through the halves is
// an identity in the atlas's coordinates. At the launch size nothing is edited but one reset on the way back: AMD
// gets the game's description byte for byte from the next dispatch on. Game-agnostic and pure (no Windows), tested offline (tests/game_fsr_watch_test.cpp).
// (recon: ace/fsr-focus-and-live)
#pragma once

#include <cstdint>

#include "game_fsr.h"
#include "live_dlss.h"

namespace simqvfr::game_fsr {

// The plan for one dispatch from the region its list is drawn with (`r`, the core's list_eye_region) and what the
// game told FSR (`d`); `seen` is the context's last region (a change resets its history once). The game's x jitter
// convention kept (the share alone: a share of 1 is an identity). Returns the fix as live_dlss plans it: at the launch
// size nothing is set, except one reset on the context's first dispatch back from a live region (FSR's history holds
// the region's layout; the told jitter and scale as they are), then the game's description as it is.
inline live_dlss::Fix live_fsr_plan(const live_dlss::Region& r, const DispatchSnap& d, live_dlss::EyeSeen& seen) {
    live_dlss::Told t;
    t.jitter[0] = d.jitter.x, t.jitter[1] = d.jitter.y;
    t.mvScale[0] = d.mvScale.x, t.mvScale[1] = d.mvScale.y;
    t.reset = d.reset ? 1 : 0;
    return live_dlss::plan(r, t, seen, {}, 1.0f);
}

// Whether the fix changes anything AMD is told (false: the game's description goes to AMD as it is).
inline bool live_fsr_edits(const live_dlss::Fix& f) {
    return f.setJitter || f.setMv || f.setReset;
}

// The values the editor hands back (game_fsr.h's DispatchEdit) from the fix and the game's own ones.
inline DispatchEdit live_fsr_edit(const live_dlss::Fix& f, const DispatchSnap& d) {
    DispatchEdit e;
    e.jitter = f.setJitter ? Coords{f.jitter[0], f.jitter[1]} : d.jitter;
    e.mvScale = f.setMv ? Coords{f.mvScale[0], f.mvScale[1]} : d.mvScale;
    e.reset = f.setReset ? f.reset != 0 : d.reset;
    return e;
}

// AMD's copy: the game's upscale description with the edit's values, everything else (its chain's next included) as
// the game gave it.
inline DispatchUpscale live_fsr_copy(const DispatchUpscale& game, const DispatchEdit& e) {
    DispatchUpscale out = game;
    out.jitterOffset = e.jitter;
    out.motionVectorScale = e.mvScale;
    out.reset = e.reset;
    return out;
}

}  // namespace simqvfr::game_fsr
