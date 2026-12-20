// The spray ghost's diagnostics ([experiment] ace_multiview_ghost_probe, ace_multiview_ghost_bisect): the pure parts,
// tested offline (tests/d3d12_multiview_test.cpp ghost_logic_checks). (recon: ace/multiview-spray-ghost)
#pragma once

#include <dxgiformat.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "engine/d3d12_gpu_profile_logic.h"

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
    kNoFocusViews,  // no focus views at all, the rooms still made: the eyes alone (the GPU profile's P2 per list)
    kNoSlice1,      // the rooms' slice-1 copies, resolves, clears and fills off
    kNoFocusAa,     // focus AA off (the GPU profile's P1 per list: no deferred list)
    kPhases
};
inline constexpr const char* kPhaseNames[kPhases] = {"all on (as configured)",
                                                     "flags widening off",
                                                     "flags whole clear on",
                                                     "flags two viewports on",
                                                     "depth-fade substitution off",
                                                     "per-eye focus redraws off",
                                                     "composite redraw off",
                                                     "focus views off entirely (the eyes alone, rooms still made)",
                                                     "rooms' slice-1 copies and fills off",
                                                     "focus AA off"};
inline int phase_at(uint64_t msSinceStart, uint32_t phaseMs) {
    return phaseMs ? static_cast<int>((msSinceStart / phaseMs) % kPhases) : kAllOn;
}
// The switches the service runs with: the player's keys, one of them changed by the bisect's phase (-1: no bisect).
struct Switches {
    bool widen = true, wholeClear = false, twoViewports = false, fadeSubst = true, perEye = true, composite = true;
    bool focusViews = true, slice1 = true, focusAa = true;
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
        case kNoFocusViews:
            s.focusViews = false;
            break;
        case kNoSlice1:
            s.slice1 = false;
            break;
        case kNoFocusAa:
            s.focusAa = false;
            break;
        default:
            break;
    }
    return s;
}
// The GPU profile's phase a list latches at its reset (prof::Phase), with the bisect's: focus views off -> P2 (the
// eyes alone, the rooms still made), focus AA off -> P1 (no deferred list). Only over P0: a profile's own phase wins.
inline uint8_t list_phase(int phase, uint8_t profPhase) {
    if (profPhase != prof::kP0) return profPhase;
    if (phase == kNoFocusViews) return prof::kP2;
    if (phase == kNoFocusAa) return prof::kP1;
    return profPhase;
}

// ---- frame-correct pairing ----
//
// ACE records a frame's passes on lists of its own (two alternating), so the order lists are recorded in isn't the order
// the GPU runs them. A shot (a copy of the probe's) is numbered by ACE's frame on the GPU: each whole clear of the
// marker room (a flags room, cleared once an ACE frame) counted in the order its list is submitted. A shot recorded
// after its list's k-th marker clear is frame base + k, base the clears submitted before its list (k 0: the frame
// the last list submitted before it left).
inline uint64_t shot_frame(uint64_t base, uint32_t k) {
    return base + k;
}
struct Tagged {
    uint64_t frame = 0;     // the ACE frame by GPU order (0: its list never submitted)
    uint64_t order = 0;     // GPU order: its list's submission, then its record order in the list
    uint64_t ourFrame = 0;  // our frame counter at record (the pairing before: the control's)
};
struct Quad {
    int truth1 = -1, seen1 = -1, truth0 = -1, seen0 = -1;  // this frame's truth and seen, the frame before's
    uint64_t frame = 0;
};
struct Pairing {
    std::vector<Quad> quads;
    uint32_t seenFrames = 0, unresolved = 0, noTruth = 0, noBefore = 0;
    uint32_t dropped() const { return unresolved + noTruth + noBefore; }
};
// Each ACE frame a seen shot holds: its truth (the last of that frame in GPU order: a later pass overwrites), its seen
// (the first: the reader's first read), and both of the frame before; a frame without all four is dropped, by why.
inline Pairing pair_by_frame(const Tagged* truth, int nt, const Tagged* seen, int ns) {
    Pairing p;
    const auto lastTruth = [&](uint64_t f) {
        int best = -1;
        for (int i = 0; i < nt; ++i)
            if (truth[i].frame == f && (best < 0 || truth[i].order > truth[best].order)) best = i;
        return best;
    };
    const auto firstSeen = [&](uint64_t f) {
        int best = -1;
        for (int i = 0; i < ns; ++i)
            if (seen[i].frame == f && (best < 0 || seen[i].order < seen[best].order)) best = i;
        return best;
    };
    std::vector<uint64_t> frames;
    for (int i = 0; i < ns; ++i)
        if (std::find(frames.begin(), frames.end(), seen[i].frame) == frames.end()) frames.push_back(seen[i].frame);
    std::sort(frames.begin(), frames.end());
    for (const uint64_t f : frames) {
        ++p.seenFrames;
        if (!f) {
            ++p.unresolved;
            continue;
        }
        Quad q;
        q.frame = f;
        q.truth1 = lastTruth(f), q.seen1 = firstSeen(f);
        if (q.truth1 < 0) {
            ++p.noTruth;
            continue;
        }
        q.truth0 = f > 1 ? lastTruth(f - 1) : -1, q.seen0 = f > 1 ? firstSeen(f - 1) : -1;
        if (q.truth0 < 0 || q.seen0 < 0) {
            ++p.noBefore;
            continue;
        }
        p.quads.push_back(q);
    }
    return p;
}
// The pairing before (the control): by our frame counter at record, the first truth and seen of two frames running.
inline Pairing pair_by_our_frame(const Tagged* truth, int nt, const Tagged* seen, int ns) {
    Pairing p;
    const auto first = [](const Tagged* t, int n, uint64_t f) {
        for (int i = 0; i < n; ++i)
            if (t[i].ourFrame == f) return i;
        return -1;
    };
    for (int i = 0; i < ns; ++i) {
        const uint64_t f = seen[i].ourFrame;
        if (first(seen, ns, f) != i) continue;
        ++p.seenFrames;
        Quad q;
        q.frame = f;
        q.truth1 = first(truth, nt, f), q.seen1 = i;
        q.truth0 = f > 1 ? first(truth, nt, f - 1) : -1, q.seen0 = f > 1 ? first(seen, ns, f - 1) : -1;
        if (q.truth1 < 0) {
            ++p.noTruth;
            continue;
        }
        if (q.truth0 < 0 || q.seen0 < 0) {
            ++p.noBefore;
            continue;
        }
        p.quads.push_back(q);
    }
    return p;
}
// Of the pairs the pairing before would make, those whose truth and seen are of different ACE frames (the probe's own
// artifact, not the game's).
inline uint32_t cross_frame_pairs(const Pairing& ours, const Tagged* truth, const Tagged* seen) {
    uint32_t n = 0;
    for (const Quad& q : ours.quads)
        if (truth[q.truth1].frame != seen[q.seen1].frame || truth[q.truth0].frame != seen[q.seen0].frame) ++n;
    return n;
}

// ---- the scene depth under every AA mode ----
//
// How the probe takes slice 0 of a depth room: copied whole (single-sample, a 32-bit float depth), sample 0 by our
// compute shader (multisampled, or a depth with stencil: through an SRV of its depth plane), or refused (a fully typed
// multisampled depth no view of ours reads, a format the probe doesn't know). The SRV format for the compute route.
enum DepthRoute : int { kDepthCopy, kDepthSample0, kDepthRefused };
inline DepthRoute depth_route(uint32_t samples, DXGI_FORMAT f, DXGI_FORMAT& srv, const char*& why) {
    srv = DXGI_FORMAT_UNKNOWN;
    why = nullptr;
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
            srv = DXGI_FORMAT_R32_FLOAT;
            return samples == 1 ? kDepthCopy : kDepthSample0;
        case DXGI_FORMAT_D32_FLOAT:
            if (samples == 1) return kDepthCopy;
            why = "a fully typed D32_FLOAT multisampled depth: no view of ours can read it";
            return kDepthRefused;
        case DXGI_FORMAT_R24G8_TYPELESS:
            srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            return kDepthSample0;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            return kDepthSample0;
        default:
            why = "a depth format the probe doesn't read";
            return kDepthRefused;
    }
}
// The compute route's shader: slice 0's sample 0 (GHOST_MS 1) or texel (0) over the region r.xy, r.zw in size into
// our R32F texture. Root: 4 constants at b0, a table of t0 and u0.
inline constexpr char kDepthCs[] = R"(
cbuffer K : register(b0) { uint4 r; };
#if GHOST_MS
Texture2DMSArray<float> d : register(t0);
#else
Texture2DArray<float> d : register(t0);
#endif
RWTexture2D<float> o : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= r.z || id.y >= r.w) return;
#if GHOST_MS
    o[id.xy] = d.Load(int3(r.x + id.x, r.y + id.y, 0), 0);
#else
    o[id.xy] = d.Load(int4(r.x + id.x, r.y + id.y, 0, 0));
#endif
})";
// The rule before (the control): single-sample 32-bit float depth only.
inline DepthRoute depth_route_before(uint32_t samples, DXGI_FORMAT f) {
    if (samples != 1) return kDepthRefused;
    return f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT ? kDepthCopy : kDepthRefused;
}

// ---- the velocity check ----
//
// The packing pass's rows for one eye (its constant buffer: the inverse, current and previous projection blocks, 4
// registers each, as dxil::camera_motion_encoding names them) and its encoding: camera motion at a texel is rebuilt as
// the packing pass and focus AA's camera_motion do: n = (2u - 1, +-(2v - 1), depth, 1), P = sum_k inv[k] n[k],
// w = (P.xyz / P.w, 1), c = sum_j cur[j] w[j], q = sum_j prev[j] w[j], motion = (c.xy / c.w - q.xy / q.w) x factor.
struct MotionRows {
    float inv[4][4] = {}, cur[4][4] = {}, prev[4][4] = {};
    float factor[2] = {1, 1};
    bool yNeg = false;
};
inline bool camera_motion_at(const MotionRows& m, float u, float v, float depth, float out[2]) {
    const float n[4] = {u * 2 - 1, m.yNeg ? 1 - v * 2 : v * 2 - 1, depth, 1};
    float P[4] = {};
    for (int k = 0; k < 4; ++k)
        for (int c = 0; c < 4; ++c) P[c] += m.inv[k][c] * n[k];
    if (P[3] == 0 || !std::isfinite(P[3])) return false;
    const float w[4] = {P[0] / P[3], P[1] / P[3], P[2] / P[3], 1};
    float c[4] = {}, q[4] = {};
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i) c[i] += m.cur[j][i] * w[j], q[i] += m.prev[j][i] * w[j];
    if (c[3] == 0 || q[3] == 0) return false;
    out[0] = (c[0] / c[3] - q[0] / q[3]) * m.factor[0];
    out[1] = (c[1] / c[3] - q[1] / q[3]) * m.factor[1];
    return std::isfinite(out[0]) && std::isfinite(out[1]);
}
inline float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, f = h & 1023;
    float v;
    if (e == 0)
        v = std::ldexp(static_cast<float>(f), -24);
    else if (e == 31)
        v = f ? NAN : INFINITY;
    else
        v = std::ldexp(static_cast<float>(f | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}
// ACE's eye velocity against camera motion rebuilt from the scene depth, over a region of the left eye (`x0`,`y0` its
// place in the eye of `eyeW` x `eyeH`): texels ACE left zero (the packing pass fills camera motion there) counted
// apart; the others compared, a disagreement past `limitPx` eye px counted with its mean offset (ACE's less ours).
struct Velocity {
    uint64_t texels = 0, zero = 0, compared = 0, disagree = 0, noPosition = 0;
    double dx = 0, dy = 0, mag = 0;  // sums over the disagreeing texels, eye px
    double camera = 0;               // sum of the rebuilt camera motion's length over the compared texels, eye px
};
inline Velocity velocity_check(const MotionRows& m, const float* depth, size_t depthPitch, const float* vel,
                               size_t velPitch, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t eyeW,
                               uint32_t eyeH, float limitPx) {
    Velocity r;
    if (!depth || !vel || !eyeW || !eyeH || !m.factor[0] || !m.factor[1]) return r;
    const float toPx[2] = {eyeW * 0.5f / m.factor[0], eyeH * 0.5f / m.factor[1]};
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            ++r.texels;
            const float* a = vel + y * velPitch + 2 * x;
            if (a[0] == 0 && a[1] == 0) {
                ++r.zero;
                continue;
            }
            float ours[2];
            const float u = (x0 + x + 0.5f) / eyeW, v = (y0 + y + 0.5f) / eyeH;
            if (!camera_motion_at(m, u, v, depth[y * depthPitch + x], ours)) {
                ++r.noPosition;
                continue;
            }
            ++r.compared;
            const double ox = ours[0] * toPx[0], oy = ours[1] * toPx[1];
            r.camera += std::sqrt(ox * ox + oy * oy);
            const double dx = (a[0] - ours[0]) * toPx[0], dy = (a[1] - ours[1]) * toPx[1];
            const double d = std::sqrt(dx * dx + dy * dy);
            if (d <= limitPx) continue;
            ++r.disagree;
            r.dx += dx, r.dy += dy, r.mag += d;
        }
    return r;
}

// ---- our writes to slice 0 of a room ----
// The array slice a subresource index names (mip + slice x mips + plane x mips x slices).
inline uint32_t slice_of(uint32_t sub, uint32_t mips, uint32_t slices) {
    return mips && slices ? (sub / mips) % slices : 0;
}
// A view's slices: [first, first + n) of a 2D array view; a 2D view of an array resource is slice 0; no view: all.
inline bool view_covers_slice0(bool hasDesc, bool array, uint32_t first, uint32_t n) {
    return !hasDesc || !array || (first == 0 && n > 0);
}

// Where a clear of a flags room was recorded, against the frame's first flags draw and its first composite read
// (recording order: lists recorded on other threads may run in another order on the GPU).
inline const char* clear_order(bool afterFlagsDraw, bool afterComposite) {
    return afterComposite   ? "after the frame's composite read"
           : afterFlagsDraw ? "after the frame's first flags draw, before its composite"
                            : "before the frame's flags draws";
}

}  // namespace simqvfr::mv12::ghost
