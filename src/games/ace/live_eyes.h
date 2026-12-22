// Live eyes in AC Evo's four views (the core's set_eye_region): why ACE's eyes keep their launch size. The core draws
// the eyes into a smaller region of ACE's launch-size targets; ACE's own constants (by shader fingerprint), dispatch
// sizes and copies are resized by the core's rules, and ACE's own DLAA evaluates the region in the corner of its
// launch-size textures (focus_ngx's evaluate detour tells it the region's jitter). What isn't served holds the launch
// size, read from what ACE really does: its MSAA, its FSR, a DLSS mode below DLAA, no DLSS seen, frame generation.
// Tested offline (tests/ace_live_eyes_test.cpp). (recon: ace/four-views-live-periphery)
#pragma once

namespace ace {

// ACE's own constants, dispatch sizes, copies and DLAA evaluation served for a smaller region (the core's rules, its
// eye copies, focus_ngx's live region).
inline constexpr bool kLiveEyesPassesResized = true;

struct LiveEyesInputs {
    bool passesResized = kLiveEyesPassesResized;
    bool regionKnown = true;  // the core tells an evaluation's region (SqvfrD3D12MultiView::list_eye_region)
    bool msaa = false;       // ACE's MSAA runs (its resolves seen in the last 2 s: resolves and history at launch size)
    bool fsr = false;        // ACE's FSR (its FidelityFX upscaler loaded and no DLSS evaluating)
    bool dlssBelow = false;  // ACE's DLSS renders below its output (a mode other than DLAA)
    bool dlssSeen = true;    // ACE's DLSS evaluated in the last 2 s
    bool mvUnknown = false;  // ACE's vectors' scale neither pixels nor uv of its launch eye
    bool framegen = false;   // frame generation's inputs from the core
};
// The reason the launch size holds, first one first; null: the eyes may be drawn live.
inline const char* live_eyes_hold(const LiveEyesInputs& in) {
    if (!in.passesResized)
        return "ACE's own constants, dispatch sizes and DLAA aren't resized for a smaller region yet";
    if (!in.regionKnown) return "this core can't tell an evaluation's region (no list_eye_region): ACE's DLAA unserved";
    if (in.msaa) return "MSAA (its resolves and anti-aliasing history are made at the launch size)";
    if (in.fsr) return "ACE's FSR (its render size isn't resized)";
    if (in.dlssBelow) return "ACE's DLSS isn't at DLAA (its render size isn't resized)";
    if (!in.dlssSeen) return "no DLSS evaluation of ACE's seen (its anti-aliasing isn't known to serve the region)";
    if (in.mvUnknown) return "ACE's motion vector scale isn't understood (neither pixels nor its launch eye)";
    if (in.framegen) return "frame generation (its inputs are made at the launch size)";
    return nullptr;
}
// The same reason as the headset menu's code (SqvfrFocusDlssState::liveHold, SQVFR_LIVE_HOLD_*: 1 passes, 2 MSAA,
// 3 FSR, 4 frame generation, 5 a DLSS mode below DLAA, 6 no DLSS seen; 0 none).
inline int live_eyes_hold_code(const LiveEyesInputs& in) {
    if (!in.passesResized || !in.regionKnown) return 1;
    if (in.msaa) return 2;
    if (in.fsr) return 3;
    if (in.dlssBelow) return 5;
    if (!in.dlssSeen) return 6;
    if (in.mvUnknown) return 1;
    if (in.framegen) return 4;
    return 0;
}

// What ACE really does, from counters read a few times a second: a counter that rose within `windowMs` is running.
struct LiveSeen {
    uint64_t value = 0, atMs = 0;
    bool any = false;
};
inline bool live_running(LiveSeen& s, uint64_t value, uint64_t nowMs, uint64_t windowMs = 2000) {
    if (!s.any || value != s.value) {
        if (s.any) s.atMs = nowMs;  // (the first reading is a baseline: a count from before isn't running now)
        s.value = value;
        s.any = true;
    }
    return s.atMs && nowMs - s.atMs < windowMs;
}

}  // namespace ace
