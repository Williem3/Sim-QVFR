// Live eyes with the game's own DLSS (ACE's DLAA): the game keeps its launch-size feature and its own evaluation; the
// eyes are drawn into a smaller region (the core's list_eye_region), their inputs copied to the top left of the game's
// launch-size textures and only that corner used after. What the game tells NGX is put right for that evaluation, in
// its existing evaluate detour, and put back after: the jitter in the region's pixels (the game's NDC jitter moves the
// geometry by its told pixels x the share), the vectors' scale when the game hands them in uv (a scale of its launch
// size), and a reset on the evaluation the drawn region changed for. Pure logic (no NGX), tested offline
// (tests/ace_live_eyes_test.cpp). (recon: ace/four-views-live-periphery)
#pragma once

#include <cmath>
#include <cstdint>

namespace simqvfr::live_dlss {

// The region an evaluation's inputs were drawn with: the launch eye and the live size (0, 0: the launch size).
struct Region {
    uint32_t launchW = 0, launchH = 0, w = 0, h = 0;
    bool on() const { return launchW && launchH && w && h && (w < launchW || h < launchH); }
    double fx() const { return on() ? static_cast<double>(w) / launchW : 1.0; }
    double fy() const { return on() ? static_cast<double>(h) / launchH : 1.0; }
    // (the same drawn size: the launch size whichever way it is said)
    bool same(const Region& o) const {
        return launchW == o.launchW && launchH == o.launchH && (on() ? w : 0) == (o.on() ? o.w : 0) &&
               (on() ? h : 0) == (o.on() ? o.h : 0);
    }
};

// What the game told NGX for this evaluation (its parameter bag before any change of ours).
struct Told {
    float jitter[2] = {};
    float mvScale[2] = {1, 1};
    int reset = 0;
};

// The vectors' unit as the game's MV scale says it: 1, 1 pixels (the region's own pixels once the game's packing pass
// runs with the region's resolution); its launch eye size: uv (then the scale must be the region's size); else unknown.
enum class MvUnit : uint8_t { kPixels, kUv, kUnknown };
inline MvUnit mv_unit(const Told& t, const Region& r) {
    if (std::fabs(t.mvScale[0] - 1.0f) < 1e-3f && std::fabs(t.mvScale[1] - 1.0f) < 1e-3f) return MvUnit::kPixels;
    const auto at_size = [](float v, uint32_t size) {
        return size && std::fabs(std::fabs(v) - static_cast<float>(size)) <= 0.01f * static_cast<float>(size);
    };
    return at_size(t.mvScale[0], r.launchW) && at_size(t.mvScale[1], r.launchH) ? MvUnit::kUv : MvUnit::kUnknown;
}
inline const char* mv_unit_name(MvUnit u) {
    return u == MvUnit::kPixels ? "pixels (scale 1, 1)" : u == MvUnit::kUv ? "uv (scale = the launch eye)" : "unknown";
}

// The tests' controls: each part of the fix left out.
struct Controls {
    bool jitter = true, reset = true, restore = true, mv = true;
};

// Each eye's last evaluated region (a change resets that eye's history once).
struct EyeSeen {
    Region last;
    bool any = false;
};

// What NGX is told instead, and which values that is.
struct Fix {
    bool region = false;   // a region below the launch size drawn for this evaluation
    bool changed = false;  // the drawn region differs from this eye's last evaluation's
    MvUnit unit = MvUnit::kPixels;
    bool setJitter = false, setMv = false, setReset = false;
    float jitter[2] = {}, mvScale[2] = {1, 1};
    int reset = 0;
};
// `jitterX`: the share of the horizontal jitter NGX is told on the path's own rule (focus_ngx::set_options), applied
// with the region's.
inline Fix plan(const Region& r, const Told& t, EyeSeen& seen, const Controls& c = {}, float jitterX = 1.0f) {
    Fix f;
    f.region = r.on();
    f.changed = seen.any && !seen.last.same(r);
    seen.last = r;
    seen.any = true;
    f.unit = mv_unit(t, r);
    if (f.region && c.jitter) {
        f.setJitter = true;
        f.jitter[0] = static_cast<float>(t.jitter[0] * jitterX * r.fx());
        f.jitter[1] = static_cast<float>(t.jitter[1] * r.fy());
    }
    if (f.region && c.mv && f.unit == MvUnit::kUv) {
        f.setMv = true;
        f.mvScale[0] = static_cast<float>(t.mvScale[0] * r.fx());
        f.mvScale[1] = static_cast<float>(t.mvScale[1] * r.fy());
    }
    if (f.changed && c.reset && !t.reset) {
        f.setReset = true;
        f.reset = 1;
    }
    return f;
}

// The values in a bag (NGX's parameters; the tests' own): set_f / set_i by key.
enum Key : uint8_t { kJitterX, kJitterY, kMvScaleX, kMvScaleY, kReset };
template <class Bag>
void apply(Bag& b, const Fix& f) {
    if (f.setJitter) b.set_f(kJitterX, f.jitter[0]), b.set_f(kJitterY, f.jitter[1]);
    if (f.setMv) b.set_f(kMvScaleX, f.mvScale[0]), b.set_f(kMvScaleY, f.mvScale[1]);
    if (f.setReset) b.set_i(kReset, f.reset);
}
// After the game's evaluation returned: the game's own values back, as it told them.
template <class Bag>
void restore(Bag& b, const Told& t, const Fix& f, const Controls& c = {}) {
    if (!c.restore) return;
    if (f.setJitter) b.set_f(kJitterX, t.jitter[0]), b.set_f(kJitterY, t.jitter[1]);
    if (f.setMv) b.set_f(kMvScaleX, t.mvScale[0]), b.set_f(kMvScaleY, t.mvScale[1]);
    if (f.setReset) b.set_i(kReset, t.reset);
}
// The fix applied at construction, the game's values back at destruction: the detour's return to the game, however
// it returns (its evaluation done or failed, an early return). A default Fix (no region, no regionOf) sets nothing.
template <class Bag>
struct Restore {
    Bag& bag;
    Told told;
    Fix fix;
    Controls controls;
    Restore(Bag& b, const Told& t, const Fix& f, const Controls& c = {}) : bag(b), told(t), fix(f), controls(c) {
        apply(bag, fix);
    }
    ~Restore() { restore(bag, told, fix, controls); }
    Restore(const Restore&) = delete;
    Restore& operator=(const Restore&) = delete;
};

}  // namespace simqvfr::live_dlss
