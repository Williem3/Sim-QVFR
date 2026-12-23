// The FSR hook's editor for live periphery under ACE's FSR ([experiment] ace_live_fsr_trial, live_fsr_trial.h): its
// state and every decision of it, pure (focus_images.cpp holds one and logs the notes). Each of ACE's upscale
// dispatches is decided once (game_fsr.h's DispatchDecision): the core's scope around it and, while the region is
// smaller than the launch eye, AMD handed a copy told the region's values (probe/game_fsr_live.h). Turning the key off
// while live keeps the scope and the copies until a dispatch sees the launch size again (the mod's own hold brings the
// eyes back first), so no pass of ACE's FSR is ever judged by shader while live; on again, at once. A context's last
// region is forgotten when ACE destroys it. Tested offline (tests/ace_live_eyes_test.cpp). (recon: ace/fsr-focus-and-live)
#pragma once

#include <cstdint>

#include "../../probe/game_fsr_live.h"
#include "live_fsr_trial.h"

namespace ace {

// What a dispatch's decision has to say (focus_images.cpp's lines; kNone: nothing).
enum class FsrLiveNote : uint8_t {
    kNone,
    kRegion,     // the context's region changed (live, or the launch size again): its line
    kNotHead,    // the upscale description doesn't head ACE's chain: no copy can be handed (held)
    kNotNative,  // the dispatch isn't at the launch eye's native size (an upscaling mode): no edit, no scope (held)
};

struct FsrLiveBook {
    static constexpr int kContexts = simqvfr::game_fsr::kMaxContexts;
    struct Ctx {
        const void* context = nullptr;
        simqvfr::live_dlss::EyeSeen seen;
        uint64_t used = 0;  // (its last dispatch: the least recently used one is replaced when the book is full)
    } ctx[kContexts];
    int count = 0;
    uint64_t clock = 0;
    bool wanted = false;   // the key as read
    bool serving = false;  // the scope and the copies made (until the launch size is seen with the key off)
    bool mvBad = false;    // the last decided dispatch's vector scale not understood
    uint64_t unknownAtMs = 0, notNativeAtMs = 0;
    uint64_t dispatches = 0, live = 0, corrected = 0, resets = 0, mvUv = 0, mvUnknown = 0, unknown = 0;

    void set_key(bool on) {
        wanted = on;
        if (on) serving = true;
    }
    void forget(const void* context) {
        for (int i = 0; i < count; ++i)
            if (ctx[i].context == context) {
                ctx[i] = ctx[--count];
                return;
            }
    }
    Ctx& entry(const void* context) {
        for (int i = 0; i < count; ++i)
            if (ctx[i].context == context) return ctx[i];
        const bool full = count == kContexts;
        int slot = full ? 0 : count++;
        for (int i = 1; full && i < kContexts; ++i)
            if (ctx[i].used < ctx[slot].used) slot = i;
        ctx[slot] = {};
        ctx[slot].context = context;
        return ctx[slot];
    }
    // One dispatch: `regionKnown`/`r` the core's list_eye_region for its list, `heads` whether its upscale description
    // heads ACE's chain, `asked` a smaller periphery asked now. `fix` and `note` for the caller's lines.
    simqvfr::game_fsr::DispatchDecision decide(const void* context, bool regionKnown,
                                               const simqvfr::live_dlss::Region& r,
                                               const simqvfr::game_fsr::DispatchSnap& d, bool heads, bool asked,
                                               uint64_t nowMs, simqvfr::live_dlss::Fix& fix, FsrLiveNote& note) {
        simqvfr::game_fsr::DispatchDecision out;
        note = FsrLiveNote::kNone;
        fix = {};
        if (!serving) return out;
        ++dispatches;
        if (!regionKnown) {
            if (asked) ++unknown, unknownAtMs = nowMs;
            if (!wanted) serving = false;  // (nothing to keep serving)
            return out;
        }
        if (!heads) {
            ++unknown, unknownAtMs = nowMs;
            note = FsrLiveNote::kNotHead;
            if (!wanted && !r.on()) serving = false;
            return out;
        }
        const uint32_t upW = d.upscaleSize.width ? d.upscaleSize.width : d.render.width,
                       upH = d.upscaleSize.height ? d.upscaleSize.height : d.render.height;
        if (d.render.width != r.launchW || d.render.height != r.launchH || upW != d.render.width ||
            upH != d.render.height) {
            notNativeAtMs = nowMs;
            note = FsrLiveNote::kNotNative;
            if (!wanted && !r.on()) serving = false;
            return out;
        }
        Ctx& c = entry(context);
        c.used = ++clock;
        const bool before = c.seen.any;
        const simqvfr::live_dlss::Region last = c.seen.last;
        fix = simqvfr::game_fsr::live_fsr_plan(r, d, c.seen);
        mvBad = fix.unit == simqvfr::live_dlss::MvUnit::kUnknown;
        if (fix.region) ++live;
        if (fix.setJitter) ++corrected;
        if (fix.setReset) ++resets;
        if (fix.setMv) ++mvUv;
        if (fix.region && mvBad) ++mvUnknown;
        if (!before || !last.same(r)) note = FsrLiveNote::kRegion;
        out.scope = true;
        out.edit = simqvfr::game_fsr::live_fsr_edits(fix);
        if (out.edit) out.values = simqvfr::game_fsr::live_fsr_edit(fix, d);
        if (!wanted && !r.on()) serving = false;  // (back at the launch size with the key off: this was the last one)
        return out;
    }
    // The facts for live_fsr_trial.h's lift (`within`: how long a refused dispatch keeps the hold).
    LiveFsrFacts facts(bool native, bool editor, bool scopeOffered, uint64_t nowMs, uint64_t within = 1000) const {
        LiveFsrFacts f;
        f.native = native;
        f.key = wanted;
        f.editor = editor;
        f.scope = scopeOffered;
        f.regionUnknown = unknownAtMs && nowMs - unknownAtMs < within;
        f.notNative = notNativeAtMs && nowMs - notNativeAtMs < within;
        f.mvUnknown = mvBad;
        return f;
    }
};

}  // namespace ace
