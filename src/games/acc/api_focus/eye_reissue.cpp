// ACC's API route: the per-eye passes drawn again for the focus views (trail groups, dispatches).

#include "games/acc/api_focus/eye_reissue.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "dev_build.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/api_focus_trace.h"
#include "engine/gpu_marks.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/pass_compare.h"
#include "games/acc/api_focus/room.h"
#include "games/acc/api_focus/rt_exact.h"
#include "games/acc/api_focus/shader_diag.h"
#include "games/acc/api_focus/shader_variants.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

// A per-eye draw (not two-eye) at an eye's rectangle into targets of the eye pair's or half size: drawn again for that
// eye's focus view. True: drawn again.
// [experiment] acc_rt_light_trail (acccpu3; gate frames only): where the focus view's lighting first departs from the
// eye's. The per-eye passes drawn again come in groups (the same eye, target, vertex count and kind in a row: 52 light
// spheres, a shadow mask, a composite); when a group ends (the next redraw starts another, or the light gate), its
// target's focus box is read back from the focus view's twin and from the eye at the same points, and the focus/eye
// brightness per channel logged ("acc rt light trail:"). Measured before the next group draws: both hold the group's
// result (the game's own draw of it ran before; ours too). Two-eye (MVR) draws and dispatches aren't per-eye redraws:
// a group's ratio includes them where they wrote the same target in between.
struct TrailGroup {
    int e = -1;
    ComPtr<ID3D11Texture2D> game, twin;
    UINT count = 0;
    int rtTop = 0, format = 0;
    bool dsv = false;
    unsigned draws = 0;
    const char* kind = "?";
};

TrailGroup trailPending;

uint64_t trailFrame = ~0ull;

unsigned trailPass[2] = {}, trailGateFrames[4] = {};

bool trailFull = false;                          // this gate frame's every group logged (the first two of each phase)

std::string trailFirstOff[2];                    // the first group past 3%, per eye

double trailLast[2] = {1, 1};

bool trail_on() { return rtLightTrail && fs.gateDue && trailActive; }

double trailRefMean[2] = {};  // the frame's first measured group's eye mean (the base pass's scene colour)

void trail_measure(TrailGroup& g) {
    if (g.e < 0 || !g.game || !g.twin)
        return;
    D3D11_TEXTURE2D_DESC gd{}, td{};
    g.game->GetDesc(&gd);
    g.twin->GetDesc(&td);
    if (!colour_supported(gd.Format) || !colour_supported(td.Format))
        return;
    const int e = g.e;
    const D3D11_BOX eb = eye_box(e, g.game.Get());
    const UINT fx0 = static_cast<UINT>(focus_x0(e));
    if (fx0 + static_cast<UINT>(focusW) > td.Width || static_cast<UINT>(focusH) > td.Height)
        return;
    const D3D11_BOX fb = {fx0, 0, 0, fx0 + static_cast<UINT>(focusW), static_cast<UINT>(focusH), 1};
    Readback eyeR, focusR;
    if (!read_back(g.game.Get(), &eb, eyeR) || !read_back(g.twin.Get(), &fb, focusR))
        return;
    double f[3] = {}, v[3] = {};
    uint64_t n = 0;
    for (int y = 2; y < focusH - 2; y += 6)
        for (int x = 2; x < focusW - 2; x += 6) {
            int ex, ey;
            eye_texel(e, x, y, ex, ey);
            float cf[4], ce[4];
            if (!colour_at(focusR, static_cast<int>(fx0) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                continue;
            if (!std::isfinite(cf[0] + cf[1] + cf[2]) || !std::isfinite(ce[0] + ce[1] + ce[2]))
                continue;
            for (int c = 0; c < 3; ++c) {
                f[c] += cf[c];
                v[c] += ce[c];
            }
            ++n;
        }
    const auto ratio = [](double a, double b) { return b > 1e-6 ? a / b : 0.0; };
    // (acccpu3c) a target nearly empty in the box (its eye mean under 2% of the frame's first group's): the ratio of two
    // near-zero sums, not compared (acccpu3b: 0.0 / 4.5 / 39.8 at the group before the scene colour's next pass)
    const double eyeMean = n ? (v[0] + v[1] + v[2]) / (3.0 * static_cast<double>(n)) : 0.0;
    if (trailRefMean[e] <= 0 && eyeMean > 0)
        trailRefMean[e] = eyeMean;
    const bool nearEmpty = trailRefMean[e] > 0 && eyeMean < 0.02 * trailRefMean[e];
    const double r = ratio(f[0], v[0]), gr = ratio(f[1], v[1]), b = ratio(f[2], v[2]);
    const double all = ratio(f[0] + f[1] + f[2], v[0] + v[1] + v[2]);
    const unsigned pass = ++trailPass[e];
    const bool off = !nearEmpty && all > 0 && std::fabs(all - 1) > 0.03;
    const bool moved = !nearEmpty && std::fabs(all - trailLast[e]) > 0.02;  // (against this eye's last group)
    if (!nearEmpty)
        trailLast[e] = all;
    char label[200];
    std::snprintf(label, sizeof(label), "pass %u %s x%u (%u vertices, %d target%s%s, format %d, %ux%u)", pass, g.kind, g.draws,
                  g.count, g.rtTop, g.rtTop == 1 ? "" : "s", g.dsv ? " + depth" : "", g.format, gd.Width, gd.Height);
    if (nearEmpty) {
        if (trailFull)
            simqvfr::logf("acc rt light trail: frame %llu eye %d %s: eye mean %.4f against %.4f (near-empty target: not compared)",
                          static_cast<unsigned long long>(fs.frame), e, label, eyeMean, trailRefMean[e]);
        return;
    }
    if (off && trailFirstOff[e].empty()) {
        char what[220];
        std::snprintf(what, sizeof(what), "%s ratio %.3f", label, all);
        trailFirstOff[e] = what;
    }
    if (trailFull || off || moved)
        simqvfr::logf("acc rt light trail: frame %llu eye %d %s: focus/eye r/g/b %.3f/%.3f/%.3f (all %.3f) over %llu points%s",
                      static_cast<unsigned long long>(fs.frame), e, label, r, gr, b, all, static_cast<unsigned long long>(n),
                      off ? " DEPARTS" : moved ? " (moved)" : "");
}

// A per-eye redraw starts: the group before measured when this one is another
void trail_begin(int e, UINT count, int rtTop, ID3D11RenderTargetView* game, ID3D11RenderTargetView* twin, bool dsv,
                 int format) {
    if (!trail_on())
        return;
    if (trailFrame != fs.frame) {
        trailFrame = fs.frame;
        trailPending = TrailGroup{};
        trailPass[0] = trailPass[1] = 0;
        trailFirstOff[0].clear();
        trailFirstOff[1].clear();
        trailLast[0] = trailLast[1] = 1;
        trailRefMean[0] = trailRefMean[1] = 0;
        trailFull = trailGateFrames[rt5_slot()]++ < 2;
    }
    ComPtr<ID3D11Resource> gh, th;
    ID3D11Texture2D* gt = game ? texture_of(game, gh) : nullptr;
    ID3D11Texture2D* tt = twin ? texture_of(twin, th) : nullptr;
    TrailGroup& p = trailPending;
    if (p.e == e && p.game.Get() == gt && p.count == count && p.rtTop == rtTop && p.dsv == dsv) {
        ++p.draws;
        return;
    }
    trail_measure(p);
    p = TrailGroup{};
    p.e = e;
    p.game = gt;
    p.twin = tt;
    p.count = count;
    p.rtTop = rtTop;
    p.dsv = dsv;
    p.format = format;
    p.draws = 1;
}

void trail_kind(const char* kind) {
    if (trail_on() && trailPending.e >= 0)
        trailPending.kind = kind;
}

// The light gate (the scene's end): the last group measured, the frame's verdict per eye
void trail_flush() {
    if (!trail_on() || trailFrame != fs.frame)
        return;
    trail_measure(trailPending);
    trailPending = TrailGroup{};
    for (int e = 0; e < 2; ++e)
        simqvfr::logf("acc rt light trail: frame %llu eye %d (%s): %u groups measured; %s", static_cast<unsigned long long>(fs.frame),
                      e, rt5PhaseNow >= 0 && rt5PhaseNow < 3 ? rt::round5_phase_name(rt5PhaseNow) : "outside the A/B",
                      trailPass[e],
                      trailFirstOff[e].empty() ? "no group's focus/eye brightness more than 3% off"
                                               : ("the first more than 3% off: " + trailFirstOff[e]).c_str());
}

bool reissue_eye_draw(ID3D11DeviceContext* context, const hooks::DrawCall& call, ID3D11RenderTargetView* const* rtvs,
                      int rtTop, ID3D11DepthStencilView* dsv) {
    ObserverClock clock(windowEyeCpuMs);
    struct InEye {  // (acc_rt_slack: its own flush of the batch is the two-eye draws', not a per-eye redraw's)
        bool was = slack.inEye;
        InEye() { slack.inEye = true; }
        ~InEye() { slack.inEye = was; }
    } inEye;
    simqvfr::gpu_marks::mark(context, "before our eye draw (frame's eye draws)", fs.eyeDraws);
    // After the base pass started: UE's occlusion boxes (per-eye depth-only draws before it) stay the eye's alone.
    if (!config.eyePasses || !focusW || !eyes[0].valid || !eyes[1].valid || fs.base == 0)
        return false;
    D3D11_VIEWPORT oldVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nVp, oldVp);
    int level = 0;
    const int e = nVp >= 1 ? eye_of_viewport_level(oldVp[0], level) : -1;
    const bool half = level > 0;
    if (e < 0 || (rtTop == 0 && !dsv))
        return false;
    // "acc rt per-eye redraw:" this redraw's pieces (ticks into rtw.eye*), its kind once known
    const uint64_t redraw0 = rt::ticks();
    rt::Laps el;
    struct KindNow {  // (passKindNow: "acc rt exact:" names the kind of a buffer that differs)
        ~KindNow() { passKindNow = -1; }
    } kindNow;
    flush_batch(4);
    el.lap(rtw.eyeFlush);
    mapEye = e;  // (the room: its post geometry after its DLSS)
    build_value_map();
    el.lap(rtw.eyeMap);
    ID3D11RenderTargetView* rtvTwin[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    for (int i = 0; i < rtTop; ++i)
        if (rtvs[i] && !(rtvTwin[i] = twin_rtv(rtvs[i]))) {
            ++windowEyeSkipped;
            focus_trace::skip(focus_trace::kSkipEye);
            if (focus_trace::on)
                focus_trace::no_twin("eye pass", rtvs[i]);
            return false;
        }
    ID3D11DepthStencilView* dsvTwin = dsv ? twin_dsv(dsv) : nullptr;
    if (dsv && !dsvTwin) {
        ++windowEyeSkipped;
        focus_trace::skip(focus_trace::kSkipEye);
        return false;
    }
    el.lap(rtw.eyeTwins);
    if (trail_on()) {  // acc_rt_light_trail (gate frames)
        D3D11_RENDER_TARGET_VIEW_DESC d0{};
        if (rtvs[0])
            rtvs[0]->GetDesc(&d0);
        trail_begin(e, call.count, rtTop, rtvs[0], rtvTwin[0], dsv != nullptr, static_cast<int>(d0.Format));
    }
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
    ID3D11Buffer* vsF[kSlots], * psF[kSlots];
    // A mask pass: geometry on the eye depth into one 8-bit target of the eye pair's size (UE's shadow projection into
    // its light attenuation target; scene colour is 16-bit float). Its pixel shader works from SV_Position with the
    // eye's screen-to-shadow matrix: it gets the eye's View laid out around the focus view (eye_layout_view).
    // The recognisers below decide by pass_classify.h from target 0's format (read once here).
    D3D11_RENDER_TARGET_VIEW_DESC rt0Desc{};
    if (rtvs[0])
        rtvs[0]->GetDesc(&rt0Desc);
    const int rt0Format = static_cast<int>(rt0Desc.Format);
    const pc::Verdict maskVerdict = pc::mask({config.maskEyeLayout, dsv != nullptr, rtTop, rtvs[0] != nullptr, half, rt0Format}, focus_trace::on);
    const bool mask = maskVerdict.yes;
    if (focus_trace::on)
        focus_trace::near_miss("mask", maskVerdict);
    totals.maskDraws += mask ? 1 : 0;
    if (mask) {
        ComPtr<ID3D11Resource> mr;
        rtvs[0]->GetResource(&mr);
        if (maskTexturesFrame != fs.frame) {
            maskTexturesFrame = fs.frame;
            maskTextures.clear();
        }
        maskTextures.insert(mr.Get());
    }
    ID3D11ShaderResourceView* srvs[kSrvSlots] = {};
    ID3D11ShaderResourceView* srvTwin[kSrvSlots] = {};
    context->PSGetShaderResources(0, kSrvSlots, srvs);
    // A pass tracing through the eye's screen (UE's screen-space reflections: it reads the eye's HZB and the previous
    // frame's upscaled colour, a texture taller than the eye targets). Traced inside the focus view alone, a ray that
    // leaves the box finds nothing and the reflection is lost (2026-11-15 13:20, the garage: the focus views'
    // reflections 30% weaker than the eyes', scene colour 3% darker). So its pixel shader works in the EYE's screen:
    // the eye's View laid out around the focus view, the eye's own parameters and the eye's own HZB; what it reads at
    // its own pixel (depth, the GBuffer) and what it writes are the focus view's twins.
    // Recognised by its own output as well: one 16-bit float target of the eye pair's size that is not scene colour
    // (UE binds inputs it no longer reads: the AO pass, into an 8-bit target, still has both textures bound, and was
    // taken for one at 13:22).
    bool traces = false;
    pc::TraceFacts traceFacts;
    traceFacts.enabled = config.traceInEye;
    traceFacts.level = level;
    traceFacts.dsv = dsv != nullptr;
    traceFacts.rtTop = rtTop;
    traceFacts.rt0 = rtvs[0] != nullptr;
    traceFacts.rt0Format = rt0Format;
    traceFacts.noTall = traceNoTall;
    traceFacts.anyFormat = fixSceneAny.load(std::memory_order_relaxed);
    if (config.traceInEye && level == 0 && !dsv && rtTop == 1 && rtvs[0]) {
        ComPtr<ID3D11Resource> target;
        rtvTwin[0]->GetResource(&target);
        traceFacts.targetIsSceneColour = target.Get() == frameColourTwin.Get() ||
                                         (traceFacts.anyFormat && is_frame_scene(rtvs[0]));
    }
    const bool ownFloatTarget = pc::own_float_target(traceFacts);
    // (with the trace on, the inputs are looked at for every candidate: its near miss)
    if (ownFloatTarget || (focus_trace::on && config.traceInEye && level == 0 && !dsv && rtTop == 1 && rtvs[0])) {
        bool hzb = false, tall = false;
        UINT tallest[2] = {};
        for (int i = 0; i < kSrvSlots; ++i) {
            if (!srvs[i])
                continue;
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            if (mipTwinEye.count(r.Get()))
                hzb = true;
            else if (!tall) {
                D3D11_RESOURCE_DIMENSION dim{};
                r->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                    D3D11_TEXTURE2D_DESC td{};
                    static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&td);
                    tall = td.Height > eyeBuffer[1] + 0.5f && td.Width >= eyeBuffer[0] * 0.5f;
                    if (td.Height > tallest[1]) {
                        tallest[0] = td.Width;
                        tallest[1] = td.Height;
                    }
                }
            }
        }
        traceFacts.hzbInput = hzb;
        traceFacts.tallInput = tall;
        const pc::Verdict traceVerdict = pc::traces(traceFacts, focus_trace::on);
        traces = traceVerdict.yes;  // (ownFloatTarget && hzb && (tall || traceNoTall))
        if (focus_trace::on)
            focus_trace::near_miss("traces", traceVerdict);
        rtw.hzbNotTaken += ownFloatTarget && hzb && !traces ? 1 : 0;
        if (ownFloatTarget && hzb && (traceSeenLogged < 6 || dumpNow)) {  // which float-target passes with the eye's HZB were taken
            ++traceSeenLogged;
            simqvfr::logf("acc api focus: eye %d frame %llu: a float pass reading the eye's HZB (%u vertices): %s (tallest "
                          "input %ux%u, the eye buffer %.0fx%.0f%s)", e, static_cast<unsigned long long>(fs.frame), call.count,
                          traces ? "the reflections' tracing pass" : "NOT taken for the tracing pass", tallest[0],
                          tallest[1], eyeBuffer[0], eyeBuffer[1], traceNoTall ? "; Ctrl+Alt+R on" : "");
        }
    }
    totals.traceDraws += traces ? 1 : 0;
    // The screen-space ambient occlusion pass: a full-screen draw into one 8-bit single-channel target of the eye pair's
    // size, no depth bound, the eye's HZB among its inputs.
    pc::AmbientFacts ambientFacts{config.aoUpscale, level, dsv != nullptr, rtTop, rtvs[0] != nullptr, call.count, rt0Format, false};
    if (config.aoUpscale && level == 0 && !dsv && rtTop == 1 && rtvs[0] && call.count <= 6 &&
        (rt0Format == DXGI_FORMAT_R8_UNORM || focus_trace::on))
        for (int i = 0; i < kSrvSlots && !ambientFacts.hzbInput; ++i)
            if (srvs[i]) {
                ComPtr<ID3D11Resource> r;
                srvs[i]->GetResource(&r);
                ambientFacts.hzbInput = mipTwinEye.count(r.Get()) != 0;
            }
    const pc::Verdict ambientVerdict = pc::ambient(ambientFacts, focus_trace::on);
    const bool ambient = ambientVerdict.yes;
    if (focus_trace::on) {
        focus_trace::near_miss("ambient", ambientVerdict);
        if (ambient || traces)
            focus_trace::role(ambient ? "ao" : config.traceUpscale && config.traceHybrid ? "hybrid" : "trace");
    }
    bool resampled = false;
    if (((traces && config.traceUpscale) || ambient) && !ab_skips(2))
        resampled = resample_trace(e, rtvs[0], rtvTwin[0], ambient);
    const bool hybrid = resampled && traces && !ambient && config.traceHybrid && over_blend() != nullptr;
    if (ambient) {
        ++rtw.aoSeen;
        ++(resampled ? rtw.aoResampled : rtw.aoAgain);
    } else if (traces) {
        ++rtw.traceSeen;
        ++(hybrid ? rtw.traceHybrid : resampled ? rtw.traceResampled : rtw.traceAgain);
    }
    if (hybrid) {
        // Drawn again below in the focus view's own screen (not the eye's: its own depth pyramid, the value map's
        // parameters), blended over the eye's resampled image by its own coverage (UE's reflections are colour x
        // coverage, coverage): its hits show, the eye's reflection where it has none.
        traces = false;
        dump_pass(e, rtvs[0], rtvTwin[0], "resample", call.count, call.instances);
        ++totals.traceHybrids;
    } else if (resampled) {
        trail_kind(ambient ? "AO (resampled from the eye)" : "reflections (resampled from the eye)");
        release_all(reinterpret_cast<ID3D11View* const*>(srvs), kSrvSlots);
        release_buffers(vs, kSlots);
        release_buffers(ps, kSlots);
        note_stage_target(rtvs[0], rtvTwin[0], "draw", call.count, call.instances);
        dump_pass(e, rtvs[0], rtvTwin[0], "resample", call.count, call.instances);
        ++fs.eyeDraws;
        ++totals.eyeDrawsReissued;
        return true;
    }
    drawGrid = LightGrid{};
    // The draw's own box matrices (decals, AO volumes), once this eye's focus View of the frame is known.
    drawBox = BoxDraw{};
    if (config.boxMatrices && level == 0 && !traces &&
        eyes[e].focusViewFrame == frame.load(std::memory_order_relaxed) && find_box_draw(vs, ps, kSlots, e, drawBox)) {
        ++totals.boxDraws;
        if (boxLogged < 4) {
            ++boxLogged;
            const simqvfr::ClipRemap& r = eyes[e].viewRemap;
            simqvfr::logf("acc api focus: eye %d: a draw with its own box matrices (%u x %u%s): box -> clip at float %d of a "
                          "vertex shader buffer, pixel -> box at float %d of a pixel shader buffer; both taken to the focus "
                          "view (clip remap with jitter a %.5f b %.5f c %.5f d %.5f)", e, call.count, call.instances,
                          dsv ? ", on depth" : "", drawBox.toClipAt, drawBox.fromSvAt, r.a, r.b, r.c, r.d);
        }
    }
    // ACC without DLSS (2026-11-23 capture acc_nodlss_frame2329: eyes rendered at the output size): its whole post chain
    // runs at the eye's size, so the per-eye passes drawn again include its tone mapping, into a twin of the eye's
    // 8-bit target. That pass (the eye's rectangle, one 8-bit target, no depth, a 3D colour table among its inputs) is
    // the focus view's final image when the layer composes.
    // With ACC's DLSS running, only a pass after its evaluation can be the tone mapping pass: scene passes also draw into
    // 8-bit eye targets with a 3D texture bound (11:48: four a frame per eye, the right focus view taken from one).
    pc::ToneFacts toneFacts{config.composed, level, dsv != nullptr, rtTop, rtvs[0] != nullptr, rtTop >= 1 && rtvTwin[0] != nullptr,
                            rt0Format, false, accDlssRunning, false, fixToneAny.load(std::memory_order_relaxed),
                            fixToneSingle.load(std::memory_order_relaxed)};
    if (config.composed && level == 0 && !dsv && rtTop == 1 && rtvs[0] && rtvTwin[0] &&
        (pc::is_final_format(rt0Format, toneFacts.anyFinal) || focus_trace::on)) {
        for (int i = 0; i < kSrvSlots && !toneFacts.lut3d; ++i)
            if (srvs[i]) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                srvs[i]->GetDesc(&sd);
                toneFacts.lut3d = sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D;
            }
        if (srvs[0]) {  // (acc_tone_single_claim: an 8-bit first input other than scene colour is a pass over the final image)
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            srvs[0]->GetDesc(&sd);
            toneFacts.input8bit = pc::is_tone_format(sd.Format) && !is_frame_scene(srvs[0]);
        }
        toneFacts.accDlssNow = accDlssRunning && acc_dlss_now();
    }
    const pc::Verdict toneVerdict = pc::tone_like(toneFacts, focus_trace::on);
    const bool toneLike = toneVerdict.yes;
    // An eye's second tone pass in a frame, counted (the trace's cost line; 2026-12-02 FSR: two a frame per eye, the
    // second ACC's FXAA over the tone pass's image, refused above by acc_tone_single_claim's input test). Not refused by
    // order: the first isn't always the tone mapper (acc_api_focus_test's frame has another before it).
    if (toneLike && e >= 0 && e < 2) {
        if (toneClaimFrame[e] == fs.frame)
            ++totals.toneSecondClaims;
        toneClaimFrame[e] = fs.frame;
    }
    if (focus_trace::on)
        focus_trace::near_miss("toneLike", toneVerdict);
    // Drawn over the whole eye's screen: UE's tone mapper makes its vignette (and ACC its own in VR) from the pass's
    // screen position, so drawn over the focus view alone the focus view got a whole eye's vignette of its own
    // (2026-11-23 17:18 dumps: the focus image 0.75 of the eye's at its border, 0.98 at its centre). The viewport is the
    // eye at the focus view's density, laid around the focus view and cut to it; the pass's DrawRectangle then reads the
    // twins where the focus view is (its UV rule set here, everything else by the value map as before).
    bool eyeScreen = false;
    double eyeScreenView[4] = {};  // the viewport: left, top, width, height
    double eyeScreenRect[2] = {};  // the game's DrawRectangle origin (0, or the eye's place)
    if (toneLike && config.toneEyeScreen) {
        double sx, sy, bx, by;
        focus_to_eye_uv(e, sx, sy, bx, by);
        const double vw = focusW / sx, vh = focusH / sy, left = bx * vw, top = by * vh;
        // The pass's own size: its viewport (the eye's, or at periphery DLAA the DLSS output's: 1557x1250 for an eye
        // drawn at 1556x1249, 2026-11-24 11:17); the rectangle's place 0 or the eye's.
        const float W = nVp ? oldVp[0].Width : eyes[e].eyeSize[0], H = nVp ? oldVp[0].Height : eyes[e].eyeSize[1],
                    X = eyes[e].eyeRectMin[0], Y = eyes[e].eyeRectMin[1];
        for (int stage = 0; stage < 2 && !eyeScreen; ++stage)
            for (int k = 0; k < kSlots && !eyeScreen; ++k) {
                ID3D11Buffer* b = (stage == 0 ? vs : ps)[k];
                const auto sh = b ? shadows.find(b) : shadows.end();
                if (sh == shadows.end() || sh->second.floats.size() < 12 || sh->second.floats.size() * 4 != buffer_bytes(b))
                    continue;
                const float* r = sh->second.floats.data();
                // The rectangle at the eye's own place, or at 0 with the right eye's offset added in the pixel shader
                // (X1 in its parameters, mapped to the focus pair's by the value map): then the UV rule leaves the
                // offset out, or the right eye's colour is read past its slot (2026-11-24 11:32 / 12:04)
                // (the right eye's place in ACC's own final image can be a few pixels off its View's: an eye drawn
                // 1453 wide lies at 1453 in a 2907-wide final image while its View says 1456, the scene targets
                // being 2912 wide; 2026-11-26, the right focus view darker with a vignette border of its own)
                if (pc::eye_screen_rect(r, W, H, X, Y, e)) {
                    const bool placed = std::fabs(r[6]) >= 0.5f;
                    eyeScreenRect[0] = r[6];
                    eyeScreenRect[1] = r[7];
                    drawBox.rect = b;
                    drawBox.rectAt = 4;
                    drawBox.rectUv[0] = static_cast<float>(vw);
                    drawBox.rectUv[1] = static_cast<float>(vh);
                    drawBox.rectUv[2] = static_cast<float>((placed ? focus_x0(e) : 0) - left);
                    drawBox.rectUv[3] = static_cast<float>(-top);
                    eyeScreenView[0] = focus_x0(e) - left;
                    eyeScreenView[1] = -top;
                    eyeScreenView[2] = vw;
                    eyeScreenView[3] = vh;
                    eyeScreen = true;
                }
            }
        // Why not (2026-11-26: with ACC's DLSS off one eye's tone pass went unrecognised every frame, its focus view
        // darker): each candidate buffer's first ten floats against what the rule wants, a few times per eye.
        static int whyLogged[2] = {};
        if (!eyeScreen && e >= 0 && e < 2 && whyLogged[e] < 3) {
            ++whyLogged[e];
            simqvfr::logf("acc api focus: tone pass eye %d not recognised: want W %g H %g X %g Y %g (viewports %u)", e, W, H,
                          X, Y, nVp);
            for (int stage = 0; stage < 2; ++stage)
                for (int k = 0; k < kSlots; ++k) {
                    ID3D11Buffer* b = (stage == 0 ? vs : ps)[k];
                    const auto sh = b ? shadows.find(b) : shadows.end();
                    if (sh == shadows.end() || sh->second.floats.size() < 12)
                        continue;
                    const float* r = sh->second.floats.data();
                    simqvfr::logf("acc api focus:   %s cb%d (%zu floats%s): %g %g %g %g | %g %g %g %g | %g %g", stage ? "PS" : "VS",
                                  k, sh->second.floats.size(),
                                  sh->second.floats.size() * 4 != buffer_bytes(b) ? ", shadow size differs" : "", r[0], r[1],
                                  r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9]);
                }
        }
        if (static_cast<int>(eyeScreen) != eyeScreenLogged) {
            eyeScreenLogged = eyeScreen;
            simqvfr::logf("acc api focus: the eye-size tone mapping pass's DrawRectangle %s", eyeScreen
                              ? "recognised: drawn for the focus views over the whole eye's screen (the eye's vignette)"
                              : "NOT recognised: drawn over the focus view alone (a vignette of its own)");
        }
        totals.toneEyeScreens += eyeScreen ? 1 : 0;
        if (focus_trace::on && !eyeScreen) {
            pc::Verdict v;
            v.coarse = v.explain = true;
            char want[96];
            std::snprintf(want, sizeof(want), "a buffer W %g H %g 0 0 W H X %g Y %g 1/W 1/H", W, H, X, Y);
            v.fail("eyeScreen rule", [&] { return pc::Why{want, "none of the bound buffers"}; });
            focus_trace::near_miss("eyeScreen", v);
        }
    }
    if (focus_trace::on && toneLike)  // (the trace: tone passes claimed per eye and frame, a second one a double claim)
        focus_trace::tone_claim("eye-size", e, nVp ? &oldVp[0] : nullptr, rtvs[0],
                                config.toneEyeScreen ? (eyeScreen ? 1 : 0) : -1);
    // UE's deferred directional light (2026-11-26 captures 11184/11975/12469, pass 49): a full-screen draw into scene
    // colour that reads the eye's depth and this frame's shadow mask, and ray-marches its contact shadows in screen space
    // from the eye's depth: their length is scene depth x the View's ClipToView y (cb0[37].y), so with the focus View
    // (5x the zoom) they were a fifth of the eye's (the dash's shadow shallower), and marched in the focus screen alone
    // (the grandstand's "moving" shadows). The shadow mask itself matched. So, as the mask passes: the pixel shader gets
    // the eye's View laid out around the focus view, every screen-space step the eye's.
    pc::ScreenLightFacts lightFacts;
    lightFacts.enabled = config.lightEyeLayout;
    lightFacts.level = level;
    lightFacts.dsv = dsv != nullptr;
    lightFacts.rtTop = rtTop;
    lightFacts.rt0 = rtvs[0] != nullptr;
    lightFacts.half = half;
    lightFacts.mask = mask;
    lightFacts.count = call.count;
    lightFacts.instances = call.instances;
    lightFacts.maskThisFrame = maskTexturesFrame == fs.frame && !maskTextures.empty();
    lightFacts.rt0Format = rt0Format;
    lightFacts.anyFormat = fixSceneAny.load(std::memory_order_relaxed);
    if (lightFacts.anyFormat && pc::is_scene_float_format(rt0Format))
        lightFacts.targetIsScene = is_frame_scene(rtvs[0]);
    if (config.lightEyeLayout && level == 0 && dsv && rtTop == 1 && rtvs[0] && !half && !mask &&
        ((call.count == 3 && call.instances == 1 && lightFacts.maskThisFrame && pc::screen_light_format(lightFacts)) ||
         focus_trace::on)) {
        for (int i = 0; i < kSrvSlots; ++i) {
            if (!srvs[i])
                continue;
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            lightFacts.maskInput = lightFacts.maskInput || (lightFacts.maskThisFrame && maskTextures.count(r.Get()) != 0);
            if (ComPtr<ID3D11Texture2D> t; SUCCEEDED(r.As(&t))) {
                D3D11_TEXTURE2D_DESC td{};
                t->GetDesc(&td);
                lightFacts.depthInput = lightFacts.depthInput || (depth_format(td.Format) && *size_class(td.Width, td.Height) == 'E');
            }
        }
    }
    const pc::Verdict lightVerdict = pc::screen_light(lightFacts, focus_trace::on);
    const bool screenLight = lightVerdict.yes;
    if (focus_trace::on) {
        focus_trace::near_miss("screenLight", lightVerdict);
        focus_trace::role(mask ? "mask" : screenLight ? "sunlight" : toneLike ? "tone" : "eye");
    }
    if (screenLight) {
        ++totals.screenLights;
        if (screenLightLogged++ == 0)
            simqvfr::logf("acc api focus: eye %d: the deferred light (full-screen into scene colour, reading depth and the "
                          "shadow mask) drawn with the eye's View laid out around the focus view (its contact shadows the "
                          "eye's)", e);
    }
    const int kind = screenLight ? 0 : mask ? 1 : traces ? 2 : ambient ? 3 : toneLike ? 4 : 5;
    passKindNow = kind;
    trail_kind(hybrid ? "reflections (hybrid)" : kPassKinds[kind]);
    el.lap(rtw.eyeReads);
    uint64_t pathBefore[kCbPathCount];
    std::memcpy(pathBefore, rtw.cbByPath, sizeof(pathBefore));
    const uint64_t upsBefore = rtw.uploads + rtw.reuses;
    const CallerScope caller(kCallerRedraw);
    int rewritten = focus_cbs(vs, vsF, e, false, toneEyeVs && toneLike) +
                    focus_cbs(ps, psF, e, mask || traces || screenLight, traces);
    for (int k = 0; k < kCbPathCount; ++k)
        rtw.eyePath[k] += rtw.cbByPath[k] - pathBefore[k];
    rtw.eyeUploads += rtw.uploads + rtw.reuses - upsBefore;
    el.lap(rtw.eyeCbs);
    if (call.count == 36 && call.instances == 1) {
        ++note36;
        if (drawBox.toClipAt >= 0 || drawBox.fromSvAt >= 0)
            ++note36Box;
    }
    if (toneLike && toneKeepBigVs && !toneEyeVs)
        for (int i = 0; i < kSlots; ++i)
            if (vs[i] && vsF[i] != vs[i] && buffer_bytes(vs[i]) >= 1024) {
                const auto sh = shadows.find(vs[i]);
                if (sh == shadows.end() || !shadow_view(sh->second))
                    vsF[i] = vs[i];
            }
    if (toneLike && toneVignetteFix && eyeScreen && !toneEyeVs && (e == 0 || e == 1))
        for (int i = 0; i < kSlots; ++i) {
            const auto sh = vs[i] && buffer_bytes(vs[i]) >= 1024 ? shadows.find(vs[i]) : shadows.end();
            if (sh == shadows.end() || shadow_view(sh->second))
                continue;
            const std::vector<float>& src = sh->second.floats;
            const double hw = eyes[e].eyeSize[0] / 2, hh = eyes[e].eyeSize[1] / 2;
            const auto is = [](float f, double v) { return std::fabs(f - v) <= 1e-5 * std::fabs(v); };
            size_t at = 0;
            for (size_t k = 5; k + 3 < src.size() && !at; ++k)
                // (the bias the eye's own pixels: hw, or hw + the rectangle's origin when ACC drew the right eye at its
                // View's place, 2182.5 = 726.5 + 1456 for eyes 1453 wide: its focus view went without the eye's
                // vignette, darker with a border of its own, 2026-11-26 dumps 1232/5393)
                if (is(src[k], hw) && is(src[k + 1], -hh) &&
                    (is(src[k + 2], hw) || std::fabs(src[k + 2] - (hw + eyeScreenRect[0])) < 0.5) &&
                    (is(src[k + 3], hh) || std::fabs(src[k + 3] - (hh + eyeScreenRect[1])) < 0.5) &&
                    src[k - 5] > 16 && src[k - 4] > 16 && is(src[k - 2], 1.0 / src[k - 5]) && is(src[k - 1], 1.0 / src[k - 4]))
                    at = k;
            if (!at)
                continue;
            std::vector<float> f = src;
            const double tw = pair_buffer_width(), th = pair_buffer_height();
            const double vw = eyeScreenView[2], vh = eyeScreenView[3];
            f[at - 5] = static_cast<float>(tw);
            f[at - 4] = static_cast<float>(th);
            f[at - 2] = static_cast<float>(1 / tw);
            f[at - 1] = static_cast<float>(1 / th);
            f[at] = static_cast<float>(vw / 2);
            f[at + 1] = static_cast<float>(-vh / 2);
            // (the rectangle's own x offset, as rectUv: at the slot's place when ACC drew it at the eye's place, at 0
            // when the right eye's pass works from its own image's origin; the right view's vignette was taken far to
            // the left, 2026-11-25 analysis of dump 7974)
            f[at + 2] = static_cast<float>(vw / 2 + drawBox.rectUv[2]);
            f[at + 3] = static_cast<float>(vh / 2 + eyeScreenView[1]);
            const UINT bytes = static_cast<UINT>(f.size() * 4);
            if (!toneVsFixed[e] || toneVsFixedBytes[e] != bytes) {
                const D3D11_BUFFER_DESC bd = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                toneVsFixed[e].Reset();
                device->CreateBuffer(&bd, nullptr, &toneVsFixed[e]);
                toneVsFixedBytes[e] = bytes;
            }
            if (toneVsFixed[e]) {
                context->UpdateSubresource(toneVsFixed[e].Get(), 0, nullptr, f.data(), 0, 0);
                vsF[i] = toneVsFixed[e].Get();
                static unsigned vigLogged[2] = {};
                if (vigLogged[e]++ < 2)
                    simqvfr::logf("acc api focus: the tone pass's vignette for focus view %d: VS%d [%zu..%zu] extent %gx%g, rule "
                                  "%g %g %g %g (the eye's %g %g)", e, i, at - 5, at + 3, tw, th, f[at], f[at + 1],
                                  f[at + 2], f[at + 3], hw, -hh);
            }
            break;
        }
    drawBox = BoxDraw{};
    for (int i = 0; i < kSrvSlots; ++i) {
        srvTwin[i] = srvs[i];
        if (!srvs[i])
            continue;
        if (traces) {  // the eye's own HZB stays
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            if (mipTwinEye.count(r.Get()))
                continue;
            // and the eye's previous frame (ACC's DLSS output at periphery DLAA, the eye's size: its twin holds the focus
            // views' images laid out as ours, or nothing yet in the scene's set): the eye's, through the clip remap as
            // before (2026-11-24 13:30 dumps: the focus view's reflections 40% brighter than the eye's at DLAA)
            if (periphery_dlaa_is_output(r.Get()))
                continue;
        }
        if (ID3D11ShaderResourceView* t = twin_srv(srvs[i]))
            srvTwin[i] = t;
    }
    if (!traces)
        swap_light_grid(srvs, srvTwin, kSrvSlots, e);
    if (toneLike && toneWhiteInputs)
        for (int i = 0; i < kSrvSlots; ++i)
            if (srvs[i] && srvTwin[i] == srvs[i]) {
                ComPtr<ID3D11Resource> r;
                srvs[i]->GetResource(&r);
                D3D11_RESOURCE_DIMENSION dim{};
                r->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
                    if (ID3D11ShaderResourceView* w = white_srv())
                        srvTwin[i] = w;
            }
    D3D11_RECT oldSc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&nSc, oldSc);
    const float fx = static_cast<float>(halved(e == 0 ? 0 : focusW + kGap, level));
    const float fwv = static_cast<float>(halved(focusW, level));
    const float fhv = static_cast<float>(halved(focusH, level));
    D3D11_VIEWPORT vp = {fx, 0, fwv, fhv, oldVp[0].MinDepth, oldVp[0].MaxDepth};
    D3D11_RECT sc = {static_cast<LONG>(fx), 0, static_cast<LONG>(fx + fwv), static_cast<LONG>(fhv)};
    ComPtr<ID3D11RasterizerState> gameRaster, cutRaster;
    ComPtr<ID3D11BlendState> gameBlend;
    FLOAT gameBlendFactor[4] = {};
    UINT gameSampleMask = 0xffffffff;
    // Without DLSS: the tone mapping pass's bloom for the focus view from the eye's bloom image (half size), resampled
    // into the bloom's twin just before the pass is drawn again.
    if (toneLike && config.bloomUpscale && !ab_skips(2))
        for (int i = 0; i < kSrvSlots; ++i)
            if (srvs[i] && srvTwin[i] && srvTwin[i] != srvs[i])
                resample_bloom(e, srvs[i], srvTwin[i]);
    if (eyeScreen) {  // the eye's screen around the focus view, cut to the focus view by the scissor
        vp.TopLeftX = static_cast<float>(eyeScreenView[0]);
        vp.TopLeftY = static_cast<float>(eyeScreenView[1]);
        vp.Width = static_cast<float>(eyeScreenView[2]);
        vp.Height = static_cast<float>(eyeScreenView[3]);
        context->RSGetState(&gameRaster);
        D3D11_RASTERIZER_DESC rsd = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, TRUE, FALSE, FALSE};
        if (gameRaster)
            gameRaster->GetDesc(&rsd);
        rsd.ScissorEnable = TRUE;
        device->CreateRasterizerState(&rsd, &cutRaster);  // the device hands back the same object for the same state
    } else if (nSc >= 1) {  // the game's scissor through the map where it is the eye's geometry, else the focus rectangle
        const float l = map_pixel(static_cast<float>(oldSc[0].left)), t = map_pixel(static_cast<float>(oldSc[0].top)),
                    r = map_pixel(static_cast<float>(oldSc[0].right)), b = map_pixel(static_cast<float>(oldSc[0].bottom));
        if (l >= 0 && t >= 0 && r > l && b > t)
            sc = {static_cast<LONG>(l), static_cast<LONG>(t), static_cast<LONG>(r), static_cast<LONG>(b)};
    }
    const bool bindTargets = !ab_no_targets(), bindRest = !ab_no_binds();  // the A/B's levels
    if (bindTargets)
        context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvTwin, dsvTwin);
    if (bindRest) {
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        if (cutRaster)
            context->RSSetState(cutRaster.Get());
        if (hybrid) {
            context->OMGetBlendState(&gameBlend, gameBlendFactor, &gameSampleMask);
            context->OMSetBlendState(over_blend(), nullptr, 0xffffffff);
        }
        context1->VSSetConstantBuffers1(0, kSlots, vsF, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, psF, psFirst, psNum);
        context->PSSetShaderResources(0, kSrvSlots, srvTwin);
    }
    // The deferred light's march over the eye's own depth and GBuffer (t20-22 the game's t2-4, cb12 the game's View)
    ComPtr<ID3D11PixelShader> marchGamePs;
    bool marching = false;
    if (screenLight && bindRest && config.lightEyeMarch) {
        context->PSGetShader(&marchGamePs, nullptr, nullptr);
        ID3D11Buffer* view = nullptr;
        for (int i = 0; i < kSlots && !view; ++i)
            if (ps[i]) {
                const auto sh = shadows.find(ps[i]);
                if (sh != shadows.end() && shadow_view(sh->second))
                    view = ps[i];
            }
        if (ID3D11PixelShader* twinPs = view ? eye_march_ps(marchGamePs.Get()) : nullptr) {
            context->PSSetShader(twinPs, nullptr, 0);
            view = eye_drawn_view(view, e);  // (the eye where it is drawn: R2's cut)
            context->PSSetConstantBuffers(12, 1, &view);
            ID3D11ShaderResourceView* eyeTex[3] = {srvs[2], srvs[3], srvs[4]};
            context->PSSetShaderResources(20, 3, eyeTex);
            marching = true;
            ++totals.eyeMarches;
        }
    }
    // The focus views' leaf edges at the eye's coarseness (the opacity mask's discard twin)
    ComPtr<ID3D11PixelShader> leafGamePs;
    bool leafing = false;
    ComPtr<ID3D11Buffer> leafGameCb;
    UINT leafSlot = 13;
    if (!marching && bindRest) {
        context->PSGetShader(&leafGamePs, nullptr, nullptr);
        leafing = leaf_bind(leafGamePs.Get(), leaf_class(call.instances, call.count, false), leafSlot, leafGameCb);
    }
    {
        std::string label;
        if (gpuTimer.sampling()) {
            D3D11_RENDER_TARGET_VIEW_DESC ld{};
            if (rtvs[0])
                rtvs[0]->GetDesc(&ld);
            label = gpu_label("level %d, %d target%s (format %d)%s, %u x %u", level, rtTop, rtTop == 1 ? "" : "s",
                              static_cast<int>(ld.Format), dsv ? " on depth" : "", call.count, call.instances);
        }
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, mask ? kGpuEyeMask : traces ? kGpuEyeTrace : kGpuEyeDraw,
                                                label);
        el.lap(rtw.eyeSets);
        switch (ab_skips(2) ? -1 : static_cast<int>(call.entry)) {
            case -1: break;  // the A/B: the per-eye passes left out
            case hooks::kDrawIndexed: context->DrawIndexed(call.count, call.start, call.baseVertex); break;
            case hooks::kDraw: context->Draw(call.count, call.start); break;
            case hooks::kDrawIndexedInstanced:
                context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
                break;
            default: context->DrawInstanced(call.count, call.instances, call.start, call.startInstance); break;
        }
        el.lap(rtw.eyeDraw);
    }
    if (leafing) {
        context->PSSetShader(leafGamePs.Get(), nullptr, 0);
        ID3D11Buffer* old = leafGameCb.Get();
        context->PSSetConstantBuffers(leafSlot, 1, &old);
    }
    if (marching) {
        context->PSSetShader(marchGamePs.Get(), nullptr, 0);
        ID3D11Buffer* none = nullptr;
        context->PSSetConstantBuffers(12, 1, &none);
        ID3D11ShaderResourceView* noTex[3] = {};
        context->PSSetShaderResources(20, 3, noTex);
    }
    if (bindRest) {
        context->PSSetShaderResources(0, kSrvSlots, srvs);
        context1->VSSetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
        context->RSSetViewports(nVp, oldVp);
        context->RSSetScissorRects(nSc, oldSc);
        if (cutRaster)
            context->RSSetState(gameRaster.Get());
        if (hybrid)
            context->OMSetBlendState(gameBlend.Get(), gameBlendFactor, gameSampleMask);
    }
    if (bindTargets)
        context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvs, dsv);
    static uint64_t toneDumped[2] = {~0ull, ~0ull};
    // development: the tone pass's inputs as the focus view's redraw read them (once per eye a dump frame: saving
    // every input of every candidate stalled ACC past the hang watch, 12:40)
    if (toneLike && dumpNow && toneDumped[e] != fs.frame) {
        toneDumped[e] = fs.frame;
        for (int stage = 0; stage < 2; ++stage)
            for (int i = 0; i < kSlots; ++i) {
                ID3D11Buffer* b = stage == 0 ? vs[i] : ps[i];
                const auto sh = b ? shadows.find(b) : shadows.end();
                if (sh == shadows.end())
                    continue;
                std::string line;
                char num[32];
                for (size_t k = 0; k < sh->second.floats.size(); ++k) {
                    std::snprintf(num, sizeof(num), "%s%.7g", k ? " " : "", sh->second.floats[k]);
                    line += num;
                }
                simqvfr::logf("acc api focus: dump: tone pass eye %d %s%d (%zu floats, as ACC wrote them%s): %s", e,
                              stage == 0 ? "VS" : "PS", i, sh->second.floats.size(),
                              (stage == 0 ? vsF[i] : psF[i]) != b ? "; rewritten for the focus view" : "; bound as is",
                              line.c_str());
            }
        std::string list;
        for (int i = 0; i < kSrvSlots; ++i) {
            if (!srvs[i])
                continue;
            ComPtr<ID3D11Resource> gr;
            srvs[i]->GetResource(&gr);
            D3D11_RESOURCE_DIMENSION dim{};
            gr->GetType(&dim);
            char one[96];
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                D3D11_TEXTURE2D_DESC gd{};
                static_cast<ID3D11Texture2D*>(gr.Get())->GetDesc(&gd);
                std::snprintf(one, sizeof(one), " t%d %ux%u f%d%s;", i, gd.Width, gd.Height, static_cast<int>(gd.Format),
                              srvTwin[i] != srvs[i] ? " twin" : "");
                if (srvTwin[i] != srvs[i]) {
                    ComPtr<ID3D11Resource> tr;
                    srvTwin[i]->GetResource(&tr);
                    dump_texture(static_cast<ID3D11Texture2D*>(tr.Get()),
                                 "tone-" + std::to_string(e) + "-t" + std::to_string(i) + "-twin");
                }
                dump_texture(static_cast<ID3D11Texture2D*>(gr.Get()), "tone-" + std::to_string(e) + "-t" + std::to_string(i));
            } else {
                std::snprintf(one, sizeof(one), " t%d dim %d;", i, static_cast<int>(dim));
            }
            list += one;
        }
        simqvfr::logf("acc api focus: dump: eye %d's tone pass inputs:%s", e, list.c_str());
    }
    if (toneLike) {  // the focus view's final image when the layer composes
        static unsigned toneDraws[2] = {0, 0};
        if (toneDraws[e]++ < 4 || fs.frame % 600 == 0)
            simqvfr::logf("acc api focus: tone pass eye %d (frame %llu): the game's viewport %.0f,%.0f %.0fx%.0f; ours %.1f,%.1f "
                          "%.1fx%.1f, %s; the scissor's left %.0f",
                          e, static_cast<unsigned long long>(fs.frame), oldVp[0].TopLeftX, oldVp[0].TopLeftY, oldVp[0].Width,
                          oldVp[0].Height, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height,
                          eyeScreen ? "over the eye's screen" : "over the focus view alone", static_cast<double>(sc.left));
        eye_size_tone_made(e, rtvTwin[0]);
        focus_trace::final_format(rt0Format);
    }
    if constexpr (simqvfr::kDevBuild) {
        if ((call.count == 2376 || call.count == 1296) && rtTop >= 1 && rtvTwin[0]) {
            ++noteLights;
            noteLightCbs += static_cast<uint64_t>(rewritten);
            ComPtr<ID3D11Resource> t;
            rtvTwin[0]->GetResource(&t);
            t.As(&afterLightsNow);
            if (srvs[8] && srvTwin[8] && srvTwin[8] != srvs[8]) {  // the mask the light reads
                ComPtr<ID3D11Resource> g, tw;
                srvs[8]->GetResource(&g);
                srvTwin[8]->GetResource(&tw);
                g.As(&maskGameNow);
                tw.As(&maskTwinNow);
            }
        }
        // The focus scene colour right after this light draw.
        if (afterLightsNow) {  // copied right after each light draw: the last one's result stays
            D3D11_TEXTURE2D_DESC d{};
            afterLightsNow->GetDesc(&d);
            D3D11_TEXTURE2D_DESC have{};
            if (afterLights)
                afterLights->GetDesc(&have);
            if (!afterLights || have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) {
                afterLights.Reset();
                D3D11_TEXTURE2D_DESC td = d;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                td.CPUAccessFlags = 0;
                td.MiscFlags = 0;
                td.Usage = D3D11_USAGE_DEFAULT;
                if (FAILED(device->CreateTexture2D(&td, nullptr, &afterLights)))
                    afterLightsNow.Reset();
            }
            if (afterLights) {
            hooks::Bypass through;
            simqvfr::copy_region(context1, afterLights.Get(), 0, 0, 0, 0, afterLightsNow.Get(), 0, nullptr, "api_focus.cpp:5948");
            }
            afterLightsNow.Reset();
        }
        if (call.count == 4 && call.instances == 1 && rtTop == 1 && !dsv && rtvs[0]) {
            D3D11_RENDER_TARGET_VIEW_DESC md{};
            rtvs[0]->GetDesc(&md);
            if (md.Format == DXGI_FORMAT_B8G8R8A8_UNORM || md.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
                ++noteMaskClear;
        }
    }
    if (dumpNow && call.count <= 4 && call.instances == 1)  // full-screen passes: their parameters, the game's and the focus view's
        dump_dispatch(context, e, call.count, call.instances, ps, psF, srvs, srvTwin, kSrvSlots, true);
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), kSrvSlots);
    release_buffers(vs, kSlots);
    release_buffers(ps, kSlots);
    for (int i = 0; i < rtTop; ++i) {
        note_stage_target(rtvs[i], rtvTwin[i], "draw", call.count, call.instances);
        dump_pass(e, rtvs[i], rtvTwin[i], "draw", call.count, call.instances);
    }
    if (mask && rtvs[0] && rtvTwin[0]) {
        ++noteMask;
        ComPtr<ID3D11Resource> g, t;
        rtvs[0]->GetResource(&g);
        rtvTwin[0]->GetResource(&t);
        g.As(&maskGameNow);
        t.As(&maskTwinNow);
    }
    ++fs.eyeDraws;
    ++totals.eyeDrawsReissued;
    windowCbsRewritten += static_cast<uint64_t>(rewritten);
    totals.cbsRewritten += static_cast<uint64_t>(rewritten);
    el.lap(rtw.eyeRestore);
    ++rtw.eyeRedraws;
    ++rtw.kindCount[kind];
    rtw.kindTicks[kind] += rt::ticks() - redraw0;
    return true;
}

constexpr int kCsSrvSlots = 32, kCsUavSlots = 8;

// A per-eye dispatch (one eye's View, every UAV of the eye pair's or half size): dispatched again for that eye's focus
// view, its groups scaled by the focus/eye size (8x8 groups over 3462x2781 = 433x348 -> 195x157 over 1558x1251).
// A dispatch with no View building an eye's HZB (2026-11-15 10:39 census): every UAV a 2D texture of neither eye-pair
// size, reading an HZB already known (its later mips: that HZB's eye) or the eye depth (its first mip: the eye from the
// view's UV maximum in its parameters, (X1+W)/BW for eye 1, W/BW for eye 0). Its UAV textures are marked as that eye's
// HZB (twinned at their own size and mips). -1: not one.
int hzb_eye(ID3D11Buffer* const (&cs)[kSlots], ID3D11ShaderResourceView* const* srvs, int nSrvs,
            ID3D11UnorderedAccessView* const* uavs, int nUavs) {
    const auto tex2d = [](ID3D11View* v, ComPtr<ID3D11Resource>& r, D3D11_TEXTURE2D_DESC& d) {
        v->GetResource(&r);
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
            return false;
        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
        return true;
    };
    bool anyUav = false;
    for (int i = 0; i < nUavs; ++i)
        if (uavs[i]) {
            ComPtr<ID3D11Resource> r;
            D3D11_TEXTURE2D_DESC d{};
            const bool isTex2d = tex2d(uavs[i], r, d);
            if (!pc::hzb_uav_shape(isTex2d, isTex2d && *size_class(d.Width, d.Height), d.MipLevels))
                return -1;
            anyUav = true;
        }
    if (!anyUav)
        return -1;
    int e = -1;
    bool readsEyeDepth = false;
    for (int i = 0; i < nSrvs; ++i)
        if (srvs[i]) {
            ComPtr<ID3D11Resource> r;
            D3D11_TEXTURE2D_DESC d{};
            if (!tex2d(srvs[i], r, d))
                continue;
            if (const auto it = mipTwinEye.find(r.Get()); it != mipTwinEye.end())
                e = it->second;
            else if (*size_class(d.Width, d.Height) == 'E' && eyeDepth && r.Get() == eyeDepth.Get())
                readsEyeDepth = true;
        }
    if (e < 0 && readsEyeDepth) {
        // The view's UV maximum, as it is or half a texel in (UE's InputViewportMaxBound). The pass's own parameters
        // are the buffer's first floats; the rest of a pooled 4096-byte buffer is whatever a pass before it left
        // (2026-11-15 10:54: both eyes' HZBs were taken for eye 1's from such a leftover), so those decide, and the
        // whole buffer only when they don't.
        const double bw = eyeBuffer[0], end1 = eyes[1].eyeRectMin[0] + eyes[1].eyeSize[0], end0 = eyes[0].eyeSize[0];
        const auto is = [](float f, double v) { return std::fabs(f - v) <= 2e-6 * v; };
        for (const size_t reach : {size_t{32}, size_t{1} << 20}) {
            bool has1 = false, has0 = false, round1 = false;
            for (ID3D11Buffer* b : cs) {
                const auto s = b ? shadows.find(b) : shadows.end();
                if (s == shadows.end() || shadow_view(s->second))
                    continue;
                const size_t n = std::min(reach, s->second.floats.size());
                // When the right eye ends exactly at the targets' edge (a 40% launch: (2076 + 2076) / 4152), its UV
                // maximum is 1.0, a value found in many buffers: it says nothing (both eyes' HZBs were taken for eye
                // 1's on first load at 40%, until a rebuild; 2026-11-25 analysis of the orange block).
                const bool roundEnd1 = std::fabs(end1 / bw - 1.0) < 1e-9;
                for (size_t i = 0; i < n; ++i) {
                    const float f = s->second.floats[i];
                    has1 = has1 || (!roundEnd1 && is(f, end1 / bw)) || is(f, (end1 - 0.5) / bw);
                    round1 = round1 || (roundEnd1 && is(f, 1.0));
                    has0 = has0 || is(f, end0 / bw) || is(f, (end0 - 0.5) / bw);
                }
            }
            if (!has1 && !has0 && round1)
                has1 = true;  // the 1.0 alone (no left-eye value beside it): the right eye's, as before
            e = has1 && !has0 ? 1 : has0 && !has1 ? 0 : -1;
            if (e >= 0 || has1 || has0) {
                if (e < 0)
                    e = has1 ? 1 : 0;  // both: as before this rule
                break;
            }
        }
    }
    if (e < 0)
        return -1;
    for (int i = 0; i < nUavs; ++i)
        if (uavs[i]) {
            ComPtr<ID3D11Resource> r;
            D3D11_TEXTURE2D_DESC d{};
            tex2d(uavs[i], r, d);
            if (mipTwinEye.emplace(r.Get(), e).second) {
                srvTwins.clear();  // views of it looked at before it was known (no twin then): made again
                uavTwins.clear();
                simqvfr::logf("acc api focus: eye %d's HZB: %ux%u, %u mips (format %d), twinned at its own size", e, d.Width,
                              d.Height, d.MipLevels, static_cast<int>(d.Format));
            } else {
                mipTwinEye[r.Get()] = e;
            }
            hzbSize[0] = d.Width;
            hzbSize[1] = d.Height;
            // The focus pair's HZB sits in its twin at half its size: a pair too big for the main HZB (the largest
            // chain: ACC has smaller ones too, 512x512, whose consumers work at their own scale) is made again within
            // it, once per size of it (focus_for's sizing). (2026-11-28: the small chain taken for it remade the focus
            // views every frame.)
            if (d.Width * d.Height > mainHzb[0] * mainHzb[1]) {
                mainHzb[0] = d.Width;
                mainHzb[1] = d.Height;
                if (focusW && (focusW > static_cast<int>(mainHzb[0]) - 2 || focusH > 2 * static_cast<int>(mainHzb[1]))) {
                    simqvfr::logf("acc api focus: the focus views (%dx%d) past the HZB's %ux%u: made again within it", focusW,
                                  focusH, mainHzb[0], mainHzb[1]);
                    outputSizeChanged = true;
                }
            }
        }
    return e;
}

void reissue_eye_dispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z) {
    simqvfr::gpu_marks::mark(context, "before our eye dispatch (groups x)", x);
    ObserverClock clock(windowEyeCpuMs);
    // From the prepass on: UE builds the HZB between the prepass and the base pass.
    if (!config.eyePasses || !focusW || !eyes[0].valid || !eyes[1].valid || !x || !y || (fs.base == 0 && fs.prepass == 0))
        return;
    ID3D11Buffer* cs[kSlots] = {};
    UINT csFirst[kSlots] = {}, csNum[kSlots] = {};
    context1->CSGetConstantBuffers1(0, kSlots, cs, csFirst, csNum);
    int e = -1;
    for (ID3D11Buffer* b : cs) {
        const auto s = b ? shadows.find(b) : shadows.end();
        if (s == shadows.end() || !shadow_view(s->second))
            continue;
        const int ve = eye_of(s->second.floats);
        const float* size = vec(s->second.floats, fv::kViewSizeAndInvSize);
        if (std::fabs(size[0] - eyes[ve].eyeSize[0]) > 0.5f || std::fabs(size[1] - eyes[ve].eyeSize[1]) > 0.5f)
            continue;
        e = e == -1 || e == ve ? ve : 2;
    }
    ID3D11UnorderedAccessView* uavs[kCsUavSlots] = {};
    context->CSGetUnorderedAccessViews(0, kCsUavSlots, uavs);
    // Before the base pass only HZB builds are drawn again, whatever View a stale binding still holds; after it, a
    // dispatch with no eye View may be one too.
    // UE computes its fog volumes before the base pass, each eye's with its View bound: noted with their eye, not
    // dispatched again (the focus view's volume is resampled from the eye's).
    for (ID3D11UnorderedAccessView* u : uavs)
        note_fog_volume(u, e);
    bool isHzb = false;
    if (e == -1 || fs.base == 0) {
        ID3D11ShaderResourceView* in[kCsSrvSlots] = {};
        context->CSGetShaderResources(0, kCsSrvSlots, in);
        const int he = hzb_eye(cs, in, kCsSrvSlots, uavs, kCsUavSlots);
        if (focus_trace::on)
            focus_trace::hzb_seen(in, kCsSrvSlots, uavs, kCsUavSlots, he);
        release_all(reinterpret_cast<ID3D11View* const*>(in), kCsSrvSlots);
        if (he >= 0) {
            e = he;
            isHzb = true;
            ++fs.hzbDispatches;
        } else if (fs.base == 0) {
            e = -1;
        }
    }
    ID3D11UnorderedAccessView* uavTwin[kCsUavSlots] = {};
    bool any = false, ok = e == 0 || e == 1;
    for (int i = 0; ok && i < kCsUavSlots; ++i)
        if (uavs[i]) {
            any = true;
            ok = (uavTwin[i] = twin_uav(uavs[i])) != nullptr;
        }
    if (focus_trace::on && ok && any)
        focus_trace::role(isHzb ? "hzb" : "eye-dispatch");
    if (!ok || !any) {
        if ((e == 0 || e == 1) && any) {
            ++windowEyeSkipped;
            focus_trace::skip(focus_trace::kSkipEye);
        }
        release_all(reinterpret_cast<ID3D11View* const*>(uavs), kCsUavSlots);
        release_buffers(cs, kSlots);
        return;
    }
    flush_batch(4);
    mapEye = e;  // (the room: its post geometry after its DLSS)
    build_value_map();
    ID3D11Buffer* csF[kSlots];
    drawGrid = LightGrid{};
    const CallerScope caller(kCallerDispatchRedraw);
    const int rewritten = focus_cbs(cs, csF, e);
    ID3D11ShaderResourceView* srvs[kCsSrvSlots] = {};
    ID3D11ShaderResourceView* srvTwin[kCsSrvSlots] = {};
    context->CSGetShaderResources(0, kCsSrvSlots, srvs);
    for (int i = 0; i < kCsSrvSlots; ++i) {
        srvTwin[i] = srvs[i];
        if (srvs[i])
            if (ID3D11ShaderResourceView* t = twin_srv(srvs[i]))
                srvTwin[i] = t;
    }
    // Fed by a tracing pass whose image was resampled from the eye: its outputs are resampled from the eye's as well.
    // (The hybrid with the game's own filter: dispatched again below like any per-eye pass, on the hybrid image.)
    if (config.traceUpscale && !(config.traceHybrid && config.hybridGameFilter) && !isHzb && !tracedTextures.empty() &&
        !ab_skips(2)) {
        bool fed = false;
        ComPtr<ID3D11Texture2D> unfiltered;
        for (int i = 0; i < kCsSrvSlots && !fed; ++i)
            if (srvs[i]) {
                ComPtr<ID3D11Resource> r;
                srvs[i]->GetResource(&r);
                fed = tracedTextures.count(r.Get()) != 0;
                if (fed)
                    r.As(&unfiltered);
            }
        // The eye's own output is read after ACC's dispatch has written it (pendingFilter, on_dispatch_after_cut):
        // resampled here, before it, the focus views got an older frame's filter image from ACC's pool, displaced by
        // the head's motion since (2026-11-27 dump 6006: the ambulance's reflection jumping with the head, left and
        // right focus views apart). This frame's own inputs (the trace, the hybrid) are ready now.
        const bool readsOutput = !config.traceHybrid && !config.filterFromTrace;
        if (fed && readsOutput && trace_ready_for(e)) {
            PendingFilter& pf = pendingFilter;
            pf = PendingFilter{};
            pf.active = true;
            pf.e = e;
            pf.x = x;
            pf.y = y;
            pf.unfiltered = unfiltered;
            for (int i = 0; i < kCsUavSlots; ++i) {
                pf.game[i] = uavs[i];
                pf.twin[i] = uavTwin[i];
            }
            if (traceComputeLogged < 2) {
                ++traceComputeLogged;
                simqvfr::logf("acc api focus: eye %d: a compute pass fed by the reflections (%u x %u groups) not dispatched again: "
                              "the eye's output resampled into the focus view's once ACC has written it", e, x, y);
            }
            release_all(reinterpret_cast<ID3D11View* const*>(srvs), kCsSrvSlots);
            release_all(reinterpret_cast<ID3D11View* const*>(uavs), kCsUavSlots);
            release_buffers(cs, kSlots);
            ++fs.eyeDispatches;
            ++totals.eyeDispatchesReissued;
            return;
        }
        if (fed && resample_traced_compute(e, uavs, uavTwin, kCsUavSlots, unfiltered.Get())) {
            if (traceComputeLogged < 2) {
                ++traceComputeLogged;
                simqvfr::logf("acc api focus: eye %d: a compute pass fed by the reflections (%u x %u groups) not dispatched again: "
                              "the eye's output resampled into the focus view's", e, x, y);
            }
            for (int i = 0; i < kCsUavSlots; ++i) {
                note_stage_target(uavs[i], uavTwin[i], "compute", x, y);
                dump_pass(e, uavs[i], uavTwin[i], "resample", x, y);
            }
            release_all(reinterpret_cast<ID3D11View* const*>(srvs), kCsSrvSlots);
            release_all(reinterpret_cast<ID3D11View* const*>(uavs), kCsUavSlots);
            release_buffers(cs, kSlots);
            ++fs.eyeDispatches;
            ++totals.eyeDispatchesReissued;
            return;
        }
    }
    swap_light_grid(srvs, srvTwin, kCsSrvSlots, e);
    if (dumpNow)  // Ctrl+Alt+D: the compute shader and its parameters, the game's and the focus view's (offline look)
        dump_dispatch(context, e, x, y, cs, csF, srvs, srvTwin);
    // A texture bound for writing reads as unbound: the game's UAVs off first, its SRVs back after.
    ID3D11UnorderedAccessView* none[kCsUavSlots] = {};
    const bool bindTargets = !ab_no_targets(), bindRest = !ab_no_binds();  // the A/B's levels
    if (bindTargets)
        context->CSSetUnorderedAccessViews(0, kCsUavSlots, none, nullptr);
    if (bindRest)
        context->CSSetShaderResources(0, kCsSrvSlots, srvTwin);
    if (bindTargets)
        context->CSSetUnorderedAccessViews(0, kCsUavSlots, uavTwin, nullptr);
    if (bindRest)
        context1->CSSetConstantBuffers1(0, kSlots, csF, csFirst, csNum);
    const double sx = static_cast<double>(focusW) / eyes[e].eyeSize[0], sy = static_cast<double>(focusH) / eyes[e].eyeSize[1];
    {
        const UINT gx = static_cast<UINT>(std::ceil(x * sx - 1e-6)), gy = static_cast<UINT>(std::ceil(y * sy - 1e-6));
        std::string label;
        if (gpuTimer.sampling()) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            if (uavs[0])
                uavs[0]->GetDesc(&ud);
            label = gpu_label("%ux%ux%u groups (the eye's %ux%u), UAV format %d", gx, gy, z, x, y, static_cast<int>(ud.Format));
        }
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, isHzb ? kGpuHzb : kGpuEyeDispatch, label);
        if (!ab_skips(2))
            context->Dispatch(gx, gy, z);
    }
    if (bindTargets)
        context->CSSetUnorderedAccessViews(0, kCsUavSlots, none, nullptr);
    if (bindRest)
        context->CSSetShaderResources(0, kCsSrvSlots, srvs);
    if (bindTargets)
        context->CSSetUnorderedAccessViews(0, kCsUavSlots, uavs, nullptr);
    if (bindRest)
        context1->CSSetConstantBuffers1(0, kSlots, cs, csFirst, csNum);
    for (int i = 0; i < kCsUavSlots; ++i) {
        note_stage_target(uavs[i], uavTwin[i], "compute", x, y);
        dump_pass(e, uavs[i], uavTwin[i], "compute", x, y);
    }
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), kCsSrvSlots);
    release_all(reinterpret_cast<ID3D11View* const*>(uavs), kCsUavSlots);
    release_buffers(cs, kSlots);
    ++fs.eyeDispatches;
    ++totals.eyeDispatchesReissued;
    windowCbsRewritten += static_cast<uint64_t>(rewritten);
    totals.cbsRewritten += static_cast<uint64_t>(rewritten);
}

// After the per-eye passes, at the first pass at output resolution (DLSS: taller than the eye targets) or the frame's
// end: the lit scene colour (the base pass's target 0, lighting added into it) twin against the eye's.
// With the light gate: every other eye-size target the per-eye passes drawn again wrote this frame (AO, reflections),
// twin against eye, as it stands now (UE reuses its targets: the last pass into each is named). Which stage a
// difference in the light comes from.
std::unordered_map<int, int> stageImages;  // per format and eye

}  // namespace api_focus_impl

}  // namespace acc
