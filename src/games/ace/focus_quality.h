// ACE's focus quality in four views (the focus views' DLSS mode, live): the render scale sent to the core, debounced
// so a slider that moves makes nothing until it rests, and when our DLSS feature for a focus view must be made again
// (its render size or its output size changed). Pure; checked offline (tests/ace_focus_quality_test.cpp).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "../../engine/d3d12_multiview_logic.h"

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

// The output size a core's SqvfrFocusUpscale asks (read as far as its `size`): outWidth x outHeight, appended later;
// a core before them, or 0, asks DLAA (the input's size).
template <typename Upscale>
inline void upscale_out_size(const Upscale& in, size_t outHeightEnd, unsigned& ow, unsigned& oh) {
    const bool has = in.size >= outHeightEnd;
    ow = has && in.outWidth ? in.outWidth : in.width;
    oh = has && in.outHeight ? in.outHeight : in.height;
}

// The mode a feature NGX refused was made for: `sent` (the share the frames carry now) when the core draws that
// share's size for this output (focus_drawn_size), else 0: a feature for another share (one asked before, whose set is
// still in use) says nothing about the mode asked now.
inline float refused_share(unsigned w, unsigned h, unsigned ow, unsigned oh, float sent) {
    if (!(sent < 1.0f) || (w == ow && h == oh)) return 0.0f;
    uint32_t dw = 0, dh = 0;
    simqvfr::mv12::focus_drawn_size(ow, oh, sent, dw, dh);
    return dw == w && dh == h ? sent : 0.0f;
}

// Our replaced DLSS features, kept until ACE's lists that may still evaluate them have run (kFeatureRetire of ACE's
// evaluations); the newest one replaced per eye kept longer (kFeatureSpare, ~20 s at 90 Hz, both eyes), so a mode that
// drops to DLAA and comes back (the core's gate: focus AA lost a while) takes it again instead of making one: every
// NGX creation avoided (our own once took the PC down in NVIDIA's driver).
constexpr uint64_t kFeatureRetire = 64, kFeatureSpare = 3600;
template <typename F>
struct FeatureShelf {
    struct Old {
        F f{};
        uint64_t due = 0;
        int eye = 0;
        FeatureSize size;
    };
    std::vector<Old> old;
    void retire(F f, int eye, const FeatureSize& size, uint64_t now) {
        if (!f) return;
        for (Old& o : old)  // (the eye's earlier spare: only its lists' window now)
            if (o.eye == eye) o.due = std::min(o.due, now + kFeatureRetire);
        old.push_back({f, now + kFeatureSpare, eye, size});
    }
    // A kept feature made for these sizes, taken off the shelf (any eye: the caller resets its history); null: none.
    template <typename Alive>
    F take(const FeatureSize& s, Alive alive) {
        for (size_t i = old.size(); i-- > 0;)
            if (feature_sized(old[i].size, s.w, s.h, s.ow, s.oh) && alive(old[i].f)) {
                F f = old[i].f;
                old.erase(old.begin() + static_cast<std::ptrdiff_t>(i));
                return f;
            }
        return F{};
    }
    // Those past their due (or dead) handed to `release`; how many.
    template <typename Alive, typename Release>
    size_t release_due(uint64_t now, Alive alive, Release release) {
        size_t n = 0;
        for (size_t i = 0; i < old.size();)
            if (old[i].due <= now || !alive(old[i].f)) {
                release(old[i].f);
                old.erase(old.begin() + static_cast<std::ptrdiff_t>(i));
                ++n;
            } else {
                ++i;
            }
        return n;
    }
};

}  // namespace ace
