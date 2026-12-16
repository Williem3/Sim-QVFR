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
//     the eye), found by what it binds;
//  5. (0.9.10) that HUD draw over the whole session, and a census of what else could be the HUD when it is gone.
// Everything under "ac probe: framegen: ".
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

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

// ---- 5. 0.9.10: the HUD over the whole session, and a census of what else could be it ----
//
// The HUD draw (eye 0's last scene draw reading a UI-like target, the rule above) watched over the whole session: a line
// at each change (it appears, it goes, its pixel shader or its target changes), a summary every kFgHudEvery scene
// frames and at the session's end. Census frames: at fixed scene frames of steady driving (kFgCensusFixed, whatever the
// HUD draw does), and on events (the HUD draw gone, kFgCensusAgain scene frames after that, or none seen by scene frame
// kFgCensusNoHud; at most kFgCensusEventMax). A census logs eye 0's last kFgCensusLast scene draws in full, every
// blended draw after an eye's scene (its post, up to the frame's end; the first kFgCensusAfter in full), and every
// render target the frame draws into with its draws and the later draws that read it (into an eye-size target or not):
// a HUD of app windows drawn into a target of its own and composited onto the eye by a draw reading it shows there.

inline constexpr uint64_t kFgHudEvery = 600;
inline constexpr uint32_t kFgCensusMax = 4;
inline constexpr uint32_t kFgCensusEventMax = 2;  // the event censuses' share (the fixed ones keep theirs)
inline constexpr uint64_t kFgCensusFixed[2] = {1500, 3000};
inline constexpr uint64_t kFgCensusAgain = 600;
inline constexpr uint64_t kFgCensusNoHud = 600;
inline constexpr size_t kFgCensusLast = 12;
inline constexpr size_t kFgCensusAfter = 24;
inline constexpr size_t kFgCensusTargets = 64;     // targets listed (the rest counted)
inline constexpr uint32_t kFgChangeLinesMax = 16;  // change lines a session; later changes counted only

// A frame's HUD draw as eye 0 had it.
struct FgHudSeen {
    bool scene = false;  // eye 0 drew scene draws this frame
    bool found = false;  // one of them read a UI-like target (the last such kept)
    uint64_t ps = 0;     // its pixel shader: the core's identity hash, or (psHash false) its address
    bool psHash = false;
    uint32_t w = 0, h = 0, format = 0;  // the UI target it read
    uint64_t index = 0, draws = 0;      // its place among the eye's scene draws (from 0), and their count
    bool eye1 = false;                  // eye 1 had one too
};

inline bool fg_hud_same(const FgHudSeen& a, const FgHudSeen& b) {
    return a.ps == b.ps && a.psHash == b.psHash && a.w == b.w && a.h == b.h && a.format == b.format;
}

inline std::string fg_ps_text(uint64_t ps, bool hash) {
    return hash ? printf_string("hash:%016llx", static_cast<unsigned long long>(ps))
                : printf_string("ptr:0x%llx", static_cast<unsigned long long>(ps));
}

inline std::string fg_hud_text(const FgHudSeen& h) {
    return printf_string("ps=%s reading a %ux%u format %u UI target, scene draw %llu of %llu",
                         fg_ps_text(h.ps, h.psHash).c_str(), h.w, h.h, h.format,
                         static_cast<unsigned long long>(h.index), static_cast<unsigned long long>(h.draws));
}

struct FgHudWatch {
    uint64_t sceneFrames = 0, hudFrames = 0, eye1Frames = 0;  // the session's (eye 0's scene frames)
    uint64_t periodFrames = 0, periodHud = 0;                 // since the last summary
    bool periodOver = false;                                  // a summary said: the next frame starts a new period
    bool present = false, ever = false;
    FgHudSeen last;      // the HUD draw as last seen
    uint64_t since = 0;  // the scene frame its state last changed
    uint64_t changes = 0;
    uint32_t censuses = 0, eventCensuses = 0;
    uint32_t fixedTaken = 0;        // bits: kFgCensusFixed's taken
    uint64_t eventAt = UINT64_MAX;  // the scene frame an event census is due at (taken at the first with scene draws)
    bool followUp = false;          // that event is the HUD draw's going: one more kFgCensusAgain later
    std::string eventWhy;
};

// The census a frame starting now would take: a fixed one first, else an event's.
struct FgCensusPick {
    bool due = false;
    int fixed = -1;  // kFgCensusFixed's index; -1 an event's
    std::string why;
};

inline FgCensusPick fg_census_pick(const FgHudWatch& w) {
    FgCensusPick p;
    if (w.censuses >= kFgCensusMax) return p;
    for (int i = 0; i < 2; ++i)
        if (!(w.fixedTaken & (1u << i)) && w.sceneFrames >= kFgCensusFixed[i]) {
            p.due = true;
            p.fixed = i;
            p.why = printf_string("fixed at scene frame %llu of steady driving, the HUD draw %s",
                                  static_cast<unsigned long long>(kFgCensusFixed[i]),
                                  w.present ? "present"
                                  : w.ever  ? "gone"
                                            : "never seen");
            return p;
        }
    if (w.eventCensuses < kFgCensusEventMax && w.eventAt != UINT64_MAX && w.sceneFrames >= w.eventAt) {
        p.due = true;
        p.why = w.eventWhy;
    }
    return p;
}

struct FgHudStep {
    bool summary = false;  // a summary line is due
    std::string line;      // the change's line (empty: no change, or past kFgChangeLinesMax)
};

// Eye 0's frame `f` over: the watch moved on, a change said, an event census scheduled.
inline FgHudStep fg_hud_step(FgHudWatch& w, const FgHudSeen& f, unsigned session, uint64_t frame) {
    FgHudStep out;
    if (!f.scene) return out;
    if (w.periodOver) {
        w.periodOver = false;
        w.periodFrames = w.periodHud = 0;
    }
    const uint64_t at = w.sceneFrames++;
    ++w.periodFrames;
    w.hudFrames += f.found;
    w.periodHud += f.found;
    w.eye1Frames += f.eye1;
    const bool events = w.eventCensuses < kFgCensusEventMax && w.censuses < kFgCensusMax;
    std::string what;
    if (f.found && !w.present) {
        what = printf_string(
            "ac probe: framegen: hud draw appears (session %u, frame %llu, scene frame %llu): %s%s; "
            "before it %s",
            session, static_cast<unsigned long long>(frame), static_cast<unsigned long long>(at),
            fg_hud_text(f).c_str(), f.eye1 ? ", eye 1 too" : ", eye 0 only",
            !w.ever ? "none this session"
            : fg_hud_same(f, w.last)
                ? printf_string("none for %llu scene frames (the same draw as before)",
                                static_cast<unsigned long long>(at - w.since))
                      .c_str()
                : printf_string("none for %llu scene frames; before that %s",
                                static_cast<unsigned long long>(at - w.since), fg_hud_text(w.last).c_str())
                      .c_str());
    } else if (!f.found && w.present) {
        what = printf_string(
            "ac probe: framegen: hud draw gone (session %u, frame %llu, scene frame %llu): no scene draw "
            "of eye 0 reads a UI-like target (a single-sampled 8-bit render target of another size than "
            "the eye, 1280 wide or more) after %llu scene frames with it (%s)%s",
            session, static_cast<unsigned long long>(frame), static_cast<unsigned long long>(at),
            static_cast<unsigned long long>(at - w.since), fg_hud_text(w.last).c_str(),
            events ? "; a census next frame" : "");
        if (events) {
            w.eventAt = w.sceneFrames;
            w.followUp = true;
            w.eventWhy = printf_string("the HUD draw gone since scene frame %llu", static_cast<unsigned long long>(at));
        }
    } else if (f.found && w.present && !fg_hud_same(f, w.last)) {
        what =
            printf_string("ac probe: framegen: hud draw changes (session %u, frame %llu, scene frame %llu): %s; was %s",
                          session, static_cast<unsigned long long>(frame), static_cast<unsigned long long>(at),
                          fg_hud_text(f).c_str(), fg_hud_text(w.last).c_str());
    }
    if (!what.empty()) {
        if (w.changes++ < kFgChangeLinesMax)
            out.line =
                what +
                (w.changes == kFgChangeLinesMax ? " (the last change line this session: more counted only)" : "");
        w.since = at;
    }
    w.present = f.found;
    if (f.found) {
        w.ever = true;
        w.last = f;
    }
    if (!w.ever && w.sceneFrames == kFgCensusNoHud && w.eventAt == UINT64_MAX && events) {
        w.eventAt = w.sceneFrames;
        w.followUp = false;
        w.eventWhy = printf_string("no HUD draw seen in the session's first %llu scene frames",
                                   static_cast<unsigned long long>(kFgCensusNoHud));
    }
    out.summary = w.periodOver = w.sceneFrames % kFgHudEvery == 0;
    return out;
}

// The census `p` taken (its lines said): an event's follow-up scheduled after the HUD draw's going.
inline void fg_census_taken(FgHudWatch& w, const FgCensusPick& p) {
    ++w.censuses;
    if (p.fixed >= 0) {
        w.fixedTaken |= 1u << p.fixed;
        return;
    }
    ++w.eventCensuses;
    if (w.followUp) {
        w.eventAt = w.sceneFrames + kFgCensusAgain;
        w.followUp = false;
        w.eventWhy = printf_string("%llu scene frames after the census of the HUD draw's going",
                                   static_cast<unsigned long long>(kFgCensusAgain));
    } else {
        w.eventAt = UINT64_MAX;
    }
}

inline std::string fg_hud_summary(const FgHudWatch& w, const std::string& mask, unsigned session, uint64_t frame,
                                  const char* when) {
    return printf_string(
        "ac probe: framegen: hud watch (session %u, frame %llu, scene frame %llu, %s): hud_frames=%llu/%llu "
        "(last %llu: %llu) eye1_frames=%llu present=%d %s; changes=%llu censuses=%u; %s",
        session, static_cast<unsigned long long>(frame), static_cast<unsigned long long>(w.sceneFrames), when,
        static_cast<unsigned long long>(w.hudFrames), static_cast<unsigned long long>(w.sceneFrames),
        static_cast<unsigned long long>(w.periodFrames), static_cast<unsigned long long>(w.periodHud),
        static_cast<unsigned long long>(w.eye1Frames), w.present ? 1 : 0,
        w.ever ? ("last: " + fg_hud_text(w.last)).c_str() : "never seen this session",
        static_cast<unsigned long long>(w.changes), w.censuses, mask.c_str());
}

// A census draw: what could put a HUD, an app window or a mirror onto the eye.
struct FgTexInfo {
    bool bound = false, tex2d = false, rt = false;
    uint32_t w = 0, h = 0, format = 0, samples = 0;
};

struct FgDrawRecord {
    uint64_t index = 0;  // a scene draw: its place among the eye's; after the scene: its place in the frame's draws
    int eye = -1;
    const char* phase = "none";
    uint64_t ps = 0;
    bool psHash = false, psBound = false;
    FgTexInfo rt;
    bool blendSet = false, blendEnable = false;
    int src = 0, dst = 0, op = 0, srcA = 0, dstA = 0, opA = 0;
    uint32_t writeMask = 0;
    bool depthSet = false, depthEnable = false, depthWrite = false;
    float vp[4] = {};
    uint32_t vpCount = 0;
    FgTexInfo srv[8];
    uint32_t count = 0, instances = 0;
};

inline std::string fg_tex_text(const FgTexInfo& t) {
    if (!t.bound) return "-";
    if (!t.tex2d) return "not-2d";
    return printf_string("%ux%u f%u x%u", t.w, t.h, t.format, t.samples);
}

// One record; `eyeW` x `eyeH` the eye, so a UI-like shader resource is marked (ui).
inline std::string fg_record_text(const FgDrawRecord& r, uint32_t eyeW, uint32_t eyeH) {
    std::string srvs;
    for (int i = 0; i < 8; ++i)
        if (r.srv[i].bound)
            srvs += printf_string(" t%d=%s%s", i, fg_tex_text(r.srv[i]).c_str(),
                                  r.srv[i].tex2d && fg_ui_target(r.srv[i].format, r.srv[i].samples, r.srv[i].rt,
                                                                 r.srv[i].w, r.srv[i].h, eyeW, eyeH)
                                      ? "(ui)"
                                      : "");
    return printf_string(
        "#%llu eye %d %s: ps=%s rt=%s blend=%s en=%d src=%d dst=%d op=%d src_a=%d dst_a=%d op_a=%d "
        "write=0x%x depth=%s en=%d write=%d viewport=%g,%g %gx%g%s count=%u instances=%u srv:%s",
        static_cast<unsigned long long>(r.index), r.eye, r.phase,
        r.psBound ? fg_ps_text(r.ps, r.psHash).c_str() : "none", fg_tex_text(r.rt).c_str(),
        r.blendSet ? "set" : "default", r.blendEnable ? 1 : 0, r.src, r.dst, r.op, r.srcA, r.dstA, r.opA, r.writeMask,
        r.depthSet ? "set" : "default", r.depthEnable ? 1 : 0, r.depthWrite ? 1 : 0, r.vp[0], r.vp[1], r.vp[2], r.vp[3],
        r.vpCount > 1 ? printf_string(" (+%u)", r.vpCount - 1).c_str() : "", r.count, r.instances,
        srvs.empty() ? " none" : srvs.c_str());
}

// A render target of the census frame: its draws, and the later draws reading it.
inline constexpr uint32_t kFgPhaseNone = 1, kFgPhaseScene = 2, kFgPhasePost = 4;

struct FgTarget {
    FgTexInfo tex;
    bool eyeSize = false;
    uint64_t draws = 0, blended = 0, first = 0, last = 0;
    uint32_t phases = 0;  // kFgPhase* bits
    uint64_t readers = 0, readersIntoEye = 0;
    uint64_t firstReader = UINT64_MAX;
    FgTexInfo firstReaderRt;
};

struct FgTargets {
    std::unordered_map<const void*, FgTarget> map;
    std::vector<const void*> order;  // by first draw
    // A draw (the frame's `n`th) into `rt`.
    void drawn(const void* rt, const FgTexInfo& t, bool eyeSize, uint64_t n, uint32_t phase, bool blended) {
        if (!rt) return;
        auto [it, made] = map.try_emplace(rt);
        FgTarget& x = it->second;
        if (made) {
            x.tex = t;
            x.eyeSize = eyeSize;
            x.first = n;
            order.push_back(rt);
        }
        ++x.draws;
        x.blended += blended;
        x.last = n;
        x.phases |= phase;
    }
    // A draw (the frame's `n`th, into `readerRt`) reading `res`: counted for a target drawn earlier this frame.
    void read(const void* res, uint64_t n, const FgTexInfo& readerRt, bool readerEye) {
        const auto it = map.find(res);
        if (it == map.end() || n <= it->second.first) return;
        FgTarget& x = it->second;
        ++x.readers;
        x.readersIntoEye += readerEye;
        if (x.firstReader == UINT64_MAX) {
            x.firstReader = n;
            x.firstReaderRt = readerRt;
        }
    }
};

inline std::string fg_phases_text(uint32_t p) {
    std::string s;
    if (p & kFgPhaseNone) s += "none";
    if (p & kFgPhaseScene) s += s.empty() ? "scene" : "+scene";
    if (p & kFgPhasePost) s += s.empty() ? "post" : "+post";
    return s.empty() ? "-" : s;
}

struct FgCensus {
    std::deque<FgDrawRecord> last;    // eye 0's last scene draws
    std::vector<FgDrawRecord> after;  // the first blended draws after an eye's scene (any target)
    uint64_t afterCount = 0, afterEyeSize = 0, afterDepthOff = 0;
    uint64_t sceneDraws = 0;      // eye 0's scene draws this frame
    uint64_t frameDraws = 0;      // all draws this frame
    uint64_t uiTargetDraws = 0;   // draws into a target of the UI target's size and format (any phase)
    uint64_t uiTargetInEyes = 0;  // ... of those, inside an eye's span
    uint32_t uiW = 0, uiH = 0, uiFormat = 0;
    bool uiLearned = false;  // the UI target's size and format known (else the UI-like rule)
    FgTargets targets;
    void scene(const FgDrawRecord& r) {
        last.push_back(r);
        while (last.size() > kFgCensusLast) last.pop_front();
    }
    void after_scene(const FgDrawRecord& r, bool eyeSize) {
        if (after.size() < kFgCensusAfter) after.push_back(r);
        ++afterCount;
        afterEyeSize += eyeSize;
        afterDepthOff += !r.depthEnable;
    }
};

inline std::vector<std::string> fg_census_lines(const FgCensus& c, uint32_t n, const std::string& why, unsigned session,
                                                uint64_t frame, uint64_t sceneFrame, uint32_t eyeW, uint32_t eyeH) {
    std::vector<std::string> out;
    out.push_back(printf_string(
        "ac probe: framegen: census %u/%u (session %u, frame %llu, scene frame %llu; %s): draws=%llu, eye 0's scene "
        "draws=%llu (its last %zu below); ui_target_draws=%llu (%llu inside an eye's span; draws this frame into a %s "
        "target%s); after_scene_blends=%llu (blended draws after an eye's scene up to the frame's end, any target; "
        "%llu into an eye-size target, %llu with depth off; the first %zu below); targets=%zu (each target drawn "
        "this frame, below: the first %zu by first draw)",
        n, kFgCensusMax, session, static_cast<unsigned long long>(frame), static_cast<unsigned long long>(sceneFrame),
        why.c_str(), static_cast<unsigned long long>(c.frameDraws), static_cast<unsigned long long>(c.sceneDraws),
        c.last.size(), static_cast<unsigned long long>(c.uiTargetDraws),
        static_cast<unsigned long long>(c.uiTargetInEyes),
        c.uiLearned ? printf_string("%ux%u format %u", c.uiW, c.uiH, c.uiFormat).c_str() : "UI-like",
        c.uiLearned ? ": the UI target's size and format" : " (no UI target learned: the UI-like rule)",
        static_cast<unsigned long long>(c.afterCount), static_cast<unsigned long long>(c.afterEyeSize),
        static_cast<unsigned long long>(c.afterDepthOff), c.after.size(), c.targets.order.size(),
        std::min(c.targets.order.size(), kFgCensusTargets)));
    for (const FgDrawRecord& r : c.last)
        out.push_back(
            printf_string("ac probe: framegen: census %u scene draw %s", n, fg_record_text(r, eyeW, eyeH).c_str()));
    for (const FgDrawRecord& r : c.after)
        out.push_back(printf_string("ac probe: framegen: census %u after-scene draw %s", n,
                                    fg_record_text(r, eyeW, eyeH).c_str()));
    for (size_t i = 0; i < c.targets.order.size() && i < kFgCensusTargets; ++i) {
        const FgTarget& t = c.targets.map.at(c.targets.order[i]);
        out.push_back(printf_string(
            "ac probe: framegen: census %u target %zu: %s%s draws=%llu blended=%llu first=#%llu last=#%llu phases=%s "
            "read_later=%llu into_eye=%llu%s",
            n, i, fg_tex_text(t.tex).c_str(), t.eyeSize ? " (eye-size)" : "", static_cast<unsigned long long>(t.draws),
            static_cast<unsigned long long>(t.blended), static_cast<unsigned long long>(t.first),
            static_cast<unsigned long long>(t.last), fg_phases_text(t.phases).c_str(),
            static_cast<unsigned long long>(t.readers), static_cast<unsigned long long>(t.readersIntoEye),
            t.firstReader != UINT64_MAX
                ? printf_string(" (first by #%llu into %s)", static_cast<unsigned long long>(t.firstReader),
                                fg_tex_text(t.firstReaderRt).c_str())
                      .c_str()
                : ""));
    }
    return out;
}

}  // namespace acmod
