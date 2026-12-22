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
// reachable, at worst a minute late. The last two of each are kept for a focus mode (sizes and the rest stop before
// them): a mode picked after focus size tuning still runs at once. The caps themselves are unchanged.
struct BudgetRules {
    uint32_t perMinute = 8;  // at most kBudgetRing
    uint32_t perSession = 64;
    uint32_t modeRoom = 2;   // the minute's and the session's last ones, kept for a focus mode (room_for)
    uint64_t holdMs = 5000;  // a reservation not used by then is given back
};
constexpr uint32_t kBudgetRing = 64;
enum class BudgetWait : uint8_t { kNone, kMinute, kSession };
// Who a creation is for (room_for): a focus mode the player picked may take the last modeRoom; anything else may not,
// so a mode change after focus size tuning never waits for the minute.
enum class BudgetUse : uint8_t { kOther, kSize, kMode };
constexpr int kBudgetHolders = 3;
struct BudgetHold {
    uint32_t n = 0;  // creations kept for this holder, not made yet
    uint64_t atMs = 0;
    bool dlaa = false;  // DLAA features: never held by the session's limit
};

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

    // Reservations: a decision (a mode sent, a focus size sent) keeps its creations here at once, the creations use
    // them, so two decisions in one frame can't both pass on the same room. (Appended 2026-12-22.)
    BudgetHold holds[kBudgetHolders] = {};
    uint32_t held() const {
        uint32_t n = 0;
        for (const BudgetHold& h : holds) n += h.n;
        return n;
    }
    // Room for `n` more for `use`: the creations made and every other holder's reservation count as taken (its own is
    // the one it replaces); anything but a mode leaves the last modeRoom of the minute and of the session free.
    BudgetWait room_for(uint32_t n, uint64_t nowMs, BudgetUse use, const BudgetRules& r = {},
                        uint64_t* freeAtMs = nullptr, bool dlaa = false) const {
        uint32_t heldMinute = 0, heldSession = 0;
        for (int u = 0; u < kBudgetHolders; ++u)
            if (u != static_cast<int>(use)) heldMinute += holds[u].n, heldSession += holds[u].dlaa ? 0 : holds[u].n;
        // (the room kept for a mode, less what a mode already holds there: never kept twice)
        const uint32_t modeHeld = holds[static_cast<int>(BudgetUse::kMode)].n;
        const uint32_t keep = use == BudgetUse::kMode ? 0 : r.modeRoom > modeHeld ? r.modeRoom - modeHeld : 0;
        if (!dlaa && r.perSession && made + heldSession + n + keep > r.perSession) return BudgetWait::kSession;
        const uint32_t perMinute = std::min(r.perMinute, kBudgetRing);
        if (!perMinute) return BudgetWait::kNone;
        uint32_t inMinute = 0;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0; i < std::min(made, kBudgetRing); ++i)
            if (nowMs < at[i] + 60000) ++inMinute, oldest = std::min(oldest, at[i]);
        if (inMinute + heldMinute + n + keep <= perMinute) return BudgetWait::kNone;
        if (freeAtMs) *freeAtMs = oldest == UINT64_MAX ? nowMs : oldest + 60000;
        return BudgetWait::kMinute;
    }
    // Reservations older than r.holdMs given back; how many creations.
    uint32_t expire(uint64_t nowMs, const BudgetRules& r = {}) {
        uint32_t n = 0;
        for (BudgetHold& h : holds)
            if (h.n && nowMs >= h.atMs + r.holdMs) n += h.n, h = {};
        return n;
    }
    // A decision keeps `n` for `use`, replacing what that holder kept before (given back first). kNone: kept.
    BudgetWait reserve(BudgetUse use, uint32_t n, uint64_t nowMs, const BudgetRules& r = {},
                       uint64_t* freeAtMs = nullptr, bool dlaa = false) {
        BudgetHold& h = holds[static_cast<int>(use)];
        h = {};
        if (!n) return BudgetWait::kNone;
        const BudgetWait w = room_for(n, nowMs, use, r, freeAtMs, dlaa);
        if (w == BudgetWait::kNone) h = {n, nowMs, dlaa};
        return w;
    }
    uint32_t give_back(BudgetUse use) {
        BudgetHold& h = holds[static_cast<int>(use)];
        const uint32_t n = h.n;
        h = {};
        return n;
    }
    // A focus creation: one kept for a size, else for a mode, used and counted; false: none kept (room_for decides).
    bool use_hold(uint64_t nowMs) {
        for (BudgetUse u : {BudgetUse::kSize, BudgetUse::kMode})
            if (BudgetHold& h = holds[static_cast<int>(u)]; h.n) {
                --h.n;
                charge(1, nowMs);
                return true;
            }
        return false;
    }
};

// A feature that renders at its output size is DLAA to the budget (the eyes' own preset feature too: ACE's eyes run
// at DLAA, so their preset change is never held by the session's limit).
inline bool feature_is_dlaa(uint32_t w, uint32_t h, uint32_t outW, uint32_t outH) {
    return w && h && w == outW && h == outH;
}

}  // namespace simqvfr::focus_ngx
