// The focus views' AA: the eye's projection jitter read from the stereo vertex shader's projections.
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/framegen_live.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/display_tail.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- focus_aa's jitter: the eye's projection jitter from the stereo vertex shader's two projections ----
//
// dxil::projection_pair finds, per vertex shader, the rows of the projection SV_Position is drawn with, of one the
// shader doesn't draw with (the game's unjittered position for its vectors), and of its view, each by eye (traced from
// SV_InstanceID & 1). Once a frame, at a stereo draw on a direct list outside a render pass whose pipeline has such a
// pair and binds that constant buffer as a root CBV, a dispatch of ours copies those rows out of the game's buffer by
// its GPU address into ours, then into our readback buffer (never a Map of the game's upload memory: AMD's
// write-combined rule). Read in frame order kProjLag frames later (the stamp says it was written), the jitter carried
// to the frame the list's draws were recorded in by the sequence's period; a jump of the view marks a cut.
// Only for a mod that asked for it (SqvfrD3D12MultiViewStart::focusAa, SQVFR_FOCUS_AA_AUTO) with the player's key.

uint64_t vs_hash(const std::vector<uint8_t>& b) {
    uint64_t h = 1469598103934665603ull;
    for (uint8_t c : b) h = (h ^ c) * 1099511628211ull;
    return h;
}

std::shared_ptr<const dxil::ProjectionPair> projection_of(const std::vector<uint8_t>& vs) {
    const uint64_t key = vs_hash(vs);
    {
        std::lock_guard<std::mutex> lock(projLock);
        if (const auto it = projOfVs.find(key); it != projOfVs.end()) return it->second;
    }
    auto p = std::make_shared<dxil::ProjectionPair>(dxil::projection_pair(dxil::disassemble(vs.data(), vs.size())));
    std::lock_guard<std::mutex> lock(projLock);
    const auto [it, made] = projOfVs.emplace(key, p);
    if (made && projOfVs.size() <= 64) {
        if (p->found)
            logf(
                "d3d12 multiview: focus aa: vertex shader %016llx: projections found: SV_Position's rows %d,%d,%d "
                "(left) %d,%d,%d (right) and %s's %d,%d,%d / %d,%d,%d (x, y, w), view rows %d / %d, in cb space %u "
                "register %u; eyes %s (%d output(s) matched)",
                static_cast<unsigned long long>(key), p->rows[0][0][0], p->rows[0][0][1], p->rows[0][0][2],
                p->rows[1][0][0], p->rows[1][0][1], p->rows[1][0][2], p->otherName.c_str(), p->rows[0][1][0],
                p->rows[0][1][1], p->rows[0][1][2], p->rows[1][1][0], p->rows[1][1][1], p->rows[1][1][2],
                p->viewRows[0], p->viewRows[1], p->space, p->reg, p->eyeOrder.c_str(), p->candidates);
        else
            logf("d3d12 multiview: focus aa: vertex shader %016llx: no projection pair: %s",
                 static_cast<unsigned long long>(key), p->why.c_str());
    }
    return it->second;
}

std::shared_ptr<const dxil::ProjectionPair> proj_of_pipeline(ID3D12PipelineState* p) {
    if (!p) return nullptr;
    AcquireSRWLockShared(&twinLock);
    const auto it = twins.find(p);
    std::shared_ptr<const dxil::ProjectionPair> r = it != twins.end() ? it->second->proj : nullptr;
    ReleaseSRWLockShared(&twinLock);
    return r;
}

// 20 rows: [eye][drawn x, y, w, plain x, y, w, view 0-3] (10 an eye), then the stamp, then each eye's drawn z row (frame
// generation's depth terms; rows 21-22).
constexpr char kProjCopyCs[] = R"(
cbuffer G : register(b0) { float4 rows[4096]; };
cbuffer I : register(b1) { uint4 idx[6]; uint4 stamp; };
RWByteAddressBuffer o : register(u0);
[numthreads(32, 1, 1)] void main(uint i : SV_GroupThreadID) {
    if (i < 20) o.Store4(i * 16, asuint(rows[idx[i >> 2][i & 3]]));
    else if (i == 20) o.Store4(320, stamp);
    else if (i < 23) o.Store4(i * 16, asuint(rows[idx[5][i - 21]]));
}
)";
constexpr uint32_t kProjConstants = 28;  // idx[6] and the stamp

// The objects above are the session device's: a new device (a new session) makes them again.
void proj_reset_for(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(proj.setupLock);
    if (proj.device == d) return;
    if (proj.readback && proj.mapped) proj.readback->Unmap(0, nullptr);
    if (proj.buffer) bury(std::move(proj.buffer));
    if (proj.readback) bury(std::move(proj.readback));
    proj.mapped = nullptr;
    proj.root.Reset();
    proj.pso.Reset();
    proj.tried = false;
    proj.ready.store(false);
    proj.device = d;
    std::lock_guard<std::mutex> seq(proj.seqLock);
    std::fill(std::begin(proj.slotFrame), std::end(proj.slotFrame), 0);
    proj.seq[0].v.clear(), proj.seq[1].v.clear();
    proj.offsets.v.clear();
    for (int e = 0; e < 2; ++e) {
        proj.fgOff[e].v.clear(), proj.fgSeq[e].v.clear();
        proj.termsKnown[e] = false;
    }
    proj.fgRowsKnown = false;
    proj.lastViewFrame[0] = proj.lastViewFrame[1] = 0;
    proj.cuts.clear();
    proj.cutTaken[0] = proj.cutTaken[1] = 0;
}

bool proj_setup() {
    if (proj.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(proj.setupLock);
    if (proj.tried) return proj.ready.load();
    proj.tried = true;
    if (!device) return false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, kProjConstants};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           uint64_t(kProjSlots) * kProjBytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    void* m = nullptr;
    bool ok = SUCCEEDED(D3DCompile(kProjCopyCs, sizeof(kProjCopyCs) - 1, "mv12_proj", nullptr, nullptr, "main",
                                   "cs_5_0", 0, 0, &code, &errors)) &&
              SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
              SUCCEEDED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&proj.root)));
    if (ok) {
        pd.pRootSignature = proj.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&proj.pso))) &&
             SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&proj.buffer)));
    }
    if (ok) {
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&proj.readback))) &&
             SUCCEEDED(proj.readback->Map(0, nullptr, &m));
    }
    if (!ok) {
        logf("d3d12 multiview: focus aa: the projections' copy not made (shader, root signature or buffers): jitter 0");
        return false;
    }
    proj.mapped = static_cast<const uint8_t*>(m);
    proj.ready.store(true, std::memory_order_release);
    return true;
}

// At a stereo draw (once a frame): the projections' rows copied out of the game's constant buffer by address.
void proj_capture(List* l, ListState& s) {
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    s.projFrame = f;  // (the frame this list's draws are recorded in: the jitter focus_aa takes is this frame's)
    uint64_t last = proj.lastFrame.load(std::memory_order_relaxed);
    if (last == f) return;
    if (proj.triedFrame.exchange(f, std::memory_order_relaxed) != f) proj.tries.store(0, std::memory_order_relaxed);
    if (proj.tries.fetch_add(1, std::memory_order_relaxed) > 64) return;  // (a frame's budget of draws looked at)
    if (s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (say(kSayFocusAaPass, 2))
            logf(
                "d3d12 multiview: focus aa: a stereo draw %s: the projections not copied there (a later draw this "
                "frame, else this frame's jitter carried from the sequence)",
                s.renderPass ? "inside a render pass" : "on a list that isn't a direct one");
        return;
    }
    const std::shared_ptr<const dxil::ProjectionPair> pair = proj_of_pipeline(s.gamePso);
    if (!pair || !pair->found || !s.gfxRoot) return;
    const std::shared_ptr<const RootShape> shape = shape_of(s.gfxRoot);
    if (!shape) return;
    int index = -1;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i)
        if (shape->params[i].rootCbv && shape->params[i].cbvReg == pair->reg &&
            shape->params[i].cbvSpace == pair->space)
            index = static_cast<int>(i);
    if (index < 0 || !s.gfxCbv[index]) {
        if (say(kSayFocusAaProj, 2))
            logf(
                "d3d12 multiview: focus aa: the projections' constant buffer (space %u register %u) %s: not read "
                "(jitter 0)",
                pair->space, pair->reg, index < 0 ? "not a root CBV (a table)" : "not bound yet at this draw");
        return;
    }
    if (!proj.lastFrame.compare_exchange_strong(last, f)) return;  // (another thread took this frame)
    if (!proj_setup()) return;
    if (s.grp.draws) group_flush(l, s, kGrpOurs);
    const uint32_t slot = static_cast<uint32_t>(f % kProjSlots);
    const bool withView = pair->viewRows[0] == 4 && pair->viewRows[1] == 4;
    // Each eye's z row (frame generation's depth terms): the row between SV_Position's y and w when they are two apart.
    int zRow[2];
    for (int eye = 0; eye < 2; ++eye) zRow[eye] = fg_z_row(pair->rows[eye][0]);
    {
        std::lock_guard<std::mutex> lock(proj.seqLock);
        proj.slotFrame[slot] = f;
        proj.slotView[slot] = withView;
        proj.slotZ[slot][0] = zRow[0] >= 0, proj.slotZ[slot][1] = zRow[1] >= 0;
    }
    uint32_t k[kProjConstants] = {};
    for (int eye = 0; eye < 2; ++eye) {
        for (int which = 0; which < 2; ++which)
            for (int c = 0; c < 3; ++c) k[eye * 10 + which * 3 + c] = static_cast<uint32_t>(pair->rows[eye][which][c]);
        for (int r = 0; r < 4; ++r)
            k[eye * 10 + 6 + r] = static_cast<uint32_t>(withView ? pair->view[eye][r] : pair->rows[eye][0][0]);
        k[20 + eye] = static_cast<uint32_t>(zRow[eye] >= 0 ? zRow[eye] : pair->rows[eye][0][2]);
    }
    k[24] = static_cast<uint32_t>(f), k[25] = static_cast<uint32_t>(f >> 32), k[26] = 0x51564652u;
    Own own;
    l->SetPipelineState(proj.pso.Get());
    l->SetComputeRootSignature(proj.root.Get());
    l->SetComputeRootConstantBufferView(0, s.gfxCbv[index]);
    l->SetComputeRoot32BitConstants(1, kProjConstants, k, 0);
    l->SetComputeRootUnorderedAccessView(2, proj.buffer->GetGPUVirtualAddress() + uint64_t(slot) * kProjBytes);
    l->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {proj.buffer.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    l->CopyBufferRegion(proj.readback.Get(), uint64_t(slot) * kProjBytes, proj.buffer.Get(),
                        uint64_t(slot) * kProjBytes, kProjBytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    l->ResourceBarrier(1, &b);
    restore_compute(l, s);
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
}

// Each frame: the slots written at least kProjLag frames ago read in frame order (their stamp checked), the jitter
// derived per eye, a jump of the view noted as a cut.
void proj_read(const Geometry& g) {
    if (!proj.ready.load(std::memory_order_acquire) || !proj.mapped || !g.eyeW || !g.eyeH) return;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    std::lock_guard<std::mutex> lock(proj.seqLock);
    for (const uint32_t slot : slots_in_frame_order(proj.slotFrame, now, kProjLag)) {
        const uint64_t f = proj.slotFrame[slot];
        const uint8_t* p = proj.mapped + uint64_t(slot) * kProjBytes;
        uint32_t stamp[4];
        std::memcpy(stamp, p + kProjStampAt, 16);
        if ((uint64_t(stamp[1]) << 32 | stamp[0]) != f || stamp[2] != 0x51564652u) {
            if (f + kProjSlots <= now) proj.slotFrame[slot] = 0;  // (never written: given up)
            continue;
        }
        proj.slotFrame[slot] = 0;
        // The jitter from the drawn projections' offset terms (d3d12_multiview_logic.h OffsetJitter): x by the eye
        // pair, y less the mean over the sequence's period; both eyes are told the same.
        JitterRows rows[2];
        float off[2][2] = {};
        bool offOk = true;
        for (int eye = 0; eye < 2; ++eye) {
            for (int which = 0; which < 2; ++which)
                for (int c = 0; c < 3; ++c)
                    std::memcpy(which ? rows[eye].plain[c] : rows[eye].drawn[c], p + (eye * 10 + which * 3 + c) * 16,
                                16);
            offOk = projection_offsets(rows[eye].drawn, off[eye]) && offOk;
        }
        float px[2] = {}, xGap = 0;
        bool subPixel = false;
        if (offOk) {
            proj.offsets.add(f, off[0][0], off[1][0], (off[0][1] + off[1][1]) * 0.5f);
            float j[2];
            if (proj.offsets.ndc(f, j, &xGap)) {
                ndc_to_eye_px(j, static_cast<float>(g.eyeW), static_cast<float>(g.eyeH), px);
                subPixel = std::fabs(px[0]) <= 1.0f && std::fabs(px[1]) <= 1.0f;
                proj.why = subPixel ? "" : "the offsets' change is more than a pixel";
            } else {
                proj.why = "no period in the projections' offset terms yet";
            }
        } else {
            proj.why = "the projections' w rows hold no term";
        }
        if (offOk) {  // (frame generation's jitter in the texels its inputs were drawn at: live, the region's)
            uint32_t jw = 0, jh = 0;
            fg_jitter_size(g.eyeW, g.eyeH, g.liveW, g.liveH, framegen_takes_live_eyes(), jw, jh);
            fg_proj_read(f, rows, off, p, proj.slotZ[slot], jw, jh);
        }
        if (subPixel) {
            for (int eye = 0; eye < 2; ++eye) proj.seq[eye].add(f, px[0], px[1]);
            proj.nonZero = proj.nonZero || px[0] != 0 || px[1] != 0;
            if (say(kSayFocusAaBaseline, 1))
                logf(
                    "d3d12 multiview: focus aa: jitter from the drawn projections' offset terms: period %zu frames; x "
                    "by the eye pair (a per-eye running mean would differ by %.4f eye px: the sequence's own mean, or "
                    "fields of view that don't mirror), y less its mean over the period",
                    proj.offsets.period(), xGap * g.eyeW * 0.5f);
        } else if (offOk && proj.offsets.period()) {
            proj.seq[0].v.clear(), proj.seq[1].v.clear();
        }
        for (int eye = 0; eye < 2; ++eye) {
            const JitterRows& r = rows[eye];
            bool cut = false;
            if (proj.slotView[slot]) {
                float view[4][4];
                std::memcpy(view, p + (eye * 10 + 6) * 16, sizeof(view));
                cut =
                    proj.lastViewFrame[eye] && proj.lastViewFrame[eye] + 1 == f && view_jump(proj.lastView[eye], view);
                std::memcpy(proj.lastView[eye], view, sizeof(view));
                proj.lastViewFrame[eye] = f;
                if (cut) {
                    if (proj.cuts.empty() || proj.cuts.back() != f) proj.cuts.push_back(f);
                    while (proj.cuts.size() > 16) proj.cuts.pop_front();
                    if (say(kSayFocusAaCut, 8))
                        logf("d3d12 multiview: focus aa: the view jumped in frame %llu (eye %d): a cut, history reset",
                             static_cast<unsigned long long>(f - 1), eye);
                }
            }
            if (opts.focusAaJitterLog && proj.logged < 600) {
                ++proj.logged;
                logf(
                    "d3d12 multiview: focus aa: jitter frame %llu eye %d: drawn x %g %g %g %g y %g %g %g %g w %g %g %g "
                    "%g; plain x %g %g %g %g y %g %g %g %g w %g %g %g %g -> %.4f, %.4f px (from the offsets; x pair "
                    "less "
                    "running mean %.4f px)%s%s",
                    static_cast<unsigned long long>(f - 1), eye, r.drawn[0][0], r.drawn[0][1], r.drawn[0][2],
                    r.drawn[0][3], r.drawn[1][0], r.drawn[1][1], r.drawn[1][2], r.drawn[1][3], r.drawn[2][0],
                    r.drawn[2][1], r.drawn[2][2], r.drawn[2][3], r.plain[0][0], r.plain[0][1], r.plain[0][2],
                    r.plain[0][3], r.plain[1][0], r.plain[1][1], r.plain[1][2], r.plain[1][3], r.plain[2][0],
                    r.plain[2][1], r.plain[2][2], r.plain[2][3], px[0], px[1], xGap * g.eyeW * 0.5f,
                    subPixel ? "" : " (not a sub-pixel jitter: not used)", cut ? " (a cut)" : "");
            }
        }
    }
}

// The jitter (eye pixels) of `frame` (+1, as proj_capture counts) for `eye`; false (0, 0) with why. `cut`: the view
// jumped since this eye's last reset for one (read kProjLag frames late: the history goes that much after the cut).
bool proj_jitter(int eye, uint64_t frame, float (&out)[2], bool& cut, std::string& why) {
    out[0] = out[1] = 0;
    std::lock_guard<std::mutex> lock(proj.seqLock);
    cut = !proj.cuts.empty() && proj.cuts.back() > proj.cutTaken[eye] && proj.cuts.back() <= frame;
    if (cut) proj.cutTaken[eye] = proj.cuts.back();  // (once per cut and eye: the history goes once)
    if (!proj.nonZero && proj.seq[eye].v.size() >= 16) {
        why = "the drawn projections' offset terms don't change from frame to frame (no jitter drawn)";
        return false;
    }
    if (proj.seq[eye].at(frame, out)) return true;
    why = proj.seq[eye].v.empty() ? proj.why : "no period in the jitter sequence yet";
    return false;
}

// After our own work in the game's list (focus_aa's dispatches): the game's heaps, compute arguments, pipeline and
// graphics tables put back (D3D12 drops a list's tables when its heaps change).
void restore_after_ours(List* l, ListState& s) {
    Own own;
    if (s.heapN) {
        ID3D12DescriptorHeap* h[2] = {s.heaps[0], s.heaps[1]};
        l->SetDescriptorHeaps(s.heapN, h);
    }
    restore_compute(l, s);
    for (UINT i = 0; i < 64; ++i)
        if (s.gfxTables[i] && table_current(s, s.gfxTableGen[i]))
            l->SetGraphicsRootDescriptorTable(i, {s.gfxTables[i]});
    s.boundTwin = nullptr;
}

// The upscaler inputs a list copies out of room textures (colour, depth, vectors by format), and the copy of its
// output back into a room texture: focus_aa there, on each eye the output holds. True: our result went into slice 1
// of that room now (the caller marks slice 1 fresh).
int aa_input_kind(DXGI_FORMAT f) {
    switch (format_family(f)) {
        case DXGI_FORMAT_R32_TYPELESS:
            return 1;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return 2;
        default:
            break;
    }
    switch (f) {
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT:
            return 1;
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT:
            return 2;
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            return 0;
        default:
            return -1;
    }
}
std::atomic<uint64_t> aaSiteSeen[kAaSites] = {}, aaSiteDone[kAaSites] = {};
// The room texture each kind of upscaler input (colour, depth, vectors) was last copied out of (aa_note_copy), for the
// inputs taken from the rooms themselves (aa_room_pick). Identity only; checked with room_of at each use.
std::atomic<ID3D12Resource*> aaKindRoom[3] = {};
std::atomic<uint64_t> aaRanFrame[2] = {};  // the frame (+1) each eye's focus view last ran in (once a frame, any list)
std::atomic<uint64_t> aaRanMs[2] = {};     // ... and when (GetTickCount64): focus quality's gate (upscale_gate)
// Both stored as our deferred list is submitted (a list that didn't close ran nothing); recorded: the frame each eye's
// focus AA was recorded in (once a frame). The tests: our list's close failed; the control, stored as it records.
std::atomic<uint64_t> aaRecFrame[2] = {};
std::atomic<bool> aaCloseFailForTests{false}, aaRanAtRecordForTests{false};

// The room texture of an input kind (0 colour, 1 depth, 2 vectors) when no copy of the game's names one: the room the
// game last copied that kind out of, else the only single-sample room of that kind's formats (aa_input_kind). Null
// (`why`) when neither: never a guess among several.
ID3D12Resource* aa_room_pick(int kind, const char*& why) {
    if (ID3D12Resource* r = aaKindRoom[kind].load(std::memory_order_relaxed); r && room_of(r)) return why = "", r;
    ID3D12Resource* found = nullptr;
    int n = 0;
    AcquireSRWLockShared(&roomLock);
    for (const auto& [r, info] : rooms)
        if (info.samples == 1 && aa_input_kind(info.format) == kind && ++n == 1) found = r;
    ReleaseSRWLockShared(&roomLock);
    if (n == 1) return why = "", found;
    why = n ? "several room textures of that kind's formats, none named by a copy of the game's"
            : "no room texture of that kind's formats";
    return nullptr;
}

}  // namespace impl
}  // namespace simqvfr::mv12
