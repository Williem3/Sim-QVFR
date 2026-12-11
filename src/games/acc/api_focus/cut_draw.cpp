// ACC's API route: the cut's draws and dispatches, and putting ACC's state back.

#include "games/acc/api_focus/cut_draw.h"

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
#include <utility>
#include <cstdint>

#include "games/acc/periphery_dlaa.h"
#include "engine/nvapi_stereo.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/eye_reissue.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/mvr_draw.h"
#include "games/acc/api_focus/pass_compare.h"
#include "games/acc/api_focus/room.h"
#include "games/acc/api_focus/rt_exact.h"
#include "games/acc/api_focus/shader_variants.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

bool cut_draw_bound(ID3D11DeviceContext* context, UINT instances) {
    if (gb.frame != fs.frame) {
        sticky_flush(kStickyFrameEnd);  // (the context read back as the game left it)
        state_put_back(kSoFrameEnd);
        read_bindings_back(context);
        gb.frame = fs.frame;
    }
    // Every 64th draw checked against the context's own state: a binding we didn't see (a setter d3d11 routes past our
    // hooks) would cut with the wrong buffers; then the per-draw path for the rest of the session, logged.
    if ((++cutChecks & 63) == 0) {
        ID3D11Buffer* b[2][kSlots] = {};
        UINT f[2][kSlots] = {}, n[2][kSlots] = {};
        context1->VSGetConstantBuffers1(0, kSlots, b[0], f[0], n[0]);
        context1->PSGetConstantBuffers1(0, kSlots, b[1], f[1], n[1]);
        D3D11_VIEWPORT v[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&nv, v);
        int bad = -1;
        for (int st = 0; st < 2; ++st)
            for (int i = 0; i < kSlots; ++i) {
                // (acc_rt_state_once: a slot holding the cut's left holds what the mirror says)
                const void* want = soMirror.now(st, i, reinterpret_cast<const void* const*>(gb.cb[st]));
                if (b[st][i] != want && bad < 0)
                    bad = st * kSlots + i;
                if (b[st][i])
                    b[st][i]->Release();
            }
        // (acc_rt_mvr_sticky: our three viewports may still be set for the next MVR draw: those aren't the game's;
        // acc_rt_state_once: the cut's viewports left are soVp)
        const D3D11_VIEWPORT* vpWant = soVpOurs ? soVp : gb.vp;
        const UINT nvWant = soVpOurs ? soNVp : gb.nVp;
        const bool vpBad = !(mvrSticky.active && mvrSticky.vpLive) &&
                           (nv != nvWant || (nv && std::memcmp(v, vpWant, sizeof(D3D11_VIEWPORT) * nv) != 0));
        ++cutChecked;
        if (bad >= 0 || vpBad) {
            ++cutCheckMismatches;
            simqvfr::logf("acc api focus: the cut's copy of the game's bindings differs from the context's (%s%s, check %llu): "
                          "the per-draw path from now on", bad >= 0 ? (bad < kSlots ? "a VS constant buffer" : "a PS constant buffer") : "",
                          vpBad ? " the viewports" : "", static_cast<unsigned long long>(cutChecked));
            cutLegacy = true;
            state_put_back(kSoCheck);
            read_bindings_back(context);
            return false;
        }
    }
    if (!gb.nVp)
        return false;
    const D3D11_VIEWPORT* vps = gb.vp;
    int level = 0;
    const int e = eye_of_viewport_level(vps[0], level);
    const bool pair = e < 0 && instances >= 2 && instances % 2 == 0 && std::fabs(vps[0].TopLeftX) < 0.5f &&
                      std::fabs(vps[0].TopLeftY) < 0.5f && eyes[1].valid &&
                      std::fabs(vps[0].Width - (eyes[1].eyeRectMin[0] + eyes[1].eyeSize[0])) < 0.5f &&
                      std::fabs(vps[0].Height - eyes[0].eyeSize[1]) < 0.5f;
    if (e < 0 && !pair)
        return false;
    if (!cut_for(pair ? -1 : e))
        return false;
    if (!pair)
        note_last_output_bound();
    else
        cutReadsLastOutput = false;
    // (the cut's size in it: the slider moves it between frames, and a copy follows it)
    const int key = ((cutW * 4096 + cutH) * 4 + (pair ? 2 : e)) * 16 + level * 2 + (cutReadsLastOutput ? 1 : 0);
    ID3D11Buffer* out[2][kSlots];
    bool entered = false;
    rt::Laps laps;  // the draw's pieces (rtw.cut*: the 900-frame line "the cut's per-draw pieces")
    ++rtw.cutBoundDraws;
    if (rtCensusOn && fs.gateDue)
        state_repeat_note(pair, key);
    // MVR: a two-eye prepass or base pass draw with its focus views, into the room (viewport 1)
    const bool mvrKind = pair && level == 0 && gbDsv && (gbRtCount == 0 || gbRtCount >= 3);
    const bool mvrHere =
        mvrActive && mvrIsolate != 2 && mvrKind && roomScale > 1.001 && focusW > 16 && gb.nVp == 1 && mvr_ready();
    const bool mvrRound4 = mvrHere && (rt_mvr_plan() || rt_mvr_sticky()) && !dumpNow && !mvrIsolate;
    // acc_rt_state_once: this draw decided against the state the context holds (the frames and draws that check the old
    // way's work, and round 3's MVR branch, which reads the game's state back: the old way, counted)
    bool so = false;
    if (rt_state_once()) {
        int fell = -1;
        if (exactFrameNow)
            fell = kSoFellExact;
        else if (dumpNow || mvrIsolate)
            fell = kSoFellDump;
        else if (rtSlotCheck)
            fell = kSoFellSlotCheck;
        else if (mvrHere && !mvrRound4)
            fell = kSoFellRound3;
        if (fell >= 0) {
            ++rtw.soFell[fell];
            state_put_back(kSoFellBack);
        } else {
            so = true;
            ++rtw.soDraws;
            phase5_use(6);
        }
    } else if (state_left()) {
        state_put_back(kSoOff);
    }
    bool sigSame = false;
    SoSig sig{};
    if (so) {
        std::memset(&sig, 0, sizeof(sig));  // (the padding too: compared whole)
        std::memcpy(sig.cb, gb.cb, sizeof(sig.cb));
        sig.frame = fs.frame;
        sig.slotStamp = slotStaleSerial;
        sig.soft = slotSoftSerial;
        sig.srvSerial = gb.psSrvSerial;
        sig.fogEpoch = srvIsFogEpoch;
        sig.fogSerial = fogVolumesSerial;
        sig.key = key;
        sigSame = soSigValid && std::memcmp(&sig, &soSig, sizeof(sig)) == 0;
    }
    if (sigSame) {  // the slot work's answers: the last draw's (nothing they depend on changed)
        std::memcpy(out, soOut, sizeof(out));
        ++rtw.soSigSame;
    } else for (int st = 0; st < 2; ++st)
        for (int i = 0; i < kSlots; ++i) {
            ID3D11Buffer* b = gb.cb[st][i];
            SlotCut& c = slotCut[st][i];
            out[st][i] = b;
            if (!b)
                continue;
            const bool miss = c.game != b || c.stale || c.key != key || c.frame != fs.frame;
            const bool kept = !miss && c.soft != slotSoftSerial;  // acc_rt_slot_keep: the old way makes it again
            if (kept) {
                ++rtw.slotKept;
                if (!(rtSlotCheck || exactFrameNow))
                    c.soft = slotSoftSerial;  // (the old way would make it once, then keep it)
            }
            if (miss || (kept && (rtSlotCheck || exactFrameNow))) {  // (an exact frame checks every slot kept)
                if (!entered) {
                    enter_cut();
                    mapEye = -1;
                    build_value_map();
                    entered = true;
                }
                const uint64_t c0 = rt::ticks();
                const uint64_t writes = twinViewWrites + pairParamsWrites;
                ID3D11Buffer* o = nullptr;
                if (pair && rt_bufinfo()) {
                    o = pair_slot_info(b, st);
                } else if (pair) {
                    o = twin_view(b);
                    if (!o || o == b)
                        o = st == 1 ? pair_params_cb(b) : b;  // (the glass's reflection march: the cut's scale)
                } else {
                    bool r = false;
                    const CallerScope caller(kCallerCutSlot);
                    o = focus_cb(b, r, e);
                }
                if (!o)
                    o = b;
                ++rtw.slotCalls;
                rtw.slotCallTicks += rt::ticks() - c0;
                // acc_rt_slot_check: the slot kept would have bound the very buffer the old way gives, with no copy
                // rewritten in place (a twin View or a translucency copy: the same buffer, new contents). Pool and memo
                // copies are never rewritten: the same buffer is the same contents.
                if (!miss) {
                    ++rtw.slotChecked;
                    const bool same = o == c.out.Get() && twinViewWrites + pairParamsWrites == writes;
                    if (exactFrameNow) {
                        ++rtExact[rt5_slot()].keepChecked;
                        rtExact[rt5_slot()].keepDiffer += same ? 0 : 1;
                    }
                    if (!same) {
                        ++rtw.slotDiffer;
                        if (slotDifferLogged++ < 8)
                            simqvfr::logf("acc rt: slot check: %s slot %d (%s, eye %d): the old way gives %p%s, the slot kept %p",
                                          st == 0 ? "VS" : "PS", i, pair ? "two-eye" : "one eye", e, static_cast<void*>(o),
                                          twinViewWrites + pairParamsWrites != writes ? " rewritten in place" : "",
                                          static_cast<void*>(c.out.Get()));
                    }
                }
                c.game = b;
                c.out = o;
                c.key = key;
                c.frame = fs.frame;
                c.soft = slotSoftSerial;
                c.stale = false;
                ++cutSlotsWorked;
            }
            out[st][i] = c.out.Get();
        }
    if (entered)
        leave_cut();
    if (so && !sigSame) {
        soSig = sig;
        std::memcpy(soOut, out, sizeof(out));
        soSigValid = true;
    } else if (!so) {
        soSigValid = false;  // (the slot copies may have changed under the answers kept)
    }
    laps.lap(rtw.cutSlots);
    FastCut& f = fastCut;
    f = FastCut{};
    uint64_t soSets = 0;  // acc_rt_state_once: this draw's set calls
    if (so) {
        for (int st = 0; st < 2; ++st) {
            bool oldSets = false;  // (the old way: a set and a put-back for the slots differing from the game's)
            for (int i = 0; i < kSlots && !oldSets; ++i)
                oldSets = out[st][i] != gb.cb[st][i];
            if (oldSets) {
                rtw.soOldSets += 2;
                ++rtw.soOldPutBacks;
            }
            const auto r = soMirror.want_slots(st, reinterpret_cast<const void* const*>(out[st]),
                                               reinterpret_cast<const void* const*>(gb.cb[st]));
            if (r.empty())
                continue;
            const UINT lo = static_cast<UINT>(r.lo), n = static_cast<UINT>(r.hi - r.lo);
            ++soSets;
            if (st == 0)
                context1->VSSetConstantBuffers1(lo, n, &out[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
            else
                context1->PSSetConstantBuffers1(lo, n, &out[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
        }
    } else for (int st = 0; st < 2; ++st) {
        UINT lo = kSlots, hi = 0;
        for (int i = 0; i < kSlots; ++i)
            if (out[st][i] != gb.cb[st][i]) {
                lo = std::min<UINT>(lo, static_cast<UINT>(i));
                hi = static_cast<UINT>(i) + 1;
            }
        if (lo >= hi)
            continue;
        f.lo[st] = lo;
        f.hi[st] = hi;
        cutSlotsSet += hi - lo;
        if (st == 0)
            context1->VSSetConstantBuffers1(lo, hi - lo, &out[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
        else
            context1->PSSetConstantBuffers1(lo, hi - lo, &out[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
    }
    laps.lap(rtw.cutCbSet);
    // The fog's volumes the pixel shaders read: the cut's own (the fog follows the cut)
    if (cutFogOn && !fogVolumes.empty()) {
        // Which of the bound views are on a fog volume: srvIsFog's answer for each, a map lookup a view. Those answers
        // never change while srvIsFog holds them (made once a view, kept until it is cleared whole), so with the same
        // views bound (our count of the binds we see: rtSrvChanges) and srvIsFog not cleared, the slots are the last
        // draw's ([experiment] acc_rt_cached_state).
        static uint32_t fogMask = 0;
        static uint64_t fogMaskChanges = ~0ull, fogMaskEpoch = ~0ull;
        if (rt_state() && fogMaskChanges == rtSrvChanges && fogMaskEpoch == srvIsFogEpoch) {
            ++rtw.cutFogCached;
        } else {
            fogMask = 0;
            const uint64_t epochBefore = srvIsFogEpoch;
            for (int i = 0; i < GameBindings::kSrvs; ++i) {
                ID3D11ShaderResourceView* v = gb.psSrv[i];
                if (!v)
                    continue;
                if (srv_is_fog(v))
                    fogMask |= 1u << i;
            }
            fogMaskChanges = rtSrvChanges;
            // (cleared during this test: its earlier answers are gone from srvIsFog, so the next draw tests again)
            fogMaskEpoch = srvIsFogEpoch == epochBefore ? srvIsFogEpoch : ~0ull;
        }
        if (so) {  // acc_rt_state_once: each view slot set only where the context doesn't hold the wanted view
            const uint32_t look = fogMask | soMirror.oursViews;
            for (int i = 0; look && i < GameBindings::kSrvs; ++i) {
                if (!(look & (1u << i)))
                    continue;
                ID3D11ShaderResourceView* want = gb.psSrv[i];
                if (fogMask & (1u << i))
                    if (ID3D11ShaderResourceView* t = cut_fog_srv(gb.psSrv[i])) {
                        want = t;
                        rtw.soOldSets += 2;
                        ++rtw.soOldPutBacks;
                    }
                if (soMirror.want_view(i, want, gb.psSrv[i])) {
                    context1->PSSetShaderResources(static_cast<UINT>(i), 1, &want);
                    ++soSets;
                }
            }
        } else {
            for (int i = 0; fogMask && i < GameBindings::kSrvs; ++i) {
                if (!(fogMask & (1u << i)))
                    continue;
                if (ID3D11ShaderResourceView* t = cut_fog_srv(gb.psSrv[i])) {
                    context1->PSSetShaderResources(static_cast<UINT>(i), 1, &t);
                    f.fogSrvSlots |= 1u << i;
                }
            }
        }
    } else if (so && soMirror.oursViews) {  // (the fog off now: the views left go back)
        const uint32_t views = soMirror.oursViews;
        for (int i = 0; i < GameBindings::kSrvs; ++i)
            if (views & (1u << i)) {
                soMirror.want_view(i, gb.psSrv[i], gb.psSrv[i]);
                context1->PSSetShaderResources(static_cast<UINT>(i), 1, &gb.psSrv[i]);
                ++soSets;
            }
    }
    laps.lap(rtw.cutFog);
    D3D11_VIEWPORT cv[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    for (UINT i = 0; i < gb.nVp; ++i)
        cv[i] = cut_viewport(vps[i], pair ? -1 : e, level);
    // round 4 (acc_rt_mvr_plan, acc_rt_mvr_sticky); dump and isolate frames keep round 3's branch (its dumps)
    if (mvrRound4) {
        if (mvr_draw_r4(context, instances, cv, laps)) {
            if (so) {  // (its three viewports and scissors over the cut's left: those are MVR's now, sticky's or put back)
                soVpOurs = soScOurs = false;
                state_once_done(context, out, nullptr, nullptr, soSets);
            }
            return true;
        }
    } else if (mvrHere) {
        sticky_flush(kStickyNotMvr);  // (round 3's branch reads the game's state back: ours put back first)
        ComPtr<ID3D11VertexShader> vs;
        context->VSGetShader(&vs, nullptr, nullptr);
        // A draw with a geometry or tessellation stage: its position comes from there, not from the vertex shader's
        // twin, and NVAPI's view 1 then repeats view 0 (the whole eye in the focus views: the double image of run
        // 20:33; the probe of run 20:44 found every twin's second position exact): redrawn into the room instead.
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
        ID3D11VertexShader* twin = vs ? mvr_twin(vs.Get()) : nullptr;
        ComPtr<ID3D11InputLayout> gameLayout;
        ID3D11InputLayout* layoutTwin = nullptr;
        if (twin && mvrInstancing) {
            laps.lap(rtw.cutMvrLookups);
            context->IAGetInputLayout(&gameLayout);
            laps.lap(rtw.cutMvrGets);
            if (!smvr_layout(gameLayout.Get(), &layoutTwin)) {  // per-instance data we can't double: the redraws'
                ++smvrNoLayout;
                twin = nullptr;
            }
        }
        ID3D11Buffer* variantCb = nullptr;
        if (twin && !decide_boxes(gb.cb[0], kSlots)) {  // this frame's boxes first (else: the room's redraw sets them)
            ++mvrBoxesNotReady;
            twin = nullptr;
        }
        laps.lap(rtw.cutMvrLookups);
        if (twin && room_fits()) {
            mvr_remap_update();
            if (const auto v = mvrVariant.find(vs.Get()); v != mvrVariant.end() && v->second > 0 && mvrVariantCb[v->second])
                variantCb = mvrVariantCb[v->second].Get();
            if (roomTargetsSerial != gbTargetsSerial) {  // the room: cleared once a frame per target, targets noted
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
                roomInputsSerial = gb.psSrvSerial;
                room_inputs(gb.psSrv, GameBindings::kSrvs);
            }
            mvrRoomDirty = true;
            drawWasMvr = true;
            laps.lap(rtw.cutMvrLookups);
            context->VSSetShader(twin, nullptr, 0);
            ID3D11Buffer* rcb = variantCb ? variantCb : mvrRemapCb.Get();
            context->VSSetConstantBuffers(13, 1, &rcb);
            laps.lap(rtw.cutMvrSets);
            {  // the focus views' leaf edges: the discard twin, biased inside the room only
                ComPtr<ID3D11PixelShader> gamePs;
                context->PSGetShader(&gamePs, nullptr, nullptr);
                laps.lap(rtw.cutMvrGets);
                UINT leafSlot = 13;
                const int leafCls = leaf_class(instances, 1, true);
                if (ID3D11PixelShader* lt = leaf_twin(gamePs.Get(), &leafSlot); lt && leafMipPercent[leafCls] > 0) {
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
                // the focus pixels at the eye's screen position (on top of the leaf twin when that is bound)
                if (posRemapOn && pos_cb_update()) {
                    laps.lap(rtw.cutMvrLookups);
                    ComPtr<ID3D11PixelShader> bound;
                    context->PSGetShader(&bound, nullptr, nullptr);
                    laps.lap(rtw.cutMvrGets);
                    const std::vector<uint8_t>* code = nullptr;
                    if (f.leaf)
                        if (const auto lt = leafTwins.find(gamePs.Get()); lt != leafTwins.end() && !lt->second.code.empty())
                            code = &lt->second.code;
                    UINT posSlot = 12;
                    if (ID3D11PixelShader* pt = pos_twin(bound.Get(), code, &posSlot)) {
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
            laps.lap(rtw.cutMvrLookups);  // (the leaf and position twins: their lookups, binds and buffer)
            if (mvrInstancing) {
                f.smvr = true;
                if (layoutTwin) {
                    f.smvrLayout = gameLayout;
                    f.smvrLayoutSet = true;
                    context->IASetInputLayout(layoutTwin);
                }
            } else {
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
            context->RSSetViewports(3, two);
            D3D11_RECT sc[3] = {
                {static_cast<LONG>(two[0].TopLeftX), static_cast<LONG>(two[0].TopLeftY),
                 static_cast<LONG>(two[0].TopLeftX + two[0].Width), static_cast<LONG>(two[0].TopLeftY + two[0].Height)}};
            mvr_focus_scissors(mvr_room_x(), sc + 1);
            context->RSSetScissorRects(3, sc);
            laps.lap(rtw.cutMvrSets);
            if (dumpNow) {
                static unsigned listed = 0;
                if (listed++ < 400) {
                    D3D11_PRIMITIVE_TOPOLOGY topo{};
                    context->IAGetPrimitiveTopology(&topo);
                    ComPtr<ID3D11RasterizerState> rs;
                    context->RSGetState(&rs);
                    D3D11_RASTERIZER_DESC rd{};
                    if (rs)
                        rs->GetDesc(&rd);
                    simqvfr::logf("acc api focus: MVR draw (dump frame): vs %p twin %p, %s, topology %d, instances %u, "
                                  "scissor %d, depth clip %d", static_cast<void*>(vs.Get()), static_cast<void*>(twin),
                                  gbRtCount >= 3 ? "base pass" : "prepass", static_cast<int>(topo), instances,
                                  rs ? rd.ScissorEnable : -1, rs ? rd.DepthClipEnable : -1);
                }
            }
            // (no depth bias here: this draw is the eye's too. The prepass draws drawn again for the focus views alone
            // are pushed back instead: receding_raster.)
            f.mvr = true;
            f.mvrVs = vs;
            f.active = true;
            ++mvrDraws;
            ++rtMvrDrawsFrame;
            ++cutDraws;
            ++cutFastDraws;
            if ((dumpNow || mvrIsolate) && gbRtCount >= 3) {  // the base pass's first target and depth: dumped after it
                ComPtr<ID3D11RenderTargetView> rt;
                ComPtr<ID3D11DepthStencilView> baseDs;
                context->OMGetRenderTargets(1, &rt, &baseDs);
                mvrBaseTarget.Reset();
                mvrDepthTarget.Reset();
                if (rt)
                    rt->GetResource(&mvrBaseTarget);
                if (baseDs)
                    baseDs->GetResource(&mvrDepthTarget);
            }
            return true;
        }
        if (!twin && !stages) {
            ++mvrNoTwin;
            note_no_twin(context, vs.Get());
        }
        laps.lap(rtw.cutMvrLookups);
    }
    sticky_flush(kStickyNotMvr);  // (acc_rt_mvr_sticky: the last MVR draw's state put back before this one's)
    const D3D11_RECT cutSc = {static_cast<LONG>(cv[0].TopLeftX), static_cast<LONG>(cv[0].TopLeftY),
                              static_cast<LONG>(cv[0].TopLeftX + cv[0].Width), static_cast<LONG>(cv[0].TopLeftY + cv[0].Height)};
    if (so) {  // acc_rt_state_once: set only when the context doesn't hold the cut's viewports / scissor already
        rtw.soOldSets += gb.nSc ? 4 : 2;
        if (!(soVpOurs && soNVp == gb.nVp && std::memcmp(soVp, cv, sizeof(D3D11_VIEWPORT) * gb.nVp) == 0)) {
            context->RSSetViewports(gb.nVp, cv);
            std::memcpy(soVp, cv, sizeof(D3D11_VIEWPORT) * gb.nVp);
            soNVp = gb.nVp;
            soVpOurs = true;
            ++soSets;
        }
        if (gb.nSc && !(soScOurs && std::memcmp(&soSc, &cutSc, sizeof(cutSc)) == 0)) {
            context->RSSetScissorRects(1, &cutSc);
            soSc = cutSc;
            soScOurs = true;
            ++soSets;
        }
        f.vpLeft = true;
    } else {
        context->RSSetViewports(gb.nVp, cv);
        if (gb.nSc)
            context->RSSetScissorRects(1, &cutSc);
    }
    laps.lap(rtw.cutRs);
    if (so)
        state_once_done(context, out, cv, gb.nSc ? &cutSc : nullptr, soSets);
    f.active = true;
    ++cutDraws;
    ++cutFastDraws;
    if (cutLogged < 3) {
        ++cutLogged;
        simqvfr::logf("acc api focus: the cut (bound state): %s drawn at %gx%g at %g,%g (the game's %gx%g at %g,%g)",
                      pair ? "a two-eye draw" : e == 0 ? "a left-eye draw" : "a right-eye draw", cv[0].Width, cv[0].Height,
                      cv[0].TopLeftX, cv[0].TopLeftY, vps[0].Width, vps[0].Height, vps[0].TopLeftX, vps[0].TopLeftY);
    }
    return true;
}

void restore_cut_bound(ID3D11DeviceContext* context) {
    FastCut& f = fastCut;
    if (!f.active)
        return;
    f.active = false;
    rt::Laps laps;
    for (int st = 0; st < 2; ++st) {
        const UINT lo = f.lo[st], hi = f.hi[st];
        if (lo >= hi)
            continue;
        if (st == 0)
            context1->VSSetConstantBuffers1(lo, hi - lo, &gb.cb[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
        else
            context1->PSSetConstantBuffers1(lo, hi - lo, &gb.cb[st][lo], &gb.first[st][lo], &gb.num[st][lo]);
    }
    const bool sticky = f.mvr && f.mvrSticky;  // acc_rt_mvr_sticky: these left for the next MVR draw (MvrSticky)
    if (!sticky && !f.vpLeft) {  // (acc_rt_state_once: the cut's viewports left for the next draw)
        context->RSSetViewports(gb.nVp, gb.vp);
        if (gb.nSc)
            context->RSSetScissorRects(gb.nSc, gb.sc);
    }
    for (int i = 0; f.fogSrvSlots && i < GameBindings::kSrvs; ++i)
        if (f.fogSrvSlots & (1u << i))
            context1->PSSetShaderResources(static_cast<UINT>(i), 1, &gb.psSrv[i]);
    f.fogSrvSlots = 0;
    if (f.mvr) {
        if (f.smvr) {
            if (f.smvrLayoutSet)
                context->IASetInputLayout(f.smvrLayout.Get());
            f.smvr = false;
            f.smvrLayoutSet = false;
            f.smvrLayout.Reset();
        } else if (!sticky) {
            laps.lap(rtw.cutRestore);
            simqvfr::nvapi::set_two_views(context, false);
            laps.lap(rtw.cutNvOff);
        }
        if (!sticky) {
            context->VSSetShader(f.mvrVs.Get(), nullptr, 0);
            ID3D11Buffer* none = nullptr;
            context->VSSetConstantBuffers(13, 1, &none);
        }
        if (f.pos) {
            context->PSSetShader(f.posGamePs.Get(), nullptr, 0);
            ID3D11Buffer* old = f.posGameCb.Get();
            context->PSSetConstantBuffers(f.posSlot, 1, &old);
            f.pos = false;
            f.posGamePs.Reset();
            f.posGameCb.Reset();
        }
        if (f.leaf) {
            context->PSSetShader(f.leafPs.Get(), nullptr, 0);
            ID3D11Buffer* old = f.leafCb13.Get();
            context->PSSetConstantBuffers(f.leafSlot, 1, &old);
            f.leaf = false;
            f.leafPs.Reset();
            f.leafCb13.Reset();
        }
        if (f.mvrRsSet)
            context->RSSetState(f.mvrRs.Get());
        f.mvr = false;
        f.mvrSticky = false;
        f.mvrVs.Reset();
        f.mvrRsSet = false;
        f.mvrRs.Reset();
    }
    laps.lap(rtw.cutRestore);
}

// SMVR: a two-eye draw cut for its focus views is drawn with twice its instances (each the game's own, its view the
// instance's lowest bit); the game's call isn't passed on.
bool on_draw_replace(ID3D11DeviceContext* context, hooks::Entry entry, const hooks::DrawCall& call) {
    if (!fastCut.active || !fastCut.smvr)
        return false;
    if (entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(call.count, call.instances * 2, call.start, call.baseVertex, call.startInstance);
    else if (entry == hooks::kDrawInstanced)
        context->DrawInstanced(call.count, call.instances * 2, call.start, call.startInstance);
    else
        return false;  // (not reached: two-eye draws are instanced)
    ++smvrDraws;
    ++rtMvrDrawsFrame;
    return true;
}

// The draws round 3 never observed (indirect, DrawAuto; acc_rt_mvr_sticky hooks them, its state put back before them)
void on_execute(ID3D11DeviceContext*, ID3D11CommandList*) {
    if (mvrSticky.active || state_left()) {
        std::lock_guard guard(mutex);
        sticky_flush(kStickyOtherDraw);
        state_put_back(kSoOtherDraw);
    }
}

bool unobserved_draw(hooks::Entry e) {
    return e == hooks::kDrawIndexedInstancedIndirect || e == hooks::kDrawInstancedIndirect || e == hooks::kDrawAuto;
}

void on_draw_before(ID3D11DeviceContext* context, hooks::Entry entry, UINT count, UINT instances) {
    if (unobserved_draw(entry)) {
        if (mvrSticky.active || state_left()) {
            std::lock_guard guard(mutex);
            sticky_flush(kStickyOtherDraw);
            state_put_back(kSoOtherDraw);
        }
        return;
    }
    if (periphery_dlaa_in_eval()) {
        if (mvrSticky.active || state_left()) {
            std::lock_guard guard(mutex);
            sticky_flush(kStickyOtherDraw);
            state_put_back(kSoOtherDraw);
        }
        return;
    }
    const uint64_t h0 = rt::ticks();
    std::lock_guard guard(mutex);
    const uint64_t h1 = rt::ticks();
    rtw.hookLock += h1 - h0;
    ++rtw.hookDraws;
    drawCountNow = count;
    drawClassNow = rt::draw_class(false, instances >= 2, count, static_cast<int>(gbRtCount), gbDsv);
    ++gameDrawsNow;
    ++rtDrawsFrame;
    if (instances >= 2)
        ++gamePairDrawsNow;
    ObserverClock cutClock(cutHookMs, h1);
    struct HookLap {  // "acc rt cut hooks besides:": this hook's time outside its pieces timed apart
        uint64_t t0;
        ~HookLap() { rtw.hookBefore += rt::ticks() - t0; }
    } hookLap{h1};
    const uint64_t n0 = rt::ticks();
    new_frame_if_needed();
    const uint64_t n1 = rt::ticks();
    rtw.hookNewFrame += n1 - n0;
    struct GpuLap {
        uint64_t t0;
        ~GpuLap() { rtw.hookGpu += rt::ticks() - t0; }
    };
    if (config.gpuGame && gpuTimer.sampling()) {
        GpuLap gpuLap{rt::ticks()};
        ID3D11RenderTargetView* rt = nullptr;
        ID3D11DepthStencilView* ds = nullptr;
        context->OMGetRenderTargets(1, &rt, &ds);
        D3D11_VIEWPORT v{};
        UINT one = 1;
        context->RSGetViewports(&one, &v);
        char t[96];
        std::snprintf(t, sizeof(t), "vp %gx%g at %g, %s", v.Width, v.Height, v.TopLeftX, cut_now() ? "cut on" : "no cut");
        begin_game_piece(context, kGpuGameDraw, std::string(t) + ", " + (rt ? target_label(rt) : "depth " + target_label(ds)));
        if (rt)
            rt->Release();
        if (ds)
            ds->Release();
    }
    if (trace_frame())
        cutNote = "cut no (off now)";
    if (!cut_now()) {
        sticky_flush(kStickyNotCut);
        state_put_back(kSoOtherDraw);
        return;
    }
    if (!cutLegacy && !trace_frame()) {  // (trace frames keep the per-draw path: its census notes)
        ObserverClock fastClock(cutFastMs);
        const uint64_t c0 = rt::ticks();
        if (!cut_draw_bound(context, instances)) {
            sticky_flush(kStickyNotCut);
            state_put_back(kSoOtherDraw);
        }
        rtw.hookBefore -= rt::ticks() - c0;  // (the bound-state path: timed apart, rtw.cut*)
        return;
    }
    sticky_flush(kStickyLegacy);
    state_put_back(kSoOtherDraw);
    ObserverClock legacyClock(cutLegacyMs);
    ++cutLegacyDraws;
    UINT nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    context->RSGetViewports(&nVp, vps);
    if (!nVp)
        return;
    int level = 0;
    int e = eye_of_viewport_level(vps[0], level);
    // A two-eye draw: instanced stereo over the pair's viewport (both eyes and UE's gap).
    const bool pair = e < 0 && instances >= 2 && instances % 2 == 0 && std::fabs(vps[0].TopLeftX) < 0.5f &&
                      std::fabs(vps[0].TopLeftY) < 0.5f && eyes[1].valid &&
                      std::fabs(vps[0].Width - (eyes[1].eyeRectMin[0] + eyes[1].eyeSize[0])) < 0.5f &&
                      std::fabs(vps[0].Height - eyes[0].eyeSize[1]) < 0.5f;
    if ((e >= 0 || pair) && !cut_for(pair ? -1 : e)) {
        if (trace_frame())
            cutNote = "cut no (that eye's DLSS ran)";
        return;
    }
    if (e < 0 && !pair) {
        if (trace_frame()) {
            char t[120];
            std::snprintf(t, sizeof(t), "cut no (viewport %g,%g %gx%g, %u of them, not an eye's)", vps[0].TopLeftX,
                          vps[0].TopLeftY, vps[0].Width, vps[0].Height, nVp);
            cutNote = t;
        }
        return;
    }
    CutSaved& c = cutSaved;
    c = CutSaved{};
    context1->VSGetConstantBuffers1(0, kSlots, c.vs, c.vsFirst, c.vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, c.ps, c.psFirst, c.psNum);
    c.nVp = nVp;
    std::memcpy(c.vp, vps, sizeof(D3D11_VIEWPORT) * nVp);
    c.nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&c.nSc, c.sc);
    if (!pair)
        note_last_output(context, false);
    else
        cutReadsLastOutput = false;
    enter_cut();
    mapEye = -1;
    build_value_map();
    ID3D11Buffer* vsC[kSlots];
    ID3D11Buffer* psC[kSlots];
    if (pair) {  // the eye Views alone (the two-eye draws read nothing else of the eyes')
        for (int i = 0; i < kSlots; ++i) {
            ID3D11Buffer* tv = c.vs[i] ? twin_view(c.vs[i]) : nullptr;
            vsC[i] = tv ? tv : c.vs[i];
            ID3D11Buffer* tp = c.ps[i] ? twin_view(c.ps[i]) : nullptr;
            psC[i] = tp ? tp : c.ps[i];
        }
    } else {
        const CallerScope caller(kCallerCutLegacy);
        focus_cbs(c.vs, vsC, e);
        focus_cbs(c.ps, psC, e);
    }
    D3D11_VIEWPORT cv[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    for (UINT i = 0; i < nVp; ++i)
        cv[i] = cut_viewport(vps[i], pair ? -1 : e, level);
    leave_cut();
    context1->VSSetConstantBuffers1(0, kSlots, vsC, c.vsFirst, c.vsNum);
    context1->PSSetConstantBuffers1(0, kSlots, psC, c.psFirst, c.psNum);
    context->RSSetViewports(nVp, cv);
    if (cutFogOn && !fogVolumes.empty()) {  // the fog's volumes the pixel shaders read: the cut's own
        context->PSGetShaderResources(0, 32, c.srv);
        ID3D11ShaderResourceView* sw[32];
        bool any = false;
        for (int i = 0; i < 32; ++i) {
            sw[i] = c.srv[i];
            if (ID3D11ShaderResourceView* t = cut_fog_srv(c.srv[i])) {
                sw[i] = t;
                any = true;
            }
        }
        if (any) {
            context->PSSetShaderResources(0, 32, sw);
            c.srvSwapped = true;
        } else {
            release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32);
            std::fill(std::begin(c.srv), std::end(c.srv), nullptr);
        }
    }
    if (c.nSc) {  // the scissor: the cut viewport's rectangle (UE's scissors follow its viewports)
        D3D11_RECT r = {static_cast<LONG>(cv[0].TopLeftX), static_cast<LONG>(cv[0].TopLeftY),
                        static_cast<LONG>(cv[0].TopLeftX + cv[0].Width), static_cast<LONG>(cv[0].TopLeftY + cv[0].Height)};
        context->RSSetScissorRects(1, &r);
    }
    c.active = true;
    ++cutDraws;
    if (trace_frame()) {
        char t[160];
        std::snprintf(t, sizeof(t), "cut %s level %d -> %g,%g %gx%g (%u viewports)", pair ? "pair" : e == 0 ? "eye 0" : "eye 1",
                      level, cv[0].TopLeftX, cv[0].TopLeftY, cv[0].Width, cv[0].Height, nVp);
        cutNote = t;
        if (cutReadsLastOutput)
            cutNote += "; reads last frame's DLSS output at" + cutOutputSlots;
    }
    if (cutLogged < 3) {
        ++cutLogged;
        simqvfr::logf("acc api focus: the cut: %s drawn at %gx%g at %g,%g (the game's %gx%g at %g,%g)",
                      pair ? "a two-eye draw" : e == 0 ? "a left-eye draw" : "a right-eye draw", cv[0].Width, cv[0].Height,
                      cv[0].TopLeftX, cv[0].TopLeftY, vps[0].Width, vps[0].Height, vps[0].TopLeftX, vps[0].TopLeftY);
    }
}

void restore_cut(ID3D11DeviceContext* context) {
    CutSaved& c = cutSaved;
    if (!c.active)
        return;
    c.active = false;
    if (c.compute) {
        context1->CSSetConstantBuffers1(0, kSlots, c.cs, c.csFirst, c.csNum);
        release_buffers(c.cs, kSlots);
        if (c.uavSwapped) {
            const UINT keep[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
            context1->CSSetUnorderedAccessViews(0, 8, c.uav, keep);
            release_all(reinterpret_cast<ID3D11View* const*>(c.uav), 8);
        }
        if (c.srvSwapped) {
            context1->CSSetShaderResources(0, 32, c.srv);
            release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32);
        }
        c.uavSwapped = c.srvSwapped = false;
        return;
    }
    context1->VSSetConstantBuffers1(0, kSlots, c.vs, c.vsFirst, c.vsNum);
    context1->PSSetConstantBuffers1(0, kSlots, c.ps, c.psFirst, c.psNum);
    context->RSSetViewports(c.nVp, c.vp);
    if (c.nSc)
        context->RSSetScissorRects(c.nSc, c.sc);
    if (c.srvSwapped) {
        context->PSSetShaderResources(0, 32, c.srv);
        release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32);
        c.srvSwapped = false;
    }
    release_buffers(c.vs, kSlots);
    release_buffers(c.ps, kSlots);
}

void on_draw_after_cut(ID3D11DeviceContext* context, hooks::Entry entry, UINT, UINT, UINT) {
    if (unobserved_draw(entry))
        return;  // (round 3 never saw these: acc_rt_mvr_sticky's hook only)
    if (gamePieceOpen) {
        std::lock_guard guard(mutex);
        end_game_piece(context);
    }
    if (!cutSaved.active && !fastCut.active)
        return;
    const uint64_t h0 = rt::ticks();
    std::lock_guard guard(mutex);
    const uint64_t h1 = rt::ticks();
    rtw.hookAfterLock += h1 - h0;
    ++rtw.hookAfters;
    ObserverClock cutClock(cutHookMs);
    if (fastCut.active) {
        ObserverClock fastClock(cutFastMs);
        restore_cut_bound(context);
        rtw.hookAfter += rt::ticks() - h1;
        return;
    }
    ObserverClock legacyClock(cutLegacyMs);
    restore_cut(context);
}

// A compute pass of an eye (it binds that eye's View): its parameters the cut's, and its groups (when they cover the
// eye's pixels in groups of 4 to 32) cut to the cut's share, one more each way.
bool cutVolume = false;  // the dispatch being cut writes a 3D volume (the fog)

unsigned long long cutFogDispatches = 0;

unsigned cutFogLogged = 0;

bool on_dispatch_cut(ID3D11DeviceContext* context, UINT x, UINT y, UINT z) {
    if (periphery_dlaa_in_eval())
        return false;
    const uint64_t d0 = rt::ticks();
    std::lock_guard guard(mutex);
    struct DispatchLap {  // "acc rt cut hooks besides:" (the dispatches' cut hooks)
        uint64_t t0;
        ~DispatchLap() { rtw.hookDispatch += rt::ticks() - t0; }
    } dispatchLap{d0};
    drawClassNow = rt::kClassDispatch;
    ObserverClock cutClock(cutHookMs, rt::ticks());
    if (config.gpuGame && gpuTimer.sampling()) {
        char t[64];
        std::snprintf(t, sizeof(t), "%ux%ux%u groups, %s", x, y, z, cut_now() ? "cut on" : "no cut");
        begin_game_piece(context, kGpuGameDispatch, t);
    }
    if (!cut_now())
        return false;
    rt::Laps dl;  // "acc rt dispatch cut:" the hook's pieces
    ++rtw.dspCount;
    // [experiment] acc_rt_dispatch_cut: the compute stage's views read once (held here), handed on to the HZB's eye and
    // the fog's swap (round 4 read the UAVs up to three times and the views twice a dispatch)
    const bool lean = rt_dispatch_cut();
    if (lean)
        phase5_use(1);
    struct CsViews {
        ID3D11UnorderedAccessView* uav[8] = {};
        ID3D11ShaderResourceView* srv[32] = {};
        bool uavHeld = false, srvHeld = false;
        ~CsViews() {
            if (uavHeld)
                release_all(reinterpret_cast<ID3D11View* const*>(uav), 8);
            if (srvHeld)
                release_all(reinterpret_cast<ID3D11View* const*>(srv), 32);
        }
    } cv;
    cutVolume = false;
    {
        // UE's volumetric fog (froxel volumes, 3D UAVs) is left as ACC issued it: its grid covers the eye's frustum,
        // which the cut keeps, and the cut eye reads that whole grid. Cut, the grid was rewritten to the cut's share
        // and only part of it computed, while the read still spanned all of it: the cells never computed read as zero,
        // an exactly black band at the predicted place in two runs (2026-11-25 root-cause analysis of the cut traces).
        ID3D11UnorderedAccessView* own[8] = {};
        ID3D11UnorderedAccessView** uavs = lean ? cv.uav : own;
        context->CSGetUnorderedAccessViews(0, 8, uavs);
        cv.uavHeld = lean;
        bool volume = false;
        for (int i = 0; i < 8; ++i)
            if (ID3D11UnorderedAccessView* u = uavs[i]) {
                D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
                u->GetDesc(&d);
                volume = volume || d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE3D;
            }
        if (!lean)
            release_all(reinterpret_cast<ID3D11View* const*>(own), 8);
        if (volume && !cutFogOn) {
            if (trace_frame())
                census.text += "    > cut no (a 3D volume: the fog, left whole)\n";
            return false;
        }
        cutVolume = volume;
    }
    CutSaved& c = cutSaved;
    c = CutSaved{};
    context1->CSGetConstantBuffers1(0, kSlots, c.cs, c.csFirst, c.csNum);
    int e = -1;
    for (ID3D11Buffer* b : c.cs) {
        const auto sh = b ? shadows.find(b) : shadows.end();
        if (sh != shadows.end() && shadow_view(sh->second)) {
            const float* size = vec(sh->second.floats, fv::kViewSizeAndInvSize);
            const int ve = eye_of(sh->second.floats);
            if (std::fabs(size[0] - eyes[ve].eyeSize[0]) < 0.5f && std::fabs(size[1] - eyes[ve].eyeSize[1]) < 0.5f) {
                e = ve;
                break;
            }
        }
    }
    if (e < 0 && lean) {  // (acc_rt_dispatch_cut: the views read above, and the shader views once)
        if (!cv.srvHeld) {
            context->CSGetShaderResources(0, 32, cv.srv);
            cv.srvHeld = true;
        }
        e = hzb_eye(c.cs, cv.srv, 32, cv.uav, 8);
        if (e >= 0 && trace_frame())
            census.text += "    > an HZB build of eye " + std::to_string(e) + "\n";
    } else if (e < 0) {  // UE's HZB builds bind no View: the eye from what they read and their parameters (hzb_eye)
        ID3D11ShaderResourceView* srvs[32] = {};
        ID3D11UnorderedAccessView* uavs[8] = {};
        context->CSGetShaderResources(0, 32, srvs);
        context->CSGetUnorderedAccessViews(0, 8, uavs);
        e = hzb_eye(c.cs, srvs, 32, uavs, 8);
        release_all(reinterpret_cast<ID3D11View* const*>(srvs), 32);
        release_all(reinterpret_cast<ID3D11View* const*>(uavs), 8);
        if (e >= 0 && trace_frame())
            census.text += "    > an HZB build of eye " + std::to_string(e) + "\n";
    }
    if (e < 0 && static_cast<uint64_t>(x) * y >= 100000) {  // a large dispatch the cut can't place (which pass is it?)
        static std::vector<uint64_t> seen;
        const uint64_t key = (static_cast<uint64_t>(x) << 32) | (static_cast<uint64_t>(y) << 12) | z;
        if (seen.size() < 8 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
            seen.push_back(key);
            std::string what;
            ID3D11UnorderedAccessView* uavs[8] = {};
            ID3D11ShaderResourceView* srvs[16] = {};
            context->CSGetUnorderedAccessViews(0, 8, uavs);
            context->CSGetShaderResources(0, 16, srvs);
            for (int i = 0; i < 8; ++i)
                if (uavs[i])
                    what += " u" + std::to_string(i) + ":" + target_label(uavs[i]);
            for (int i = 0; i < 16; ++i)
                if (srvs[i])
                    what += " t" + std::to_string(i) + ":" + target_label(srvs[i]);
            for (int i = 0; i < kSlots; ++i)
                if (c.cs[i])
                    what += " cb" + std::to_string(i) + ":" + std::to_string(buffer_bytes(c.cs[i])) + "B";
            release_all(reinterpret_cast<ID3D11View* const*>(uavs), 8);
            release_all(reinterpret_cast<ID3D11View* const*>(srvs), 16);
            simqvfr::logf("acc api focus: the cut: a dispatch %ux%ux%u with no eye's View (not cut):%s", x, y, z, what.c_str());
        }
    }
    if (e < 0 || !cut_for(e)) {
        release_buffers(c.cs, kSlots);
        if (trace_frame())
            census.text += e < 0 ? "    > cut no (no eye-size View bound)\n" : "    > cut no (that eye's DLSS ran)\n";
        return false;
    }
    dl.lap(rtw.dspRead);
    note_last_output(context, true);
    dl.lap(rtw.dspLastOut);
    // The fog's volumes (written or read): the cut's own, before the value map (its grid pairs come from them)
    ID3D11UnorderedAccessView* fogUav[8] = {};
    ID3D11ShaderResourceView* fogSrv[32] = {};
    bool anyUav = false, anySrv = false;
    if (cutFogOn && !fogVolumes.empty()) {
        if (lean) {  // (acc_rt_dispatch_cut: the views read above handed over, c holds them from here)
            std::copy(std::begin(cv.uav), std::end(cv.uav), c.uav);
            cv.uavHeld = false;
            if (cv.srvHeld)
                std::copy(std::begin(cv.srv), std::end(cv.srv), c.srv);
            else
                context->CSGetShaderResources(0, 32, c.srv);
            cv.srvHeld = false;
        } else {
            context->CSGetUnorderedAccessViews(0, 8, c.uav);
            context->CSGetShaderResources(0, 32, c.srv);
        }
        for (int i = 0; i < 8; ++i) {
            fogUav[i] = c.uav[i];
            if (ID3D11UnorderedAccessView* t = cut_fog_uav(c.uav[i])) {
                fogUav[i] = t;
                anyUav = true;
            }
        }
        // (acc_rt_dispatch_cut with acc_rt_srv_exact: only a view on a fog volume asked for its twin: srv_is_fog's held
        // answer, the very test cut_fog_srv makes through view_resource)
        const bool known = lean && rtSrvExactOn;
        for (int i = 0; i < 32; ++i) {
            fogSrv[i] = c.srv[i];
            if (known && (!c.srv[i] || !srv_is_fog(c.srv[i])))
                continue;
            if (ID3D11ShaderResourceView* t = cut_fog_srv(c.srv[i])) {
                fogSrv[i] = t;
                anySrv = true;
            }
        }
        if (known && rt_check_now(6)) {  // acc_rt_check: the swap the old way (every view asked)
            int differ = -1;
            for (int i = 0; i < 32 && differ < 0; ++i) {
                ID3D11ShaderResourceView* t = cut_fog_srv(c.srv[i]);
                if ((t ? t : c.srv[i]) != fogSrv[i])
                    differ = i;
            }
            char what[120];
            std::snprintf(what, sizeof(what), "dispatch_cut: the fog's view swap, slot %d differs from the old way's", differ);
            rtCheckRound5.note(differ < 0, what);
        }
    }
    dl.lap(rtw.dspFog);
    if (cutVolume && !anyUav) {  // a 3D volume that isn't one of the fog's known ones: left whole as before
        release_all(reinterpret_cast<ID3D11View* const*>(c.uav), 8);
        release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32);
        release_buffers(c.cs, kSlots);
        c = CutSaved{};
        if (trace_frame())
            census.text += "    > cut no (a 3D volume not among the fog's: left whole)\n";
        return false;
    }
    enter_cut();
    mapEye = -1;
    build_value_map();
    dl.lap(rtw.dspMap);
    ID3D11Buffer* csC[kSlots];
    {
        const uint64_t calls = rtw.cbCalls, scans = rtw.cbByPath[kCbPathLayout] + rtw.cbByPath[kCbPathFull],
                       ups = rtw.uploads + rtw.reuses, bytes = rtw.hashBytes;
        const CallerScope caller(kCallerDispatchCut);
        focus_cbs(c.cs, csC, e);
        rtw.dspCbCalls += rtw.cbCalls - calls;
        rtw.dspCbScans += rtw.cbByPath[kCbPathLayout] + rtw.cbByPath[kCbPathFull] - scans;
        rtw.dspCbUploads += rtw.uploads + rtw.reuses - ups;
        rtw.dspCbBytes += rtw.hashBytes - bytes;
    }
    dl.lap(rtw.dspCbs);
    leave_cut();
    context1->CSSetConstantBuffers1(0, kSlots, csC, c.csFirst, c.csNum);
    if (anyUav) {
        const UINT keep[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
        context1->CSSetUnorderedAccessViews(0, 8, fogUav, keep);
        c.uavSwapped = true;
    }
    if (anySrv) {
        context1->CSSetShaderResources(0, 32, fogSrv);
        c.srvSwapped = true;
    }
    rtw.dspFogSwaps += (anyUav ? 1 : 0) + (anySrv ? 1 : 0);
    if (!c.uavSwapped)
        release_all(reinterpret_cast<ID3D11View* const*>(c.uav), 8), std::fill(std::begin(c.uav), std::end(c.uav), nullptr);
    if (!c.srvSwapped)
        release_all(reinterpret_cast<ID3D11View* const*>(c.srv), 32), std::fill(std::begin(c.srv), std::end(c.srv), nullptr);
    c.compute = true;
    c.active = true;
    if (cutVolume) {  // the fog's own dispatch: its groups over the cut's grid (each its tile of froxels)
        UINT gx = x, gy = y;
        if (fogGrid[0] && cutFogGrid[0] && x && y) {
            const UINT tx = std::max<UINT>(1, static_cast<UINT>(std::lround(static_cast<double>(fogGrid[0]) / x)));
            const UINT ty = std::max<UINT>(1, static_cast<UINT>(std::lround(static_cast<double>(fogGrid[1]) / y)));
            gx = std::min(x, (cutFogGrid[0] + tx - 1) / tx);
            gy = std::min(y, (cutFogGrid[1] + ty - 1) / ty);
        }
        ++cutDispatches;
        ++cutFogDispatches;
        if (trace_frame()) {
            char t[120];
            std::snprintf(t, sizeof(t), "    > cut eye %d (fog): groups %ux%ux%u -> %ux%ux%u\n", e, x, y, z, gx, gy, z);
            census.text += t;
        }
        if (cutFogLogged < 4) {
            ++cutFogLogged;
            simqvfr::logf("acc api focus: the cut: eye %d's fog dispatch %ux%ux%u drawn at %ux%ux%u over the cut's %ux%u grid "
                          "(ACC's %ux%u)", e, x, y, z, gx, gy, z, cutFogGrid[0], cutFogGrid[1], fogGrid[0], fogGrid[1]);
        }
        dl.lap(rtw.dspSets);
        context->Dispatch(gx, gy, z);
        dl.lap(rtw.dspDispatch);
        ++rtw.dspCut;
        return true;
    }
    // Groups over the eye's pixels (or its half, quarter: UE's lower levels) in tiles of 4 to 64 a side, each axis its
    // own (the exposure histogram: 13x20 groups of 64x32 over the half-size eye, 2026-11-24 17:08 census): cut to the
    // cut's share, one more each way.
    UINT gx = x, gy = y;
    const bool tiles64 = z == 1;  // (UE's fog volumes, 3D dispatches over 64-pixel tiles, keep their own rule)
    for (const UINT g : {4u, 8u, 16u, 32u}) {  // the rule before 2026-11-24 17:08, every dispatch
        const double ew = eyes[e].eyeSize[0], eh = eyes[e].eyeSize[1];
        if (x == static_cast<UINT>(std::ceil(ew / g)) && y == static_cast<UINT>(std::ceil(eh / g))) {
            gx = std::min(x, static_cast<UINT>(std::ceil(cutW / static_cast<double>(g))) + 1);
            gy = std::min(y, static_cast<UINT>(std::ceil(cutH / static_cast<double>(g))) + 1);
            break;
        }
    }
    for (int level = 0; level <= 2 && tiles64 && gx == x && gy == y; ++level) {
        const double ew = halved(eyes[e].eyeSize[0], level), eh = halved(eyes[e].eyeSize[1], level);
        const double cw = halved(cutW, level), ch = halved(cutH, level);
        UINT tx = 0, ty = 0;
        for (const UINT g : {4u, 8u, 16u, 32u, 64u}) {
            if (!tx && x == static_cast<UINT>(std::ceil(ew / g)))
                tx = g;
            if (!ty && y == static_cast<UINT>(std::ceil(eh / g)))
                ty = g;
        }
        if (tx && ty && x > 1 && y > 1) {
            gx = std::min(x, static_cast<UINT>(std::ceil(cw / tx)) + 1);
            gy = std::min(y, static_cast<UINT>(std::ceil(ch / ty)) + 1);
        }
    }
    ++cutDispatches;
    if (trace_frame()) {
        char t[120];
        std::snprintf(t, sizeof(t), "    > cut eye %d: groups %ux%ux%u -> %ux%ux%u%s%s\n", e, x, y, z, gx, gy, z,
                      cutReadsLastOutput ? "; reads last frame's DLSS output at" : "",
                      cutReadsLastOutput ? cutOutputSlots.c_str() : "");
        census.text += t;
    }
    dl.lap(rtw.dspSets);
    context->Dispatch(gx, gy, z);
    dl.lap(rtw.dspDispatch);
    ++rtw.dspCut;
    return true;
}

void on_dispatch_after_cut(ID3D11DeviceContext* context) {
    if (gamePieceOpen) {
        std::lock_guard guard(mutex);
        end_game_piece(context);
    }
    if (cutSaved.active) {
        std::lock_guard guard(mutex);
        const uint64_t r0 = rt::ticks();
        const bool compute = cutSaved.compute;
        restore_cut(context);
        if (compute) {
            rtw.dspRestore += rt::ticks() - r0;
            ++rtw.dspRestores;
        }
    }
    if (pendingFilter.active) {  // ACC's filter has written its output: the focus views' from it now
        std::lock_guard guard(mutex);
        PendingFilter pf = std::move(pendingFilter);
        pendingFilter = PendingFilter{};
        ID3D11UnorderedAccessView* g[8] = {}, * t[8] = {};
        for (int i = 0; i < 8; ++i) {
            g[i] = pf.game[i].Get();
            t[i] = pf.twin[i].Get();
        }
        if (resample_traced_compute(pf.e, g, t, 8, pf.unfiltered.Get())) {
            for (int i = 0; i < 8; ++i) {
                note_stage_target(g[i], t[i], "compute", pf.x, pf.y);
                dump_pass(pf.e, g[i], t[i], "resample", pf.x, pf.y);
            }
        } else if (pendingFilterFailed++ < 4) {
            simqvfr::logf("acc api focus: eye %d: the reflections' filter output not resampled after ACC's dispatch (the "
                          "focus view keeps its last)", pf.e);
        }
    }
}

}  // namespace api_focus_impl

}  // namespace acc
