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
#include <string>
#include <vector>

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
    int phase = -1;  // 0: cuts ON, 1: cuts OFF; -1: not started (round 4's A/B: three phases, 0 to 2)
    int phases = 2;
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
        const int p = t < 0 ? 0 : static_cast<int>(static_cast<int64_t>(t / kPhaseMs) % (phases < 1 ? 1 : phases));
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

// ---- Round 4 (2026-12-03, acccpu1): the pure parts, checked offline (tests/acc_rt_round4_test.cpp) ----------------

// [experiment] acc_rt_ab=1 in round 4's build: three phases of 30 s. Which of round 4's fixes run in each (rounds 1-3
// always on): 0 "Round 4 OFF", 1 "Round 4 ON, MVR per draw" (all but acc_rt_mvr_sticky), 2 "Round 4 ON".
struct Round4Phase {
    bool fixes = true;   // acc_rt_buffer_info, acc_rt_mvr_plan, acc_rt_upload_reuse, acc_rt_record_lean
    bool sticky = true;  // acc_rt_mvr_sticky
};
inline Round4Phase round4_phase(int phase) {
    switch (phase) {
        case 0: return {false, false};
        case 1: return {true, false};
        default: return {true, true};
    }
}
inline const char* round4_phase_name(int phase) {
    return phase == 0 ? "Round 4 OFF" : phase == 1 ? "Round 4 ON, MVR per draw" : "Round 4 ON";
}

// [experiment] acc_rt_buffer_info: a two-eye draw's slot found to have nothing to do (not a View, no translucency
// parameters to rewrite) holds for as long as every input of that answer is the same: the buffer's contents (its
// shadow's generation, unique over the session), the value map (its stamp), the cut or the focus pair, the previous
// frame's rule (its key) and the rewrite's switches (on, the HZB's size, a value map at all). A pointer the game freed
// and got back for another buffer is written through Map/UpdateSubresource before use (a new generation) or keeps the
// old contents' answer exactly as today's per-call path would (it reads the same shadow).
struct NoneVerdict {
    uint64_t generation = ~0ull, stamp = ~0ull, prevKey = 0;
    int phase = -1;    // 0 the focus pair, 1 the cut
    uint32_t inputs = 0;  // the rewrite's switches and the HZB's size, packed (pair_params_cb's early returns)
    bool holds(uint64_t g, uint64_t s, uint64_t p, int ph, uint32_t in) const {
        return generation == g && stamp == s && prevKey == p && phase == ph && inputs == in;
    }
    void set(uint64_t g, uint64_t s, uint64_t p, int ph, uint32_t in) {
        generation = g;
        stamp = s;
        prevKey = p;
        phase = ph;
        inputs = in;
    }
    void clear() { generation = ~0ull; }
};

// [experiment] acc_rt_mvr_plan: what an MVR draw resolves from its shaders (the vertex shader's twin, the SMVR layout's
// twin, the leaf and position twins), kept per (vertex shader, pixel shader, input layout) until any table or setting
// it was resolved from changes (a serial bumped there).
struct PlanKey {
    const void* vs = nullptr;
    const void* ps = nullptr;
    const void* layout = nullptr;
    bool operator==(const PlanKey& o) const { return vs == o.vs && ps == o.ps && layout == o.layout; }
};
struct PlanKeyHash {
    size_t operator()(const PlanKey& k) const {
        uint64_t h = reinterpret_cast<uintptr_t>(k.vs) * 0x9E3779B97F4A7C15ull;
        h ^= reinterpret_cast<uintptr_t>(k.ps) * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2);
        h ^= reinterpret_cast<uintptr_t>(k.layout) * 0x165667B19E3779F9ull + (h << 6) + (h >> 2);
        return static_cast<size_t>(h ^ (h >> 31));
    }
};
// An entry of a cache whose entries all go stale together: valid while its serial is the cache's.
template <class Value>
struct Serialed {
    uint64_t serial = 0;  // 0: never resolved
    Value value{};
    bool fresh(uint64_t now) const { return serial != 0 && serial == now; }
};

// [experiment] acc_rt_upload_reuse: a pooled parameter buffer let go by the pool's age bound may be filled again for
// other contents of its size instead of a new one being made, only when nothing can still read its old contents: not
// bound or used this frame or the last (`lastFrame` + 1 < `now`), held by nothing but the free list (its reference
// count 1: no copy, memo or slot of ours keeps it), and in no open deferred list of ours.
inline bool pool_reusable(uint64_t lastFrame, uint64_t now, unsigned long refs, bool inOpenList) {
    return lastFrame + 1 < now && refs == 1 && !inOpenList;
}

// [experiment] acc_rt_record_lean: the resources a deferred list's draws read as the game's own, as a flat set kept
// across lists (open addressing, cleared by an epoch: no allocation per insert or per list once grown).
class FlatPtrSet {
public:
    void insert(const void* p) {
        if (!p)
            return;
        if ((count_ + 1) * 2 > slots_.size())
            grow();
        size_t i = slot(p);
        for (;;) {
            Slot& s = slots_[i];
            if (s.epoch != epoch_) {
                s.ptr = p;
                s.epoch = epoch_;
                ++count_;
                return;
            }
            if (s.ptr == p)
                return;
            i = (i + 1) & (slots_.size() - 1);
        }
    }
    bool contains(const void* p) const {
        if (!p || slots_.empty())
            return false;
        size_t i = slot(p);
        for (;;) {
            const Slot& s = slots_[i];
            if (s.epoch != epoch_)
                return false;
            if (s.ptr == p)
                return true;
            i = (i + 1) & (slots_.size() - 1);
        }
    }
    void clear() {
        count_ = 0;
        if (++epoch_ == 0) {  // (wrapped: every slot's epoch made stale by hand once)
            for (Slot& s : slots_)
                s.epoch = 0;
            epoch_ = 1;
        }
    }
    size_t size() const { return count_; }
    size_t capacity() const { return slots_.size(); }

private:
    struct Slot {
        const void* ptr = nullptr;
        uint32_t epoch = 0;
    };
    size_t slot(const void* p) const {
        uint64_t h = reinterpret_cast<uintptr_t>(p) * 0x9E3779B97F4A7C15ull;
        return static_cast<size_t>(h >> 20) & (slots_.size() - 1);
    }
    void grow() {
        std::vector<Slot> old;
        old.swap(slots_);
        slots_.assign(old.empty() ? 256 : old.size() * 2, Slot{});
        const uint32_t e = epoch_;
        count_ = 0;
        for (const Slot& s : old)
            if (s.epoch == e)
                insert(s.ptr);
    }
    std::vector<Slot> slots_;
    uint32_t epoch_ = 1;
    size_t count_ = 0;
};

// The test run's self-check ("acc rt test:"): what one run needs to answer every question, so it can't be silently
// invalid. `uses[phase][fix]`: each fix's uses in each of the A/B's phases (fix: 0 buffer_info, 1 mvr_plan, 2 mvr_sticky,
// 3 upload_reuse, 4 record_lean, 5 late twins' MVR draws). Empty answer: valid.
struct Round4TestFacts {
    int abMode = 0;               // acc_rt_ab (1: round 4's three phases)
    unsigned phasesDone = 0;      // phases that ran to their end (bits 0-2)
    uint64_t uses[3][6] = {};
    bool keys[6] = {};            // each fix's key (late twins: acc_mvr_late_twins)
    uint64_t earlyShaders = 0;    // shaders kept before the session (late twins: nothing to use without them)
    bool multiView = false;       // MVR or SMVR drew focus views
    bool dlss = false;            // the build has NVIDIA's NGX (not its stubs)
    bool checkOn = false;         // acc_rt_check
    uint64_t checked = 0;         // its checks made
    bool full = false;            // the whole round of phases seen (else: only the static checks)
};
inline std::string round4_test_problems(const Round4TestFacts& f) {
    static const char* const kFix[6] = {"acc_rt_buffer_info", "acc_rt_mvr_plan", "acc_rt_mvr_sticky", "acc_rt_upload_reuse",
                                        "acc_rt_record_lean", "acc_mvr_late_twins"};
    std::string out;
    const auto add = [&out](const std::string& s) { out += (out.empty() ? "" : "; ") + s; };
    if (f.abMode != 1)
        add("acc_rt_ab is not 1 (round 4's three phases)");
    if (!f.dlss)
        add("DLSS not built in (NGX stubs)");
    if (!f.checkOn)
        add("acc_rt_check is off");
    for (int k = 0; k < 5; ++k)  // (acc_mvr_late_twins is off by default: not required)
        if (!f.keys[k])
            add(std::string(kFix[k]) + "=0");
    if (!f.full)
        return out;
    if (!f.multiView)
        add("no MVR or SMVR draws");
    if (f.phasesDone != 7)
        add("the A/B's phases didn't all run");
    if (f.checkOn && !f.checked)
        add("acc_rt_check made no checks");
    for (int k = 0; k < 6; ++k) {
        if (k == 5 && !f.earlyShaders)
            continue;  // (no shader made before the session: nothing for late twins to do, not a fault)
        // phase 0: round 4 off; 1: all but sticky; 2: all
        if (f.uses[0][k])
            add(std::string(kFix[k]) + " ran in \"Round 4 OFF\"");
        if (k == 5)
            continue;  // (late twins: used only where an early shader draws with MVR: reported, not required)
        const bool want1 = k != 2;
        if (want1 && !f.uses[1][k])
            add(std::string(kFix[k]) + " didn't run in \"Round 4 ON, MVR per draw\"");
        if (!want1 && f.uses[1][k])
            add(std::string(kFix[k]) + " ran in \"Round 4 ON, MVR per draw\"");
        if (!f.uses[2][k])
            add(std::string(kFix[k]) + " didn't run in \"Round 4 ON\"");
    }
    return out;
}

// The first `kKeep` differences a check found, as text for the log
struct DiffNotes {
    static constexpr unsigned kKeep = 5;
    uint64_t checked = 0, differ = 0;
    std::string first[kKeep];
    unsigned kept = 0;
    void note(bool same, const std::string& what) {
        ++checked;
        if (same)
            return;
        ++differ;
        if (kept < kKeep)
            first[kept++] = what;
    }
};

}  // namespace acc::rt
