// [experiment] ace_msaa_vectors_log: the recorder for frame generation's vectors under the game's MSAA. See
// msaa_vectors_log.h. (recon: framegen/ace-msaa-vectors)
#include "engine/multiview/msaa_vectors_log.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/msaa_diag.h"
#include "engine/multiview/mask_producers.h"
#include "engine/multiview/logic_msaa_vectors_log.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <string>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> msaaVectorsLogOn{false};

namespace {

constexpr uint32_t kMvlSlots = 64;        // the read-back ring
constexpr uint32_t kMvlCopiesMost = 60;   // resolve dispatches copied each time the key goes on: 30 frames an eye
constexpr uint32_t kMvlCopiesPerSecond = 4;  // ... spread: at most 4 a second (the menu's resolves don't spend them)
constexpr int kMvlSecondLinesMost = 120;     // the refused fills' summary lines each time the key goes on
constexpr uint64_t kMvlReadAfter = 4;     // frames before a slot is read (its list long executed)
constexpr ULONGLONG kMvlStatesMs = 5000;  // the states at the resolve: a line every 5 s
constexpr int kMvlStatesMost = 12;
constexpr int kMvlBindsMost = 32;  // fmt 35 bindings named a session

// The rows of the game's constant buffer (its root CBV) into our buffer: a stamp, then n float4 rows.
constexpr char kMvlRowsCs[] = R"(
cbuffer G : register(b0) { float4 g[32]; };
cbuffer K : register(b1) { uint n; uint stamp; uint pad0; uint pad1; };
RWByteAddressBuffer o : register(u0);
[numthreads(32, 1, 1)] void main(uint i : SV_DispatchThreadID) {
    if (i == 0) o.Store(0, stamp);
    if (i < n) o.Store4(16 + i * 16, asuint(g[i]));
})";

struct Slot {
    uint32_t stamp = 0;
    uint64_t frame = 0, hash = 0;
    int offsetRow = -1, offsetComp = -1, inverse = -1, previous = -1;
    uint32_t rows = 0, atlasW = 0;
};
struct Mvl {
    std::mutex lock;
    bool tried = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> scratch, readback;
    const uint8_t* mapped = nullptr;
    Slot slots[kMvlSlots];
    uint32_t next = 0, stampNext = 1, copies = 0, dropped = 0, ringFull = 0;
    bool currentSaid[2] = {};  // (the current block's check, once an eye)
    ULONGLONG copySecondAt = 0;
    uint32_t copiesThisSecond = 0;
    int secondLines = 0;
    SeenOnce<uintptr_t, 16> refusedSaid;  // the copy's and the setup's reasons, once each time the key goes on
    uint64_t notAsked = 0;                // resolves where msaa_again isn't asked to make the game's resolve again
    // The states at the resolve, the (b) path.
    ULONGLONG statesAt = 0;
    int statesSaid = 0;
    uint64_t compSkips = 0, resolves = 0;
    // The depth fill's refusals: the fill's reason, the depth room's state reason, the multisampled depth's.
    MvlReasons why, roomState, msState;
    ULONGLONG secondAt = 0;
    uint64_t refusedSec = 0;
    // fmt 35 bindings named.
    std::vector<uint64_t> binds;
};
Mvl mvl;
std::atomic<bool> mvlRearm{false};  // the key just went on: a fresh budget (taken under mvl.lock)

// A reason our recorder did nothing: one line each time the key goes on. (under mvl.lock)
void mvl_said(const char* why) {
    if (mvl.refusedSaid.first(reinterpret_cast<uintptr_t>(why)))
        logf("d3d12 multiview: msaa vectors log: no matrices copied: %s", why);
}
std::atomic<ID3D12Resource*> mvlDepthRoom{nullptr};  // the room the depth fill was refused for, last

// Our pass's pipeline and buffers, made once (under mvl.lock).
bool mvl_setup() {
    if (mvl.pso) return true;
    if (mvl.tried || !device) return false;
    mvl.tried = true;
    Own own;
    ComPtr<ID3DBlob> cs, errors, blob;
    if (FAILED(D3DCompile(kMvlRowsCs, sizeof(kMvlRowsCs) - 1, "mv12_mvl_rows", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &cs, &errors))) {
        log_line("d3d12 multiview: msaa vectors log: our pass didn't compile: no matrices recorded");
        return false;
    }
    const auto fail = [](const char* why) { return mvl_said(why), false; };
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, 4};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mvl.root))))
        return fail("our pass's root signature not made");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = mvl.root.Get();
    pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mvl.pso))))
        return fail("our pass's pipeline not made");
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kMvlSlotBytes;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, back{D3D12_HEAP_TYPE_READBACK};
    if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&mvl.scratch))))
        return fail("our scratch buffer not made");
    bd.Width = static_cast<UINT64>(kMvlSlotBytes) * kMvlSlots;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    void* at = nullptr;
    if (FAILED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&mvl.readback))) ||
        FAILED(mvl.readback->Map(0, nullptr, &at)))
        return fail("our read-back ring not made or not mapped");
    mvl.mapped = static_cast<const uint8_t*>(at);
    return true;
}

void rows_text(std::string& out, const float* rows, uint32_t n, int first, const char* what) {
    char one[192];
    if (first < 0 || static_cast<uint32_t>(first) + 4 > n) {
        std::snprintf(one, sizeof(one), "; %s not in the copied rows", what);
        out += one;
        return;
    }
    std::snprintf(one, sizeof(one), "; %s (rows %d-%d):", what, first, first + 3);
    out += one;
    for (int r = 0; r < 4; ++r) {
        const float* v = rows + 4 * (first + r);
        std::snprintf(one, sizeof(one), " [%.6g %.6g %.6g %.6g]", v[0], v[1], v[2], v[3]);
        out += one;
    }
}

// Each slot whose list has long run and whose stamp is there: its line, the slot free (under mvl.lock).
void read_slots(uint64_t now) {
    for (Slot& slot : mvl.slots) {
        if (!slot.stamp || now < slot.frame + kMvlReadAfter) continue;
        const uint8_t* at = mvl.mapped + (&slot - mvl.slots) * kMvlSlotBytes;
        if (!mvl_slot_ready(at, slot.stamp)) {
            if (now > slot.frame + 120) slot.stamp = 0, ++mvl.dropped;  // (never there: its list not run)
            continue;
        }
        float rows[kMvlRows * 4];
        std::memcpy(rows, at + 16, sizeof(rows));
        const int c = slot.offsetComp < 0 ? 0 : slot.offsetComp;
        const float* row = slot.offsetRow >= 0 && static_cast<uint32_t>(slot.offsetRow) < slot.rows
                               ? rows + 4 * slot.offsetRow
                               : nullptr;
        const float ox = row && c < 4 ? row[c] : 0, oy = row && c + 1 < 4 ? row[c + 1] : 0;
        const float sx = row && c + 2 < 4 ? row[c + 2] : 0, sy = row && c + 3 < 4 ? row[c + 3] : 0;
        const int eye = mvl_eye_of(ox, sx, slot.atlasW);
        std::string text;
        char head[256];
        std::snprintf(head, sizeof(head),
                      "d3d12 multiview: msaa vectors log: matrices: frame %llu, eye %d (cs %016llx): viewport row %d "
                      "from component %d: offset %.1f,%.1f size %.1f,%.1f (atlas %u wide)",
                      static_cast<unsigned long long>(slot.frame), eye, static_cast<unsigned long long>(slot.hash),
                      slot.offsetRow, c, ox, oy, sx, sy, slot.atlasW);
        text = head;
        rows_text(text, rows, slot.rows, slot.inverse, "inverse block");
        rows_text(text, rows, slot.rows, slot.previous, "previous block");
        log_line(text.c_str());
        // The block right after the inverse (ACE: rows 7-10): the non-inverted view-projection of now when the inverse
        // x it is the identity (frame generation's volumes need it).
        const int cur = slot.inverse + 4;
        if (slot.inverse >= 0 && static_cast<uint32_t>(cur) + 4 <= slot.rows && cur != slot.previous &&
            !mvl.currentSaid[eye & 1]) {
            double worst = 0;
            const float* a = rows + 4 * slot.inverse;
            const float* m = rows + 4 * cur;
            double p[4][4] = {};
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 4; ++j)
                    for (int k = 0; k < 4; ++k) p[i][j] += static_cast<double>(a[i * 4 + k]) * m[k * 4 + j];
            const double s = p[3][3];
            for (int i = 0; i < 4 && s != 0; ++i)
                for (int j = 0; j < 4; ++j) worst = std::max(worst, std::fabs(p[i][j] / s - (i == j ? 1.0 : 0.0)));
            const bool identity = s != 0 && worst < 1e-3;
            mvl.currentSaid[eye & 1] = true;
            logf(
                "d3d12 multiview: msaa vectors log: current block: eye %d: the inverse block (rows %d-%d) x rows %d-%d "
                "= the identity within %.3g -> rows %d-%d %s",
                eye, slot.inverse, slot.inverse + 3, cur, cur + 3, worst, cur, cur + 3,
                identity ? "ARE the non-inverted view-projection of now" : "are NOT the non-inverted view-projection");
        }
        slot.stamp = 0;
    }
}

// The resolve's constant buffer rows copied by our pass, on its list right after its dispatch (under mvl.lock).
void copy_rows(List* l, ListState& s, const MsaaPipe& pipe) {
    if (mvl.copies >= kMvlCopiesMost || !mvl_setup()) return;
    const ULONGLONG ms = GetTickCount64();
    if (ms - mvl.copySecondAt >= 1000) mvl.copySecondAt = ms, mvl.copiesThisSecond = 0;
    if (mvl.copiesThisSecond >= kMvlCopiesPerSecond) return;  // (spread over the session, not spent at once)
    const dxil::MsaaResolveShape& r = pipe.shape;
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    if (!shape) return mvl_said("the resolve's root signature isn't one we read");
    int cbParam = -1;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& ts = shape->params[i];
        if (ts.rootCbv && ts.cbvReg == r.cbReg && ts.cbvSpace == r.cbSpace && s.computeKind[i] == 3)
            cbParam = static_cast<int>(i);
    }
    if (cbParam < 0 || !s.computeVa[cbParam])
        return mvl_said("the resolve's constant buffer isn't a root CBV we saw bound");
    const uint32_t at = mvl.next % kMvlSlots;
    Slot& slot = mvl.slots[at];
    if (slot.stamp) return ++mvl.ringFull, mvl_said("the read-back ring is full (its slots not read yet)");
    ++mvl.next, ++mvl.copiesThisSecond;
    Geometry g;
    slot = Slot{};
    slot.stamp = mvl.stampNext++;
    slot.frame = frames.load(std::memory_order_relaxed);
    slot.hash = pipe.hash;
    slot.offsetRow = r.offsetRow, slot.offsetComp = r.offsetComp, slot.inverse = r.inverse, slot.previous = r.previous;
    slot.rows = std::min<uint32_t>((r.cbSize + 15) / 16, kMvlRows);
    slot.atlasW = geometry_now(g) ? 2 * g.eyeW : 0;
    const uint32_t k[4] = {slot.rows, slot.stamp, 0, 0};
    D3D12_RESOURCE_BARRIER b[1] = {};
    Own own;
    psoOriginal(l, mvl.pso.Get());
    computeRootSigOriginal(l, mvl.root.Get());
    computeCbvOriginal(l, 0, s.computeVa[cbParam]);
    computeConstsOriginal(l, 1, 4, k, 0);
    // (a buffer: COMMON at each of our uses, its state decaying there after the list ran)
    b[0].Transition = {mvl.scratch.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(l, 1, b);
    computeUavOriginal(l, 2, mvl.scratch->GetGPUVirtualAddress());
    dispatchOriginal(l, 1, 1, 1);
    b[0].Transition = {mvl.scratch.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    barrierOriginal(l, 1, b);
    copyBufferOriginal(l, mvl.readback.Get(), static_cast<UINT64>(at) * kMvlSlotBytes, mvl.scratch.Get(), 0,
                       kMvlSlotBytes);
    b[0].Transition = {mvl.scratch.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
    barrierOriginal(l, 1, b);
    restore_compute(l, s);  // (the game's pipeline, root and arguments as they were)
    ++mvl.copies;
}

// A resource's slice 1 state as `l` sees it and, when not set by this list, the carried state's own reason.
const char* state_reason(List* l, const ListState& s, ID3D12Resource* r) {
    Room info{};
    if (!r || !room_of(r, &info)) return "not a room";
    const FocusStore store = focus_store(r, info);
    const UINT sub = store.sub(0);
    D3D12_RESOURCE_STATES st{};
    if (state_in_flight(s, store.resource, sub)) return "a split barrier begun in this list, not ended";
    if (state_in_list(s, store.resource, sub, st)) return "set by this list's barriers (exact)";
    const char* carried = nullptr;
    if (!closed_state_exact(store.resource, sub, l, st, carried)) return "no closed list left it a state";
    return carried ? carried : "carried exactly from the list that closed last";
}

void second(ULONGLONG ms) {
    if (!mvl.secondAt) mvl.secondAt = ms;
    if (ms - mvl.secondAt < 1000 || !mvl.refusedSec || mvl.secondLines >= kMvlSecondLinesMost) return;
    const double span = (ms - mvl.secondAt) / 1000.0;
    mvl.secondAt = ms;
    const bool last = ++mvl.secondLines == kMvlSecondLinesMost;
    std::string text;
    const auto add = [&](const char* what, const MvlReasons& t) {
        text += what;
        for (int i = 0; i < kMvlReasons && t.why[i]; ++i) {
            char one[200];
            std::snprintf(one, sizeof(one), "%s%llu \"%s\"", i ? ", " : " ", static_cast<unsigned long long>(t.n[i]),
                          t.why[i]);
            text += one;
        }
        if (t.overflow) text += " (and others)";
    };
    add("the fill's reasons:", mvl.why);
    add("; the depth room's slice 1:", mvl.roomState);
    add("; the multisampled depth's slice 1:", mvl.msState);
    logf(
        "d3d12 multiview: msaa vectors log: depth fills refused %llu in the last %.1f s (since the key went on, by "
        "reason): %s%s",
        static_cast<unsigned long long>(mvl.refusedSec), span, text.c_str(),
        last ? " (the last of these lines until the key goes on again)" : "");
    mvl.refusedSec = 0;
}

}  // namespace

void mvl_resolve(List* l, ListState& s) {
    if (!mvl_on() || ownCalls || !s.gamePso || !is_active() || !device) return;
    const std::shared_ptr<const MsaaPipe> pipe = msaa_pipe(s.gamePso);
    if (!pipe || !pipe->shape.found) return;
    std::lock_guard<std::mutex> lock(mvl.lock);
    if (mvlRearm.exchange(false)) {  // (the key just went on: a fresh budget, the reasons said again)
        mvl.copies = mvl.copiesThisSecond = 0;
        mvl.statesSaid = mvl.secondLines = 0;
        mvl.refusedSaid = {};
        if (!mvl.pso) mvl.tried = false;
    }
    ++mvl.resolves;
    // (as msaa_again decides before it looks at the pipeline: whether it is asked at all)
    const char* notAsked = opts.msaaFocus < 2            ? "not asked: ace_multiview_msaa_focus below 2"
                           : !(opts.stages & kStagePost) ? "not asked: the post stage off"
                           : opts.postChain              ? "not asked: the post chain on"
                           : opts.debugImage             ? "not asked: the debug image on"
                                                         : nullptr;
    if (notAsked)
        ++mvl.notAsked;
    else
        mvl.compSkips += s.comp ? 1 : 0;
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        mvl_said("the resolve is on a list that isn't a direct one");
    else if (s.renderPass)
        mvl_said("the resolve is inside a render pass");
    else
        copy_rows(l, s, *pipe);
    read_slots(frames.load(std::memory_order_relaxed));
    const ULONGLONG ms = GetTickCount64();
    if (mvl.statesSaid >= kMvlStatesMost || ms - mvl.statesAt < kMvlStatesMs) return;
    mvl.statesAt = ms;
    ++mvl.statesSaid;
    std::string depth, room;
    ID3D12Resource* msDepth = msaaDepthRoom.load(std::memory_order_relaxed);
    ID3D12Resource* depthRoom = mvlDepthRoom.load(std::memory_order_relaxed);
    Room info{};
    if (msDepth && room_of(msDepth, &info)) slice1_state_text(depth, l, s, msDepth, info);
    if (depthRoom && room_of(depthRoom, &info)) slice1_state_text(room, l, s, depthRoom, info);
    logf(
        "d3d12 multiview: msaa vectors log: at the game's resolve (cs %016llx, list %p): the multisampled depth %p: %s "
        "(%s); the depth room %p: %s (%s); the resolve made again for the focus views: %s (of %llu resolves seen: "
        "%llu not asked, %llu skipped for focus textures; the ring full %u times)",
        static_cast<unsigned long long>(pipe->hash), static_cast<void*>(l), static_cast<void*>(msDepth),
        depth.empty() ? "not known" : depth.c_str(), state_reason(l, s, msDepth), static_cast<void*>(depthRoom),
        room.empty() ? "none refused yet" : room.c_str(), state_reason(l, s, depthRoom),
        notAsked ? notAsked
        : s.comp ? "skipped: focus textures in use (msaa_again doesn't make it again for them yet)"
                 : "asked (msaa_again's own lines say made or why not)",
        static_cast<unsigned long long>(mvl.resolves), static_cast<unsigned long long>(mvl.notAsked),
        static_cast<unsigned long long>(mvl.compSkips), mvl.ringFull);
}

void mvl_fill_refused(List* l, const ListState& s, ID3D12Resource* room, ID3D12Resource* msDepth, const char* why) {
    if (!mvl_on() || !why) return;
    mvlDepthRoom.store(room, std::memory_order_relaxed);
    const char* roomWhy = state_reason(l, s, room);
    const char* msWhy = state_reason(l, s, msDepth);
    std::lock_guard<std::mutex> lock(mvl.lock);
    ++mvl.refusedSec;
    const bool fresh = mvl.why.add(why) | mvl.roomState.add(roomWhy) | mvl.msState.add(msWhy);
    if (fresh) {  // (a combination not seen yet: which list left which state)
        std::string a, b;
        Room info{};
        if (room && room_of(room, &info)) slice1_state_text(a, l, s, room, info);
        if (msDepth && room_of(msDepth, &info)) slice1_state_text(b, l, s, msDepth, info);
        logf(
            "d3d12 multiview: msaa vectors log: depth fill refused on list %p (queue %p): %s; the depth room %p: %s "
            "(%s); the multisampled depth %p: %s (%s)",
            static_cast<void*>(l),
            [&] {
                const void* q = nullptr;
                AcquireSRWLockShared(&closedLock);
                if (const auto it = listQueue.find(l); it != listQueue.end()) q = it->second;
                ReleaseSRWLockShared(&closedLock);
                return q;
            }(),
            why, static_cast<void*>(room), a.c_str(), roomWhy, static_cast<void*>(msDepth), b.c_str(), msWhy);
    }
    second(GetTickCount64());
}

void mvl_room_bound(const ListState& s, ID3D12Resource* room, int kind) {
    if (!mvl_on() || !room) return;
    Room info{};
    if (!room_of(room, &info) || info.format != DXGI_FORMAT_R16G16_UNORM) return;
    const uint64_t key = (reinterpret_cast<uint64_t>(s.gamePso) * 1099511628211ull) ^ static_cast<uint64_t>(kind);
    std::lock_guard<std::mutex> lock(mvl.lock);
    if (mvl.binds.size() >= kMvlBindsMost || std::find(mvl.binds.begin(), mvl.binds.end(), key) != mvl.binds.end())
        return;
    mvl.binds.push_back(key);
    static const char* kKinds[3] = {"a render target", "an SRV", "a UAV"};
    const D3D12_RESOURCE_DESC d = real_desc(room);
    const unsigned long long cs = cs_hash(s.gamePso);
    logf(
        "d3d12 multiview: msaa vectors log: the fmt 35 room %p (%llux%u, %u mips, %u sample(s)) bound as %s with "
        "the pipeline set at the time %p (%s %016llx)",
        static_cast<void*>(room), static_cast<unsigned long long>(d.Width), d.Height, static_cast<unsigned>(info.mips),
        info.samples, kKinds[kind < 0 || kind > 2 ? 1 : kind], static_cast<const void*>(s.gamePso),
        cs ? "cs" : "graphics, no cs hash", cs);
}

}  // namespace impl

void set_msaa_vectors_log(bool on) {
    if (on && !impl::msaaVectorsLogOn.load()) impl::mvlRearm.store(true);  // (a fresh budget each time it goes on)
    if (impl::msaaVectorsLogOn.exchange(on) != on)
        logf("d3d12 multiview: msaa vectors log %s (ace_msaa_vectors_log=%d)",
             on ? "on: under the game's MSAA its resolve's matrices (60 copies, 4/s), the depth's states there, each "
                  "refused depth fill's reasons and the fmt 35 room's users, as numbers in the log"
                : "off",
             on ? 1 : 0);
}

void set_msaa_depth_fill_own_list(bool on) {
    if (impl::depthFillOwnList.exchange(on) != on)
        logf("d3d12 multiview: screen masks: MSAA depth fill %s (ace_msaa_depth_fill_own_list=%d)",
             on ? "in the list that writes the depth room (its states exact there)"
                : "at the producer's draw, as before",
             on ? 1 : 0);
}
void set_msaa_depth_room_for_tests(ID3D12Resource* depth) {
    impl::msaaDepthRoom.store(depth);
}

}  // namespace simqvfr::mv12
