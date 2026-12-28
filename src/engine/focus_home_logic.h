// Where the D3D12 multi-view service's focus views would live if slice 1 of the game's eye targets didn't limit them
// (the "focus home"): kept in the slice, in a companion texture of their own, or upscaled from the largest size the
// limits leave. Pure, tested offline (tests/focus_home_test.cpp). For now only reported (engine/multiview/'s
// "focus home: report:" line): nothing is drawn differently. No D3D12 objects here.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace simqvfr::mv12 {

// A companion texture's sizes step by 64 px (fewer reallocations on a slider drag, the hysteresis's unit).
inline constexpr uint32_t kHomeStep = 64;
// One view's limit each way: two views side by side reach D3D12's 16384 px texture limit.
inline constexpr uint32_t kHomeViewMax = 8192;

enum class FocusHome : uint8_t { kSlice, kCompanion, kUpscale };
enum class HomeLimit : uint8_t { kNone, kSize, kMemory };

inline const char* focus_home_name(FocusHome h) {
    return h == FocusHome::kCompanion ? "companion" : h == FocusHome::kUpscale ? "upscale" : "slice";
}
inline const char* home_limit_name(HomeLimit l) {
    return l == HomeLimit::kSize ? "size" : l == HomeLimit::kMemory ? "memory" : "none";
}

struct FocusHomePlan {
    bool valid = false;  // false: an input was 0 (nothing planned; everything below 0)
    FocusHome home = FocusHome::kSlice;
    uint32_t eyeW = 0, eyeH = 0;      // the eye it was planned for (a previous plan of another eye carries nothing)
    uint32_t drawnW = 0, drawnH = 0;  // one focus view as drawn (even)
    uint32_t texW = 0, texH = 0;      // one view's share of the companion texture (64 steps); 0 in the slice
    uint64_t extraBytes = 0;          // the companion's bytes: 2 x texW x texH x bytes per focus pixel
    HomeLimit limit = HomeLimit::kNone;
    double share = 0;           // drawn / asked, linear (the smaller of the two ways)
    bool sliceInstead = false;  // the limits left no more than the slice holds: drawn in the slice
    bool held = false;          // kept off the slice although asked fits the eye (within one step of it)
    uint64_t neededBytes = 0;   // the full companion (asked, within the size limit, 64 steps): what memory refused
};

namespace home_detail {

inline uint64_t round_up_step(uint64_t v) {
    return (v + kHomeStep - 1) / kHomeStep * kHomeStep;
}
// floor(v) & ~1 for a finite v >= 0, saturated (a tiny tolerance so 8194 x (8192 / 8194) stays 8192).
inline uint32_t even_floor(double v) {
    if (!(v > 0)) return 0;
    v = std::min(v + 1e-7, 2147483646.0);
    return static_cast<uint32_t>(v) & ~1u;
}
// The companion's bytes, saturated at UINT64_MAX (a NaN or negative bytes per pixel counts as 0).
inline uint64_t companion_bytes(uint64_t texW, uint64_t texH, double bytes) {
    if (!(bytes > 0) || !std::isfinite(bytes)) return 0;
    const double b = 2.0 * static_cast<double>(texW) * static_cast<double>(texH) * bytes;
    return b >= 18446744073709549568.0 ? UINT64_MAX : static_cast<uint64_t>(std::ceil(b));
}

}  // namespace home_detail

// What slice 1 holds of `asked`, by focus_size's rule: whole (aspect kept) within the eye, even, at least 16.
inline void focus_slice_size(uint32_t eyeW, uint32_t eyeH, uint32_t askedW, uint32_t askedH, uint32_t& w, uint32_t& h) {
    double dw = askedW, dh = askedH;
    const double fit = std::min(dw > eyeW ? eyeW / dw : 1.0, dh > eyeH ? eyeH / dh : 1.0);
    if (fit < 1.0) {
        dw *= fit;
        dh *= fit;
    }
    dw = std::clamp(dw, 16.0, static_cast<double>(std::max<uint32_t>(16, eyeW)));
    dh = std::clamp(dh, 16.0, static_cast<double>(std::max<uint32_t>(16, eyeH)));
    auto even = [](double v) { return std::max<uint32_t>(16, static_cast<uint32_t>(v) & ~1u); };
    w = std::min(even(dw), std::max<uint32_t>(16, eyeW & ~1u));
    h = std::min(even(dh), std::max<uint32_t>(16, eyeH & ~1u));
}

// The focus views' home for one eye size and one asked size per view.
//  rooms: the room textures of this atlas; bytes: their slice-1 bytes per focus pixel, summed over all of them (each
//  room would need its own companion); budget: bytes still free under the memory guard for companions (UINT64_MAX: no
//  limit, or not known). At report time no companion exists, so nothing of ours is counted twice; once companions are
//  made, the caller adds a live companion's own bytes back to `budget` before planning again.
//  previous: the last plan (hysteresis): off the slice as soon as asked exceeds the eye, back only once it is a step
//  below it each way; a companion texture kept while asked fits it and it is at most a step larger than needed.
//  The hysteresis never breaks the size or memory limits.
inline FocusHomePlan plan_focus_home(uint32_t eyeW, uint32_t eyeH, uint32_t askedW, uint32_t askedH, uint32_t rooms,
                                     double bytes, uint64_t budget, const FocusHomePlan* previous = nullptr) {
    using namespace home_detail;
    FocusHomePlan p;
    if (!eyeW || !eyeH || !askedW || !askedH) return p;
    if (!(bytes > 0) || !std::isfinite(bytes) || !rooms) bytes = 0;  // (memory not known: never the limit)
    p.valid = true;
    p.eyeW = eyeW;
    p.eyeH = eyeH;
    const FocusHomePlan* prev =
        previous && previous->valid && previous->eyeW == eyeW && previous->eyeH == eyeH ? previous : nullptr;
    const bool prevOff = prev && prev->home != FocusHome::kSlice;
    uint32_t sliceW = 0, sliceH = 0;
    focus_slice_size(eyeW, eyeH, askedW, askedH, sliceW, sliceH);
    auto share = [&](uint32_t w, uint32_t h) { return std::min(double(w) / askedW, double(h) / askedH); };
    auto inSlice = [&](HomeLimit why, bool instead) {
        p.home = FocusHome::kSlice;
        p.drawnW = sliceW;
        p.drawnH = sliceH;
        p.texW = p.texH = 0;
        p.extraBytes = 0;
        p.limit = why;
        p.sliceInstead = instead;
        p.held = false;
        p.share = share(sliceW, sliceH);
        return p;
    };
    // The texture for a drawn size: the previous one kept while the size fits it and it is at most a step larger.
    auto texture = [&](uint32_t w, uint32_t h, uint32_t& tw, uint32_t& th) {
        tw = static_cast<uint32_t>(round_up_step(w));
        th = static_cast<uint32_t>(round_up_step(h));
        if (prevOff && prev->texW >= tw && prev->texH >= th && prev->texW - tw <= kHomeStep &&
            prev->texH - th <= kHomeStep && prev->texW <= kHomeViewMax && prev->texH <= kHomeViewMax &&
            companion_bytes(prev->texW, prev->texH, bytes) <= budget) {
            tw = prev->texW;
            th = prev->texH;
        }
    };
    auto offSlice = [&](FocusHome home, uint32_t w, uint32_t h, HomeLimit why) {
        p.home = home;
        p.drawnW = w;
        p.drawnH = h;
        texture(w, h, p.texW, p.texH);
        p.extraBytes = companion_bytes(p.texW, p.texH, bytes);
        p.limit = why;
        p.sliceInstead = false;
        p.share = share(w, h);
        return p;
    };

    const double fSize = std::min({1.0, double(kHomeViewMax) / askedW, double(kHomeViewMax) / askedH});
    p.neededBytes = companion_bytes(round_up_step(std::max<uint32_t>(16, even_floor(askedW * fSize))),
                                    round_up_step(std::max<uint32_t>(16, even_floor(askedH * fSize))), bytes);
    const bool fits = askedW <= eyeW && askedH <= eyeH;
    const uint32_t wantW = std::max<uint32_t>(16, askedW & ~1u), wantH = std::max<uint32_t>(16, askedH & ~1u);
    const bool wantFits = round_up_step(wantW) <= kHomeViewMax && round_up_step(wantH) <= kHomeViewMax;
    if (fits) {
        // Back to the slice only a step below the eye each way; held off it otherwise (asked fits any limit then
        // unless the memory guard refuses the companion).
        const bool wellInside = uint64_t(askedW) + kHomeStep <= eyeW && uint64_t(askedH) + kHomeStep <= eyeH;
        if (!prevOff || wellInside) return inSlice(HomeLimit::kNone, false);
        uint32_t tw, th;
        texture(wantW, wantH, tw, th);
        if (companion_bytes(tw, th, bytes) > budget) return inSlice(HomeLimit::kNone, false);
        p.held = true;
        return offSlice(FocusHome::kCompanion, wantW, wantH, HomeLimit::kNone);
    }
    if (wantFits) {
        uint32_t tw, th;
        texture(wantW, wantH, tw, th);
        if (companion_bytes(tw, th, bytes) <= budget)
            return offSlice(FocusHome::kCompanion, wantW, wantH, HomeLimit::kNone);
    }

    // Upscale: the largest size (aspect kept) within both limits. The size limit alone first.
    uint32_t bestW = even_floor(askedW * fSize), bestH = even_floor(askedH * fSize);
    HomeLimit why = HomeLimit::kSize;
    if (companion_bytes(round_up_step(bestW), round_up_step(bestH), bytes) > budget) {
        // The memory limit: each texture width a step apart (128 at most), its height the most the budget leaves.
        why = HomeLimit::kMemory;
        bestW = bestH = 0;
        for (uint32_t tw = kHomeStep; tw <= kHomeViewMax; tw += kHomeStep) {
            const double perRow = 2.0 * tw * bytes;  // (bytes > 0 here: with 0 nothing is over the budget)
            const double rows = std::floor(static_cast<double>(budget) / perRow);
            const uint32_t th =
                static_cast<uint32_t>(std::min<double>(kHomeViewMax, std::floor(rows / kHomeStep) * kHomeStep));
            if (!th) break;  // (wider ones leave even less)
            const double f = std::min({fSize, double(tw) / askedW, double(th) / askedH});
            const uint32_t w = even_floor(askedW * f), h = even_floor(askedH * f);
            if (!w || !h || companion_bytes(round_up_step(w), round_up_step(h), bytes) > budget) continue;
            if (uint64_t(w) * h > uint64_t(bestW) * bestH) {
                bestW = w;
                bestH = h;
            }
        }
    }
    // Not more than the slice holds: drawn in the slice, said so.
    if (!bestW || !bestH || (bestW <= sliceW && bestH <= sliceH)) return inSlice(why, true);
    // The kept texture (hysteresis) only where it still keeps the limits: offSlice's texture() checks the budget.
    return offSlice(FocusHome::kUpscale, bestW, bestH, why);
}

// ---- focus textures ([experiment] ace_multiview_focus_textures): the focus views in a one-slice texture of their own
// size beside each room, used only when slice 1 can't hold the asked size ----

// Whether the asked size needs them: slice 1 (the eye) doesn't hold it whole.
inline bool focus_textures_needed(uint32_t eyeW, uint32_t eyeH, uint32_t askedW, uint32_t askedH) {
    return eyeW && eyeH && askedW && askedH && (askedW > eyeW || askedH > eyeH);
}

// The size one focus view is drawn at in them: as asked (even, at least 16), scaled down whole (aspect kept) to
// kHomeViewMax each way past it (`limited` then: the caller says so). Two views side by side: 2 w x h.
inline void focus_texture_size(uint32_t askedW, uint32_t askedH, uint32_t& w, uint32_t& h, bool& limited) {
    const double f = std::min({1.0, double(kHomeViewMax) / std::max<uint32_t>(1, askedW),
                               double(kHomeViewMax) / std::max<uint32_t>(1, askedH)});
    limited = f < 1.0;
    w = std::clamp<uint32_t>(home_detail::even_floor(askedW * f), 16, kHomeViewMax);
    h = std::clamp<uint32_t>(home_detail::even_floor(askedH * f), 16, kHomeViewMax);
}

// When to make, keep or let go of them, fed once a frame. A new size (or need) is acted on once it held `settleMs`
// (a slider drag makes them once, at the end); rooms made or released while they are in use make the set again at
// once (every room in use has its texture or none is used). A failed creation is asked again for another size, when
// rooms came or went, when the process's usage dropped by what the set needs (`freed`), else after a growing wait
// (5 s, 15 s, then every 60 s): never a large allocation tried every few seconds. A growing set that failed while a
// smaller one was in use is asked again once, at `retryAt`, after the old one was really let go.
enum class TexAction : uint8_t { kKeep, kMake, kDrop };
struct FocusTexturesPlan {
    static constexpr uint64_t kRetryMs[3] = {5000, 15000, 60000};
    uint64_t settleMs = 500;
    bool on = false;  // in use (the size below)
    uint32_t w = 0, h = 0;
    bool wanted = false;
    uint32_t wantW = 0, wantH = 0;
    uint64_t wantSince = 0;
    bool failed = false;
    uint32_t failW = 0, failH = 0;
    uint64_t failMs = 0;
    uint32_t failCount = 0;  // failures in a row at that size
    uint64_t retryAt = 0;    // (a frame) the once-only retry after the old set went; 0: none
    uint64_t retryWaitMs() const { return kRetryMs[failCount ? std::min<uint32_t>(failCount, 3) - 1 : 0]; }

    // dropNow: video memory short, a set no longer needed is let go without the settle (its memory back sooner).
    TexAction step(bool needed, uint32_t sw, uint32_t sh, uint64_t nowMs, uint64_t frame, bool roomsChanged,
                   bool freed = false, bool dropNow = false) {
        if (!needed) sw = sh = 0;
        if (needed != wanted || sw != wantW || sh != wantH) {
            wanted = needed;
            wantW = sw;
            wantH = sh;
            wantSince = nowMs;
        }
        const bool settled = nowMs - wantSince >= settleMs;
        if (!needed) return on && (settled || dropNow) ? TexAction::kDrop : TexAction::kKeep;
        if (on && sw == w && sh == h) return roomsChanged ? TexAction::kMake : TexAction::kKeep;
        if (!settled) return TexAction::kKeep;
        if (failed && sw == failW && sh == failH) {
            if (retryAt && frame >= retryAt) {
                retryAt = 0;
                return TexAction::kMake;
            }
            if (roomsChanged || freed || nowMs - failMs >= retryWaitMs()) return TexAction::kMake;
            return TexAction::kKeep;
        }
        return TexAction::kMake;
    }
    void made(uint32_t mw, uint32_t mh) {
        on = true;
        w = mw;
        h = mh;
        failed = false;
    }
    // A creation that failed; true when it is the first at this size (the mod's notice: once per failed size).
    // retryAtFrame: a smaller set was in use and is let go now: one retry once it is really freed (0: none).
    bool failed_at(uint32_t fw, uint32_t fh, uint64_t nowMs, uint64_t retryAtFrame = 0) {
        const bool first = !failed || fw != failW || fh != failH;
        on = false;
        w = h = 0;
        failed = true;
        failW = fw;
        failH = fh;
        failMs = nowMs;
        failCount = first ? 1 : failCount + 1;
        retryAt = retryAtFrame;
        return first;
    }
    void dropped() {
        on = false;
        w = h = 0;
    }
};

// Video memory short at a size change of the set in use: the old set and the new one together would pass 90% of the
// OS's budget (`usage` holds the old one already). Then the old one is let go first. (Appended 2026-12-22.)
inline bool drop_first_needed(uint64_t usage, uint64_t budget, uint64_t newBytes) {
    return budget && usage + newBytes > budget / 10 * 9;
}
// The new set's bytes, from the set in use's at its size (the same rooms and formats: bytes go with the area).
inline uint64_t set_bytes_at(uint64_t bytes, uint32_t w, uint32_t h, uint32_t newW, uint32_t newH) {
    return w && h ? static_cast<uint64_t>(static_cast<double>(bytes) * newW * newH / (double(w) * h)) : bytes;
}
// The wait of a drop-first size change: the old set let go, the new one made once nothing holds the old any more (the
// game's lists that recorded with it submitted or reset) and its textures left the grave (`graveFrames` after that,
// when the GPU is done with them), the last good focus image held meanwhile. Bounded: past kDropFirstMaxFrames or
// kDropFirstMaxMs, whichever comes first, the new set is made anyway (as before: old and new may overlap a moment).
constexpr uint64_t kDropFirstMaxFrames = 60, kDropFirstMaxMs = 2000;
enum class DropStep : uint8_t { kWait, kMake, kTimeout };
struct DropFirst {
    bool on = false;
    uint32_t oldW = 0, oldH = 0, w = 0, h = 0;  // the set let go, the one asked
    uint64_t oldBytes = 0, usageBefore = 0, budget = 0;
    uint64_t startFrame = 0, startMs = 0, freedFrame = 0;  // freedFrame: the first frame nothing held the old set
    void start(uint32_t fromW, uint32_t fromH, uint32_t toW, uint32_t toH, uint64_t bytes, uint64_t usage,
               uint64_t budgetBytes, uint64_t frame, uint64_t nowMs) {
        *this = {true, fromW, fromH, toW, toH, bytes, usage, budgetBytes, frame, nowMs, 0};
    }
    DropStep step(bool oldHeld, uint64_t frame, uint64_t nowMs, uint64_t graveFrames,
                  uint64_t maxFrames = kDropFirstMaxFrames, uint64_t maxMs = kDropFirstMaxMs) {
        if (!oldHeld && !freedFrame) freedFrame = frame;
        if (freedFrame && frame >= freedFrame + graveFrames + 1) return DropStep::kMake;
        if (frame >= startFrame + maxFrames || nowMs >= startMs + maxMs) return DropStep::kTimeout;
        return DropStep::kWait;
    }
};

// A set's wait for its first hand-back: refused when none came kHandNoneFrames frames and `noHandMs` after one could be
// expected. Frames in which the mod said its upscaler knowingly waits (SqvfrD3D12MultiView::focus_upscale_wait: a size
// that rests, old features released first, the NGX budget, a feature being made) don't count: the clock starts again
// after them. Bound: kHandAllowMs (and kHandNoneFrames frames) after the set's first use it is refused all the same, so
// a set never handed back goes even while the mod keeps saying it waits. (Appended 2026-12-22.)
constexpr uint64_t kHandNoneFrames = 30, kHandAllowMs = 10000;
enum class HandVerdict : uint8_t { kKeep, kRefuse, kRefuseBound };
struct HandWait {
    uint32_t w = 0, h = 0;  // the set's size (another one starts over)
    bool started = false;
    uint64_t firstFrame = 0, firstMs = 0;  // its first use
    uint64_t frame = 0, ms = 0;            // the clock: from the first use, or the end of the mod's last wait
    int allowed = 0;                       // the mod's last wait allowed for (its why; 0 none)
    uint64_t allowedMs = 0;                // ms allowed for in all
    // Each frame while a set without a hand-back is in use: sourced (inputs taken from it this frame), modWaits (the
    // mod said it waits within the last few frames: its why, else 0).
    HandVerdict step(bool sourced, int modWaits, uint64_t f, uint64_t t, uint64_t noHandMs,
                     uint64_t allowMs = kHandAllowMs) {
        if (!started && sourced) started = true, firstFrame = frame = f, firstMs = ms = t;
        if (!started) return HandVerdict::kKeep;
        if (modWaits) {
            allowedMs += t > ms ? t - ms : 0;
            allowed = modWaits, frame = f, ms = t;
        }
        if (f - firstFrame >= kHandNoneFrames && t - firstMs >= allowMs) return HandVerdict::kRefuseBound;
        if (!modWaits && f - frame >= kHandNoneFrames && t - ms >= noHandMs) return HandVerdict::kRefuse;
        return HandVerdict::kKeep;
    }
};
inline const char* hand_wait_name(int why) {
    return why == 1   ? "a new size resting"
           : why == 2 ? "old features released first (video memory short)"
           : why == 3 ? "the NGX budget"
           : why == 4 ? "a feature being made"
                      : "none";
}

// Why a report after the first one for the same sizes and rooms.
enum class HomeWhy : uint8_t { kNone, kMoved, kSettled };
inline const char* home_why_name(HomeWhy w) {
    return w == HomeWhy::kMoved ? "memory moved" : w == HomeWhy::kSettled ? "memory settled" : "none";
}

// Watches memory after a first report (one sample about a second): the game fills its memory after the first frames,
// and the OS's budget jumps from one reading to the next. Pure: fed samples, says whether to report again and why.
//  - Planned with the smallest free bytes of the last `window` samples (a budget that jumps up for a reading changes
//    nothing; one that dips counts).
//  - kMoved: that plan's home or limit (or an upscale's texture) differs from the one last reported, `hold` samples in
//    a row past the `spike` samples a short dip stays in the window: a dip of one or two samples holds the smallest
//    free 5 or 6 samples, so it never reports, while a dip that recurs (a budget low every third reading) does, once.
//  - kSettled: usage moved more than `movedPct` of the budget from the reported figure, then held within
//    `settlePct` of it `settle` samples in a row; the verdict may be the same (a reading "on track").
//  Hysteresis: every re-plan passes the `previous` the first report was planned with (`anchor`), never the last
//  re-plan, so the answer depends on the sizes and the memory alone: the reported memory gives the reported plan,
//  and a dip that went away leaves nothing held behind. The caller keeps the last reported plan as its next size
//  change's previous.
struct HomeWatch {
    static constexpr uint32_t kWindowMax = 8;
    struct Sample {
        uint64_t usage = 0, budget = 0, free = 0;  // free: under the guard (0 past it)
    };
    struct Step {
        HomeWhy why = HomeWhy::kNone;
        FocusHomePlan plan;  // planned with lowest.free (valid only when armed and the sample known)
        Sample lowest, now;
        uint32_t samples = 0;  // in the window
    };
    uint32_t window = 5, hold = 5, spike = 2, settle = 10, movedPct = 10, settlePct = 2;

    bool armed = false;
    uint32_t eyeW = 0, eyeH = 0, askedW = 0, askedH = 0, rooms = 0;
    double bytes = 0;
    FocusHomePlan anchor, reported;
    Sample win[kWindowMax];
    uint32_t count = 0, next = 0, differ = 0, settled = 0;
    uint64_t reportedUsage = 0, settleRef = 0;

    // After a first report made with the guard on and the memory known; `first` is its own sample.
    void start(uint32_t ew, uint32_t eh, uint32_t aw, uint32_t ah, uint32_t r, double b, const FocusHomePlan& previous,
               const FocusHomePlan& reportedPlan, Sample first) {
        window = std::clamp<uint32_t>(window, 1, kWindowMax);
        hold = std::max<uint32_t>(1, hold);
        settle = std::max<uint32_t>(1, settle);
        armed = reportedPlan.valid && first.budget;
        eyeW = ew;
        eyeH = eh;
        askedW = aw;
        askedH = ah;
        rooms = r;
        bytes = b;
        anchor = previous;
        reported = reportedPlan;
        reportedUsage = settleRef = first.usage;
        win[0] = first;
        count = settled = 1;
        next = 1 % window;
        differ = 0;
    }
    void stop() { armed = false; }

    static bool differs(const FocusHomePlan& a, const FocusHomePlan& b) {
        return a.home != b.home || a.limit != b.limit ||
               (a.home == FocusHome::kUpscale && (a.texW != b.texW || a.texH != b.texH));
    }
    static uint64_t apart(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

    // One sample (usage, budget, free under the guard). A budget of 0 (not known) is skipped.
    Step sample(Sample s) {
        Step st;
        if (!armed || !s.budget) return st;
        win[next] = s;
        next = (next + 1) % window;
        count = std::min(count + 1, window);
        st.lowest = win[0];
        for (uint32_t i = 1; i < count; ++i)
            if (win[i].free < st.lowest.free) st.lowest = win[i];
        st.now = s;
        st.samples = count;
        st.plan = plan_focus_home(eyeW, eyeH, askedW, askedH, rooms, bytes, st.lowest.free, &anchor);
        differ = differs(st.plan, reported) ? differ + 1 : 0;
        if (settled && apart(s.usage, settleRef) <= s.budget / 100 * settlePct) {
            ++settled;
        } else {
            settleRef = s.usage;
            settled = 1;
        }
        if (differ >= hold + spike)
            st.why = HomeWhy::kMoved;
        else if (settled >= settle && apart(s.usage, reportedUsage) > s.budget / 100 * movedPct)
            st.why = HomeWhy::kSettled;
        if (st.why != HomeWhy::kNone) {
            reported = st.plan;
            reportedUsage = settleRef = s.usage;
            differ = 0;
            settled = 1;
        }
        return st;
    }
};

}  // namespace simqvfr::mv12
