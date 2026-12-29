// ACE's focus quality in four views (the focus views' DLSS mode, live): the render scale sent to the core, debounced
// so a slider that moves makes nothing until it rests, and when our DLSS feature for a focus view must be made again
// (its render size or its output size changed). Pure; checked offline (tests/ace_focus_quality_test.cpp).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "../../engine/d3d12_multiview_logic.h"
#include "live_focus_size.h"

namespace ace {

// The core's focus-texture settle time (a new size held this long before a set is made for it): ours the same, so a
// moving slider makes neither focus textures nor features until it rests.
constexpr uint64_t kFocusModeSettleMs = 500;

struct FocusModeDebounce {
    float sent = 1.0f;     // what the frames carry (1: DLAA)
    float pending = 1.0f;  // asked last
    uint64_t since = 0;    // when `pending` was asked
};
// The share each way the player asked ([dlss] focus_scale: 1 DLAA, 0.67, 0.58, 0.5); 0 or less: unchanged.
inline void focus_mode_ask(FocusModeDebounce& d, double asked, uint64_t nowMs) {
    if (!(asked > 0)) return;
    const float a = static_cast<float>(std::clamp(asked, 0.5, 1.0));
    if (a == d.pending) return;
    d.pending = a;
    d.since = nowMs;
}
// Each frame: true when the share sent changes (the asked one held for `settleMs`).
inline bool focus_mode_step(FocusModeDebounce& d, uint64_t nowMs, uint64_t settleMs = kFocusModeSettleMs) {
    if (d.pending == d.sent || nowMs < d.since + settleMs) return false;
    d.sent = d.pending;
    return true;
}

// Our feature's sizes: the render size (the core's drawn focus view) and the output size (the size asked).
struct FeatureSize {
    unsigned w = 0, h = 0, ow = 0, oh = 0;
};
// The feature serves this call: both sizes the same. (The render size alone isn't enough: DLAA at 820 and 50% of
// 1640 both draw 820.)
inline bool feature_sized(const FeatureSize& have, unsigned w, unsigned h, unsigned ow, unsigned oh) {
    return have.w == w && have.h == h && have.ow == ow && have.oh == oh;
}

// The output size a core's SqvfrFocusUpscale asks (read as far as its `size`): outWidth x outHeight, appended later;
// a core before them, or 0, asks DLAA (the input's size).
template <typename Upscale>
inline void upscale_out_size(const Upscale& in, size_t outHeightEnd, unsigned& ow, unsigned& oh) {
    const bool has = in.size >= outHeightEnd;
    ow = has && in.outWidth ? in.outWidth : in.width;
    oh = has && in.outHeight ? in.outHeight : in.height;
}

// The share the frames carry: the one sent, or DLAA (1) while NGX refused it or the session's budget can't make its
// features any more (each 0: none).
inline float frames_share(float sent, float refused, float sessionHeld) {
    return (refused > 0 && refused == sent) || (sessionHeld > 0 && sessionHeld == sent) ? 1.0f : sent;
}
// The mode a feature NGX refused was made for: `sent` (the share the frames carry now) when the core draws that
// share's size for this output (focus_drawn_size), else 0: a feature for another share (one asked before, whose set is
// still in use) says nothing about the mode asked now.
inline float refused_share(unsigned w, unsigned h, unsigned ow, unsigned oh, float sent) {
    if (!(sent < 1.0f) || (w == ow && h == oh)) return 0.0f;
    uint32_t dw = 0, dh = 0;
    simqvfr::mv12::focus_drawn_size(ow, oh, sent, dw, dh);
    return dw == w && dh == h ? sent : 0.0f;
}

// What a feature of ours bakes in at its creation (focus_ngx::make): both sizes, the focus preset override (0: the
// game's own presets, `gamePresets` a hash of them) and ACE's create flags (-1: not seen, our defaults). A feature
// serves a call only when all of it matches: a live preset change, or ACE's flags changing, makes one again.
struct FeatureKey {
    unsigned w = 0, h = 0, ow = 0, oh = 0;
    int preset = 0, flags = -1;
    uint32_t gamePresets = 0;
    bool operator==(const FeatureKey&) const = default;
};
// What a creation would bake in now besides the sizes, held kFocusModeSettleMs after a change (as the mode is) so a
// preset stepped through makes one feature, not one a step.
struct BakeDebounce {
    FeatureKey asked, rested;  // (sizes unused)
    uint64_t since = 0;
    bool seen = false;
};
// Each call: the preset, flags and presets' hash now; true while `rested` (what keys ask for) differs from what a
// creation would bake in now (a change not rested yet: keys keep what they had).
inline bool bake_step(BakeDebounce& d, int preset, int flags, uint32_t gamePresets, uint64_t nowMs,
                      uint64_t settleMs = kFocusModeSettleMs) {
    const FeatureKey now{0, 0, 0, 0, preset, flags, gamePresets};
    if (!d.seen) d.seen = true, d.asked = d.rested = now, d.since = nowMs;
    if (!(now == d.asked)) d.asked = now, d.since = nowMs;
    if (!(d.rested == d.asked) && nowMs >= d.since + settleMs) d.rested = d.asked;
    return !(d.rested == d.asked);
}
// The key a call asks for: its sizes, with what is baked in rested; while a change rests, what `have` was baked with
// (no feature made again for it yet).
inline FeatureKey wanted_key(unsigned w, unsigned h, unsigned ow, unsigned oh, const BakeDebounce& d, bool settling,
                             const FeatureKey& have) {
    const FeatureKey& bake = settling && have.ow ? have : d.rested;
    return {w, h, ow, oh, bake.preset, bake.flags, bake.gamePresets};
}

// Our replaced DLSS features, kept to be taken again: one spare per key and eye (a mode the player goes back to, or the
// core's gate dropping to DLAA and back, takes its feature again: no NGX creation), at most kSparesPerEye an eye (the
// four modes), the least recently used released first, also when video memory runs short. A spare made on our list
// whose creation hadn't completed keeps the fence value that completes it (readyAt): taken, it waits for it. Released
// only kFeatureRetire of ACE's evaluations after they last served (a list may still evaluate them). Worst alive: in use
// and pending 2 an eye, 4 spares an eye, and those in their retire window (each pushed out by a creation or a take,
// the budget's 8 a minute): 12 kept + a few retiring.
constexpr uint64_t kFeatureRetire = 64;
constexpr size_t kSparesPerEye = 4;
template <typename F>
struct FeatureShelf {
    struct Old {
        F f{};
        uint64_t due = UINT64_MAX;  // released at this evaluation count (UINT64_MAX: a spare, kept)
        int eye = 0;
        FeatureKey key;
        uint64_t readyAt = 0;  // the fence value its creation completes at (0: completed)
        uint64_t used = 0;     // when it last served (the shelf's clock): the least recently used goes first
    };
    std::vector<Old> old;
    uint64_t clock = 0;
    bool spare(const Old& o) const { return o.due == UINT64_MAX; }
    // keepSpare false (video memory short, spare_fits): only its lists' window, then released.
    void retire(F f, int eye, const FeatureKey& key, uint64_t now, uint64_t readyAt = 0, bool keepSpare = true) {
        if (!f) return;
        for (Old& o : old)  // (one spare per key and eye: the older one only its lists' window now)
            if (spare(o) && o.eye == eye && o.key == key) o.due = now + kFeatureRetire;
        old.push_back({f, keepSpare ? UINT64_MAX : now + kFeatureRetire, eye, key, readyAt, ++clock});
        trim(eye, now, kSparesPerEye);
    }
    // Those retired and not released yet (their lists' window still running), spares left out.
    template <typename Alive>
    size_t retiring(Alive alive) const {
        size_t n = 0;
        for (const Old& o : old) n += !spare(o) && alive(o.f) ? 1 : 0;
        return n;
    }
    // The spares of `eye` beyond `keep`, the least recently used first, set to go kFeatureRetire on; how many.
    size_t trim(int eye, uint64_t now, size_t keep) {
        size_t n = 0;
        for (;;) {
            size_t count = 0, lru = old.size();
            for (size_t i = 0; i < old.size(); ++i)
                if (spare(old[i]) && old[i].eye == eye) {
                    ++count;
                    if (lru == old.size() || old[i].used < old[lru].used) lru = i;
                }
            if (count <= keep || lru == old.size()) return n;
            old[lru].due = now + kFeatureRetire, ++n;
        }
    }
    // Video memory short: the least recently used spare of either eye set to go, DLAA's last (DLAA stays a take
    // away); false when none is left.
    bool shed_one(uint64_t now) {
        size_t lru = old.size();
        const auto dlaa = [](const Old& o) { return o.key.w == o.key.ow && o.key.h == o.key.oh; };
        for (size_t i = 0; i < old.size(); ++i)
            if (spare(old[i]) && (lru == old.size() || dlaa(old[lru]) > dlaa(old[i]) ||
                                  (dlaa(old[lru]) == dlaa(old[i]) && old[i].used < old[lru].used)))
                lru = i;
        if (lru == old.size()) return false;
        old[lru].due = now + kFeatureRetire;
        return true;
    }
    // A kept feature made for this key (any eye: the caller resets its history), off the shelf; null: none. readyAt:
    // the fence value its creation completes at (0: completed).
    template <typename Alive>
    F take(const FeatureKey& k, Alive alive, uint64_t& readyAt) {
        readyAt = 0;
        size_t best = old.size();
        for (size_t i = 0; i < old.size(); ++i)  // (a spare first, the newest)
            if (old[i].key == k && alive(old[i].f) &&
                (best == old.size() || spare(old[i]) > spare(old[best]) ||
                 (spare(old[i]) == spare(old[best]) && old[i].used > old[best].used)))
                best = i;
        if (best == old.size()) return F{};
        F f = old[best].f;
        readyAt = old[best].readyAt;
        old.erase(old.begin() + static_cast<std::ptrdiff_t>(best));
        return f;
    }
    // How many kept features this key has (any eye).
    template <typename Alive>
    size_t count(const FeatureKey& k, Alive alive) const {
        size_t n = 0;
        for (const Old& o : old) n += o.key == k && alive(o.f) ? 1 : 0;
        return n;
    }
    size_t spares() const {
        size_t n = 0;
        for (const Old& o : old) n += spare(o) ? 1 : 0;
        return n;
    }
    // Those past their due (or dead) handed to `release`; how many.
    template <typename Alive, typename Release>
    size_t release_due(uint64_t now, Alive alive, Release release) {
        size_t n = 0;
        for (size_t i = 0; i < old.size();)
            if (old[i].due <= now || !alive(old[i].f)) {
                release(old[i].f);
                old.erase(old.begin() + static_cast<std::ptrdiff_t>(i));
                ++n;
            } else {
                ++i;
            }
        return n;
    }
};

// A live focus size the player asked changes the focus views' output (box x density, either way): it needs new
// features for both eyes. (Taken as 2: the core's output size, rounded and capped, isn't known before it draws.)
inline bool size_moves_output(const LiveFocusSize& sent, const LiveFocusSize& asked) {
    const auto apart = [](double a, double b) { return std::fabs(a - b) > 1e-9 * std::max(1.0, std::fabs(a)); };
    return apart(sent.box * sent.scale, asked.box * asked.scale) ||
           apart(box_y_of(sent) * scale_y_of(sent), box_y_of(asked) * scale_y_of(asked));
}
constexpr unsigned kSizeCost = 2;

// A live focus size is sent once it stood this long unchanged: the headset menu writes a step 500 ms after the last
// one, so a player stepping slower than that would otherwise send (and make features for) every step. The size before
// stays drawn meanwhile, its features with it. (Appended 2026-12-22.)
constexpr uint64_t kSizeRestMs = 1000;
struct SizeRest {
    LiveFocusSize asked;
    uint64_t since = 0;
    bool seen = false;
};
inline bool same_size(const LiveFocusSize& a, const LiveFocusSize& b) {
    return a.box == b.box && box_y_of(a) == box_y_of(b) && a.scale == b.scale && scale_y_of(a) == scale_y_of(b);
}
// A change that only shrinks the box against the size drawn (neither way larger, the density the same): the crop shows
// it at once (FocusImage::drawnBox), so its real size can wait longer: width then height set one after the other (the
// run of 2026-12-22 20:33: 1.0 s from the last width step to the first height step, menu steps 0.1-0.4 s apart) rest
// as one change and cost one pair. A change that grows a way, or moves the density, keeps kSizeRestMs.
constexpr uint64_t kShrinkRestMs = 2500;
inline bool size_only_shrinks(const LiveFocusSize& sent, const LiveFocusSize& asked) {
    const double sx = sent.box, sy = box_y_of(sent), ax = asked.box, ay = box_y_of(asked);
    return ax <= sx && ay <= sy && (ax < sx || ay < sy) && asked.scale == sent.scale &&
           scale_y_of(asked) == scale_y_of(sent);
}
inline uint64_t size_rest_ms(const LiveFocusSize& sent, const LiveFocusSize& asked) {
    return size_only_shrinks(sent, asked) ? kShrinkRestMs : kSizeRestMs;
}
// Each frame with the size asked: true once it stood restMs.
inline bool size_rested(SizeRest& r, const LiveFocusSize& asked, uint64_t nowMs, uint64_t restMs = kSizeRestMs) {
    if (!r.seen || !same_size(r.asked, asked)) r.asked = asked, r.since = nowMs, r.seen = true;
    return nowMs >= r.since + restMs;
}

// A focus size that moves the output and a mode both asked: decided together once both rested, so the core draws the new
// size at the new mode and one pair of features serves both (not the mode at the old size, then the size). Either
// alone: as before. kWait: one of them still rests (the other waits for it; at most the longer rest, 1 s).
// (Appended 2026-12-22.)
enum class JointDecision : uint8_t { kWait, kSize, kMode, kBoth };
inline JointDecision joint_decision(bool sizeMoves, bool sizeRested, bool modeDiffers, bool modeRested) {
    if (sizeMoves && modeDiffers) return sizeRested && modeRested ? JointDecision::kBoth : JointDecision::kWait;
    if (sizeMoves) return sizeRested ? JointDecision::kSize : JointDecision::kWait;
    if (modeDiffers) return modeRested ? JointDecision::kMode : JointDecision::kWait;
    return JointDecision::kWait;
}

// At DLAA a new output size is made only once the core asked it this long: going from slice 1 to focus textures the
// core first draws a capped size for its own 500 ms settle, then the size asked; a feature for that first size would
// be thrown away (and charged) half a second later. Below DLAA the core keeps the set in use until the new one is made,
// and a mode change (the output kept) has rested already: both made at once. At the start too (the eye has nothing
// yet): a launch focus that doesn't fit slice 1 is drawn capped while its focus textures settle.
constexpr uint64_t kOutputRestMs = 600;
struct KeyRest {
    FeatureKey key;
    uint64_t since = 0;
    bool seen = false;
};
inline bool key_rested(KeyRest& r, const FeatureKey& want, const FeatureKey& have, uint64_t nowMs,
                       uint64_t restMs = kOutputRestMs) {
    if (!r.seen || !(r.key == want)) r.key = want, r.since = nowMs, r.seen = true;
    const bool dlaa = want.w == want.ow && want.h == want.oh;
    const bool outputMoves = have.ow != want.ow || have.oh != want.oh;
    return !dlaa || !outputMoves || nowMs >= r.since + restMs;
}

// [experiment] ace_focus_dlss_premake: the core says the size it draws next (focus_size_next) while the size before is
// still drawn; its feature is made then, once an eye, onto the shelf, so the switch takes it ready (no frame without
// a focus image). Not for the size in use, nor twice for one key.
inline bool premake_wanted(const FeatureKey& ahead, const FeatureKey& have, const FeatureKey& premadeBefore) {
    return ahead.w && ahead.h && !(ahead == have) && !(ahead == premadeBefore);
}
// One call's decision from the core's answer (sqvfr::focus_size_next: 1 pending, 0 settled, 2 not settled but nothing
// to make now, -1 no entry; asked only with the key on): the size to come's feature made ahead (its key the one the
// switch will ask: wanted_key with the same bake settling and the key in use), and whether the size drawn now needs no
// rest of the mod's own (settled: the core changes it no more). Ahead only for the size in use already served (sized,
// its feature alive) and with video memory not short.
struct PremakeStep {
    bool ahead = false;
    FeatureKey key;
    bool noRest = false;
};
inline PremakeStep premake_step(bool on, int answer, const uint32_t (&next)[4], const BakeDebounce& bake, bool settling,
                                const FeatureKey& have, const FeatureKey& premadeBefore, bool sized, bool alive,
                                bool memoryShort) {
    PremakeStep s;
    s.noRest = on && answer == 0;
    if (!on || answer != 1 || !sized || !alive || memoryShort) return s;
    s.key = wanted_key(next[0], next[1], next[2], next[3], bake, settling, have);
    s.ahead = premake_wanted(s.key, have, premadeBefore);
    return s;
}

// A replaced feature is kept as a spare only while the process's video memory is under 90% of the OS's budget; a
// spare holds 50-240 MB at real focus sizes. Unknown (budget 0): kept, as before.
inline bool spare_fits(uint64_t used, uint64_t budget) {
    return !budget || used <= budget / 10 * 9;
}
// Video memory short: a new feature waits until those retired are released (the old size's go first, not both alive
// at the peak), the last image held meanwhile; with room, made at once (the old one retires after it, as before).
inline bool make_waits_for_release(bool memoryShort, size_t retiring) {
    return memoryShort && retiring > 0;
}

// A mode the player asked, before it is sent: how many features it needs that neither eye has in use or pending
// (`have`, each eye's) nor the shelf holds (`kept(key)`: how many of that key); `want` each eye's key at that share.
// An output size not known yet (have.ow 0) counts nothing. The mode waits while the one budget hasn't room for them.
template <typename Kept>
inline unsigned mode_cost(float share, const FeatureKey (&have)[2], Kept kept, FeatureKey (&want)[2]) {
    unsigned need = 0, fromShelf = 0;
    for (int e = 0; e < 2; ++e) {
        want[e] = have[e];
        if (!have[e].ow || !have[e].oh) continue;
        uint32_t w = 0, h = 0;
        simqvfr::mv12::focus_drawn_size(have[e].ow, have[e].oh, share, w, h);
        want[e].w = w, want[e].h = h;
        if (want[e] == have[e]) continue;
        const unsigned taken = e == 1 && want[1] == want[0] ? fromShelf : 0;  // (eye 0 took one of that key)
        if (kept(want[e]) > taken)
            ++fromShelf;
        else
            ++need;
    }
    return need;
}

}  // namespace ace
