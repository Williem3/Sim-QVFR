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
extern SRWLOCK liveBufLock;  // (live_consts.cpp: the game's buffers as made, while live eyes are on)
std::atomic<bool> skyLog{false};
std::atomic<uint64_t> skyCopies{0};
// [experiment] ace_multiview_sky_eye_fix: as now (live), and as at launch (the measuring and the twins' rule then).
std::atomic<bool> skyFix{false};
std::atomic<int> skyFixAtLaunch{-1};  // (-1: not set yet)
std::atomic<bool> skyRemapping{false};
bool sky_eye_log_on() {
    return skyLog.load(std::memory_order_relaxed) || skyFixAtLaunch.load(std::memory_order_relaxed) == 1;
}
bool sky_eye_fix_on() {
    return skyFix.load(std::memory_order_relaxed);
}
bool sky_eye_rule_asked() {
    return skyFixAtLaunch.load(std::memory_order_relaxed) == 1;
}
bool sky_eye_remapping() {
    return skyRemapping.load(std::memory_order_relaxed);
}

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
// Up to kGridCopies dispatches of a grid's writer a frame count copied (a shader may also draw other maps: a
// paraboloid by a switch row), each its 3 rows and its switch row, then a stamp.
constexpr uint32_t kGridCopies = 3, kGridRows = 4, kGridCopyBytes = (kGridRows + 1) * 16;
constexpr uint32_t kEyeAt = 256, kEyeRows = 14;
static_assert(kGridCopies * kGridCopyBytes <= kEyeAt && kEyeAt + (kEyeRows + 1) * 16 <= kSkySlotBytes, "a slot");
constexpr uint32_t kStampMagic = 0x45594b53u;
// Frames in a row with a sky drawn and no grid read before the line says so (the grid assumed the left eye's).
constexpr uint32_t kNoGridFrames = 60;

struct GridCopy {
    uint32_t w = 0, h = 0, groups[2] = {};  // (w, h 0: its map not in a table we follow)
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
};
struct Slot {
    uint64_t gridFrame = 0, eyeFrame = 0;  // the frame (+1) each copy was recorded for; 0: none
    uint32_t threads[2] = {};
    uint64_t cs = 0;
    std::pair<uint64_t, uint64_t> draw{};
    dxil::RayGridShape grid;
    dxil::EyeUvShape uv;
    GridCopy copies[kGridCopies];
    uint32_t gridDispatches = 0, gridCopied = 0;  // ... in that frame count, so far
    // (as measured) the copy taken, and how many of them were rays (the switch row says)
    uint32_t w = 0, h = 0, groups[2] = {}, rayGrids = 0;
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
    uint32_t noGrid = 0;
    float h[2][8] = {};  // the rows the twins read (sky_eye_rows): each eye's remap, [0] 0 the game's read
    std::string rowsSaid;
    SkyLine line;   // the line's numbers over the last measurements, and as last said
    Slot gridSlot;  // the last grid measured (its dispatch's counts, sizes and rows)
};
Cap cap;

// Our objects are the session device's: another device (a new session) or the session's end lets them go, with
// the pipelines found (their addresses are the old device's).
void drop_objects() {
    cap.ready.store(false, std::memory_order_release);
    if (cap.readback && cap.mapped) cap.readback->Unmap(0, nullptr);
    cap.mapped = nullptr;
    if (cap.buffer) bury(std::move(cap.buffer));
    if (cap.readback) bury(std::move(cap.readback));
    cap.root.Reset(), cap.pso.Reset();
    cap.tried = false;
    std::lock_guard<std::mutex> lock(cap.lock);
    for (Slot& s : cap.slot) s = Slot{};
    std::fill(std::begin(cap.eyeOf), std::end(cap.eyeOf), 0);
}

bool cap_setup() {
    if (cap.ready.load(std::memory_order_acquire) && cap.device == device.Get()) return true;
    std::lock_guard<std::mutex> lock(cap.setupLock);
    if (cap.device != device.Get()) {  // (a new session's device: everything made again)
        drop_objects();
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

// Where list `l` can take our dispatch and copy, and the root CBV of (space, reg) the reading stage sees (compute: all
// of them; the sky: one visible to the vertex shader) bound now; 0: none (`why` set), or its buffer known to end
// before the last row read.
D3D12_GPU_VIRTUAL_ADDRESS root_cbv(List* l, const ListState& s, bool compute, uint32_t space, uint32_t reg,
                                   const int* rows, uint32_t n, const char*& why) {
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
        if (!compute && p.visibility != D3D12_SHADER_VISIBILITY_ALL && p.visibility != D3D12_SHADER_VISIBILITY_VERTEX)
            continue;  // (another stage's buffer at that register)
        const D3D12_GPU_VIRTUAL_ADDRESS va = compute ? (s.computeKind[i] == 3 ? s.computeVa[i] : 0) : s.gfxCbv[i];
        if (!va) return why = "its constant buffer isn't bound yet", 0;
        int last = 0;
        for (uint32_t k = 0; k < n; ++k) last = std::max(last, rows[k]);
        D3D12_GPU_VIRTUAL_ADDRESS end = 0;  // (0: its size not known)
        AcquireSRWLockShared(&liveBufLock);
        if (auto it = liveBufs.upper_bound(va); it != liveBufs.begin() && (--it)->second.end > va) end = it->second.end;
        ReleaseSRWLockShared(&liveBufLock);
        if (end && va + (uint64_t(last) + 1) * 16 > end) return why = "its buffer ends before the last row read", 0;
        return va;
    }
    return why = "its constant buffer isn't a root CBV the stage sees (a table)", 0;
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
    skyCopies.fetch_add(1, std::memory_order_relaxed);
}

bool stamped(const uint8_t* p, uint64_t f) {
    uint32_t st[4];
    std::memcpy(st, p, sizeof(st));
    return (uint64_t(st[1]) << 32 | st[0]) == f && st[2] == kStampMagic;
}

}  // namespace

void sky_grid_forget(const void* pso) {
    if (!skyGridsN.load(std::memory_order_relaxed)) return;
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

void sky_draw_check(ID3D12PipelineState* pso, const std::shared_ptr<Twin>& twin, const std::vector<uint8_t>& vs,
                    const std::vector<uint8_t>& ps) {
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
    bool current = false;  // (still the pipeline its twin was made for: not released, not made again at its address)
    AcquireSRWLockShared(&twinLock);
    if (const auto it = twins.find(pso); it != twins.end()) current = it->second == twin;
    ReleaseSRWLockShared(&twinLock);
    if (!current) return;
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
    // (the switch row copied too: a dispatch of the same shader drawing its other map says so there)
    const int rows[kGridRows] = {g->shape.originRow, g->shape.dxRow, g->shape.dyRow,
                                 g->shape.switched ? g->shape.switchRow : g->shape.originRow};
    const char* why = nullptr;
    const D3D12_GPU_VIRTUAL_ADDRESS va = root_cbv(l, s, true, g->shape.cbSpace, g->shape.cbReg, rows, kGridRows, why);
    int copy = -1;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        Slot& sl = cap.slot[slot];
        if (sl.gridFrame != f && sl.eyeFrame != f) sl = Slot{};
        if (sl.gridFrame != f) sl.gridDispatches = sl.gridCopied = 0;
        sl.gridFrame = f;
        ++sl.gridDispatches;
        if (va && sl.gridCopied < kGridCopies) {
            copy = static_cast<int>(sl.gridCopied++);
            GridCopy& c = sl.copies[copy];
            const PassEntry tables = scan_tables(s.computeRoot, s.computeTables);
            c.w = tables.otherUavW, c.h = tables.otherUavH;
            c.groups[0] = x, c.groups[1] = y;
            c.va = va;
            sl.threads[0] = g->threads[0], sl.threads[1] = g->threads[1];
            sl.cs = g->hash;
            sl.grid = g->shape;
        }
    }
    if (!va) return not_read("a ray grid's constants", why);
    if (copy < 0 || !cap_setup()) return;
    copy_rows(l, s, va, rows, kGridRows, slot, static_cast<uint32_t>(copy) * kGridCopyBytes, f);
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
    int rows[kEyeRows];
    for (int e = 0; e < 2; ++e) {
        for (int k = 0; k < 4; ++k) rows[e * 7 + k] = d->uv.view[e][k];
        for (int c = 0; c < 3; ++c) rows[e * 7 + 4 + c] = d->uv.proj[e][c];
    }
    const char* why = nullptr;
    const D3D12_GPU_VIRTUAL_ADDRESS va = root_cbv(l, s, false, d->uv.cbSpace, d->uv.cbReg, rows, kEyeRows, why);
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

// The left eye's own frustum as a grid (its map's UV the eye's): the fallback when no grid was measured.
bool left_eye_grid(const SkyEyeProjection& left, SkyGrid& own) {
    own.w = own.h = 2;
    SkyMat3 inv;
    if (!sky_inverse(sky_eye_matrix(left), inv)) return false;
    const SkyMat3 m = sky_multiply(inv, sky_uv_to_clip());
    for (int c = 0; c < 3; ++c) {
        own.origin[c] = m[c][0] * 0.25 + m[c][1] * 0.25 + m[c][2];
        own.dx[c] = m[c][0] * 0.5, own.dy[c] = m[c][1] * 0.5;
    }
    return true;
}

// The grid copies of a slot that are rays (their switch row says so, or the shader has none): how many, the first
// one's index; two that differ in their rows: -2 (which one the sky reads isn't known).
int ray_copy(const Slot& gs, const uint8_t* p, uint64_t f, uint32_t& rays) {
    rays = 0;
    int first = -1;
    for (uint32_t k = 0; k < gs.gridCopied; ++k) {
        const uint8_t* c = p + k * kGridCopyBytes;
        if (!stamped(c + kGridRows * 16, f)) continue;
        float sw[4];
        std::memcpy(sw, c + 3 * 16, sizeof(sw));
        const bool ray = !gs.grid.switched || ((sw[gs.grid.switchComp & 3] == 0.0f) == gs.grid.rayWhenZero);
        if (!ray) continue;
        ++rays;
        if (first < 0)
            first = static_cast<int>(k);
        else if (std::memcmp(c, p + first * kGridCopyBytes, 3 * 16) != 0)
            first = -2;  // (another grid's rays in the same count)
    }
    return first;
}

// One measurement (a frame count's): what was read, and the numbers the line gives.
SkyMeasure measure(const Slot& sl, Slot* gridSlot, const uint8_t* gridBytes, uint64_t gf,
                   const SkyEyeProjection (&eyes)[2], SkyGrid& grid) {
    SkyMeasure m;
    uint32_t rays = 0;
    const int k = gridSlot ? ray_copy(*gridSlot, gridBytes, gf, rays) : -1;
    if (!gridSlot || k == -1) {
        m.kind = SkyMeasure::kNoGrid;
        SkyGrid own;
        if (left_eye_grid(eyes[0], own)) m.edges = sky_edges(own, eyes);
        return m;
    }
    m.dispatches = gridSlot->gridDispatches, m.buffers = rays;
    m.gridEarlier = gridSlot != &sl;
    const GridCopy& c = gridSlot->copies[k < 0 ? 0 : k];
    gridSlot->w = c.w, gridSlot->h = c.h, gridSlot->groups[0] = c.groups[0], gridSlot->groups[1] = c.groups[1];
    gridSlot->rayGrids = rays;
    if (k == -2) {
        m.kind = SkyMeasure::kGrid;
        m.ok[0] = m.ok[1] = false;
        m.why[0] = m.why[1] = "rays of more than one grid in one frame count";
        return m;
    }
    if (!c.w || !c.h) {
        m.kind = SkyMeasure::kNoSize;
        SkyGrid own;
        if (left_eye_grid(eyes[0], own)) m.edges = sky_edges(own, eyes);
        return m;
    }
    float r[3][4];
    std::memcpy(r, gridBytes + k * kGridCopyBytes, sizeof(r));
    for (int a = 0; a < 3; ++a) grid.origin[a] = r[0][a], grid.dx[a] = r[1][a], grid.dy[a] = r[2][a];
    grid.w = c.w, grid.h = c.h;
    m.kind = SkyMeasure::kGrid;
    m.edges = sky_edges(grid, eyes);
    for (int e = 0; e < 2; ++e) {
        const SkyRemap rm = sky_remap(grid, eyes[e]);
        m.ok[e] = rm.ok, m.shift[e] = rm.shiftTexels, m.clamped[e] = rm.clampedPercent;
        if (!rm.ok) m.why[e] = rm.why;
    }
    return m;
}

// The rows the twins read from this measurement (the sky eye fix): an eye whose read is off by kSkyFitTexels or more
// gets its remap where the grid is understood (one eye's, or the centre's); every other case the game's read, said once
// on a change.
std::string set_rows(const SkyMeasure& m, const SkyGrid& grid, const SkyEyeProjection (&eyes)[2]) {
    if (!sky_eye_rule_asked()) return {};  // (the measuring alone: no twin reads the rows, nothing said of them)
    const std::string verdict = sky_verdict_of(m);
    const bool understood = m.kind == SkyMeasure::kGrid && m.ok[0] && m.ok[1] &&
                            (verdict.find("it is the left eye's") != std::string::npos ||
                             verdict.find("it is the right eye's") != std::string::npos ||
                             verdict.find("it is the centre's") != std::string::npos ||
                             verdict.find("the grid fits each eye") != std::string::npos);
    std::string text = "d3d12 multiview: sky eye fix: rows: ";
    bool any = false;
    for (int e = 0; e < 2; ++e) {
        const SkyRemap r = understood ? sky_remap(grid, eyes[e]) : SkyRemap{};
        const bool remap = understood && r.ok && m.shift[e] >= kSkyFitTexels;
        for (int k = 0; k < 8; ++k) cap.h[e][k] = remap ? r.h[k] : 0.0f;
        any = any || remap;
        text += e ? ", right eye " : "left eye ";
        text += remap ? "remapped" : "the game's read";
    }
    if (!understood)
        text += m.kind == SkyMeasure::kNoGrid ? " (no ray grid read: the game's own sky left as it is)"
                : m.kind == SkyMeasure::kNoSize
                    ? " (the grid's map size not known: the game's own sky left as it is)"
                    : " (" + (m.ok[0] ? verdict : m.why[0]) + ": the game's own sky left as it is)";
    skyRemapping.store(any, std::memory_order_relaxed);
    if (text == cap.rowsSaid) return {};
    cap.rowsSaid = text;
    return text;  // (text by the caller, outside the lock)
}

// The line for an averaged measurement (whose verdict sky_verdict_of gives from the averaged numbers).
std::string line_of(const SkyMeasure& m, const Slot& gs) {
    char line[1200];
    const SkyEdges& e = m.edges;
    if (m.kind != SkyMeasure::kGrid) {
        std::snprintf(line, sizeof(line),
                      "d3d12 multiview: sky eye: %s: its map taken as the left eye's (eye 0's projection); edges in "
                      "the left eye's view (degrees, left right top bottom): left eye %.2f %.2f %.2f %.2f, right eye "
                      "%.2f %.2f %.2f %.2f",
                      m.kind == SkyMeasure::kNoSize
                          ? "grid: its rows read, its map's size isn't known (its UAV not in a table we follow: a root "
                            "UAV, or bindless)"
                      : skyGridsN.load() ? "no ray grid's constants read with the sky drawn (its writer known, its "
                                           "dispatch or buffer not read)"
                                         : "no ray grid's constants read with the sky drawn (no compute shader writes "
                                           "one by structure)",
                      e.eye[0][0], e.eye[0][1], e.eye[0][2], e.eye[0][3], e.eye[1][0], e.eye[1][1], e.eye[1][2],
                      e.eye[1][3]);
        return line;
    }
    char notes[256] = "";
    if (m.gridEarlier)
        std::snprintf(notes + std::strlen(notes), sizeof(notes) - std::strlen(notes),
                      "; the grid from the frame count before the sky's");
    if (m.buffers > 1)
        std::snprintf(notes + std::strlen(notes), sizeof(notes) - std::strlen(notes),
                      "; %u dispatches of its rays in one frame count with the same rows: one measured", m.buffers);
    for (int k = 0; k < 2; ++k)
        if (!m.ok[k])
            std::snprintf(notes + std::strlen(notes), sizeof(notes) - std::strlen(notes), "; %s eye refused: %s",
                          k ? "right" : "left", m.why[k].c_str());
    std::snprintf(line, sizeof(line),
                  "d3d12 multiview: sky eye: grid: %u dispatch(es) a frame count, %u of its rays (cs %016llx, %ux%u "
                  "groups of %ux%u, map %ux%u, cb space%u b%u rows %d/%d/%d); edges in the left eye's view (degrees, "
                  "left right top bottom, over %d frames): grid %.2f %.2f %.2f %.2f, left eye %.2f %.2f %.2f %.2f, "
                  "right eye %.2f %.2f %.2f %.2f; each eye's read off by left %.2f right %.2f map texels, past the "
                  "grid's outer texel centres left %.1f%% right %.1f%%%s: %s",
                  m.dispatches, m.buffers, static_cast<unsigned long long>(gs.cs), gs.groups[0], gs.groups[1],
                  gs.threads[0], gs.threads[1], gs.w, gs.h, gs.grid.cbSpace, gs.grid.cbReg, gs.grid.originRow,
                  gs.grid.dxRow, gs.grid.dyRow, m.frames, e.grid[0], e.grid[1], e.grid[2], e.grid[3], e.eye[0][0],
                  e.eye[0][1], e.eye[0][2], e.eye[0][3], e.eye[1][0], e.eye[1][1], e.eye[1][2], e.eye[1][3], m.shift[0],
                  m.shift[1], m.clamped[0], m.clamped[1], notes, sky_verdict_of(m));
    return line;
}

}  // namespace

void sky_eye_frame() {
    if (!cap.ready.load(std::memory_order_acquire) || !cap.mapped) return;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    std::string say, rows;  // (written after the lock: the recording threads take it)
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        for (const uint32_t slot : slots_in_frame_order(cap.eyeOf, now, kSkyLag)) {
            Slot& sl = cap.slot[slot];
            const uint64_t f = cap.eyeOf[slot];
            cap.eyeOf[slot] = 0;
            const uint8_t* p = cap.mapped + uint64_t(slot) * kSkySlotBytes;
            if (sl.eyeFrame != f || !stamped(p + kEyeAt + kEyeRows * 16, f)) continue;
            const SkyEyeProjection eyes[2] = {eye_of(p + kEyeAt, sl.uv, 0), eye_of(p + kEyeAt, sl.uv, 1)};
            // (the grid of the same frame count, else of the count before: a game may record its grid for the next
            // frame before the frame is counted)
            Slot* gs = nullptr;
            const uint8_t* gp = nullptr;
            uint64_t gf = 0;
            const uint32_t before = static_cast<uint32_t>((f - 1) % kSkySlots);
            uint32_t rays = 0;
            if (sl.gridFrame == f && ray_copy(sl, p, f, rays) != -1)
                gs = &sl, gp = p, gf = f;
            else if (cap.slot[before].gridFrame == f - 1 &&
                     ray_copy(cap.slot[before], cap.mapped + uint64_t(before) * kSkySlotBytes, f - 1, rays) != -1)
                gs = &cap.slot[before], gp = cap.mapped + uint64_t(before) * kSkySlotBytes, gf = f - 1;
            if (gs) cap.noGrid = 0;
            SkyGrid grid;
            const SkyMeasure m = measure(sl, gs, gp, gf, eyes, grid);
            if (const std::string r = set_rows(m, grid, eyes); !r.empty()) rows = r;
            if (!gs && ++cap.noGrid < kNoGridFrames) continue;
            if (gs) cap.gridSlot = *gs;
            SkyMeasure avg;
            if (cap.line.add(m, GetTickCount64(), avg)) say = line_of(avg, cap.gridSlot);
        }
    }
    if (!say.empty()) log_line(say.c_str());
    if (!rows.empty()) log_line(rows.c_str());
}

void sky_eye_reset_for(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(cap.setupLock);
    if (cap.device == d) return;
    const bool had = cap.device != nullptr;
    drop_objects();
    cap.device = d;
    if (!had) return;  // (the first session's: the pipelines the game made before it stay found)
    AcquireSRWLockExclusive(&skyLock);
    grids.clear(), draws.clear();
    skyGridsN.store(0, std::memory_order_relaxed), skyDrawsN.store(0, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

void sky_eye_rows(float (&h)[2][8]) {
    const bool on = skyFix.load(std::memory_order_relaxed);
    if (static int saidFix = -1; saidFix != (on ? 1 : 0)) {
        saidFix = on ? 1 : 0;
        logf(
            "d3d12 multiview: sky eye fix: in force: %s (ace_multiview_sky_eye_fix=%d, read live)%s", on ? "on" : "off",
            saidFix,
            on && !sky_eye_rule_asked() ? ": the key was 0 at launch: no twin carries the rule, nothing remapped" : "");
    }
    std::lock_guard<std::mutex> lock(cap.lock);
    for (int e = 0; e < 2; ++e)
        for (int k = 0; k < 8; ++k) h[e][k] = on ? cap.h[e][k] : 0.0f;
}

}  // namespace impl

void set_sky_eye_log(bool on) {
    static int saidOn = -1;
    impl::skyLog.store(on, std::memory_order_relaxed);
    if (saidOn == (on ? 1 : 0)) return;
    saidOn = on ? 1 : 0;
    logf("d3d12 multiview: sky eye: measuring %s (ace_multiview_sky_eye_log=%d)%s", on ? "on" : "off", saidOn,
         on ? ": the sky's shared ray grid against both eyes, a copy of its rows once a frame" : "");
}
void set_sky_eye_fix(bool on) {
    impl::skyFix.store(on, std::memory_order_relaxed);  // (its line once a frame has used it: sky_eye_rows)
    int unset = -1;  // (the first call is the launch's: the measuring and the twins' rule follow it)
    if (impl::skyFixAtLaunch.compare_exchange_strong(unset, on ? 1 : 0) && on)
        log_line(
            "d3d12 multiview: sky eye fix: asked at launch (ace_multiview_sky_eye_fix=1): the sky's grid "
            "measured, the twins' sky reads remapped per eye where one eye's grid serves both");
}
uint64_t sky_eye_copies_for_tests() {
    return impl::skyCopies.load(std::memory_order_relaxed);
}

}  // namespace simqvfr::mv12
