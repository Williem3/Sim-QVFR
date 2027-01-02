// The D3D12 paced frame generator's choices that need no device (tests/framegen_paced_d3d12_test.cpp): which frame of
// the game a refresh shows, how long the presenter may wait for a due one given how late our queue starts its work, and
// which stand-in the game may draw into.
//
// The frame's choice and the stand-in's are ported from AMS2 QVFR (src/proxy/framegen.cpp, by way of
// layer/framegen_paced/presenter.cpp and chains.cpp), PolyForm Noncommercial License 1.0.0; QueueDelay is Sim-QVFR's own.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <vector>

namespace simqvfr::layer::framegen_paced_d3d12 {

// A frame of the game waiting for the presenter, oldest first.
struct Waiting {
    bool finished = false;  // its work on the game's queue is done
    int64_t first = 0;      // the slot it is shown in first
};

// The refresh's frame: the newest finished one that is due by `slot`, -1 none (the frame shown before stays: once a
// picture was shown, every refresh shows one). `unfinishedDue`: a due one is not finished yet, worth a short wait.
inline int pick_newest(const std::vector<Waiting>& waiting, int64_t slot, bool& unfinishedDue) {
    int take = -1;
    unfinishedDue = false;
    for (int i = 0; i < (int)waiting.size(); ++i) {
        if (waiting[i].first > slot) continue;
        if (waiting[i].finished)
            take = i;
        else
            unfinishedDue = true;
    }
    return take;
}

// How late our queue starts work it is given (submit to GPU start), over the last second: high priority does not overtake
// work already running on the card, so the game's long passes hold our copies up (2-6 ms on Pimax, 5-10 ms on SteamVR
// under load, measured by the stage 0 probe). The presenter's wait for a due frame leaves that much of the refresh.
class QueueDelay {
  public:
    static constexpr int64_t kWindowNs = 1'000'000'000;

    void add(int64_t atNs, int64_t delayNs) {
        samples_.push_back({atNs, std::max<int64_t>(0, delayNs)});
        while (!samples_.empty() && samples_.front().at < atNs - kWindowNs) samples_.pop_front();
    }
    // The p90 of the window, 0 without samples.
    int64_t p90() const {
        if (samples_.empty()) return 0;
        std::vector<int64_t> v;
        v.reserve(samples_.size());
        for (const Sample& s : samples_) v.push_back(s.delay);
        const size_t at = (v.size() * 9) / 10 < v.size() ? (v.size() * 9) / 10 : v.size() - 1;
        std::nth_element(v.begin(), v.begin() + (ptrdiff_t)at, v.end());
        return v[at];
    }
    // The latest the presenter may still wait for a due frame: `share` of the refresh after the frame began, less how
    // late our queue starts its work now, never before the begin itself.
    int64_t pick_limit(int64_t begunNs, int64_t periodNs, double share) const {
        return begunNs + std::max<int64_t>(0, (int64_t)(share * (double)periodNs) - p90());
    }

  private:
    struct Sample {
        int64_t at = 0, delay = 0;
    };
    std::deque<Sample> samples_;
};

// Owned under the session lock. A reservation covers recording through publication, including the gap
// between Execute and Signal. The game owns the write from a successful wait until release.
struct ImageAccess {
    uint64_t content = 0, read = 0;
    bool reserved = false, writing = false;

    bool readable(uint64_t expected) const {
        return !writing && !reserved && read != UINT64_MAX && content == expected;
    }
    bool retired(uint64_t completed) const { return !reserved && completed != UINT64_MAX && completed >= read; }
    void publish(uint64_t value) {
        read = std::max(read, value);
        reserved = false;
    }
};

// A stand-in of a swapchain, as the game's side sees it.
struct StandIn {
    bool inFrame = false;    // a frame not yet replaced by a newer one shown uses it
    bool published = false;  // in the game's last frame handed over
    uint64_t read = 0;       // our queue's value of the last copy out of it
};

// The stand-in the game may draw into: in no frame, not the last one handed over, our copy out of it done. -1: none yet
// (the game holds in xrBeginFrame until one is; `ignoreRead`, a planted defect, drops the copy's check).
inline int free_stand_in(const std::vector<StandIn>& images, uint64_t ourDone, bool ignoreRead = false) {
    if (ourDone == UINT64_MAX) return -1;  // device removed
    for (int i = 0; i < (int)images.size(); ++i)
        if (!images[i].inFrame && !images[i].published && (ignoreRead || ourDone >= images[i].read)) return i;
    if (images.size() == 1 && !images[0].inFrame && (ignoreRead || ourDone >= images[0].read)) return 0;  // static
    return -1;
}

// A frame shown this many slots or more past its due one (after a stall of the presenter or the game) is shown as
// drawn: its vectors tell where things went in the step before it, not where they are now. At 2x that is two of the
// game's frames missed; one missed still moves it a whole step on.
inline constexpr int64_t kMovePastLimit = 5;
inline bool may_move(int64_t slotsPastDue) {
    return slotsPastDue < kMovePastLimit;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
