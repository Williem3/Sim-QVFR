// [experiment] ace_object_motion_log (live, 0 by default): a recorder of the game's per-draw object blocks, numbers
// only (recon: ace/object-motion). See object_motion.h.
#include "engine/multiview/object_motion.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/logic_object_motion.h"
#include "engine/periphery_mip.h"
#include "engine/multiview/object_motion_tests.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace simqvfr::mv12 {
namespace impl {

extern SRWLOCK liveBufLock;  // (live_consts.cpp: the game's buffers as made, live eyes on)

std::atomic<bool> objLogOn{false};
std::atomic<uint32_t> objArmed{0};  // the frame stamp being recorded (0: none): the draw hook's only load otherwise

namespace {

constexpr uint32_t kObjSlots = 2048;      // blocks a sampled frame (more: counted as overflow)
constexpr ULONGLONG kObjEveryMs = 10000;  // a pair of consecutive frames every 10 s
constexpr int kObjPairsMost = 24;         // pairs logged a session (each a handful of lines)
constexpr int kObjGroupLines = 12;        // moving groups named per frame

struct ObjMeta {
    uint64_t vs = 0, ps = 0;
    uint32_t indices = 0, instances = 0;
};
struct ObjFrame {
    uint32_t stamp = 0;
    std::atomic<uint32_t> slots{0};
    std::atomic<uint32_t> overflow{0}, unseen{0}, notUpload{0}, noRoot2{0}, indirect{0};
    ObjMeta meta[kObjSlots];
    ComPtr<ID3D12Resource> rb;  // read-back heap (the copies land here, in the game's lists)
    uint64_t fenceValue = 0;
    std::atomic<bool> closed{false};
};
struct Obj {
    std::mutex lock;  // (the frame end only: the hook touches the frames by their atomics and its own slot)
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    ObjFrame frames[2];  // the pair (by the stamp's parity)
    uint32_t pairFirst = 0;
    int state = 0;  // 0 idle, 1 arming (frames pairFirst, pairFirst + 1), 2 waiting for the read-back
    ULONGLONG lastPair = 0;
    int pairsLogged = 0;
    bool saidHooks = false, saidUnready = false;
    ObjectMotionTestResult last;  // (the tests: the last pair's verdicts)
};
Obj obj;

void reset_frame(ObjFrame& f, uint32_t stamp) {
    f.stamp = stamp;
    f.slots.store(0), f.overflow.store(0), f.unseen.store(0), f.notUpload.store(0), f.noRoot2.store(0);
    f.indirect.store(0);
    f.closed.store(false);
    if (f.rb) {  // (blocks never copied read back as zeros: not landed)
        void* p = nullptr;
        const D3D12_RANGE none{0, 0};
        if (SUCCEEDED(f.rb->Map(0, &none, &p))) {
            std::memset(p, 0, static_cast<size_t>(kObjSlots) * kObjSlotBytes);
            f.rb->Unmap(0, nullptr);
        }
    }
}

// Our objects on the session's device (made at the frame's end only). (under obj.lock)
bool obj_setup() {
    if (!device) return false;
    if (obj.device == device.Get() && obj.fence) return true;
    // (a new device: everything of the old one let go; its read-backs never read)
    obj.fence.Reset();
    for (ObjFrame& f : obj.frames) f.rb.Reset();
    obj.fenceValue = 0, obj.state = 0;
    objArmed.store(0);
    Own own;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&obj.fence)))) return false;
    const D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 static_cast<UINT64>(kObjSlots) * kObjSlotBytes,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    for (ObjFrame& f : obj.frames)
        if (FAILED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&f.rb))))
            return obj.fence.Reset(), false;
    obj.device = device.Get();
    return true;
}

std::vector<ObjDraw> read_frame(ObjFrame& f) {
    std::vector<ObjDraw> out;
    const uint32_t n = std::min(f.slots.load(), kObjSlots);
    void* p = nullptr;
    const D3D12_RANGE all{0, static_cast<SIZE_T>(n) * kObjSlotBytes};
    if (!n || FAILED(f.rb->Map(0, &all, &p))) return out;
    out.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        ObjDraw& d = out[i];
        std::memcpy(d.f, static_cast<const uint8_t*>(p) + static_cast<size_t>(i) * kObjSlotBytes, kObjBlockBytes);
        bool any = false;
        for (float v : d.f) any = any || v != 0;
        d.landed = any;
        d.vs = f.meta[i].vs, d.ps = f.meta[i].ps, d.indices = f.meta[i].indices, d.instances = f.meta[i].instances;
    }
    const D3D12_RANGE none{0, 0};
    f.rb->Unmap(0, &none);
    return out;
}

// One frame's counts line and its moving groups.
void log_frame(const ObjFrame& f, const std::vector<ObjDraw>& d) {
    uint32_t landed = 0, moving = 0, one = 0, oneMoving = 0, skinned = 0, skinnedMoving = 0;
    std::vector<uint32_t> ids;
    for (const ObjDraw& x : d) {
        if (!x.landed) continue;
        ++landed;
        const ObjBlock b = obj_block(x.f);
        const bool mv = b.orientation && obj_moving(b);
        moving += mv ? 1 : 0;
        if (x.instances == 1) ++one, oneMoving += mv ? 1 : 0;
        if (b.bones) ++skinned, skinnedMoving += mv ? 1 : 0;
        if (mv && std::find(ids.begin(), ids.end(), b.flagsId) == ids.end()) ids.push_back(b.flagsId);
    }
    const std::vector<ObjGroup> g = obj_groups(d);
    uint32_t bodies = 0, wheels = 0;
    for (const ObjGroup& x : g)
        bodies += std::strcmp(x.kind, "a car body") == 0 ? 1 : 0, wheels += std::strcmp(x.kind, "a wheel") == 0 ? 1 : 0;
    logf(
        "d3d12 multiview: object motion log: frame %u: %u direct draws with a root-2 block copied (%u landed; %u past "
        "our %u slots; buffer not seen made %u, not an upload heap's %u; draws without a root CBV at 2: %u); moving "
        "(world != prevWorld) %u, distinct moving matrices %zu, distinct id words among them %zu, plausible car bodies "
        "%u, wheels %u; one-instance draws (tyre-like) %u (moving %u); with bones %u (moving %u); ExecuteIndirect "
        "calls %u (their objects not read)",
        f.stamp, std::min(f.slots.load(), kObjSlots), landed, f.overflow.load(), kObjSlots, f.unseen.load(),
        f.notUpload.load(), f.noRoot2.load(), moving, g.size(), ids.size(), bodies, wheels, one, oneMoving, skinned,
        skinnedMoving, f.indirect.load());
    for (size_t i = 0; i < g.size() && i < kObjGroupLines; ++i) {
        const ObjGroup& x = g[i];
        logf(
            "d3d12 multiview: object motion log: frame %u group %zu: %u draw(s) (one-instance %u, with bones %u), "
            "bounds "
            "%.2f x %.2f x %.2f, at %.1f %.1f %.1f, moved %.3f a frame, turned %.2f deg: %s",
            f.stamp, i, x.draws, x.oneInstance, x.bones, x.hi[0] - x.lo[0], x.hi[1] - x.lo[1], x.hi[2] - x.lo[2],
            x.world.m[3][0], x.world.m[3][1], x.world.m[3][2], x.moved, x.turned, x.kind);
    }
}

void analyse_pair() {
    std::vector<ObjDraw> a = read_frame(obj.frames[obj.pairFirst & 1]);
    std::vector<ObjDraw> b = read_frame(obj.frames[(obj.pairFirst + 1) & 1]);
    const ObjLayout la = obj_layout(a), lb = obj_layout(b);
    const char* why = obj_layout_refusal(la);
    if (!why) why = obj_layout_refusal(lb);
    logf(
        "d3d12 multiview: object motion log: pair %u/%u: layout %s%s (blocks landed %u/%u; world stored as rows %u, "
        "columns %u, neither %u; prevWorld the same way %u; bounds min <= max %u; plausible scale %u)",
        obj.pairFirst, obj.pairFirst + 1,
        why ? "NOT recognised: "
            : "recognised (world 0, prevWorld 64, id 128, bounds "
              "160/176)",
        why ? why : "", la.landed, lb.landed, lb.rows, lb.columns, lb.neither, lb.prevAgrees, lb.bounds, lb.scale);
    log_frame(obj.frames[obj.pairFirst & 1], a);
    log_frame(obj.frames[(obj.pairFirst + 1) & 1], b);
    ObjectMotionTestResult& t = obj.last;
    t = ObjectMotionTestResult{};
    t.pairs = obj.pairsLogged + 1;
    t.landed[0] = la.landed, t.landed[1] = lb.landed;
    t.slots[0] = obj.frames[obj.pairFirst & 1].slots.load();
    t.slots[1] = obj.frames[(obj.pairFirst + 1) & 1].slots.load();
    t.unseen = obj.frames[(obj.pairFirst + 1) & 1].unseen.load();
    t.layoutWhy = why;
    t.groups = static_cast<uint32_t>(obj_groups(b).size());
    if (why) return;
    const ObjPrevVerdict v = obj_prev_verdict(a, b);
    logf(
        "d3d12 multiview: object motion log: pair %u/%u: prevWorld: of %u draws found once in both frames (%u keys "
        "more "
        "than once, not used), prevWorld == the frame before's world %u (moving ones %u of %u), == its own world while "
        "it moved %u, all zero %u, neither %u -> prevWorld %s",
        obj.pairFirst, obj.pairFirst + 1, v.matched, v.ambiguous, v.prevIsBefore, v.movingPrevIsBefore, v.movingMatched,
        v.prevIsOwn, v.zero, v.neither,
        v.movingMatched == 0                                 ? "NOT tested (nothing moved between the two frames)"
        : v.movingPrevIsBefore * 100 >= v.movingMatched * 95 ? "IS the frame before's world"
                                                             : "is NOT the frame before's world");
    t.matched = v.matched, t.movingMatched = v.movingMatched, t.movingPrevIsBefore = v.movingPrevIsBefore;
    t.prevIsOwn = v.prevIsOwn, t.zero = v.zero;
    const ObjSpace s = obj_space(a, b);
    t.statics = s.statics, t.staticsShifted = s.shifted;
    logf(
        "d3d12 multiview: object motion log: pair %u/%u: space: %u static draws (world == prevWorld) matched, the same "
        "world in both frames %u, shifted %u (median shift %.3f %.3f %.3f), median |translation| %.1f -> %s",
        obj.pairFirst, obj.pairFirst + 1, s.statics, s.same, s.shifted, s.shift[0], s.shift[1], s.shift[2],
        s.medianTranslation,
        !s.statics                  ? "not told (no static draw matched)"
        : s.shifted * 2 > s.statics ? "camera-relative (static objects move with the camera)"
                                    : "absolute (static objects keep their world)");
}

}  // namespace

void obj_draw(List* l, ListState& s, UINT indices, UINT instances) {
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (objArmed.load(std::memory_order_acquire) != stamp) return;  // (the frame end reset it before arming)
    ObjFrame& f = obj.frames[stamp & 1];
    if (f.stamp != stamp || f.closed || !f.rb) return;
    // (the block: root 2's CBV as the list set it; the list state hooks follow root CBVs)
    const D3D12_GPU_VIRTUAL_ADDRESS va = s.gfxCbv[2];
    if (!va) return void(f.noRoot2.fetch_add(1, std::memory_order_relaxed));
    ID3D12Resource* buf = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS lo = 0, hi = 0;
    AcquireSRWLockShared(&liveBufLock);
    auto it = liveBufs.upper_bound(va);
    if (it != liveBufs.begin() && (--it)->second.end >= va + kObjBlockBytes)
        buf = static_cast<ID3D12Resource*>(const_cast<void*>(it->second.buffer)), lo = it->first, hi = it->second.end;
    ReleaseSRWLockShared(&liveBufLock);
    if (!buf) return void(f.unseen.fetch_add(1, std::memory_order_relaxed));
    thread_local const void* lastBuf = nullptr;
    thread_local bool lastUpload = false;
    if (buf != lastBuf) {  // (an upload heap's buffer is always a copy source; any other's state isn't known)
        D3D12_HEAP_PROPERTIES hp{};
        lastUpload = SUCCEEDED(buf->GetHeapProperties(&hp, nullptr)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD;
        lastBuf = buf;
    }
    if (!lastUpload) return void(f.notUpload.fetch_add(1, std::memory_order_relaxed));
    (void)hi;
    const uint32_t slot = f.slots.fetch_add(1, std::memory_order_relaxed);
    if (slot >= kObjSlots) return void(f.overflow.fetch_add(1, std::memory_order_relaxed));
    const std::pair<uint64_t, uint64_t> h = pso_hashes(s.gamePso);
    f.meta[slot] = {h.first, h.second, indices, instances};
    Own own;
    l->CopyBufferRegion(f.rb.Get(), static_cast<UINT64>(slot) * kObjSlotBytes, buf, va - lo, kObjBlockBytes);
}

void obj_indirect() {
    const uint32_t stamp = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    if (objArmed.load(std::memory_order_relaxed) == stamp)
        obj.frames[stamp & 1].indirect.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace impl

void set_object_motion_log(bool on) {
    if (impl::objLogOn.exchange(on) == on) return;
    if (!on) impl::objArmed.store(0);
    log_line(on ? "d3d12 multiview: object motion log ON (ace_object_motion_log=1): every 10 s two consecutive frames' "
                  "direct draws' root-2 blocks copied on the GPU and read back late, numbers only"
                : "d3d12 multiview: object motion log off (ace_object_motion_log=0)");
}

void object_motion_frame() {
    using namespace impl;
    if (!objLogOn.load(std::memory_order_relaxed)) return;
    if (!is_active() || !device || !queue) return;
    std::lock_guard<std::mutex> lock(obj.lock);
    if (!aaStateHooked && aaListVtable) {  // (root CBVs followed: the list state hooks)
        const bool hooked = aa_state_hooks(true);
        if (!obj.saidHooks) {
            obj.saidHooks = true;
            logf("d3d12 multiview: object motion log: the list state hooks %s", hooked ? "on" : "NOT on: nothing read");
        }
    }
    if (!opts.liveEyes && !obj.saidUnready) {
        obj.saidUnready = true;
        log_line(
            "d3d12 multiview: object motion log: live eyes off: the game's buffers aren't followed, every block counts "
            "as 'buffer not seen made'");
    }
    if (!obj_setup()) return;
    const uint32_t now = static_cast<uint32_t>(frames.load(std::memory_order_relaxed) + 1);
    const ULONGLONG ms = GetTickCount64();
    if (obj.state == 0) {
        if (obj.pairsLogged >= kObjPairsMost || (obj.lastPair && ms - obj.lastPair < kObjEveryMs)) return;
        obj.pairFirst = now + 2;  // (two frames on: every list of them recorded after this)
        reset_frame(obj.frames[obj.pairFirst & 1], obj.pairFirst);
        reset_frame(obj.frames[(obj.pairFirst + 1) & 1], obj.pairFirst + 1);
        objArmed.store(obj.pairFirst);
        obj.state = 1;
        return;
    }
    if (obj.state == 1) {
        if (now == obj.pairFirst || now == obj.pairFirst + 1) {  // (the frame's lists submitted: our fence after them)
            ObjFrame& f = obj.frames[now & 1];
            f.fenceValue = ++obj.fenceValue;
            {
                Own own;
                queue->Signal(obj.fence.Get(), f.fenceValue);
            }
            f.closed.store(true);
            objArmed.store(now == obj.pairFirst ? now + 1 : 0);
            if (now == obj.pairFirst + 1) obj.state = 2;
        } else if (now > obj.pairFirst + 1) {
            objArmed.store(0), obj.state = 0, obj.lastPair = ms;  // (frames skipped past the pair: given up)
        }
        return;
    }
    const uint64_t done = obj.fence->GetCompletedValue();
    if (done == UINT64_MAX) return void(obj.state = 0);
    if (done < obj.frames[(obj.pairFirst + 1) & 1].fenceValue) return;  // (never waited for)
    analyse_pair();
    ++obj.pairsLogged;
    obj.lastPair = ms;
    obj.state = 0;
}

}  // namespace simqvfr::mv12

namespace simqvfr::mv12 {
ObjectMotionTestResult object_motion_last_for_tests() {
    std::lock_guard<std::mutex> lock(impl::obj.lock);
    return impl::obj.last;
}
void object_motion_every_for_tests(bool now) {  // (the tests: the next pair at once, not 10 s on)
    std::lock_guard<std::mutex> lock(impl::obj.lock);
    if (now) impl::obj.lastPair = 0;
}
bool object_motion_armed_for_tests() {
    return impl::objArmed.load() == static_cast<uint32_t>(impl::frames.load() + 1);
}
}  // namespace simqvfr::mv12
