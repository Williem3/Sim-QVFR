// [experiment] ace_object_motion: the game's moving draws as volumes on the MSAA camera route's vectors. See
// object_volumes.h. (recon: ace/object-motion)
#include "engine/multiview/object_volumes.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/logic_object_motion.h"
#include "engine/multiview/object_volumes_tests.h"
#include "engine/d3d12_volumes.h"
#include "engine/periphery_mip.h"
#include "engine/multiview/msaa_vectors_shader.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace simqvfr::mv12 {
namespace impl {

extern SRWLOCK liveBufLock;  // (live_consts.cpp: the game's buffers as made, live eyes on)
std::atomic<bool> volOn{false};
std::atomic<uint32_t> objVolArmed{0};

namespace {

constexpr uint32_t kVolSlots = 2048;  // draws a frame (more: counted, not copied)
constexpr uint32_t kVolRing = 3;      // read-backs in flight
constexpr uint32_t kVolRecent = 60;   // a mesh that moved within this many frames is a candidate
constexpr uint32_t kVolMost = SQVFR_VECTORS_MAX_VOLUMES;
constexpr UINT64 kVolBlocksBytes = static_cast<UINT64>(kVolSlots) * kObjSlotBytes;
constexpr UINT64 kVolRowsMost = 4096;  // the rows copied beside the blocks (a camera place for the order)

// The entry that draws volumes onto a vector texture (d3d12_volumes::apply). Null until its body is in this build:
// the volumes then stay off with a line. (the tests may hand their own)
using ApplyFn = bool (*)(const char*, const SqvfrVectorsView&, const d3d12_volumes::Target&, d3d12_volumes::Result*);
ApplyFn volApply = nullptr;

struct VolFrame {  // the draws of one frame stamp being recorded (by its parity)
    uint32_t stamp = 0;
    std::atomic<uint32_t> slots{0}, overflow{0}, unseen{0};
    uint64_t mesh[kVolSlots] = {};
    ComPtr<ID3D12Resource> blocks;  // default heap, resting COPY_DEST (the game's lists copy into it)
};
struct VolBack {  // a frame's blocks and rows read back
    ComPtr<ID3D12Resource> rb;
    uint32_t stamp = 0, slots = 0;
    std::vector<uint64_t> mesh;
    uint64_t fenceValue = 0;
    bool pending = false;
    uint32_t inverseRow = 0;
};
struct Vol {
    std::mutex lock;  // (the frame end only; the hook touches the frames by their atomics and its own slot)
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    VolFrame frames[2];
    VolBack back[kVolRing];
    uint32_t nextBack = 0;
    ComPtr<ID3D12Resource> identityUp;  // an identity matrix (upload), copied into our rows buffer at each call
    std::unordered_map<uint64_t, ObjMesh> meshes;
    std::vector<ObjDraw> lastDraws;  // the last frame read back (the next one's prevWorld is checked against it)
    uint32_t lastStamp = 0;
    bool proven = false, columns = false, currentOk = false, currentSaid = false;
    uint32_t provenPairs = 0;
    float camera[3] = {};
    const char* offWhy = "not proven yet: the session's read-backs haven't shown the block's layout and prevWorld";
    const char* saidWhy = nullptr;
    VolumesTestCounts counts;
    std::vector<SqvfrVectorsVolume> volumes;
};
Vol vol;

void say_off(const char* why) {
    vol.offWhy = why;
    if (vol.saidWhy == why) return;
    vol.saidWhy = why;
    logf("d3d12 multiview: object motion: volumes kept off: %s (the camera's vectors as they are)", why);
}

bool vol_setup() {
    if (!device) return false;
    if (vol.device == device.Get() && vol.fence) return true;
    vol.fence.Reset();  // (a new device: the old one's objects let go; its read-backs never read)
    for (VolFrame& f : vol.frames) f.blocks.Reset();
    for (VolBack& b : vol.back) b = VolBack{};
    vol.identityUp.Reset();
    vol.meshes.clear(), vol.lastDraws.clear(), vol.proven = false, vol.provenPairs = 0;
    Own own;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&vol.fence)))) return false;
    const auto buffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES st, ComPtr<ID3D12Resource>& out) {
        const D3D12_HEAP_PROPERTIES hp{type};
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                    0,
                                    bytes,
                                    1,
                                    1,
                                    1,
                                    DXGI_FORMAT_UNKNOWN,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                    D3D12_RESOURCE_FLAG_NONE};
        return SUCCEEDED(
            device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&out)));
    };
    bool ok = buffer(D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ, vol.identityUp);
    for (VolFrame& f : vol.frames)
        ok = ok && buffer(D3D12_HEAP_TYPE_DEFAULT, kVolBlocksBytes, D3D12_RESOURCE_STATE_COPY_DEST, f.blocks);
    for (VolBack& b : vol.back)
        ok = ok &&
             buffer(D3D12_HEAP_TYPE_READBACK, kVolBlocksBytes + kVolRowsMost, D3D12_RESOURCE_STATE_COPY_DEST, b.rb);
    if (!ok) return vol.fence.Reset(), false;
    float* m = nullptr;
    if (FAILED(vol.identityUp->Map(0, nullptr, reinterpret_cast<void**>(&m)))) return vol.fence.Reset(), false;
    const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::memcpy(m, id, sizeof(id));
    vol.identityUp->Unmap(0, nullptr);
    vol.device = device.Get();
    log_line(
        "d3d12 multiview: object motion: set up (2 x 512 KB of blocks a frame, 3 read-backs; the volumes off until the "
        "session proves the block's layout and prevWorld)");
    return true;
}

// A frame read back: the meshes learnt (bounds, place, moved lately), the layout and prevWorld checked. (vol.lock)
void take_back(VolBack& b) {
    void* p = nullptr;
    const D3D12_RANGE all{0, static_cast<SIZE_T>(kVolBlocksBytes + kVolRowsMost)};
    if (FAILED(b.rb->Map(0, &all, &p))) return;
    std::vector<ObjDraw> draws(b.slots);
    for (uint32_t i = 0; i < b.slots; ++i) {
        ObjDraw& d = draws[i];
        std::memcpy(d.f, static_cast<const uint8_t*>(p) + static_cast<size_t>(i) * kObjSlotBytes, kObjBlockBytes);
        bool any = false;
        for (float v : d.f) any = any || v != 0;
        d.landed = any;
        d.indices = static_cast<uint32_t>(b.mesh[i]), d.instances = 2, d.vs = b.mesh[i], d.ps = 0;
    }
    if (b.inverseRow + 8 <= 32) {  // (the inverse and the current block within a slot's 32 rows; the camera's place)
        // (eye 0's slot of this stamp's parity: its header, then the rows)
        const float* slot = reinterpret_cast<const float*>(static_cast<const uint8_t*>(p) + kVolBlocksBytes +
                                                           (b.stamp & 1) * kMvvSlotBytes);
        const float* r2 = slot + 4 + 4 * (b.inverseRow + 2);
        if (std::fabs(r2[3]) > 1e-12f)
            for (int k = 0; k < 3; ++k) vol.camera[k] = r2[k] / r2[3];
        // (the current block, right after the inverse: its inverse's inverse, checked on every read-back)
        const float* inv = slot + 4 + 4 * b.inverseRow;
        const float* cur = inv + 16;
        double worst = 0, pr[4][4] = {};
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                for (int k = 0; k < 4; ++k) pr[i][j] += static_cast<double>(inv[i * 4 + k]) * cur[k * 4 + j];
        const double s = pr[3][3];
        for (int i = 0; i < 4 && s != 0; ++i)
            for (int j = 0; j < 4; ++j) worst = std::max(worst, std::fabs(pr[i][j] / s - (i == j ? 1.0 : 0.0)));
        const bool ok = s != 0 && std::isfinite(worst) && worst < 1e-3;
        if (ok != vol.currentOk || !vol.currentSaid)
            logf(
                "d3d12 multiview: object motion: the resolve's current block (rows %u-%u) x its inverse block = the "
                "identity within %.3g -> %s",
                b.inverseRow + 4, b.inverseRow + 7, worst,
                ok ? "taken as the view-projection of now" : "NOT the view-projection of now: the volumes off");
        vol.currentOk = ok, vol.currentSaid = true;
    } else {
        if (vol.currentOk || !vol.currentSaid)
            logf("d3d12 multiview: object motion: the resolve's inverse block at row %u leaves no current block within "
                 "a slot's 32 rows: the volumes off", b.inverseRow);
        vol.currentOk = false, vol.currentSaid = true;
    }
    const D3D12_RANGE none{0, 0};
    b.rb->Unmap(0, &none);
    const ObjLayout l = obj_layout(draws);
    const char* why = obj_layout_refusal(l);
    if (why) {
        vol.proven = false, vol.provenPairs = 0;
        say_off(why);
    }
    for (uint32_t i = 0; i < b.slots && !why; ++i) {
        if (!draws[i].landed) continue;
        const ObjBlock k = obj_block(draws[i].f);
        if (!k.boundsOk || !k.orientation) continue;
        ObjMesh& m = vol.meshes[b.mesh[i]];
        std::memcpy(m.lo, k.boundsMin, sizeof(m.lo)), std::memcpy(m.hi, k.boundsMax, sizeof(m.hi));
        m.bounds = true;
        for (int c = 0; c < 3; ++c) m.place[c] = k.world.m[3][c];
        m.lastSeen = b.stamp;
        if (obj_moving(k)) m.lastMoved = b.stamp;
    }
    if (!why && vol.lastStamp && b.stamp == vol.lastStamp + 1) {  // (consecutive: prevWorld checked)
        const ObjPrevVerdict v = obj_prev_verdict(vol.lastDraws, draws);
        if (v.movingMatched >= 8) {
            const bool right = v.movingPrevIsBefore * 100 >= v.movingMatched * 95;
            if (!right) {
                vol.proven = false, vol.provenPairs = 0;
                say_off("prevWorld isn't the frame before's world (the last read-backs)");
            } else if (++vol.provenPairs >= 2 && !vol.proven) {
                vol.proven = true;
                vol.columns = l.columns > l.rows;
                vol.saidWhy = nullptr;
                logf(
                    "d3d12 multiview: object motion: volumes ON: the block's layout recognised (matrices stored as %s) "
                    "and prevWorld the frame before's world (%u of %u moving draws), two frames in a row",
                    vol.columns ? "columns" : "rows", v.movingPrevIsBefore, v.movingMatched);
            }
        }
    }
    if (vol.meshes.size() > 8192) vol.meshes.clear();  // (a bound: a long session's meshes learnt again)
    vol.lastDraws = std::move(draws);
    vol.lastStamp = b.stamp;
    ++vol.counts.readBacks;
}

}  // namespace

bool vol_wanted() {
    return volOn.load(std::memory_order_relaxed);
}

void vol_draw(List* l, ListState& s, UINT indices, UINT startIndex, INT baseVertex) {
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (objVolArmed.load(std::memory_order_acquire) != stamp) return;
    VolFrame& f = vol.frames[stamp & 1];
    if (f.stamp != stamp || !f.blocks) return;
    const D3D12_GPU_VIRTUAL_ADDRESS va = s.gfxCbv[2];
    if (!va || !s.hasIb) return;
    ID3D12Resource* buf = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS lo = 0;
    AcquireSRWLockShared(&liveBufLock);
    auto it = liveBufs.upper_bound(va);
    if (it != liveBufs.begin() && (--it)->second.end >= va + kObjBlockBytes)
        buf = static_cast<ID3D12Resource*>(const_cast<void*>(it->second.buffer)), lo = it->first;
    ReleaseSRWLockShared(&liveBufLock);
    if (!buf) return void(f.unseen.fetch_add(1, std::memory_order_relaxed));
    thread_local const void* lastBuf = nullptr;
    thread_local D3D12_GPU_VIRTUAL_ADDRESS lastLo = 0;
    thread_local bool lastUpload = false;
    if (buf != lastBuf || lo != lastLo) {  // (an upload heap's buffer is always a copy source)
        D3D12_HEAP_PROPERTIES hp{};
        lastUpload = SUCCEEDED(buf->GetHeapProperties(&hp, nullptr)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD;
        lastBuf = buf, lastLo = lo;
    }
    if (!lastUpload) return void(f.unseen.fetch_add(1, std::memory_order_relaxed));
    const uint32_t slot = f.slots.fetch_add(1, std::memory_order_relaxed);
    if (slot >= kVolSlots) return void(f.overflow.fetch_add(1, std::memory_order_relaxed));
    const std::pair<uint64_t, uint64_t> h = pso_hashes(s.gamePso);
    f.mesh[slot] = obj_mesh_key(s.ib.BufferLocation, startIndex, indices, baseVertex, h.first, h.second);
    Own own;
    l->CopyBufferRegion(f.blocks.Get(), static_cast<UINT64>(slot) * kObjSlotBytes, buf, va - lo, kObjBlockBytes);
}

void vol_frame(uint32_t now) {
    if (!volOn.load(std::memory_order_relaxed)) {
        objVolArmed.store(0);
        return;
    }
    if (!opts.liveEyes) {  // (the game's buffers are followed only with live eyes)
        objVolArmed.store(0);
        std::lock_guard<std::mutex> lock(vol.lock);
        return say_off("live eyes off (ace_multiview_live_eyes): the game's per-draw buffers not followed");
    }
    if (!aaStateHooked && !aa_state_hooks(true)) {
        objVolArmed.store(0);
        std::lock_guard<std::mutex> lock(vol.lock);
        return say_off("the list state hooks not on: the draws' root CBVs and index buffers not followed");
    }
    std::lock_guard<std::mutex> lock(vol.lock);
    if (!vol_setup()) return;
    const uint64_t done = vol.fence->GetCompletedValue();
    VolBack* order[kVolRing] = {};
    uint32_t n = 0;
    for (VolBack& b : vol.back)
        if (b.pending && done != UINT64_MAX && done >= b.fenceValue) order[n++] = &b;
    std::sort(order, order + n, [](const VolBack* a, const VolBack* b) { return a->stamp < b->stamp; });
    for (uint32_t i = 0; i < n; ++i) take_back(*order[i]), order[i]->pending = false;
    // (the next frame's draws copied: every list of it recorded after this frame's end)
    VolFrame& f = vol.frames[(now + 1) & 1];
    f.stamp = now + 1;
    f.slots.store(0), f.overflow.store(0), f.unseen.store(0);
    objVolArmed.store(now + 1);
}

bool vol_apply(const VolCall& c) {
    if (!volOn.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(vol.lock);
    if (!vol.fence) return false;
    if (!volApply) return say_off("the volumes' entry isn't in this build"), false;
    if (!vol.proven) return say_off(vol.offWhy), false;
    if (!vol.currentOk) return say_off("the resolve's current block not proven the inverse's inverse"), false;
    VolFrame& f = vol.frames[c.now & 1];
    if (f.stamp != c.now) return false;
    const uint32_t slots = std::min(f.slots.load(), kVolSlots);
    const std::vector<uint64_t> meshes(f.mesh, f.mesh + slots);
    const std::vector<uint32_t> pick = obj_pick(meshes, vol.meshes, c.now, kVolRecent, vol.camera, kVolMost);
    vol.volumes.clear();
    for (uint32_t s : pick) {
        const ObjMesh& m = vol.meshes[meshes[s]];
        const ObjVolumeShape shape = obj_volume_shape(m.lo, m.hi);
        SqvfrVectorsVolume v{};
        v.size = sizeof(SqvfrVectorsVolume);
        v.shape = shape.shape;
        v.group = static_cast<uint32_t>(meshes[s]);
        std::memcpy(v.centre, shape.centre, sizeof(v.centre));
        std::memcpy(v.extents, shape.extents, sizeof(v.extents));
        std::memcpy(v.axis, shape.axis, sizeof(v.axis));
        v.matrix = s + 1;
        vol.volumes.push_back(v);
    }
    vol.counts.picked = static_cast<uint32_t>(vol.volumes.size());
    vol.counts.slots = slots;
    if (vol.volumes.empty()) return false;
    {  // (our rows buffer's identity, each call: 64 bytes, right whatever made the rows buffer; back in COMMON)
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {c.rows, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        Own own;
        c.list->ResourceBarrier(1, &x);
        c.list->CopyBufferRegion(c.rows, c.identityOffset, vol.identityUp.Get(), 0, 64);
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        c.list->ResourceBarrier(1, &x);
    }
    SqvfrVectorsView in{};
    in.size = sizeof(in);
    in.api = 1;
    in.view = c.eye;
    in.purpose = 0;
    in.depth = c.depth;
    std::memcpy(in.rect, c.rect, sizeof(in.rect));
    in.depthTerms[0] = c.terms[0], in.depthTerms[1] = c.terms[1];
    in.jitter[0] = c.jitter[0], in.jitter[1] = c.jitter[1];
    in.headBoxOn = 1;  // (the cockpit keeps the head's vectors: the head box wins over every volume)
    const float box[6] = {0.8f, 0.8f, 1.0f, 0.6f, 1.5f, 0.6f};
    std::memcpy(in.headBox, box, sizeof(box));
    in.cameraBuffer = c.rows;
    in.viewOffset = c.identityOffset;
    in.projectionOffset = c.nowOffset;
    in.cameraLayout = 0;  // (our rows: row-vector matrices, row-major)
    in.volumes = vol.volumes.data();
    in.volumeCount = static_cast<uint32_t>(vol.volumes.size());
    in.volumeLayout = vol.columns ? 1u : 0u;
    in.volumeBuffer = f.blocks.Get();
    in.volumeBufferBefore = f.blocks.Get();
    in.volumeOffset = 0;
    in.volumeStride = kObjSlotBytes;
    in.volumeMatrixCount = slots;
    in.depthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    in.volumeBufferState = D3D12_RESOURCE_STATE_COPY_DEST;
    in.volumeBufferBeforeState = D3D12_RESOURCE_STATE_COPY_DEST;
    d3d12_volumes::Target t;
    t.list = c.list;
    t.motion = c.motion;
    t.motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    t.frame = c.now, t.serial = c.now;
    t.cameraState = D3D12_RESOURCE_STATE_COMMON;
    t.viewOffsetBefore = c.identityOffset;
    t.projectionOffsetBefore = c.beforeOffset;
    t.volumeOffsetBefore = 64;  // (prevWorld beside world in each copied block)
    d3d12_volumes::Result r;
    const bool ok = volApply("ace object motion", in, t, &r);
    vol.counts.taken += static_cast<uint32_t>(std::max(r.taken, 0));
    vol.counts.drawn += r.drawn ? 1 : 0;
    return ok && r.drawn;
}

void vol_after(ID3D12GraphicsCommandList* cl, uint32_t now, ID3D12Resource* rows, uint32_t rowsBytes,
               uint32_t inverseRow) {
    if (!volOn.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(vol.lock);
    VolFrame& f = vol.frames[now & 1];
    VolBack& b = vol.back[vol.nextBack];
    if (!vol.fence || f.stamp != now || b.pending || !b.rb) return;
    const uint32_t slots = std::min(f.slots.load(), kVolSlots);
    D3D12_RESOURCE_BARRIER x[2] = {};
    x[0].Transition = {f.blocks.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    x[1].Transition = {rows, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    const UINT n = rows ? 2 : 1;
    Own own;
    cl->ResourceBarrier(n, x);
    if (slots) cl->CopyBufferRegion(b.rb.Get(), 0, f.blocks.Get(), 0, static_cast<UINT64>(slots) * kObjSlotBytes);
    if (rows) cl->CopyBufferRegion(b.rb.Get(), kVolBlocksBytes, rows, 0, std::min<UINT64>(rowsBytes, kVolRowsMost));
    for (D3D12_RESOURCE_BARRIER& y : x) std::swap(y.Transition.StateBefore, y.Transition.StateAfter);
    cl->ResourceBarrier(n, x);
    b.stamp = now, b.slots = slots, b.mesh.assign(f.mesh, f.mesh + slots), b.inverseRow = inverseRow;
    b.pending = true, b.fenceValue = 0;  // (its value at the submission)
}

void vol_submitted(ID3D12CommandQueue* q, uint32_t now) {
    if (!volOn.load(std::memory_order_relaxed) || !q) return;
    std::lock_guard<std::mutex> lock(vol.lock);
    VolBack& b = vol.back[vol.nextBack];
    if (!b.pending || b.stamp != now || b.fenceValue) return;
    b.fenceValue = ++vol.fenceValue;
    Own own;
    q->Signal(vol.fence.Get(), b.fenceValue);
    vol.nextBack = (vol.nextBack + 1) % kVolRing;
}

}  // namespace impl

void set_object_motion(bool on) {
    if (impl::volOn.exchange(on) == on) return;
    if (!on) {
        impl::objVolArmed.store(0);
        return log_line("d3d12 multiview: object motion off (ace_object_motion=0)");
    }
    {
        std::lock_guard<std::mutex> lock(impl::vol.lock);
        impl::vol.proven = false, impl::vol.provenPairs = 0, impl::vol.saidWhy = nullptr;
    }
    log_line(
        "d3d12 multiview: object motion ON (ace_object_motion=1, with framegen_msaa_vectors=1): the game's moving "
        "draws "
        "as volumes on the eyes' vectors once the session proves the block's layout and prevWorld");
}

VolumesTestCounts object_volumes_counts_for_tests() {
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    VolumesTestCounts c = impl::vol.counts;
    c.proven = impl::vol.proven;
    c.meshes = static_cast<uint32_t>(impl::vol.meshes.size());
    c.offWhy = impl::vol.offWhy;
    return c;
}
void object_volumes_apply_for_tests(bool (*fn)(const char*, const SqvfrVectorsView&, const d3d12_volumes::Target&,
                                               d3d12_volumes::Result*)) {
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    impl::volApply = fn;
}
std::vector<SqvfrVectorsVolume> object_volumes_last_for_tests() {
    std::lock_guard<std::mutex> lock(impl::vol.lock);
    return impl::vol.volumes;
}

}  // namespace simqvfr::mv12
