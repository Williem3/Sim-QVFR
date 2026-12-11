// ACC's API route: the own room census and the two-eye re-issues batched per pass (step 8).

#include "games/acc/api_focus/batch.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <cstdint>

#include "log.h"
#include "games/acc/periphery_dlaa.h"
#include "engine/gpu_marks.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/eye_params.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/shader_variants.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

// ---- acccpu3: the own room census (acc_rt_census, gate frames; room_census.h) ----------------------------------------
uint64_t roomCensusFrame = ~0ull;

bool room_census_now() {
    if (!rtCensusOn || !fs.gateDue)
        return false;
    if (roomCensusFrame != fs.frame) {
        roomCensusFrame = fs.frame;
        roomCensus.frame_begin();
    }
    return true;
}

acc::room::TexInfo room_tex(ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    return {d.Width, d.Height, static_cast<int>(d.Format), d.SampleDesc.Count};
}

void room_census_bound(UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    for (UINT i = 0; rtvs && i < count; ++i) {
        ComPtr<ID3D11Resource> hold;
        if (ID3D11Texture2D* t = texture_of(rtvs[i], hold))
            roomCensus.bound(t, room_tex(t), false, true);
    }
    ComPtr<ID3D11Resource> hold;
    if (ID3D11Texture2D* t = texture_of(dsv, hold)) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
        dsv->GetDesc(&dd);
        roomCensus.bound(t, room_tex(t), true, (dd.Flags & D3D11_DSV_READ_ONLY_DEPTH) == 0);
    }
}

void room_census_cleared(ID3D11View* v) {
    ComPtr<ID3D11Resource> hold;
    if (ID3D11Texture2D* t = texture_of(v, hold))
        roomCensus.cleared(t, room_tex(t));
}

void room_census_reads(void* const* items, UINT count) {
    const bool dlss = periphery_dlaa_in_eval();
    for (UINT k = 0; k < count; ++k) {
        auto* v = static_cast<ID3D11ShaderResourceView*>(items[k]);
        if (!v)
            continue;
        ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        roomCensus.read(r.Get(), dlss);
    }
}

void room_census_mvr(ID3D11DeviceContext* context) {  // an MVR draw: its targets written (the room beside the eyes)
    ID3D11RenderTargetView* all[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* ds = nullptr;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, all, &ds);
    for (ID3D11RenderTargetView* v : all) {
        ComPtr<ID3D11Resource> hold;
        if (ID3D11Texture2D* t = texture_of(v, hold))
            roomCensus.mvr_wrote(t, room_tex(t), false);
    }
    ComPtr<ID3D11Resource> hold;
    if (ID3D11Texture2D* t = texture_of(ds, hold))
        roomCensus.mvr_wrote(t, room_tex(t), true);
    release_all(reinterpret_cast<ID3D11View* const*>(all), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
    if (ds)
        ds->Release();
}

bool highSrvTwins = true;  // two-eye draws' inputs at t24-31 from their twins too (Ctrl+Alt+B with the parameters)

unsigned long long highSrvSwaps = 0;

Batch batch;

uint64_t windowBatches = 0, windowBatched = 0, windowBatchFallback = 0;

uint64_t windowFlushWhy[8] = {};

void flush_batch(int why) {
    slack_flush(why);
    sticky_flush(kStickyOurWork);  // (our work on the context, and the lists' draws, never under the MVR state)
    state_put_back(kSoOurWork);
    if (!batch.draws)
        return;
    const double executeT0 = qpc_ms();
    ComPtr<ID3D11CommandList> list;
    if (SUCCEEDED(batch.dc->FinishCommandList(FALSE, &list))) {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuBatch);
        simqvfr::gpu_marks::mark(context1.Get(), "before our batch", ++marksBatches);
        context1->ExecuteCommandList(list.Get(), TRUE);  // the immediate context's state as it was
        simqvfr::gpu_marks::mark(context1.Get(), "after our batch", marksBatches);
    }
    ++windowBatches;
    ++totals.batches;
    ++windowFlushWhy[why];
    batch.draws = 0;
    if (batch.lean && rtCheck && rt_check_now(4)) {  // the flat set holds what the old one does
        bool same = batch.refs.size() == batch.refsFlat.size();
        for (ID3D11Resource* r : batch.refs)
            same = same && batch.refsFlat.contains(r);
        char what[120];
        std::snprintf(what, sizeof(what), "a list's resources read: %zu in the flat set, %zu the old way", batch.refsFlat.size(),
                      batch.refs.size());
        rtCheckRecord.note(same, what);
    }
    batch.refs.clear();
    batch.refsFlat.clear();
    batch.last = BatchState{};  // the next list starts from the deferred context's defaults
    ++batch.id;
    windowExecuteMs += qpc_ms() - executeT0;
    if (batch.mirrors.size() > 8192)
        batch.mirrors.clear();
}

bool batch_open() { return batch.draws != 0; }

uint64_t hook_frame() { return fs.frame; }

bool batch_reads(ID3D11Resource* r) {
    return batch.draws && r && (batch.lean ? batch.refsFlat.contains(r) : batch.refs.count(r) != 0);
}

// A resource a recorded draw reads as the game's own (acc_rt_record_lean: the flat set; acc_rt_check: the old one too)
void batch_ref(ID3D11Resource* r) {
    if (batch.lean) {
        batch.refsFlat.insert(r);
        if (rtCheck)
            batch.refs.insert(r);
    } else {
        batch.refs.insert(r);
    }
}

// Our dynamic copy of `source` (the game's buffer or a View twin) holding `data` (version `version`), mapped on the
// deferred context if this list doesn't hold that version yet. Null: no copy made.
ID3D11Buffer* mirror_of(ID3D11Buffer* source, const std::vector<float>& data, uint64_t version) {
    CbMirror& m = batch.mirrors[source];
    const UINT bytes = static_cast<UINT>(data.size() * 4);
    if (m.buffer) {
        UINT have = m.bytes;
        if (!rtTrimsOn) {
            D3D11_BUFFER_DESC d{};
            m.buffer->GetDesc(&d);
            have = d.ByteWidth;
        }
        if (have != bytes)
            m.buffer.Reset();
    }
    if (!m.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        if (!bytes || bytes % 16 || FAILED(device->CreateBuffer(&d, nullptr, &m.buffer)))
            return nullptr;
        m.bytes = bytes;
        m.batch = ~0ull;
    }
    if (m.batch != batch.id || m.version != version) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(batch.dc->Map(m.buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return nullptr;
        std::memcpy(mapped.pData, data.data(), bytes);
        batch.dc->Unmap(m.buffer.Get(), 0);
        m.batch = batch.id;
        m.version = version;
    }
    return m.buffer.Get();
}

// A parameter buffer slot for the deferred context: our copy of its contents, or the game's own buffer when we hold no
// copy (never written since we watch: contents fixed; a write to it executes the list first).
ID3D11Buffer* batch_cb(ID3D11Buffer* b) {
    if (!b)
        return nullptr;
    if (const auto t = twinViewOf.find(b); t != twinViewOf.end())
        return mirror_of(b, t->second->data, t->second->version);
    const auto s = shadows.find(b);
    if (s != shadows.end() && s->second.floats.size() * 4 == buffer_bytes(b))
        return mirror_of(b, s->second.floats, s->second.generation);
    batch_ref(b);
    return b;
}

// Eye `call` (a two-eye draw the game just made) recorded for the focus pair: `cbVs`/`cbPs` the first kSlots slots as
// the interleaved path would bind them (View twins), `psSrvs` its pixel shader inputs (twins in place), null to take
// the game's. False: not recordable (left to the interleaved path).
// MVR on: the focus views' depth comes from MVR's draws (the eye's maths remapped), while their velocity and
// translucency and the draws without a twin are redrawn with the focus Views' own: the same surface lands a few ULP apart,
// so an EQUAL depth test (the base pass after the prepass) or GREATER_EQUAL (reversed Z) fails at random. Those redraws
// take GREATER_EQUAL with a small depth bias toward the viewer (reversed Z: positive) instead.
std::unordered_map<ID3D11DepthStencilState*, ComPtr<ID3D11DepthStencilState>> tolerantDss;

std::unordered_map<ID3D11RasterizerState*, ComPtr<ID3D11RasterizerState>> tolerantRs;

// A draw that only tests depth (the base pass after the prepass, velocity): the one the bias is for. 2026-11-26 (runs
// 22:13 / 22:23): 45% of the prepass draws have no twin (13 shaders made before the session) and were redrawn into the
// room with the bias toward the viewer, while 95% of the base pass is MVR's, unbiased: the base pass's GREATER_EQUAL
// test then failed for 100% of MVR's pixels (the dark focus box: no GBuffer). So the bias goes to the testing draws only,
// MVR's and the redraws alike, and the prepass writes its depth as is.
bool depth_writes(ID3D11DepthStencilState* d) {
    if (!d)
        return true;  // (the default state writes)
    D3D11_DEPTH_STENCIL_DESC dd{};
    d->GetDesc(&dd);
    return dd.DepthEnable && dd.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO;
}

ComPtr<ID3D11DepthStencilState> tolerant_depth(ID3D11DepthStencilState* d) {
    if (!d)
        return d;
    if (const auto it = tolerantDss.find(d); it != tolerantDss.end())
        return it->second;
    D3D11_DEPTH_STENCIL_DESC dd{};
    d->GetDesc(&dd);
    ComPtr<ID3D11DepthStencilState> out = d;
    if (dd.DepthEnable && (dd.DepthFunc == D3D11_COMPARISON_EQUAL || dd.DepthFunc == D3D11_COMPARISON_GREATER_EQUAL ||
                           dd.DepthFunc == D3D11_COMPARISON_GREATER)) {
        dd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
        ComPtr<ID3D11DepthStencilState> made;
        if (SUCCEEDED(device->CreateDepthStencilState(&dd, &made)))
            out = made;
    }
    tolerantDss[d] = out;
    return out;
}

ComPtr<ID3D11RasterizerState> tolerant_raster(ID3D11RasterizerState* r) {
    if (const auto it = tolerantRs.find(r); it != tolerantRs.end())
        return it->second;
    D3D11_RASTERIZER_DESC rd{};
    if (r) {
        r->GetDesc(&rd);
    } else {
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_BACK;
        rd.DepthClipEnable = TRUE;
    }
    ComPtr<ID3D11RasterizerState> out = r;
    if (rd.DepthBias == 0 && rd.SlopeScaledDepthBias == 0) {
        rd.DepthBias = 64;               // a few ULP of a 32-bit float depth, toward the viewer (reversed Z)
        rd.SlopeScaledDepthBias = 0.5f;  // and more on surfaces at grazing angles (the road)
        rd.DepthBiasClamp = 0.0005f;
        ComPtr<ID3D11RasterizerState> made;
        if (SUCCEEDED(device->CreateRasterizerState(&rd, &made)))
            out = made;
    }
    tolerantRs[r] = out;
    return out;
}

// The other way: a prepass draw drawn again for the focus views alone (no twin: MVR can't draw it) pushed back a little,
// so MVR's base pass draw of the same mesh (its twin's position, a hair apart) still passes its depth test in the focus
// views. The eyes' own depth is never biased (2026-11-26: MVR's base pass drawn biased toward the viewer in both views
// hid the road's white lines in the distance and swapped the sand's and the grass's layers, in the periphery too).
std::unordered_map<ID3D11RasterizerState*, ComPtr<ID3D11RasterizerState>> recedingRs;

ComPtr<ID3D11RasterizerState> receding_raster(ID3D11RasterizerState* r) {
    if (const auto it = recedingRs.find(r); it != recedingRs.end())
        return it->second;
    D3D11_RASTERIZER_DESC rd{};
    if (r) {
        r->GetDesc(&rd);
    } else {
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_BACK;
        rd.DepthClipEnable = TRUE;
    }
    ComPtr<ID3D11RasterizerState> out = r;
    if (rd.DepthBias == 0 && rd.SlopeScaledDepthBias == 0) {
        rd.DepthBias = -64;  // away from the viewer (reversed Z)
        rd.SlopeScaledDepthBias = -0.5f;
        rd.DepthBiasClamp = -0.0005f;
        ComPtr<ID3D11RasterizerState> made;
        if (SUCCEEDED(device->CreateRasterizerState(&rd, &made)))
            out = made;
    }
    recedingRs[r] = out;
    return out;
}

bool record_two_eye(ID3D11DeviceContext* c, const hooks::DrawCall& call, int rtTop, ID3D11RenderTargetView* const* gameRtvs,
                    ID3D11DepthStencilView* gameDsv, ID3D11RenderTargetView* const* rtvTwin, ID3D11DepthStencilView* dsvTwin,
                    ID3D11Buffer* const* cbVs, const UINT* vsFirst, const UINT* vsNum, ID3D11Buffer* const* cbPs,
                    const UINT* psFirst, const UINT* psNum, ID3D11ShaderResourceView* const* psSrvs,
                    const D3D11_VIEWPORT& vp, const D3D11_RECT& sc) {
    if (batch.failed)
        return false;
    if (!batch.dc) {
        ComPtr<ID3D11Device1> d1;
        if (FAILED(device.As(&d1)) || FAILED(d1->CreateDeferredContext1(0, &batch.dc))) {
            batch.failed = true;
            simqvfr::log_line("acc api focus: no deferred context: the two-eye draws stay interleaved");
            return false;
        }
        simqvfr::log_line("acc api focus: the two-eye draws batched per pass (a deferred context of ours)");
    }
    const double recordT0 = qpc_ms();
    struct Clock {
        double t0;
        ~Clock() { windowRecordMs += qpc_ms() - t0; }
    } clock{recordT0};
    // "acc rt two-eye recording:": the draw's time by piece (state reads, constant buffers, inputs, samplers, the rest)
    struct RecLaps {
        rt::Laps laps;
        bool done = false;
        ~RecLaps() {
            if (!done)
                laps.lap(rtw.recRest);
        }
    } rec;
    // Shaders: tessellation, geometry and class instances stay interleaved (none seen in ACC).
    ComPtr<ID3D11HullShader> hs;
    ComPtr<ID3D11DomainShader> ds;
    ComPtr<ID3D11GeometryShader> gs;
    c->HSGetShader(&hs, nullptr, nullptr);
    c->DSGetShader(&ds, nullptr, nullptr);
    c->GSGetShader(&gs, nullptr, nullptr);
    ID3D11ClassInstance* inst[8] = {};
    UINT nVs = 8, nPs = 8;
    ComPtr<ID3D11VertexShader> vsh;
    ComPtr<ID3D11PixelShader> psh;
    c->VSGetShader(&vsh, inst, &nVs);
    for (UINT i = 0; i < nVs; ++i)
        if (inst[i])
            inst[i]->Release();
    c->PSGetShader(&psh, inst, &nPs);
    for (UINT i = 0; i < nPs; ++i)
        if (inst[i])
            inst[i]->Release();
    ID3D11UnorderedAccessView* omUavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, omUavs);
    bool uav = false;
    for (ID3D11UnorderedAccessView*& u : omUavs)
        if (u) {
            uav = true;
            u->Release();
        }
    if (hs || ds || gs || nVs || nPs || uav || !vsh) {
        ++windowBatchFallback;
        ++noteFallback;
        return false;
    }
    // The game's targets: the list holds draws for one set (executed when they change).
    bool same = batch.draws && batch.rtCount == static_cast<UINT>(rtTop) && batch.dsv == gameDsv;
    for (int i = 0; same && i < rtTop; ++i)
        same = batch.rtvs[i] == gameRtvs[i];
    if (batch.draws && !same)
        flush_batch(0);
    if (!batch.draws) {
        batch.lean = rt_record_lean();
        batch.rtCount = static_cast<UINT>(rtTop);
        batch.dsv = gameDsv;
        for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            batch.rtvs[i] = i < rtTop ? gameRtvs[i] : nullptr;
    }
    ID3D11DeviceContext1* dc = batch.dc.Get();
    BatchState& L = batch.last;  // what the list has set so far: only changes are recorded (state is mostly shared)
    const bool first = !L.valid;
    L.valid = true;
    rec.laps.lap(rtw.recState);
    // Input assembly.
    {
        ComPtr<ID3D11InputLayout> layout;
        c->IAGetInputLayout(&layout);
        if (first || layout.Get() != L.layout) {
            dc->IASetInputLayout(layout.Get());
            L.layout = layout.Get();
        }
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        c->IAGetPrimitiveTopology(&topology);
        if (first || topology != L.topology) {
            dc->IASetPrimitiveTopology(topology);
            L.topology = topology;
        }
        ComPtr<ID3D11Buffer> ib;
        DXGI_FORMAT ibFormat{};
        UINT ibOffset = 0;
        c->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
        if (first || ib.Get() != L.ib || ibFormat != L.ibFormat || ibOffset != L.ibOffset) {
            dc->IASetIndexBuffer(ib.Get(), ibFormat, ibOffset);
            L.ib = ib.Get();
            L.ibFormat = ibFormat;
            L.ibOffset = ibOffset;
            if (ib)
                batch_ref(ib.Get());
        }
        ID3D11Buffer* vbs[kBatchVbs] = {};
        UINT strides[kBatchVbs] = {}, offsets[kBatchVbs] = {};
        c->IAGetVertexBuffers(0, kBatchVbs, vbs, strides, offsets);
        if (first || std::memcmp(vbs, L.vbs, sizeof(vbs)) || std::memcmp(strides, L.strides, sizeof(strides)) ||
            std::memcmp(offsets, L.offsets, sizeof(offsets))) {
            dc->IASetVertexBuffers(0, kBatchVbs, vbs, strides, offsets);
            std::memcpy(L.vbs, vbs, sizeof(vbs));
            std::memcpy(L.strides, strides, sizeof(strides));
            std::memcpy(L.offsets, offsets, sizeof(offsets));
            for (ID3D11Buffer* b : vbs)
                if (b)
                    batch_ref(b);
        }
        release_buffers(vbs, kBatchVbs);  // the list holds its own references
    }
    // Shaders, parameter buffers (copies), inputs, samplers.
    if (first || vsh.Get() != L.vs) {
        dc->VSSetShader(vsh.Get(), nullptr, 0);
        L.vs = vsh.Get();
    }
    // (the focus views' leaf edges: the pixel shader's discard twin, its bias over the whole target)
    bool leafNow = false;
    UINT leafSlot = 13;
    const int leafCls = leaf_class(call.instances, call.count, true);
    if (ID3D11PixelShader* lt = leaf_twin(psh.Get(), &leafSlot); lt && leafMipPercent[leafCls] > 0) {
            leaf_update(mvr_room_x(), pair_width(), focusH);
            psh = lt;
        leafNow = leafCbAll[leafCls] != nullptr;
        if (leafNow)
            ++leafBinds[leafCls];
    }
    if (first || psh.Get() != L.ps) {
        dc->PSSetShader(psh.Get(), nullptr, 0);
        L.ps = psh.Get();
    }
    const auto stage_cbs = [&](bool pixel, ID3D11Buffer* const* first8, const UINT* f8, const UINT* n8) {
        ID3D11Buffer* rest[kBatchCbs] = {};
        UINT restFirst[kBatchCbs] = {}, restNum[kBatchCbs] = {};
        if (pixel)
            context1->PSGetConstantBuffers1(kSlots, kBatchCbs - kSlots, rest + kSlots, restFirst + kSlots, restNum + kSlots);
        else
            context1->VSGetConstantBuffers1(kSlots, kBatchCbs - kSlots, rest + kSlots, restFirst + kSlots, restNum + kSlots);
        ID3D11Buffer* out[kBatchCbs] = {};
        UINT firsts[kBatchCbs] = {}, nums[kBatchCbs] = {};
        for (int i = 0; i < kBatchCbs; ++i) {
            ID3D11Buffer* b = i < kSlots ? first8[i] : pixel ? pair_grid_cb(rest[i], nullptr) : rest[i];
            firsts[i] = i < kSlots ? f8[i] : restFirst[i];
            nums[i] = i < kSlots ? n8[i] : restNum[i];
            if (!nums[i] && b)
                nums[i] = buffer_bytes(b) / 16;  // the whole buffer (the plain form)
            out[i] = batch_cb(b);  // our copy, mapped again only when its contents changed
        }
        if (pixel && leafNow) {
            out[leafSlot] = leafCbAll[leafCls].Get();
            firsts[leafSlot] = 0;
            nums[leafSlot] = 16;
        }
        release_buffers(rest, kBatchCbs);
        ID3D11Buffer** lastOut = pixel ? L.psCbs : L.vsCbs;
        UINT* lastFirst = pixel ? L.psFirst : L.vsFirst;
        UINT* lastNum = pixel ? L.psNum : L.vsNum;
        if (first || std::memcmp(out, lastOut, sizeof(out)) || std::memcmp(firsts, lastFirst, sizeof(firsts)) ||
            std::memcmp(nums, lastNum, sizeof(nums))) {
            if (pixel)
                dc->PSSetConstantBuffers1(0, kBatchCbs, out, firsts, nums);
            else
                dc->VSSetConstantBuffers1(0, kBatchCbs, out, firsts, nums);
            std::memcpy(lastOut, out, sizeof(out));
            std::memcpy(lastFirst, firsts, sizeof(firsts));
            std::memcpy(lastNum, nums, sizeof(nums));
        }
    };
    rec.laps.lap(rtw.recState);  // (the input assembly's and the shaders' reads with it)
    stage_cbs(false, cbVs, vsFirst, vsNum);
    stage_cbs(true, cbPs, psFirst, psNum);
    rec.laps.lap(rtw.recCbs);
    // Inputs: the game's resources noted (a write to one executes the list first) only where a slot changed.
    const auto stage_srvs = [&](bool pixel) {
        ID3D11ShaderResourceView* srvs[kBatchSrvs] = {};
        if (pixel)
            c->PSGetShaderResources(0, kBatchSrvs, srvs);
        else
            c->VSGetShaderResources(0, kBatchSrvs, srvs);
        if (pixel && psSrvs) {
            for (int i = 0; i < kSrvSlots; ++i) {  // twins in place of the game's
                if (srvs[i])
                    srvs[i]->Release();
                srvs[i] = psSrvs[i];
                if (srvs[i])
                    srvs[i]->AddRef();
            }
            // and past them (2026-11-27: the glass's HZB and last frame's colour sit at t24+ in its larger shaders: the
            // focus views read the EYE's through their own scale, the band flickering in the focus box)
            if (!roomPhase && highSrvTwins)
                for (int i = kSrvSlots; i < kBatchSrvs; ++i)
                    if (srvs[i])
                        if (ID3D11ShaderResourceView* t = twin_srv(srvs[i])) {
                            srvs[i]->Release();
                            srvs[i] = t;
                            t->AddRef();
                            ++highSrvSwaps;
                        }
        }
        ID3D11ShaderResourceView** last = pixel ? L.psSrvs : L.vsSrvs;
        if (first || std::memcmp(srvs, last, sizeof(srvs))) {
            if (pixel)
                dc->PSSetShaderResources(0, kBatchSrvs, srvs);
            else
                dc->VSSetShaderResources(0, kBatchSrvs, srvs);
            for (int i = 0; i < kBatchSrvs; ++i)
                if (srvs[i] && (first || srvs[i] != last[i])) {
                    if (batch.lean) {  // acc_rt_record_lean: the view's resource from the cache
                        ++rtw.recCached;
                        batch_ref(srv_resource_cached(srvs[i]));
                        continue;
                    }
                    ComPtr<ID3D11Resource> r;
                    srvs[i]->GetResource(&r);
                    batch_ref(r.Get());
                }
            std::memcpy(last, srvs, sizeof(srvs));
        }
        for (ID3D11ShaderResourceView* v : srvs)
            if (v)
                v->Release();
    };
    stage_srvs(false);
    stage_srvs(true);
    rec.laps.lap(rtw.recSrvs);
    const auto stage_samplers = [&](bool pixel) {
        ID3D11SamplerState* samplers[kBatchSamplers] = {};
        if (pixel)
            c->PSGetSamplers(0, kBatchSamplers, samplers);
        else
            c->VSGetSamplers(0, kBatchSamplers, samplers);
        ID3D11SamplerState** last = pixel ? L.psSamplers : L.vsSamplers;
        if (first || std::memcmp(samplers, last, sizeof(samplers))) {
            if (pixel)
                dc->PSSetSamplers(0, kBatchSamplers, samplers);
            else
                dc->VSSetSamplers(0, kBatchSamplers, samplers);
            std::memcpy(last, samplers, sizeof(samplers));
        }
        for (ID3D11SamplerState* s : samplers)
            if (s)
                s->Release();
    };
    stage_samplers(false);
    stage_samplers(true);
    rec.laps.lap(rtw.recSamplers);
    // Rasterizer, output merger: the game's states, our targets and rectangle (the last two once per list).
    {
        ComPtr<ID3D11RasterizerState> rs;
        c->RSGetState(&rs);
        ComPtr<ID3D11DepthStencilState> gameDss;
        UINT gameRef = 0;
        c->OMGetDepthStencilState(&gameDss, &gameRef);
        if (mvrActive)
            rs = depth_writes(gameDss.Get()) ? receding_raster(rs.Get()) : tolerant_raster(rs.Get());
        if (first || rs.Get() != L.rs) {
            dc->RSSetState(rs.Get());
            L.rs = rs.Get();
        }
        ComPtr<ID3D11BlendState> blend;
        FLOAT factor[4] = {};
        UINT mask = 0;
        c->OMGetBlendState(&blend, factor, &mask);
        if (first || blend.Get() != L.blend || std::memcmp(factor, L.factor, sizeof(factor)) || mask != L.mask) {
            dc->OMSetBlendState(blend.Get(), factor, mask);
            L.blend = blend.Get();
            std::memcpy(L.factor, factor, sizeof(factor));
            L.mask = mask;
        }
        ComPtr<ID3D11DepthStencilState> dss;
        UINT ref = 0;
        if (batch.lean) {  // acc_rt_record_lean: the state read above (one read)
            dss = gameDss;
            ref = gameRef;
        } else {
            c->OMGetDepthStencilState(&dss, &ref);
        }
        if (mvrActive)
            dss = tolerant_depth(dss.Get());
        if (first || dss.Get() != L.dss || ref != L.ref) {
            dc->OMSetDepthStencilState(dss.Get(), ref);
            L.dss = dss.Get();
            L.ref = ref;
        }
    }
    if (first || std::memcmp(&vp, &L.vp, sizeof(vp)) || std::memcmp(&sc, &L.sc, sizeof(sc))) {
        dc->RSSetViewports(1, &vp);
        dc->RSSetScissorRects(1, &sc);
        L.vp = vp;
        L.sc = sc;
    }
    if (first)  // the twins of the list's one set of game targets
        dc->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvTwin, dsvTwin);
    if (call.entry == hooks::kDrawIndexedInstanced)
        dc->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
    else
        dc->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
    ++batch.draws;
    ++rtw.recDraws;
    if (batch.lean)
        phase_use(4);
    ++windowBatched;
    ++noteBatched;
    ++totals.batchedDraws;
    return true;
}

// The game sets its targets: a pass ends when they differ from the batched draws'.
void on_targets(ID3D11DeviceContext*, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (periphery_dlaa_in_eval()) {
        boundMirror.valid = false;  // (NGX's targets: read back until the game binds its own)
        return;  // NGX's own calls inside ACC's DLSS
    }
    std::lock_guard guard(mutex);
    if (rtBoundMirror) {
        BoundTargets& m = boundMirror;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            m.rtv[i] = rtvs && i < count ? rtvs[i] : nullptr;
        if (m.dsv != dsv || !m.valid) {
            ComPtr<ID3D11Resource> hold;
            m.dsvTex = texture_of(dsv, hold);  // (alive while the view is: the bound view holds it)
        }
        m.dsv = dsv;
        m.valid = true;
    }
    sticky_flush(kStickyTargets);
    state_put_back(kSoTargets);
    if (room_census_now())
        room_census_bound(count, rtvs, dsv);
    end_game_piece(context1.Get());
    gbRtCount = 0;
    for (UINT i = 0; rtvs && i < count; ++i)
        gbRtCount += rtvs[i] ? 1 : 0;
    gbDsv = dsv != nullptr;
    ++gbTargetsSerial;
    if (fixationOn && dsv && gbRtCount >= 3) {  // the base pass: the scene depth
        ComPtr<ID3D11Resource> r;
        dsv->GetResource(&r);
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)) && t.Get() != fixationDepth.Get())
            fixationDepth = t;
    }
    if (!batch.draws)
        return;
    bool same = dsv == batch.dsv;
    for (UINT i = 0; same && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        same = (rtvs && i < count ? rtvs[i] : nullptr) == batch.rtvs[i];
    if (!same)
        flush_batch(0);
}

void on_map_before(ID3D11DeviceContext*, ID3D11Resource* r, UINT, D3D11_MAP) {
    std::lock_guard guard(mutex);
    if (batch_reads(r))
        flush_batch(1);
}

CutSaved cutSaved;

unsigned cutLogged = 0;

// The cut's viewport for a game viewport of eye `e` at `level` (or the two-eye pair's when e < 0).
// Whether the call about to be cut binds last frame's DLSS output (the two latest evaluations' outputs: before this
// frame's DLSS, the last frame's), and in which slots.
void note_last_output(ID3D11DeviceContext* context, bool compute) {
    PeripheryDlaaEval two[2];
    periphery_dlaa_last_two(two);
    ID3D11ShaderResourceView* srvs[32] = {};
    if (compute)
        context->CSGetShaderResources(0, 32, srvs);
    else
        context->PSGetShaderResources(0, 32, srvs);
    cutReadsLastOutput = false;
    cutOutputSlots.clear();
    for (int i = 0; i < 32; ++i)
        if (srvs[i]) {
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            if (r.Get() && (r.Get() == two[0].output || r.Get() == two[1].output)) {
                cutReadsLastOutput = true;
                cutOutputSlots += " t" + std::to_string(i);
            }
            srvs[i]->Release();
        }
}

D3D11_VIEWPORT cut_viewport(const D3D11_VIEWPORT& game, int e, int level) {
    D3D11_VIEWPORT v = game;
    if (e < 0) {
        v.TopLeftX = 0;
        v.TopLeftY = 0;
        v.Width = static_cast<float>(halved(2 * cutW + cutGap, level));
        v.Height = static_cast<float>(halved(cutH, level));
        return v;
    }
    v.TopLeftX = static_cast<float>(halved(e == 0 ? 0 : cutW + cutGap, level));
    v.TopLeftY = 0;
    v.Width = static_cast<float>(halved(cutW, level));
    v.Height = static_cast<float>(halved(cutH, level));
    return v;
}

}  // namespace api_focus_impl

}  // namespace acc
