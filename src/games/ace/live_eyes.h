// Live eyes in AC Evo's four views (the core's set_eye_region): why ACE's eyes keep their launch size. The core draws
// the eyes into a smaller region of ACE's launch-size targets; what only this mod can resize (ACE's own constants by
// shader fingerprint, its dispatch sizes, its DLAA call) has to be in place first, and MSAA, ACE's FSR and frame
// generation hold the launch size until hooked. Tested offline (tests/ace_live_eyes_test.cpp).
// (recon: ace/four-views-live-periphery)
#pragma once

namespace ace {

// ACE's own constants, dispatch sizes and DLAA call resized for a live region (steps 2-4 of the live periphery): not
// yet in this build.
inline constexpr bool kLiveEyesPassesResized = false;

struct LiveEyesInputs {
    bool passesResized = kLiveEyesPassesResized;
    bool msaa = false;      // ACE's MSAA on (its resolves and vrAntialiasing history at the launch size)
    bool fsr = false;       // ACE's FSR (its upscaler's render size isn't resized)
    bool framegen = false;  // frame generation's inputs from the core
};
// The reason the launch size holds, first one first; null: the eyes may be drawn live.
inline const char* live_eyes_hold(const LiveEyesInputs& in) {
    if (!in.passesResized)
        return "ACE's own constants, dispatch sizes and DLAA aren't resized for a smaller region yet";
    if (in.msaa) return "MSAA (its resolves and anti-aliasing history are made at the launch size)";
    if (in.fsr) return "ACE's FSR (its render size isn't resized)";
    if (in.framegen) return "frame generation (its inputs are made at the launch size)";
    return nullptr;
}
// The same reason as the headset menu's code (SqvfrFocusDlssState::liveHold, SQVFR_LIVE_HOLD_*: 1 passes, 2 MSAA,
// 3 FSR, 4 frame generation; 0 none).
inline int live_eyes_hold_code(const LiveEyesInputs& in) {
    if (!in.passesResized) return 1;
    if (in.msaa) return 2;
    if (in.fsr) return 3;
    if (in.framegen) return 4;
    return 0;
}

}  // namespace ace
