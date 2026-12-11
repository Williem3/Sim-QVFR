// ACC's API route: the Direct3D 11 observers (engine/context_hooks.h) that drive everything.

#include "games/acc/api_focus/observers.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <vector>
#include <cstdint>

#include "dev_build.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/api_focus_trace.h"
#include "engine/gpu_marks.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/cut_draw.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/eye_reissue.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/mvr_probes.h"
#include "games/acc/api_focus/pass_compare.h"
#include "games/acc/api_focus/room.h"
#include "games/acc/api_focus/shader_diag.h"
#include "games/acc/api_focus/shader_variants.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

void on_draw_call(ID3D11DeviceContext* context, const hooks::DrawCall& call) {
    if (unobserved_draw(call.entry))
        return;  // (round 3 never saw these: acc_rt_mvr_sticky's hook only)
    if (periphery_dlaa_in_eval())
        return;  // NGX's own calls inside ACC's DLSS
    std::lock_guard guard(mutex);
    ObserverClock clock(windowObserverMs);
    renderThread = GetCurrentThreadId();
    new_frame_if_needed();
    // acc_rt_state_once: everything below but an MVR draw's bookkeeping reads the game's state (the trace's pass record,
    // the focus views' redraw, the census, the gates, our passes): the game's own back first
    if (!drawWasMvr || dumpNow || focus_trace::on)
        state_put_back(kSoRedraw);
    if (focus_trace::on)
        focus_trace::pass_begin(context, false, call.count, call.instances, 0, static_cast<int>(call.entry));
    simqvfr::gpu_marks::mark(context, "before game draw", ++marksDraws);
    room_post_geometry();
    const bool thisMvr = drawWasMvr;
    drawWasMvr = false;
    // acc_rt_census (own room): this draw with the cut on, and which of MVR, a per-eye redraw, a pair redraw it got
    const bool roomDraw = room_census_now() && cut_now();
    if (roomDraw && thisMvr) {
        room_census_mvr(context);
        roomCensus.draw(true, false, false);
    }
    const bool pairPassDraw = call.instances >= 2 && gbDsv && (gbRtCount == 0 || gbRtCount >= 3);
    if (mvrActive && !pairPassDraw)
        room_to_twins();  // MVR's passes are over (for now): the focus views' work reads the twins from here
    if (thisMvr && dumpNow && !mvrInstancing) {  // (the probes are NVAPI's)
        mvr_probe(context, call);
        ComPtr<ID3D11VertexShader> gvs;
        context->VSGetShader(&gvs, nullptr, nullptr);
        if (gvs)
            mvr_pixel_probe(context, call, gvs.Get());
    }
    if (thisMvr) {  // drawn with its focus views: no redraw; the frame's bookkeeping as a redraw would have kept it
        const bool base = gbRtCount >= 3;
        ++(base ? fs.base : fs.prepass);
        ++(base ? totals.baseReissued : totals.reissued);
        if (focus_trace::on) {
            focus_trace::role(base ? "base(mvr)" : "prepass(mvr)");
            if (base) {
                ID3D11RenderTargetView* all[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
                context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, all, nullptr);
                focus_trace::base_targets(all, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
                release_all(reinterpret_cast<ID3D11View* const*>(all), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
            }
        }
        static uint64_t booked[2] = {~0ull, ~0ull};
        if (booked[base ? 1 : 0] != fs.frame) {
            booked[base ? 1 : 0] = fs.frame;
            ID3D11RenderTargetView* rt[1] = {};
            ID3D11DepthStencilView* ds = nullptr;
            context->OMGetRenderTargets(1, rt, &ds);
            if (ds) {
                ComPtr<ID3D11Resource> hold;
                if (ID3D11Texture2D* d = texture_of(ds, hold)) {
                    twin_dsv(ds);  // its twin made (the room is copied into it)
                    eyeDepth = d;
                    twinDepth = twinTextures[d].texture;
                }
                ds->Release();
            }
            if (base && fs.gateDue) {  // acccpu3: what the gates compare, as the per-eye base redraw books it (MVR has none)
                ID3D11RenderTargetView* all[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
                context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, all, nullptr);
                for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                    ComPtr<ID3D11Resource> hold;
                    eyeTargets[i] = all[i] ? texture_of(all[i], hold) : nullptr;
                    const auto it = eyeTargets[i] ? twinTextures.find(eyeTargets[i].Get()) : twinTextures.end();
                    twinTargets[i] = it != twinTextures.end() ? it->second.texture : nullptr;
                }
                release_all(reinterpret_cast<ID3D11View* const*>(all), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
            }
            if (rt[0]) {
                if (base && !frameScene)
                    rt[0]->GetResource(&frameScene);
                if (base && config.dlaa && !frameColourTwin && twin_rtv(rt[0])) {
                    ComPtr<ID3D11Resource> hold;
                    if (ID3D11Texture2D* t = texture_of(rt[0], hold))
                        if (const auto it = twinTextures.find(t); it != twinTextures.end())
                            frameColourTwin = it->second.texture;
                }
                rt[0]->Release();
            }
        }
        return;
    }
    if (mvrIsolate && !mvrDumped && call.instances < 2 && fs.base > 0 && eyeDepth)
        mvr_isolate_dump();
    if (dumpNow && mvrBaseTarget && !mvrDumped && call.instances < 2 && fs.base > 0) {
        mvrDumped = true;
        flush_batch(4);
        ComPtr<ID3D11Texture2D> t;
        if (SUCCEEDED(mvrBaseTarget.As(&t))) {
            dump_texture(t.Get(), "mvr-base0-game");
            if (ID3D11Texture2D* tw = twin_texture(mvrBaseTarget.Get()))
                dump_texture(tw, "mvr-base0-twin");
        }
        simqvfr::logf("acc api focus: MVR dump: the base pass's first target with the room (x %d, focus pair %dx%d) and its "
                      "twin", mvr_room_x(), pair_width(), focusH);
    }
    if (fs.abOff) {
        if (roomDraw)
            roomCensus.draw(false, false, false);
        return;
    }
    copy_dlaa_into_outputs(context);  // after ACC's DLSS for the right eye
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    // acc_rt_bound_mirror: the targets as the game bound them (no references taken: none released below)
    const bool fromMirror = rtBoundMirror && boundMirror.valid && !periphery_dlaa_in_eval();
    if (fromMirror) {
        std::memcpy(rtvs, boundMirror.rtv, sizeof(rtvs));
        dsv = boundMirror.dsv;
        ++boundMirrorUses;
        if (rtBoundMirrorCheck) {  // acc_rt_bound_mirror_check: the context's own answer compared
            ID3D11RenderTargetView* got[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
            ID3D11DepthStencilView* gotDs = nullptr;
            context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, got, &gotDs);
            ++boundMirrorChecked;
            ComPtr<ID3D11Resource> hold;
            const bool same = std::memcmp(got, rtvs, sizeof(got)) == 0 && gotDs == dsv && texture_of(gotDs, hold) == boundMirror.dsvTex;
            if (!same && boundMirrorDiffer++ < 8)
                simqvfr::logf("acc rt bound mirror: DIFFERS at frame %llu: kept rtv0 %p dsv %p, the context's rtv0 %p dsv %p",
                              static_cast<unsigned long long>(fs.frame), static_cast<void*>(rtvs[0]), static_cast<void*>(dsv),
                              static_cast<void*>(got[0]), static_cast<void*>(gotDs));
            release_all(reinterpret_cast<ID3D11View* const*>(got), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
            if (gotDs)
                gotDs->Release();
        }
    } else {
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ++boundMirrorReads;
    }
    int rtCount = 0, rtTop = 0;
    for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (rtvs[i]) {
            ++rtCount;
            rtTop = i + 1;
        }
    const auto done = [&] {
        if (fromMirror)
            return;  // (no references taken)
        release_all(reinterpret_cast<ID3D11View* const*>(rtvs), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
        if (dsv)
            dsv->Release();
    };
    const bool pair = pc::is_pair(call.instances, call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced);
    if (!pair || trace_frame()) {  // the census: the per-eye work (the two-eye draws are understood; all in the cut's trace)
        static const char* kinds[] = {"DI", "D", "DII", "DI_"};
        const int k = call.entry == hooks::kDrawIndexed ? 0 : call.entry == hooks::kDraw ? 1
                      : call.entry == hooks::kDrawIndexedInstanced ? 2 : 3;
        census_record(context, kinds[k], call.count, call.instances, call.start, false);
    }
    ComPtr<ID3D11Resource> dsvRes;
    ID3D11Texture2D* depthTex = fromMirror ? boundMirror.dsvTex : texture_of(dsv, dsvRes);
    const bool onEyeDepth = depthTex && eyeDepth && depthTex == eyeDepth.Get();
    // Gates. The depth gate at the base pass's first draw (3+ targets on the eye depth) once a real share of the frame's
    // prepass was drawn again (a stray two-eye depth draw before UE's clear made the first build gate too early,
    // 2026-11-15 08:30); the GBuffer gate at the first other draw once the base pass was.
    if (dumpNow && poseCheckFrame != fs.frame && rtCount >= 3 && onEyeDepth &&
        fs.prepass >= std::max<uint64_t>(4, previousPrepass / 2)) {
        poseCheckFrame = fs.frame;
        dump_pose_check();
    }
    if (fs.gateDue && !fs.depthDone && rtCount >= 3 && onEyeDepth &&
        fs.prepass >= std::max<uint64_t>(4, previousPrepass / 2)) {  // 4: ACC's garage has 7-9 prepass draws (13:18)
        fs.depthDone = true;
        fs.depthCounted = depth_gate();
    }
    if (fs.gateDue && fs.depthCounted && !fs.gbufferDone && config.base &&
        fs.base >= std::max<uint64_t>(4, previousBase / 2) && !(pair && rtCount >= 3 && onEyeDepth)) {
        fs.gbufferDone = true;
        gbuffer_gate();
    }
    // After the base pass (acc_api_focus_after): the velocity pass (one R16G16 target) and translucency (one or two
    // targets: scene colour, ACC's separate translucency). Translucency blends over lit scene colour, which the focus
    // twins hold only once the per-eye lighting passes are drawn again: drawn now, not gated yet.
    DXGI_FORMAT rt0Format = DXGI_FORMAT_UNKNOWN;
    if (rtvs[0]) {
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rtvs[0]->GetDesc(&rd);
        rt0Format = rd.Format;
    }
    pc::PairFacts pairFacts;
    pairFacts.instances = call.instances;
    pairFacts.instancedEntry = call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced;
    pairFacts.rtCount = rtCount;
    pairFacts.dsv = dsv != nullptr;
    pairFacts.rt0 = rtvs[0] != nullptr;
    pairFacts.rt0Format = static_cast<int>(rt0Format);
    pairFacts.base = config.base;
    pairFacts.after = config.after;
    const pc::PairRoles pairRoles = pc::pair_roles(pairFacts, focus_trace::on);
    const bool velocityDraw = pairRoles.velocity;
    const bool translucentDraw = pairRoles.translucent;
    if (fs.gateDue && fs.depthCounted && !fs.velocityDone && !velocityDraw &&
        fs.velocity >= std::max<uint64_t>(4, previousVelocity / 2)) {
        fs.velocityDone = true;
        velocity_gate();
    }
    const bool prepassDraw = pairRoles.prepass;
    const bool baseDraw = pairRoles.base;
    if (focus_trace::on) {
        focus_trace::near_miss("velocity", pairRoles.velocityVerdict);
        focus_trace::role(prepassDraw ? "prepass" : baseDraw ? "base" : velocityDraw ? "velocity" : translucentDraw ? "translucent" : "");
    }
    if (config.shaders && (prepassDraw || baseDraw || velocityDraw || translucentDraw))
        mvr_census_draw(context, prepassDraw ? 0 : baseDraw ? 1 : velocityDraw ? 2 : 3);
    if (fs.gateDue && !fs.lightDone)
        light_gate_if_due(rtvs[0]);
    if (config.dlaa && !pair && fs.base > 0 && fs.eyeDraws + fs.eyeDispatches >= 2) {
        if (focus_trace::on && !fs.dlaaDone) {
            focus_trace::tallest(rtvs[0]);
            if (past_scene(rtvs[0]))
                focus_trace::scene_end(scene_end_rule(rtvs[0]));
        }
        if (!fs.dlaaDone && past_scene(rtvs[0]))
            run_focus_dlaa(context);
        if (fs.gateDue && fs.dlaaDone && rtCount == 1 && !dsv && !(fs.dlaaGated[0] && fs.dlaaGated[1])) {
            D3D11_VIEWPORT gvp{};
            UINT one = 1;
            context->RSGetViewports(&one, &gvp);
            if (one)
                dlaa_gate(context, gvp, rtvs[0]);
        }
        if (config.tone && fs.dlaaDone && rtCount == 1 && !dsv && rtvs[0] && !(fs.toneDone[0] && fs.toneDone[1])) {
            D3D11_VIEWPORT gvp{};
            UINT one = 1;
            context->RSGetViewports(&one, &gvp);
            D3D11_TEXTURE2D_DESC target{};
            const int e = one ? output_pass_eye(gvp, rtvs[0], target) : -1;
            // acc_tone_single_claim: the eye's focus final image already made this frame by its eye-size tone pass (FSR:
            // tone-mapped at the render size, then upscaled and sharpened; this output-size pass is the sharpen, drawn
            // again it laid FSR's sharpen over the focus view's untone-mapped colour)
            const bool madeAlready = e >= 0 && fixToneSingle.load(std::memory_order_relaxed) && toneMade[e] == fs.frame;
            if (madeAlready && !fs.toneDone[e]) {
                fs.toneDone[e] = true;
                static unsigned afterLogged = 0;
                if (afterLogged++ < 2)
                    simqvfr::logf("acc api focus: eye %d: an output-size pass after the eye's own tone pass (FSR's sharpen) "
                                  "left as the game draws it: the focus view's final image is the tone pass's", e);
            } else if (e >= 0 && !fs.toneDone[e] && eyes[e].valid) {
                fs.toneDone[e] = true;
                focus_trace::role("tone");
                toneRectangleNow = -1;
                reissue_tone(context, call, e, gvp, rtvs[0]);
                if (focus_trace::on)  // (its DrawRectangle: matched, not, or not reached)
                    focus_trace::tone_claim("output", e, &gvp, rtvs[0], toneRectangleNow);
            }
        }
    }
    if (!pair && acc_dlss_now() && rtTop == 1 && !dsv && rtvs[0] && (fs.frame % 300 == 7 || toneProbeLogs < 6)) {
        // Diagnostics (the right focus view not updated on track, 2026-11-24 12:09): every one-target pass after ACC's
        // DLSS with a 3D texture bound (tone mapping candidates), and what the redraw makes of it.
        ID3D11ShaderResourceView* probeSrvs[kSrvSlots] = {};
        context->PSGetShaderResources(0, kSrvSlots, probeSrvs);
        bool volume = false;
        for (ID3D11ShaderResourceView* v : probeSrvs)
            if (v) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                v->GetDesc(&sd);
                volume = volume || sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D;
                v->Release();
            }
        if (volume) {
            ++toneProbeLogs;
            D3D11_VIEWPORT pvp{};
            UINT one = 1;
            context->RSGetViewports(&one, &pvp);
            int lvl = 0;
            const int pe = one ? eye_of_viewport_level(pvp, lvl) : -1;
            ComPtr<ID3D11Resource> hold;
            D3D11_TEXTURE2D_DESC td{};
            if (ID3D11Texture2D* t = texture_of(rtvs[0], hold))
                t->GetDesc(&td);
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rtvs[0]->GetDesc(&rd);
            simqvfr::logf("acc api focus: tone probe frame %llu: a pass after ACC's DLSS at %.0f,%.0f %.0fx%.0f into %ux%u "
                          "(format %d, view %d): eye %d level %d, target twin %s, eyes valid %d %d, eye sizes %.0fx%.0f at %.0f",
                          static_cast<unsigned long long>(fs.frame), pvp.TopLeftX, pvp.TopLeftY, pvp.Width, pvp.Height,
                          td.Width, td.Height, static_cast<int>(td.Format), static_cast<int>(rd.Format), pe, lvl,
                          twin_rtv(rtvs[0]) ? "yes" : "NO", eyes[0].valid, eyes[1].valid, eyes[1].eyeSize[0],
                          eyes[1].eyeSize[1], eyes[1].eyeRectMin[0]);
        }
    }
    if (!pair && reissue_eye_draw(context, call, rtvs, rtTop, dsv)) {
        slack_queue(0);
        if (roomDraw)
            roomCensus.draw(false, true, false);
        done();
        return;
    }
    if (!prepassDraw && !baseDraw && !velocityDraw && !translucentDraw) {
        if (roomDraw)
            roomCensus.draw(false, false, false);
        done();
        return;
    }
    if (roomDraw)  // (a pair draw of the scene passes: drawn again for the focus views below)
        roomCensus.draw(false, false, true);
    const double t0 = qpc_ms();
    // The View buffers bound: their twins (any slot: UE's slots move per shader).
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
    ID3D11Buffer* vsTwin[kSlots], * psTwin[kSlots];
    int views = 0, otherViews = 0;
    // An eye View is a View whose BufferSize is the depth target this draw draws into: UE's other perspective Views
    // (ACC's planar reflection at 0,0, 2048x512; the shadow passes binding the main View over a shadow map) aren't, and
    // one taken for the left eye made its focus box and the gate's mapping wrong in most frames (2026-11-15 08:49).
    D3D11_TEXTURE2D_DESC depthDesc{};
    if (depthTex)
        depthTex->GetDesc(&depthDesc);
    bool psBound = false;  // (phase 7: a View left in the pixel stage of a draw without a pixel shader)
    {
        ID3D11PixelShader* p = nullptr;
        context->PSGetShader(&p, nullptr, nullptr);
        psBound = p != nullptr;
        if (p)
            p->Release();
    }
    int staleIgnored = 0;
    const auto swap = [&](ID3D11Buffer* const (&in)[kSlots], ID3D11Buffer* (&out)[kSlots], bool pixel) {
        for (int i = 0; i < kSlots; ++i) {
            out[i] = in[i];
            if (!shadowed_size(buffer_bytes(in[i])))
                continue;
            const auto s = shadows.find(in[i]);
            if (s == shadows.end() || !shadow_view(s->second))
                continue;
            const float* bufferSize = vec(s->second.floats, fv::kBufferSizeAndInvSize);
            const float viewWidth = vec(s->second.floats, fv::kViewSizeAndInvSize)[0];
            const float viewHeight = vec(s->second.floats, fv::kViewSizeAndInvSize)[1];
            // And one of a side-by-side pair filling the target: two views and UE's gap across it (3462 + 2 + 3462 of
            // 6928), its height (2781 of 2784). ACC's planar reflection draws into the eye targets' corner with
            // BufferSize the eye pair's (rect 0,0, 2048x512, its own projection): taken as the left eye's when it came
            // first in a frame, it made eye 0's focus box and gate wrong in most gates (2026-11-15 09:32).
            // (UE's targets can be wider than the pair: at a low periphery, eyes 778 wide, they were 2048 on track,
            // the planar reflection's width, and no focus views were drawn: 2026-11-24 17:14)
            const pc::ViewVerdict viewVerdict =
                pc::eye_view({bufferSize[0], bufferSize[1], viewWidth, viewHeight, static_cast<float>(depthDesc.Width),
                              static_cast<float>(depthDesc.Height), eyeBuffer[0], eyeBuffer[1], baseDraw},
                             focus_trace::on);
            if (focus_trace::on)
                focus_trace::near_miss("eye View", viewVerdict.v);
            // C4 (phase 6): a View that is no eye's into the eye pair's depth (ACC's planar mirror, 1024x256 at 0,0 of
            // the scene targets in accset4), per window: its View, target, the recognisers' claim, MVR's ask, the test
            if (focus_trace::on && viewVerdict.kind == pc::ViewKind::kOtherShape && depthDesc.Width &&
                std::fabs(depthDesc.Width - eyeBuffer[0]) < 0.5f && std::fabs(depthDesc.Height - eyeBuffer[1]) < 0.5f) {
                settings_trace::MirrorDraw md;
                md.viewW = static_cast<int>(viewWidth);
                md.viewH = static_cast<int>(viewHeight);
                md.rectX = static_cast<int>(vec(s->second.floats, fv::kViewRectMin)[0]);
                md.rectY = static_cast<int>(vec(s->second.floats, fv::kViewRectMin)[1]);
                md.bufferW = static_cast<int>(bufferSize[0]);
                md.bufferH = static_cast<int>(bufferSize[1]);
                if (rtvs[0]) {
                    ComPtr<ID3D11Resource> hold;
                    D3D11_TEXTURE2D_DESC td{};
                    if (ID3D11Texture2D* t = texture_of(rtvs[0], hold))
                        t->GetDesc(&td);
                    md.target = std::to_string(td.Width) + "x" + std::to_string(td.Height) + " " +
                                pc::format_name(static_cast<int>(td.Format));
                } else {
                    md.target = "none (depth only)";
                }
                md.role = prepassDraw ? "prepass" : baseDraw ? "base" : velocityDraw ? "velocity" : translucentDraw ? "translucent" : "";
                md.intoRoom = mvrActive && roomScale > 1.001 && (prepassDraw || baseDraw);
                md.twinned = rtvs[0] && rtvTwins.count(rtvs[0]) != 0;  // (its target has a focus twin)
                md.viewTest = viewVerdict.v.yes ? std::string("claimed")
                              : viewVerdict.v.refusal.test ? std::string(viewVerdict.v.refusal.test) : std::string("refused");
                focus_trace::mirror_draw(md);
            }
            if (viewVerdict.kind == pc::ViewKind::kOtherShape) {
                // (phase 8: only for draws into the eye pair's depth; the shadow passes' Views stay as they were)
                const bool intoEyeDepth = depthDesc.Width && std::fabs(depthDesc.Width - eyeBuffer[0]) < 0.5f &&
                                          std::fabs(depthDesc.Height - eyeBuffer[1]) < 0.5f;
                const bool unusedStage = pixel && !psBound && intoEyeDepth;
                const bool ignored = unusedStage && fixMirrorStale.load(std::memory_order_relaxed);
                if (focus_trace::on && (prepassDraw || baseDraw)) {
                    settings_trace::OtherView ov;
                    ov.draw = prepassDraw ? "prepass" : "base";
                    ov.stage = pixel ? "ps" : "vs";
                    ov.slot = i;
                    ov.viewW = static_cast<int>(viewWidth);
                    ov.viewH = static_cast<int>(viewHeight);
                    ov.what = std::fabs(depthDesc.Width - eyeBuffer[0]) < 0.5f ? "into the eye depth (the mirror's kind)"
                                                                              : "over another depth target";
                    ov.unusedStage = unusedStage;
                    ov.ignored = ignored;
                    focus_trace::other_view(ov);
                }
                if (ignored) {
                    ++staleIgnored;
                    continue;
                }
                ++otherViews;
                continue;
            }
            // A larger pair, or a smaller one met in a base pass draw (3+ targets on its depth: no half-size pass is one),
            // as when ACC's DLSS goes back on: the eye pair's targets again.
            if (viewVerdict.kind == pc::ViewKind::kAdopt) {
                std::memcpy(eyeBuffer, bufferSize, sizeof(eyeBuffer));
                for (EyeFocus& ef : eyes)
                    ef = EyeFocus{};  // this frame's boxes again, from the eye pair's own Views
                focusW = focusH = outW = outH = 0;  // and the focus size from them; twins made for a smaller pair go
                roomMaxFocus[0] = roomMaxFocus[1] = 0;  // (the room measured again in these targets)
                clear_post_set();
                clear_twin_views();
                rtvTwins.clear();
                dsvTwins.clear();
                srvTwins.clear();
                uavTwins.clear();
                twinTextures.clear();
                mipTwinEye.clear();
                fog_volumes_clear();
                eyeDepth.Reset();
                twinDepth.Reset();
                simqvfr::logf("acc api focus: the eye pair's targets are %gx%g (each eye %gx%g)", eyeBuffer[0], eyeBuffer[1],
                              viewWidth, vec(s->second.floats, fv::kViewSizeAndInvSize)[1]);
                vram_estimate_line(eyeBuffer[0], eyeBuffer[1]);
            } else if (viewVerdict.kind == pc::ViewKind::kOtherPairSize) {
                ++otherViews;  // a pair of another size (the half-size targets)
                continue;
            }
            if (ID3D11Buffer* t = twin_view(in[i])) {
                out[i] = t;
                ++views;
            }
        }
    };
    // MVR on: a prepass or base pass draw whose shader has no twin goes into the room with the rest
    const bool intoRoom = mvrActive && roomScale > 1.001 && (prepassDraw || baseDraw) && room_fits();
    if (intoRoom && mvrIsolate == 1) {  // isolate: MVR's draws alone
        for (ID3D11Buffer* b : vs)
            if (b)
                b->Release();
        for (ID3D11Buffer* b : ps)
            if (b)
                b->Release();
        done();
        return;
    }
    if (intoRoom)
        enter_room();
    swap(vs, vsTwin, false);
    swap(ps, psTwin, true);
    struct LeaveRoom {
        bool on;
        ~LeaveRoom() {
            if (on)
                leave_room();
        }
    } leaveRoom{intoRoom};
    const auto finish = [&] {
        for (ID3D11Buffer* b : vs)
            if (b)
                b->Release();
        for (ID3D11Buffer* b : ps)
            if (b)
                b->Release();
        done();
        fs.ms += qpc_ms() - t0;
    };
    // Any other perspective View bound (a reflection's in one stage while an earlier draw's eye Views are still bound
    // in another): not an eye pair draw.
    if (!views || otherViews) {
        if (otherViews) {
            ++windowOtherDepth;  // the shadow passes: Views of the eyes over another depth target
            ++noteOtherDepth;
            focus_trace::skip(focus_trace::kSkipOtherDepth);
        } else {
            ++windowNoView;
            ++noteNoView;
            ++totals.skippedNoView;
        }
        finish();
        return;
    }
    bool pairParamsNow = false;
    int pairParamsSlot = -1;
    if (pairParamsOn) {  // the glass's reflection march: the focus pair's scale (pair_params_cb)
        mapEye = -1;
        build_value_map();
        // Last frame's colour as the focus views read it. ACC's history is its previous DLSS output; the focus views'
        // own is that texture's twin in the post set (our DLSS output at the shown size, outW x outH from 0): stable
        // and anti-aliased as the eye's (2026-11-27 16:10 run: this frame's scene colour instead took the band away
        // but flickered between frosted and glossy). Without it: this frame's scene colour (pair_history_srv).
        pairPostHistory = nullptr;
        if (!intoRoom && !postPhase && outW && outH) {
            ID3D11ShaderResourceView* in[kSrvSlots] = {};
            context->PSGetShaderResources(0, kSrvSlots, in);
            for (ID3D11ShaderResourceView* v : in)
                if (v) {
                    if (!pairPostHistory) {
                        ComPtr<ID3D11Resource> r;
                        v->GetResource(&r);
                        if (periphery_dlaa_is_output(r.Get()))
                            if (const auto it = otherPhase.twinTextures.find(r.Get());
                                it != otherPhase.twinTextures.end() && it->second.texture)
                                pairPostHistory = it->second.texture.Get();
                    }
                    v->Release();
                }
        }
        double fbw = intoRoom ? eyeBuffer[0] : pair_buffer_width(), fbh = intoRoom ? eyeBuffer[1] : pair_buffer_height();
        double fw = focusW, fh = focusH;
        const double x0 = intoRoom ? mvr_room_x() : 0;
        if (pairPostHistory) {
            D3D11_TEXTURE2D_DESC hd{};
            pairPostHistory->GetDesc(&hd);
            fbw = hd.Width;
            fbh = hd.Height;
            fw = outW;
            fh = outH;
        }
        if (fbw > 0 && fbh > 0 && fw > 0 && fh > 0) {
            pairPrev[0] = static_cast<float>(fw / (2 * fbw));
            pairPrev[1] = static_cast<float>(fh / (2 * fbh));
            pairPrev[2] = static_cast<float>((x0 + fw / 2.0) / fbw);
            pairPrev[3] = static_cast<float>(fh / (2 * fbh));
            pairPrevSet = true;
        }
        for (int i = 0; i < kSlots; ++i)
            if (ps[i] && psTwin[i] == ps[i]) {
                psTwin[i] = pair_params_cb(ps[i]);
                if (psTwin[i] != ps[i]) {
                    pairParamsNow = true;
                    pairParamsSlot = i;
                }
            }
        pairPrevSet = false;
    }
    // Only into the eye pair's depth target (the Views' BufferSize): UE's shadow depth passes draw two-eye too.
    ID3D11DepthStencilView* dsvTwin = intoRoom ? dsv : twin_dsv(dsv);
    if (intoRoom) {
        for (int i = 0; i < rtTop; ++i)
            if (rtvs[i]) {
                room_clear(rtvs[i]);
                room_note_target(rtvs[i]);
            }
        room_note_target(dsv);
        mvrRoomDirty = true;
        ++roomRedraws;
        if ((dumpNow || mvrIsolate) && baseDraw && !mvrBaseTarget && rtvs[0])  // the isolate dumps' colour target
            rtvs[0]->GetResource(&mvrBaseTarget);
    }
    if (!dsvTwin) {
        D3D11_TEXTURE2D_DESC d{};
        if (depthTex)
            depthTex->GetDesc(&d);
        const bool eyeSize = std::fabs(static_cast<float>(d.Width) - eyeBuffer[0]) < 0.5f &&
                             std::fabs(static_cast<float>(d.Height) - eyeBuffer[1]) < 0.5f;
        ++(eyeSize ? windowNoTwin : windowOtherDepth);
        ++(eyeSize ? noteNoTwin : noteOtherDepth);
        totals.skippedNoTwin += eyeSize ? 1 : 0;
        if (!eyeSize)
            focus_trace::skip(focus_trace::kSkipOtherDepth);
        finish();
        return;
    }
    ID3D11RenderTargetView* rtvTwin[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    for (int i = 0; i < rtTop; ++i)
        if (rtvs[i] && !(rtvTwin[i] = intoRoom ? rtvs[i] : twin_rtv(rtvs[i]))) {
            ++windowNoTwin;
            ++totals.skippedNoTwin;
            if (focus_trace::on)
                focus_trace::no_twin("two-eye draw", rtvs[i]);
            finish();
            return;
        }
    // Screen-space inputs of the eye pair's size read from their twins.
    ID3D11ShaderResourceView* srvs[kSrvSlots] = {};
    ID3D11ShaderResourceView* srvTwin[kSrvSlots] = {};
    int srvSwapped = 0;
    if (!prepassDraw) {
        context->PSGetShaderResources(0, kSrvSlots, srvs);
        if (intoRoom)
            room_inputs(srvs, kSrvSlots);
        for (int i = 0; i < kSrvSlots; ++i) {
            srvTwin[i] = srvs[i];
            if (srvs[i] && !intoRoom) {
                // The glass's history (ACC's previous DLSS output): its twin in the scene's set holds nothing (the
                // focus views' post set has the real one), so every reflection hit fetched black: the focus glass's
                // band (2026-11-27 analysis). The focus views' own scene colour of this frame instead, copied once.
                if (pairParamsOn && (frameColourTwin || pairPostHistory)) {
                    ComPtr<ID3D11Resource> r;
                    srvs[i]->GetResource(&r);
                    if (periphery_dlaa_is_output(r.Get()))
                        if (ID3D11ShaderResourceView* h = pairPostHistory ? post_history_srv(pairPostHistory) : pair_history_srv()) {
                            srvTwin[i] = h;
                            ++srvSwapped;
                            continue;
                        }
                }
                if (ID3D11ShaderResourceView* t = twin_srv(srvs[i])) {
                    srvTwin[i] = t;
                    ++srvSwapped;
                }
            }
        }
        if (!intoRoom)  // the forward-lit draws' light grids (the translucency)
            pair_light_grid(ps, psTwin, kSlots, srvs, srvTwin, kSrvSlots);
        static uint64_t pairGlassDumped = ~0ull;
        static int pairGlassDumps = 0;
        if (pairParamsNow && dumpNow && (pairGlassDumped != fs.frame || pairGlassDumps < 16)) {
            if (pairGlassDumped != fs.frame)
                pairGlassDumps = 0;
            pairGlassDumped = fs.frame;
            ++pairGlassDumps;
            ID3D11ShaderResourceView* all[32] = {};
            ID3D11ShaderResourceView* allTwin[32] = {};
            context->PSGetShaderResources(0, 32, all);
            for (int i = 0; i < 32; ++i)
                allTwin[i] = i < kSrvSlots ? srvTwin[i] : (all[i] && !intoRoom && highSrvTwins ? twin_srv(all[i]) : nullptr);
            dump_dispatch(context, -1, call.count, call.instances, ps, psTwin, all, allTwin, 32, true);
            for (ID3D11ShaderResourceView* v : all)
                if (v)
                    v->Release();
        }
        static unsigned pairInputsLogged = 0;
        if (pairParamsNow && pairInputsLogged < 2) {  // the glass's inputs: which the focus views read as twins
            ++pairInputsLogged;
            std::string list;
            for (int i = 0; i < kSrvSlots; ++i)
                if (srvs[i]) {
                    std::string one;
                    describe_resource(srvTwin[i] ? srvTwin[i] : srvs[i], one);
                    list += " t" + std::to_string(i) + " " + one + (srvTwin[i] != srvs[i] ? " (twin)" : intoRoom ? " (room)" : "") + ";";
                }
            simqvfr::logf("acc api focus: the focus pair's glass draw (%u vertices, room %s): previous screen %.6f %.6f %.6f %.6f; "
                          "inputs:%s", call.count, intoRoom ? "yes" : "no", pairPrev[0], pairPrev[1], pairPrev[2], pairPrev[3],
                          list.c_str());
        }
    }
    D3D11_VIEWPORT oldVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nVp, oldVp);
    D3D11_RECT oldSc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&nSc, oldSc);
    D3D11_VIEWPORT vp = {0, 0, static_cast<float>(pair_width()), static_cast<float>(focusH),
                         nVp ? oldVp[0].MinDepth : 0.0f, nVp ? oldVp[0].MaxDepth : 1.0f};
    D3D11_RECT sc = {0, 0, pair_width(), focusH};
    if (roomPhase) {  // into the room
        vp.TopLeftX = static_cast<float>(mvr_room_x());
        sc = room_rect();
    }
    // The glass's trace over the eye's image: drawn now (the batch executed first, the translucency's order kept).
    const GlassTwin* glass = nullptr;
    ComPtr<ID3D11Buffer> glassEyeCb[14];
    ComPtr<ID3D11ShaderResourceView> glassEyeSrv[8];
    if (glassTraceOn && pairParamsNow && pairParamsSlot >= 0 && !intoRoom && !prepassDraw) {
        ComPtr<ID3D11PixelShader> gamePs;
        context->PSGetShader(&gamePs, nullptr, nullptr);
        glass = glass_twin(gamePs.Get(), static_cast<uint32_t>(pairParamsSlot));
        if (glass && glass->resources.size() > 8)
            glass = nullptr;
        if (glass) {
            // the eye's own: its draw's buffers as the cut gives them (its View and parameters at the cut's size)
            const bool cut = cut_now() && cut_for(-1);
            if (cut) {
                enter_cut();
                mapEye = -1;
                build_value_map();
            }
            for (const auto& [from, to] : glass->cbs) {
                ComPtr<ID3D11Buffer> g;
                if (from < static_cast<uint32_t>(kSlots))
                    g = ps[from];
                else
                    context->PSGetConstantBuffers(from, 1, &g);
                ID3D11Buffer* e = g.Get();
                if (cut && e) {
                    ID3D11Buffer* v = twin_view(e);
                    e = v && v != e ? v : pair_params_cb(e);
                }
                glassEyeCb[to] = e;
            }
            if (cut) {
                leave_cut();
                mapEye = -1;
                build_value_map();
            }
            int k = 0;
            for (const auto& [from, to] : glass->resources) {
                if (from < static_cast<uint32_t>(kSrvSlots))
                    glassEyeSrv[k] = srvs[from];
                else
                    context->PSGetShaderResources(from, 1, glassEyeSrv[k].ReleaseAndGetAddressOf());
                ++k;
            }
            flush_batch(4);
            ++glassDraws;
        }
    }
    // A dump frame (Ctrl+Alt+D): the glass draws' inputs saved for an offline replay of the trace (2026-11-28: the focus
    // glass frosted below the launch periphery): the game's pixel shader, every constant buffer as the game bound it,
    // as the focus pair gets it and as the trace gets the eye's, the textures (the game's, the focus pair's twins, the
    // eye's for the trace), the sizes in play, and the target before and after.
    int glassDump = -1;
    if (glass && dumpNow) {
        if (glassDumpFrame != fs.frame) {
            glassDumpFrame = fs.frame;
            glassDumpsThisFrame = 0;
        }
        if (glassDumpsThisFrame < 4) {
            glassDump = static_cast<int>(glassDumpsThisFrame++);
            const std::string tag = "glass" + std::to_string(glassDump);
            ComPtr<ID3D11PixelShader> gps;
            context->PSGetShader(&gps, nullptr, nullptr);
            {
                std::vector<uint8_t> code;
                {
                    std::lock_guard sguard(shaderMutex);
                    if (const auto k = shaderCode.find(gps.Get()); k != shaderCode.end())
                        code = k->second;
                }
                const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(dumpFrame) + L"-" +
                                                        std::wstring(tag.begin(), tag.end()) + L"-ps.dxbc");
                if (FILE* f = open_write(path.c_str(), L"wb")) {
                    std::fwrite(code.data(), 1, code.size(), f);
                    std::fclose(f);
                }
            }
            std::string meta = "draw count " + std::to_string(call.count) + " instances " + std::to_string(call.instances) +
                               "\ncut " + std::to_string(cutW) + "x" + std::to_string(cutH) + " scale " + std::to_string(cutScale) +
                               " gap " + std::to_string(cutGap) + "\nfocus " + std::to_string(focusW) + "x" + std::to_string(focusH) +
                               " out " + std::to_string(outW) + "x" + std::to_string(outH) + " pairbuffer " +
                               std::to_string(pair_buffer_width()) + "x" + std::to_string(pair_buffer_height()) +
                               "\neyebuffer " + std::to_string(eyeBuffer[0]) + "x" + std::to_string(eyeBuffer[1]) + " output " +
                               std::to_string(outputSize[0]) + "x" + std::to_string(outputSize[1]) + " roomscale " +
                               std::to_string(roomScale) + " hzb " + std::to_string(hzbSize[0]) + "x" + std::to_string(hzbSize[1]) +
                               "\nvp " + std::to_string(vp.TopLeftX) + "," + std::to_string(vp.TopLeftY) + " " +
                               std::to_string(vp.Width) + "x" + std::to_string(vp.Height);
            for (int e = 0; e < 2; ++e)
                meta += "\neye" + std::to_string(e) + " rect " + std::to_string(eyes[e].eyeRectMin[0]) + "," +
                        std::to_string(eyes[e].eyeRectMin[1]) + " size " + std::to_string(eyes[e].eyeSize[0]) + "x" +
                        std::to_string(eyes[e].eyeSize[1]);
            for (const auto& [from, to] : glass->cbs)
                meta += "\ncb " + std::to_string(from) + " -> " + std::to_string(to);
            for (const auto& [from, to] : glass->resources)
                meta += "\nt " + std::to_string(from) + " -> " + std::to_string(to);
            for (int i = 0; i < kSlots; ++i) {
                if (ps[i])
                    write_floats(tag + "-cb" + std::to_string(i) + "-game", buffer_floats(ps[i]));
                if (psTwin[i] && psTwin[i] != ps[i])
                    write_floats(tag + "-cb" + std::to_string(i) + "-focus", buffer_floats(psTwin[i]));
            }
            for (const auto& [from, to] : glass->cbs)
                if (glassEyeCb[to])
                    write_floats(tag + "-cb" + std::to_string(from) + "-eye", buffer_floats(glassEyeCb[to].Get()));
            {
                int k = 0;
                for (const auto& [from, to] : glass->resources) {
                    ComPtr<ID3D11Resource> h1, h2;
                    if (ID3D11Texture2D* t = view_texture(glassEyeSrv[k].Get(), h1))
                        dump_texture(t, tag + "-t" + std::to_string(from) + "-eye");
                    if (from < static_cast<uint32_t>(kSrvSlots))
                        if (ID3D11Texture2D* t = view_texture(srvTwin[from], h2))
                            dump_texture(t, tag + "-t" + std::to_string(from) + "-focus");
                    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
                    if (glassEyeSrv[k])
                        glassEyeSrv[k]->GetDesc(&vd);
                    meta += "\nt" + std::to_string(from) + " eye view dim " + std::to_string(vd.ViewDimension) + " mips " +
                            std::to_string(vd.Texture2D.MostDetailedMip) + "+" + std::to_string(vd.Texture2D.MipLevels);
                    ++k;
                }
            }
            {
                ComPtr<ID3D11Resource> h;
                if (ID3D11Texture2D* t = view_texture(rtvTwin[0], h))
                    dump_texture(t, tag + "-target-before");
            }
            const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(dumpFrame) + L"-" +
                                                    std::wstring(tag.begin(), tag.end()) + L".txt");
            if (FILE* f = open_write(path.c_str(), L"wb")) {
                std::fwrite(meta.data(), 1, meta.size(), f);
                std::fclose(f);
            }
            simqvfr::logf("acc api focus: dump: %s saved (the glass draw's inputs for an offline replay)", tag.c_str());
        }
    }
    // Batched (the A/B's interleaved window and its draw-less levels aside): recorded, executed at the pass's end.
    const bool recorded = !glass && config.batch && fs.abSkip == 0 &&  // 9: interleaved
                          record_two_eye(context, call, rtTop, rtvs, dsv, rtvTwin, dsvTwin, vsTwin, vsFirst, vsNum, psTwin,
                                         psFirst, psNum, prepassDraw ? nullptr : srvTwin, vp, sc);
    if (recorded)
        slack_queue(1);
    const bool bindTargets = !recorded && !ab_no_targets(), bindRest = !recorded && !ab_no_binds();  // the A/B's levels
    ComPtr<ID3D11DepthStencilState> keptDss;
    ComPtr<ID3D11RasterizerState> keptRs;
    UINT keptRef = 0;
    if (!recorded && mvrActive) {  // (as the batched ones: tolerant depth tests while MVR runs)
        context->OMGetDepthStencilState(&keptDss, &keptRef);
        context->RSGetState(&keptRs);
        context->OMSetDepthStencilState(tolerant_depth(keptDss.Get()).Get(), keptRef);
        context->RSSetState((depth_writes(keptDss.Get()) ? receding_raster(keptRs.Get()) : tolerant_raster(keptRs.Get())).Get());
    }
    ID3D11ShaderResourceView* highGame[8] = {};
    ID3D11ShaderResourceView* highTwin[8] = {};
    bool highAny = false;
    if (bindTargets)
        context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvTwin, dsvTwin);
    if (bindRest) {
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        context1->VSSetConstantBuffers1(0, kSlots, vsTwin, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, psTwin, psFirst, psNum);
        if (srvSwapped)
            context->PSSetShaderResources(0, kSrvSlots, srvTwin);
        if (!intoRoom && !prepassDraw && highSrvTwins) {  // t24-31 as well (the glass's HZB and last frame's colour)
            context->PSGetShaderResources(kSrvSlots, 8, highGame);
            for (int i = 0; i < 8; ++i) {
                highTwin[i] = highGame[i] ? twin_srv(highGame[i]) : nullptr;
                highAny = highAny || highTwin[i];
                if (!highTwin[i])
                    highTwin[i] = highGame[i];
            }
            if (highAny) {
                context->PSSetShaderResources(kSrvSlots, 8, highTwin);
                highSrvSwaps += 1;
            }
        }
    }
    ComPtr<ID3D11PixelShader> glassGamePs;
    ComPtr<ID3D11Buffer> glassGameCb[14];
    ComPtr<ID3D11ShaderResourceView> glassGameSrv[8];
    if (glass && bindRest) {
        context->PSGetShader(&glassGamePs, nullptr, nullptr);
        context->PSSetShader(glass->ps.Get(), nullptr, 0);
        for (const auto& [from, to] : glass->cbs) {
            context->PSGetConstantBuffers(to, 1, glassGameCb[to].ReleaseAndGetAddressOf());
            ID3D11Buffer* b = glassEyeCb[to].Get();
            context->PSSetConstantBuffers(to, 1, &b);
        }
        int k = 0;
        for (const auto& [from, to] : glass->resources) {
            context->PSGetShaderResources(to, 1, glassGameSrv[k].ReleaseAndGetAddressOf());
            ID3D11ShaderResourceView* v = glassEyeSrv[k].Get();
            context->PSSetShaderResources(to, 1, &v);
            ++k;
        }
    }
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, baseDraw          ? kGpuBase
                                                                   : velocityDraw    ? kGpuVelocity
                                                                   : translucentDraw ? kGpuTranslucent
                                                                                     : kGpuPrepass);
        if (ab_skips(1) || recorded) {
        } else if (call.entry == hooks::kDrawIndexedInstanced)
            context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
        else
            context->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
    }
    if (!recorded && mvrActive) {
        context->OMSetDepthStencilState(keptDss.Get(), keptRef);
        context->RSSetState(keptRs.Get());
    }
    if (glassDump >= 0) {
        ComPtr<ID3D11Resource> h;
        if (ID3D11Texture2D* t = view_texture(rtvTwin[0], h))
            dump_texture(t, "glass" + std::to_string(glassDump) + "-target-after");
    }
    if (glass && bindRest) {
        context->PSSetShader(glassGamePs.Get(), nullptr, 0);
        for (const auto& [from, to] : glass->cbs) {
            ID3D11Buffer* b = glassGameCb[to].Get();
            context->PSSetConstantBuffers(to, 1, &b);
        }
        int k = 0;
        for (const auto& [from, to] : glass->resources) {
            ID3D11ShaderResourceView* v = glassGameSrv[k].Get();
            context->PSSetShaderResources(to, 1, &v);
            ++k;
        }
    }
    if (highAny)
        context->PSSetShaderResources(kSrvSlots, 8, highGame);
    for (ID3D11ShaderResourceView*& v : highGame)
        if (v) {
            v->Release();
            v = nullptr;
        }
    if (bindRest) {
        if (srvSwapped)
            context->PSSetShaderResources(0, kSrvSlots, srvs);
        context1->VSSetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
        context->RSSetViewports(nVp, oldVp);
        context->RSSetScissorRects(nSc, oldSc);
    }
    if (bindTargets)
        context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvs, dsv);
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), kSrvSlots);
    windowSrvs += static_cast<uint64_t>(srvSwapped);
    totals.srvsSwapped += static_cast<uint64_t>(srvSwapped);
    ++totals.reissued;
    if (baseDraw) {
        ++fs.base;
        ++totals.baseReissued;
        if (focus_trace::on)
            focus_trace::base_targets(rtvs, rtTop);
        if (!frameScene && rtvs[0])
            rtvs[0]->GetResource(&frameScene);
        if (config.dlaa && !frameColourTwin) {  // target 0: scene colour, lit by the per-eye passes after this
            ComPtr<ID3D11Resource> hold;
            if (ID3D11Texture2D* t = texture_of(rtvs[0], hold))
                if (const auto it = twinTextures.find(t); it != twinTextures.end())
                    frameColourTwin = it->second.texture;
        }
    } else if (velocityDraw) {
        ++fs.velocity;
        ++totals.velocityReissued;
        if (focus_trace::on)
            focus_trace::velocity_target(rtvs[0]);
        if (fs.gateDue) {
            ComPtr<ID3D11Resource> hold;
            eyeVelocity = texture_of(rtvs[0], hold);
            twinVelocity = eyeVelocity ? twinTextures[eyeVelocity.Get()].texture : nullptr;
        }
        if (config.dlaa && !frameVelocityTwin) {
            ComPtr<ID3D11Resource> hold;
            if (ID3D11Texture2D* t = texture_of(rtvs[0], hold))
                if (const auto it = twinTextures.find(t); it != twinTextures.end())
                    frameVelocityTwin = it->second.texture;
        }
    } else if (translucentDraw) {
        ++fs.translucent;
        ++totals.translucentReissued;
    } else {
        ++fs.prepass;
        if constexpr (simqvfr::kDevBuild) {
            PrepassSig g{};
            ID3D11VertexShader* vsh = nullptr;
            ID3D11PixelShader* psh = nullptr;
            context->VSGetShader(&vsh, nullptr, nullptr);
            context->PSGetShader(&psh, nullptr, nullptr);
            g.vs = vsh;
            g.ps = psh;
            if (vsh) vsh->Release();
            if (psh) psh->Release();
            g.count = call.count;
            g.instances = call.instances;
            ID3D11DepthStencilState* dss = nullptr;
            UINT ref = 0;
            context->OMGetDepthStencilState(&dss, &ref);
            if (dss) {
                D3D11_DEPTH_STENCIL_DESC dd{};
                dss->GetDesc(&dd);
                g.depthWrite = dd.DepthEnable ? static_cast<UINT>(dd.DepthWriteMask) : 9;
                g.depthFunc = static_cast<UINT>(dd.DepthFunc);
                g.stencil = dd.StencilEnable ? 1 : 0;
                dss->Release();
            }
            g.stencilRef = ref;
            ID3D11BlendState* bs = nullptr;
            FLOAT bf[4];
            UINT sm = 0;
            context->OMGetBlendState(&bs, bf, &sm);
            g.writeMask = 15;
            if (bs) {
                D3D11_BLEND_DESC bd{};
                bs->GetDesc(&bd);
                g.writeMask = bd.RenderTarget[0].RenderTargetWriteMask;
                bs->Release();
            }
            g.targets = static_cast<UINT>(rtTop);
            prepassNow.push_back(g);
        }
    }
    // What the gates compare: this frame's eye depth and GBuffer and their twins.
    if (prepassDraw || !eyeDepth) {
        eyeDepth = depthTex;
        twinDepth = twinTextures[depthTex].texture;
    }
    if (fs.gateDue && baseDraw)
        for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            ComPtr<ID3D11Resource> hold;
            eyeTargets[i] = i < rtTop ? texture_of(rtvs[i], hold) : nullptr;
            twinTargets[i] = eyeTargets[i] ? twinTextures[eyeTargets[i].Get()].texture : nullptr;
        }
    finish();
}

// ACC's DLSS evaluations (development builds): the cut's trace copies its targets at the first one of its frame.
void trace_watch(bool after, bool, void*, void*, void*, void*, void*, float, float, unsigned) {
    if (after)
        return;
    std::lock_guard guard(mutex);
    if (context1)
        trace_copy(context1.Get());
}

}  // namespace api_focus_impl

}  // namespace acc
