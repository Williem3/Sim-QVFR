// AC Evo's auto exposure under live eyes. ACE's histogram (cs 580dc55e80727863) meters mip `mipLevel` (row 1.x) of
// the colour by thread id over `resolution` (0.zw), the flags at threadId / the launch resolution (the eyes' twin's
// divisor, pad 1.zw); histogramAverage (cs dfb314944c242179) takes pixelCount (0.x) less the skipped pixels as the
// percentile window's count. Live, the region is metered at the same mip of a smaller picture, each texel covering
// 1 / share more angle. Both switches are [experiment] keys, read live (the fix 1 by default, the log 0):
//  - ace_live_exposure_fix: the rules meter k = round(log2(1 / share)) levels finer (the core's MIP_FINER), with the
//    resolution and the flags divisor x 2^k and pixelCount x 4^k;
//  - ace_live_exposure_log: once a second a line with both passes' rows, the skipped count before histogramAverage
//    resets it, and its 1x1 luminance and exposure (the core's dispatch probes).
// (recon: ace/four-views-live-exposure)
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../mod_api/mod_api.h"
#include "live_constants.h"

namespace ace {

inline constexpr uint64_t kHistogramCs = 0x580dc55e80727863ull, kHistogramAverageCs = 0xdfb314944c242179ull;

// The rules handed to the core: kLiveConstRules as they are (fix off), or with the histogram's resolution FINER_X/Y,
// its flags divisor's pad x 2^k after the COPY, its mip MIP_FINER (from colorTex, t0), and histogramAverage's
// pixelCount FINER_AREA.
inline std::vector<LiveConstRule> live_rules(bool exposureFix) {
    std::vector<LiveConstRule> out;
    out.reserve(kLiveConstRuleCount + 2);
    for (size_t i = 0; i < kLiveConstRuleCount; ++i) {
        LiveConstRule r = kLiveConstRules[i];
        const bool hist = exposureFix && r.stage == kRuleCs && r.shader == kHistogramCs;
        const bool avg = exposureFix && r.stage == kRuleCs && r.shader == kHistogramAverageCs;
        if (hist && r.op == kRuleX) r.op = kRuleFinerX, r.pass = "histogram: resolution.x at the finer mip";
        if (hist && r.op == kRuleY) r.op = kRuleFinerY, r.pass = "histogram: resolution.y at the finer mip";
        if (avg && r.op == kRuleArea) r.op = kRuleFinerArea, r.pass = "histogramAverage: pixelCount at the finer mip";
        out.push_back(r);
        if (hist && r.op == kRuleCopy) {  // (after the COPY: the pad, the launch resolution, at the finer mip too)
            out.push_back({kRuleCs, kHistogramCs, 0, 2, 1, 4 | 8, kRuleFiner, kRuleU, "histogram: pad x 2^k"});
            out.push_back(
                {kRuleCs, kHistogramCs, 0, 2, 1, 1, kRuleMipFiner, kRuleU, "histogram: mipLevel - k (colorTex t0)", 0});
        }
    }
    return out;
}

// The probes: histogram rows 0-1; histogramAverage rows 0-2, the skipped counter (u2) before it, the luminance (u1)
// and exposure (u3) after it.
inline std::vector<SqvfrDispatchProbe> exposure_probes() {
    SqvfrDispatchProbe h{sizeof(SqvfrDispatchProbe),          0, kHistogramCs, 0, 2, SQVFR_PROBE_NONE,
                         {SQVFR_PROBE_NONE, SQVFR_PROBE_NONE}};
    SqvfrDispatchProbe a{sizeof(SqvfrDispatchProbe), 0, kHistogramAverageCs, 0, 3, 2, {1, 3}};
    return {h, a};
}

inline float as_float(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
// One line for a round's shots (the histogram's and histogramAverage's, either may be missing): what the eyes'
// dispatches read (the game's values in brackets where the rules changed them), the skipped pixels, the outputs.
// The shots are shots[0].size bytes apart; each is read as far as its own size (the rest 0).
inline std::string exposure_line(const SqvfrDispatchProbeShot* shots, uint32_t count) {
    SqvfrDispatchProbeShot hs{}, as{};
    const SqvfrDispatchProbeShot *h = nullptr, *a = nullptr;
    const uint32_t stride = count && shots ? shots[0].size : 0;
    for (uint32_t i = 0; stride >= offsetof(SqvfrDispatchProbeShot, got) && i < count; ++i) {
        const auto* at = reinterpret_cast<const uint8_t*>(shots) + static_cast<size_t>(i) * stride;
        SqvfrDispatchProbeShot one{};
        std::memcpy(&one, at, stride < sizeof(one) ? stride : sizeof(one));
        if (one.probe == 0)
            hs = one, h = &hs;
        else
            as = one, a = &as;
    }
    std::string line = "ace live exposure:";
    char one[320];
    const SqvfrDispatchProbeShot* any = h ? h : a;
    if (!any) return line + " no shot";
    if (any->liveW)
        std::snprintf(one, sizeof(one), " live %ux%u of %ux%u (share %.3f), finer k %u (histogram) %u (average)%s;",
                      any->liveW, any->liveH, any->launchW, any->launchH,
                      static_cast<double>(any->liveW) / (any->launchW ? any->launchW : 1), h ? h->finer : 0,
                      a ? a->finer : 0, h && a && h->finer != a->finer ? " DIFFER: the count doesn't match" : "");
    else
        std::snprintf(one, sizeof(one), " the launch size;");
    line += one;
    if (h && (h->got & 1)) {
        const uint32_t* e = h->eyes;
        const uint32_t* g = h->game;
        std::snprintf(one, sizeof(one),
                      " histogram (frame %llu, groups %ux%u): resolution %ux%u (game %ux%u), mipLevel %u (game %u), "
                      "useFlagsBuffer %u, flags divisor %ux%u, log range %.3f + 1/%.4f;",
                      static_cast<unsigned long long>(h->frame), h->groups[0], h->groups[1], e[2], e[3], g[2], g[3],
                      e[4], g[4], e[5], e[6], e[7], as_float(e[0]), as_float(e[1]));
        line += one;
    } else {
        line += h ? " histogram: rows not read;" : " histogram: no shot;";
    }
    if (a && (a->got & 1)) {
        const uint32_t* e = a->eyes;
        const uint32_t skipped = a->before[0];
        std::snprintf(one, sizeof(one),
                      " histogramAverage (frame %llu): pixelCount %u (game %u), skipped %s%u -> metered %u, low %.3f "
                      "high %.3f, speed up %.3f down %.3f, average %.4f-%.4f, exposure key %.4f;",
                      static_cast<unsigned long long>(a->frame), e[0], a->game[0], (a->got & 2) ? "" : "(not read) ",
                      skipped, (a->got & 2) && e[0] > skipped ? e[0] - skipped : e[0], as_float(e[7]), as_float(e[8]),
                      as_float(e[3]), as_float(e[4]), as_float(e[5]), as_float(e[6]), as_float(e[9]));
        line += one;
    } else {
        line += a ? " histogramAverage: rows not read;" : " histogramAverage: no shot;";
    }
    if (a && (a->got & 12)) {
        std::snprintf(one, sizeof(one), " luminance %s%.5f, exposure %s%.5f", (a->got & 4) ? "" : "(not read) ",
                      as_float(a->after[0]), (a->got & 8) ? "" : "(not read) ", as_float(a->after[1]));
        line += one;
    } else {
        line += " outputs not read";
    }
    return line;
}

}  // namespace ace
