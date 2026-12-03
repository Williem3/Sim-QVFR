// ACC's render-thread CPU (2026-12-02, accfg8): the pieces of our per-draw work timed apart, the cuts that leave out
// work whose result is known to be the same, and the hands-free A/B of those cuts ([experiment] acc_rt_ab).
//
// The full-grid run of 2026-12-02 11:26 (accfg7) had ACC's render thread at 94%: our observers 12.4 ms a frame and the
// cut's own hooks 10.2 ms more, against 5.4-6.2 ms in a solo session. The number of cars drives it (each car's own
// parameter buffers, rewritten for the focus views and the cut, and its draws, cut one by one). Pure logic here, so the
// offline test (tests/acc_rt_cpu_test.cpp) checks it without D3D11.
#pragma once

#include <intrin.h>

#include <cstddef>
#include <cstdint>

namespace acc::rt {

// The time-stamp counter: a few ns a read (QueryPerformanceCounter is ~20-30 ns), so a draw's pieces can be timed apart
// without the timing costing more than they do. Turned into ms by a scale measured against QPC over each window.
inline uint64_t ticks() { return __rdtsc(); }

struct TickScale {
    uint64_t t0 = 0;
    double ms0 = 0;
    double msPerTick = 0;  // 0 until the first window closed
    // At a window's start (ticks and QPC ms read together).
    void start(uint64_t t, double ms) {
        t0 = t;
        ms0 = ms;
    }
    // At its end: the scale over the window (kept as it was when the window was too short to tell).
    void end(uint64_t t, double ms) {
        if (t > t0 && ms - ms0 > 100)
            msPerTick = (ms - ms0) / static_cast<double>(t - t0);
        start(t, ms);
    }
    double ms(uint64_t n) const { return static_cast<double>(n) * msPerTick; }
};

// Time between laps into one counter each: `lap(x)` adds the time since the previous lap (or the start) to x.
struct Laps {
    uint64_t last;
    Laps() : last(ticks()) {}
    void lap(uint64_t& into) {
        const uint64_t t = ticks();
        into += t - last;
        last = t;
    }
    void skip() { last = ticks(); }
};

// [experiment] acc_rt_ab=1: the cuts all on, then all off, 30 s each, from the first frame with the scene drawn (on
// first). Each switch is logged with the phase just ended's numbers and shown in the headset.
struct AbClock {
    static constexpr double kPhaseMs = 30000;
    double startMs = -1;
    int phase = -1;  // 0: cuts ON, 1: cuts OFF; -1: not started
    // The phase at `nowMs` (started at the first call); `switched`: a new phase began with this call.
    int at(double nowMs, bool& switched) {
        switched = false;
        if (startMs < 0) {
            startMs = nowMs;
            phase = 0;
            switched = true;
            return phase;
        }
        const double t = nowMs - startMs;
        const int p = t < 0 ? 0 : static_cast<int>(static_cast<int64_t>(t / kPhaseMs) % 2);
        if (p != phase) {
            phase = p;
            switched = true;
        }
        return phase;
    }
};

// The skip the brief asked for, "a parameter buffer with nothing to rewrite in its last 8 scans is bound as it is
// without hashing or scanning, checked again every 30 frames and whenever its size changes", COUNTED, NOT APPLIED: it
// can't be proven to draw the same images (a car's buffer written again holds new floats, and any of them can be one the
// value map takes to the focus views'). Each buffer keeps the streak per eye; a scan the skip would have left out is
// counted, timed (what the skip would save) and, when that scan did rewrite something, counted as one the skip would
// have drawn wrong. Those numbers decide whether a safe form is worth looking for.
struct PlainStreak {
    static constexpr unsigned kScans = 8;          // scans with nothing rewritten before the skip would start
    static constexpr uint64_t kVerifyFrames = 30;  // then a full scan at least this often
    unsigned bytes = 0;
    unsigned streak = 0;
    uint64_t verifiedFrame = 0;
    // Would the skip leave out this buffer's scan now (its size `n` bytes, frame `frame`)?
    bool would_skip(unsigned n, uint64_t frame) const {
        return streak >= kScans && n == bytes && frame >= verifiedFrame && frame - verifiedFrame < kVerifyFrames;
    }
    // After a full scan (made in any case: the skip is only counted): `rewrote` it changed something.
    void scanned(unsigned n, uint64_t frame, bool rewrote, bool skipWouldHave) {
        if (n != bytes) {
            bytes = n;
            streak = 0;
        }
        if (rewrote) {
            streak = 0;
            return;
        }
        if (streak < kScans)
            ++streak;
        if (!skipWouldHave)  // a scan the skip makes too: its check
            verifiedFrame = frame;
    }
};

// The caches' bound (rewritten parameter buffers by content, their ops by content and key) held by age: entries not
// used in the last `keepFrames` frames go, instead of the whole cache at once (made again from scratch: the full grid's
// ~850 new contents a frame filled the 8192 ops in ~10 frames, so every ~10 frames the ~1600 contents bound every frame
// were each worked out again, and the pool's 4096 buffers released at once). Returns how many went.
template <class Map, class LastFrame>
size_t evict_older(Map& m, uint64_t now, uint64_t keepFrames, LastFrame lastFrame) {
    size_t gone = 0;
    for (auto it = m.begin(); it != m.end();) {
        const uint64_t used = lastFrame(it->second);
        if (used + keepFrames < now) {
            it = m.erase(it);
            ++gone;
        } else {
            ++it;
        }
    }
    return gone;
}

}  // namespace acc::rt
