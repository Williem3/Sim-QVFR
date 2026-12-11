// ACC's API route: MVR plans and draws.

#include "games/acc/api_focus/mvr_draw.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <cstdint>

#include "engine/nvapi_stereo.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/room.h"
#include "games/acc/api_focus/rt_exact.h"
#include "games/acc/api_focus/shader_diag.h"
#include "games/acc/api_focus/shader_variants.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

// The old way's answers for the check (acc_rt_check), as the plan holds them
MvrPlan mvr_plan_old(ID3D11VertexShader* vs, ID3D11PixelShader* ps, ID3D11InputLayout* layout) {
    MvrPlan p;
    p.twin = vs ? mvr_twin(vs) : nullptr;
    if (p.twin && mvrInstancing)
        p.layoutOk = smvr_layout(layout, &p.layoutTwin);
    if (const auto v = mvrVariant.find(vs); v != mvrVariant.end() && v->second > 0 && mvrVariantCb[v->second])
        p.variantCb = mvrVariantCb[v->second].Get();
    if (!p.twin)
        return p;  // (no MVR draw: its pixel shader's twins are never asked for, as before)
    p.late = is_early_shader(vs);
    p.leaf = leaf_twin(ps, &p.leafSlot);
    if (p.leaf)
        if (const auto lt = leafTwins.find(ps); lt != leafTwins.end() && !lt->second.code.empty())
            p.leafCode = &lt->second.code;
    return p;
}

ID3D11PixelShader* mvr_plan_pos(MvrPlan& p, ID3D11PixelShader* gamePs, bool onLeaf, UINT& slot) {
    const int k = onLeaf ? 1 : 0;
    if (!p.posDone[k]) {
        p.posDone[k] = true;
        p.pos[k] = pos_twin(onLeaf ? p.leaf : gamePs, onLeaf ? p.leafCode : nullptr, &p.posSlot[k]);
    }
    slot = p.posSlot[k];
    return p.pos[k];
}

MvrPlan* mvr_plan(ID3D11VertexShader* vs, ID3D11PixelShader* ps, ID3D11InputLayout* layout) {
    const uint64_t t0 = rt::ticks();
    rt::Serialed<MvrPlan>& e = mvrPlans[rt::PlanKey{vs, ps, layout}];
    const bool hit = e.fresh(mvrPlanSerial);
    phase_use(1);
    if (!hit) {
        e.value = mvr_plan_old(vs, ps, layout);
        e.serial = mvrPlanSerial;
        ++rtw.planMisses;
    } else {
        ++rtw.planHits;
    }
    rtw.planTicks += rt::ticks() - t0;
    if (hit && rt_check_now(1)) {
        MvrPlan o = mvr_plan_old(vs, ps, layout);
        UINT s0 = 0, s1 = 0;
        ID3D11PixelShader* posOld = pos_twin(ps, nullptr, &s0);
        ID3D11PixelShader* posNew = mvr_plan_pos(e.value, ps, false, s1);
        // Round 5 (A.2): the position twin's slot compared only where there is a twin. Without one pos_twin leaves the
        // slot as given (0 here) while the plan keeps its default (12): a test run's "differs" were all that (the detail
        // line, cut at 200 characters, didn't show it). Every field compared is printed, each as plan/old.
        const bool slotSame = !posOld || s0 == s1;
        const bool same = o.twin == e.value.twin && o.layoutOk == e.value.layoutOk && o.layoutTwin == e.value.layoutTwin &&
                          o.variantCb == e.value.variantCb && o.leaf == e.value.leaf && o.leafSlot == e.value.leafSlot &&
                          o.leafCode == e.value.leafCode && o.late == e.value.late && posOld == posNew && slotSame;
        char what[480];
        std::snprintf(what, sizeof(what),
                      "MVR plan (vs %p ps %p layout %p), plan/old: twin %p/%p, layout ok %d/%d, layout twin %p/%p, "
                      "variant cb %p/%p, leaf %p/%p, leaf slot %u/%u, leaf code %p/%p, late %d/%d, position %p/%p, "
                      "position slot %u/%u%s",
                      static_cast<void*>(vs), static_cast<void*>(ps), static_cast<void*>(layout),
                      static_cast<void*>(e.value.twin), static_cast<void*>(o.twin), e.value.layoutOk ? 1 : 0,
                      o.layoutOk ? 1 : 0, static_cast<void*>(e.value.layoutTwin), static_cast<void*>(o.layoutTwin),
                      static_cast<void*>(e.value.variantCb), static_cast<void*>(o.variantCb),
                      static_cast<void*>(e.value.leaf), static_cast<void*>(o.leaf), e.value.leafSlot, o.leafSlot,
                      static_cast<const void*>(e.value.leafCode), static_cast<const void*>(o.leafCode),
                      e.value.late ? 1 : 0, o.late ? 1 : 0, static_cast<void*>(posNew), static_cast<void*>(posOld), s1,
                      s0, posOld ? "" : " (no position twin: its slot not compared)");
        rtCheckPlan.note(same, what);
    }
    return &e.value;
}

bool decide_boxes_r4(ID3D11Buffer* const* cbs, int n) {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (rt_mvr_plan() && boxesDecidedFrame == now && eyes[0].valid && eyes[1].valid && eyes[0].frame == now &&
        eyes[1].frame == now) {
        ++rtw.boxesSkipped;  // (decided: a later View of this frame only counts as another's, focus_for)
        return true;
    }
    const bool ok = decide_boxes(cbs, n);
    if (ok)
        boxesDecidedFrame = now;
    return ok;
}

// Round 4's MVR draw (acc_rt_mvr_plan and/or acc_rt_mvr_sticky on): the round 3 branch's work with the twins from the
// plan and the state the last MVR draw left (sticky) set only where it differs. False: not drawn with its focus views
// (the plain cut follows, the sticky state put back before it).
bool mvr_draw_r4(ID3D11DeviceContext* context, UINT instances, const D3D11_VIEWPORT* cv, rt::Laps& laps) {
    FastCut& f = fastCut;
    MvrSticky& s = mvrSticky;
    const bool planOn = rt_mvr_plan();
    const bool stickyOn = rt_mvr_sticky() && !dumpNow && !mvrIsolate;
    if (!stickyOn)
        sticky_flush(kStickyNotMvr);
    ComPtr<ID3D11VertexShader> vs;
    context->VSGetShader(&vs, nullptr, nullptr);
    const bool twinStillBound = s.active && vs.Get() == s.twin;
    if (twinStillBound)
        vs = s.gameVs;  // (the game bound no other since: its own is the one we put aside)
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11HullShader> hs;
    ComPtr<ID3D11DomainShader> ds;
    context->GSGetShader(&gs, nullptr, nullptr);
    context->HSGetShader(&hs, nullptr, nullptr);
    context->DSGetShader(&ds, nullptr, nullptr);
    laps.lap(rtw.cutMvrGets);
    const bool stages = gs || hs || ds;
    if (stages) {
        ++(ds || hs ? mvrTessellated : mvrGeometry);
        vs.Reset();
    }
    ComPtr<ID3D11InputLayout> gameLayout;
    ComPtr<ID3D11PixelShader> gamePs;
    MvrPlan* plan = nullptr;
    ID3D11VertexShader* twin = nullptr;
    ID3D11InputLayout* layoutTwin = nullptr;
    if (planOn) {
        if (vs) {
            if (mvrInstancing) {
                laps.lap(rtw.cutMvrLookups);
                context->IAGetInputLayout(&gameLayout);
            }
            context->PSGetShader(&gamePs, nullptr, nullptr);
            laps.lap(rtw.cutMvrGets);
            plan = mvr_plan(vs.Get(), gamePs.Get(), gameLayout.Get());
            twin = plan->twin;
            if (twin && mvrInstancing) {
                layoutTwin = plan->layoutTwin;
                if (!plan->layoutOk) {
                    ++smvrNoLayout;
                    twin = nullptr;
                }
            }
        }
    } else {  // (the plan off: round 3's lookups)
        twin = vs ? mvr_twin(vs.Get()) : nullptr;
        if (twin && mvrInstancing) {
            laps.lap(rtw.cutMvrLookups);
            context->IAGetInputLayout(&gameLayout);
            laps.lap(rtw.cutMvrGets);
            if (!smvr_layout(gameLayout.Get(), &layoutTwin)) {
                ++smvrNoLayout;
                twin = nullptr;
            }
        }
    }
    if (twin && !decide_boxes_r4(gb.cb[0], kSlots)) {
        ++mvrBoxesNotReady;
        twin = nullptr;
    }
    laps.lap(rtw.cutMvrLookups);
    if (!twin || !room_fits()) {
        if (!twin && !stages) {
            ++mvrNoTwin;
            note_no_twin(context, vs.Get());
        }
        laps.lap(rtw.cutMvrLookups);
        return false;
    }
    mvr_remap_update();
    ID3D11Buffer* variantCb = nullptr;
    if (plan) {
        variantCb = plan->variantCb;
    } else if (const auto v = mvrVariant.find(vs.Get()); v != mvrVariant.end() && v->second > 0 && mvrVariantCb[v->second]) {
        variantCb = mvrVariantCb[v->second].Get();
    }
    if (roomTargetsSerial != gbTargetsSerial) {  // the room: cleared once a frame per target, targets noted
        sticky_flush(kStickyTargets);  // (room_clear: our own work)
        roomTargetsSerial = gbTargetsSerial;
        ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* roomDs = nullptr;
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &roomDs);
        for (ID3D11RenderTargetView* v : rt)
            if (v) {
                room_clear(v);
                room_note_target(v);
            }
        room_note_target(roomDs);
        release_all(reinterpret_cast<ID3D11View* const*>(rt), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
        if (roomDs)
            roomDs->Release();
    }
    if (gbRtCount >= 3 && roomInputsSerial != gb.psSrvSerial) {  // the pass's twinned inputs in the room
        sticky_flush(kStickyOurWork);  // (room_inputs: our own copies)
        roomInputsSerial = gb.psSrvSerial;
        room_inputs(gb.psSrv, GameBindings::kSrvs);
    }
    mvrRoomDirty = true;
    drawWasMvr = true;
    laps.lap(rtw.cutMvrLookups);
    ID3D11Buffer* rcb = variantCb ? variantCb : mvrRemapCb.Get();
    const bool keepVs = stickyOn && s.active && twinStillBound && s.twin == twin;
    if (!keepVs)
        context->VSSetShader(twin, nullptr, 0);
    if (!(stickyOn && s.active && s.cb13 == rcb))
        context->VSSetConstantBuffers(13, 1, &rcb);
    else
        ++rtw.stickySetsSkipped;
    laps.lap(rtw.cutMvrSets);
    {  // the focus views' leaf edges: the discard twin, biased inside the room only (per draw: put back after it)
        if (!gamePs)
            context->PSGetShader(&gamePs, nullptr, nullptr);
        laps.lap(rtw.cutMvrGets);
        UINT leafSlot = 13;
        const int leafCls = leaf_class(instances, 1, true);
        ID3D11PixelShader* lt = plan ? plan->leaf : leaf_twin(gamePs.Get(), &leafSlot);
        if (plan)
            leafSlot = plan->leafSlot;
        if (lt && leafMipPercent[leafCls] > 0) {
            leaf_update(mvr_room_x(), pair_width(), focusH);
            if (leafCbRoom[leafCls]) {
                ++leafBinds[leafCls];
                f.leafPs = gamePs;
                f.leafSlot = leafSlot;
                context->PSGetConstantBuffers(leafSlot, 1, f.leafCb13.ReleaseAndGetAddressOf());
                context->PSSetShader(lt, nullptr, 0);
                ID3D11Buffer* cb = leafCbRoom[leafCls].Get();
                context->PSSetConstantBuffers(leafSlot, 1, &cb);
                f.leaf = true;
            }
        }
        if (posRemapOn && pos_cb_update()) {
            laps.lap(rtw.cutMvrLookups);
            UINT posSlot = 12;
            ID3D11PixelShader* pt = nullptr;
            if (plan) {
                pt = mvr_plan_pos(*plan, gamePs.Get(), f.leaf, posSlot);
            } else {
                ComPtr<ID3D11PixelShader> bound;
                context->PSGetShader(&bound, nullptr, nullptr);
                laps.lap(rtw.cutMvrGets);
                const std::vector<uint8_t>* code = nullptr;
                if (f.leaf)
                    if (const auto l = leafTwins.find(gamePs.Get()); l != leafTwins.end() && !l->second.code.empty())
                        code = &l->second.code;
                pt = pos_twin(bound.Get(), code, &posSlot);
            }
            if (pt) {
                f.pos = true;
                f.posGamePs = gamePs;
                f.posSlot = posSlot;
                context->PSGetConstantBuffers(posSlot, 1, f.posGameCb.ReleaseAndGetAddressOf());
                context->PSSetShader(pt, nullptr, 0);
                ID3D11Buffer* cb = posCb.Get();
                context->PSSetConstantBuffers(posSlot, 1, &cb);
            }
        }
    }
    laps.lap(rtw.cutMvrLookups);
    if (mvrInstancing) {
        f.smvr = true;
        if (layoutTwin) {
            f.smvrLayout = gameLayout;
            f.smvrLayoutSet = true;
            context->IASetInputLayout(layoutTwin);
        }
    } else if (!(stickyOn && s.active && s.twoViews)) {
        laps.lap(rtw.cutMvrSets);
        simqvfr::nvapi::set_two_views(context, true);
        laps.lap(rtw.cutNvOn);
    }
    D3D11_VIEWPORT two[3] = {cv[0], cv[0], cv[0]};
    two[1].TopLeftX = static_cast<float>(mvr_room_x());
    two[1].TopLeftY = 0;
    two[1].Width = static_cast<float>(pair_width());
    two[1].Height = static_cast<float>(focusH);
    two[2] = two[1];  // the same pair transform; each focus view clipped to its own rectangle by its scissor
    D3D11_RECT sc[3] = {
        {static_cast<LONG>(two[0].TopLeftX), static_cast<LONG>(two[0].TopLeftY),
         static_cast<LONG>(two[0].TopLeftX + two[0].Width), static_cast<LONG>(two[0].TopLeftY + two[0].Height)}};
    mvr_focus_scissors(mvr_room_x(), sc + 1);
    if (!(stickyOn && s.active && s.vpLive && std::memcmp(two, s.vp, sizeof(two)) == 0))
        context->RSSetViewports(3, two);
    else
        ++rtw.stickySetsSkipped;
    if (!(stickyOn && s.active && s.scLive && std::memcmp(sc, s.sc, sizeof(sc)) == 0))
        context->RSSetScissorRects(3, sc);
    else
        ++rtw.stickySetsSkipped;
    laps.lap(rtw.cutMvrSets);
    if (stickyOn) {
        phase_use(2);
        if (s.active)
            ++rtw.stickyKept;
        // (kept across draws from here: restore_cut_bound leaves these for the next MVR draw)
        s.active = true;
        s.twoViews = !mvrInstancing;
        s.vpLive = s.scLive = true;
        s.twin = twin;
        s.gameVs = vs;
        s.cb13 = rcb;
        std::memcpy(s.vp, two, sizeof(two));
        std::memcpy(s.sc, sc, sizeof(sc));
        if (rt_check_now(2)) {  // the context holds what the old way would have set for this draw
            ComPtr<ID3D11VertexShader> nowVs;
            context->VSGetShader(&nowVs, nullptr, nullptr);
            ID3D11Buffer* nowCb = nullptr;
            context->VSGetConstantBuffers(13, 1, &nowCb);
            D3D11_VIEWPORT nowVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
            UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            context->RSGetViewports(&nv, nowVp);
            D3D11_RECT nowSc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
            UINT ns = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            context->RSGetScissorRects(&ns, nowSc);
            const bool same = nowVs.Get() == twin && nowCb == rcb && nv == 3 && ns == 3 &&
                              std::memcmp(nowVp, two, sizeof(two)) == 0 && std::memcmp(nowSc, sc, sizeof(sc)) == 0;
            char what[200];
            std::snprintf(what, sizeof(what), "sticky MVR draw: vs %p (want %p), b13 %p (want %p), %u viewports, %u scissors%s",
                          static_cast<void*>(nowVs.Get()), static_cast<void*>(twin), static_cast<void*>(nowCb),
                          static_cast<void*>(rcb), nv, ns, std::memcmp(nowVp, two, sizeof(two)) ? ", viewports differ" : "");
            if (nowCb)
                nowCb->Release();
            rtCheckSticky.note(same, what);
        }
    }
    if (plan && plan->late) {  // acc_mvr_late_twins: a shader made before the session drawn with its focus views
        ++rtw.lateTwinDraws;
        phase_use(5);
    }
    f.mvr = true;
    f.mvrSticky = stickyOn;
    f.mvrVs = vs;
    f.active = true;
    ++mvrDraws;
    ++rtMvrDrawsFrame;
    ++cutDraws;
    ++cutFastDraws;
    return true;
}

// [experiment] acc_rt_buffer_info: a two-eye draw's slot in the cut (twin_view, then the translucency parameters in the
// pixel stage) with its shadow looked up once, and a slot with nothing to do bound as the game's while its answer's
// inputs hold (rt::NoneVerdict). acc_rt_check: every 64th answer also made the old way.
ID3D11Buffer* pair_slot_old(ID3D11Buffer* b, int st) {
    ID3D11Buffer* o = twin_view(b);
    if (!o || o == b)
        o = st == 1 ? pair_params_cb(b) : b;
    return o;
}

ID3D11Buffer* pair_slot_info(ID3D11Buffer* b, int st) {
    const uint64_t t0 = rt::ticks();
    ++rtw.infoSlotLooks;
    phase_use(0);
    const auto it = shadows.find(b);
    Shadow* sh = it == shadows.end() ? nullptr : &it->second;
    ID3D11Buffer* o = nullptr;
    bool fromVerdict = false;
    const int phase = cutPhase ? 1 : 0;
    if (sh && st == 1 && sh->none.holds(sh->generation, valueMap.stamp, pair_prev_key(), phase, pair_params_inputs())) {
        o = b;
        fromVerdict = true;
        ++rtw.infoNoneHits;
    } else {
        o = twin_view_of_shadow(b, sh);
        if (!o || o == b) {
            bool computed = false;
            o = st == 1 ? pair_params_cb_of_shadow(b, sh, true, &computed) : b;
            if (st == 1 && computed && o == b && sh && !shadow_view(*sh)) {
                sh->none.set(sh->generation, valueMap.stamp, pair_prev_key(), phase, pair_params_inputs());
                ++rtw.infoNoneSet;
            }
        }
    }
    rtw.infoTicks += rt::ticks() - t0;
    if (fromVerdict && rt_check_now(0)) {
        ID3D11Buffer* old = pair_slot_old(b, st);
        if (exactFrameNow) {  // ("acc rt exact:" the none-verdicts of an exact frame)
            ++rtExact[rt5_slot()].noneChecked;
            rtExact[rt5_slot()].noneDiffer += old != o ? 1 : 0;
        }
        char what[160];
        std::snprintf(what, sizeof(what), "two-eye slot (stage %d): kept %p, the old way %p", st, static_cast<void*>(o),
                      static_cast<void*>(old));
        rtCheckInfo.note(old == o, what);
    }
    return o;
}

// [experiment] acc_rt_census (gate frames): "acc rt state repeat:" each cut draw's bound state (the VS/PS constant buffers
// and their ranges, the pixel shader views' serial, viewport 0, the cut's key, the targets' serial) against the cut draw
// before: [0] one-eye draws, [1] two-eye. The shaders aren't observed by the cut (no hook on the shader setters): not
// in the signature, so a repeat is "the same buffers, views, viewport and targets", not the same draw.
rt::RepeatRun stateRepeat[2];

uint64_t stateRepeatFrame = ~0ull, stateRepeatFrames = 0;

void state_repeat_note(bool pair, int key) {
    if (stateRepeatFrame != fs.frame) {
        stateRepeatFrame = fs.frame;
        ++stateRepeatFrames;
        stateRepeat[0].cut();
        stateRepeat[1].cut();
    }
    struct {
        ID3D11Buffer* cb[2][kSlots];
        UINT first[2][kSlots], num[2][kSlots];
        uint64_t srv, targets;
        D3D11_VIEWPORT vp;
        int key;
    } sig;
    std::memset(&sig, 0, sizeof(sig));  // (the padding too: hashed whole)
    std::memcpy(sig.cb, gb.cb, sizeof(sig.cb));
    std::memcpy(sig.first, gb.first, sizeof(sig.first));
    std::memcpy(sig.num, gb.num, sizeof(sig.num));
    sig.srv = gb.psSrvSerial;
    sig.targets = gbTargetsSerial;
    sig.vp = gb.vp[0];
    sig.key = key;
    stateRepeat[pair ? 1 : 0].add(hash_words(&sig, sizeof(sig), 0x53));
    stateRepeat[pair ? 0 : 1].cut();  // (the other kind between: not in a row)
}

// acc_rt_state_once: a draw's state set (`sets` calls): "reused" when it set nothing of the cut's shared state; and
// acc_rt_check, every 16th such draw: the context's bindings against the old way's for this draw, slot by slot: the
// constant buffers and their ranges the old way binds (the slot work's answers `out`, the game's ranges), the pixel
// shader views (the cut's fog volume where a fog view is bound, worked out here from the fog volumes, not the mirror),
// the cut's viewports `cv` and scissor `sc` (non-MVR draws; null: MVR's own, not compared)
void state_once_done(ID3D11DeviceContext* context, ID3D11Buffer* const (&out)[2][kSlots], const D3D11_VIEWPORT* cv,
                     const D3D11_RECT* sc, uint64_t sets) {
    rtw.soSets += sets;
    if (!sets)
        ++rtw.soNothingSet;
    if (!rt_check_now(7))
        return;
    int differ = 0;
    std::string what;
    const auto note = [&](const char* t) {
        if (!differ++)
            what = t;
    };
    ID3D11Buffer* b[2][kSlots] = {};
    UINT bf[2][kSlots] = {}, bn[2][kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, b[0], bf[0], bn[0]);
    context1->PSGetConstantBuffers1(0, kSlots, b[1], bf[1], bn[1]);
    char t[160];
    for (int st = 0; st < 2; ++st)
        for (int i = 0; i < kSlots; ++i) {
            if (b[st][i] != out[st][i]) {
                std::snprintf(t, sizeof(t), "%s b%d: bound %p, the old way %p", st ? "PS" : "VS", i,
                              static_cast<void*>(b[st][i]), static_cast<void*>(out[st][i]));
                note(t);
            } else if (b[st][i] && (bf[st][i] != gb.first[st][i] || bn[st][i] != gb.num[st][i])) {
                std::snprintf(t, sizeof(t), "%s b%d: range %u+%u, the old way %u+%u", st ? "PS" : "VS", i, bf[st][i],
                              bn[st][i], gb.first[st][i], gb.num[st][i]);
                note(t);
            }
            if (b[st][i])
                b[st][i]->Release();
        }
    ID3D11ShaderResourceView* v[GameBindings::kSrvs] = {};
    context->PSGetShaderResources(0, GameBindings::kSrvs, v);
    for (int i = 0; i < GameBindings::kSrvs; ++i) {
        ID3D11ShaderResourceView* want = gb.psSrv[i];
        if (cutFogOn && !fogVolumes.empty() && want && fogVolumes.count(view_resource(want)))
            if (ID3D11ShaderResourceView* c = cut_fog_srv(want))
                want = c;
        if (v[i] != want) {
            std::snprintf(t, sizeof(t), "PS t%d: bound %p, the old way %p", i, static_cast<void*>(v[i]),
                          static_cast<void*>(want));
            note(t);
        }
        if (v[i])
            v[i]->Release();
    }
    if (cv) {
        D3D11_VIEWPORT nv[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&n, nv);
        if (n != gb.nVp || std::memcmp(nv, cv, sizeof(D3D11_VIEWPORT) * n) != 0) {
            std::snprintf(t, sizeof(t), "viewports: %u bound, 0 at %g,%g %gx%g; the old way %u, %g,%g %gx%g", n,
                          nv[0].TopLeftX, nv[0].TopLeftY, nv[0].Width, nv[0].Height, gb.nVp, cv[0].TopLeftX,
                          cv[0].TopLeftY, cv[0].Width, cv[0].Height);
            note(t);
        }
    }
    if (sc) {
        D3D11_RECT ns[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetScissorRects(&n, ns);
        if (n < 1 || std::memcmp(&ns[0], sc, sizeof(D3D11_RECT)) != 0)
            note("the scissor differs");
    }
    if (differ > 1)
        what += " (and " + std::to_string(differ - 1) + " more)";
    rtCheckState.note(differ == 0, what);
}

}  // namespace api_focus_impl

}  // namespace acc
