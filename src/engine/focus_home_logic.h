// Where the D3D12 multi-view service's focus views would live if slice 1 of the game's eye targets didn't limit them
// (the "focus home"): kept in the slice, in a companion texture of their own, or upscaled from the largest size the
// limits leave. Pure, tested offline (tests/focus_home_test.cpp). For now only reported (d3d12_multiview.cpp's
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
    const double fSize = std::min({1.0, double(kHomeViewMax) / askedW, double(kHomeViewMax) / askedH});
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

}  // namespace simqvfr::mv12
