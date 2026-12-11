// ACC's API route: the cut from the game's own bindings, and the state-once mirror.

#include "games/acc/api_focus/cut_bindings.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <cstdint>

#include "games/acc/periphery_dlaa.h"
#include "engine/nvapi_stereo.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/view_buffers.h"

namespace acc {

namespace api_focus_impl {

GameBindings gb;

SlotCut slotCut[2][kSlots];

// [experiment] acc_rt_slot_keep: the times the game's pixel shader views changed without changing whether the draw reads
// last frame's DLSS output (note_last_output_bound), each of which made every slot's copy again before. A slot made
// before the latest is one the old way would have made again.
uint64_t slotSoftSerial = 0;

unsigned slotDifferLogged = 0;

std::unordered_map<ID3D11ShaderResourceView*, ID3D11Resource*> srvResource;  // a view's texture (not held)

// [experiment] acc_rt_srv_exact (round 5, A.1; =0: round 4's srvResource above): the same answers from views HELD while
// cached (rt::HeldCache), so a view's address can't be freed and given to another view while its entry answers: the
// "a view's resource: the cache's X, the view's own Y" of acccpu1 (3.0% of record_lean's checks) can't happen. The
// resource needs no hold of its own (the view holds it). Entries not used for 90 frames let go (srv_exact_trim).
rt::HeldCache<ID3D11ShaderResourceView, ID3D11Resource*> srvResourceHeld;

rt::HeldCache<ID3D11ShaderResourceView, bool> srvIsFogHeld;

uint64_t srvIsFogSerial = 0;  // fogVolumesSerial when srvIsFogHeld's answers were made

uint64_t srvExactEvicted = 0, srvExactCleared = 0;

void srv_exact_trim(uint64_t now) {
    if (now % 30 != 0)
        return;
    srvExactEvicted += srvResourceHeld.evict_older(now, 90);
    const size_t gone = srvIsFogHeld.evict_older(now, 90);
    if (gone) {
        srvExactEvicted += gone;
        ++srvIsFogEpoch;  // (the fog fast path's mask tested again)
    }
}

void srv_exact_clear() {
    srvResourceHeld.clear();
    srvIsFogHeld.clear();
    ++srvIsFogEpoch;
}

ID3D11Resource* srv_resource_lookup(ID3D11ShaderResourceView* v) {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (ID3D11Resource** r = srvResourceHeld.find(v, now))
        return *r;
    if (srvResourceHeld.size() > 65536) {
        srvResourceHeld.clear();
        ++srvExactCleared;
    }
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return srvResourceHeld.insert(v, r.Get(), now);
}

// The resource of a view through srvResource (acc_rt_record_lean); acc_rt_check: every 16th against GetResource
ID3D11Resource* srv_resource_cached(ID3D11ShaderResourceView* v) {
    if (!v)
        return nullptr;
    if (rtSrvExactOn) {
        ID3D11Resource* got = srv_resource_lookup(v);
        if (rt_check_now(4)) {
            ComPtr<ID3D11Resource> r;
            v->GetResource(&r);
            char what[120];
            std::snprintf(what, sizeof(what), "a view's resource (held): the cache's %p, the view's own %p",
                          static_cast<void*>(got), static_cast<void*>(r.Get()));
            rtCheckRecord.note(r.Get() == got, what);
        }
        return got;
    }
    auto it = srvResource.find(v);
    if (it == srvResource.end()) {
        if (srvResource.size() > 65536)
            srvResource.clear();
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        it = srvResource.emplace(v, r.Get()).first;
    } else if (rt_check_now(4)) {
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        char what[120];
        std::snprintf(what, sizeof(what), "a view's resource: the cache's %p, the view's own %p", static_cast<void*>(it->second),
                      static_cast<void*>(r.Get()));
        rtCheckRecord.note(r.Get() == it->second, what);
        if (r.Get() != it->second)
            it->second = r.Get();  // (a view freed and made again at its address: the cache follows)
    }
    return it->second;
}

uint64_t lastOutputSerial = 0;

void* lastOutputs[2] = {};

bool lastOutputReads = false;

FastCut fastCut;

// ---- acccpu3 change A: [experiment] acc_rt_state_once (rt::StateMirror: what the context holds in the cut's slots) ---
// The constant buffer slots (VS, PS) and pixel shader views holding the cut's after a draw; the cut's viewports and
// scissor left (soVp/soSc: as set). The game's own are gb's (the game's binds tracked as ever).
rt::StateMirror<kSlots> soMirror;

bool soVpOurs = false, soScOurs = false;

D3D11_VIEWPORT soVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};

UINT soNVp = 0;

D3D11_RECT soSc = {};

SoSig soSig;

bool soSigValid = false;

ID3D11Buffer* soOut[2][kSlots] = {};

uint64_t slotStaleSerial = 0;  // bumped wherever a slot's cut copy goes stale (the signature's contents stamp)

rt::DiffNotes rtCheckState;    // acc_rt_check: the state left against the old way's ("acc rt state once:")

bool state_left() { return soMirror.any() || soVpOurs || soScOurs; }

// The game's own back in every slot, view, viewport and scissor holding the cut's (why: SoWhy)
void state_put_back(int why) {
    if (!state_left())
        return;
    const uint64_t t0 = rt::ticks();
    hooks::Bypass through;  // (outside an observer too: the frame's end)
    ID3D11DeviceContext1* c = context1.Get();
    for (int st = 0; st < 2; ++st) {
        const auto r = soMirror.put_back(st);
        if (r.empty())
            continue;
        const UINT lo = static_cast<UINT>(r.lo), n = static_cast<UINT>(r.hi - r.lo);
        if (st == 0)
            c->VSSetConstantBuffers1(lo, n, &gb.cb[0][lo], &gb.first[0][lo], &gb.num[0][lo]);
        else
            c->PSSetConstantBuffers1(lo, n, &gb.cb[1][lo], &gb.first[1][lo], &gb.num[1][lo]);
    }
    const uint32_t views = soMirror.put_back_views();
    for (int i = 0; views && i < GameBindings::kSrvs; ++i)
        if (views & (1u << i))
            c->PSSetShaderResources(static_cast<UINT>(i), 1, &gb.psSrv[i]);
    if (soVpOurs)
        c->RSSetViewports(gb.nVp, gb.vp);
    if (soScOurs && gb.nSc)
        c->RSSetScissorRects(gb.nSc, gb.sc);
    soVpOurs = soScOurs = false;
    ++rtw.soPutBacks;
    if (why >= 0 && why < kSoWhyCount)
        ++rtw.soWhy[why];
    rtw.soTicks += rt::ticks() - t0;
}

MvrSticky mvrSticky;

const char* const kStickyWhy[kStickyWhyCount] = {"a draw that isn't MVR", "a draw outside the cut", "the legacy path",
                                                 "targets", "a clear", "a dispatch", "a write", "a bind (VS b13, ClearState)",
                                                 "our work", "the frame's end", "an indirect draw or command list"};

void sticky_flush(int why) {
    MvrSticky& s = mvrSticky;
    if (!s.active)
        return;
    const uint64_t t0 = rt::ticks();
    s.active = false;
    hooks::Bypass through;  // (outside an observer too: the frame's end)
    ID3D11DeviceContext1* c = context1.Get();
    if (s.twoViews)
        simqvfr::nvapi::set_two_views(c, false);
    ComPtr<ID3D11VertexShader> cur;
    c->VSGetShader(&cur, nullptr, nullptr);
    if (cur.Get() == s.twin)
        c->VSSetShader(s.gameVs.Get(), nullptr, 0);
    ID3D11Buffer* none = nullptr;
    c->VSSetConstantBuffers(13, 1, &none);
    if (s.vpLive)
        c->RSSetViewports(gb.nVp, gb.vp);
    if (s.scLive && gb.nSc)
        c->RSSetScissorRects(gb.nSc, gb.sc);
    s.twoViews = s.vpLive = s.scLive = false;
    s.twin = nullptr;
    s.cb13 = nullptr;
    s.gameVs.Reset();
    ++rtw.stickyFlushes;
    if (why >= 0 && why < kStickyWhyCount)
        ++rtw.flushWhy[why];
    rtw.stickyFlushTicks += rt::ticks() - t0;
}

std::unordered_map<ID3D11ShaderResourceView*, bool> srvIsFog;  // ACC's views: on a fog volume (cut twins swapped in)

// Whether view v is on a fog volume: through srvIsFogHeld (acc_rt_srv_exact: held, and made again whenever a fog volume
// is found or the volumes cleared) or round 4's srvIsFog (kept until cleared whole)
bool srv_is_fog(ID3D11ShaderResourceView* v) {
    if (rtSrvExactOn) {
        const uint64_t now = frame.load(std::memory_order_relaxed);
        if (srvIsFogSerial != fogVolumesSerial) {
            srvIsFogHeld.clear();
            srvIsFogSerial = fogVolumesSerial;
            ++srvIsFogEpoch;
        }
        if (bool* known = srvIsFogHeld.find(v, now)) {
            if (rt_check_now(4)) {
                const bool fresh = fogVolumes.count(view_resource(v)) != 0;
                char what[120];
                std::snprintf(what, sizeof(what), "a view on a fog volume (held): the cache's %d, the view's own %d",
                              *known ? 1 : 0, fresh ? 1 : 0);
                rtCheckRecord.note(fresh == *known, what);
            }
            return *known;
        }
        if (srvIsFogHeld.size() > 65536) {
            srvIsFogHeld.clear();
            ++srvIsFogEpoch;
            ++srvExactCleared;
        }
        return srvIsFogHeld.insert(v, fogVolumes.count(view_resource(v)) != 0, now);
    }
    auto it = srvIsFog.find(v);
    if (it == srvIsFog.end()) {
        if (srvIsFog.size() > 65536) {
            srvIsFog.clear();
            ++srvIsFogEpoch;
        }
        it = srvIsFog.emplace(v, fogVolumes.count(view_resource(v)) != 0).first;
    }
    return it->second;
}

double cutFastMs = 0, cutLegacyMs = 0;  // this window, per path (the A/B)

uint64_t cutFastDraws = 0, cutLegacyDraws = 0, cutSlotsWorked = 0, cutSlotsSet = 0;

uint64_t cutChecks = 0, cutChecked = 0, cutCheckMismatches = 0;

void cut_buffer_written(ID3D11Buffer* b) {
    for (auto& stage : slotCut)
        for (SlotCut& c : stage)
            if (c.game == b) {
                c.stale = true;
                ++slotStaleSerial;  // (acc_rt_state_once: the signature's contents stamp)
            }
}

void read_bindings_back(ID3D11DeviceContext* context) {
    for (int st = 0; st < 3; ++st) {
        ID3D11Buffer* b[kSlots] = {};
        if (st == 0)
            context1->VSGetConstantBuffers1(0, kSlots, b, gb.first[st], gb.num[st]);
        else if (st == 1)
            context1->PSGetConstantBuffers1(0, kSlots, b, gb.first[st], gb.num[st]);
        else
            context1->CSGetConstantBuffers1(0, kSlots, b, gb.first[st], gb.num[st]);
        for (int i = 0; i < kSlots; ++i) {
            gb.cb[st][i] = b[i];
            if (b[i])
                b[i]->Release();
        }
    }
    gb.nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&gb.nVp, gb.vp);
    gb.nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&gb.nSc, gb.sc);
    context->PSGetShaderResources(0, GameBindings::kSrvs, gb.psSrv);
    for (ID3D11ShaderResourceView* v : gb.psSrv)
        if (v)
            v->Release();
    ++gb.psSrvSerial;
    ++rtSrvChanges;
    for (auto& stage : slotCut)
        for (SlotCut& c : stage)
            c.stale = true;
    ++slotStaleSerial;
}

void on_bind(ID3D11DeviceContext*, hooks::Entry entry, UINT start, UINT count, void* const* items, const UINT* first,
             const UINT* num) {
    const uint64_t b0 = rt::ticks();
    std::lock_guard guard(mutex);
    struct BindLap {  // "acc rt cut hooks besides:" (the bindings' bookkeeping)
        uint64_t t0;
        ~BindLap() {
            rtw.hookBind += rt::ticks() - t0;
            ++rtw.hookBinds;
        }
    } bindLap{b0};
    using E = hooks::Entry;
    // acc_rt_mvr_sticky: the game's own VS b13 (ours there now) or ClearState: our MVR state put back first
    if (mvrSticky.active && (entry == E::kClearState ||
                             ((entry == E::kVSSetConstantBuffers || entry == E::kVSSetConstantBuffers1) && start <= 13 &&
                              start + count > 13)))
        sticky_flush(kStickyBind);
    if (entry == E::kClearState) {
        boundMirror = BoundTargets{};
        boundMirror.valid = true;  // (nothing bound)
        gb = GameBindings{};
        gb.frame = fs.frame;  // all unbound: nothing to read back
        gb.psSrvSerial = lastOutputSerial + 1;
        ++rtSrvChanges;
        for (auto& stage : slotCut)
            for (SlotCut& c : stage)
                c.stale = true;
        ++slotStaleSerial;
        if (state_left()) {  // acc_rt_state_once: the game's ClearState unbinds ours too (nothing to put back)
            soMirror.cleared();
            soVpOurs = soScOurs = false;
            ++rtw.soBindsOver;
        }
        return;
    }
    if ((entry == E::kPSSetShaderResources || entry == E::kCSSetShaderResources) && items && room_census_now())
        room_census_reads(items, count);
    if (entry == E::kPSSetShaderResources) {
        if (soMirror.oursViews && (soMirror.oursViews & rt::StateMirror<kSlots>::span(start, count, 32))) {
            soMirror.game_binds_views(start, count);  // (acc_rt_state_once: the game's views there now)
            ++rtw.soBindsOver;
        }
        for (UINT k = 0; k < count && start + k < GameBindings::kSrvs; ++k)
            gb.psSrv[start + k] = items ? static_cast<ID3D11ShaderResourceView*>(items[k]) : nullptr;
        ++gb.psSrvSerial;
        ++rtSrvChanges;
        return;
    }
    if (entry == E::kCSSetShaderResources)
        return;
    const int st = entry == E::kVSSetConstantBuffers || entry == E::kVSSetConstantBuffers1   ? 0
                   : entry == E::kPSSetConstantBuffers || entry == E::kPSSetConstantBuffers1 ? 1
                                                                                             : 2;
    if (st < 2) {
        ++slotStaleSerial;
        // acc_rt_state_once: a bind over a slot holding the cut's puts the game's there (re-bound the same buffer or not)
        if (soMirror.ours[st] & rt::StateMirror<kSlots>::span(start, count, kSlots)) {
            soMirror.game_binds(st, start, count);
            ++rtw.soBindsOver;
        }
    }
    for (UINT k = 0; k < count && start + k < kSlots; ++k) {
        const UINT i = start + k;
        gb.cb[st][i] = items ? static_cast<ID3D11Buffer*>(items[k]) : nullptr;
        gb.first[st][i] = first ? first[k] : 0;
        gb.num[st][i] = num ? num[k] : 4096;
        if (st < 2)
            slotCut[st][i].stale = true;
    }
}

bool on_viewports_seen(ID3D11DeviceContext*, UINT count, const D3D11_VIEWPORT* in, D3D11_VIEWPORT*) {
    const uint64_t v0 = rt::ticks();
    std::lock_guard guard(mutex);
    mvrSticky.vpLive = false;  // (acc_rt_mvr_sticky: the game's own replace ours: nothing of ours to put back there)
    soVpOurs = false;          // (acc_rt_state_once: as the sticky MVR's)
    ++rtw.hookVps;
    struct VpLap {
        uint64_t t0;
        ~VpLap() { rtw.hookVp += rt::ticks() - t0; }
    } vpLap{v0};
    gb.nVp = std::min<UINT>(count, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
    if (in)
        std::memcpy(gb.vp, in, sizeof(D3D11_VIEWPORT) * gb.nVp);
    else
        gb.nVp = 0;
    return false;
}

bool on_scissors_seen(ID3D11DeviceContext*, UINT count, const D3D11_RECT* in, D3D11_RECT*) {
    const uint64_t v0 = rt::ticks();
    std::lock_guard guard(mutex);
    mvrSticky.scLive = false;  // (acc_rt_mvr_sticky: as the viewports)
    soScOurs = false;
    ++rtw.hookVps;
    struct VpLap {
        uint64_t t0;
        ~VpLap() { rtw.hookVp += rt::ticks() - t0; }
    } vpLap{v0};
    gb.nSc = std::min<UINT>(count, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
    if (in)
        std::memcpy(gb.sc, in, sizeof(D3D11_RECT) * gb.nSc);
    else
        gb.nSc = 0;
    return false;
}

// Whether the draw's pixel shader resources hold last frame's DLSS output (the bound-state twin of note_last_output):
// worked out again only when the game bound other views or ACC's DLSS evaluated.
void note_last_output_bound() {
    PeripheryDlaaEval two[2];
    periphery_dlaa_last_two(two);
    if (gb.psSrvSerial == lastOutputSerial && two[0].output == lastOutputs[0] && two[1].output == lastOutputs[1]) {
        cutReadsLastOutput = lastOutputReads;
        return;
    }
    lastOutputSerial = gb.psSrvSerial;
    lastOutputs[0] = two[0].output;
    lastOutputs[1] = two[1].output;
    bool reads = false;
    for (ID3D11ShaderResourceView* v : gb.psSrv) {
        if (!v)
            continue;
        ID3D11Resource* res = nullptr;
        if (rtSrvExactOn) {
            res = srv_resource_lookup(v);
        } else {
            auto it = srvResource.find(v);
            if (it == srvResource.end()) {
                if (srvResource.size() > 65536)
                    srvResource.clear();
                ComPtr<ID3D11Resource> r;
                v->GetResource(&r);
                it = srvResource.emplace(v, r.Get()).first;
            }
            res = it->second;
        }
        if (res && (res == two[0].output || res == two[1].output))
            reads = true;
    }
    const bool readsChanged = reads != lastOutputReads;
    lastOutputReads = reads;
    cutReadsLastOutput = reads;
    // The rules a copy keeps follow it. It is in every slot's key (cut_draw_bound), so a change makes each slot's copy
    // again by the key alone; the other views bound are no input of any copy. [experiment] acc_rt_slot_keep: the slots
    // kept when it didn't change (before: made again at every change of the views, most of the cut's per-eye draws).
    if (!rt_slot_keep() || readsChanged) {
        for (auto& stage : slotCut)
            for (SlotCut& c : stage)
                c.stale = true;
    } else {
        ++slotSoftSerial;
    }
}

}  // namespace api_focus_impl

}  // namespace acc
