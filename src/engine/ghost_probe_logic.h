// The spray ghost's diagnostics ([experiment] ace_multiview_ghost_probe, ace_multiview_ghost_bisect): the pure parts,
// tested offline (tests/d3d12_multiview_test.cpp ghost_logic_checks). (recon: ace/multiview-spray-ghost)
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace simqvfr::mv12::ghost {

// One image read back: its texels from `p`, rows `pitch` bytes apart.
struct Image {
    const uint8_t* p = nullptr;
    size_t pitch = 0;
};
// A probe pair (the frame before, this frame) of one texture: `truth` what its frame made (the flags at their last
// draw, the scene depth), `seen` what the reader read. Over w x h texels of `bpp` bytes, bit for bit:
//   differ: this frame's reader differs from this frame's truth;
//   stale:  ... and equals the frame before's truth (the reader saw last frame's: the ghost's signature);
//   frozen: the reader didn't change while the truth did (a texture made from it that wasn't made again).
struct Compare {
    uint64_t texels = 0, differ = 0, stale = 0, frozen = 0;
};
inline Compare compare(Image truth0, Image seen0, Image truth1, Image seen1, uint32_t w, uint32_t h, uint32_t bpp) {
    Compare c;
    if (!truth0.p || !seen0.p || !truth1.p || !seen1.p || !bpp) return c;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* t0 = truth0.p + y * truth0.pitch;
        const uint8_t* s0 = seen0.p + y * seen0.pitch;
        const uint8_t* t1 = truth1.p + y * truth1.pitch;
        const uint8_t* s1 = seen1.p + y * seen1.pitch;
        for (uint32_t x = 0; x < w; ++x, t0 += bpp, s0 += bpp, t1 += bpp, s1 += bpp) {
            const bool differ = std::memcmp(s1, t1, bpp) != 0;
            c.differ += differ ? 1 : 0;
            c.stale += differ && std::memcmp(s1, t0, bpp) == 0 ? 1 : 0;
            c.frozen += std::memcmp(s1, s0, bpp) == 0 && std::memcmp(t1, t0, bpp) != 0 ? 1 : 0;
        }
    }
    c.texels = static_cast<uint64_t>(w) * h;
    return c;
}

// The automatic bisect: one live switch changed at a time, each phase `phaseMs` long, in this order, round and round.
enum Phase : int {
    kAllOn,         // as configured
    kNoWiden,       // the flags' quarter pair not widened (ace_multiview_flags_width off)
    kWholeClear,    // candidate fix: the flags rooms cleared whole (ace_multiview_flags_whole_clear on)
    kTwoViewports,  // candidate fix: a widened flags pass keeps two viewports (ace_multiview_flags_two_viewports on)
    kNoFadeSubst,   // the depth fade's slot not given our focus depth (focus views read the eye's)
    kNoPerEye,      // per-eye draws not made again into their focus views
    kNoComposite,   // the scene colour's composite not made again on slice 1 (ace_multiview_oit_composite off)
    kPhases
};
inline constexpr const char* kPhaseNames[kPhases] = {
    "all on (as configured)",      "flags widening off",        "flags whole clear on", "flags two viewports on",
    "depth-fade substitution off", "per-eye focus redraws off", "composite redraw off"};
inline int phase_at(uint64_t msSinceStart, uint32_t phaseMs) {
    return phaseMs ? static_cast<int>((msSinceStart / phaseMs) % kPhases) : kAllOn;
}
// The switches the service runs with: the player's keys, one of them changed by the bisect's phase (-1: no bisect).
struct Switches {
    bool widen = true, wholeClear = false, twoViewports = false, fadeSubst = true, perEye = true, composite = true;
};
inline Switches effective(int phase, Switches keys) {
    Switches s = keys;
    switch (phase) {
        case kNoWiden:
            s.widen = false;
            break;
        case kWholeClear:
            s.wholeClear = true;
            break;
        case kTwoViewports:
            s.twoViewports = true;
            break;
        case kNoFadeSubst:
            s.fadeSubst = false;
            break;
        case kNoPerEye:
            s.perEye = false;
            break;
        case kNoComposite:
            s.composite = false;
            break;
        default:
            break;
    }
    return s;
}

// Where a clear of a flags room was recorded, against the frame's first flags draw and its first composite read
// (recording order: lists recorded on other threads may run in another order on the GPU).
inline const char* clear_order(bool afterFlagsDraw, bool afterComposite) {
    return afterComposite   ? "after the frame's composite read"
           : afterFlagsDraw ? "after the frame's first flags draw, before its composite"
                            : "before the frame's flags draws";
}

}  // namespace simqvfr::mv12::ghost
