// ACE's focus quality in four views (the focus views' DLSS mode, live): the render scale sent to the core, debounced
// so a slider that moves makes nothing until it rests, and when our DLSS feature for a focus view must be made again
// (its render size or its output size changed). Pure; checked offline (tests/ace_focus_quality_test.cpp).
#pragma once

#include <algorithm>
#include <cstdint>

namespace ace {

// The core's focus-texture settle time (a new size held this long before a set is made for it): ours the same, so a
// moving slider makes neither focus textures nor features until it rests.
constexpr uint64_t kFocusModeSettleMs = 500;

struct FocusModeDebounce {
    float sent = 1.0f;     // what the frames carry (1: DLAA)
    float pending = 1.0f;  // asked last
    uint64_t since = 0;    // when `pending` was asked
};
// The share each way the player asked ([dlss] focus_scale: 1 DLAA, 0.67, 0.58, 0.5); 0 or less: unchanged.
inline void focus_mode_ask(FocusModeDebounce& d, double asked, uint64_t nowMs) {
    if (!(asked > 0)) return;
    const float a = static_cast<float>(std::clamp(asked, 0.5, 1.0));
    if (a == d.pending) return;
    d.pending = a;
    d.since = nowMs;
}
// Each frame: true when the share sent changes (the asked one held for `settleMs`).
inline bool focus_mode_step(FocusModeDebounce& d, uint64_t nowMs, uint64_t settleMs = kFocusModeSettleMs) {
    if (d.pending == d.sent || nowMs < d.since + settleMs) return false;
    d.sent = d.pending;
    return true;
}

// Our feature's sizes: the render size (the core's drawn focus view) and the output size (the size asked).
struct FeatureSize {
    unsigned w = 0, h = 0, ow = 0, oh = 0;
};
// The feature serves this call: both sizes the same. (The render size alone isn't enough: DLAA at 820 and 50% of
// 1640 both draw 820.)
inline bool feature_sized(const FeatureSize& have, unsigned w, unsigned h, unsigned ow, unsigned oh) {
    return have.w == w && have.h == h && have.ow == ow && have.oh == oh;
}

}  // namespace ace
