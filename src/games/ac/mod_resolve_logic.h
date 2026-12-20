// Assetto Corsa's mod, 0.9.18: the resolve watch, the pure parts (tests/ac_resolve_test.cpp runs them alone). Built with
// the SDK alone.
//
// The lead: the game resolves an eye's multisampled scene with its own resolve draw (Custom Shaders Patch's tone-weighted
// resolve), but in a few frames it calls ResolveSubresource instead, a box average of the samples. On a catch fence
// against a bright sky (linear HDR, the sky near 40) a box average gives a flat bright pixel where the weighted resolve
// keeps the wire: one such frame flashes the fence. These keys watch for those frames (ini only, a developer's, off):
//  - ac_resolve_watch 1: one line per eye-frame not resolved by the resolve draw (ResolveSubresource, or neither) with what
//    else differed that frame; per such frame the diff measure (its final eye picture against the mean of the frames
//    before and after, beside 20 ordinary frames around it); a session line (gaps, both eyes, the mod's periodic work);
//  - ac_resolve_capture 1 (with the watch): the first kResolveCaptures such frames' final eye pictures (the frame before,
//    the frame, the frame after; a 512x512 crop of the first two where they differ most), at most 24 MB a session;
//  - the trial in ac_qvfr_ab's cycle: phase j resolves such frames with the game's own resolve draw as last seen, phase k
//    replaces every frame's resolve by the box average (the control: every fence should go flat), phase l (0.9.19)
//    turns the fix off (those frames the plain average, as before 0.9.19).
// 0.9.19, ac_resolve_fix (ini only, default 1): phase j's resolve is what every QVFR frame does (the fix below).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "mod_probe_logic.h"

namespace acmod {

// ---- The keys ----
struct ResolveSettings {
    bool watch = false;    // ac_resolve_watch
    bool capture = false;  // ac_resolve_capture (it runs the watch too)
    bool fix = true;       // ac_resolve_fix (0.9.19, ini only): such frames resolved the game's way
};
inline ResolveSettings resolve_settings(int watch, int capture, int fix = -1) {
    ResolveSettings s;
    s.capture = capture == 1;
    s.watch = watch == 1 || s.capture;
    s.fix = fix != 0;
    return s;
}

inline constexpr uint32_t kResolveLinesMax = 200;  // watch lines a session, then counted
inline constexpr int kResolveCaptures = 4;         // captured frames a session
inline constexpr uint64_t kResolveCaptureBytes = 24ull << 20;
inline constexpr uint64_t kResolveCaptureWorst = 10ull << 20;  // one capture's five PNGs at most (uncompressed bound)
inline constexpr int kResolveCrop = 512;
inline constexpr int kResolveOrdinary = 20;    // ordinary frames the diff line compares against
inline constexpr int kResolveTile = 64;        // the capture's crop finder's tiles
inline constexpr int kResolveBins = 1024;      // the diff measure's histogram of |dL|
inline constexpr float kResolveBright = 0.1f;  // a pixel brighter than the neighbours' mean by this

// ---- How an eye's scene was resolved in a frame ----
enum : uint32_t { kResolveByRs = 1, kResolveByDraw = 2 };
inline const char* resolve_by_name(uint32_t by) {
    switch (by & 3) {
        case kResolveByRs:
            return "ResolveSubresource";
        case kResolveByDraw:
            return "the resolve draw";
        case kResolveByRs | kResolveByDraw:
            return "both";
        default:
            return "neither";
    }
}
// Watched: an eye whose scene was drawn but not resolved by the game's usual resolve draw.
inline bool resolve_watched(uint32_t by, uint32_t sceneDraws) {
    return sceneDraws > 0 && !(by & kResolveByDraw);
}

// ---- The device calls of note between the eye's last scene draw and its resolve ----
enum class ResolveCallKind : uint8_t { Map, Update, ClearState, Copy, ClearTarget, ClearDepth, Dispatch, Draw };
struct ResolveCall {
    ResolveCallKind kind = ResolveCallKind::Map;
    uint8_t res = 0;    // 0 none, 1 a buffer, 2 a 2D texture, 3 another resource
    uint16_t type = 0;  // Map's D3D11_MAP; a copy's entry
    uint32_t w = 0, h = 0, format = 0, bind = 0, samples = 0;
    bool operator==(const ResolveCall& o) const {
        return kind == o.kind && res == o.res && type == o.type && w == o.w && h == o.h && format == o.format &&
               bind == o.bind && samples == o.samples;
    }
};
inline constexpr size_t kResolveCallsMax = 32;

inline std::string resolve_res_text(const ResolveCall& c) {
    if (c.res == 1) return printf_string("a buffer of %u bytes (bind 0x%x)", c.w, c.bind);
    if (c.res == 2)
        return printf_string("a %ux%u %s x%u texture (bind 0x%x)", c.w, c.h, format_name(c.format).c_str(), c.samples,
                             c.bind);
    return c.res == 3 ? std::string("another resource") : std::string("nothing bound");
}
inline const char* resolve_map_name(uint32_t t) {
    switch (t) {
        case 1:
            return "READ";
        case 2:
            return "WRITE";
        case 3:
            return "READ_WRITE";
        case 4:
            return "WRITE_DISCARD";
        case 5:
            return "WRITE_NO_OVERWRITE";
        default:
            return "?";
    }
}
inline std::string resolve_call_text(const ResolveCall& c) {
    switch (c.kind) {
        case ResolveCallKind::Map:
            return printf_string("Map %s of ", resolve_map_name(c.type)) + resolve_res_text(c);
        case ResolveCallKind::Update:
            return "UpdateSubresource of " + resolve_res_text(c);
        case ResolveCallKind::ClearState:
            return "ClearState";
        case ResolveCallKind::Copy:
            return std::string(c.type == 0 ? "CopyResource" : "CopySubresourceRegion") + " into " + resolve_res_text(c);
        case ResolveCallKind::ClearTarget:
            return "ClearRenderTargetView of " + resolve_res_text(c);
        case ResolveCallKind::ClearDepth:
            return "ClearDepthStencilView of " + resolve_res_text(c);
        case ResolveCallKind::Dispatch:
            return "Dispatch";
        case ResolveCallKind::Draw:
            return "a draw into " + resolve_res_text(c);
    }
    return "?";
}
// What `now` has that `before` hasn't (+, with its count) and the other way (-), as multisets.
inline std::string resolve_calls_diff(const std::vector<ResolveCall>& now, const std::vector<ResolveCall>& before) {
    std::vector<ResolveCall> kinds;
    for (const ResolveCall& c : now)
        if (std::find(kinds.begin(), kinds.end(), c) == kinds.end()) kinds.push_back(c);
    for (const ResolveCall& c : before)
        if (std::find(kinds.begin(), kinds.end(), c) == kinds.end()) kinds.push_back(c);
    std::string out;
    for (const ResolveCall& k : kinds) {
        const long a = static_cast<long>(std::count(now.begin(), now.end(), k)),
                   b = static_cast<long>(std::count(before.begin(), before.end(), k));
        if (a == b) continue;
        out += printf_string("%s%c%s%s", out.empty() ? "" : "; ", a > b ? '+' : '-', resolve_call_text(k).c_str(),
                             std::labs(a - b) > 1 ? printf_string(" x%ld", std::labs(a - b)).c_str() : "");
    }
    return out.empty() ? printf_string("none (as the frame before: %zu call%s)", now.size(), now.size() == 1 ? "" : "s")
                       : out;
}

// ---- One eye's frame ----
struct ResolveEyeRec {
    uint64_t frame = UINT64_MAX;
    uint32_t by = 0;
    // The first ResolveSubresource of the scene colour: where, what, before the post's first draw or not.
    std::string rsPlace, rsSrc, rsDst;
    bool rsBeforePost = true;
    uint32_t sceneDraws = 0, binds = 0, postDraws = 0;
    std::vector<uint64_t> postShaders;  // the post's first pixel shaders (hashes; 0 unknown)
    std::vector<ResolveCall> calls;     // since the eye's last scene draw, frozen at its resolve
    bool frozen = false;
    uint32_t callsDropped = 0;
    void reset(uint64_t f) { *this = ResolveEyeRec(), frame = f; }
    void call(const ResolveCall& c) {
        if (frozen) return;
        if (calls.size() < kResolveCallsMax)
            calls.push_back(c);
        else
            ++callsDropped;
    }
    void scene_draw() {
        ++sceneDraws;
        if (!frozen) calls.clear(), callsDropped = 0;
    }
};

// ---- The mod's own periodic work, flagged per frame ----
enum : uint32_t {
    kResolveWorkSummary = 1u << 0,    // W0's summary / health line frame
    kResolveWorkCensus = 1u << 1,     // W0's twins census (sampled frame)
    kResolveWorkCars = 1u << 2,       // the cars census or learning
    kResolveWorkW1Off = 1u << 3,      // W1's A/B frame without the focus view
    kResolveWorkW1Compare = 1u << 4,  // W1's room compare (W3's compare frame)
    kResolveWorkSelfCheck = 1u << 5,  // a self-check frame
    kResolveWorkW4Proof = 1u << 6,    // W4's replay check frame
    kResolveWorkSize = 1u << 7,       // a focus size change seen
    kResolveWorkPhase = 1u << 8,      // the cycle's phase switched
    kResolveWorkCapture = 1u << 9,    // this watch's own capture copies
    kResolveWorkQuiet = 1u << 10,     // the cost's quiet window
    kResolveWorkFence = 1u << 11,     // the fence measure (ac_qvfr_ab) ran
    kResolveWorks = 12,
};
inline const char* resolve_work_name(int bit) {
    static const char* const k[kResolveWorks] = {"W0's summary",
                                                 "W0's twins census",
                                                 "the cars census",
                                                 "W1's A/B frame without the focus view",
                                                 "W1's room compare",
                                                 "a self-check",
                                                 "W4's replay check",
                                                 "a focus size change",
                                                 "the cycle's phase switch",
                                                 "this watch's capture",
                                                 "the cost's quiet window",
                                                 "the fence measure"};
    return bit >= 0 && bit < kResolveWorks ? k[bit] : "?";
}
inline std::string resolve_work_text(uint32_t work) {
    std::string t;
    for (int b = 0; b < kResolveWorks; ++b)
        if (work & (1u << b)) t += (t.empty() ? "" : ", ") + std::string(resolve_work_name(b));
    return t.empty() ? std::string("none") : t;
}

// ---- The session's watched frames: gaps, both eyes, the periodic work ----
struct ResolveEvent {
    uint64_t frame = 0;
    int eye = 0;
    double s = 0;  // seconds since the session's start
    uint32_t work = 0;
    uint32_t by = 0;
};
struct ResolveSession {
    std::vector<ResolveEvent> events;
    uint64_t frames = 0;                      // frames with an eye's scene drawn
    uint64_t workFrames[kResolveWorks] = {};  // of them, with each work
    uint64_t lines = 0, notSaid = 0;
};

// The median and shortest gap between distinct watched frames (frames and seconds), and how many frames had both eyes.
struct ResolveGaps {
    size_t frames = 0, both = 0;
    double medianFrames = 0, medianS = 0, shortestFrames = 0, shortestS = 0;
};
inline ResolveGaps resolve_gaps(const std::vector<ResolveEvent>& ev) {
    ResolveGaps g;
    std::vector<std::pair<uint64_t, double>> f;
    for (const ResolveEvent& e : ev) {
        auto it =
            std::find_if(f.begin(), f.end(), [&](const std::pair<uint64_t, double>& p) { return p.first == e.frame; });
        if (it == f.end())
            f.emplace_back(e.frame, e.s);
        else
            ++g.both;
    }
    std::sort(f.begin(), f.end());
    g.frames = f.size();
    if (f.size() < 2) return g;
    std::vector<double> df, ds;
    for (size_t i = 1; i < f.size(); ++i) {
        df.push_back(static_cast<double>(f[i].first - f[i - 1].first));
        ds.push_back(f[i].second - f[i - 1].second);
    }
    const auto median = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        const size_t n = v.size();
        return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
    };
    g.medianFrames = median(df);
    g.medianS = median(ds);
    g.shortestFrames = *std::min_element(df.begin(), df.end());
    g.shortestS = *std::min_element(ds.begin(), ds.end());
    return g;
}

// A period of the mod's: the largest share of watched frames on one residue (frame % period), against chance.
struct ResolvePeriod {
    uint64_t period = 0;
    const char* name = "";
};
inline std::string resolve_period_text(const std::vector<ResolveEvent>& ev, const ResolvePeriod& p, bool& linesUp) {
    linesUp = false;
    if (ev.empty() || !p.period)
        return printf_string("%llu (%s): no frame", static_cast<unsigned long long>(p.period), p.name);
    std::vector<uint64_t> frames;
    for (const ResolveEvent& e : ev)
        if (std::find(frames.begin(), frames.end(), e.frame) == frames.end()) frames.push_back(e.frame);
    uint64_t bestR = 0;
    size_t best = 0;
    for (uint64_t f : frames) {
        const uint64_t r = f % p.period;
        const size_t n = static_cast<size_t>(
            std::count_if(frames.begin(), frames.end(), [&](uint64_t g) { return g % p.period == r; }));
        if (n > best) best = n, bestR = r;
    }
    const double chance = static_cast<double>(frames.size()) / static_cast<double>(p.period);
    // (lines up: at least 3 frames, four in five of them on one residue, over twice what chance gives; frames that come
    // every n frames fill 1 in k of a period k times n, so a regular game rhythm alone doesn't line up)
    linesUp = best >= 3 && 5 * best >= 4 * frames.size() && static_cast<double>(best) > 2.0 * (std::max)(1.0, chance);
    return printf_string("every %llu (%s): %zu of %zu on frame %% %llu = %llu (chance about %.1f)%s",
                         static_cast<unsigned long long>(p.period), p.name, best, frames.size(),
                         static_cast<unsigned long long>(p.period), static_cast<unsigned long long>(bestR),
                         (std::max)(1.0, chance), linesUp ? " LINES UP" : "");
}
// The work flags: each one's share among the watched frames against its share among all frames.
inline std::string resolve_work_shares(const ResolveSession& s, bool& linesUp) {
    linesUp = false;
    std::string t;
    const double n = static_cast<double>(s.events.size());
    for (int b = 0; b < kResolveWorks; ++b) {
        const size_t k = static_cast<size_t>(
            std::count_if(s.events.begin(), s.events.end(), [&](const ResolveEvent& e) { return (e.work >> b) & 1u; }));
        if (!k && !s.workFrames[b]) continue;
        const double base = s.frames ? static_cast<double>(s.workFrames[b]) / static_cast<double>(s.frames) : 0.0;
        const double share = n > 0 ? static_cast<double>(k) / n : 0.0;
        const bool up = k >= 3 && share >= 0.5 && share > 4.0 * base;
        linesUp = linesUp || up;
        t += printf_string("%s%s %zu of %.0f watched (%.1f%%) against %.2f%% of all frames%s", t.empty() ? "" : "; ",
                           resolve_work_name(b), k, n, 100.0 * share, 100.0 * base, up ? " LINES UP" : "");
    }
    return t.empty() ? std::string("none of the mod's periodic work ran") : t;
}

// ---- The diff measure: a frame's final eye luma against the mean of the frames before and after ----
struct ResolveDiff {
    bool ok = false;
    double mean = 0, p99 = 0, bright = 0;  // |dL| mean and 99th percentile (0..1), share of pixels brighter by > 0.1
    uint64_t n = 0;
};
// From the GPU's histogram: kResolveBins bins of |dL| (bin = floor(|dL| * bins)), then the brighter count, the total.
inline ResolveDiff resolve_diff_of(const uint32_t* hist, uint32_t brighter, uint32_t total) {
    ResolveDiff d;
    uint64_t n = 0;
    double sum = 0;
    for (int i = 0; i < kResolveBins; ++i) {
        n += hist[i];
        sum += (i + 0.5) / kResolveBins * hist[i];
    }
    if (!n || n != total) return d;
    d.ok = true;
    d.n = n;
    d.mean = sum / static_cast<double>(n);
    const uint64_t want = static_cast<uint64_t>(std::ceil(0.99 * static_cast<double>(n)));
    uint64_t c = 0;
    for (int i = 0; i < kResolveBins; ++i) {
        c += hist[i];
        if (c >= want) {
            d.p99 = (i + 1.0) / kResolveBins;
            break;
        }
    }
    d.bright = static_cast<double>(brighter) / static_cast<double>(n);
    return d;
}
// The CPU reference (8-bit lumas, w x h each), through the same histogram.
inline ResolveDiff resolve_diff_ref(const std::vector<uint8_t>& before, const std::vector<uint8_t>& now,
                                    const std::vector<uint8_t>& after) {
    std::vector<uint32_t> hist(kResolveBins, 0);
    uint32_t brighter = 0, total = 0;
    const size_t n = (std::min)({before.size(), now.size(), after.size()});
    for (size_t i = 0; i < n; ++i) {
        const float d = now[i] / 255.0f - 0.5f * (before[i] / 255.0f + after[i] / 255.0f);
        const int b = (std::min)(kResolveBins - 1, static_cast<int>(std::fabs(d) * kResolveBins));
        ++hist[static_cast<size_t>(b)];
        brighter += d > kResolveBright ? 1u : 0u;
        ++total;
    }
    return resolve_diff_of(hist.data(), brighter, total);
}
// Stands apart from the ordinary frames: its mean over three times theirs (plus a step) and its share of brighter pixels
// over three times their largest (plus 0.1%).
inline bool resolve_stands_apart(const ResolveDiff& d, const std::vector<ResolveDiff>& ordinary) {
    if (!d.ok || ordinary.empty()) return false;
    std::vector<double> means;
    double bright = 0;
    for (const ResolveDiff& o : ordinary) {
        means.push_back(o.mean);
        bright = (std::max)(bright, o.bright);
    }
    std::sort(means.begin(), means.end());
    const double m = means[means.size() / 2];
    return d.mean > 3.0 * m + 1.0 / 255 && d.bright > 3.0 * bright + 0.001;
}
// The ordinary frames around `frame`: neither watched nor next to a watched one, the nearest kResolveOrdinary measured.
inline std::vector<uint64_t> resolve_ordinary_around(uint64_t frame, const std::vector<uint64_t>& measured,
                                                     const std::vector<uint64_t>& watched) {
    std::vector<uint64_t> c;
    for (uint64_t f : measured) {
        bool adjacent = false;
        for (uint64_t w : watched) adjacent = adjacent || (f + 1 >= w && f <= w + 1);
        if (!adjacent) c.push_back(f);
    }
    std::sort(c.begin(), c.end(), [&](uint64_t a, uint64_t b) {
        const uint64_t da = a > frame ? a - frame : frame - a, db = b > frame ? b - frame : frame - b;
        return da != db ? da < db : a < b;
    });
    if (c.size() > static_cast<size_t>(kResolveOrdinary)) c.resize(kResolveOrdinary);
    return c;
}
inline std::string resolve_diff_line(uint64_t frame, int eye, uint32_t by, const ResolveDiff& d,
                                     const std::vector<ResolveDiff>& ordinary, unsigned session) {
    std::vector<double> m, p, b;
    for (const ResolveDiff& o : ordinary) m.push_back(o.mean), p.push_back(o.p99), b.push_back(o.bright);
    const auto med = [](std::vector<double> v) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    const auto top = [](const std::vector<double>& v) {
        return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end());
    };
    const bool apart = resolve_stands_apart(d, ordinary);
    return printf_string(
        "ac resolve diff: scene frame %llu eye %d (by %s): its final eye picture against the mean of the frames before "
        "and after, tone-mapped luma: mean |d| %.4f, 99th percentile %.4f, brighter by over %.1f %.3f%% of %llu "
        "pixels; "
        "the %zu ordinary frames around it: mean |d| median %.4f largest %.4f, 99th percentile median %.4f largest "
        "%.4f, brighter median %.3f%% largest %.3f%% -> %s [session %u]",
        static_cast<unsigned long long>(frame), eye, resolve_by_name(by), d.mean, d.p99, kResolveBright,
        100.0 * d.bright, static_cast<unsigned long long>(d.n), ordinary.size(), med(m), top(m), med(p), top(p),
        100.0 * med(b), 100.0 * top(b), apart ? "STANDS APART" : "like the ordinary frames", session);
}

// ---- 0.9.19: the fix (ac_resolve_fix, ini only, default 1) ----
// An eye's scene the game resolves with ResolveSubresource is resolved with the game's own resolve draw as last recorded
// (recon: ac/fence-flicker-resolve). Whether a recording may stand in for this call:
inline constexpr uint64_t kResolveFixMaxAge = 300;        // frames a recording stays trusted (about 4 s at 72 a second)
inline constexpr uint32_t kResolveFixRecordLines = 16;    // "recorded anew" lines a session
inline constexpr uint64_t kResolveFixSummaryEvery = 600;  // the session's line so far (W0's summary period)
enum class ResolveFixWhy : int {
    Done = 0,      // resolved the game's way
    Off,           // the fix off this frame (ac_resolve_fix 0, or the cycle's phase k or l)
    Before,        // no resolve draw recorded yet this session
    Unreplayable,  // the last resolve draw can't be replayed (its reason recorded with it)
    Samples,       // the scene's sample count isn't the recording's
    Source,        // the scene's format isn't the recording's
    Format,        // the call's format isn't the recorded target's
    Size,          // the eye's part isn't the recorded viewport's size
    Stale,         // the recording older than kResolveFixMaxAge frames
    Target,        // the destination can't be drawn into
    View,          // no render target view of the destination in the call's format
    Tools,         // the replay's shader couldn't be made
    Failed,        // the replay's command list failed
    Count
};
inline const char* resolve_fix_why_text(ResolveFixWhy w) {
    switch (w) {
        case ResolveFixWhy::Done:
            return "resolved the game's way";
        case ResolveFixWhy::Off:
            return "the fix off";
        case ResolveFixWhy::Before:
            return "before a resolve draw was seen";
        case ResolveFixWhy::Unreplayable:
            return "the last resolve draw can't be replayed";
        case ResolveFixWhy::Samples:
            return "the recording did not fit: the scene's sample count";
        case ResolveFixWhy::Source:
            return "the recording did not fit: the scene's format";
        case ResolveFixWhy::Format:
            return "the recording did not fit: the target's format";
        case ResolveFixWhy::Size:
            return "the recording did not fit: the eye's size";
        case ResolveFixWhy::Stale:
            return "the recording did not fit: older than 300 frames";
        case ResolveFixWhy::Target:
            return "the destination isn't a render target";
        case ResolveFixWhy::View:
            return "no render target view of the destination";
        case ResolveFixWhy::Tools:
            return "the replay's shader couldn't be made";
        case ResolveFixWhy::Failed:
            return "the replay's command list failed";
        default:
            return "?";
    }
}
// What the recording was made for (formats as DXGI numbers: the pure parts know no Direct3D).
struct ResolveFixRecord {
    bool seen = false, valid = false;  // a resolve draw recorded this session; replayable
    uint64_t frame = UINT64_MAX;
    int eye = -1;
    uint32_t samples = 0, sceneFormat = 0, targetFormat = 0, w = 0, h = 0;
};
// The game's ResolveSubresource of an eye's scene this frame.
struct ResolveFixCall {
    uint64_t frame = 0;
    uint32_t samples = 0, sceneFormat = 0, format = 0, w = 0, h = 0;
    bool target = true;  // the destination binds as a render target
};
inline ResolveFixWhy resolve_fix_plan(bool on, const ResolveFixRecord& r, const ResolveFixCall& c) {
    if (!on) return ResolveFixWhy::Off;
    if (!r.seen) return ResolveFixWhy::Before;
    if (!r.valid) return ResolveFixWhy::Unreplayable;
    if (r.samples != c.samples) return ResolveFixWhy::Samples;
    if (r.sceneFormat != c.sceneFormat) return ResolveFixWhy::Source;
    if (r.targetFormat != c.format) return ResolveFixWhy::Format;
    if (r.w != c.w || r.h != c.h) return ResolveFixWhy::Size;
    if (r.frame == UINT64_MAX || c.frame > r.frame + kResolveFixMaxAge) return ResolveFixWhy::Stale;
    if (!c.target) return ResolveFixWhy::Target;
    return ResolveFixWhy::Done;
}

// What a recording was made for: a change is said ("recorded anew").
struct ResolveFixKey {
    uint64_t ps = 0;  // its pixel shader's hash (else its address)
    uint32_t samples = 0, sceneFormat = 0, targetFormat = 0, w = 0, h = 0;
    int slot = -1;
    bool valid = false;
    bool operator==(const ResolveFixKey& o) const {
        return ps == o.ps && samples == o.samples && sceneFormat == o.sceneFormat && targetFormat == o.targetFormat &&
               w == o.w && h == o.h && slot == o.slot && valid == o.valid;
    }
    bool operator!=(const ResolveFixKey& o) const { return !(*this == o); }
};

// The session's counts (eye-frames: an eye whose post started that frame).
struct ResolveFixCounts {
    uint64_t eyeFrames = 0, rs = 0, both = 0;
    uint64_t why[static_cast<int>(ResolveFixWhy::Count)] = {};  // [Done]: resolved the game's way
    uint64_t focusFollowed = 0;                                 // W4 replayed the focus picture from the game's resolve
    uint64_t focusBox = 0;  // ... from its box (the recorded shader has no pixel-position twin)
    uint64_t focusW3 = 0;   // W4 off: W3's transfer
    uint64_t focusNot = 0;  // W4 on but it didn't replay that eye-frame
    uint64_t upFocus = 0;   // the upscaler's focus input replayed from the recording
    uint64_t records = 0, recordsBad = 0;
    std::string focusNotWhy;  // the first
    uint64_t plain() const {
        uint64_t n = 0;
        for (int i = 1; i < static_cast<int>(ResolveFixWhy::Count); ++i) n += why[i];
        return n;
    }
};
inline std::string resolve_fix_line(const ResolveFixCounts& c, unsigned session, bool final) {
    const auto n = [&](ResolveFixWhy w) { return static_cast<unsigned long long>(c.why[static_cast<int>(w)]); };
    const unsigned long long fit = n(ResolveFixWhy::Samples) + n(ResolveFixWhy::Source) + n(ResolveFixWhy::Format) +
                                   n(ResolveFixWhy::Size) + n(ResolveFixWhy::Stale);
    const unsigned long long other =
        n(ResolveFixWhy::Target) + n(ResolveFixWhy::View) + n(ResolveFixWhy::Tools) + n(ResolveFixWhy::Failed);
    const unsigned long long notFollowed = static_cast<unsigned long long>(c.focusBox + c.focusW3 + c.focusNot);
    return printf_string(
        "ac resolve fix: session %u: eye-frames %llu; by ResolveSubresource %llu (both eyes %llu); resolved the game's "
        "way %llu; left as the plain average %llu (before a resolve draw was seen %llu, the recording did not fit %llu "
        "[samples %llu, scene format %llu, target format %llu, size %llu, older than %llu frames %llu], not replayable "
        "%llu, the fix off %llu, the replay not made %llu); the focus picture followed in %llu of them (W4's replay) / "
        "not in %llu (W4's box: the recorded shader has no pixel-position twin %llu; W3's transfer, W4's replay off "
        "%llu; W4's replay missing %llu%s); the upscaler's focus input from the recording %llu; the resolve draw "
        "recorded in %llu "
        "eye-frames (not replayable %llu) [%s]",
        session, static_cast<unsigned long long>(c.eyeFrames), static_cast<unsigned long long>(c.rs),
        static_cast<unsigned long long>(c.both), n(ResolveFixWhy::Done), static_cast<unsigned long long>(c.plain()),
        n(ResolveFixWhy::Before), fit, n(ResolveFixWhy::Samples), n(ResolveFixWhy::Source), n(ResolveFixWhy::Format),
        n(ResolveFixWhy::Size), static_cast<unsigned long long>(kResolveFixMaxAge), n(ResolveFixWhy::Stale),
        n(ResolveFixWhy::Unreplayable), n(ResolveFixWhy::Off), other, static_cast<unsigned long long>(c.focusFollowed),
        notFollowed, static_cast<unsigned long long>(c.focusBox), static_cast<unsigned long long>(c.focusW3),
        static_cast<unsigned long long>(c.focusNot),
        c.focusNotWhy.empty() ? "" : (": the first " + c.focusNotWhy).c_str(),
        static_cast<unsigned long long>(c.upFocus), static_cast<unsigned long long>(c.records),
        static_cast<unsigned long long>(c.recordsBad), final ? "final" : "so far");
}

// ---- The trial's phases (ac_qvfr_ab's j, k and l) ----
struct ResolveTrialCounts {
    uint64_t frames = 0;   // eye-frames in the phase with the eye's scene drawn
    uint64_t rs = 0;       // of them resolved by ResolveSubresource
    uint64_t handled = 0;  // j: RS done with the game's resolve draw; k: resolve draws replaced by the box average;
                           // l: RS left as the plain average
    uint64_t failed = 0;   // ... couldn't be (the reason in the phase's line)
    uint64_t focusFollowed = 0;  // the focus picture by W4's replay that frame (j: the game's resolve; k: the box)
    std::string why;             // the first failure's reason
};
inline std::string resolve_trial_line(char phase, const ResolveTrialCounts& c, unsigned session, bool final) {
    const char* what = phase == 'j'   ? "the eye resolved the game's usual way in frames it called ResolveSubresource"
                       : phase == 'l' ? "the resolve fix off: those frames the plain average, as before 0.9.19"
                                      : "every frame's eye resolve replaced by the box average (the control)";
    return printf_string(
        "ac resolve trial: phase %c (%s): eye-frames %llu, by ResolveSubresource %llu, %s %llu, not %llu%s, the focus "
        "picture by W4's replay in %llu [session %u, %s]",
        phase, what, static_cast<unsigned long long>(c.frames), static_cast<unsigned long long>(c.rs),
        phase == 'j'   ? "resolved by the game's resolve pixel shader"
        : phase == 'l' ? "left as the plain average"
                       : "replaced by the box average",
        static_cast<unsigned long long>(c.handled), static_cast<unsigned long long>(c.failed),
        c.why.empty() ? "" : (" (the first: " + c.why + ")").c_str(), static_cast<unsigned long long>(c.focusFollowed),
        session, final ? "final" : "so far");
}

// ---- The gate: the watched frames stand apart from the ordinary ones (the lead holds) ----
inline std::string resolve_gate_line(size_t watched, size_t measured, size_t apart, unsigned session, bool& pass) {
    pass = measured > 0 && 2 * apart >= measured;
    return printf_string("ac gate resolve-diff: session=%u watched=%zu measured=%zu standing_apart=%zu -> %s", session,
                         watched, measured, apart,
                         pass       ? "PASS (the frames not resolved by the resolve draw flash: the lead holds)"
                         : measured ? "CHECK (they look like the ordinary frames: the lead does not hold for them)"
                                    : "CHECK (no watched frame measured)");
}
// Its control: ordinary frames judged by the same rule against their own neighbours must not stand apart.
inline std::string resolve_gate_control_line(size_t judged, size_t apart, unsigned session, bool& failsAsItMust) {
    failsAsItMust = judged > 0 && 2 * apart < judged;
    return printf_string("ac gate resolve-diff control: session=%u ordinary_judged=%zu standing_apart=%zu -> %s",
                         session, judged, apart,
                         failsAsItMust ? "FAIL as it must (ordinary frames don't stand apart)"
                         : judged      ? "CHECK (ordinary frames stand apart too: the measure can't tell)"
                                       : "CHECK (no ordinary frame judged)");
}

}  // namespace acmod
