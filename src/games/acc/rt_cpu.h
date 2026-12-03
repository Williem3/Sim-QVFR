// ACC's render-thread CPU (2026-12-02, accfg8): the pieces of our per-draw work timed apart, the cuts that leave out
// work whose result is known to be the same, and the hands-free A/B of those cuts ([experiment] acc_rt_ab).
//
// The full-grid run of 2026-12-02 11:26 (accfg7) had ACC's render thread at 94%: our observers 12.4 ms a frame and the
// cut's own hooks 10.2 ms more, against 5.4-6.2 ms in a solo session. The number of cars drives it (each car's own
// parameter buffers, rewritten for the focus views and the cut, and its draws, cut one by one). Pure logic here, so the
// offline test (tests/acc_rt_cpu_test.cpp) checks it without D3D11.
#pragma once

#include <emmintrin.h>
#include <intrin.h>

#include <cmath>
#include <cstddef>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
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
    double phaseMs = kPhaseMs;  // (round 5's A/B: 10 s)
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
        const int p = t < 0 ? 0 : static_cast<int>(static_cast<int64_t>(t / phaseMs) % (phases < 1 ? 1 : phases));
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


// ---- Round 5 (2026-12-03, acccpu2): the pure parts, checked offline (tests/acc_rt_round5_test.cpp) ----------------

// [experiment] acc_rt_ab=3: three phases, 10 s each (the first 10 frames after a switch left out), so traffic
// differences average out. acccpu3: every phase runs rounds 1-5; 0 "Round 5 (cut)" (acc_rt_fog_twin_keep and
// acc_rt_state_once off), 1 "plus fog keep", 2 "plus state once" (both on). (acccpu2's phases were "All cuts OFF",
// "Rounds 1-4", "Round 5 ON".)
constexpr double kRound5PhaseMs = 10000;
constexpr int kRound5Settle = 10;
constexpr int kRound5Phases = 3;
inline const char* round5_phase_name(int phase) {
    return phase == 0 ? "Round 5 (cut)" : phase == 1 ? "plus fog keep" : "plus state once";
}
// What each phase runs: the cuts and round 5 in all three, fog keep from phase 1, state once in phase 2
struct Round5Phase {
    bool cuts = true, round5 = true, fogKeep = true, stateOnce = true;
};
inline Round5Phase round5_phase(int phase) {
    switch (phase) {
        case 0: return {true, true, false, false};
        case 1: return {true, true, true, false};
        default: return {true, true, true, true};
    }
}

// A cache keyed by a D3D11 object's address that HOLDS the object (AddRef while cached), so the address can't be freed
// and handed to another object while an entry answers for it: the answer stays exact. Round 4's srvResource kept the
// view's address only, and a view freed and made again at its address read the old view's resource ("acc rt check:
// record_lean differs ... the cache's X, the view's own Y", 3.0% of the checks in acccpu1). Entries not used for
// `keep` frames are let go by evict_older (the object freed then, if the game let go of it); T needs AddRef/Release.
// (No Release in the destructor: at the process's end d3d11 may be gone; clear() at the session's end.)
template <class T, class V>
class HeldCache {
public:
    V* find(T* p, uint64_t now) {
        const auto it = map_.find(p);
        if (it == map_.end())
            return nullptr;
        it->second.used = now;
        return &it->second.value;
    }
    V& insert(T* p, const V& v, uint64_t now) {
        auto [it, made] = map_.try_emplace(p);
        if (made)
            p->AddRef();
        it->second.value = v;
        it->second.used = now;
        return it->second.value;
    }
    size_t evict_older(uint64_t now, uint64_t keep) {
        size_t gone = 0;
        for (auto it = map_.begin(); it != map_.end();) {
            if (it->second.used + keep < now) {
                it->first->Release();
                it = map_.erase(it);
                ++gone;
            } else {
                ++it;
            }
        }
        return gone;
    }
    void clear() {
        for (auto& [p, e] : map_)
            p->Release();
        map_.clear();
    }
    size_t size() const { return map_.size(); }

private:
    struct Entry {
        V value{};
        uint64_t used = 0;
    };
    std::unordered_map<T*, Entry> map_;
};

// [experiment] acc_rt_layout_fast: the layout entry's compare of the contents with the last scan's, four words at a
// time (SSE2), the indices of the words that differ into `dirty`; -1 as soon as more than `most` differ (the scan gives
// up: scan_layout's rule). The same answer and the same indices as the word-by-word loop (acc_rt_round5_test).
inline int dirty_words(const uint32_t* a, const uint32_t* b, size_t n, size_t most, std::vector<uint32_t>& dirty) {
    dirty.clear();
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        const __m128i e0 = _mm_cmpeq_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i)),
                                           _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i)));
        const __m128i e1 = _mm_cmpeq_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i + 4)),
                                           _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i + 4)));
        const __m128i e2 = _mm_cmpeq_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i + 8)),
                                           _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i + 8)));
        const __m128i e3 = _mm_cmpeq_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i + 12)),
                                           _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i + 12)));
        const __m128i all = _mm_and_si128(_mm_and_si128(e0, e1), _mm_and_si128(e2, e3));
        if (_mm_movemask_epi8(all) == 0xFFFF)
            continue;  // (16 words the same)
        for (size_t k = i; k < i + 16; ++k)
            if (a[k] != b[k]) {
                if (dirty.size() >= most)
                    return -1;
                dirty.push_back(static_cast<uint32_t>(k));
            }
    }
    for (; i < n; ++i)
        if (a[i] != b[i]) {
            if (dirty.size() >= most)
                return -1;
            dirty.push_back(static_cast<uint32_t>(i));
        }
    return static_cast<int>(dirty.size());
}

// "acc rt load buckets:" frames by the game's draws that frame (the first-lap pack apart from calm traffic): each
// bucket's frames, mean and 95th-percentile frame time, mean hooks CPU and the share over the frame-generation pace
// (27.8 ms: 2x at 72 Hz paces the game to 36 fps). Frame times kept as a histogram of 0.25 ms steps up to 100 ms.
struct LoadBuckets {
    static constexpr int kBuckets = 5;
    static constexpr unsigned kEdges[kBuckets - 1] = {600, 900, 1200, 1500};
    static constexpr int kBins = 400;  // 0.25 ms each, the last holds 100 ms and over
    static constexpr double kPaceMs = 27.8;
    struct Bucket {
        uint64_t frames = 0, over = 0;
        double ms = 0, cpu = 0;
        uint32_t hist[kBins] = {};
    } b[kBuckets];
    static int bucket_of(uint64_t draws) {
        int k = 0;
        while (k < kBuckets - 1 && draws >= kEdges[k])
            ++k;
        return k;
    }
    static const char* name(int k) {
        static const char* const kNames[kBuckets] = {"<600", "600-900", "900-1200", "1200-1500", "1500+"};
        return kNames[k];
    }
    void add(uint64_t draws, double frameMs, double cpuMs) {
        Bucket& x = b[bucket_of(draws)];
        ++x.frames;
        x.ms += frameMs;
        x.cpu += cpuMs;
        x.over += frameMs > kPaceMs ? 1 : 0;
        const int bin = std::clamp(static_cast<int>(frameMs * 4), 0, kBins - 1);
        ++x.hist[bin];
    }
    // The 95th percentile of a bucket's frame times (the upper edge of the bin it falls in), 0 without frames
    static double p95(const Bucket& x) {
        if (!x.frames)
            return 0;
        const uint64_t want = (x.frames * 95 + 99) / 100;
        uint64_t seen = 0;
        for (int i = 0; i < kBins; ++i) {
            seen += x.hist[i];
            if (seen >= want)
                return (i + 1) * 0.25;
        }
        return kBins * 0.25;
    }
    void clear() { *this = LoadBuckets{}; }
    // "<600: 812 frames, 21.3 ms mean, 26.0 p95, hooks 4.91 ms, 3.1% over 27.8 ms; ..." (buckets without frames left out)
    std::string text() const {
        std::string out;
        for (int k = 0; k < kBuckets; ++k) {
            const Bucket& x = b[k];
            if (!x.frames)
                continue;
            const double n = static_cast<double>(x.frames);
            char part[200];
            std::snprintf(part, sizeof(part), "%s%s draws: %llu frames, %.2f ms mean, %.2f p95, hooks %.3f ms, %.1f%% over %.1f ms",
                          out.empty() ? "" : "; ", name(k), static_cast<unsigned long long>(x.frames), x.ms / n, p95(x),
                          x.cpu / n, 100.0 * static_cast<double>(x.over) / n, kPaceMs);
            out += part;
        }
        return out.empty() ? "no frames" : out;
    }
};

// The run's self-check for round 5 (acc_rt_ab=3): fix k's uses in each phase (round5_phase_name): 0 clock_lean,
// 1 dispatch_cut, 2 upload_ring, 3 upload_topup, 4 layout_fast, 5 fog_twin_keep, 6 state_once; and in every phase the
// light gates and the exact compare ran ("acc rt light gates:", "acc rt exact:"). upload_ring: default 0 (left out of
// this build), not required. fog_twin_keep: used only where a fog volume's twin changes size within a frame (not every
// track or setting does), so not required to run. Each fix must run only in its phases (round5_fix_in_phase):
// fog_twin_keep from "plus fog keep", state_once in "plus state once" (required there), the rest in all three.
inline bool round5_fix_in_phase(int k, int phase) {
    const Round5Phase p = round5_phase(phase);
    return k == 5 ? p.fogKeep : k == 6 ? p.stateOnce : p.cuts && p.round5;
}
struct Round5TestFacts {
    int abMode = 0;
    unsigned phasesDone = 0;  // bits 0-2
    static constexpr int kFixes = 7;
    uint64_t uses[3][kFixes] = {};
    uint64_t gates[3] = {}, exact[3] = {};  // light gates run and exact compares made, by phase
    bool keys[kFixes] = {};
    bool multiView = false, dlss = false, checkOn = false, full = false;
    bool steady = false;  // acc_rt_ab=4 (acccpu3b): "plus state once" held all session: only that phase is checked
    uint64_t checked = 0;
};
inline std::string round5_test_problems(const Round5TestFacts& f) {
    static const char* const kFix[Round5TestFacts::kFixes] = {"acc_rt_clock_lean",   "acc_rt_dispatch_cut",
                                                             "acc_rt_upload_ring",  "acc_rt_upload_topup",
                                                             "acc_rt_layout_fast",  "acc_rt_fog_twin_keep",
                                                             "acc_rt_state_once"};
    const auto required = [](int k) { return k != 2 && k != 5; };  // (upload_ring left out; fog_twin_keep: when asked)
    std::string out;
    const auto add = [&out](const std::string& s) { out += (out.empty() ? "" : "; ") + s; };
    if (f.abMode != 3)
        add("acc_rt_ab is not 3 or 4 (round 5's three phases, or its steady phase)");
    if (!f.dlss)
        add("DLSS not built in (NGX stubs)");
    if (!f.checkOn)
        add("acc_rt_check is off");
    for (int k = 0; k < Round5TestFacts::kFixes; ++k)
        if (!f.keys[k] && k != 2)  // (acc_rt_upload_ring: left out, not required; fog_twin_keep: default 1, asked for)
            add(std::string(kFix[k]) + "=0");
    if (!f.full)
        return out;
    if (!f.multiView)
        add("no MVR or SMVR draws");
    if (f.phasesDone != 7 && !f.steady)
        add("the A/B's phases didn't all run");
    if (f.checkOn && !f.checked)
        add("acc_rt_check made no checks");
    for (int ph = f.steady ? 2 : 0; ph < 3; ++ph) {
        if (!f.gates[ph])
            add(std::string("no light gate in \"") + round5_phase_name(ph) + "\"");
        if (!f.exact[ph])
            add(std::string("no exact compare in \"") + round5_phase_name(ph) + "\"");
    }
    for (int k = 0; k < Round5TestFacts::kFixes; ++k)
        for (int ph = f.steady ? 2 : 0; ph < 3; ++ph) {
            if (!round5_fix_in_phase(k, ph)) {
                if (f.uses[ph][k])
                    add(std::string(kFix[k]) + " ran in \"" + round5_phase_name(ph) + "\"");
            } else if (f.keys[k] && required(k) && !f.uses[ph][k]) {
                add(std::string(kFix[k]) + " didn't run in \"" + round5_phase_name(ph) + "\"");
            }
        }
    return out;
}

// ---- acccpu3's diagnostics (pure: tested offline in acc_rt_diag_test) ----------------------------------------------

// A draw's class for "acc rt cb by class:": what the 2026-12-03 census found the cut's one-eye draws to be. `pair`: a
// two-eye draw (MVR/SMVR/instanced); `count`: its vertex or index count; `rtCount`: the targets bound; `depth`: a depth
// target bound. Dispatches are their own class.
enum DrawClass : int { kClassPair, kClassFullScreen, kClassBox36, kClassDepthOnly, kClassVolume, kClassScene, kClassDispatch, kClassCount };
inline const char* draw_class_name(int c) {
    static const char* const kNames[kClassCount] = {"two-eye", "full-screen", "36-vertex depth-only boxes", "other depth-only",
                                                    "lights/decals (1-3 targets)", "scene (4+ targets)", "dispatches"};
    return c >= 0 && c < kClassCount ? kNames[c] : "?";
}
inline int draw_class(bool dispatch, bool pair, unsigned count, int rtCount, bool depth) {
    if (dispatch)
        return kClassDispatch;
    if (pair)
        return kClassPair;
    if (count <= 6 && !depth)
        return kClassFullScreen;
    if (rtCount == 0)
        return count == 36 ? kClassBox36 : kClassDepthOnly;
    return rtCount >= 4 ? kClassScene : kClassVolume;
}

// The light gate's depth bands (UE's reversed-Z, infinite far plane: view distance = near plane / depth): near (the
// cockpit, under 1.5 m), mid (the track close by, under 30 m), far (scenery past 30 m), sky (depth 0).
enum DepthBand : int { kBandNear, kBandMid, kBandFar, kBandSky, kBandCount };
inline const char* depth_band_name(int b) {
    static const char* const kNames[kBandCount] = {"near", "mid", "far", "sky"};
    return b >= 0 && b < kBandCount ? kNames[b] : "?";
}
inline int depth_band(float depth, double nearPlaneCm) {
    if (!(depth > 0))
        return kBandSky;
    const double cm = (nearPlaneCm > 0 ? nearPlaneCm : 10.0) / depth;
    return cm < 150 ? kBandNear : cm < 3000 ? kBandMid : kBandFar;
}

// Per band: the focus view's and the eye's colour sums at the same points (r, g, b), their count.
struct BandSums {
    double f[kBandCount][3] = {}, e[kBandCount][3] = {};
    uint64_t n[kBandCount] = {};
    void add(int band, const float* cf, const float* ce) {
        for (int c = 0; c < 3; ++c) {
            f[band][c] += cf[c];
            e[band][c] += ce[c];
        }
        ++n[band];
    }
    // The focus/eye ratio of channel c (3: r + g + b) in a band; 0 without light.
    double ratio(int band, int c) const {
        double a = 0, b = 0;
        for (int k = 0; k < 3; ++k)
            if (c == 3 || c == k) {
                a += f[band][k];
                b += e[band][k];
            }
        return b > 1e-9 ? a / b : 0;
    }
    // The channel furthest from 1 (signed, -1 none): what "OFF BY" names
    double worst_off(int band, int* channel = nullptr) const {
        double w = 0;
        int at = -1;
        for (int c = 0; c < 3; ++c) {
            const double r = ratio(band, c);
            if (r > 0 && std::fabs(r - 1) > std::fabs(w))
                w = r - 1, at = c;
        }
        if (channel)
            *channel = at;
        return w;
    }
};
// The band ratios over a phase: each gate's ratio (per channel) summed, and the worst (furthest from 1, signed)
struct BandTally {
    double sum[kBandCount][3] = {}, worst[kBandCount] = {};
    uint64_t n[kBandCount] = {};
    void add(const BandSums& s, uint64_t minPoints = 16) {
        for (int b = 0; b < kBandCount; ++b) {
            if (s.n[b] < minPoints || s.ratio(b, 3) <= 0)
                continue;
            for (int c = 0; c < 3; ++c)
                sum[b][c] += s.ratio(b, c);
            ++n[b];
            const double w = s.worst_off(b);
            if (std::fabs(w) > std::fabs(worst[b]))
                worst[b] = w;
        }
    }
};

// "acc rt state repeat:" one draw's bound-state signature against the last draw's: repeats in a row, the longest run
struct RepeatRun {
    uint64_t last = 0, draws = 0, repeats = 0, run = 0, longest = 0;
    bool have = false;
    void add(uint64_t sig) {
        ++draws;
        if (have && sig == last) {
            ++repeats;
            ++run;
            longest = run > longest ? run : longest;
        } else {
            run = 0;
        }
        last = sig;
        have = true;
    }
    void cut() { have = false; run = 0; }  // (another kind of draw between: not "in a row")
};

// Which floats a rewrite changed: per float index, the times it changed and a value seen before and after
struct ChangedFloats {
    struct At {
        uint64_t times = 0;
        float was = 0, now = 0;
    };
    std::vector<At> at;
    uint64_t rewrites = 0, unchanged = 0, floatsChanged = 0;
    void add(const float* src, const float* out, size_t n) {
        if (at.size() < n)
            at.resize(n);
        ++rewrites;
        size_t k = 0;
        for (size_t i = 0; i < n; ++i)
            if (std::memcmp(&src[i], &out[i], 4) != 0) {
                ++k;
                if (at[i].times++ == 0) {
                    at[i].was = src[i];
                    at[i].now = out[i];
                }
            }
        floatsChanged += k;
        unchanged += k ? 0 : 1;
    }
    // The `top` floats changed most: "[c3.y] 355 (0.5 -> 0.31)", by count
    std::string text(size_t top) const {
        std::vector<size_t> idx;
        for (size_t i = 0; i < at.size(); ++i)
            if (at[i].times)
                idx.push_back(i);
        std::sort(idx.begin(), idx.end(), [this](size_t a, size_t b) { return at[a].times > at[b].times || (at[a].times == at[b].times && a < b); });
        std::string out;
        for (size_t k = 0; k < idx.size() && k < top; ++k) {
            char part[96];
            std::snprintf(part, sizeof(part), "%s[c%zu.%c] %llu (%.6g -> %.6g)", out.empty() ? "" : ", ", idx[k] / 4,
                          "xyzw"[idx[k] % 4], static_cast<unsigned long long>(at[idx[k]].times), at[idx[k]].was, at[idx[k]].now);
            out += part;
        }
        if (idx.size() > top)
            out += ", " + std::to_string(idx.size() - top) + " more floats";
        return out.empty() ? "none" : out;
    }
};

// ---- acccpu3 change A (2026-12-03): [experiment] acc_rt_state_once, the pure part (tests/acc_rt_state_once_test.cpp) --
// The cut's bound-state path decided once per state, not once per draw. The old way set the cut's constant buffers
// (the slots whose cut copy differs from the game's), fog views and viewports before each draw and put the game's back
// after it. Now the state a draw set is left in the context, the next draw sets only the slots whose wanted binding
// differs from what the context holds, and the game's own go back only before something else reads the context (a
// draw we don't cut, the focus views' redraw, a dispatch, a clear, our own work, the frame's end).
// StateMirror tracks what the context holds in the cut's slots: the game's own (as the game bound them, which the
// caller tracks) except where `ours` marks the cut's left there. A game bind over a slot puts the game's in it: that
// slot is the game's again (game_binds), so the next draw sets the cut's there again even when the game re-bound the
// very buffer it had (the mirror never assumes the slot still holds ours). N slots in each of two stages (VS, PS), and
// up to 32 views (the pixel shader's: the fog volumes).
template <int N>
struct StateMirror {
    static_assert(N >= 1 && N <= 32, "slots in a 32-bit mask");
    const void* held[2][N] = {};   // the cut's binding left in slot i (where ours[st] has bit i)
    uint32_t ours[2] = {};
    const void* heldView[32] = {};
    uint32_t oursViews = 0;
    struct Range {
        int lo = N, hi = 0;  // the slots to set: [lo, hi) (lo >= hi: none)
        bool empty() const { return lo >= hi; }
    };
    // What slot i of stage st holds now (`game`: the game's own bindings of that stage)
    const void* now(int st, int i, const void* const* game) const {
        return (ours[st] >> i) & 1u ? held[st][i] : game[i];
    }
    // A draw wants `want` bound (the old way's binding: the cut's copy where it has one, else the game's own): the
    // range of slots to set (set them to want[lo..hi): a slot inside that already holds its want is set to the same),
    // and the mirror as it will be once they are set.
    Range want_slots(int st, const void* const* want, const void* const* game) {
        Range r;
        for (int i = 0; i < N; ++i)
            if (want[i] != now(st, i, game)) {
                if (r.lo == N)
                    r.lo = i;
                r.hi = i + 1;
            }
        for (int i = r.lo; i < r.hi; ++i) {
            if (want[i] != game[i]) {
                ours[st] |= 1u << i;
                held[st][i] = want[i];
            } else {
                ours[st] &= ~(1u << i);
            }
        }
        return r;
    }
    // View slot i wanted as `want` (`game`: the game's view there): true when it must be set (the mirror then as set)
    bool want_view(int i, const void* want, const void* game) {
        const void* cur = (oursViews >> i) & 1u ? heldView[i] : game;
        if (want == cur)
            return false;
        if (want != game) {
            oursViews |= 1u << i;
            heldView[i] = want;
        } else {
            oursViews &= ~(1u << i);
        }
        return true;
    }
    // The game binds `count` slots from `start` of stage st (or views): its own are there now
    static uint32_t span(unsigned start, unsigned count, unsigned limit) {
        if (start >= limit || !count)
            return 0;
        const unsigned end = start + count < limit ? start + count : limit;
        const uint64_t bits = ((uint64_t(1) << end) - 1) & ~((uint64_t(1) << start) - 1);
        return static_cast<uint32_t>(bits);
    }
    void game_binds(int st, unsigned start, unsigned count) { ours[st] &= ~span(start, count, N); }
    void game_binds_views(unsigned start, unsigned count) { oursViews &= ~span(start, count, 32); }
    // ClearState: nothing of ours (or the game's) left bound
    void cleared() { ours[0] = ours[1] = oursViews = 0; }
    bool any() const { return (ours[0] | ours[1] | oursViews) != 0; }
    // Putting the game's back: the range of stage st to set to the game's own (empty: none), the mirror then clear
    Range put_back(int st) {
        Range r;
        const uint32_t m = ours[st];
        ours[st] = 0;
        for (int i = 0; i < N; ++i)
            if ((m >> i) & 1u) {
                if (r.lo == N)
                    r.lo = i;
                r.hi = i + 1;
            }
        return r;
    }
    uint32_t put_back_views() {
        const uint32_t m = oursViews;
        oursViews = 0;
        return m;
    }
};

}  // namespace acc::rt
