// Assetto Corsa's mod, 0.9.17: the fence measure and plain QVFR's cycle, the pure parts (tests/ac_fence_test.cpp runs
// them alone). Built with the SDK alone.
//
// [mod_ac] ac_qvfr_ab (ini only, a developer's key, default 0): 1 measures see-through geometry (catch fences drawn with
// alpha-to-coverage under MSAA) on eye 0's scene colour, its focus view's scene and its focus picture, every frame, and
// in a QVFR launch switches ONE thing at a time in turn (the phases below, ac_qvfr_ab_phases, ac_qvfr_ab_frames each),
// putting it back after. In the off test ([experiment] qvfr_off_test=1) the measure alone runs, as phase "stock".
//
// Per view, tiles of kFenceTile px: their mean colour (tone-mapped c / (1 + Y(c)) for the scene's linear HDR, the stored
// values for the focus picture), the variance of their luma, and the share of their pixels whose depth samples lie
// apart (mixed: a fence's wires and the background behind them in one pixel). A tile is see-through while its slow
// reference's mixed share is over kFenceSeeShare.
//  - flips (as 0.9.16's): a tile whose middle frame of three differs from both others while the outer two agree, over
//    the tiles whose outer two agree (steady), see-through tiles apart from the others;
//  - solid events: a see-through tile whose luma variance drops under kFenceVarFrac of its slow reference's while its
//    mean moves by more than kFenceMove, for 1 to kFenceMaxLen frames, then back: a fence turning flat (the owner's
//    "almost solid beige"). Kept apart by what the depth says at the start: "kept" (the mixed share still over the
//    threshold: the colour went flat while the geometry stayed see-through: the resolve, the post or the picture) or
//    "lost" (the samples agree now: the coverage went full, a fence drawn solid).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

// ---- The keys ----
inline constexpr uint64_t kFenceAbFrames = 1200;  // a phase's frames by default: about 17 s at 72 a second
inline constexpr int kFencePhases = 12;           // a..l (0.9.18: j and k, the resolve trial; 0.9.19: l, the fix off)
inline constexpr int kFenceDefaultPhases = 9;     // an empty list's: a..i, as 0.9.17 (j, k and l only when named)
inline constexpr int kFenceStock = kFencePhases;  // the off test's tally
struct FenceSettings {
    bool ab = false;                    // ac_qvfr_ab
    std::vector<int> list;              // phase indices (ac_qvfr_ab_phases); empty: all in order
    std::string listText;               // as given
    bool listBad = false;               // given but holding no phase letter: all taken
    uint64_t frames = kFenceAbFrames;   // ac_qvfr_ab_frames (30..100000)
    bool marker = false;                // ac_qvfr_ab_marker
    double markerX = 35, markerY = 35;  // ac_upscale_ab_marker_x / _y (the upscale cycle's place keys)
    bool capture = false;               // ac_fence_capture: crops at the first large events written beside the log
};
// `phases` null unset; -1 unset for the numbers.
inline FenceSettings fence_settings(int ab, const std::string* phases, int64_t frames, int marker, int64_t x, int64_t y,
                                    int capture) {
    FenceSettings s;
    s.ab = ab == 1;
    s.listText = phases ? *phases : std::string();
    if (phases)
        for (char c : *phases) {
            const char l = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
            if (l >= 'a' && l < 'a' + kFencePhases) s.list.push_back(l - 'a');
        }
    s.listBad = phases && !phases->empty() && s.list.empty();
    s.frames = frames >= 30 && frames <= 100000 ? static_cast<uint64_t>(frames) : kFenceAbFrames;
    s.marker = marker == 1;
    s.markerX = x >= 0 && x <= 50 ? static_cast<double>(x) : 35.0;
    s.markerY = y >= 0 && y <= 100 ? static_cast<double>(y) : 35.0;
    s.capture = capture == 1;
    return s;
}

// ---- The phases: each switches one thing for its frames ----
struct FenceVariant {
    char letter = 'a';
    const char* what = "plain QVFR as it ships, the resolve fix as ac_resolve_fix sets it";  // (0.9.19: on by default)
    bool fixedBox = false;      // b: ac_w3_follow off live
    bool redrawAll = false;     // c: every doubled draw drawn by W5's redraw (the game's own state for the eye)
    bool noScaleTwin = false;   // d: the sample-scale twins not bound (their stretched copies instead)
    bool noPosTwinA2c = false;  // e: alpha-to-coverage draws without their pixel-position twins
    bool noMask = false;        // f: the focus mask not drawn
    bool noW4 = false;          // g: W4 off live (the focus picture by W3's transfer)
    bool a2cEyeOnly = false;    // h: alpha-to-coverage draws left to the eye (not into the focus view)
    bool guard = false;         // i: alpha-to-coverage draws' blend state re-applied with sample mask 0xffffffff
    bool resolveGame = false;   // j: an eye's ResolveSubresource of its scene done with the game's resolve draw
    bool resolveBox = false;    // k: every eye's scene resolve replaced by the box average (the control)
    bool resolveFixOff = false;  // l: the resolve fix off (ResolveSubresource frames the plain average, as 0.9.18)
};
inline FenceVariant fence_variant(int phase) {
    FenceVariant v;
    v.letter = static_cast<char>('a' + (phase >= 0 && phase < kFencePhases ? phase : 0));
    switch (phase) {
        case 1:
            v.fixedBox = true, v.what = "the focus box fixed (ac_w3_follow off)";
            break;
        case 2:
            v.redrawAll = true;
            v.what =
                "NVIDIA's multi-view off: every doubled draw drawn by W5's redraw (the eye's draws the game's own)";
            break;
        case 3:
            v.noScaleTwin = true;
            v.what = "the sample-scale twins off (their stretched copies: the side passes read the eye's part)";
            break;
        case 4:
            v.noPosTwinA2c = true, v.what = "alpha-to-coverage draws without their pixel-position twins";
            break;
        case 5:
            v.noMask = true, v.what = "the focus mask not drawn";
            break;
        case 6:
            v.noW4 = true, v.what = "W4 off (the focus picture by W3's colour transfer)";
            break;
        case 7:
            v.a2cEyeOnly = true, v.what = "alpha-to-coverage draws left to the eye (not into the focus view)";
            break;
        case 8:
            v.guard = true;
            v.what = "alpha-to-coverage draws: their blend state re-applied with sample mask 0xffffffff before each";
            break;
        case 9:
            v.resolveGame = true;
            v.what = "an eye's ResolveSubresource of its scene done with the game's own resolve draw as last seen";
            break;
        case 10:
            v.resolveBox = true;
            v.what = "every eye's scene resolve replaced by the box average (the control: fences go flat)";
            break;
        case 11:
            v.resolveFixOff = true;
            v.what = "the resolve fix off: an eye's ResolveSubresource frames the plain average, as before 0.9.19";
            break;
        default:
            break;
    }
    return v;
}
inline size_t fence_list_size(const FenceSettings& s) {
    return s.list.empty() ? static_cast<size_t>(kFenceDefaultPhases) : s.list.size();
}
// The place in the list at session frame `f` (0-based), its phase, and whether `f` starts one.
inline int fence_slot(uint64_t f, const FenceSettings& s) {
    return static_cast<int>((f / (s.frames ? s.frames : kFenceAbFrames)) % fence_list_size(s));
}
inline int fence_phase(uint64_t f, const FenceSettings& s) {
    const int k = fence_slot(f, s);
    return s.list.empty() ? k : s.list[static_cast<size_t>(k)];
}
inline bool fence_starts(uint64_t f, const FenceSettings& s) {
    return f % (s.frames ? s.frames : kFenceAbFrames) == 0;
}
inline std::string fence_list_text(const FenceSettings& s) {
    std::string t;
    for (size_t i = 0; i < fence_list_size(s); ++i)
        t += static_cast<char>('a' + (s.list.empty() ? static_cast<int>(i) : s.list[i]));
    return t;
}
inline std::string fence_phase_name(int phase) {
    return phase == kFenceStock ? std::string("stock") : std::string(1, static_cast<char>('a' + phase));
}

// ---- Tiles ----
inline constexpr int kFenceTile = 16;
inline constexpr float kFenceMixedRel = 0.10f;  // a pixel mixed: its samples' distances differ by > 10% of the nearest
inline constexpr float kFenceSeeShare = 0.25f;  // a tile see-through: over a quarter of its pixels mixed
struct FenceTile {
    float c[3] = {};  // mean colour (tone-mapped for the scene)
    float var = 0;    // its luma's variance
    float mixed = 0;  // share of its pixels mixed
    float n = 0;      // pixels judged
};
inline float fence_dist(const float* a, const float* b) {
    const float d0 = a[0] - b[0], d1 = a[1] - b[1], d2 = a[2] - b[2];
    return std::sqrt(d0 * d0 + d1 * d1 + d2 * d2);
}
inline float fence_luma(const float* c) {
    return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
}
// The CPU reference of the GPU's tile pass: `rgb` w x h x 3 (already tone-mapped), `mixed` w x h flags (may be empty).
inline std::vector<FenceTile> fence_tiles_ref(const std::vector<float>& rgb, const std::vector<uint8_t>& mixed, int w,
                                              int h) {
    const int tw = (w + kFenceTile - 1) / kFenceTile, th = (h + kFenceTile - 1) / kFenceTile;
    std::vector<FenceTile> t(static_cast<size_t>(tw) * th);
    std::vector<double> l2(t.size(), 0.0), lsum(t.size(), 0.0), sum(t.size() * 3, 0.0), mix(t.size(), 0.0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t k = static_cast<size_t>(y / kFenceTile) * tw + x / kFenceTile;
            const float* c = &rgb[(static_cast<size_t>(y) * w + x) * 3];
            const double L = fence_luma(c);
            for (int i = 0; i < 3; ++i) sum[k * 3 + i] += c[i];
            lsum[k] += L;
            l2[k] += L * L;
            mix[k] += mixed.empty() ? 0.0 : (mixed[static_cast<size_t>(y) * w + x] ? 1.0 : 0.0);
            t[k].n += 1;
        }
    for (size_t k = 0; k < t.size(); ++k) {
        const double n = t[k].n;
        if (n <= 0) continue;
        for (int i = 0; i < 3; ++i) t[k].c[i] = static_cast<float>(sum[k * 3 + i] / n);
        const double m = lsum[k] / n;
        t[k].var = static_cast<float>((std::max)(0.0, l2[k] / n - m * m));
        t[k].mixed = static_cast<float>(mix[k] / n);
    }
    return t;
}

// ---- Flips (0.9.16's rule, over the steady tiles) ----
inline constexpr float kFenceFlipDiffer = 0.05f, kFenceFlipBack = 0.025f;
struct FenceFlips {
    uint64_t flips[2] = {}, steady[2] = {};  // [0] the other tiles, [1] see-through
};
// The middle frame `b` of three (a, b, c, same layout): see-through by b's mixed share.
inline void fence_flips_step(const std::vector<FenceTile>& a, const std::vector<FenceTile>& b,
                             const std::vector<FenceTile>& c, FenceFlips& f) {
    const size_t n = (std::min)({a.size(), b.size(), c.size()});
    for (size_t k = 0; k < n; ++k) {
        if (a[k].n <= 0 || b[k].n <= 0 || c[k].n <= 0) continue;
        if (fence_dist(a[k].c, c[k].c) >= kFenceFlipBack) continue;
        const int see = b[k].mixed > kFenceSeeShare ? 1 : 0;
        ++f.steady[see];
        if (fence_dist(b[k].c, a[k].c) > kFenceFlipDiffer && fence_dist(b[k].c, c[k].c) > kFenceFlipDiffer)
            ++f.flips[see];
    }
}

// ---- Solid events ----
inline constexpr float kFenceVarFrac = 0.35f;  // the variance under this share of the reference's: flat
inline constexpr float kFenceMove = 0.06f;     // the mean moved by more than this (tone-mapped rgb distance)
inline constexpr float kFenceVarMin = 2e-4f;   // a reference this textured at least (a flat tile can't go flat)
inline constexpr int kFenceMaxLen = 30;        // longer than this: not an event (a tile that changed for good)
inline constexpr int kFenceRefFrames = 16;     // the slow reference's time constant (frames)
inline constexpr double kFenceLarge = 0.10;    // a large event: over a tenth of the view's see-through tiles at once
inline constexpr int kFenceBins = 4;           // lengths 1, 2-3, 4-8, 9-30
inline int fence_bin(int run) {
    return run <= 1 ? 0 : run <= 3 ? 1 : run <= 8 ? 2 : 3;
}
struct FenceTileState {
    float ref[3] = {}, refVar = 0, refMixed = 0;
    bool init = false;
    int run = 0;
    bool kept = false;  // the event's start: the mixed share still over the threshold
    float inSum[3] = {};
};
struct FenceEvents {
    uint64_t events[2] = {};  // [0] kept (the depth still see-through), [1] lost (the samples agree)
    uint64_t bins[2][kFenceBins] = {};
    uint64_t longer[2] = {};  // over kFenceMaxLen frames (not counted as events)
    double inSum[2][3] = {}, outSum[2][3] = {};
    uint64_t maxSame = 0, sameSum = 0, sameFrames = 0;  // tiles starting in one frame
    uint64_t large = 0;
    uint64_t seeTileFrames = 0;  // see-through tiles summed over the frames
};
// One frame's starts (for the event line and the crops).
struct FenceStep {
    int started = 0, startedKept = 0, see = 0;
    std::vector<int> tiles;                 // the tiles that started
    float inMean[3] = {}, outMean[3] = {};  // over the started tiles: their colour now and their reference
    bool large = false;
};
// The tiles' states advanced by one frame `t` (`st` resized on a change of layout: every state anew).
inline FenceStep fence_events_step(std::vector<FenceTileState>& st, const std::vector<FenceTile>& t, FenceEvents& ev) {
    FenceStep s;
    if (st.size() != t.size()) st.assign(t.size(), FenceTileState());
    const float alpha = 1.0f / kFenceRefFrames;
    for (size_t k = 0; k < t.size(); ++k) {
        FenceTileState& q = st[k];
        const FenceTile& x = t[k];
        if (x.n <= 0) continue;
        const bool see = q.init && q.refMixed > kFenceSeeShare;
        s.see += see ? 1 : 0;
        const auto settle = [&]() {
            const float a = q.init ? alpha : 1.0f;
            for (int i = 0; i < 3; ++i) q.ref[i] += (x.c[i] - q.ref[i]) * a;
            q.refVar += (x.var - q.refVar) * a;
            q.refMixed += (x.mixed - q.refMixed) * a;
            q.init = true;
        };
        if (q.run == 0) {
            const bool flat = see && q.refVar >= kFenceVarMin && x.var < kFenceVarFrac * q.refVar &&
                              fence_dist(x.c, q.ref) > kFenceMove;
            if (!flat) {
                settle();
                continue;
            }
            q.run = 1;
            q.kept = x.mixed > kFenceSeeShare;
            for (int i = 0; i < 3; ++i) {
                q.inSum[i] = x.c[i];
                s.inMean[i] += x.c[i];
                s.outMean[i] += q.ref[i];
            }
            ++s.started;
            s.startedKept += q.kept ? 1 : 0;
            if (s.tiles.size() < 4096) s.tiles.push_back(static_cast<int>(k));
            continue;
        }
        const bool back = x.var >= kFenceVarFrac * q.refVar && fence_dist(x.c, q.ref) <= kFenceMove;
        const int kind = q.kept ? 0 : 1;
        if (back) {
            ++ev.events[kind];
            ++ev.bins[kind][fence_bin(q.run)];
            for (int i = 0; i < 3; ++i) {
                ev.inSum[kind][i] += q.inSum[i] / q.run;
                ev.outSum[kind][i] += q.ref[i];
            }
            q.run = 0;
            settle();
            continue;
        }
        if (++q.run > kFenceMaxLen) {  // changed for good: the reference starts again from here
            ++ev.longer[kind];
            q.run = 0;
            q.init = false;
            settle();
            continue;
        }
        for (int i = 0; i < 3; ++i) q.inSum[i] += x.c[i];
    }
    if (s.started)
        for (int i = 0; i < 3; ++i) {
            s.inMean[i] /= static_cast<float>(s.started);
            s.outMean[i] /= static_cast<float>(s.started);
        }
    ev.seeTileFrames += static_cast<uint64_t>(s.see);
    if (s.started) {
        ev.maxSame = (std::max)(ev.maxSame, static_cast<uint64_t>(s.started));
        ev.sameSum += static_cast<uint64_t>(s.started);
        ++ev.sameFrames;
    }
    s.large = s.see > 0 && static_cast<double>(s.started) > kFenceLarge * s.see;
    ev.large += s.large ? 1 : 0;
    return s;
}

// ---- A view's tracker: three frames of tiles for the flips, the tiles' states for the events ----
struct FenceTracker {
    std::vector<FenceTile> a, b;  // the frames before (b the last)
    uint64_t lastFrame = UINT64_MAX;
    std::vector<FenceTileState> st;
    // A frame's tiles; a gap (a frame missing) or a new layout starts the flips' history again.
    FenceStep step(const std::vector<FenceTile>& t, uint64_t frame, FenceFlips& flips, FenceEvents& ev) {
        const bool next = lastFrame != UINT64_MAX && frame == lastFrame + 1 && b.size() == t.size();
        if (!next) a.clear(), b.clear();
        if (!a.empty() && !b.empty()) fence_flips_step(a, b, t, flips);
        a.swap(b);
        b = t;
        lastFrame = frame;
        return fence_events_step(st, t, ev);
    }
    void reset() { *this = FenceTracker(); }
};

// ---- A phase's tally (per view) and its gate line ----
struct FenceTally {
    FenceFlips flips;
    FenceEvents ev;
    uint64_t frames = 0;
    double seconds = 0;
};
inline double fence_flip_share(const FenceTally& t, int see) {
    return t.flips.steady[see]
               ? 100.0 * static_cast<double>(t.flips.flips[see]) / static_cast<double>(t.flips.steady[see])
               : 0.0;
}
// Events per 1000 see-through tiles a minute (the view's mean count of see-through tiles over the time measured).
inline double fence_event_rate(const FenceTally& t, int kind) {
    if (!t.frames || !t.ev.seeTileFrames || t.seconds <= 0) return 0.0;
    const double meanSee = static_cast<double>(t.ev.seeTileFrames) / static_cast<double>(t.frames);
    return static_cast<double>(t.ev.events[kind]) / (meanSee / 1000.0) / (t.seconds / 60.0);
}
// PASS: see-through tiles flip no more than twice as often as the others (plus 0.01 percent points), and solid
// events of either kind stay under kFencePassEvents per 1000 see-through tiles a minute.
inline constexpr double kFencePassEvents = 5.0;
inline std::string fence_flips_line(const std::string& phase, const char* what, const char* view, const FenceTally& t,
                                    bool& pass) {
    const double see = fence_flip_share(t, 1), other = fence_flip_share(t, 0);
    const double r0 = fence_event_rate(t, 0), r1 = fence_event_rate(t, 1);
    std::string failed;
    if (see > 2.0 * other + 0.01)
        failed +=
            printf_string("see-through tiles flip %.4f%% of steady tiles a frame against %.4f%% elsewhere", see, other);
    if (r0 >= kFencePassEvents || r1 >= kFencePassEvents)
        failed += printf_string("%ssolid events %.1f kept / %.1f lost per 1000 see-through tiles a minute (limit %.0f)",
                                failed.empty() ? "" : "; ", r0, r1, kFencePassEvents);
    pass = failed.empty() && t.frames > 0;
    if (!t.frames) failed = "no frame measured";
    const auto kind = [&](int k) {
        const uint64_t n = t.ev.events[k];
        const double d = n ? static_cast<double>(n) : 1.0;
        return printf_string(
            "%llu (%.1f per 1000 see-through tiles a minute; lengths 1:%llu 2-3:%llu 4-8:%llu 9-30:%llu; longer than "
            "%d: %llu; colour in %.3f,%.3f,%.3f out %.3f,%.3f,%.3f)",
            static_cast<unsigned long long>(n), fence_event_rate(t, k),
            static_cast<unsigned long long>(t.ev.bins[k][0]), static_cast<unsigned long long>(t.ev.bins[k][1]),
            static_cast<unsigned long long>(t.ev.bins[k][2]), static_cast<unsigned long long>(t.ev.bins[k][3]),
            kFenceMaxLen, static_cast<unsigned long long>(t.ev.longer[k]), t.ev.inSum[k][0] / d, t.ev.inSum[k][1] / d,
            t.ev.inSum[k][2] / d, t.ev.outSum[k][0] / d, t.ev.outSum[k][1] / d, t.ev.outSum[k][2] / d);
    };
    return printf_string(
        "ac gate fence-flips: phase=%s (%s) view=%s frames=%llu seconds=%.1f see-through tiles %.0f a frame; flips: "
        "see-through %.4f%% of steady tiles a frame (%llu of %llu), others %.4f%% (%llu of %llu); solid events kept "
        "(depth still see-through) %s, lost (the samples agree: coverage full) %s; started in one frame: largest %llu, "
        "mean %.1f over %llu frames; large (over %.0f%% of the see-through tiles at once) %llu -> %s",
        phase.c_str(), what, view, static_cast<unsigned long long>(t.frames), t.seconds,
        t.frames ? static_cast<double>(t.ev.seeTileFrames) / static_cast<double>(t.frames) : 0.0, see,
        static_cast<unsigned long long>(t.flips.flips[1]), static_cast<unsigned long long>(t.flips.steady[1]), other,
        static_cast<unsigned long long>(t.flips.flips[0]), static_cast<unsigned long long>(t.flips.steady[0]),
        kind(0).c_str(), kind(1).c_str(), static_cast<unsigned long long>(t.ev.maxSame),
        t.ev.sameFrames ? static_cast<double>(t.ev.sameSum) / static_cast<double>(t.ev.sameFrames) : 0.0,
        static_cast<unsigned long long>(t.ev.sameFrames), 100.0 * kFenceLarge,
        static_cast<unsigned long long>(t.ev.large), pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

// The measure's own control: a see-through tile (textured, mixed) steady for 24 frames, flat and beige for 3, back for
// 8; and a moving camera over a static fence (the tile's mean wanders, its texture stays). The first must make the
// gate CHECK, the second must not count. Returns the control's line.
inline std::string fence_control_line(bool& failsAsItMust) {
    const auto tile = [](float r, float g, float b, float var, float mixed) {
        FenceTile t;
        t.c[0] = r, t.c[1] = g, t.c[2] = b, t.var = var, t.mixed = mixed, t.n = 256;
        return t;
    };
    FenceTally flat, moving;
    FenceTracker tf, tm;
    for (uint64_t f = 0; f < 35; ++f) {
        const bool solid = f >= 24 && f < 27;
        std::vector<FenceTile> t(16, tile(0.30f, 0.32f, 0.35f, 0.010f, 0.6f));
        if (solid) t[5] = tile(0.62f, 0.56f, 0.44f, 0.0004f, 0.6f);
        tf.step(t, f, flat.flips, flat.ev);
        ++flat.frames;
        const float wobble = 0.03f * std::sin(static_cast<float>(f) * 0.7f);
        std::vector<FenceTile> m(16, tile(0.30f + wobble, 0.32f + wobble, 0.35f - wobble, 0.010f, 0.6f));
        tm.step(m, f, moving.flips, moving.ev);
        ++moving.frames;
    }
    flat.seconds = moving.seconds = 0.5;
    bool flatPass = true, movingPass = false;
    fence_flips_line("control", "synthetic", "flat", flat, flatPass);
    fence_flips_line("control", "synthetic", "moving", moving, movingPass);
    failsAsItMust = !flatPass && flat.ev.events[0] == 1 && flat.ev.bins[0][1] == 1 && movingPass &&
                    moving.ev.events[0] + moving.ev.events[1] == 0;
    return printf_string(
        "ac gate fence-flips control: a synthetic see-through tile flat and beige for 3 frames: solid events %llu "
        "(length "
        "2-3: %llu) -> gate %s; a moving camera over a static fence: solid events %llu -> gate %s -> %s",
        static_cast<unsigned long long>(flat.ev.events[0] + flat.ev.events[1]),
        static_cast<unsigned long long>(flat.ev.bins[0][1]), flatPass ? "PASS" : "CHECK",
        static_cast<unsigned long long>(moving.ev.events[0] + moving.ev.events[1]), movingPass ? "PASS" : "CHECK",
        failsAsItMust ? "FAIL as it must (the measure counts a fence turning solid, not plain motion)"
                      : "CHECK (the measure can't tell)");
}

// ---- The census: what a pixel shader's disassembly says (ac_dump_shaders' files, D3DDisassemble's text) ----
struct FenceAsm {
    int derivatives = 0;  // deriv_rtx / deriv_rty (ddx, ddy, fwidth)
    int discard = 0;
    int coverageOut = 0;  // oMask (SV_Coverage written)
    int coverageIn = 0;   // vCoverage (SV_Coverage read)
    int sampleIndex = 0;  // vSampleIndex / a sample-frequency input
    int position = 0;     // SV_Position declared as an input
    int lodSamples = 0;   // sample_l / sample_d / sample_b / sample_c_lz (explicit LOD, gradients or bias)
    int samples = 0;      // every sample / gather instruction
};
inline int fence_count(const std::string& s, const char* what) {
    int n = 0;
    const size_t len = std::strlen(what);
    for (size_t p = s.find(what); p != std::string::npos; p = s.find(what, p + len)) ++n;
    return n;
}
inline FenceAsm fence_scan_asm(const std::string& text) {
    FenceAsm a;
    a.derivatives = fence_count(text, "deriv_rtx") + fence_count(text, "deriv_rty");
    a.discard = fence_count(text, "discard");
    a.coverageOut = fence_count(text, "oMask");
    a.coverageIn = fence_count(text, "vCoverage");
    a.sampleIndex = fence_count(text, "vSampleIndex") + fence_count(text, "sampleIndex");
    a.position = fence_count(text, "dcl_input_ps_siv") && fence_count(text, "position") ? 1 : 0;
    a.lodSamples = fence_count(text, "sample_l") + fence_count(text, "sample_d") + fence_count(text, "sample_b") +
                   fence_count(text, "sample_c_lz");
    a.samples = fence_count(text, "sample") - fence_count(text, "dcl_input_ps_sgv") - fence_count(text, "sampleIndex") -
                fence_count(text, "vSampleIndex") - fence_count(text, "dcl_sampler");
    if (a.samples < 0) a.samples = 0;
    return a;
}
inline std::string fence_asm_text(const FenceAsm& a) {
    return printf_string(
        "derivatives %d, discard %d, SV_Coverage written %d / read %d, sample index %d, SV_Position %s, "
        "explicit-LOD/gradient/bias samples %d",
        a.derivatives, a.discard, a.coverageOut, a.coverageIn, a.sampleIndex, a.position ? "read" : "not read",
        a.lodSamples);
}

// ---- The capture's crop: around the tiles that started, at most `maxSide` px a side, inside the view ----
inline void fence_crop(const std::vector<int>& tiles, int tw, int w, int h, int maxSide, int32_t (&rect)[4]) {
    int x0 = w, y0 = h, x1 = 0, y1 = 0;
    for (int k : tiles) {
        const int tx = (k % tw) * kFenceTile, ty = (k / tw) * kFenceTile;
        x0 = (std::min)(x0, tx);
        y0 = (std::min)(y0, ty);
        x1 = (std::max)(x1, tx + kFenceTile);
        y1 = (std::max)(y1, ty + kFenceTile);
    }
    if (tiles.empty()) x0 = y0 = 0, x1 = w, y1 = h;
    const int cw = (std::min)({maxSide, w, (std::max)(x1 - x0, 64)}),
              ch = (std::min)({maxSide, h, (std::max)(y1 - y0, 64)});
    const int cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
    rect[0] = std::clamp(cx - cw / 2, 0, (std::max)(0, w - cw));
    rect[1] = std::clamp(cy - ch / 2, 0, (std::max)(0, h - ch));
    rect[2] = cw;
    rect[3] = ch;
}

}  // namespace acmod
