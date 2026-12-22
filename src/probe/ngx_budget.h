// One budget for every NVIDIA NGX feature our code makes in a game's process (focus_ngx::creation_budget owns it): our
// own features there once took the PC down in NVIDIA's driver (0x139), so creations are few, and a change that needs
// more waits, the one in use still drawn. Pure; checked offline (tests/ace_focus_quality_test.cpp).
// (recon: ace/four-views-focus-quality)
#pragma once

#include <algorithm>
#include <cstdint>

namespace simqvfr::focus_ngx {

// 8 a minute: four mode or focus size changes, both eyes (the shelf takes a mode made before again, no creation); 64 a
// session: every mode at four focus sizes, both eyes, and the presets changed a few times. Past them a change waits.
// DLAA features (render = output) are counted but never held by the session's limit, only the minute's: DLAA is always
// reachable, at worst a minute late.
struct BudgetRules {
    uint32_t perMinute = 8;  // at most kBudgetRing
    uint32_t perSession = 64;
};
constexpr uint32_t kBudgetRing = 64;
enum class BudgetWait : uint8_t { kNone, kMinute, kSession };

struct CreationBudget {
    uint32_t made = 0;              // creations counted this session
    uint64_t at[kBudgetRing] = {};  // the last creations' times (a ring, made % kBudgetRing)
    // Room for `n` more now: kNone, or the limit that holds; freeAtMs: when the minute's next one frees (kMinute).
    // dlaa: DLAA features, past the session's limit too.
    BudgetWait room(uint32_t n, uint64_t nowMs, const BudgetRules& r = {}, uint64_t* freeAtMs = nullptr,
                    bool dlaa = false) const {
        if (!dlaa && r.perSession && made + n > r.perSession) return BudgetWait::kSession;
        const uint32_t perMinute = std::min(r.perMinute, kBudgetRing);
        if (!perMinute) return BudgetWait::kNone;
        uint32_t inMinute = 0;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0; i < std::min(made, kBudgetRing); ++i)
            if (nowMs < at[i] + 60000) ++inMinute, oldest = std::min(oldest, at[i]);
        if (inMinute + n <= perMinute) return BudgetWait::kNone;
        if (freeAtMs) *freeAtMs = oldest == UINT64_MAX ? nowMs : oldest + 60000;
        return BudgetWait::kMinute;
    }
    void charge(uint32_t n, uint64_t nowMs) {
        for (uint32_t i = 0; i < n; ++i) at[made++ % kBudgetRing] = nowMs;
    }
    uint32_t this_minute(uint64_t nowMs) const {
        uint32_t inMinute = 0;
        for (uint32_t i = 0; i < std::min(made, kBudgetRing); ++i) inMinute += nowMs < at[i] + 60000 ? 1 : 0;
        return inMinute;
    }
};

// A feature that renders at its output size is DLAA to the budget (the eyes' own preset feature too: ACE's eyes run
// at DLAA, so their preset change is never held by the session's limit).
inline bool feature_is_dlaa(uint32_t w, uint32_t h, uint32_t outW, uint32_t outH) {
    return w && h && w == outW && h == outH;
}

}  // namespace simqvfr::focus_ngx
