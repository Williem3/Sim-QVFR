// ACC's API route: the per-eye passes' parameters remapped to the focus pair (step 4).

#include "games/acc/api_focus/eye_params.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "engine/d3d11_state_guard.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/room_plan.h"
#include "games/acc/edge_rect.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

ValueMap valueMap;

uint64_t scanFilterBuilds = 0;

// acc_rt_trims: two value maps swapped member by member, no ValueMap made or destroyed (every member: a new one must be
// added here; the size check below fails the build when one is)
void swap_value_maps(ValueMap& a, ValueMap& b) noexcept {
    using std::swap;
    swap(a.entries, b.entries);
    swap(a.pixels, b.pixels);
    swap(a.buffers, b.buffers);
    swap(a.ambiguous, b.ambiguous);
    swap(a.bufferPairs, b.bufferPairs);
    swap(a.eyePairs, b.eyePairs);
    swap(a.eyePairMaps, b.eyePairMaps);
    swap(a.pairs, b.pairs);
    swap(a.focusW, b.focusW);
    swap(a.focusH, b.focusH);
    swap(a.eyeBuffer, b.eyeBuffer);
    swap(a.hzb, b.hzb);
    swap(a.projX, b.projX);
    swap(a.remapA, b.remapA);
    swap(a.eyeGeom, b.eyeGeom);
    swap(a.post, b.post);
    swap(a.fog, b.fog);
    swap(a.cutUv, b.cutUv);
    swap(a.cutOut, b.cutOut);
    swap(a.stamp, b.stamp);
    swap(a.filter.flags, b.filter.flags);
    swap(a.filter.off, b.filter.off);
    swap(a.filter.built, b.filter.built);
}

static_assert(sizeof(ValueMap) == 8 * sizeof(std::vector<double>) + 2 * sizeof(int) + 2 * sizeof(float) + 2 * sizeof(UINT) +
                                      sizeof(float) + 4 /*pad*/ + sizeof(double) + 3 * sizeof(float) + 4 /*bool, pad*/ +
                                      2 * sizeof(UINT) + 4 /*bool, pad*/ + 2 * sizeof(float) + 4 /*pad*/ + sizeof(uint64_t) +
                                      sizeof(std::vector<uint8_t>) + 8 /*off, built, pad*/,
              "ValueMap changed: add its new member to swap_value_maps");

// valueMap's prefilter from its sets (ValueMap::Filter).
void build_scan_filter(ValueMap& m) {
    using F = ValueMap::Filter;
    F& f = m.filter;
    f.flags.assign(65536, 0);
    f.off = 0;
    for (uint32_t k = F::bucket(std::numeric_limits<float>::infinity()); k < 65536; ++k)
        f.flags[k] = 0xff;  // infinity and NaN: always tested
    const float inf = std::numeric_limits<float>::infinity();
    const auto mark = [&](uint8_t bit, double t) {
        if (!std::isfinite(t)) {
            f.off |= bit;
            return;
        }
        if (t < 0)  // (no test matches a negative value in the sets: each compares a magnitude within a share of it)
            return;
        if (t == 0) {
            f.flags[0] |= bit;
            return;
        }
        const double lo = t * (1 - 1e-5), hi = t * (1 + 1e-5);
        const double fmax = static_cast<double>(std::numeric_limits<float>::max());
        float flo = lo >= fmax ? std::numeric_limits<float>::max() : static_cast<float>(lo);
        if (static_cast<double>(flo) > lo)
            flo = std::nextafter(flo, 0.0f);
        float fhi = inf;
        if (hi < fmax) {
            fhi = static_cast<float>(hi);
            if (static_cast<double>(fhi) < hi)
                fhi = std::nextafter(fhi, inf);
        }
        for (uint32_t k = F::bucket(flo), end = F::bucket(fhi); k <= end; ++k)
            f.flags[k] |= bit;
    };
    for (const auto& e : m.entries)
        mark(F::kEntries, e.first);
    for (const auto& p : m.pairs)
        mark(F::kPairs, p.eye[0]);
    for (const auto& e : m.eyePairMaps)
        mark(F::kEyePairs, e[0]);
    for (const auto* v : {&m.bufferPairs, &m.eyePairs})
        for (const auto& e : *v)
            mark(F::kCutPairs, e[0]);
    for (const double b : m.buffers)
        mark(F::kBuffers, b);
    f.built = true;
    ++scanFilterBuilds;
}

uint64_t valueMapBuilds = 0;

void build_value_map() {
    // The eye geometry the map is for (R2's room: the Views' before an eye's DLSS and in the cut; the output's for a
    // redraw of an eye's pass after its DLSS, whichever eye's DLSS has run then: ACC runs each eye's MV, DLSS and post
    // chain in turn, so the right eye's pre-DLSS passes come after the left eye's post chain)
    const bool mapPost = roomScale > 1.001 && !cutPhase && mapEye >= 0 && acc_dlss_done(mapEye) && preGeometry[mapEye].post;
    float mapGeom[3];
    if (mapPost) {
        const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
        mapGeom[0] = static_cast<float>(ev.eyeOutput[0]);
        mapGeom[1] = static_cast<float>(ev.eyeOutput[1]);
        mapGeom[2] = static_cast<float>(ev.eyeOutput[0]);  // the output pair: the right eye right after the left
    } else {
        mapGeom[0] = preGeometry[0].post ? preGeometry[0].size[0] : eyes[0].eyeSize[0];
        mapGeom[1] = preGeometry[0].post ? preGeometry[0].size[1] : eyes[0].eyeSize[1];
        mapGeom[2] = preGeometry[1].post ? preGeometry[1].rectMin[0] : eyes[1].eyeRectMin[0];
    }
    if (valueMap.focusW == focusW && valueMap.focusH == focusH && valueMap.eyeBuffer[0] == eyeBuffer[0] &&
        valueMap.eyeBuffer[1] == eyeBuffer[1] && valueMap.hzb[0] == hzbSize[0] && valueMap.hzb[1] == hzbSize[1] &&
        valueMap.projX == eyes[0].proj[0] && valueMap.remapA == (cutPhase ? 1.0 : eyes[0].now.a) &&
        valueMap.eyeGeom[0] == mapGeom[0] && valueMap.eyeGeom[1] == mapGeom[1] && valueMap.eyeGeom[2] == mapGeom[2] &&
        valueMap.post == mapPost && valueMap.fog[0] == (cutPhase ? cutFogGrid[0] : fogGrid[0]) &&
        valueMap.fog[1] == (cutPhase ? cutFogGrid[1] : fogGrid[1]) &&
        valueMap.cutUv == (cutPhase && fixCutUv.load(std::memory_order_relaxed)) &&
        valueMap.cutOut[0] == cutOutput[0] && valueMap.cutOut[1] == cutOutput[1])
        return;
    valueMap = ValueMap{};
    valueMap.stamp = ++valueMapBuilds;
    valueMap.focusW = focusW;
    valueMap.focusH = focusH;
    valueMap.eyeBuffer[0] = eyeBuffer[0];
    valueMap.eyeBuffer[1] = eyeBuffer[1];
    valueMap.hzb[0] = hzbSize[0];
    valueMap.hzb[1] = hzbSize[1];
    valueMap.projX = eyes[0].proj[0];
    valueMap.remapA = cutPhase ? 1.0 : eyes[0].now.a;
    valueMap.eyeGeom[0] = mapGeom[0];
    valueMap.eyeGeom[1] = mapGeom[1];
    valueMap.eyeGeom[2] = mapGeom[2];
    valueMap.post = mapPost;
    valueMap.fog[0] = cutPhase ? cutFogGrid[0] : fogGrid[0];
    valueMap.fog[1] = cutPhase ? cutFogGrid[1] : fogGrid[1];
    valueMap.cutUv = cutPhase && fixCutUv.load(std::memory_order_relaxed);
    valueMap.cutOut[0] = cutOutput[0];
    valueMap.cutOut[1] = cutOutput[1];
    const auto up2 = [](double v) { return std::ceil(v / 2); };  // UE's DivideAndRoundUp(x, 2)
    const double w = mapGeom[0], h = mapGeom[1], x1 = mapGeom[2], bw = eyeBuffer[0],
                 bh = eyeBuffer[1];
    const double fw = focusW, fh = focusH, fx1 = focusW + gap_now(), fbw = pair_buffer_width(), fbh = pair_buffer_height();
    const double wh = up2(w), hh = up2(h), x1h = up2(x1), bwh = bw / 2, bhh = bh / 2;
    const double fwh = up2(fw), fhh = up2(fh), fx1h = up2(fx1), fbwh = fbw / 2, fbhh = fbh / 2;
    std::vector<std::pair<double, double>> px = {{w, fw},   {h, fh},     {x1, fx1},   {bw, fbw},          {bh, fbh},
                                                 {wh, fwh}, {hh, fhh},   {x1h, fx1h}, {bhh, fbhh},        {x1 + w, fx1 + fw},
                                                 {x1h + wh, fx1h + fwh},
                                                 // A view's last pixel (UE's compute passes clamp to ViewportMax as
                                                 // integers: i3116 i1249 for the right eye at 1560, 1557x1250 in the
                                                 // 2026-11-23 20:02 census, CS0 floats 86-87).
                                                 {w - 1, fw - 1}, {h - 1, fh - 1}, {x1 + w - 1, fx1 + fw - 1}};
    if (mapPost)  // the post chain's own targets: the two outputs side by side (the DLSS output it reads is bw)
        px.push_back({2 * w, fbw});
    // bwh (3464) is x1 (3464) in UE's layout and fbwh is fx1 in ours: one entry.
    // (the cut with the fog following it: ACC's fog grid onto the cut's, and its UV factor 1 / (froxels x 8))
    const bool fogPairs = cutPhase && cutFogOn && fogGrid[0] && cutFogGrid[0];
    if (fogPairs) {
        px.push_back({static_cast<double>(fogGrid[0]), static_cast<double>(cutFogGrid[0])});
        px.push_back({static_cast<double>(fogGrid[1]), static_cast<double>(cutFogGrid[1])});
    }
    std::vector<std::pair<double, double>> all = px;
    const auto add = [&](double e, double f) { all.push_back({e, f}); };
    if (fogPairs) {
        for (int k = 0; k < 2; ++k) {
            add(1.0 / fogGrid[k], 1.0 / cutFogGrid[k]);
            add(1.0 / (8.0 * fogGrid[k]), 1.0 / (8.0 * cutFogGrid[k]));
        }
    } else if (!cutPhase && fogGrid[0] && fogGrid[1]) {
        // The fog's own parameters (VolumetricFog's SVPosToVolumeUV = 1 / (froxels x 8), outside the View: ACC's
        // compute pass after the reflections, cb2/cb4 [3].xy; 2026-11-26 dump 1494): the focus view's pixels onto its
        // twin volume's whole extent, as the View's (patch_fog_factors). Left as the eye's they read the first 70% of
        // the twin volume: the fog's light shifted in the focus views (the grandstand glass).
        add(1.0 / (8.0 * fogGrid[0]), 1.0 / fw);
        add(1.0 / (8.0 * fogGrid[1]), 1.0 / fh);
    }
    for (const auto& [e, f] : std::vector<std::pair<double, double>>{{w, fw}, {h, fh}, {bw, fbw}, {bh, fbh}, {wh, fwh},
                                                                     {hh, fhh}, {bwh, fbwh}, {bhh, fbhh}}) {
        add(1 / e, 1 / f);
        add(2 / e, 2 / f);
        add(0.5 / e, 0.5 / f);
    }
    add(w / bw, fw / fbw);
    add(h / bh, fh / fbh);
    // Their inverses (viewport UV from buffer UV: ACC's AO, 2.001155 and 1.000719 in the 2026-11-15 11:14 census).
    add(bw / w, fbw / fw);
    add(bh / h, fbh / fh);
    add(bwh / wh, fbwh / fwh);
    add(bhh / hh, fbhh / fhh);
    // Screen position to buffer UV (UE's ScreenPositionScaleBias outside the View: the temporal compute pass):
    // W/2BW is below; H/2BH, the right eye's offset, and the exact half sizes in pixels.
    add(h / (2 * bh), fh / (2 * fbh));
    add((x1 + w / 2) / bw, (fx1 + fw / 2) / fbw);
    add(w / 2, fw / 2);
    add(h / 2, fh / 2);
    add(w / (2 * bw), fw / (2 * fbw));  // the HZB build's (W/2 over the buffer)
    add((x1 + w) / bw, (fx1 + fw) / fbw);
    // The HZB's UV factors (view size / (2 x HZB size)) and their inverses: the focus HZB sits in the twin's corner
    // at the eye's 2:1 scale, so the factors scale with the view.
    if (hzbSize[0] && hzbSize[1]) {
        const double hw = 2.0 * hzbSize[0], hh2 = 2.0 * hzbSize[1];
        add(w / hw, fw / hw);
        add(h / hh2, fh / hh2);
        add(hw / w, hw / fw);
        add(hh2 / h, hh2 / fh);
        // UE's AO reads it through HZBRemapping (screen position -1..1 to HZB UV): half the factor.
        add(w / (2 * hw), fw / (2 * hw));
        add(h / (2 * hh2), fh / (2 * hh2));
    }
    // UE's AO scales its radius by the projection's x scale (InvTanHalfFov = ViewToClip[0][0]) and takes the
    // view's aspect ratio; its noise repeats every 64 pixels of the buffer (ViewportUVToRandomUV = extent / 64).
    // The x scale is the same in both eyes (their projections differ in the centre only); 1.0 would be ambiguous.
    if (std::fabs(eyes[0].proj[0] - 1.0f) > 1e-3f && std::fabs(eyes[0].proj[0] - eyes[1].proj[0]) < 1e-6f)
        add(eyes[0].proj[0], eyes[0].proj[0] * (cutPhase ? 1.0 : eyes[0].now.a));
    add(w / h, fw / fh);
    for (const auto& [ex, ey, fx, fy] : std::vector<std::array<double, 4>>{{bw, bh, fbw, fbh}, {bwh, bhh, fbwh, fbhh},
                                                                          {w, h, fw, fh}, {wh, hh, fwh, fhh}})
        valueMap.pairs.push_back({{ex / 64, ey / 64}, {fx / 64, fy / 64}});
    add(wh / bwh, fwh / fbwh);
    add(hh / bhh, fhh / fbhh);
    add((x1h + wh) / bwh, (fx1h + fwh) / fbwh);
    for (int k = 2; k <= 3; ++k) {  // the quarter- and eighth-size passes' values, as the half-size ones
        const double wk = halved(w, k), hk = halved(h, k), x1k = halved(x1, k), bwk = bw / (1 << k), bhk = bh / (1 << k);
        // (the cut keeps the targets: their levels as the eye's, not rounded, or BH/8 = 130.5 mapped to 131 shadowed
        // 1/(H/4), 2026-11-25 analysis)
        const double fbwk = cutPhase ? bwk : std::ceil(fbw / (1 << k)), fbhk = cutPhase ? bhk : std::ceil(fbh / (1 << k));
        const double fwk = halved(fw, k), fhk = halved(fh, k), fx1k = halved(fx1, k);
        for (const auto& [ev, fv2] : std::vector<std::pair<double, double>>{{wk, fwk}, {hk, fhk}, {x1k, fx1k}, {bhk, fbhk},
                                                                           {x1k + wk, fx1k + fwk}}) {
            px.push_back({ev, fv2});
            add(ev, fv2);
        }
        for (const auto& [ev, fv2] : std::vector<std::pair<double, double>>{{wk, fwk}, {hk, fhk}, {bwk, fbwk}, {bhk, fbhk}}) {
            add(1 / ev, 1 / fv2);
            add(2 / ev, 2 / fv2);
            add(0.5 / ev, 0.5 / fv2);
        }
        add(wk / bwk, fwk / fbwk);
        add(hk / bhk, fhk / fbhk);
        add(bwk / wk, fbwk / fwk);
        add(bhk / hk, fbhk / fhk);
        add((x1k + wk) / bwk, (fx1k + fwk) / fbwk);
        add((wk - 0.5) / bwk, (fwk - 0.5) / fbwk);
        add((hk - 0.5) / bhk, (fhk - 0.5) / fbhk);
        add((x1k + 0.5) / bwk, (fx1k + 0.5) / fbwk);
        add((x1k + wk - 0.5) / bwk, (fx1k + fwk - 0.5) / fbwk);
        valueMap.pairs.push_back({{bwk / 64, bhk / 64}, {fbwk / 64, fbhk / 64}});
    }
    if (valueMap.cutUv) {
        // acc_cut_uv_rewrite (phase 6): the right eye's centre in pixels at each level (UE's ScreenPosToViewportBias,
        // X1 + W/2: 4750.5 for ACC's 3165-wide eyes at 3168, mapped by no entry before) ...
        std::string said;
        for (int k = 0; k <= 3; ++k) {
            const double e = halved(x1, k) + halved(w, k) / 2, f = halved(fx1, k) + halved(fw, k) / 2;
            px.push_back({e, f});
            add(e, f);
            if (k > 0) {  // (phase 7, the audit: the left eye's centre at each level, W/2 and H/2, ACC's tone pass's vertex
                          // buffer at level 2 under FSR: 349.5 of a 699-wide quarter)
                add(halved(w, k) / 2, halved(fw, k) / 2);
                add(halved(h, k) / 2, halved(fh, k) / 2);
            }
            if (k == 0) {
                char t[96];
                std::snprintf(t, sizeof(t), "the right eye's centre x %.7g -> %.7g", e, f);
                said = t;
            }
        }
        // ... and the ratios to the eye's output where ACC upscales after the cut (FSR's EASU constants, AMD's
        // FsrEasuCon: con0 = input viewport / output, 0.5 x that - 0.5 (+ the input's offset X1); the RCAS's output over
        // input): the cut's corner is the input then
        const double ow = valueMap.cutOut[0], oh = valueMap.cutOut[1];
        if (ow > 16 && oh > 16 && (std::fabs(ow - w) > 1.5 || std::fabs(oh - h) > 1.5)) {
            add(w / ow, fw / ow);
            add(h / oh, fh / oh);
            add(std::fabs(0.5 * w / ow - 0.5), std::fabs(0.5 * fw / ow - 0.5));
            add(std::fabs(0.5 * h / oh - 0.5), std::fabs(0.5 * fh / oh - 0.5));
            add(0.5 * w / ow - 0.5 + x1, 0.5 * fw / ow - 0.5 + fx1);
            add(ow / w, ow / fw);
            add(oh / h, oh / fh);
            char t[200];
            std::snprintf(t, sizeof(t), "; output ratios W/O %.6g -> %.6g, 0.5 W/O - 0.5 %.6g -> %.6g, the right eye's + X1 %.7g "
                          "-> %.7g (output %gx%g)", w / ow, fw / ow, 0.5 * w / ow - 0.5, 0.5 * fw / ow - 0.5,
                          0.5 * w / ow - 0.5 + x1, 0.5 * fw / ow - 0.5 + fx1, ow, oh);
            said += t;
        } else {
            said += "; no output ratios (the eyes are handed over at the size drawn, or the output not known yet)";
        }
        static unsigned cutUvLogged = 0;
        if (cutUvLogged++ < 4)
            simqvfr::logf("acc api focus: the cut's normalised values (acc_cut_uv_rewrite, map %llu): %s; the right eye's UV "
                          "minimum %.6g -> %.6g where its maximum is beside it", static_cast<unsigned long long>(valueMap.stamp),
                          said.c_str(), bw > 0 ? x1 / bw : 0.0, bw > 0 ? fx1 / bw : 0.0);
    }
    add((w - 1) / w, (fw - 1) / fw);  // the same pass's (W-1)/W, (H-1)/H (floats 72-73)
    add((h - 1) / h, (fh - 1) / fh);
    add((w - 0.5) / bw, (fw - 0.5) / fbw);
    add((h - 0.5) / bh, (fh - 0.5) / fbh);
    add((x1 + 0.5) / bw, (fx1 + 0.5) / fbw);
    add((x1 + w - 0.5) / bw, (fx1 + fw - 0.5) / fbw);
    add((wh - 0.5) / bwh, (fwh - 0.5) / fbwh);
    add((hh - 0.5) / bhh, (fhh - 0.5) / fbhh);
    add((x1h + 0.5) / bwh, (fx1h + 0.5) / fbwh);
    add((x1h + wh - 0.5) / bwh, (fx1h + fwh - 0.5) / fbwh);
    valueMap.ambiguous.clear();
    const auto clean = [](std::vector<std::pair<double, double>>& v) {
        // (ambiguity first: an eye value that is also one the focus view keeps, its own, still stands for two)
        v.erase(std::remove_if(v.begin(), v.end(), [](const auto& e) { return !(e.first > 0); }), v.end());
        std::sort(v.begin(), v.end());
        for (size_t k = 1; k < v.size(); ++k)
            if (std::fabs(v[k].first - v[k - 1].first) <= 1e-7 * v[k].first &&
                std::fabs(v[k].second - v[k - 1].second) > 1e-6 * std::fabs(v[k].second))
                valueMap.ambiguous.push_back(v[k].first);
        v.erase(std::remove_if(v.begin(), v.end(), [](const auto& e) { return e.first == e.second; }), v.end());
        v.erase(std::unique(v.begin(), v.end(), [](const auto& a, const auto& b) {
                    const bool same = std::fabs(a.first - b.first) <= 1e-7 * a.first;
                    // Two of the eye's values equal with different focus values: only the first is mapped alone (a
                    // float2 holding it outside the cut by its pair: map_round_pair).
                    // (logged for the first builds only: the map is built again at every geometry change, several a
                    // frame with the room's per-eye post geometry; 24,000 lines a run before)
                    if (same && std::fabs(a.second - b.second) > 1e-6 * std::fabs(a.second) && valueMapBuilds <= 4)
                        simqvfr::logf("acc api focus: value map: the eye's %.7g stands for two values (focus %.7g and "
                                      "%.7g); the first is used",
                                      a.first, a.second, b.second);
                    return same;
                }),
                v.end());
    };
    // Round eye values aren't the eye's geometry alone: ACC's buffers hold 1, 2, 0.5 as weights, flags and transform
    // rows. With the eye at a 30% periphery the eighth level's (h8 - 0.5) / bh8 is exactly 1 and the half level's
    // bw/2 : w/2 exactly 2, so every 1.0 and 2.0 was rewritten to the focus view's value (2026-11-23 captures: reflection
    // captures 1% darker; the cars' AO volumes, their transform rows' w at 0.99, drawn as black wedges on the cage).
    // Exact small integers (to 16) and 0.5, 0.25, 0.125 are not mapped.
    all.erase(std::remove_if(all.begin(), all.end(),
                             [](const auto& e) {
                                 const double v = e.first;
                                 const bool integer = v <= 16 && std::fabs(v - std::round(v)) < 1e-7 * std::max(1.0, v);
                                 const bool fraction = std::fabs(v - 0.5) < 1e-9 || std::fabs(v - 0.25) < 1e-9 ||
                                                       std::fabs(v - 0.125) < 1e-9;
                                 return integer || fraction;
                             }),
              all.end());
    valueMap.buffers.clear();
    valueMap.bufferPairs.clear();
    valueMap.eyePairs.clear();
    valueMap.eyePairMaps.clear();
    {
        // The eye's float2s (sizes, inverse sizes, eye-over-target UV scales) as pairs. In the cut the targets keep
        // their size; outside it the focus view's twins have their own. Outside the cut a pair maps only where one of
        // its values is too round to map alone (focus_cb): ACC's room at exactly 200% makes the post chain's H/BH 0.5
        // and its screen rule's H/2BH 0.25, which single values never map (2026-11-28 run at 250% x 30%: the focus
        // view's tonemap read the top half of its input, the image stretched 2x down).
        auto& m = valueMap.eyePairMaps;
        for (int k = 0; k <= 3; ++k) {
            const double ex = halved(w, k), ey = halved(h, k), cx = halved(fw, k), cy = halved(fh, k);
            const double bx = bw / (1 << k), by = bh / (1 << k);
            const double fbx = cutPhase ? bx : (k == 0 ? fbw : std::ceil(fbw / (1 << k))),
                         fby = cutPhase ? by : (k == 0 ? fbh : std::ceil(fbh / (1 << k)));
            m.push_back({ex, ey, cx, cy});
            for (const double s2 : {1.0, 2.0, 0.5})
                m.push_back({s2 / ex, s2 / ey, s2 / cx, s2 / cy});
            m.push_back({ex / bx, ey / by, cx / fbx, cy / fby});
            m.push_back({bx / ex, by / ey, fbx / cx, fby / cy});
        }
        if (!cutPhase) {  // UE's ScreenPositionScaleBias (W/2BW, -H/2BH, offset x, H/2BH): scale and offset pairs
            m.push_back({w / (2 * bw), h / (2 * bh), fw / (2 * fbw), fh / (2 * fbh)});
            m.push_back({(x1 + w / 2) / bw, h / (2 * bh), (fx1 + fw / 2) / fbw, fh / (2 * fbh)});
            // and the targets' own pairs at each level (sizes, inverse sizes): the other reading of an ambiguous value
            for (int k = 0; k <= 4; ++k)
                for (const bool up : {false, true}) {
                    const double bx = up ? std::ceil(bw / (1 << k)) : bw / (1 << k), by = up ? std::ceil(bh / (1 << k)) : bh / (1 << k);
                    const double fbx = k == 0 ? fbw : std::ceil(fbw / (1 << k)), fby = k == 0 ? fbh : std::ceil(fbh / (1 << k));
                    m.push_back({bx, by, fbx, fby});
                    for (const double s2 : {1.0, 2.0, 0.5})
                        m.push_back({s2 / bx, s2 / by, s2 / fbx, s2 / fby});
                }
        }
        if (cutPhase)
            for (const auto& e : valueMap.eyePairMaps)
                valueMap.eyePairs.push_back({e[0], e[1]});
    }
    if (cutPhase) {
        const auto forms = [](std::vector<std::array<double, 2>>& out, double x, double y) {
            out.push_back({x, y});
            for (const double k : {1.0, 2.0, 0.5})
                out.push_back({k / x, k / y});
        };
        for (int k = 0; k <= 4; ++k) {
            forms(valueMap.bufferPairs, bw / (1 << k), bh / (1 << k));
            forms(valueMap.bufferPairs, std::ceil(bw / (1 << k)), std::ceil(bh / (1 << k)));
            forms(valueMap.eyePairs, halved(w, k), halved(h, k));
        }
        std::sort(valueMap.bufferPairs.begin(), valueMap.bufferPairs.end());  // pair_class searches them by x
        std::sort(valueMap.eyePairs.begin(), valueMap.eyePairs.end());
    }
    if (cutPhase) {
        for (const auto* v : {&all, &px})
            for (const auto& e : *v)
                if (e.first > 0 && std::fabs(e.first - e.second) <= 1e-9 * e.first)
                    valueMap.buffers.push_back(e.first);
        std::sort(valueMap.buffers.begin(), valueMap.buffers.end());
    }
    // In the cut ACC's targets keep their size, so their own values (sizes, inverse sizes) must stay. When the eye pair
    // fills its targets exactly (4152 = 2 x 2076) eye values coincide with them (0.5/W = 1/BW, BW = X1 + W): mapped as
    // the eye's, the passes read 1.6x too far (seams at the predicted places, 2026-11-25 root-cause analysis).
    if (cutPhase) {
        // Only the targets' own size and inverse size (the analysis's proven cases: inverse texture sizes 1/4152,
        // 1/1668 and 4152 rewritten); halves are left to the map (BW/2 = W is the eye's width there, and must map).
        const std::vector<double> bufferValues = {bw, bh, 1 / bw, 1 / bh};
        const auto buffer_value = [&](double v) {
            for (const double b : bufferValues)
                if (std::fabs(v - b) <= 1e-7 * std::fabs(b))
                    return true;
            return false;
        };
        const auto keep = [&](std::vector<std::pair<double, double>>& v) {
            v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& e) { return buffer_value(e.first); }), v.end());
        };
        keep(all);
        keep(px);
    }
    clean(all);
    clean(px);
    std::sort(valueMap.ambiguous.begin(), valueMap.ambiguous.end());
    valueMap.entries = std::move(all);
    valueMap.pixels = std::move(px);
}

// The focus value for eye value `v` (either sign); false: not one of the eye's.
// A float as UE may store a pixel count: itself, or its bits as an integer (i1300).
double as_number(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u >= 16 && u <= 65536 ? static_cast<double>(u) : static_cast<double>(f);
}

// 1: (x, y) is one of the targets' pairs and none of the eye's; 2: the eye's alone; 0: neither or both.
int pair_class(float fx, float fy) {
    const double x = std::fabs(as_number(fx)), y = std::fabs(as_number(fy));
    if (!(x > 0) || !(y > 0))
        return 0;
    const auto in = [&](const std::vector<std::array<double, 2>>& v) {  // sorted by x (build_value_map)
        auto it = std::lower_bound(v.begin(), v.end(), x * (1 - 1e-6),
                                   [](const std::array<double, 2>& p, double k) { return p[0] < k; });
        for (; it != v.end() && (*it)[0] <= x * (1 + 1e-6); ++it)
            if (std::fabs(y - (*it)[1]) <= 1e-6 * (*it)[1])
                return true;
        return false;
    };
    const bool b = in(valueMap.bufferPairs), e = in(valueMap.eyePairs);
    return b && !e ? 1 : e && !b ? 2 : 0;
}

// Too round to map alone (build_value_map): small integers, 0.5, 0.25, 0.125.
bool round_value(double v) {
    v = std::fabs(v);
    return (v <= 16 && std::fabs(v - std::round(v)) < 1e-7 * std::max(1.0, v)) || std::fabs(v - 0.5) < 1e-9 ||
           std::fabs(v - 0.25) < 1e-9 || std::fabs(v - 0.125) < 1e-9;
}

// The focus value of an eye pair (x, y) (valueMap.eyePairMaps), false: none.
bool eye_pair_map(float fx, float fy, double& mx, double& my) {
    const double x = std::fabs(as_number(fx)), y = std::fabs(as_number(fy));
    // Round pairs ((0.5, 1), (2, 1): weights and settings in many passes, 2026-11-25 offline check) are never the
    // eye's, even where the quarter level's W/BW is exactly 0.5 and H/BH exactly 1.
    if (round_value(x) && round_value(y))
        return false;
    for (const auto& e : valueMap.eyePairMaps)
        if (std::fabs(x - e[0]) <= 1e-6 * e[0] && std::fabs(y - e[1]) <= 1e-6 * e[1]) {
            mx = e[2];
            my = e[3];
            return true;
        }
    return false;
}

// `v` written as `like` is stored: an integer's bits stay an integer, a float keeps its sign.
void set_like(float like, double v, float& out) {
    uint32_t u;
    std::memcpy(&u, &like, 4);
    if (u >= 16 && u <= 65536) {
        const uint32_t n = static_cast<uint32_t>(std::lround(v));
        std::memcpy(&out, &n, 4);
        return;
    }
    out = static_cast<float>(like < 0 ? -v : v);
}

// acc_cut_uv_rewrite (phase 7, 2026-12-02 accset5 dumps), the cut, either eye: a rectangle of the eye at a level of
// the targets (min x, min y, max x, max y), normalised by the targets at that level or in pixels, each edge within
// kEdgeSlack px of the eye's own edge (UE's UVViewportMin/Max, its bilinear clamps, and ACC's tone pass's inset clamps:
// (X1+1, 1, X1+W, H-1) and (X1+2, 2, X1+W+1, H) over (BW, BH), floats 132 and 160 of its 2048-byte buffer) -> the cut's
// edges with the same offsets. The four values together are the guard: a lone value near an edge is left to the map.
// Left uncut the right eye's clamp ran from about 0.5 to the cut's 0.33 (min above max): the right eye read one column,
// dark (accset4/5 launch 2). out[i..i+3] set; false: not such a rectangle.
bool cut_edge_rect(const float* src, size_t i, size_t n, int eye, float* out) {
    if (i + 3 >= n || (eye != 0 && eye != 1) || eyeBuffer[0] <= 0 || eyeBuffer[1] <= 0 || !eyes[eye].valid || focusW <= 0)
        return false;
    // (games/acc/edge_rect.h; acc_rt_room_inputs_once: what no scale can take refused before the eight tries)
    acc::edge::Frame f;
    f.bufferW = eyeBuffer[0];
    f.bufferH = eyeBuffer[1];
    f.eyeX = eyes[eye].eyeRectMin[0];
    f.eyeW = eyes[eye].eyeSize[0];
    f.eyeH = eyes[eye].eyeSize[1];
    f.cutX = eye == 1 ? focusW + gap_now() : 0.0;
    f.cutW = focusW;
    f.cutH = focusH;
    acc::edge::Quick how;
    const bool taken = acc::edge::rect(src, i, n, f, rtRoomInputsOnce, out, &how);
    ++(how == acc::edge::Quick::Refused ? edgeRejected : edgeTried);
    return taken;
}

bool is_ambiguous(double v) {
    const double a = std::fabs(v);
    if (!(a > 0))
        return false;
    const auto it = std::lower_bound(valueMap.ambiguous.begin(), valueMap.ambiguous.end(), a * (1 - 1e-6));
    return it != valueMap.ambiguous.end() && std::fabs(*it - a) <= 1e-6 * a;
}

// Outside the cut: an eye float2 (x, y) that single values can't map right (one value too round to map alone and the
// other not, or either standing for two focus values), mapped as a pair into (ox, oy); false: not one of the eye's pairs
// (left to the single values).
bool map_round_pair(float x, float y, float& ox, float& oy) {
    const double nx = as_number(x), ny = as_number(y);
    if (round_value(nx) == round_value(ny) && !is_ambiguous(nx) && !is_ambiguous(ny))
        return false;
    double mx, my;
    if (!eye_pair_map(x, y, mx, my))
        return false;
    set_like(x, mx, ox);
    set_like(y, my, oy);
    return true;
}

bool is_buffer_value(double v) {
    const double a = std::fabs(v);
    const auto it = std::lower_bound(valueMap.buffers.begin(), valueMap.buffers.end(), a * (1 - 1e-6));
    return it != valueMap.buffers.end() && std::fabs(*it - a) <= 1e-6 * a;
}

bool map_value(const std::vector<std::pair<double, double>>& m, double v, double& out, double rel) {
    const double a = std::fabs(v);
    if (!(a > 0))
        return false;
    auto it = std::lower_bound(m.begin(), m.end(), std::make_pair(a * (1 - rel), -1e300));
    if (it == m.end() || std::fabs(it->first - a) > rel * a)
        return false;
    out = v < 0 ? -it->second : it->second;
    return true;
}

PtrMap<ID3D11Buffer*, PairParams> pairParams[2];  // [0] the focus pair's, [1] the cut's

unsigned long long pairParamsSwaps[2] = {0, 0};

unsigned pairParamsLogged = 0;

bool pairParamsOn = true;  // Ctrl+Alt+B (development builds): off for the A/B

std::vector<float> pairParamsScratch;

// `prev` (the focus pair): PrevScreenPositionScaleBias as given (the focus views' place in last frame's colour twin),
// not through the value map (2026-11-27 07:29 run: ACC's is the cut's, 2076 px of 7272, which the map doesn't hold:
// "0 of 4 mapped", the focus glass "frosted" where the eyes' is glossy).
float pairPrev[4] = {};

bool pairPrevSet = false;

// The previous frame's rule's key (the box's place moves with the room)
uint64_t pair_prev_key() {
    return pairPrevSet && !cutPhase ? static_cast<uint64_t>(std::lround(pairPrev[2] * 1e7)) * 131 +
                                          static_cast<uint64_t>(std::lround(pairPrev[0] * 1e7))
                                    : 0;
}

// pair_params_cb's switches and the HZB's size, packed (acc_rt_buffer_info: part of a slot's "nothing to do")
uint32_t pair_params_inputs() {
    return (pairParamsOn ? 1u : 0u) | (valueMap.entries.empty() ? 2u : 0u) |
           ((static_cast<uint32_t>(hzbSize[0]) & 0x7fffu) << 2) | ((static_cast<uint32_t>(hzbSize[1]) & 0x7fffu) << 17);
}

// `sh`: the buffer's shadow found by the caller (acc_rt_buffer_info), else looked up here. `computed`: the answer came
// from the parameters' own scan of contents that matched the buffer's size (a "nothing to do" that may be kept).

ID3D11Buffer* pair_params_cb(ID3D11Buffer* b) { return pair_params_cb_of_shadow(b, nullptr, false, nullptr); }

ID3D11Buffer* pair_params_cb_of_shadow(ID3D11Buffer* b, Shadow* sh, bool lookedUp, bool* computed) {
    if (computed)
        *computed = false;
    if (!pairParamsOn || !b || !hzbSize[0] || !hzbSize[1] || valueMap.entries.empty())
        return b;
    if (!lookedUp) {
        const auto found = shadows.find(b);
        sh = found == shadows.end() ? nullptr : &found->second;
    }
    if (!sh || sh->floats.size() * 4 != buffer_bytes(b) || shadow_view(*sh))
        return b;
    struct {
        Shadow& second;
    } sv{*sh};
    const auto* s = &sv;
    if (computed)
        *computed = true;
    PairParams& t = pairParams[cutPhase ? 1 : 0][b];
    // (the prev rule's own key: the box's place moves with the room)
    const uint64_t prevKey = pair_prev_key();
    if (t.generation != s->second.generation || t.stamp != valueMap.stamp || t.prevKey != prevKey) {
        t.generation = s->second.generation;
        t.stamp = valueMap.stamp;
        t.prevKey = prevKey;
        t.patched = false;
        const std::vector<float>& src = s->second.floats;
        std::vector<float>& f = pairParamsScratch;
        f = src;
        const double hw = 2.0 * hzbSize[0], hh = 2.0 * hzbSize[1];
        for (size_t i = 0; i + 8 <= src.size(); i += 4) {
            // HZBUvFactorAndInvFactor: the eye's view size over twice the HZB's (a whole number of pixels), inverses
            if (!(src[i] > 0 && src[i + 1] > 0) || std::fabs(src[i] * src[i + 2] - 1) > 1e-4f ||
                std::fabs(src[i + 1] * src[i + 3] - 1) > 1e-4f)
                continue;
            double mx = 0, my = 0;
            if (std::fabs(src[i] * hw - std::round(src[i] * hw)) > 0.02 || std::fabs(src[i + 1] * hh - std::round(src[i + 1] * hh)) > 0.02 ||
                !map_value(valueMap.entries, src[i], mx, 2e-6) || !map_value(valueMap.entries, src[i + 1], my, 2e-6))
                continue;
            f[i] = static_cast<float>(mx);
            f[i + 1] = static_cast<float>(my);
            f[i + 2] = static_cast<float>(1 / mx);
            f[i + 3] = static_cast<float>(1 / my);
            // PrevScreenPositionScaleBias right after it: screen position to last frame's buffer UV
            int mapped = 0;
            if (pairPrevSet && !cutPhase) {
                for (int k = 0; k < 4; ++k)
                    f[i + 4 + k] = src[i + 4 + k] < 0 ? -std::fabs(pairPrev[k]) : std::fabs(pairPrev[k]);
                mapped = 4;
            } else if (cutPhase && outputSize[0] > 0 && eyes[0].valid && eyes[0].eyeSize[0] > 0) {
                // the cut: last frame's colour is ACC's DLSS output, at the output size whatever the cut (room_plan.h)
                const float prev[4] = {src[i + 4], src[i + 5], src[i + 6], src[i + 7]};
                float rule[4];
                cut_prev_screen_rule(prev, outputSize[0], eyes[0].eyeSize[0], rule);
                for (int k = 0; k < 4; ++k)
                    f[i + 4 + k] = rule[k];
                mapped = 4;
            } else {
                for (size_t k = i + 4; k < i + 8; ++k) {
                    double m = 0;
                    if (src[k] != 0 && map_value(valueMap.entries, src[k], m, 2e-6)) {
                        f[k] = static_cast<float>(m);
                        ++mapped;
                    }
                }
            }
            t.patched = true;
            if (pairParamsLogged < 4) {
                ++pairParamsLogged;
                simqvfr::logf("acc api focus: %s: translucency parameters at [%zu]: HZB UV factors %.6f %.6f -> %.6f %.6f; "
                              "previous screen %.6f %.6f %.6f %.6f -> %.6f %.6f %.6f %.6f (%d of 4 mapped)",
                              cutPhase ? "the cut" : "the focus pair", i / 4, src[i], src[i + 1], f[i], f[i + 1], src[i + 4],
                              src[i + 5], src[i + 6], src[i + 7], f[i + 4], f[i + 5], f[i + 6], f[i + 7], mapped);
            }
            break;
        }
        if (t.patched) {
            const UINT bytes = static_cast<UINT>(f.size() * 4);
            D3D11_BUFFER_DESC have{};
            if (t.buffer)
                t.buffer->GetDesc(&have);
            if (!t.buffer || have.ByteWidth != bytes) {
                t.buffer.Reset();
                const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
                    t.patched = false;
            }
            if (t.buffer && t.patched) {
                context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, f.data(), 0, 0);
                t.data = f;
                ++pairParamsWrites;
            }
        }
    }
    if (!t.patched || !t.buffer)
        return b;
    ++pairParamsSwaps[cutPhase ? 1 : 0];
    return t.buffer.Get();
}

// The focus pair's glass history: a copy of the focus views' scene colour (frameColourTwin), made once a frame at the
// first two-eye draw reading ACC's previous DLSS output, laid out as pairPrev assumes (the pair from 0).
ComPtr<ID3D11Texture2D> pairHistory;

ComPtr<ID3D11ShaderResourceView> pairHistorySrv;

uint64_t pairHistoryFrame = ~0ull;

unsigned long long pairHistoryUses = 0;

unsigned pairHistoryLogged = 0;

ID3D11Texture2D* pairPostHistory = nullptr;  // this two-eye draw's: the post set's twin of ACC's DLSS output

std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> postHistorySrvs;

unsigned long long postHistoryUses = 0;

ID3D11ShaderResourceView* post_history_srv(ID3D11Texture2D* t) {
    ComPtr<ID3D11ShaderResourceView>& v = postHistorySrvs[t];
    if (!v) {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) || FAILED(device->CreateShaderResourceView(t, nullptr, &v)))
            return nullptr;
        static unsigned logged = 0;
        if (logged++ < 2)
            simqvfr::logf("acc api focus: the focus pair's glass history: the focus views' previous DLSS output %ux%u "
                          "(format %d), the shown size %dx%d from 0", d.Width, d.Height, static_cast<int>(d.Format), outW, outH);
    }
    ++postHistoryUses;
    return v.Get();
}

ID3D11ShaderResourceView* pair_history_srv() {
    if (!frameColourTwin)
        return nullptr;
    D3D11_TEXTURE2D_DESC d{};
    frameColourTwin->GetDesc(&d);
    D3D11_TEXTURE2D_DESC have{};
    if (pairHistory)
        pairHistory->GetDesc(&have);
    if (!pairHistory || have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) {
        pairHistory.Reset();
        pairHistorySrv.Reset();
        D3D11_TEXTURE2D_DESC td = d;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.SampleDesc = {1, 0};
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        if (d.SampleDesc.Count != 1 || FAILED(device->CreateTexture2D(&td, nullptr, &pairHistory)) ||
            FAILED(device->CreateShaderResourceView(pairHistory.Get(), nullptr, &pairHistorySrv))) {
            pairHistory.Reset();
            pairHistorySrv.Reset();
            return nullptr;
        }
        pairHistoryFrame = ~0ull;
    }
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (pairHistoryFrame != now) {
        pairHistoryFrame = now;
        flush_batch(4);  // the focus views' recorded draws into it first
        hooks::Bypass through;
        simqvfr::copy_region(context1, pairHistory.Get(), 0, 0, 0, 0, frameColourTwin.Get(), 0, nullptr, "api_focus.cpp:3699");
        if (pairHistoryLogged++ < 2)
            simqvfr::logf("acc api focus: the focus pair's glass history: the focus views' scene colour %ux%u (format %d) "
                          "in place of ACC's previous DLSS output's twin", d.Width, d.Height, static_cast<int>(d.Format));
    }
    ++pairHistoryUses;
    return pairHistorySrv.Get();
}

PtrMap<ID3D11Buffer*, TwinCb> twinCbs;

std::vector<float> cbScratch;

LightGrid drawGrid;  // the draw being made again binds a light grid's parameters (focus_cb sets it)

// The grid each game parameter buffer held when last rewritten for an eye: a buffer rewritten earlier in the frame for
// that eye is bound again as it was (focus_cb's early return), and its grid must come with it (2026-11-24 14:35: the
// right eye's reflection environment pass found "no grid in its parameters" and kept the eye's grid; its pit-wall posts
// lit as in no other view).
PtrMap<ID3D11Buffer*, LightGrid> cbGrids[2];

unsigned gridLogged = 0;

// ForwardLightData's grid in `src` (eye `e`'s, as the game wrote it: NumGridCells at .w of one vector, CulledGridSize
// x, y, z in the next, LightGridPixelSizeShift in the one after): the focus view's grid written into `f` (the rewritten
// copy) at the same place. Each focus cell takes one eye cell's lists (the one under its centre), so the focus cells
// are small against the eye's (about a quarter of one in eye pixels, at least 4 px): few pixels near an eye cell's
// edge get its neighbour's. False: none in it.
bool patch_light_grid(const std::vector<float>& src, std::vector<float>& f, int e, LightGrid& g) {
    if (cutPhase || e < 0 || e > 1 || !focusW || !focusH || src.size() != f.size())
        return false;
    const double ew = eyes[e].eyeSize[0], eh = eyes[e].eyeSize[1];
    // Every copy: a two-eye (instanced) draw holds both eyes' (UE's Shared.Forward at float 0, ForwardISR at 160, each
    // eye's shader picking its own: 2026-11-27, the right focus view read the eye's grid sizes against our focus grid,
    // the glass's reflection-capture lists from the wrong cells).
    g.blocks = 0;
    for (size_t i = 0; i + 12 <= src.size(); i += 4) {
        uint32_t u[12];
        std::memcpy(u, &src[i], sizeof(u));
        const uint32_t cells = u[3], gx = u[4], gy = u[5], gz = u[6], shift = u[8];
        if (shift < 3 || shift > 8 || gx < 1 || gx > 512 || gy < 1 || gy > 512 || gz < 1 || gz > 128 ||
            cells != gx * gy * gz)
            continue;
        const uint32_t cellPx = 1u << shift;
        if (gx != static_cast<uint32_t>(std::ceil(ew / cellPx)) || gy != static_cast<uint32_t>(std::ceil(eh / cellPx)))
            continue;
        g.found = true;
        g.shift = shift;
        g.eye[0] = gx;
        g.eye[1] = gy;
        g.eye[2] = gz;
        const double density = focusW / (ew * config.box);  // focus pixels per eye pixel
        uint32_t focusBits = shift;
        while (focusBits > 2 && (1u << focusBits) > density * cellPx / 4)
            --focusBits;
        g.focusShift = focusBits;
        const uint32_t focusCell = 1u << focusBits;
        g.focus[0] = (static_cast<uint32_t>(focusW) + focusCell - 1) / focusCell;
        g.focus[1] = (static_cast<uint32_t>(focusH) + focusCell - 1) / focusCell;
        uint32_t o[12];
        std::memcpy(o, &f[i], sizeof(o));
        std::memcpy(o, u, sizeof(o));  // the grid's three vectors as the game wrote them, then the focus view's values
        o[3] = g.focus[0] * g.focus[1] * gz;
        o[4] = g.focus[0];
        o[5] = g.focus[1];
        o[8] = focusBits;
        std::memcpy(&f[i], o, sizeof(o));
        ++g.blocks;
        i += 8;  // (past this copy's three vectors)
    }
    return g.blocks > 0;
}

std::unordered_map<ID3D11Resource*, FocusGrid> focusGrids[2];  // per eye, by the game's grid buffer

ComPtr<ID3D11ComputeShader> gridCs;

ComPtr<ID3D11Buffer> gridParams;

unsigned long long gridRemaps = 0;

// Development A/B (Ctrl+Alt+G): the focus grid made again at every use, not once a frame per eye and buffer (the left
// focus view's glass reflections, dump 4363: is a grid buffer refilled between our first use and the reflection pass?)
bool gridEveryUse = false;

unsigned gridUseLogged = 0;

LightGrid lastGrid;  // the last grid remapped (tests)

// Eye `e`'s NumCulledLightsGrid (the game's view `eyeGrid`, 2 entries a cell) as the focus view's grid of `g.focus`
// cells: each focus cell takes the eye cell under its centre (the lists themselves, CulledLightDataGrid, are the eye's).
// Made once a frame. Null: not a buffer we can remap (the game's then stays).

ID3D11ShaderResourceView* focus_grid_srv(ID3D11ShaderResourceView* eyeGrid, int e, const LightGrid& g) {
    float gridMin[2], gridEye[2];
    drawn_eye(e, gridMin, gridEye);  // the eye's pixels its grid was culled for (R2's cut: the cut's)
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    eyeGrid->GetDesc(&vd);
    if (vd.ViewDimension != D3D11_SRV_DIMENSION_BUFFER && vd.ViewDimension != D3D11_SRV_DIMENSION_BUFFEREX)
        return nullptr;
    const UINT elements = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? vd.Buffer.NumElements : vd.BufferEx.NumElements;
    UINT bytes = 0;
    switch (vd.Format) {
        case DXGI_FORMAT_R32_UINT: bytes = 4; break;
        case DXGI_FORMAT_R16_UINT: bytes = 2; break;
        default: break;
    }
    // Diagnostics: a grid found in the parameters but its buffer not taken (the focus views then index the eye's grid
    // with their own pixels: the wrong cells; 2026-11-24 13:30, the pit-wall posts lit white in the focus views)
    // Entries a cell: UE's two (count, offset), or four with the reflection captures' section after the lights' (2026-11-24
    // 13:58: 64000 R32_UINT for 16000 cells; two sections, not interleaved: the dumped grid, 2026-11-25). The
    // light lists themselves (128 a cell) are not the grid.
    const UINT eyeCells = g.eye[0] * g.eye[1] * g.eye[2];
    const UINT stride = eyeCells && elements % eyeCells == 0 ? elements / eyeCells : 0;
    if ((stride != 2 && stride != 4) || !bytes) {
        static unsigned refusedLogged = 0;
        if (refusedLogged++ < 4)
            simqvfr::logf("acc api focus: eye %d's light grid %ux%ux%u found in the parameters, but the bound buffer view has "
                          "%u elements (format %d), not %u: the eye's grid stays", e, g.eye[0], g.eye[1], g.eye[2], elements,
                          static_cast<int>(vd.Format), eyeCells * 2);
        return nullptr;
    }
    ComPtr<ID3D11Resource> res;
    eyeGrid->GetResource(&res);
    // Development (Ctrl+Alt+D): the eye's grid buffer as it is, raw, once per eye a dump frame: its layout (two entries
    // a cell for both eyes, or four for one) read from the numbers, offline.
    static uint64_t gridDumped[2] = {~0ull, ~0ull};
    if (dumpNow && gridDumped[e] != fs.frame && res) {
        gridDumped[e] = fs.frame;
        D3D11_BUFFER_DESC bd{};
        static_cast<ID3D11Buffer*>(res.Get())->GetDesc(&bd);
        D3D11_BUFFER_DESC sd = bd;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.StructureByteStride = 0;
        ComPtr<ID3D11Buffer> staging;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(device->CreateBuffer(&sd, nullptr, &staging))) {
            context1->CopyResource(staging.Get(), res.Get());
            if (SUCCEEDED(context1->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(fs.frame) + L"-grid-eye" +
                                                        std::to_wstring(e) + L".bin");
                if (FILE* f = open_write(path.c_str(), L"wb")) {
                    fwrite(m.pData, 1, bd.ByteWidth, f);
                    fclose(f);
                }
                context1->Unmap(staging.Get(), 0);
                simqvfr::logf("acc api focus: dump: eye %d's light grid buffer %u bytes (view: first element %u, %u elements, "
                              "format %d; the parameters' grid %ux%ux%u, cells of %u px)", e, bd.ByteWidth,
                              vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? vd.Buffer.FirstElement : vd.BufferEx.FirstElement,
                              elements, static_cast<int>(vd.Format), g.eye[0], g.eye[1], g.eye[2], 1u << g.shift);
            }
        }
    }
    FocusGrid& fg = focusGrids[e][res.Get()];
    const uint32_t cells = g.focus[0] * g.focus[1] * g.eye[2];
    if (!fg.buffer || fg.cells != cells || fg.format != vd.Format || fg.stride != stride) {
        fg = FocusGrid{};
        fg.stride = stride;
        const D3D11_BUFFER_DESC bd = {cells * stride * bytes, D3D11_USAGE_DEFAULT,
                                      D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = vd.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = cells * stride;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = vd.Format;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = cells * stride;
        if (FAILED(device->CreateBuffer(&bd, nullptr, &fg.buffer)) ||
            FAILED(device->CreateShaderResourceView(fg.buffer.Get(), &sd, &fg.srv)) ||
            FAILED(device->CreateUnorderedAccessView(fg.buffer.Get(), &ud, &fg.uav))) {
            fg = FocusGrid{};
            return nullptr;
        }
        fg.cells = cells;
        fg.format = vd.Format;
        if (gridLogged < 2) {
            ++gridLogged;
            simqvfr::logf("acc api focus: eye %d's light grid %ux%ux%u (cells of %u px) given to the focus view as %ux%ux%u "
                          "(cells of %u px)", e, g.eye[0], g.eye[1], g.eye[2], 1u << g.shift, g.focus[0], g.focus[1], g.eye[2],
                          1u << g.focusShift);
        }
    }
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (gridUseLogged < 24) {  // which buffer each eye's passes read, in order, the first frames: shared or not
        ++gridUseLogged;
        simqvfr::logf("acc api focus: grid use: frame %llu eye %d buffer %p%s", static_cast<unsigned long long>(now), e,
                      static_cast<void*>(res.Get()), fg.frame == now ? " (made already this frame)" : "");
    }
    if (fg.frame == now && !gridEveryUse)
        return fg.srv.Get();
    if (!gridCs) {
        static const char kCs[] = R"(
Buffer<uint> EyeGrid : register(t0);
RWBuffer<uint> FocusGrid : register(u0);
cbuffer P : register(b0) { uint4 Focus; uint4 Eye; float4 Map; float4 Size; };  // focus x, y, z, shift; eye x, y, shift, stride
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint n = Focus.x * Focus.y * Focus.z;
    if (id.x >= n)
        return;
    uint fx = id.x % Focus.x, fy = (id.x / Focus.x) % Focus.y, z = id.x / (Focus.x * Focus.y);
    float cellPx = (float)(1u << Focus.w);
    float2 p = min((float2(fx, fy) + 0.5) * cellPx, Size.xy - 0.5);  // the focus cell's centre, focus pixels
    float2 eye = clamp((p / Size.xy * Map.xy + Map.zw) * Size.zw, 0, Size.zw - 1);  // the eye pixel there
    uint2 ec = min((uint2)eye >> Eye.z, Eye.xy - 1);
    uint ei = (z * Eye.y + ec.y) * Eye.x + ec.x;
    // UE's layout, two entries (count, start) a cell, in sections of NumGridCells cells: the lights', then (four
    // entries a cell in all) the reflection captures', read at (NumGridCells + cell) * 2. Not four a cell interleaved
    // (2026-11-25: read that way the reflection pass's lists were scrambled in 32-px tiles in the focus views).
    uint eyeN = Eye.x * Eye.y * Focus.z;
    for (uint s = 0; s < Eye.w / 2; ++s) {
        FocusGrid[(s * n + id.x) * 2] = EyeGrid[(s * eyeN + ei) * 2];
        FocusGrid[(s * n + id.x) * 2 + 1] = EyeGrid[(s * eyeN + ei) * 2 + 1];
    }
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC pd = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_focus_grid", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &gridCs)) ||
            FAILED(device->CreateBuffer(&pd, nullptr, &gridParams))) {
            gridCs.Reset();
            return nullptr;
        }
    }
    double sx, sy, bx, by;
    focus_to_eye_uv(e, sx, sy, bx, by);
    struct {
        uint32_t focus[4], eye[4];
        float map[4], size[4];
    } prm = {{g.focus[0], g.focus[1], g.eye[2], g.focusShift},
             {g.eye[0], g.eye[1], g.shift, stride},
             {static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(bx), static_cast<float>(by)},
             {static_cast<float>(focusW), static_cast<float>(focusH), gridEye[0], gridEye[1]}};
    context1->UpdateSubresource(gridParams.Get(), 0, nullptr, &prm, 0, 0);
    simqvfr::StateGuard guard(context1.Get());  // the game's compute state back
    ID3D11ShaderResourceView* in = eyeGrid;
    ID3D11UnorderedAccessView* none[8] = {};
    ID3D11UnorderedAccessView* out[8] = {fg.uav.Get()};
    ID3D11Buffer* cb = gridParams.Get();
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShader(gridCs.Get(), nullptr, 0);
    context1->CSSetShaderResources(0, 1, &in);
    context1->CSSetUnorderedAccessViews(0, 8, out, nullptr);
    context1->CSSetConstantBuffers(0, 1, &cb);
    context1->Dispatch((cells + 63) / 64, 1, 1);
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    fg.eyeSrv = eyeGrid;
    fg.frame = now;
    lastGrid = g;
    ++gridRemaps;
    ++totals.gridRemaps;
    return fg.srv.Get();
}

// The draw's shader inputs `srvs` (n of them, twins already in `out`): the eye's light grid replaced by the focus view's.
void swap_light_grid(ID3D11ShaderResourceView* const* srvs, ID3D11ShaderResourceView** out, int n, int e) {
    // Diagnostics (the right focus view's pit-wall posts, 2026-11-24: only the left eye's grid was ever taken): per eye,
    // a few draws binding a grid-sized buffer (64000 or 32000 entries), with what the redraw made of them.
    static unsigned probeLogged[2] = {0, 0};
    if ((e == 0 || e == 1) && probeLogged[e] < 4) {
        std::string list;
        for (int i = 0; i < n; ++i) {
            if (!srvs[i])
                continue;
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            srvs[i]->GetDesc(&vd);
            if (vd.ViewDimension != D3D11_SRV_DIMENSION_BUFFER && vd.ViewDimension != D3D11_SRV_DIMENSION_BUFFEREX)
                continue;
            const UINT el = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? vd.Buffer.NumElements : vd.BufferEx.NumElements;
            if (el != 64000 && el != 32000)
                continue;
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            char one[96];
            std::snprintf(one, sizeof(one), " t%d %u elements f%d buffer %p;", i, el, static_cast<int>(vd.Format), r.Get());
            list += one;
        }
        if (!list.empty()) {
            ++probeLogged[e];
            simqvfr::logf("acc api focus: grid probe eye %d frame %llu: grid in the parameters %s; grid-sized buffers:%s", e,
                          static_cast<unsigned long long>(fs.frame), drawGrid.found ? "yes" : "NO", list.c_str());
        }
    }
    if (!drawGrid.found)
        return;
    for (int i = 0; i < n; ++i)
        if (srvs[i] && out[i] == srvs[i])
            if (ID3D11ShaderResourceView* t = focus_grid_srv(srvs[i], e, drawGrid))
                out[i] = t;
}

// The two-eye draws (UE's instanced stereo: the translucency, lit forward) bind both eyes' ForwardLightData and grids;
// only their Views were made the focus views' (2026-11-26: the grandstand glass, translucent, black and changing in the
// focus views alone, whatever the reflections' mode). Each parameter buffer holding a grid gets the focus views' grid
// (both eyes' focus views are the same size) and each eye's grid buffer the focus grid made from it.
struct PairGridCb {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull;
    bool grid = false;  // the buffer holds a grid (else the game's stays)
    LightGrid g;
};

std::unordered_map<ID3D11Buffer*, PairGridCb> pairGridCbs;

bool pairGridOn = true;  // Ctrl+Alt+Y (development builds): off for the A/B

unsigned long long pairGridSwaps = 0;

unsigned pairGridLogged = 0;

// The focus views' copy of parameter buffer `b` when it holds a light grid (its grid in `g`), else `b`.
ID3D11Buffer* pair_grid_cb(ID3D11Buffer* b, LightGrid* g) {
    if (!pairGridOn || cutPhase || !b)
        return b;
    const auto sh = shadows.find(b);
    if (sh == shadows.end())
        return b;
    PairGridCb& t = pairGridCbs[b];
    if (t.generation != sh->second.generation) {
        t.generation = sh->second.generation;
        std::vector<float> f = sh->second.floats;
        t.grid = patch_light_grid(sh->second.floats, f, 0, t.g);
        if (t.grid) {
            const UINT bytes = static_cast<UINT>(f.size() * 4);
            D3D11_BUFFER_DESC have{};
            if (t.buffer)
                t.buffer->GetDesc(&have);
            if (!t.buffer || have.ByteWidth != bytes) {
                t.buffer.Reset();
                const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
                    t.grid = false;
            }
            if (t.buffer)
                context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, f.data(), 0, 0);
        }
    }
    if (!t.grid || !t.buffer)
        return b;
    if (g)
        *g = t.g;
    return t.buffer.Get();
}

int pairGridSlot = -1;  // the slot the last two-eye draw's grid parameters were in (logged)

void pair_light_grid(ID3D11Buffer* const* game, ID3D11Buffer** out, int nCb, ID3D11ShaderResourceView* const* srvs,
                     ID3D11ShaderResourceView** srvOut, int nSrv) {
    if (!pairGridOn || cutPhase)
        return;
    LightGrid found;
    {  // slots 8-13 (the batched draws bind them from the game's context: stage_cbs swaps them by pair_grid_cb)
        ID3D11Buffer* rest[6] = {};
        context1->PSGetConstantBuffers(8, 6, rest);
        for (int i = 0; i < 6; ++i)
            if (rest[i]) {
                LightGrid g;
                if (pair_grid_cb(rest[i], &g) != rest[i]) {
                    found = g;
                    pairGridSlot = 8 + i;
                }
                rest[i]->Release();
            }
    }
    for (int i = 0; i < nCb; ++i) {
        if (!game[i] || out[i] != game[i])  // (a View already twinned)
            continue;
        LightGrid g;
        if (ID3D11Buffer* t = pair_grid_cb(game[i], &g); t != game[i]) {
            out[i] = t;
            found = g;
            pairGridSlot = i;
        }
    }
    if (!found.found)
        return;
    int swapped = 0;
    for (int i = 0; i < nSrv; ++i) {
        if (!srvs[i] || srvOut[i] != srvs[i])
            continue;
        ComPtr<ID3D11Resource> r;
        srvs[i]->GetResource(&r);
        for (int e = 0; e < 2; ++e)
            if (focusGrids[e].count(r.Get()))  // this eye's grid, as its per-eye passes bound it
                if (ID3D11ShaderResourceView* t = focus_grid_srv(srvs[i], e, found)) {
                    srvOut[i] = t;
                    ++swapped;
                    break;
                }
    }
    pairGridSwaps += swapped;
    if (pairGridLogged < 3) {
        ++pairGridLogged;
        simqvfr::logf("acc api focus: a two-eye draw binding a light grid (%ux%u, cells of %u px; parameters in b%d, %d "
                      "copies): the focus views' %ux%u, %d grid buffer%s given the focus grid", found.eye[0], found.eye[1],
                      1u << found.shift, pairGridSlot, found.blocks, found.focus[0], found.focus[1], swapped,
                      swapped == 1 ? "" : "s");
    }
}

std::unordered_map<uint64_t, RewriteOps> rewriteCache;

std::unordered_map<uint64_t, PooledCb> cbPool;

size_t cbPoolBytes = 0;  // the pool's contents (each held twice: our copy and the buffer)

uint64_t windowRewriteHits = 0, windowRewriteMisses = 0, windowPoolHits = 0, windowPoolUploads = 0;

double windowRewriteMs = 0, windowRecordMs = 0, windowExecuteMs = 0;

uint64_t hash_words(const void* data, size_t bytes, uint64_t seed) {
    uint64_t h = 1469598103934665603ull ^ seed;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < bytes; ++i)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// The screen-to-UV rule at `i` of `src` through eye `eye`'s clip remap backwards, into `out`.
void screen_rule(const float* src, size_t i, int eye, float* out) {
    const simqvfr::ClipRemap r = cutPhase ? simqvfr::ClipRemap{} : eyes[eye].now;
    const double sx = src[i], sy = src[i + 1], ox = src[i + 2], oy = src[i + 3];
    out[i] = static_cast<float>(sx / r.a);
    out[i + 1] = static_cast<float>(sy / r.c);
    out[i + 2] = static_cast<float>(ox - sx * r.b / r.a);
    out[i + 3] = static_cast<float>(oy - sy * r.d / r.c);
}

BoxDraw drawBox;  // the draw being made again (reissue_eye_draw sets it, focus_cb reads it)

// The DrawRectangle's UV rule at `at` (UVScaleBias) written into `dst`, and its position scale (PosScaleBias.xy, at - 4)
// and InvTargetSize.xy (at + 4) put back as ACC wrote them, so the rectangle covers the viewport we set, whole. The
// value map took the eye's width (2076) to the focus view's (1454) in one and, as half the eye-pair buffer (4152 / 2),
// to half the focus pair's (2912 / 2 = 1456) in the other: the rectangle covered 1454/1456 of the viewport, the colour
// was read 1456/1454 too far along it, 4-7 px at the focus views (2026-11-25 dump 5583, measured against the tone
// pass's input), and their right edge showed the gap and the next view's left edge: the thin line of another picture.
void set_rect_rule(const float* src, float* dst, int at) {
    std::memcpy(&dst[at], drawBox.rectUv, sizeof(drawBox.rectUv));
    if (at >= 4) {
        dst[at - 4] = src[at - 4];
        dst[at - 3] = src[at - 3];
        dst[at + 4] = src[at + 4];
        dst[at + 5] = src[at + 5];
    }
}

unsigned boxLogged = 0;

int eyeScreenLogged = -1;  // -1: not yet; else what was last logged

bool find_box_draw(ID3D11Buffer* const* vs, ID3D11Buffer* const* ps, int n, int e, BoxDraw& out) {
    const double nearPlane = eyes[e].proj[14];
    struct At {
        ID3D11Buffer* buffer;
        const float* m;
        int at;
    };
    At toClip[8], fromSv[8];
    int nClip = 0, nSv = 0;
    for (int stage = 0; stage < 2; ++stage)
        for (int k = 0; k < n; ++k) {
            ID3D11Buffer* b = (stage == 0 ? vs : ps)[k];
            const auto s = b ? shadows.find(b) : shadows.end();
            if (s == shadows.end() || s->second.floats.size() < 16 || shadow_view(s->second))
                continue;
            const std::vector<float>& f = s->second.floats;
            for (size_t i = 0; i + 16 <= f.size(); i += 4) {
                if (stage == 0 && nClip < 8 && fv::to_clip_shape(&f[i], nearPlane))
                    toClip[nClip++] = {b, &f[i], static_cast<int>(i)};
                else if (stage == 1 && nSv < 8 && fv::from_sv_depth_shape(&f[i], nearPlane))
                    fromSv[nSv++] = {b, &f[i], static_cast<int>(i)};
            }
        }
    for (int i = 0; i < nClip; ++i)
        for (int j = 0; j < nSv; ++j)
            if (fv::box_matrices_pair(toClip[i].m, fromSv[j].m, eyes[e].eyeRectMin, eyes[e].eyeSize)) {
                out.toClip = toClip[i].buffer;
                out.fromSv = fromSv[j].buffer;
                out.toClipAt = toClip[i].at;
                out.fromSvAt = fromSv[j].at;
                return true;
            }
    return false;
}

// The box matrices of `src` (at `toClipAt` / `fromSvAt`, -1: none) for eye `eye`'s focus view, into `out`.
void apply_box_matrices(const float* src, float* out, int eye, int toClipAt, int fromSvAt) {
    const EyeFocus& ef = eyes[eye];
    const simqvfr::ClipRemap remap = cutPhase ? simqvfr::ClipRemap{} : ef.viewRemap;
    if (toClipAt >= 0)
        fv::to_clip_for_focus(src + toClipAt, remap, out + toClipAt);
    if (fromSvAt >= 0) {
        const float fmin[2] = {static_cast<float>(focus_x0(eye)), 0};
        const float fsize[2] = {static_cast<float>(focusW), static_cast<float>(focusH)};
        fv::from_sv_depth_for_focus(src + fromSvAt, remap, ef.eyeRectMin, ef.eyeSize, fmin, fsize, out + fromSvAt);
    }
}

std::unordered_map<ID3D11Buffer*, EyeLayoutView> eyeLayoutViews;

std::vector<float> eyeLayoutScratch;

std::unordered_set<ID3D11Resource*> maskTextures;  // this frame's mask passes' targets (the shadow mask)

// The deferred light's twin whose contact-shadow march reads the EYE's depth and GBuffer through the eye's own View
// (dxbc::add_eye_march; 2026-11-26 dumps 5393/5761: inside the focus twin the march could not reach occluders outside
// the box, the roof header over the dash, and crossed into the other focus view's depth). Null: none (code not kept,
// or the patch refused).
std::unordered_map<ID3D11PixelShader*, ComPtr<ID3D11PixelShader>> eyeMarchPs;

unsigned eyeMarchLogged = 0;

// The focus views' leaf edges, percent of the eye's coarseness (leaf_twin below), by kind of draw: [0] instanced
// foliage (ACC's trees: many copies a draw), [1] the rest (fences, grilles: single meshes). Off since 2.0.1 (the
// setting went: no ini key, no switch); the twin code stays, the position twins are built on it.
int leafMipPercent[2] = {0, 0};

// The leaf-edge twin and its bias's buffer (whole target) bound, the game's buffer in that slot kept; false: none

uint64_t maskTexturesFrame = ~0ull;

unsigned screenLightLogged = 0;

PhaseSet otherPhase;

unsigned postPhaseLogged = 0;

void swap_set(PhaseSet& o, bool flush) {
    if (flush)
        flush_batch(4);  // recorded draws hold the views being swapped
    std::swap(twinTextures, o.twinTextures);
    std::swap(mipTwinEye, o.mipTwinEye);
    std::swap(rtvTwins, o.rtvTwins);
    std::swap(dsvTwins, o.dsvTwins);
    std::swap(srvTwins, o.srvTwins);
    std::swap(uavTwins, o.uavTwins);
    std::swap(twinViews, o.twinViews);
    std::swap(twinViewOf, o.twinViewOf);
    std::swap(eyeLayoutViews, o.eyeLayoutViews);
    std::swap(twinCbs, o.twinCbs);
    if (rtTrimsOn) {
        swap_value_maps(valueMap, o.valueMap);
        ++rtTrimSwaps;
    } else {
        std::swap(valueMap, o.valueMap);
    }
    std::swap(focusW, o.w);
    std::swap(focusH, o.h);
}

void swap_phase() {
    swap_set(otherPhase);
    postPhase = !postPhase;
}

}  // namespace api_focus_impl

}  // namespace acc
