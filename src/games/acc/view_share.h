// ACC's per-view screen-space effects, shared from each eye with its focus view (docs/recon-acc.md, "Screen-space
// effects"). UE 4.26 computes them per view in that view's own screen, so the focus views came out differently
// from the eyes round them, most at their edges, where the box meets the periphery:
//  - reflections (SSR): traced on the view's own screen and faded towards its edges, so a narrow focus view lost
//    most of them, and lost them at its border (a capture: 0.04-0.15 of its eye's near the box edge);
//  - ambient occlusion: the focus views' AO occluded a flat, open floor by a quarter (0.73 against the eye's 1.00)
//    and less so at their edges, where samples fall off-screen: the box darker than the periphery, its rim lighter
//    on a dark floor and darker on a light one. (The focus views' texels are some 2.2 times taller than wide, the
//    eye column's width over a short box, which UE's AO doesn't expect.)
//  - bloom (and lens flares): blurred in the view's own pixels, sized as a share of its width, so a focus view's
//    glow was ~4x narrower in angle than the periphery's and stopped at the box edge (frame saves 2026-11-08: a
//    taillight's glow 0.3-0.7 of its eye's within ~1.5 deg); the bloom's dirt mask is laid over each view's own screen.
// Each eye computes them as before; then its focus view's are refilled from its eye's, through the focus camera's
// geometry (quad/d3d11_view_resample.h), before anything reads them.
//
// Found at the D3D11 level, on ACC's immediate context (its RHI records passes and runs them later, so the
// engine's own pass code runs before anything reaches D3D11):
//  - SSR: the denoiser's dispatch writes a target-sized RGBA16F texture, and the draw right after it that reads
//    that texture with a cube array bound (the reflection captures) is the reflection composite of the view its
//    viewport is: just before a focus view's, its SSR texture is refilled from its eye's.
//  - AO: the one pass drawing into a target-sized R8_UNORM texture (render targets are followed as they are set),
//    a draw per view into one texture: right after a focus view's, its region is refilled from its eye's.
//  - Bloom: the tonemapper, a three-index draw (UE's screen triangle, DrawIndexed(3, 6, 0)) into the views' target
//    at a view's output rect, reading the bloom (with the lens flares) from an R11G11B10 texture in t1, at half the
//    view's size from 0,0, one texture all views reuse (capture acc_bloom_frame13365, 2026-11-08). At an eye's draw
//    its bloom region is copied aside; just before a focus view's, the focus view's region is refilled from that
//    copy, and the dirt mask in t2 is swapped for one resampled through the box for that draw.
// Dispatch, DrawIndexed and the two OMSetRenderTargets are hooked through the context's vtable; everything else
// passes straight through.
#pragma once

#include <algorithm>
#include <cstdlib>

struct ID3D11Device;

namespace acc {

// [experiment] acc_ssr_share, acc_ao_share, acc_bloom_share (default on), read at xrCreateInstance.
void view_share_configure(bool ssr, bool ao, bool bloom);
// [experiment] acc_view_share_observed (default 1): through the core's observed context hooks (d3d11's own functions),
// not a patch of the context's vtable that another layer can patch away (0: the vtable patch, as 1.2.4). Before view_share_start.
void view_share_set_observed(bool observed);
// [experiment] acc_bloom_rule (default 1): each view's bloom region found by bloom_region_rule (self-checked against the
// texture every draw; off or a mismatch: the old half-the-output rule, which run 2 saw refused every view).
void view_share_set_bloom_rule(bool on);
// [experiment] acc_view_pass_probe (default 0, log only): the render thread's time per view and pass class at the
// D3D11 level ("acc view passes:" every 900 frames), with the observed hooks. Before view_share_start.
void view_pass_probe_set(bool on);
// The session's D3D11 device (xrCreateSession): hooks its immediate context once per vtable, and shares while the
// four views run with a focus box (views_focused).
void view_share_start(ID3D11Device* device);
void view_share_stop();
// Every xrEndFrame while QVFR runs: its counters into the log every 900 frames.
void view_share_frame_end();
// Diagnostics (acc_diag=1): `off` stops the sharing live (each focus view keeps its own reflections and occlusion),
// from the next pass; back on, what acc_ssr_share / acc_ao_share / acc_bloom_share asked for at launch. `bloomOff`:
// the bloom alone (its own switch, for an A/B that changes nothing else).
void view_share_set_off(bool off, bool bloomOff = false);

// A view's bloom region (from 0,0 of the bloom texture) for its output rect: half its size, rounded up (UE's
// downsample; the capture: 1412x460 -> 706x230, 1513x1266 -> 757x633).
inline void bloom_size(int viewWidth, int viewHeight, int& width, int& height) {
    width = (viewWidth + 1) / 2;
    height = (viewHeight + 1) / 2;
}

// The bloom rule (acc_bloom_rule; run 2's numbers, 2026-12-04): with ACC's DLSS the tonemap's bloom texture is the
// family's rendered union over 4 (UE's scene extent quantised to 4, then two halvings), not half a view's output: the
// rendered rects ended at 2591,1596 and the texture was 648x399; at 25%/150% the eyes' output 1297x1042 and the texture
// 650x435 (a union about 2600x1740). Each view's bloom is then its rendered rect (x, y, width, height) over 4, place
// included. True, `out` set: the texture is that union's (`unionW` x `unionH`) over 4 within a texel each way; false:
// another size (nothing to rely on: the caller logs the numbers and leaves the bloom alone).
inline bool bloom_region_rule(unsigned texW, unsigned texH, int unionW, int unionH, const int (&rendered)[4], int (&out)[4]) {
    constexpr int kDivisor = 4;
    if (unionW <= 0 || unionH <= 0 || rendered[2] <= 0 || rendered[3] <= 0 || rendered[0] < 0 || rendered[1] < 0)
        return false;
    const int predictedW = (unionW + kDivisor - 1) / kDivisor, predictedH = (unionH + kDivisor - 1) / kDivisor;
    if (std::abs(predictedW - static_cast<int>(texW)) > 1 || std::abs(predictedH - static_cast<int>(texH)) > 1)
        return false;
    const int x0 = rendered[0] / kDivisor, y0 = rendered[1] / kDivisor;
    const int x1 = std::min(static_cast<int>(texW), (rendered[0] + rendered[2] + kDivisor - 1) / kDivisor);
    const int y1 = std::min(static_cast<int>(texH), (rendered[1] + rendered[3] + kDivisor - 1) / kDivisor);
    if (x1 <= x0 || y1 <= y0)
        return false;
    out[0] = x0;
    out[1] = y0;
    out[2] = x1 - x0;
    out[3] = y1 - y0;
    return true;
}

// Which view (0-3) a viewport is, given the views' rects (x, y, width, height; have[v] false: unknown); -1: none.
inline int view_at(const int (&rects)[4][4], const bool (&have)[4], float x, float y, float width, float height) {
    const auto within = [](float a, int b) { return a > b - 1.0f && a < b + 1.0f; };
    for (int v = 0; v < 4; ++v)
        if (have[v] && within(x, rects[v][0]) && within(y, rects[v][1]) && within(width, rects[v][2]) &&
            within(height, rects[v][3]))
            return v;
    return -1;
}

}  // namespace acc
