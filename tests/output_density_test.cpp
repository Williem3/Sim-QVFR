// Offline check of the output density (quad/output_density.h): the composed output at the focus views' density, capped
// by the runtime's largest image and [quad] output_density_max, in steps that hold still, the chain rounded up.
#include <algorithm>
#include <cmath>
#include <iterator>

#include "quad/fixed_output.h"
#include "quad/output_density.h"
#include "quad/qvfr_settings.h"
#include "test_util.h"

using namespace simqvfr;

namespace {

bool near_(double a, double b) { return std::abs(a - b) < 1e-9; }

// Development's output sizes (f73cb452), copied as they were: the oracle for every runtime without wmr fixed output.
namespace dev {
uint32_t image_max(uint32_t max) { return std::min(max ? max : 16384u, 16384u); }
uint32_t eye_max_width(uint32_t maxW, bool slices) { return image_max(maxW) / (slices ? 1 : 2); }
uint32_t eye_max_height(uint32_t maxH) { return image_max(maxH); }
bool eyes_in_slices(uint32_t nativeW, uint32_t maxW) { return nativeW && 2ull * nativeW > image_max(maxW); }
double cap(uint32_t nativeW, uint32_t nativeH, uint32_t maxW, uint32_t maxH, int maxPercent, bool slices) {
    double c = std::max(1.0, maxPercent / 100.0);
    if (nativeW) c = std::min(c, static_cast<double>(eye_max_width(maxW, slices)) / nativeW);
    if (nativeH) c = std::min(c, static_cast<double>(eye_max_height(maxH)) / nativeH);
    return std::max(1.0, c);
}
double chain_scale(double scale, double c) {
    c = std::max(1.0, c);
    return std::clamp(std::ceil(scale / 0.25 - 1e-9) * 0.25, 1.0, c);
}
int32_t pixels(uint32_t native, double scale) {
    return static_cast<int32_t>(std::max<long>(std::lround(native * scale), 1));
}
struct Chain {
    double cap, want, chainScale;
    uint32_t eyeW, eyeH;
    bool slices;
};
// views4_output_chain at f73cb452.
Chain chain(uint32_t nativeW, uint32_t nativeH, uint32_t maxW, uint32_t maxH, int percent, double vramCap,
            double density, double target, bool slicesAllowed) {
    Chain d{};
    d.slices = slicesAllowed && eyes_in_slices(nativeW, maxW);
    d.cap = cap(nativeW, nativeH, maxW, maxH, percent, d.slices);
    if (vramCap >= 1) d.cap = std::min(d.cap, vramCap);
    d.want = std::clamp(std::max(density, target), 1.0, d.cap);
    d.chainScale = chain_scale(d.want, d.cap);
    d.eyeW = static_cast<uint32_t>(pixels(nativeW, d.chainScale));
    d.eyeH = static_cast<uint32_t>(pixels(nativeH, d.chainScale));
    d.eyeW = std::min(d.eyeW, eye_max_width(maxW, d.slices));
    d.eyeH = std::min(d.eyeH, eye_max_height(maxH));
    return d;
}
// session.cpp's offered width (before the 64 floor) and offered_quad.cpp's composer eye at f73cb452.
uint32_t offer_width(uint32_t maxRectW, bool pair) { return maxRectW / (pair ? 2 : 1); }
uint32_t composer_eye_width(uint32_t nativeW, uint32_t maxW) { return maxW ? std::min(nativeW, maxW / 2) : nativeW; }
uint32_t composer_eye_height(uint32_t nativeH, uint32_t maxH) { return maxH ? std::min(nativeH, maxH) : nativeH; }
// session.cpp's per-view offer: the native size scaled, within [64, max] per axis.
OfferSize offer_view(uint32_t nativeW, uint32_t nativeH, double scaleW, double scaleH, uint32_t maxW, uint32_t maxH) {
    return {std::clamp(static_cast<uint32_t>(nativeW * scaleW), 64u, maxW),
            std::clamp(static_cast<uint32_t>(nativeH * scaleH), 64u, maxH)};
}
}  // namespace dev

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // A 35% box at 200% density: the focus views are 0.7 native widths over 0.35 of the FOV's tangents.
    const double eyeTan = 2.0, nativeW = 2000;
    check(std::abs(output_density_wanted(0.7 * nativeW, 0.35 * eyeTan, nativeW, eyeTan) - 2.0) < 1e-9,
          "wanted: 200% density gives two texels per native pixel");
    check(std::abs(output_density_wanted(0.35 * nativeW, 0.35 * eyeTan, nativeW, eyeTan) - 1.0) < 1e-9,
          "wanted: 100% density gives one");
    check(output_density_wanted(0, 1, nativeW, eyeTan) == 1 && output_density_wanted(100, 0, nativeW, eyeTan) == 1 &&
              output_density_wanted(100, 1, 0, eyeTan) == 1,
          "wanted: unknown inputs mean native");

    check(near_(output_density_cap(2000, 2000, 0, 0, 400), 4.0), "cap: no runtime limit, output_density_max 400%");
    check(near_(output_density_cap(2000, 2000, 10000, 8000, 400), 2.5),
          "cap: half the runtime's largest width (both eyes side by side in the chain)");
    check(near_(output_density_cap(2000, 2000, 16000, 3000, 400), 1.5), "cap: the runtime's largest height");
    check(near_(output_density_cap(2000, 2000, 16000, 8000, 150), 1.5), "cap: output_density_max 150%");
    check(near_(output_density_cap(2000, 2000, 16000, 8000, 100), 1.0), "cap: 100% is native, as before");
    check(near_(output_density_cap(2000, 2000, 1500, 1500, 400), 1.0), "cap: never below native");
    // LMU on SteamVR: a 5190 x 4168 eye, the runtime's largest image 16384 x 16384. The chain is two eyes
    // across: 200% made it 20760 wide, past what a texture can be, and the right eye was broken.
    const double lmu = output_density_cap(5190, 4168, 16384, 16384, 400);
    check(2 * std::lround(5190 * lmu) <= 16384 && lmu > 1.5, "cap: two eyes at the cap fit the runtime's largest image");
    check(2 * std::lround(5190 * output_density_cap(5190, 4168, 0, 0, 400)) <= 16384,
          "cap: with no runtime limit, the texture limit");
    check(output_eye_max_width(16384) == 8192 && output_eye_max_width(0) == 8192 && output_eye_max_width(40000) == 8192 &&
              output_eye_max_height(0) == 16384,
          "the chain's eye: half the largest width, at most the texture limit");
    // Varjo (LMU, a 4148 x 3556 eye, the runtime's largest image 4148 x 4148): side by side each eye got
    // 2074 px, half its width, and the headset showed it stretched. Two eyes don't fit across: one slice each.
    check(output_eyes_in_slices(4148, 4148) && output_eye_max_width(4148, true) == 4148 &&
              output_eye_max_width(4148) == 2074,
          "Varjo: two eyes don't fit across, so a slice each at the whole width");
    check(near_(output_density_cap(4148, 3556, 4148, 4148, 400, true), 1.0) &&
              std::lround(4148 * output_density_cap(4148, 3556, 4148, 4148, 400, true)) == 4148,
          "Varjo: in slices the eye is the native width");
    check(near_(output_density_cap(2000, 2000, 10000, 8000, 400, true), 4.0),
          "cap: in slices, the runtime's whole width per eye");
    check(!output_eyes_in_slices(5190, 16384) && !output_eyes_in_slices(3172, 6344) &&
              !output_eyes_in_slices(2000, 0) && !output_eyes_in_slices(0, 4148),
          "slices: not where two native eyes fit (SteamVR, WMR, no limit), nor with the eye unknown");
    check(output_eyes_in_slices(8200, 0), "slices: an eye over half the texture limit");

    // Without wmr fixed output (every runtime but WMR by default) every size is development's: the layer's sizes
    // against development's own formulas (dev:: above), over runtimes like Varjo, Pimax, a Quest, a G2 with fixed
    // output off, and one that gives no limits.
    struct Runtime {
        const char* name;
        uint32_t nativeW, nativeH, maxW, maxH, maxSwapW, maxSwapH;
    };
    const Runtime runtimes[] = {
        {"Varjo", 4148, 3556, 4148, 4148, 16384, 16384},   {"Pimax", 4312, 5102, 16384, 16384, 16384, 16384},
        {"Quest", 2064, 2208, 4000, 4000, 16384, 16384},   {"G2", 3300, 3228, 6324, 6188, 16384, 16384},
        {"no limits", 5190, 4168, 0, 0, 0, 0},             {"over the texture", 9000, 8000, 40000, 40000, 0, 0},
    };
    int same = 0, compared = 0;
    for (const Runtime& rt : runtimes)
        for (int percent : {100, 150, 400})
            for (double vram : {0.0, 1.25})
                for (double density : {1.0, 1.5, 2.5, 4.0})
                    for (double target : {0.0, 2.0})
                        for (bool slicesAllowed : {false, true}) {
                            const OutputChainSize s = output_chain_size(rt.nativeW, rt.nativeH, rt.maxW, rt.maxH,
                                                                        percent, vram, density, target, slicesAllowed);
                            const dev::Chain d = dev::chain(rt.nativeW, rt.nativeH, rt.maxW, rt.maxH, percent, vram,
                                                            density, target, slicesAllowed);
                            ++compared;
                            same += s.slices == d.slices && s.cap == d.cap && s.want == d.want &&
                                    s.chainScale == d.chainScale && s.eyeW == d.eyeW && s.eyeH == d.eyeH;
                        }
    check(compared > 0 && same == compared, "not fixed: every output chain is development's");
    int offers = 0;
    for (const Runtime& rt : runtimes)
        for (bool pair : {false, true})
            offers += output_offer_max_width(rt.maxW, rt.maxSwapW, pair, false) == dev::offer_width(rt.maxW, pair) &&
                      output_offer_max_height(rt.maxH, rt.maxSwapH, false) == rt.maxH &&
                      output_composer_eye_width(rt.nativeW, rt.maxW, rt.maxSwapW, false) ==
                          dev::composer_eye_width(rt.nativeW, rt.maxW) &&
                      output_composer_eye_height(rt.nativeH, rt.maxH, rt.maxSwapH, false) ==
                          dev::composer_eye_height(rt.nativeH, rt.maxH);
    check(offers == 2 * static_cast<int>(std::size(runtimes)),
          "not fixed: the size offered to the game and the composer's eye are development's");
    // Control: the per-view math (wmr fixed output's, the whole branch's before) is not development's on Varjo, so the
    // checks above would catch it on the default path.
    check(output_offer_max_width(4148, 16384, true, true) != dev::offer_width(4148, true) &&
              output_view_eye_max_width(4148, 16384) != dev::eye_max_width(4148, false),
          "control: the per-view math differs from development's on Varjo");
    // The same as literal sizes (launch density 150%, output_density_max 400%).
    const OutputChainSize varjo11 = output_chain_size(4148, 3556, 4148, 4148, 400, 0, 1.5, 0, true);
    check(varjo11.slices && varjo11.eyeW == 4148 && varjo11.eyeH == 3556 && near_(varjo11.cap, 1.0),
          "not fixed, Varjo D3D11: 4148x3556 per eye, a slice each (as development)");
    const OutputChainSize varjo12 = output_chain_size(4148, 3556, 4148, 4148, 400, 0, 1.5, 0, false);
    check(!varjo12.slices && varjo12.eyeW == 2074 && varjo12.eyeH == 3556,
          "not fixed, Varjo D3D12 (ACE): 2074x3556 per eye side by side (as development)");
    check(output_offer_max_width(4148, 16384, true, false) == 2074, "not fixed, Varjo: ACE offered up to 2074 per eye");
    const OutputChainSize pimax = output_chain_size(4312, 5102, 16384, 16384, 400, 0, 1.5, 0, true);
    check(!pimax.slices && pimax.eyeW == 6468 && pimax.eyeH == 7653, "not fixed, Pimax: 150% side by side");
    const OutputChainSize quest = output_chain_size(2064, 2208, 4000, 4000, 400, 0, 1.5, 0, true);
    check(quest.slices && quest.eyeW == 3096 && quest.eyeH == 3312,
          "not fixed, a Quest (largest image below two eyes): a slice each, as development");
    const OutputChainSize g2off = output_chain_size(3300, 3228, 6324, 6188, 400, 0, 1.5, 0, false);
    check(!g2off.slices && g2off.eyeW == 3162 && g2off.eyeH == 3228,
          "not fixed, G2 D3D12 (wmr_fixed_output=0): 3162 per eye, development's");

    // With wmr fixed output (WMR): the cap at the native eye, the eye the recommended one (fixed_output_chain), the
    // game offered per view.
    const OutputChainSize g2fixed = output_chain_size(3300, 3228, 6324, 6188, 400, 0, 1.5, 0, false, true);
    check(near_(g2fixed.cap, 1.0) && near_(g2fixed.chainScale, 1.0), "fixed: the cap at the native eye");
    check(output_view_eye_max_width(6324, 16384) == 6324 && output_view_eye_max_height(6188, 16384) == 6188 &&
              output_view_eye_max_width(16384, 16384) == 8192 && output_view_eye_max_width(0, 0) == 8192 &&
              output_view_eye_max_width(4148, 8000, true) == 4148 && output_view_eye_max_width(4148, 8000) == 4000,
          "fixed: the per-view maximum is the eye's; side by side the pair within the swapchain limit");
    check(output_offer_max_width(6324, 16384, true, true) == 6324 && output_offer_max_width(6324, 16384, false, true) ==
                                                                          6324 &&
              output_offer_max_height(6188, 16384, true) == 6188,
          "fixed, G2: the game offered up to the runtime's largest view, not half of it");
    check(output_composer_eye_width(3300, 6324, 16384, true) == 3300 &&
              output_composer_eye_height(3228, 6188, 16384, true) == 3228,
          "fixed, G2: the composer's eye the recommended 3300x3228");
    check(fixed_output_planned(kFixedOutputAuto, true, false, false) &&
              fixed_output_planned(kFixedOutputAuto, true, true, false) &&
              !fixed_output_planned(kFixedOutputAuto, true, true, true) &&
              !fixed_output_planned(kFixedOutputAuto, false, false, false) &&
              !fixed_output_planned(0, true, false, false) && fixed_output_planned(1, false, false, false) &&
              !fixed_output_planned(1, false, true, false),
          "fixed, planned before the session: WMR (focus_layer goes off there), forced, never with focus_layer kept");
    check(kOutputDensityMax.def == 400 && kOutputDensityMax.min == 100 && kOutputDensityMax.clamp(50) == 100,
          "the ini key: default 400, at least 100");

    check(near_(output_density_next(2.0, 1.0, 4.0), 2.0), "next: moves to the wanted scale");
    check(near_(output_density_next(0.6, 1.0, 4.0), 1.0), "next: density below 100% stays native");
    check(near_(output_density_next(3.0, 1.0, 1.7), 1.7), "next: capped");
    check(near_(output_density_next(1.72, 1.70, 4.0), 1.70) && near_(output_density_next(1.68, 1.70, 4.0), 1.70),
          "next: holds within the hold band (no flicker)");
    check(near_(output_density_next(1.80, 1.70, 4.0), 1.80), "next: a step past the band moves");
    check(near_(output_density_next(2.0, 2.0, 1.5), 1.5), "next: a lowered cap pulls the current scale down");
    check(near_(output_density_next(1.0, 1.02, 4.0), 1.02) && near_(output_density_next(0.9, 1.02, 4.0), 1.0),
          "next: back to native once clearly below");

    check(near_(output_chain_scale(1.0, 4.0), 1.0) && near_(output_chain_scale(1.05, 4.0), 1.25) &&
              near_(output_chain_scale(2.0, 4.0), 2.0) && near_(output_chain_scale(2.0, 1.8), 1.8),
          "chain: rounded up to quarter steps, within the cap");

    check(output_density_pixels(2000, 1.0, 1.0, 0) == 2000 && output_density_pixels(2000, 1.7, 1.0, 4000) == 3400,
          "pixels: native times the scale");
    check(output_density_pixels(2000, 1.7, 0.8, 4000) == 2720, "pixels: the FOV crop's kept share");
    check(output_density_pixels(2000, 2.5, 1.0, 4000) == 4000, "pixels: never past the chain's eye");
    check(output_density_pixels(2000, 0, 1.0, 0) == 1, "pixels: at least one");

    // The video memory left (a 5190x4168 eye at 158%, 1.2 GB, beside ACC at 11.5 of 12.75 GB)
    const double mb = 1024.0 * 1024.0, gb = 1024.0 * mb;
    const double tight = output_vram_scale(1.58, 5190, 4168, 3, 12752 * mb - 11472 * mb, gb);
    check(near_(tight, 1.0), "video memory: 1.3 GB left, 1 GB kept: the native chain");
    const double roomy = output_vram_scale(1.58, 5190, 4168, 3, 15227 * mb - 6535 * mb, gb);
    check(near_(roomy, 1.58), "video memory: 8.5 GB left: the chain as wanted");
    const double between = output_vram_scale(1.58, 5190, 4168, 3, 3.0 * gb, gb);
    const double used = 2.0 * 4.0 * 2.0 * 5190 * 4168 * 3 * between * between;
    check(between > 1.0 && between < 1.58 && used <= 2.0 * gb && std::fabs(between / 0.05 - std::round(between / 0.05)) < 1e-9,
          "video memory: 3 GB left: the largest step whose chain (both copies) fits 2 GB");
    check(near_(output_vram_scale(1.0, 5190, 4168, 3, 0, gb), 1.0), "video memory: native stays native");

    // wmr fixed output (quad/fixed_output.h): on Windows Mixed Reality only unless the key says.
    check(runtime_is_wmr("Windows Mixed Reality Runtime") && !runtime_is_wmr("SteamVR/OpenXR") &&
              !runtime_is_wmr("Pimax OpenXR") && !runtime_is_wmr(""),
          "fixed: Windows Mixed Reality told by its runtime name");
    check(fixed_output_on(kFixedOutputAuto, true) && !fixed_output_on(kFixedOutputAuto, false),
          "fixed: auto is on for WMR only");
    check(!fixed_output_on(0, true) && fixed_output_on(1, false) && fixed_output_on(1, true),
          "fixed: 0 turns it off on WMR, 1 forces it anywhere");
    // An HP Reverb G2: 3300x3228 recommended, 6324x6188 largest view, 16384 largest swapchain image.
    const FixedOutputChain reverb = fixed_output_chain(3300, 3228, 16384, 16384, false);
    check(reverb.eyeW == 3300 && reverb.eyeH == 3228 && !reverb.slices && reverb.fits,
          "fixed: the G2's chain eye is exactly the recommended 3300x3228, side by side");
    const FixedOutputChain wide = fixed_output_chain(9000, 8000, 16384, 16384, false);
    check(wide.eyeW == 9000 && !wide.slices && !wide.fits, "fixed: two eyes past the swapchain limit: said not to fit");
    const FixedOutputChain sliced = fixed_output_chain(9000, 8000, 16384, 16384, true);
    check(sliced.slices && sliced.fits, "fixed: the D3D11 chain in slices where two eyes don't fit");
    const XrRect2Di r1 = fixed_output_rect(1, 3300, false, 3300, 3228);
    check(r1.offset.x == 3300 && r1.offset.y == 0 && r1.extent.width == 3300 && r1.extent.height == 3228,
          "fixed: eye 1's rect the whole recommended eye from its half");
    check(fixed_output_rect(1, 9000, true, 9000, 8000).offset.x == 0, "fixed: in slices each eye from the left");
    // ACE's first frame: its 2640x1291 eye image, rects 0,0 and 1320,0 of 1320x1291, enlarged over 3300x3228 each.
    const XrRect2Di ace[2] = {{{0, 0}, {1320, 1291}}, {{1320, 0}, {1320, 1291}}};
    const FixedUpscale up = fixed_output_upscale(2640, 1291, ace, 3300, 3300, 3228);
    check(near_(up.src[1][0], 0.5) && near_(up.src[1][2], 0.5) && near_(up.src[0][3], 1.0) && up.dst[1][0] == 3300 &&
              up.dst[1][2] == 3300 && up.dst[1][3] == 3228,
          "fixed: ACE's halves enlarged over the whole eye of our chain");
    const XrRect2Di none[2] = {};
    const FixedUpscale halves = fixed_output_upscale(2640, 1291, none, 3300, 3300, 3228);
    check(
        halves.from[1].offset.x == 1320 && halves.from[1].extent.width == 1320 && halves.from[0].extent.height == 1291,
        "fixed: no rects known yet: its image's halves");
    const XrRect2Di outside[2] = {{{0, 0}, {1320, 1291}}, {{2000, 0}, {1320, 1291}}};
    check(fixed_output_upscale(2640, 1291, outside, 3300, 3300, 3228).from[1].offset.x == 1320,
          "fixed: a rect past the image: its half instead");
    const XrRect2Di live[2] = {{{0, 0}, {1000, 980}}, {{1000, 0}, {1000, 980}}};
    const FixedUpscale shrunk = fixed_output_upscale(2640, 1291, live, 3300, 3300, 3228);
    check(std::abs(shrunk.src[1][0] - 1000.0 / 2640) < 1e-6 && std::abs(shrunk.src[1][3] - 980.0 / 1291) < 1e-6 &&
              shrunk.dst[0][2] == 3300,
          "fixed: a live periphery region enlarged over the whole eye too");
    check(fixed_output_upscale(0, 1291, ace, 3300, 3300, 3228).dst[0][2] == 0, "fixed: no game image: nothing drawn");
    // Uneven IPD (a Pimax Crystal Light at 31 / 33 mm): eyes of 4312x5102 and 4588x5102 natively, LMU's 0.7114 x 0.434
    // views. Per view they were offered 3067 and 3263 wide, and the game took view 0's size for both: one size now.
    {
        const OfferSize maxView{16384, 16384};
        const OfferSize a = dev::offer_view(4312, 5102, 0.7114, 0.434, maxView.w, maxView.h);
        const OfferSize b = dev::offer_view(4588, 5102, 0.7114, 0.434, maxView.w, maxView.h);
        const OfferSize both = offer_common_size(a, b, maxView, maxView);
        check(a.w != b.w && both.w == b.w && both.h == a.h && both.h == b.h,
              "uneven IPD: both eyes offered one size, the larger width");
        check(both.w == 3263 && both.h == 2214, "uneven IPD: 3263x2214, eye 1's width");
        // Even eyes: exactly the per-view offer as before.
        const OfferSize even = dev::offer_view(4312, 5102, 0.7114, 0.434, maxView.w, maxView.h);
        const OfferSize same = offer_common_size(even, even, maxView, maxView);
        check(same.w == even.w && same.h == even.h, "even eyes: the offer unchanged");
        // The larger past one view's own maximum: both at the smaller maximum, still equal.
        const OfferSize maxA{3100, 16384}, maxB{4000, 16384};
        const OfferSize ca = dev::offer_view(4312, 5102, 0.7114, 0.434, maxA.w, maxA.h);
        const OfferSize cb = dev::offer_view(4588, 5102, 0.7114, 0.434, maxB.w, maxB.h);
        const OfferSize clamped = offer_common_size(ca, cb, maxA, maxB);
        check(ca.w == 3067 && cb.w == 3263 && clamped.w == 3100 && clamped.h == 2214,
              "uneven IPD: the larger past one view's maximum: both at the smaller maximum");
        // Heights differing too: the larger of each axis.
        const OfferSize tall = offer_common_size({3000, 2300}, {3200, 2200}, maxView, maxView);
        check(tall.w == 3200 && tall.h == 2300, "uneven eyes: the larger of each axis");
        // Not resized (eye_scale 100%, QVFR off): the runtime's own sizes, made one, within the smaller maximum.
        const OfferSize n0{4312, 5102}, n1{4588, 5102};
        const OfferSize native =
            offer_common_size(n0, n1, offer_rect_limit(16384, 16384), offer_rect_limit(16384, 16384));
        check(native.w == 4588 && native.h == 5102, "not resized: both eyes at the larger native 4588x5102");
        const OfferSize nativeClamped =
            offer_common_size(n0, n1, offer_rect_limit(16384, 16384), offer_rect_limit(4400, 5000));
        check(nativeClamped.w == 4400 && nativeClamped.h == 5000, "not resized: both at the smaller maximum");
        const OfferSize noLimit = offer_common_size(n0, n1, offer_rect_limit(0, 0), offer_rect_limit(0, 0));
        check(noLimit.w == 4588 && noLimit.h == 5102, "not resized: a maximum of 0 is no limit");
        // Control: without the common size the eyes stay unequal (what LMU refuses).
        check(n0.w != n1.w, "not resized control: the runtime's eyes differ");
    }
    return test_result();
}
