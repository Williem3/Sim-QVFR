// ACC's API route: the api_focus_test_* entry points the offline tests use.

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <vector>
#include <cstdint>

#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/mvr_draw.h"
#include "games/acc/api_focus/picture_probe.h"
#include "games/acc/api_focus/rt_cpu_logs.h"
#include "games/acc/api_focus/rt_exact.h"
#include "games/acc/api_focus/shader_diag.h"

namespace acc {

ApiFocusTestMap lastTestMap;

const ApiFocusTestMap& api_focus_test_last_map() { return lastTestMap; }

bool api_focus_test_map_float2(const ApiFocusTestGeometry& g, float x, float y, float& ox, float& oy) {
    std::lock_guard guard(mutex);
    // The geometry set for one build of the map outside the cut (as a per-eye redraw after the eye's DLSS sees it),
    // the run's own restored after.
    const ValueMap savedMap = valueMap;
    const EyeGeometry savedGeom[2] = {preGeometry[0], preGeometry[1]};
    const float savedBuffer[2] = {eyeBuffer[0], eyeBuffer[1]};
    const int savedW = focusW, savedH = focusH, savedMapEye = mapEye;
    const bool savedCut = cutPhase, savedRoom = roomPhase;
    const double savedScale = roomScale;
    const UINT savedHzb[2] = {hzbSize[0], hzbSize[1]}, savedFog[2] = {fogGrid[0], fogGrid[1]};
    preGeometry[0].post = preGeometry[1].post = !g.cut;
    const EyeFocus savedEyes[2] = {eyes[0], eyes[1]};
    eyes[0].eyeSize[0] = eyes[1].eyeSize[0] = static_cast<float>(g.eyeW);
    eyes[0].eyeSize[1] = eyes[1].eyeSize[1] = static_cast<float>(g.eyeH);
    eyes[1].eyeRectMin[0] = static_cast<float>(g.eyeX1);
    eyes[0].now.a = 1;
    preGeometry[0].size[0] = preGeometry[1].size[0] = static_cast<float>(g.eyeW);
    preGeometry[0].size[1] = preGeometry[1].size[1] = static_cast<float>(g.eyeH);
    preGeometry[1].rectMin[0] = static_cast<float>(g.eyeX1);
    eyeBuffer[0] = static_cast<float>(g.bufferW);
    eyeBuffer[1] = static_cast<float>(g.bufferH);
    focusW = g.focusW;
    focusH = g.focusH;
    mapEye = -1;
    cutPhase = g.cut;
    roomPhase = false;
    roomScale = 1;
    hzbSize[0] = hzbSize[1] = 0;
    fogGrid[0] = fogGrid[1] = 0;
    valueMap = ValueMap{};
    build_value_map();
    bool mapped = false;
    if (g.cut) {  // as focus_cb's cut branches: the targets' own pair kept, the eye's mapped as a pair
        const int cls = pair_class(x, y);
        double mx, my;
        if (cls == 1) {
            ox = x;
            oy = y;
            mapped = true;
        } else if (cls == 2 && eye_pair_map(x, y, mx, my)) {
            set_like(x, mx, ox);
            set_like(y, my, oy);
            mapped = true;
        }
    } else {
        mapped = map_round_pair(x, y, ox, oy);
    }
    if (!mapped) {
        double mx, my;
        const bool hx = map_value(valueMap.entries, x, mx, 2e-6), hy = map_value(valueMap.entries, y, my, 2e-6);
        ox = hx ? static_cast<float>(mx) : x;
        oy = hy ? static_cast<float>(my) : y;
        mapped = hx && hy;
    }
    lastTestMap.entries = valueMap.entries;
    lastTestMap.pixels = valueMap.pixels;
    lastTestMap.ambiguous = valueMap.ambiguous;
    valueMap = savedMap;
    eyes[0] = savedEyes[0];
    eyes[1] = savedEyes[1];
    preGeometry[0] = savedGeom[0];
    preGeometry[1] = savedGeom[1];
    eyeBuffer[0] = savedBuffer[0];
    eyeBuffer[1] = savedBuffer[1];
    focusW = savedW;
    focusH = savedH;
    mapEye = savedMapEye;
    cutPhase = savedCut;
    roomPhase = savedRoom;
    roomScale = savedScale;
    hzbSize[0] = savedHzb[0];
    hzbSize[1] = savedHzb[1];
    fogGrid[0] = savedFog[0];
    fogGrid[1] = savedFog[1];
    return mapped;
}

// The scan with and without the prefilter on random buffers made from this geometry's value map
// (api_focus_test_scan_check; [experiment] acc_rt_scan_prefilter)
bool api_focus_test_scan_check(const ApiFocusTestGeometry& g, unsigned seed, int buffers, ApiFocusScanCheck& out,
                               int layouts) {
    std::lock_guard guard(mutex);
    const ValueMap savedMap = valueMap;
    const EyeGeometry savedGeom[2] = {preGeometry[0], preGeometry[1]};
    const float savedBuffer[2] = {eyeBuffer[0], eyeBuffer[1]};
    const int savedW = focusW, savedH = focusH, savedMapEye = mapEye;
    const bool savedCut = cutPhase, savedRoom = roomPhase, savedReads = cutReadsLastOutput;
    const double savedScale = roomScale;
    const UINT savedHzb[2] = {hzbSize[0], hzbSize[1]}, savedFog[2] = {fogGrid[0], fogGrid[1]};
    const EyeFocus savedEyes[2] = {eyes[0], eyes[1]};
    const bool savedUv = fixCutUv.load();
    // The geometry as api_focus_test_map_float2 sets it, with an HZB, a fog grid, the projection's x scale and each
    // eye's gaze remap (more of the map's values, and the screen rules' remap), so every set of the map is filled
    preGeometry[0].post = preGeometry[1].post = !g.cut;
    for (int e = 0; e < 2; ++e) {
        eyes[e].eyeSize[0] = static_cast<float>(g.eyeW);
        eyes[e].eyeSize[1] = static_cast<float>(g.eyeH);
        eyes[e].proj[0] = 0.8371f;
        eyes[e].now.a = e == 0 ? 2.37 : 2.41;
        eyes[e].now.b = e == 0 ? 0.113 : -0.087;
        eyes[e].now.c = e == 0 ? 2.02 : 1.98;
        eyes[e].now.d = e == 0 ? -0.051 : 0.044;
    }
    eyes[1].eyeRectMin[0] = static_cast<float>(g.eyeX1);
    // acc_cut_uv_rewrite on (its default), the eyes valid at their places: the cut's eye rectangles (cut_edge_rect) are
    // found in the scan, which tests them outside the prefilter
    fixCutUv = true;
    for (int e = 0; e < 2; ++e) {
        eyes[e].valid = true;
        eyes[e].eyeRectMin[1] = 0;
    }
    eyes[0].eyeRectMin[0] = 0;
    preGeometry[0].size[0] = preGeometry[1].size[0] = static_cast<float>(g.eyeW);
    preGeometry[0].size[1] = preGeometry[1].size[1] = static_cast<float>(g.eyeH);
    preGeometry[1].rectMin[0] = static_cast<float>(g.eyeX1);
    eyeBuffer[0] = static_cast<float>(g.bufferW);
    eyeBuffer[1] = static_cast<float>(g.bufferH);
    focusW = g.focusW;
    focusH = g.focusH;
    mapEye = -1;
    cutPhase = g.cut;
    roomPhase = false;
    roomScale = 1;
    hzbSize[0] = static_cast<UINT>((g.bufferW / 2 + 15) / 16 * 16);
    hzbSize[1] = static_cast<UINT>((g.bufferH / 2 + 15) / 16 * 16);
    fogGrid[0] = static_cast<UINT>((g.eyeW + 15) / 16);
    fogGrid[1] = static_cast<UINT>((g.eyeH + 15) / 16);
    valueMap = ValueMap{};
    build_value_map();
    build_scan_filter(valueMap);  // (outside the timing)
    const ValueMap& vm = valueMap;

    // A buffer's floats: the map's values exact and at its tolerances' edges, its pairs side by side, screen-to-UV rules,
    // round values, pixel counts as integers' bits, specials, and ordinary floats over many magnitudes
    uint64_t rng = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(seed) * 0xD1B54A32D192ED03ull);
    const auto next = [&rng]() {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return rng * 2685821657736338717ull;
    };
    const auto uni = [&]() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); };
    const auto pick = [&](size_t n) { return static_cast<size_t>(next() % (n ? n : 1)); };
    const auto sign = [&](double v) { return (next() & 7) == 0 ? -v : v; };
    const auto bits_float = [](uint32_t u) {
        float f;
        std::memcpy(&f, &u, 4);
        return f;
    };
    const double edges[] = {0.5e-6, 1e-6, 1.5e-6, 1.9e-6, 1.99e-6, 2e-6, 2.01e-6, 2.1e-6, 3e-6, 5e-6, 9.9e-6, 1e-5, 2e-5};
    const auto beside = [&](double v) {
        const double k = edges[pick(std::size(edges))] * ((next() & 1) ? 1 : -1);
        float f = static_cast<float>(v * (1 + k));
        const int steps = static_cast<int>(pick(5)) - 2;  // and a few floats beside
        for (int s = 0; s < std::abs(steps); ++s)
            f = std::nextafter(f, steps > 0 ? std::numeric_limits<float>::infinity() : 0.0f);
        return f;
    };
    const auto ordinary = [&](bool plain) {
        const int kind = static_cast<int>(pick(plain ? 6 : 4));
        if (kind == 0)  // magnitudes from 1e-6 to 1e6
            return static_cast<float>(sign(std::pow(10.0, uni() * 12 - 6)));
        if (kind == 1) {  // round values (weights, flags)
            const float round[] = {0, 1, 2, 0.5f, 0.25f, 0.125f, 3, 4, 8, 16, -1, 1e-4f, 1000, 0.1f};
            return round[pick(std::size(round))];
        }
        if (kind == 2)  // colours, UVs
            return static_cast<float>(uni());
        if (kind == 3) {  // specials
            const float sp[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                                -std::numeric_limits<float>::infinity(), -0.0f, std::numeric_limits<float>::denorm_min(),
                                std::numeric_limits<float>::max(), std::numeric_limits<float>::min(), bits_float(15),
                                bits_float(16), bits_float(65536), bits_float(65537)};
            return sp[pick(std::size(sp))];
        }
        return static_cast<float>(sign(uni() * 2000 - 1000));  // positions
    };
    const auto fill = [&](std::vector<float>& f, bool plain) {
        for (size_t i = 0; i < f.size(); ++i) {
            const int r = static_cast<int>(pick(100));
            const bool two = i + 1 < f.size();
            if (plain ? r < 97 : r < 25) {
                f[i] = ordinary(plain);
            } else if (r < 45 && !vm.entries.empty()) {  // the map's values: exact, or beside
                const double v = vm.entries[pick(vm.entries.size())].first;
                f[i] = (next() & 1) ? static_cast<float>(sign(v)) : beside(sign(v));
            } else if (r < 52 && !vm.pixels.empty()) {  // pixel counts: as floats or as integers' bits
                const double v = vm.pixels[pick(vm.pixels.size())].first;
                const uint32_t n = static_cast<uint32_t>(std::lround(v)) + static_cast<uint32_t>(pick(3)) - 1;
                f[i] = (next() & 1) ? static_cast<float>(v) : bits_float(n);
            } else if (r < 60 && two && !vm.pairs.empty()) {  // the round pairs (extent / 64)
                const ValueMap::Pair& p = vm.pairs[pick(vm.pairs.size())];
                f[i] = (next() & 3) ? static_cast<float>(p.eye[0]) : beside(p.eye[0]);
                f[i + 1] = (next() & 3) ? static_cast<float>(p.eye[1]) : beside(p.eye[1]);
                ++i;
            } else if (r < 70 && two && !vm.eyePairMaps.empty()) {  // the eye's float2s
                const auto& e = vm.eyePairMaps[pick(vm.eyePairMaps.size())];
                f[i] = (next() & 3) ? static_cast<float>(e[0]) : beside(e[0]);
                f[i + 1] = (next() & 3) ? static_cast<float>(e[1]) : beside(e[1]);
                ++i;
            } else if (r < 76 && two && (!vm.bufferPairs.empty() || !vm.eyePairs.empty())) {  // the cut's pairs
                const auto& v = vm.bufferPairs.empty() || (!vm.eyePairs.empty() && (next() & 1)) ? vm.eyePairs : vm.bufferPairs;
                const auto& e = v[pick(v.size())];
                f[i] = static_cast<float>(e[0]);
                f[i + 1] = (next() & 3) ? static_cast<float>(e[1]) : static_cast<float>(uni());
                ++i;
            } else if (r < 80 && !vm.buffers.empty()) {  // the targets' own values
                f[i] = static_cast<float>(vm.buffers[pick(vm.buffers.size())]);
            } else if (r < 88 && i + 3 < f.size()) {  // screen-to-UV rules: the eye's own (W/2BW, H/2BH) or another
                const double sx = (next() & 1) ? g.eyeW / (2.0 * g.bufferW) : uni() * 8;
                const double sy = (next() & 1) ? g.eyeH / (2.0 * g.bufferH) : uni() * 8;
                f[i] = static_cast<float>(sx);
                f[i + 1] = static_cast<float>(-sy);
                f[i + 2] = (next() & 7) ? static_cast<float>(sx) : beside(sx);
                f[i + 3] = static_cast<float>(sy);
                i += 3;
            } else if (r < 92 && i + 1 < f.size() && g.bufferW > 0) {  // the right eye's UV offset (the cut)
                f[i] = static_cast<float>(static_cast<double>(g.eyeX1) / g.bufferW);
                f[i + 1] = 0;
                ++i;
            } else if (r < 96 && g.cut && (i & 1) == 0 && i + 3 < f.size()) {  // an eye's rectangle (acc_cut_uv_rewrite)
                const int e = static_cast<int>(pick(2)), k = static_cast<int>(pick(4));
                const bool norm = (next() & 1) != 0;
                const double x0 = e ? g.eyeX1 : 0, sx = norm ? g.bufferW / static_cast<double>(1 << k) : 1.0,
                             sy = norm ? g.bufferH / static_cast<double>(1 << k) : 1.0;
                const auto d = [&]() { return (next() & 1) ? (uni() * 6 - 3) : 0.5 * static_cast<double>(pick(3)); };
                f[i] = static_cast<float>((halved(x0, k) + d()) / sx);
                f[i + 1] = static_cast<float>(d() / sy);
                f[i + 2] = static_cast<float>((halved(x0, k) + halved(g.eyeW, k) + d()) / sx);
                f[i + 3] = static_cast<float>((halved(g.eyeH, k) + d()) / sy);
                i += 3;
            } else {
                f[i] = ordinary(false);
            }
        }
    };
    struct One {
        std::vector<float> out;
        std::vector<uint32_t> screens;
        ScanCounts counts;
        int changed = 0;
    };
    const auto run = [&](const std::vector<float>& src, int eye, int toClipAt, int fromSvAt, int rectAt, bool prefilter,
                         One& r, double& ms) {
        r.out = src;
        r.screens.clear();
        r.counts = ScanCounts{};
        const double t0 = qpc_ms();
        r.changed = scan_floats(src, r.out, eye, toClipAt, fromSvAt, rectAt, r.screens, r.counts, prefilter);
        ms += qpc_ms() - t0;
    };
    const auto same = [](const One& a, const One& b) {
        return a.changed == b.changed && a.screens == b.screens && a.out.size() == b.out.size() &&
               std::memcmp(a.out.data(), b.out.data(), a.out.size() * 4) == 0 &&
               a.counts.screenRules == b.counts.screenRules && a.counts.cutRulesKept == b.counts.cutRulesKept &&
               a.counts.cutBufferKept == b.counts.cutBufferKept && a.counts.cutPairsMapped == b.counts.cutPairsMapped &&
               a.counts.roundPairsMapped == b.counts.roundPairsMapped && a.counts.cutUvRects == b.counts.cutUvRects;
    };
    out = ApiFocusScanCheck{};
    std::vector<float> src;
    One a, b;  // a: the old scan, b: the prefiltered one
    for (int n = 0; n < buffers; ++n) {
        src.assign(4 * (1 + pick(128)), 0.0f);
        fill(src, false);
        const int at = static_cast<int>(pick(src.size()));
        const int box = static_cast<int>(pick(8));  // now and then a draw's box matrices in it
        const int toClipAt = box == 1 && (at & ~3) + 16 <= static_cast<int>(src.size()) ? at & ~3 : -1;
        const int fromSvAt = box == 2 && (at & ~3) + 16 <= static_cast<int>(src.size()) ? at & ~3 : -1;
        const int rectAt = box == 3 && at + 6 <= static_cast<int>(src.size()) ? at : -1;
        for (const int eye : {0, 1, -1})
            for (const bool reads : {false, true}) {
                if (reads && !g.cut)
                    continue;
                cutReadsLastOutput = reads;
                double unused = 0;
                run(src, eye, toClipAt, fromSvAt, rectAt, false, a, unused);
                run(src, eye, toClipAt, fromSvAt, rectAt, true, b, unused);
                ++out.buffers;
                out.floats += src.size();
                out.changed += static_cast<uint64_t>(a.changed);
                out.tested += b.counts.tested;
                out.cutUvRects += a.counts.cutUvRects;
                if (!same(a, b)) {
                    ++out.mismatches;
                    if (out.first.empty()) {
                        size_t k = 0;
                        while (k < src.size() && std::memcmp(&a.out[k], &b.out[k], 4) == 0)
                            ++k;
                        char line[256];
                        std::snprintf(line, sizeof(line), "buffer %d eye %d reads %d: %d vs %d changed; first float apart [%zu] "
                                      "%.9g -> %.9g (old) / %.9g (prefilter)", n, eye, reads ? 1 : 0, a.changed, b.changed, k,
                                      k < src.size() ? src[k] : 0.0f, k < src.size() ? a.out[k] : 0.0f,
                                      k < src.size() ? b.out[k] : 0.0f);
                        out.first = line;
                    }
                }
            }
    }
    // Plain buffers (most of a frame's full scans: a car's buffer, ordinary floats with a few of the map's), checked the
    // same way and timed: each mode first half of the time
    cutReadsLastOutput = false;
    for (int n = 0; n < buffers; ++n) {
        src.assign(4 * (8 + pick(120)), 0.0f);
        fill(src, true);
        for (const int eye : {0, 1}) {
            const bool onFirst = ((n + eye) & 1) != 0;
            run(src, eye, -1, -1, -1, onFirst, onFirst ? b : a, onFirst ? out.plainMsOn : out.plainMsOff);
            run(src, eye, -1, -1, -1, !onFirst, onFirst ? a : b, onFirst ? out.plainMsOff : out.plainMsOn);
            out.plainFloats += src.size();
            out.plainTested += b.counts.tested;
            out.plainChanged += static_cast<uint64_t>(a.changed);
            if (!same(a, b)) {
                ++out.mismatches;
                if (out.first.empty())
                    out.first = "a plain buffer";
            }
        }
    }
    // [experiment] acc_rt_layout_ops: buffers scanned frame after frame from their layout entry against the full scan.
    // Each a layout of the map's values at fixed floats (the camera's, the eye's: as fill makes them) and floats that
    // change every frame (a car's transform: ordinary values, now and then one of the map's, so a step starts or ends
    // there); the gaze remap moved each frame (the screen rules made again). Now and then the layout itself moves
    // (its contents shifted by a few floats, or the buffer refilled whole: another layout in the same buffer), which
    // the entry must give up on (more than a quarter changed) or follow (fewer).
    for (int n = 0; n < layouts; ++n) {
        src.assign(4 * (2 + pick(96)), 0.0f);
        fill(src, false);
        std::vector<uint8_t> moving(src.size(), 0);
        const size_t share = 1 + pick(10);  // 1 in 2 to 1 in 11 of the float4s change (a matrix's rows)
        for (size_t i = 0; i < src.size(); i += 4)
            if (pick(share + 1) == 0)
                for (size_t k = i; k < i + 4; ++k)
                    moving[k] = 1;
        const int at = static_cast<int>(pick(src.size()));
        const int box = static_cast<int>(pick(8));
        const int toClipAt = box == 1 && (at & ~3) + 16 <= static_cast<int>(src.size()) ? at & ~3 : -1;
        const int rectAt = box == 3 && at + 6 <= static_cast<int>(src.size()) ? at : -1;
        const int eye = static_cast<int>(pick(3)) - 1;  // -1, 0, 1
        cutReadsLastOutput = g.cut && (next() & 1) != 0;
        LayoutScan L, L4, L5;  // (L4, L5: a hit timed round 4's way and round 5's, acc_rt_layout_fast)
        LayoutScan L6;         // (acccpu3: the live stage, scan_stage, as focus_cb_fast calls it)
        std::vector<float> o6;
        bool have = false, have4 = false, have5 = false;
        for (int fr = 0; fr < 24; ++fr) {
            if (fr > 0) {
                // (every 4th layout refilled whole at frame 12: after hits, the entry asked first gives up; the live
                // code must then scan src, not what its scratch held)
                const unsigned r = fr == 12 && n % 4 == 0 ? 0u : static_cast<unsigned>(pick(40));
                if (r == 0) {  // the buffer refilled whole
                    fill(src, false);
                } else if (r == 1) {  // its contents shifted by a few floats
                    const size_t by = 1 + pick(3);
                    std::vector<float> was = src;
                    for (size_t i = 0; i < src.size(); ++i)
                        src[i] = was[(i + by) % src.size()];
                } else {
                    for (size_t i = 0; i < src.size(); ++i)
                        if (moving[i]) {
                            const unsigned c = static_cast<unsigned>(pick(16));
                            if (c < 11)
                                src[i] = ordinary(false);
                            else if (c < 14 && !vm.entries.empty())
                                src[i] = static_cast<float>(vm.entries[pick(vm.entries.size())].first);
                            else if (c == 14 && i + 1 < src.size() && !vm.pairs.empty()) {
                                const ValueMap::Pair& p = vm.pairs[pick(vm.pairs.size())];
                                src[i] = static_cast<float>(p.eye[0]);
                                src[i + 1] = static_cast<float>(p.eye[1]);
                            }  // (else: unchanged this frame)
                        }
                }
                for (int e = 0; e < 2; ++e) {  // the gaze moves
                    eyes[e].now.b += (uni() - 0.5) * 0.01;
                    eyes[e].now.d += (uni() - 0.5) * 0.01;
                }
            }
            // The full scan as the reference
            run(src, eye, toClipAt, -1, rectAt, true, a, out.layoutMsFull);
            ++out.layoutFrames;
            const double l0 = qpc_ms();
            // As focus_cb: from the entry when it fits, else (or when it gives up) the full scan into it
            b.out = src;
            b.screens.clear();
            b.counts = ScanCounts{};
            int changed = -1;
            if (have && layout_fits(L, src.size(), eye, toClipAt, -1, rectAt)) {
                size_t rerun = 0;
                changed = scan_layout(L, src, b.out, eye, toClipAt, -1, rectAt, b.screens, b.counts, (fr & 1) != 0, rerun);
                if (changed >= 0) {
                    ++out.layoutHits;
                    out.layoutRerun += rerun;
                    out.layoutFloats += src.size();
                } else {
                    ++out.layoutFails;
                }
            }
            if (changed < 0) {
                L.steps.resize(src.size());
                b.out = src;
                changed = scan_floats(src, b.out, eye, toClipAt, -1, rectAt, b.screens, b.counts, true, L.steps.data());
                layout_keep(L, src, b.out, b.screens, changed, eye, toClipAt, -1, rectAt);
                have = true;
            }
            out.layoutMsLayout += qpc_ms() - l0;
            {  // acc_rt_layout_fast: round 4's hit (the key's hash, the scratch copy, the word-by-word compare) and round 5's
                ScanCounts c4, c5;
                std::vector<float> o4, o5;
                std::vector<uint32_t> s4, s5;
                size_t rr = 0;
                int ch4 = -1, ch5 = -1;
                if (have4 && layout_fits(L4, src.size(), eye, toClipAt, -1, rectAt)) {
                    const double t0 = qpc_ms();
                    volatile uint64_t key = hash_words(src.data(), src.size() * 4, valueMap.stamp);
                    (void)key;
                    o4.assign(src.begin(), src.end());
                    ch4 = scan_layout(L4, src, o4, eye, toClipAt, -1, rectAt, s4, c4, true, rr, false);
                    if (ch4 >= 0)
                        out.layoutHitMsRound4 += qpc_ms() - t0;
                }
                if (ch4 < 0) {
                    L4.steps.resize(src.size());
                    o4 = src;
                    ch4 = scan_floats(src, o4, eye, toClipAt, -1, rectAt, s4, c4, true, L4.steps.data());
                    layout_keep(L4, src, o4, s4, ch4, eye, toClipAt, -1, rectAt);
                    have4 = true;
                }
                if (have5 && layout_fits(L5, src.size(), eye, toClipAt, -1, rectAt)) {
                    const double t0 = qpc_ms();
                    ch5 = scan_layout(L5, src, o5, eye, toClipAt, -1, rectAt, s5, c5, true, rr, true);
                    if (ch5 >= 0) {
                        out.layoutHitMsRound5 += qpc_ms() - t0;
                        ++out.layoutFastHits;
                    }
                }
                if (ch5 < 0) {
                    L5.steps.resize(src.size());
                    o5 = src;
                    ch5 = scan_floats(src, o5, eye, toClipAt, -1, rectAt, s5, c5, true, L5.steps.data());
                    layout_keep(L5, src, o5, s5, ch5, eye, toClipAt, -1, rectAt);
                    have5 = true;
                }
                std::vector<uint32_t> sa5 = a.screens;
                std::sort(sa5.begin(), sa5.end());
                std::sort(s5.begin(), s5.end());
                if (ch5 != a.changed || s5 != sa5 || o5.size() != a.out.size() ||
                    std::memcmp(o5.data(), a.out.data(), o5.size() * 4) != 0) {
                    ++out.layoutFastMismatches;
                    ++out.mismatches;
                    if (out.first.empty())
                        out.first = "layout_fast: layout " + std::to_string(n) + " frame " + std::to_string(fr) +
                                    " differs from the full scan";
                }
            }
            {  // acccpu3: the live scan stage. Asked of the entry first while it answered the last scan, with the scratch
               // then NOT src's copy (as focus_cb_fast leaves it: the last call's output, another buffer's): a stale
               // copy of the same size here, every float off; else src's copy first, as the live code makes it
                const bool first6 = L6.lastHit && layout_fits(L6, src.size(), eye, toClipAt, -1, rectAt);
                if (first6) {
                    o6.resize(src.size());
                    for (size_t i = 0; i < o6.size(); ++i)
                        o6[i] = src[i] * 1.5f + 7.0f;
                } else {
                    o6.assign(src.begin(), src.end());
                }
                ScanCounts c6;
                std::vector<uint32_t> s6;
                const ScanStage st = scan_stage(L6, true, first6, true, src, o6, eye, toClipAt, -1, rectAt, s6, c6, true);
                if (first6)
                    ++(st.fromLayout ? out.stageFirstHits : out.stageFirstFails);
                std::vector<uint32_t> sa6 = a.screens;
                std::sort(sa6.begin(), sa6.end());
                std::sort(s6.begin(), s6.end());
                if (st.changed != a.changed || s6 != sa6 || o6.size() != a.out.size() ||
                    std::memcmp(o6.data(), a.out.data(), o6.size() * 4) != 0) {
                    ++out.stageMismatches;
                    ++out.mismatches;
                    if (out.first.empty())
                        out.first = "scan_stage: layout " + std::to_string(n) + " frame " + std::to_string(fr) +
                                    (first6 ? (st.fromLayout ? " (asked first, held)" : " (asked first, gave up)") : "") +
                                    " differs from the full scan";
                }
            }
            b.changed = changed;
            std::vector<uint32_t> sa = a.screens, sb = b.screens;
            std::sort(sa.begin(), sa.end());
            std::sort(sb.begin(), sb.end());
            if (a.changed != b.changed || sa != sb || a.out.size() != b.out.size() ||
                std::memcmp(a.out.data(), b.out.data(), a.out.size() * 4) != 0) {
                ++out.layoutMismatches;
                ++out.mismatches;
                if (out.first.empty()) {
                    size_t k = 0;
                    while (k < src.size() && std::memcmp(&a.out[k], &b.out[k], 4) == 0)
                        ++k;
                    char line[256];
                    std::snprintf(line, sizeof(line), "layout %d frame %d eye %d: %d vs %d changed, %zu vs %zu screens; "
                                  "first float apart [%zu] %.9g -> %.9g (full) / %.9g (layout)", n, fr, eye, a.changed,
                                  b.changed, sa.size(), sb.size(), k, k < src.size() ? src[k] : 0.0f,
                                  k < src.size() ? a.out[k] : 0.0f, k < src.size() ? b.out[k] : 0.0f);
                    out.first = line;
                }
            }
        }
    }
    out.entries = vm.entries.size();
    out.pairSets = vm.pairs.size() + vm.eyePairMaps.size() + vm.bufferPairs.size() + vm.eyePairs.size();
    out.bufferValues = vm.buffers.size();

    valueMap = savedMap;
    eyes[0] = savedEyes[0];
    eyes[1] = savedEyes[1];
    preGeometry[0] = savedGeom[0];
    preGeometry[1] = savedGeom[1];
    eyeBuffer[0] = savedBuffer[0];
    eyeBuffer[1] = savedBuffer[1];
    focusW = savedW;
    focusH = savedH;
    mapEye = savedMapEye;
    cutPhase = savedCut;
    roomPhase = savedRoom;
    roomScale = savedScale;
    cutReadsLastOutput = savedReads;
    hzbSize[0] = savedHzb[0];
    hzbSize[1] = savedHzb[1];
    fogGrid[0] = savedFog[0];
    fogGrid[1] = savedFog[1];
    fixCutUv = savedUv;
    return out.mismatches == 0;
}

int api_focus_test_cut_floats(const ApiFocusTestGeometry& g, bool uv, int outW_, int outH_, int eye, const float* in, float* out,
                              int n) {
    std::lock_guard guard(mutex);
    const ValueMap savedMap = valueMap;
    const float savedBuffer[2] = {eyeBuffer[0], eyeBuffer[1]}, savedOut[2] = {cutOutput[0], cutOutput[1]};
    const int savedW = focusW, savedH = focusH, savedMapEye = mapEye;
    const bool savedCut = cutPhase, savedRoom = roomPhase, savedUv = fixCutUv.load();
    const double savedScale = roomScale;
    const UINT savedHzb[2] = {hzbSize[0], hzbSize[1]}, savedFog[2] = {fogGrid[0], fogGrid[1]};
    const EyeGeometry savedGeom[2] = {preGeometry[0], preGeometry[1]};
    const EyeFocus savedEyes[2] = {eyes[0], eyes[1]};
    preGeometry[0].post = preGeometry[1].post = false;
    for (int e = 0; e < 2; ++e) {
        eyes[e].valid = true;
        eyes[e].eyeSize[0] = static_cast<float>(g.eyeW);
        eyes[e].eyeSize[1] = static_cast<float>(g.eyeH);
        eyes[e].eyeRectMin[0] = e ? static_cast<float>(g.eyeX1) : 0.0f;
        eyes[e].eyeRectMin[1] = 0;
    }
    eyes[0].now.a = 1;
    eyeBuffer[0] = static_cast<float>(g.bufferW);
    eyeBuffer[1] = static_cast<float>(g.bufferH);
    focusW = g.focusW;
    focusH = g.focusH;
    mapEye = -1;
    cutPhase = true;
    roomPhase = false;
    roomScale = 1;
    hzbSize[0] = hzbSize[1] = 0;
    fogGrid[0] = fogGrid[1] = 0;
    fixCutUv = uv;
    cutOutput[0] = static_cast<float>(outW_);
    cutOutput[1] = static_cast<float>(outH_);
    valueMap = ValueMap{};
    build_value_map();
    int changed = 0;
    std::memcpy(out, in, sizeof(float) * n);
    // as focus_cb's cut branches, in its order: the UV minimum beside its maximum, the targets' pairs kept, the eye's
    // pairs, the right eye's UV transform, then single values
    for (int i = 0; i < n; ++i) {
        if (valueMap.cutUv && (i & 1) == 0 && cut_edge_rect(in, static_cast<size_t>(i), static_cast<size_t>(n), eye, out)) {
            changed += 4;
            i += 3;
            continue;
        }
        if ((i & 1) == 0 && i + 1 < n) {
            const int cls = pair_class(in[i], in[i + 1]);
            double mx, my;
            if (cls == 1) {
                ++i;
                continue;
            }
            if (cls == 2 && eye_pair_map(in[i], in[i + 1], mx, my)) {
                set_like(in[i], mx, out[i]);
                set_like(in[i + 1], my, out[i + 1]);
                changed += 2;
                ++i;
                continue;
            }
        }
        double m;
        if (in[i] != 0 && std::isfinite(in[i]) && map_value(valueMap.entries, in[i], m, 2e-6)) {
            out[i] = static_cast<float>(m);
            ++changed;
        }
    }
    lastTestMap.entries = valueMap.entries;
    lastTestMap.pixels = valueMap.pixels;
    lastTestMap.ambiguous = valueMap.ambiguous;
    valueMap = savedMap;
    eyes[0] = savedEyes[0];
    eyes[1] = savedEyes[1];
    preGeometry[0] = savedGeom[0];
    preGeometry[1] = savedGeom[1];
    eyeBuffer[0] = savedBuffer[0];
    eyeBuffer[1] = savedBuffer[1];
    cutOutput[0] = savedOut[0];
    cutOutput[1] = savedOut[1];
    focusW = savedW;
    focusH = savedH;
    mapEye = savedMapEye;
    cutPhase = savedCut;
    roomPhase = savedRoom;
    roomScale = savedScale;
    hzbSize[0] = savedHzb[0];
    hzbSize[1] = savedHzb[1];
    fogGrid[0] = savedFog[0];
    fogGrid[1] = savedFog[1];
    fixCutUv = savedUv;
    return changed;
}

bool api_focus_test_grid(int e, std::vector<uint32_t>& values, uint32_t (&dims)[6]) {
    hooks::Bypass through;  // our Map below is no game's: our observers (which take `mutex`) stay out of it
    std::lock_guard guard(mutex);
    if (e < 0 || e > 1 || focusGrids[e].empty() || !lastGrid.found)
        return false;
    FocusGrid& fg = focusGrids[e].begin()->second;
    D3D11_BUFFER_DESC bd{};
    fg.buffer->GetDesc(&bd);
    bd.Usage = D3D11_USAGE_STAGING;
    bd.BindFlags = 0;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> staging;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (fg.format != DXGI_FORMAT_R32_UINT || FAILED(device->CreateBuffer(&bd, nullptr, &staging)))
        return false;
    context1->CopyResource(staging.Get(), fg.buffer.Get());
    if (FAILED(context1->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    values.assign(static_cast<const uint32_t*>(m.pData), static_cast<const uint32_t*>(m.pData) + bd.ByteWidth / 4);
    context1->Unmap(staging.Get(), 0);
    const uint32_t d[6] = {lastGrid.focus[0], lastGrid.focus[1], lastGrid.eye[2], lastGrid.focusShift, lastGrid.eye[0],
                           lastGrid.shift};
    std::memcpy(dims, d, sizeof(d));
    return true;
}

void api_focus_test_remake() {
    std::lock_guard guard(mutex);
    outputSizeChanged = true;
    softRemake = false;
}

void api_focus_test_more_gates(unsigned n) {
    std::lock_guard guard(mutex);
    config.gateSamples = gatesTaken + n;
    config.gateFirst = 0;
    config.gateEvery = 1;
}

void api_focus_test_switch(int which) {
    std::lock_guard guard(mutex);
    flip_switch(which);
}

void api_focus_test_dump() {
    std::lock_guard guard(mutex);
    dumpArmed = true;
}

void api_focus_test_set_composed(bool on) {
    std::lock_guard guard(mutex);
    config.composed = on;
}

bool api_focus_test_picture(ID3D11Device* dev, ID3D11DeviceContext* c, ID3D11Texture2D* texture, const ApiFocusPictureRects& rects,
                            double (&luma)[4], double (&black)[4]) {
    std::lock_guard guard(mutex);
    hooks::Bypass through;
    ComPtr<ID3D11Texture2D> tex, staging;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (!picture_target(dev, kProbeCell * settings_trace::kPictureViews, kProbeCell, tex, uav, staging))
        return false;
    PictureRect pr[settings_trace::kPictureViews];
    UINT dx[settings_trace::kPictureViews], dw[settings_trace::kPictureViews], dh[settings_trace::kPictureViews];
    bool valid[settings_trace::kPictureViews] = {};
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        pr[v] = {rects.r[v][0], rects.r[v][1], rects.r[v][2], rects.r[v][3]};
        dx[v] = v * kProbeCell;
        dw[v] = dh[v] = kProbeCell;
        valid[v] = pr[v].w && pr[v].h;
    }
    if (!picture_draw(dev, c, texture, pr, settings_trace::kPictureViews, uav.Get(), dx, nullptr, dw, dh))
        return false;
    c->CopyResource(staging.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    const settings_trace::PictureSample sample = picture_stats_of(m, valid);
    c->Unmap(staging.Get(), 0);
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        luma[v] = sample.luma[v];
        black[v] = sample.black[v];
    }
    return true;
}

// Tests (acc_rt_round4_log_test): round 4's logging path run dry, without a device or a game: the A/B's three phases
// switched as rt_frame_end switches them (rt_ab_switch), each fix's uses counted in its phases, a shader without a twin
// noted, then the 900-frame lines (rt_round4_log) and the self-check (rt_test_check). The log file holds the lines.
void api_focus_test_round4_dry_run() {
    std::lock_guard guard(mutex);
    rtAbMode = 1;
    rtAb = true;
    rtCheck = true;
    rtBufInfoOn = rtMvrPlanOn = rtMvrStickyOn = rtUploadReuseOn = rtRecordLeanOn = true;
    lateTwinsOn = false;  // (its default)
    rtAbClock = rt::AbClock{};
    rtAbClock.phases = 3;
    rtPhasesDone = 0;
    std::memset(rtPhaseUses, 0, sizeof(rtPhaseUses));
    rtTestStaticDone = rtTestFullDone = false;
    rtAbTotals[0] = rtAbTotals[1] = rtAbTotals[2] = RtAbTotals{};
    double t = 1000;
    for (int step = 0; step < 4; ++step) {  // phases 0, 1, 2, then 0 again: every phase ended once
        bool switched = false;
        const int phase = rtAbClock.at(t, switched);
        if (switched) {
            if (step > 0) {  // (the phase just ended: its numbers, made up: OFF 13 ms, per draw 12, ON 11)
                const int ended = (phase + 2) % 3;
                rtPhase.frames = 900;
                rtPhase.wallMs = 900 * 30.0;
                rtPhase.observerMs = 900 * (8.0 - ended);
                rtPhase.cutMs = 900 * 5.0;
            }
            rt_ab_switch(phase);
        }
        rtPhaseNow = phase;
        rt4Now = rt::round4_phase(phase);
        if (step < 3)  // each fix used where its phase runs it (as the hooks count them)
            for (int k = 0; k < 6; ++k)
                if (rt4Now.fixes && (k != 2 || rt4Now.sticky))
                    phase_use(k);
        t += rt::AbClock::kPhaseMs;
    }
    rtCheckInfo.note(true, "dry run");
    rtMultiViewSeen = true;
    rtw.cutBoundDraws = 900 * 1200;  // (on track)
    rtw.infoSlotLooks = rtw.planHits = rtw.stickyKept = rtw.reuses = rtw.recDraws = 900;
    rtw.layoutFails = 90;
    rtw.layoutFailBy[1][2] = 90;
    NoTwinStat& st = noTwinStats[reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000))];
    st.draws = 900 * 108;
    st.prepass = st.draws;
    st.minCount = 36;
    st.maxCount = 2376;
    st.layoutElems = -1;
    rt_round4_log(900);
    rtw = RtWindow{};
}

void api_focus_test_round5_dry_run() {
    std::lock_guard guard(mutex);
    rtAbMode = 3;
    rtAb = true;
    rtCheck = true;
    rtExactOn = true;
    rtClockLeanOn = rtDispatchCutOn = rtUploadTopupOn = rtLayoutFastOn = rtFogKeepOn = rtStateOnceOn = true;
    rtUploadRingOn = false;
    rtAbClock = rt::AbClock{};
    rtAbClock.phases = 3;
    rtAbClock.phaseMs = rt::kRound5PhaseMs;
    rt5PhasesDone = 0;
    std::memset(rt5Uses, 0, sizeof(rt5Uses));
    rtTestStaticDone = rtTestFullDone = false;
    rtAbTotals[0] = rtAbTotals[1] = rtAbTotals[2] = RtAbTotals{};
    double t = 1000;
    for (int step = 0; step < 4; ++step) {  // phases 0, 1, 2, then 0 again: every phase ended once
        bool switched = false;
        const int phase = rtAbClock.at(t, switched);
        if (switched) {
            if (step > 0) {  // (the phase just ended: made up, all cuts OFF 13 ms, rounds 1-4 12, round 5 11)
                const int ended = (phase + 2) % 3;
                rtPhase.frames = 300;
                rtPhase.wallMs = 300 * 25.0;
                rtPhase.observerMs = 300 * (8.0 - ended);
                rtPhase.cutMs = 300 * 5.0;
            }
            rt_ab_switch(phase);
        }
        if (step == 3)
            break;
        rt5PhaseNow = phase;
        const rt::Round5Phase p5 = rt::round5_phase(phase);
        rtCutsNow = p5.cuts;
        rt5Now = p5.round5;
        rt5FogKeepNow = p5.fogKeep;
        rt5StateOnceNow = p5.stateOnce;
        Rt5Totals& x = rt5Totals[phase];
        for (int f = 0; f < 300; ++f) {
            const uint64_t draws = 500 + 4 * static_cast<uint64_t>(f);
            x.buckets.add(draws, 20.0 + f / 30.0, 13.0 - phase);
            rtWindowBuckets.add(draws, 20.0 + f / 30.0, 13.0 - phase);
            ++x.frames;
            x.draws += draws;
            x.mvrDraws += draws / 2;
            x.hooksMs += 13.0 - phase;
            x.wallMs += 25.0;
        }
        for (int k = 0; k < rt::Round5TestFacts::kFixes; ++k)  // each fix used where its phase runs it (as the hooks count them)
            if (k != 2 && rt::round5_fix_in_phase(k, phase))
                phase5_use(k);
        rt_gate_note(0, 0.999);
        rt_gate_note(3, 0.97, 1.01);
        {  // acccpu3: the gates by depth band (the far band 5% bright in round 5)
            RtGateTally& g = rtGates[phase];
            g.depthBandN[rt::kBandFar] += 100;
            g.depthBandAgree[rt::kBandFar] += 90;
            rt::BandSums bs;
            const float f1[3] = {1.0f, 1.0f, 1.0f}, f2[3] = {1.05f, 1.05f, 1.05f};
            for (int i = 0; i < 20; ++i)
                bs.add(rt::kBandFar, phase == 2 ? f2 : f1, f1);
            g.light.add(bs);
        }
        ++rtGates[phase].gateFrames;
        RtExactTally& e = rtExact[phase];
        ++e.frames;
        e.compared += 1200;
        e.gpu += 1100;
        e.byPath[kCbPathMemo] += 900;
        e.byPath[kCbPathLayout] += 300;
        if (phase == 2) {  // one that differs: its line
            const float want[2] = {1.0f, 2.0f}, got[2] = {1.0f, 2.5f};
            exact_differ(phase, kCbPathLayout, false, "a focus view, lights, eye 0, 8 bytes, path layout", want, got, 2);
        }
        t += rt::kRound5PhaseMs;
    }
    rtCheckInfo.note(true, "dry run");
    rtCheckRound5.note(true, "dry run");
    rtMultiViewSeen = true;
    rtw.cutBoundDraws = 900 * 1200;  // (on track)
    rtw.dspCount = rtw.dspCut = 900 * 40;
    rtw.eyeRedraws = 900 * 300;
    rtw.kindCount[0] = 900 * 4;
    rtw.soDraws = 900 * 700;  // (acccpu3 change A's line: made up)
    rtw.soNothingSet = 900 * 500;
    rtw.soSigSame = 900 * 450;
    rtw.soOldPutBacks = 900 * 700;
    rtw.soPutBacks = 900 * 100;
    rtw.soWhy[kSoSignature] = 900 * 60;
    rtw.soWhy[kSoRedraw] = 900 * 40;
    rtw.soFell[kSoFellExact] = 900 * 2;
    rtCheckState.note(true, "dry run");
    rtw.fogMade = 900 * 4;  // (acccpu3's lines: made up)
    {  // acccpu3 own room census: one gate frame, made up (the depth MVR wrote, read once after)
        rtCensusOn = true;
        roomCensus.window_reset();
        roomCensus.frame_begin();
        static int depthKey = 0, colourKey = 0;
        const acc::room::TexInfo depth{2080, 832, 19, 1}, colour{2080, 832, 26, 1};
        roomCensus.bound(&depthKey, depth, true, true);
        roomCensus.mvr_wrote(&depthKey, depth, true);
        roomCensus.draw(true, false, false);
        roomCensus.read(&depthKey, false);
        roomCensus.bound(&colourKey, colour, false, true);
        roomCensus.draw(false, true, false);
        roomCensus.draw(false, false, false);
        roomCensus.read(&colourKey, true);
    }
    rtw.fogKept = 900 * 2;
    rtw.aoSeen = rtw.aoResampled = 900 * 2;
    rtw.cbBy[kCallerCutSlot][rt::kClassBox36] = 900 * 355;
    rtw.cbByRewritten[kCallerCutSlot][rt::kClassBox36] = 900 * 355;
    boxCensus.frames = 3;
    boxCensus.calls = 3 * 355;
    boxCensus.distinctSrc = 3 * 355;
    {
        const float a[8] = {1, 2, 3, 4, 5, 6, 7, 8}, c[8] = {1, 2, 3, 4, 5, 6.5f, 7, 8};
        for (int i = 0; i < 3 * 355; ++i)
            boxCensus.changed.add(a, c, 8);
    }
    stateRepeatFrames = 3;
    for (int i = 0; i < 30; ++i)
        stateRepeat[0].add(i < 20 ? 7 : static_cast<uint64_t>(i));
    rt_round4_log(900);
    rt_round5_log(900);
    rtw = RtWindow{};
}

}  // namespace acc
