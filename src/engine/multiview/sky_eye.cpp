// The sky's shared ray grid against both eyes (sky_eye.h). A compute pass that writes a grid of view rays and a stereo
// sky that reads its map at each eye's own screen UV are found by structure (dxil_sky.h) on the workers. Once a frame
// a dispatch of ours copies the grid's rows (at its dispatch) and both eyes' projection rows (at a sky draw) out of
// the game's root constant buffers by address into our buffer, then into our readback buffer (never a Map of the
// game's upload memory: AMD's write-combined rule). Read kSkyLag frames later (a stamp says each copy landed), the
// grid is measured against each eye (logic_sky_eye.h) and the verdict logged once and on a change. Diagnostic only:
// the picture is the game's. (recon: ace/four-views-sky-eye)
#include "engine/multiview/sky_eye.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/census.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/logic_sky_eye.h"
#include "engine/multiview/view_records.h"
#include "engine/dxil_rewrite.h"
#include "engine/dxil_sky.h"

#include <d3dcompiler.h>

#include <cmath>
#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<uint32_t> skyGridsN{0}, skyDrawsN{0};

namespace {

struct GridPipe {
    uint64_t hash = 0;
    dxil::RayGridShape shape;
    uint32_t threads[3] = {};
};
struct DrawPipe {
    std::pair<uint64_t, uint64_t> hash{};
    dxil::EyeUvShape uv;
};
SRWLOCK skyLock = SRWLOCK_INIT;
std::unordered_map<const void*, std::shared_ptr<const GridPipe>> grids;
std::unordered_map<const void*, std::shared_ptr<const DrawPipe>> draws;

template <class T>
std::shared_ptr<const T> find_in(const std::unordered_map<const void*, std::shared_ptr<const T>>& m, const void* p) {
    AcquireSRWLockShared(&skyLock);
    std::shared_ptr<const T> found;
    if (const auto it = m.find(p); it != m.end()) found = it->second;
    ReleaseSRWLockShared(&skyLock);
    return found;
}

// Our copy: up to 16 rows of the root CBV at b0 by their indices, then a stamp, at a byte offset of our buffer.
constexpr char kSkyCopyCs[] = R"(
cbuffer G : register(b0) { float4 rows[4096]; };
cbuffer I : register(b1) { uint4 idx[4]; uint4 info; };
RWByteAddressBuffer o : register(u0);
[numthreads(16, 1, 1)] void main(uint i : SV_GroupThreadID) {
    if (i < info.y) o.Store4(info.x + i * 16, asuint(rows[idx[i >> 2][i & 3]]));
    if (i == 15) o.Store4(info.x + info.y * 16, uint4(info.z, info.w, 0x45594b53u, 0));
}
)";
constexpr uint32_t kSkyConstants = 20;  // idx[4], info
constexpr uint32_t kSkySlots = 8, kSkySlotBytes = 512, kSkyLag = 3;
constexpr uint32_t kGridAt = 0, kGridRows = 3, kEyeAt = 64, kEyeRows = 14;
constexpr uint32_t kStampMagic = 0x45594b53u;
// Frames in a row with a sky drawn and no grid read before the line says so (the grid assumed the left eye's).
constexpr uint32_t kNoGridFrames = 60;

struct Slot {
    uint64_t gridFrame = 0, eyeFrame = 0;  // the frame (+1) each copy was recorded for; 0: none
    uint32_t w = 0, h = 0, groups[2] = {}, threads[2] = {};
    uint64_t cs = 0;
    std::pair<uint64_t, uint64_t> draw{};
    dxil::RayGridShape grid;
    dxil::EyeUvShape uv;
    uint32_t gridDispatches = 0, gridDistinct = 0;  // ... in that frame, so far
};
struct Cap {
    std::mutex setupLock;
    ID3D12Device* device = nullptr;
    bool tried = false;
    std::atomic<bool> ready{false};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> buffer, readback;
    const uint8_t* mapped = nullptr;
    std::mutex lock;  // what follows
    Slot slot[kSkySlots];
    uint64_t eyeOf[kSkySlots] = {};  // (slots_in_frame_order's view: the eye copies' frames)
    D3D12_GPU_VIRTUAL_ADDRESS gridVa[4] = {};
    uint64_t countFrame = 0;
    uint32_t noGrid = 0;
    std::string said;  // the last verdict line's key
};
Cap cap;

bool cap_setup() {
    if (cap.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(cap.setupLock);
    if (cap.device != device.Get()) {  // (a new session's device: everything made again)
        if (cap.readback && cap.mapped) cap.readback->Unmap(0, nullptr);
        cap.mapped = nullptr;
        cap.buffer.Reset(), cap.readback.Reset(), cap.root.Reset(), cap.pso.Reset();
        cap.tried = false;
        cap.device = device.Get();
    }
    if (cap.tried) return cap.ready.load();
    cap.tried = true;
    if (!device) return false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, kSkyConstants};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           uint64_t(kSkySlots) * kSkySlotBytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    void* m = nullptr;
    bool ok = SUCCEEDED(D3DCompile(kSkyCopyCs, sizeof(kSkyCopyCs) - 1, "mv12_sky", nullptr, nullptr, "main", "cs_5_0",
                                   0, 0, &code, &errors)) &&
              SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
              SUCCEEDED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&cap.root)));
    if (ok) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = cap.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&cap.pso))) &&
             SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&cap.buffer)));
    }
    if (ok) {
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&cap.readback))) &&
             SUCCEEDED(cap.readback->Map(0, nullptr, &m));
    }
    if (!ok) {
        log_line("d3d12 multiview: sky eye: our rows' copy not made (shader, root signature or buffers): not measured");
        return false;
    }
    cap.mapped = static_cast<const uint8_t*>(m);
    cap.ready.store(true, std::memory_order_release);
    return true;
}

// A reason the rows weren't read, said once each (a few kinds).
void not_read(const char* what, const char* why) {
    static std::mutex lock;
    static std::vector<std::string> seen;
    std::lock_guard<std::mutex> l(lock);
    const std::string key = std::string(what) + why;
    for (const std::string& s : seen)
        if (s == key) return;
    if (seen.size() >= 16) return;
    seen.push_back(key);
    logf("d3d12 multiview: sky eye: %s not read here: %s", what, why);
}

// Where list `l` can take our dispatch and copy, and the root CBV of (space, reg) bound now (0: none, `why` set).
D3D12_GPU_VIRTUAL_ADDRESS root_cbv(List* l, const ListState& s, bool compute, uint32_t space, uint32_t reg,
                                   const char*& why) {
    why = nullptr;
    if (s.renderPass) return why = "inside a render pass", 0;
    const D3D12_COMMAND_LIST_TYPE t = l->GetType();
    if (t != D3D12_COMMAND_LIST_TYPE_DIRECT && t != D3D12_COMMAND_LIST_TYPE_COMPUTE)
        return why = "on a list that takes no dispatch", 0;
    const std::shared_ptr<const RootShape> shape = shape_of(compute ? s.computeRoot : s.gfxRoot);
    if (!shape) return why = "its root signature wasn't read", 0;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& p = shape->params[i];
        if (!p.rootCbv || p.cbvReg != reg || p.cbvSpace != space) continue;
        const D3D12_GPU_VIRTUAL_ADDRESS va = compute ? (s.computeKind[i] == 3 ? s.computeVa[i] : 0) : s.gfxCbv[i];
        if (!va) why = "its constant buffer isn't bound yet";
        return va;
    }
    return why = "its constant buffer isn't a root CBV (a table)", 0;
}

// Our copy of `n` rows of the buffer at `va` into the slot's bytes at `at`, stamped with frame `f`; the list's
// compute state (and the pipeline) put back.
void copy_rows(List* l, ListState& s, D3D12_GPU_VIRTUAL_ADDRESS va, const int* rows, uint32_t n, uint32_t slot,
               uint32_t at, uint64_t f) {
    uint32_t k[kSkyConstants] = {};
    for (uint32_t i = 0; i < n && i < 16; ++i) k[i] = static_cast<uint32_t>(rows[i] >= 0 ? rows[i] : 0);
    k[16] = slot * kSkySlotBytes + at, k[17] = n, k[18] = static_cast<uint32_t>(f),
    k[19] = static_cast<uint32_t>(f >> 32);
    if (s.grp.draws) group_flush(l, s, kGrpOurs);
    Own own;
    l->SetPipelineState(cap.pso.Get());
    l->SetComputeRootSignature(cap.root.Get());
    l->SetComputeRootConstantBufferView(0, va);
    l->SetComputeRoot32BitConstants(1, kSkyConstants, k, 0);
    l->SetComputeRootUnorderedAccessView(2, cap.buffer->GetGPUVirtualAddress());
    l->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {cap.buffer.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    l->CopyBufferRegion(cap.readback.Get(), uint64_t(slot) * kSkySlotBytes, cap.buffer.Get(),
                        uint64_t(slot) * kSkySlotBytes, kSkySlotBytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    l->ResourceBarrier(1, &b);
    restore_compute(l, s);
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
}

bool stamped(const uint8_t* p, uint64_t f) {
    uint32_t st[4];
    std::memcpy(st, p, sizeof(st));
    return (uint64_t(st[1]) << 32 | st[0]) == f && st[2] == kStampMagic;
}

}  // namespace

void sky_grid_forget(const void* pso) {
    AcquireSRWLockExclusive(&skyLock);
    if (grids.erase(pso)) skyGridsN.store(static_cast<uint32_t>(grids.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

void sky_grid_check(const void* pso, uint64_t hash, const std::vector<uint8_t>& code,
                    const std::function<const std::string&()>& ir) {
    static std::mutex seenLock;
    static std::unordered_map<uint64_t, std::shared_ptr<const GridPipe>> seen;  // (by shader: one reading each)
    std::shared_ptr<const GridPipe> p;
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(seenLock);
        if (const auto it = seen.find(hash); it != seen.end()) p = it->second, known = true;
    }
    if (!known) {
        const std::string& text = ir();
        dxil::RayGridShape shape;
        if (text.find("@dx.op.threadId.i32") != std::string::npos && text.find("@dx.op.dot3.f32") != std::string::npos)
            shape = dxil::ray_grid_shape(text);
        if (shape.found) {
            auto made = std::make_shared<GridPipe>();
            made->hash = hash;
            made->shape = shape;
            psv_numthreads(code.data(), code.size(), made->threads);
            p = made;
            logf(
                "d3d12 multiview: sky eye: compute shader %016llx (%ux%ux%u threads) writes a grid of view rays by "
                "structure (origin + id.x dx + id.y dy, normalized: cb space%u b%u rows %d, %d, %d)",
                static_cast<unsigned long long>(hash), made->threads[0], made->threads[1], made->threads[2],
                shape.cbSpace, shape.cbReg, shape.originRow, shape.dxRow, shape.dyRow);
        }
        std::lock_guard<std::mutex> lock(seenLock);
        seen[hash] = p;
    }
    if (!p) return;
    AcquireSRWLockExclusive(&skyLock);
    grids[pso] = p;
    skyGridsN.store(static_cast<uint32_t>(grids.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

void sky_draw_check(ID3D12PipelineState* pso, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps) {
    AcquireSRWLockExclusive(&skyLock);  // (a pipeline made again at an old address isn't the old one)
    if (draws.erase(pso)) skyDrawsN.store(static_cast<uint32_t>(draws.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
    if (vs.empty() || ps.empty()) return;
    const std::string vsIr = dxil::disassemble(vs.data(), vs.size());
    if (vsIr.empty()) return;
    dxil::EyeUvShape uv = dxil::eye_uv_shape(vsIr);
    if (!uv.found) return;
    const std::string psIr = dxil::disassemble(ps.data(), ps.size());
    const dxil::EyeUvSamples reads = psIr.empty() ? dxil::EyeUvSamples{} : dxil::eye_uv_reads(psIr, uv);
    if (reads.lines.empty()) return;
    auto d = std::make_shared<DrawPipe>();
    d->hash = pso_hashes(pso);
    d->uv = std::move(uv);
    static std::atomic<int> lines{0};
    const dxil::EyeUvShape& u = d->uv;
    if (lines.fetch_add(1) < 16)
        logf(
            "d3d12 multiview: sky eye: pipeline %p (vs %016llx ps %016llx) samples a map at its eye's screen UV (%s at "
            "register %d.%d, %zu sample(s), %d other use(s)); its eyes project with cb space%u b%u rows: left view %d "
            "%d %d %d proj %d %d %d, right view %d %d %d %d proj %d %d %d (%s)",
            static_cast<void*>(pso), static_cast<unsigned long long>(d->hash.first),
            static_cast<unsigned long long>(d->hash.second), u.name.c_str(), u.row, u.col, reads.lines.size(),
            reads.otherUses, u.cbSpace, u.cbReg, u.view[0][0], u.view[0][1], u.view[0][2], u.view[0][3], u.proj[0][0],
            u.proj[0][1], u.proj[0][2], u.view[1][0], u.view[1][1], u.view[1][2], u.view[1][3], u.proj[1][0],
            u.proj[1][1], u.proj[1][2], u.eyeOrder.c_str());
    AcquireSRWLockExclusive(&skyLock);
    draws[pso] = std::move(d);
    skyDrawsN.store(static_cast<uint32_t>(draws.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

void sky_grid_dispatch(List* l, ListState& s, UINT x, UINT y) {
    const std::shared_ptr<const GridPipe> g = find_in(grids, s.gamePso);
    if (!g) return;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    const uint32_t slot = static_cast<uint32_t>(f % kSkySlots);
    const char* why = nullptr;
    const D3D12_GPU_VIRTUAL_ADDRESS va = root_cbv(l, s, true, g->shape.cbSpace, g->shape.cbReg, why);
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        Slot& sl = cap.slot[slot];
        if (cap.countFrame != f) {  // (this frame's dispatches of a grid's writer: how many, with how many buffers)
            cap.countFrame = f;
            std::fill(std::begin(cap.gridVa), std::end(cap.gridVa), 0);
            if (sl.gridFrame != f) sl.gridDispatches = sl.gridDistinct = 0;
        }
        if (sl.gridFrame != f && sl.eyeFrame != f) sl = Slot{};
        ++sl.gridDispatches;
        bool distinct = va != 0;
        for (const D3D12_GPU_VIRTUAL_ADDRESS v : cap.gridVa) distinct = distinct && v != va;
        if (distinct) {
            ++sl.gridDistinct;
            for (D3D12_GPU_VIRTUAL_ADDRESS& v : cap.gridVa)
                if (!v) {
                    v = va;
                    break;
                }
        }
        first = va && sl.gridFrame != f;
        if (first) {
            sl.gridFrame = f;
            const PassEntry tables = scan_tables(s.computeRoot, s.computeTables);
            sl.w = tables.otherUavW, sl.h = tables.otherUavH;
            sl.groups[0] = x, sl.groups[1] = y;
            sl.threads[0] = g->threads[0], sl.threads[1] = g->threads[1];
            sl.cs = g->hash;
            sl.grid = g->shape;
        }
    }
    if (!va) return not_read("a ray grid's constants", why);
    if (!first || !cap_setup()) return;
    const int rows[kGridRows] = {g->shape.originRow, g->shape.dxRow, g->shape.dyRow};
    copy_rows(l, s, va, rows, kGridRows, slot, kGridAt, f);
}

void sky_eye_draw(List* l, ListState& s) {
    const std::shared_ptr<const DrawPipe> d = find_in(draws, s.gamePso);
    if (!d) return;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    const uint32_t slot = static_cast<uint32_t>(f % kSkySlots);
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        if (cap.slot[slot].eyeFrame == f) return;
    }
    const char* why = nullptr;
    const D3D12_GPU_VIRTUAL_ADDRESS va = root_cbv(l, s, false, d->uv.cbSpace, d->uv.cbReg, why);
    if (!va) return not_read("the sky's eye rows", why);
    if (!cap_setup()) return;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        Slot& sl = cap.slot[slot];
        if (sl.eyeFrame == f) return;
        if (sl.gridFrame != f) sl = Slot{};
        sl.eyeFrame = f;
        sl.draw = d->hash;
        sl.uv = d->uv;
        cap.eyeOf[slot] = f;
    }
    int rows[kEyeRows];
    for (int e = 0; e < 2; ++e) {
        for (int k = 0; k < 4; ++k) rows[e * 7 + k] = d->uv.view[e][k];
        for (int c = 0; c < 3; ++c) rows[e * 7 + 4 + c] = d->uv.proj[e][c];
    }
    copy_rows(l, s, va, rows, kEyeRows, slot, kEyeAt, f);
}

namespace {

// The eye's projection from its copied rows: view value k = its row's x, y, z; projection rows' four components.
SkyEyeProjection eye_of(const uint8_t* p, const dxil::EyeUvShape& uv, int e) {
    SkyEyeProjection out;
    for (int k = 0; k < 4; ++k) {
        float r[4];
        std::memcpy(r, p + (e * 7 + k) * 16, sizeof(r));
        for (int c = 0; c < 3; ++c) out.view[k][c] = uv.view[e][k] >= 0 ? r[c] : 0.0;
    }
    for (int c = 0; c < 3; ++c) {
        float r[4];
        std::memcpy(r, p + (e * 7 + 4 + c) * 16, sizeof(r));
        for (int k = 0; k < 4; ++k) out.proj[c][k] = r[k];
    }
    return out;
}

void say_verdict(const Slot& sl, bool gridRead, const SkyGrid& grid, const SkyEyeProjection (&eyes)[2]) {
    char line[1024];
    if (!gridRead) {
        if (++cap.noGrid < kNoGridFrames) return;
        // (no grid read: its map assumed the left eye's frustum; the eyes' edges said)
        SkyEdges e;
        SkyGrid own;  // (the left eye's own frustum as a grid, for the edges only)
        own.w = own.h = 2;
        SkyMat3 inv;
        if (sky_inverse(sky_eye_matrix(eyes[0]), inv)) {
            const SkyMat3 m = sky_multiply(inv, sky_uv_to_clip());
            for (int c = 0; c < 3; ++c) {
                own.origin[c] = m[c][0] * 0.25 + m[c][1] * 0.25 + m[c][2];
                own.dx[c] = m[c][0] * 0.5, own.dy[c] = m[c][1] * 0.5;
            }
            e = sky_edges(own, eyes);
        }
        std::snprintf(line, sizeof(line),
                      "d3d12 multiview: sky eye: no ray grid's constants read with the sky drawn (%u frames; %s): its "
                      "map taken as the left eye's (eye 0's projection); edges in the left eye's view (degrees, left "
                      "right top bottom): left eye %.2f %.2f %.2f %.2f, right eye %.2f %.2f %.2f %.2f",
                      cap.noGrid,
                      skyGridsN.load() ? "its writer known, its dispatch or buffer not read"
                                       : "no compute shader writes one by structure",
                      e.eye[0][0], e.eye[0][1], e.eye[0][2], e.eye[0][3], e.eye[1][0], e.eye[1][1], e.eye[1][2],
                      e.eye[1][3]);
    } else {
        cap.noGrid = 0;
        const SkyRemap r[2] = {sky_remap(grid, eyes[0]), sky_remap(grid, eyes[1])};
        const SkyEdges e = sky_edges(grid, eyes);
        const char* verdict =
            sl.gridDistinct > 1 ? "more than one grid a frame: which one the sky reads isn't known" : sky_verdict(r, e);
        std::snprintf(line, sizeof(line),
                      "d3d12 multiview: sky eye: grid: %u dispatch(es) a frame with %u buffer(s) (cs %016llx, %ux%u "
                      "groups of %ux%u, map %ux%u, cb space%u b%u rows %d/%d/%d); edges in the left eye's view "
                      "(degrees, left right top bottom): grid %.2f %.2f %.2f %.2f, left eye %.2f %.2f %.2f %.2f, right "
                      "eye %.2f %.2f %.2f %.2f; each eye's read off by left %.2f right %.2f map texels, past the "
                      "grid's outer texel centres "
                      "left %.1f%% right %.1f%%%s%s: %s",
                      sl.gridDispatches, sl.gridDistinct, static_cast<unsigned long long>(sl.cs), sl.groups[0],
                      sl.groups[1], sl.threads[0], sl.threads[1], sl.w, sl.h, sl.grid.cbSpace, sl.grid.cbReg,
                      sl.grid.originRow, sl.grid.dxRow, sl.grid.dyRow, e.grid[0], e.grid[1], e.grid[2], e.grid[3],
                      e.eye[0][0], e.eye[0][1], e.eye[0][2], e.eye[0][3], e.eye[1][0], e.eye[1][1], e.eye[1][2],
                      e.eye[1][3], r[0].shiftTexels, r[1].shiftTexels, r[0].clampedPercent, r[1].clampedPercent,
                      r[0].ok ? "" : (" (left: " + r[0].why + ")").c_str(),
                      r[1].ok ? "" : (" (right: " + r[1].why + ")").c_str(), verdict);
    }
    // (said once, and again when it changes: the line less its frame counts, the angles to a tenth of a degree)
    std::string key = line;
    if (const size_t at = key.find(" frames; "); !gridRead && at != std::string::npos)
        key.erase(0, at);  // (the frame count grows)
    if (key == cap.said) return;
    cap.said = key;
    log_line(line);
}

}  // namespace

void sky_eye_frame() {
    if (!cap.ready.load(std::memory_order_acquire) || !cap.mapped) return;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    std::lock_guard<std::mutex> lock(cap.lock);
    for (const uint32_t slot : slots_in_frame_order(cap.eyeOf, now, kSkyLag)) {
        Slot& sl = cap.slot[slot];
        const uint64_t f = cap.eyeOf[slot];
        cap.eyeOf[slot] = 0;
        const uint8_t* p = cap.mapped + uint64_t(slot) * kSkySlotBytes;
        if (sl.eyeFrame != f || !stamped(p + kEyeAt + kEyeRows * 16, f)) continue;
        const SkyEyeProjection eyes[2] = {eye_of(p + kEyeAt, sl.uv, 0), eye_of(p + kEyeAt, sl.uv, 1)};
        SkyGrid grid;
        const bool gridRead = sl.gridFrame == f && stamped(p + kGridAt + kGridRows * 16, f) && sl.w && sl.h;
        if (gridRead) {
            float r[3][4];
            std::memcpy(r, p + kGridAt, sizeof(r));
            for (int c = 0; c < 3; ++c) grid.origin[c] = r[0][c], grid.dx[c] = r[1][c], grid.dy[c] = r[2][c];
            grid.w = sl.w, grid.h = sl.h;
        }
        say_verdict(sl, gridRead, grid, eyes);
    }
}

}  // namespace impl
}  // namespace simqvfr::mv12
