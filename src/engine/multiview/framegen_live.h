// Frame generation with live eyes (the periphery and focus sizes live): the rules, pure, for the core's input rings
// (framegen.cpp) and the paced D3D12 engine's warp maps (layer/framegen_paced_d3d12/warp.cpp). Tested offline
// (tests/framegen_live_test.cpp).
//
// Only an engine that takes a live eye size with each frame (mv12::set_framegen_takes_live_eyes: the paced D3D12 engine)
// lifts frame generation's hold; the core engine and the D3D11 ones keep the launch size as before. With it:
//   - an eye's inputs are copied from the region its list was drawn with: the copy's size and bases by the region's
//     share, a told vector scale in uv (the game's FSR) by it too; pixels need nothing (the game's packing pass runs at
//     the region's resolution);
//   - textures of a new size are made on a thread of their own: at most one size being made, the newest size wanted
//     wins, and a size made again only once the one before it is let go (never more than two sizes alive). Until a
//     size is there its frames are shown twice; a size that can't be made (memory short) leaves them so, said once.
#pragma once

#include <cmath>
#include <cstdint>
#include <vector>

namespace simqvfr::mv12 {

// Whether frame generation holds the eyes at the launch size.
inline bool framegen_holds_live(bool framegenOn, bool takesLive) {
    return framegenOn && !takesLive;
}

// An eye's copy under live eyes. `w` x `h`: the region the inputs would have at the launch size (the upscaler's render
// size, else the eye's); `base`: depth, vectors, reactive mask's bases there; `scale` with `uv`: a told vector scale in
// uv (the render size), applied by the scale pass, by the share too (pixel vectors' scale stays); the list's region: the
// launch eye and its live size (0: the launch size).
struct FgLiveCopy {
    uint32_t w = 0, h = 0;
    uint32_t base[3][2] = {};
    float scale[2] = {1, 1};
    bool live = false;
    double fx = 1, fy = 1;  // the region's share
    uint32_t at_x(uint32_t v) const { return live ? static_cast<uint32_t>(std::lround(v * fx)) : v; }
    uint32_t at_y(uint32_t v) const { return live ? static_cast<uint32_t>(std::lround(v * fy)) : v; }
};
inline FgLiveCopy fg_live_copy(uint32_t w, uint32_t h, const uint32_t (&base)[3][2], const float (&scale)[2], bool uv,
                               uint32_t launchW, uint32_t launchH, uint32_t liveW, uint32_t liveH, bool takesLive) {
    FgLiveCopy c;
    c.w = w, c.h = h;
    for (int i = 0; i < 3; ++i) c.base[i][0] = base[i][0], c.base[i][1] = base[i][1];
    c.scale[0] = scale[0], c.scale[1] = scale[1];
    c.live = takesLive && launchW && launchH && liveW && liveH && (liveW < launchW || liveH < launchH);
    if (!c.live) return c;
    const double fx = static_cast<double>(liveW) / launchW, fy = static_cast<double>(liveH) / launchH;
    c.fx = fx, c.fy = fy;
    const auto x = [fx](uint32_t v) { return static_cast<uint32_t>(std::lround(v * fx)); };
    const auto y = [fy](uint32_t v) { return static_cast<uint32_t>(std::lround(v * fy)); };
    c.w = x(w) ? x(w) : 1;
    c.h = y(h) ? y(h) : 1;
    for (int i = 0; i < 3; ++i) c.base[i][0] = x(base[i][0]), c.base[i][1] = y(base[i][1]);
    if (uv) {
        c.scale[0] = static_cast<float>(scale[0] * fx);
        c.scale[1] = static_cast<float>(scale[1] * fy);
    }
    return c;
}

// The size the projections' NDC jitter is turned into texels at: the frame's live size, else the launch eye's.
inline void fg_jitter_size(uint32_t launchW, uint32_t launchH, uint32_t liveW, uint32_t liveH, bool takesLive,
                           uint32_t& w, uint32_t& h) {
    const bool atLive = takesLive && liveW && liveH;
    w = atLive ? liveW : launchW;
    h = atLive ? liveH : launchH;
}

// The frame an eye's inputs changed size (its last copy at another size): shown twice, not moved, until a frame drawn
// at one size and the one before at another is proven right.
inline bool fg_size_switched(uint32_t lastW, uint32_t lastH, uint32_t w, uint32_t h) {
    return lastW && lastH && (lastW != w || lastH != h);
}

// A size of textures (and what else makes them another set: formats, flags).
struct SizeKey {
    uint32_t w = 0, h = 0, kind = 0;
    bool any() const { return w && h; }
    bool operator==(const SizeKey& o) const { return w == o.w && h == o.h && kind == o.kind; }
    bool operator!=(const SizeKey& o) const { return !(*this == o); }
};

// The sizes of a set of textures: the one in use, the one being made on a thread of its own (at most one), the newest
// one wanted after it, and the one let go but maybe still read (until `free` says it's gone). `rule` false: the tests'
// control, every new size started at once.
class SizePlan {
  public:
    enum class Ask {
        Use,     // the size wanted is in use
        Start,   // make `to_make()` now, on a thread of its own (until made: shown twice)
        Making,  // another size is being made, or the one before is still read: shown twice
        Failed,  // this size couldn't be made: shown twice (said once by the caller)
    };
    bool rule = true;

    Ask ask(SizeKey want) {
        if (want == current_) {
            wanted_ = {};
            return Ask::Use;
        }
        if (failed_.any() && want == failed_) return Ask::Failed;
        wanted_ = want;
        return start_wanted() ? Ask::Start : Ask::Making;
    }
    SizeKey to_make() const { return making_.empty() ? SizeKey{} : making_.back(); }
    // The size started last was made (or not): in use from now, the one before let go. Returns true when the newest
    // wanted size can be started at once (it is then `to_make()`).
    bool made(SizeKey key, bool ok) {
        for (size_t i = 0; i < making_.size(); ++i)
            if (making_[i] == key) {
                making_.erase(making_.begin() + static_cast<long>(i));
                break;
            }
        if (ok) {
            if (current_.any()) letGo_.push_back(current_);
            current_ = key;
            failed_ = {};
        } else {
            failed_ = key;
        }
        if (wanted_ == current_) wanted_ = {};
        return wanted_.any() && wanted_ != failed_ && start_wanted();
    }
    // The size let go longest ago is read no more (its fences and the frames that might use it passed).
    void freed() {
        if (!letGo_.empty()) letGo_.erase(letGo_.begin());
    }
    bool letting_go() const { return !letGo_.empty(); }
    // A size that couldn't be made may be asked again (its retry's time came, or the memory guard has room again).
    bool failed() const { return failed_.any(); }
    void forget_failed() { failed_ = {}; }
    // Sizes whose textures live now: in use, being made, let go and maybe still read.
    int alive() const {
        return (current_.any() ? 1 : 0) + static_cast<int>(making_.size()) + static_cast<int>(letGo_.size());
    }
    SizeKey current() const { return current_; }
    SizeKey wanted() const { return wanted_; }
    void reset() { *this = SizePlan{rule}; }
    SizePlan() = default;
    explicit SizePlan(bool r) : rule(r) {}

  private:
    bool start_wanted() {
        if (!wanted_.any()) return false;
        for (const SizeKey& m : making_)
            if (m == wanted_) return false;
        if (rule && (!making_.empty() || !letGo_.empty())) return false;  // one size at a time, the old one gone first
        making_.push_back(wanted_);
        wanted_ = {};
        return true;
    }
    SizeKey current_, wanted_, failed_;
    std::vector<SizeKey> making_;  // (one at most with the rule)
    std::vector<SizeKey> letGo_;
};

}  // namespace simqvfr::mv12
