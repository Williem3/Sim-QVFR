// Assetto Corsa's mod, 0.9.5: the frame generation probe's pure parts (tests/ac_fg_probe_test.cpp runs them alone). Built
// with the SDK alone. The probe (`ac_fg_probe`, ini only, a developer's; off by default) draws nothing and changes nothing
// the game draws: over a window of driving frames it answers whether frame generation's motion vectors can be built for
// this game as Le Mans Ultimate's are (from the cameras and the per-object world matrices):
//  1. the previous camera: cbCamera's ksViewProjPrev (@240, 16 floats) against the view x projection the same eye had
//     the frame before (both orders of the product of the stored arrays tried), the other eye's, and its own current;
//  2. the threads: the frame's end, the locate and the draw threads as the mod sees them (the wait thread isn't given
//     to a mod);
//  3. the other cars: per eye pass, the scene draws whose cbPerObject (80 bytes: ksWorld @0) the observers can read
//     without reading the game's write-only memory (an UpdateSubresource's data: yes; a Map's: no), keyed as LMU keys
//     its car draws (vertex and index buffers, their offsets, the index range, the base vertex), how many keys a frame,
//     how many seen the frame before, how many of those moved;
//  4. the HUD: the eye's scene draw that reads the UI target (a single-sampled 8-bit render target of another size than
//     the eye), found by what it binds.
// Everything under "ac probe: framegen: ".
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

#include "mod_probe_logic.h"

namespace acmod {

// ---- 1. The previous camera ----

// a x b of two 4 x 4 arrays as stored (row-major product: out[r][c] = sum a[r][k] b[k][c]).
inline void fg_mul(const float (&a)[16], const float (&b)[16], float (&out)[16]) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double s = 0;
            for (int k = 0; k < 4; ++k)
                s += static_cast<double>(a[r * 4 + k]) * b[k * 4 + c];
            out[r * 4 + c] = static_cast<float>(s);
        }
}
// The largest element difference, and the largest element of `b` (the scale a tolerance is taken against).
inline double fg_max_diff(const float (&a)[16], const float (&b)[16], double* scale = nullptr) {
    double d = 0, s = 0;
    for (int i = 0; i < 16; ++i) {
        d = std::max(d, std::fabs(static_cast<double>(a[i]) - b[i]));
        s = std::max(s, std::fabs(static_cast<double>(b[i])));
    }
    if (scale)
        *scale = s;
    return d;
}
inline bool fg_filled(const float (&m)[16]) {
    bool zero = true, identity = true;
    for (int i = 0; i < 16; ++i) {
        zero = zero && m[i] == 0.0f;
        identity = identity && m[i] == (i % 5 == 0 ? 1.0f : 0.0f);
    }
    return !zero && !identity;
}
inline constexpr double kFgMatchTolerance = 1e-3;  // of the matrix's largest element

// One eye's cbCamera as read: its view (@0), projection (@64), and the previous view x projection it carries (@240).
struct FgCamera {
    bool valid = false;
    uint64_t frame = 0;
    float view[16] = {}, proj[16] = {}, prev[16] = {};
};

struct FgCameraStats {
    uint64_t reads = 0, filled = 0;
    uint64_t pairs = 0;                       // reads with the same eye's read of the frame before
    uint64_t sameVP = 0, samePV = 0;          // ... whose prev matched that frame's view x proj / proj x view
    uint64_t otherEye = 0, otherPairs = 0;    // ... matched the other eye's of the frame before
    uint64_t current = 0;                     // ... matched its own current view x proj (either order)
    double maxDiffVP = 0, maxDiffPV = 0;      // the largest element difference, each order (same eye, frame before)
};

// The best of the two orders: true when a x b (stored arrays) matched within the tolerance.
inline bool fg_match(const float (&prev)[16], const float (&a)[16], const float (&b)[16], double& diff) {
    float m[16];
    fg_mul(a, b, m);
    double scale = 0;
    diff = fg_max_diff(prev, m, &scale);
    return diff <= kFgMatchTolerance * std::max(scale, 1e-6);
}

// `now` against the same eye's read of the frame before (`before`, frame - 1) and the other eye's (`other`, frame - 1).
inline void fg_camera_add(FgCameraStats& s, const FgCamera& now, const FgCamera& before, const FgCamera& other) {
    if (!now.valid)
        return;
    ++s.reads;
    if (!fg_filled(now.prev))
        return;  // (an empty or identity prev matches nothing worth counting)
    ++s.filled;
    double d = 0;
    if (fg_match(now.prev, now.view, now.proj, d) || fg_match(now.prev, now.proj, now.view, d))
        ++s.current;
    if (before.valid && before.frame + 1 == now.frame) {
        ++s.pairs;
        double vp = 0, pv = 0;
        s.sameVP += fg_match(now.prev, before.view, before.proj, vp) ? 1 : 0;
        s.samePV += fg_match(now.prev, before.proj, before.view, pv) ? 1 : 0;
        s.maxDiffVP = std::max(s.maxDiffVP, vp);
        s.maxDiffPV = std::max(s.maxDiffPV, pv);
    }
    if (other.valid && other.frame + 1 == now.frame) {
        ++s.otherPairs;
        double a = 0, b = 0;
        s.otherEye += fg_match(now.prev, other.view, other.proj, a) || fg_match(now.prev, other.proj, other.view, b) ? 1 : 0;
    }
}

inline std::string fg_camera_text(const FgCameraStats& s) {
    const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    const bool vp = s.sameVP >= s.samePV;
    return printf_string("ac probe: framegen: prev camera: filled=%.1f same_eye_prev=%.1f max_diff=%.6g order=%s "
                         "same_eye_prev_vp=%.1f same_eye_prev_pv=%.1f max_diff_vp=%.6g max_diff_pv=%.6g other_eye_prev=%.1f "
                         "own_current=%.1f reads=%llu pairs=%llu (ksViewProjPrev @240 against the stored arrays' products "
                         "view x projection and projection x view of the same eye the frame before; match: every element "
                         "within %.0e of the matrix's largest)",
                         pct(s.filled, s.reads), pct(vp ? s.sameVP : s.samePV, s.pairs), vp ? s.maxDiffVP : s.maxDiffPV,
                         s.pairs ? (vp ? "view_x_projection" : "projection_x_view") : "none", pct(s.sameVP, s.pairs),
                         pct(s.samePV, s.pairs), s.maxDiffVP, s.maxDiffPV, pct(s.otherEye, s.otherPairs),
                         pct(s.current, s.reads), static_cast<unsigned long long>(s.reads),
                         static_cast<unsigned long long>(s.pairs), kFgMatchTolerance);
}

// ---- 3. The other cars: draws keyed as LMU keys its car draws ----

struct FgDrawKey {
    uint64_t vb = 0, ib = 0;
    uint32_t vbOffset = 0, ibOffset = 0, start = 0, count = 0;
    int32_t baseVertex = 0;
    int eye = 0;
    bool operator==(const FgDrawKey& o) const {
        return vb == o.vb && ib == o.ib && vbOffset == o.vbOffset && ibOffset == o.ibOffset && start == o.start &&
               count == o.count && baseVertex == o.baseVertex && eye == o.eye;
    }
};
struct FgDrawKeyHash {
    size_t operator()(const FgDrawKey& k) const {
        uint64_t h = 1469598103934665603ull;
        const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
        mix(k.vb);
        mix(k.ib);
        mix(k.vbOffset);
        mix(k.ibOffset);
        mix(k.start);
        mix(k.count);
        mix(static_cast<uint32_t>(k.baseVertex));
        mix(static_cast<uint64_t>(k.eye));
        return static_cast<size_t>(h);
    }
};

// A frame's keyed draws with a readable world matrix (a hash of its 64 bytes; no matrix kept), and the totals.
struct FgKeys {
    std::unordered_map<FgDrawKey, uint64_t, FgDrawKeyHash> now, before;
    uint64_t frames = 0, keys = 0, stable = 0, moved = 0;
    void draw(const FgDrawKey& k, uint64_t worldHash) { now[k] = worldHash; }
    // The frame over: its keys against the frame before's.
    void frame_end() {
        if (!now.empty()) {
            ++frames;
            keys += now.size();
            for (const auto& [k, w] : now) {
                const auto it = before.find(k);
                if (it == before.end())
                    continue;
                ++stable;
                moved += it->second != w ? 1 : 0;
            }
        }
        before.swap(now);
        now.clear();
    }
};
inline uint64_t fg_world_hash(const void* bytes64) {
    uint64_t h = 1469598103934665603ull;
    const auto* p = static_cast<const uint8_t*>(bytes64);
    for (int i = 0; i < 64; ++i)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

struct FgObjects {
    uint64_t sceneDraws = 0;      // scene draws in the eye passes (the window)
    uint64_t withObject = 0;      // ... with an 80-byte VS constant buffer (cbPerObject's size)
    uint64_t readable = 0;        // ... whose last write the observers saw as an UpdateSubresource (its data readable)
    uint64_t mapped = 0;          // ... written by Map (write-only memory: not read)
    uint64_t unseen = 0;          // ... no write seen this session (made with its data, or before the probe)
    uint32_t slotCount[14] = {};  // the slot the 80-byte buffer sat in
    double cpuMs = 0;             // the probe's own CPU time (the window's)
    uint64_t frames = 0;
};

inline std::string fg_objects_text(const FgObjects& o, const FgKeys& k) {
    const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    int slot = -1;
    uint32_t most = 0;
    for (int i = 0; i < 14; ++i)
        if (o.slotCount[i] > most) {
            most = o.slotCount[i];
            slot = i;
        }
    return printf_string("ac probe: framegen: objects: scene_draws=%.1f per_object=%.1f readable=%.1f mapped=%.1f "
                         "unseen=%.1f keys=%.1f stable=%.1f moved=%.1f probe_cpu_ms=%.3f slot=%d frames=%llu (a frame, both "
                         "eyes; per_object: draws with an 80-byte VS constant buffer (cbPerObject); readable: its last write "
                         "an UpdateSubresource (data the observer may read); mapped: written by Map (write-only memory, "
                         "never read); keys: readable draws keyed as LMU's car draws; stable: %% of keys drawn the frame "
                         "before; moved: %% of those whose world matrix changed)",
                         o.frames ? static_cast<double>(o.sceneDraws) / o.frames : 0.0,
                         o.frames ? static_cast<double>(o.withObject) / o.frames : 0.0,
                         o.frames ? static_cast<double>(o.readable) / o.frames : 0.0,
                         o.frames ? static_cast<double>(o.mapped) / o.frames : 0.0,
                         o.frames ? static_cast<double>(o.unseen) / o.frames : 0.0,
                         k.frames ? static_cast<double>(k.keys) / k.frames : 0.0, pct(k.stable, k.keys),
                         pct(k.moved, k.stable), o.frames ? o.cpuMs / o.frames : 0.0, slot,
                         static_cast<unsigned long long>(o.frames));
}

// ---- 4. The HUD ----

// A shader resource the HUD's draw reads: a single-sampled 8-bit render target of another size than the eye, at least
// 1280 wide (the UI target: 3840x2160 R8G8B8A8 in the capture). DXGI formats 27-32 (R8G8B8A8) and 87-93 (B8G8R8A8).
inline bool fg_ui_target(uint32_t format, uint32_t samples, bool renderTarget, uint32_t w, uint32_t h, uint32_t eyeW,
                         uint32_t eyeH) {
    const bool eightBit = (format >= 27 && format <= 32) || (format >= 87 && format <= 93);
    return eightBit && samples == 1 && renderTarget && w >= 1280 && !(w == eyeW && h == eyeH);
}

}  // namespace acmod
