// The deferred redraw: its ring, the camera motion pass and its own textures.
#include "engine/multiview/deferred_camera.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/deferred_capture.h"

namespace simqvfr::mv12 {
namespace impl {

// Focus textures: each list submitted lets its set go (moved into `letGo`, released when the hook returns: the grave
// then keeps the textures kGraveFrames for the GPU). Before the lists go to the queue, as stamp_lists: a list reset on
// another thread once they went can't race with us. Nothing after this reads a submitted recording's set: focus AA's
// work and final pass captures hold their own. A list that used a set and is executed again without a reset may read
// textures already released: that can't be made right here; counted and said.
void comp_submitted(UINT n, ID3D12CommandList* const* cmds, std::vector<std::shared_ptr<const CompSet>>& letGo) {
    if (compKeepListSets.load(std::memory_order_relaxed)) return;
    struct Again {
        const void* list;
        uint64_t epoch;
        bool alive;
    };
    std::vector<Again> again;
    AcquireSRWLockShared(&listLock);
    for (UINT i = 0; i < n; ++i) {
        const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
        if (it == lists.end() || !it->second) continue;
        ListState& s = *it->second;
        if (s.comp) {
            if (comp_used(s)) {
                s.compLetGo = true;
                s.compWas = s.comp;
            }
            letGo.push_back(comp_let_go(s));
        } else if (s.compLetGo) {
            again.push_back({cmds[i], s.compEpoch, !s.compWas.expired()});
        }
    }
    ReleaseSRWLockShared(&listLock);
    for (const Again& a : again) {
        const uint64_t total = compReexecuted.fetch_add(1, std::memory_order_relaxed) + 1;
        if (say(kSayCompReexec, 8))
            logf(
                "d3d12 multiview: focus textures: list %p executed again without a reset after set %llu was let go at "
                "its first submission (the set %s): its focus draws may read released textures (%llu such so far)",
                a.list, static_cast<unsigned long long>(a.epoch),
                a.alive ? "still alive now" : "already released: its textures freed after the grave's frames",
                static_cast<unsigned long long>(total));
    }
}
std::shared_ptr<DeferredRing> deferred_ring(ID3D12CommandQueue* q) {
    ComPtr<ID3D12Device> d;
    {
        Own own;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&d)))) return nullptr;
    }
    std::lock_guard<std::mutex> lock(deferredRingsLock);
    std::shared_ptr<DeferredRing>& slot = deferredRings[q];
    if (slot && slot->device == d.Get()) return slot->failed ? nullptr : slot;
    for (auto it = deferredGraveyard.begin(); it != deferredGraveyard.end();)
        it = !(*it)->fence || (*it)->fence->GetCompletedValue() >= (*it)->counter ? deferredGraveyard.erase(it)
                                                                                  : std::next(it);
    if (slot) deferredGraveyard.push_back(std::move(slot));
    auto r = std::make_shared<DeferredRing>();
    r->device = d.Get();
    const D3D12_COMMAND_LIST_TYPE type = q->GetDesc().Type;
    Own own;
    bool ok = type == D3D12_COMMAND_LIST_TYPE_DIRECT &&
              SUCCEEDED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r->fence)));
    for (uint32_t i = 0; ok && i < DeferredRing::kSlots; ++i)
        ok = SUCCEEDED(d->CreateCommandAllocator(type, IID_PPV_ARGS(&r->alloc[i])));
    ok = ok && SUCCEEDED(d->CreateCommandList(0, type, r->alloc[0].Get(), nullptr, IID_PPV_ARGS(&r->list))) &&
         SUCCEEDED(r->list->Close());
    r->failed = !ok;
    logf("d3d12 multiview: focus aa: our deferred lists on queue %p %s", static_cast<const void*>(q),
         ok ? "made (focus AA and the final pass drawn again right after the game's submission)"
            : "NOT made (not a direct queue, or refused): the final pass drawn again in the game's list instead");
    slot = r;
    return ok ? r : nullptr;
}
// The captures our deferred lists drew from, let go as soon as each list's fence passed (`wait`: the tests, after
// waiting for the last one), so the game's textures are freed about when it releases them. Destroyed outside every
// lock (a release may free a room texture, whose release takes the jobs' lock).
void release_held(bool wait) {
    std::vector<std::shared_ptr<DeferredRing>> rings;
    {
        std::lock_guard<std::mutex> lock(deferredRingsLock);
        for (auto& [q, ring] : deferredRings) rings.push_back(ring);
    }
    std::vector<FinalCapture> gone;
    for (const std::shared_ptr<DeferredRing>& ring : rings) {
        if (!ring || !ring->fence) continue;
        if (wait && ring->fence->GetCompletedValue() < ring->counter)
            ring->fence->SetEventOnCompletion(ring->counter, nullptr);
        std::lock_guard<std::mutex> lock(ring->lock);
        const uint64_t done = ring->fence->GetCompletedValue();
        for (uint32_t k = 0; k < DeferredRing::kSlots; ++k)
            if (!ring->held[k].empty() && done >= ring->value[k]) {
                for (FinalCapture& f : ring->held[k]) gone.push_back(std::move(f));
                ring->held[k].clear();
            }
    }
}
ID3D12CommandQueue* deferredLastQueue = nullptr;
uint64_t deferredLastValue = 0;
uint64_t deferredLastFrame = 0;  // frames when it was submitted (the frame frame() closes next)
std::atomic<uint64_t> deferredImageMatched{0}, deferredImageWaits{0};  // (the tests) debug_image saw this frame's
ID3D12Device* deferredLastDevice = nullptr;  // (identity: no wait across devices)

// A texture our redraw reads: its state for every subresource the same in the book (book_state's rules), else why.
bool deferred_read_state(ID3D12Resource* r, D3D12_RESOURCE_STATES& out, const char*& why) {
    const D3D12_RESOURCE_DESC d = real_desc(r);
    const uint32_t subs = static_cast<uint32_t>(d.MipLevels ? d.MipLevels : 1) *
                          (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : d.DepthOrArraySize);
    if (subs > 64) return why = "a texture it reads has over 64 subresources", false;
    for (uint32_t i = 0; i < subs; ++i) {
        D3D12_RESOURCE_STATES st{};
        if (!book_state(r, i, st, why)) return false;
        if (i && st != out) return why = "a texture it reads isn't in one state across its subresources", false;
        out = st;
    }
    return true;
}

// Once per room (up to 8): what wrote a room focus_aa's work uses after its trigger, in the trigger's list and in
// later submissions, so a run tells what the focus AA's input holds at the end of the submission.
void say_written_after(const AaJob& j, const std::unordered_map<const void*, uint64_t>& seqOf) {
    static std::mutex lock;
    static std::vector<const void*> named;
    const ID3D12Resource* const used[4] = {j.in[0], j.in[1], j.in[2], j.target};
    const char* const role[4] = {"colour", "depth", "motion", "hand-back target"};
    for (int u = 0; u < 4; ++u) {
        if (!used[u]) continue;
        uint32_t writes = 0, intoSlice1 = 0;
        std::string writers;
        int listed = 0;
        for (size_t i = 0; i < j.writtenAfter.size(); ++i) {
            if (j.writtenAfter[i] != used[u]) continue;
            const ListState::RoomWriteInfo w =
                i < j.writtenAfterInfo.size() ? j.writtenAfterInfo[i] : ListState::RoomWriteInfo{};
            writes += w.n;
            if (w.both) intoSlice1 += w.n;
            if (listed < 4) {
                char t[200];
                if (w.writer) {
                    std::pair<uint64_t, uint64_t> h{};
                    AcquireSRWLockShared(&vsHashLock);
                    if (const auto it = vsHashes.find(static_cast<ID3D12PipelineState*>(const_cast<void*>(w.writer)));
                        it != vsHashes.end())
                        h = it->second;
                    ReleaseSRWLockShared(&vsHashLock);
                    std::snprintf(t, sizeof(t), "%sa draw by pipeline %p (vs %016llx ps %016llx) x%u (%s)",
                                  listed ? ", " : "", w.writer, static_cast<unsigned long long>(h.first),
                                  static_cast<unsigned long long>(h.second), w.n,
                                  w.both ? "both slices" : "slice 0 only");
                } else
                    std::snprintf(t, sizeof(t), "%s%s x%u (%s)", listed ? ", " : "", w.why ? w.why : "a copy or clear",
                                  w.n, w.both ? "both slices" : "slice 0 only");
                writers += t;
                ++listed;
            }
        }
        const auto seq = seqOf.find(used[u]);
        const bool later = seq != seqOf.end() && seq->second > j.submitSeq;
        if (!writes && !later) continue;
        {
            std::lock_guard<std::mutex> hold(lock);
            if (named.size() >= 8 || std::find(named.begin(), named.end(), used[u]) != named.end()) continue;
            named.push_back(used[u]);
        }
        const D3D12_RESOURCE_DESC d = real_desc(const_cast<ID3D12Resource*>(used[u]));
        logf(
            "d3d12 multiview: focus aa: deferred: eye %d's %s room %p (%llux%u fmt %d) written after its trigger: %u "
            "write(s) in the trigger's list after it, %u into slice 1 (what the focus AA reads)%s%s; %s; the focus "
            "AA takes its contents at the end of the submission",
            j.eye, role[u], static_cast<const void*>(used[u]), static_cast<unsigned long long>(d.Width), d.Height,
            static_cast<int>(d.Format), writes, intoSlice1, writes ? ": " : "", writers.c_str(),
            later ? "a later submission wrote it too" : "no later submission wrote it");
    }
}
// (the check's second half, in our deferred list: both centre texels to the readback, the game's from the book's state)
void depth_check_compare(ID3D12Resource* gameDepth) {
    std::lock_guard<std::mutex> lock(depthCheck.lock);
    if (depthCheck.stage != 1 || !deferredRecording) return;
    Geometry g;
    if (!geometry_now(g) || !g.eyeW) return;
    D3D12_RESOURCE_STATES st{};
    const char* why = "";
    if (!book_state(gameDepth, 0, st, why)) return;
    ID3D12GraphicsCommandList* l = deferredRecording;
    const D3D12_BOX centre{g.eyeW / 2, g.eyeH / 2, 0, g.eyeW / 2 + 1, g.eyeH / 2 + 1, 1};
    ID3D12Resource* src[2] = {depthCheck.eye.Get(), gameDepth};
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = {src[0], 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[1].Transition = {gameDepth, 0, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    const UINT nb = st == D3D12_RESOURCE_STATE_COPY_SOURCE ? 1 : 2;
    Own own;
    barrierOriginal(l, nb, b);
    for (int i = 0; i < 2; ++i) {
        D3D12_TEXTURE_COPY_LOCATION to{depthCheck.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            from{src[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        to.PlacedFootprint = {static_cast<UINT64>(i) * 512, {real_desc(src[i]).Format, 1, 1, 1, 256}};
        if (i == 1) to.PlacedFootprint.Footprint.Format = aa_typed(real_desc(gameDepth).Format);
        copyRegionOriginal(l, &to, 0, 0, 0, &from, &centre);
    }
    for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    barrierOriginal(l, nb, b);
    depthCheck.gameDepth = gameDepth;
    depthCheck.frame = frames.load();
    depthCheck.stage = 2;
}
// Camera motion for the focus views (the game's packing pass found): where our vectors copy is zero, the position
// rebuilt from our depth copy with the packing pass's inverse rows of the eye's constant buffer (read by its GPU
// address: this frame's, still valid right after the game's submission) and projected with its current and previous
// rows; k x (current - previous) NDC written in the vectors' own convention. Each focus texel's eye NDC from the drawn
// slot geometry's box. One dispatch for both eyes (the eye's buffer by its pixel offset row: the lower x the left).
constexpr char kCameraMotionCs[] = R"(
cbuffer K : register(b0) { float2 eyeSize; uint2 focusSize; uint4 rects; float4 origins; float2 density;
                           float2 factor; uint4 rowsAt; uint yNeg; uint3 pad; };
cbuffer PA : register(b1) { float4 ra[32]; };
cbuffer PB : register(b2) { float4 rb[32]; };
Texture2D<float> depthT : register(t0);
RWTexture2D<float2> vec : register(u0);
RWByteAddressBuffer count : register(u1);
float4 row(bool a, uint i) { return a ? ra[i] : rb[i]; }
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= 2 * focusSize.x || id.y >= focusSize.y) return;
    const uint eye = id.x >= focusSize.x ? 1 : 0;
    const uint2 local = uint2(id.x - eye * focusSize.x, id.y);
    const uint2 px = uint2((eye ? rects.z : rects.x) + local.x, (eye ? rects.w : rects.y) + local.y);
    const float2 v = vec[px];
    if (v.x != 0 || v.y != 0) return;
    const float pa = ra[rowsAt.w].x, pb = rb[rowsAt.w].x;
    if (pa == pb) return;  // (the two dispatches' eyes can't be told apart: nothing written)
    const bool useA = (eye == 0) == (pa < pb);
    const float2 ep = (eye ? origins.zw : origins.xy) + (float2(local) + 0.5) / density;
    const float2 uv = ep / eyeSize;
    const float4 n = float4(uv.x * 2 - 1, yNeg ? 1 - uv.y * 2 : uv.y * 2 - 1, depthT[px], 1);
    float4 P = 0;
    [unroll] for (uint k = 0; k < 4; ++k) P += row(useA, rowsAt.x + k) * n[k];
    const float4 w = float4(P.xyz / P.w, 1);
    float4 c = 0, q = 0;
    [unroll] for (uint j = 0; j < 4; ++j) {
        c += row(useA, rowsAt.y + j) * w[j];
        q += row(useA, rowsAt.z + j) * w[j];
    }
    vec[px] = (c.xy / c.w - q.xy / q.w) * factor;
    count.InterlockedAdd(0, 1);
})";
bool camera_setup(ID3D12Device* d) {
    if (cam.device != d) cam = {}, cam.device = d;
    if (cam.ready) return true;
    if (cam.tried) return false;
    cam.tried = true;
    Own own;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{DXGI_FORMAT_R16G16_FLOAT};
    if (FAILED(d->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
        !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
        return cam.why = "this GPU can't read RG16F through a UAV", false;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kCameraMotionCs, sizeof(kCameraMotionCs) - 1, "mv12_camera_motion", nullptr, nullptr, "main",
                          "cs_5_0", 0, 0, &code, &errors)))
        return cam.why = "its shader didn't compile", false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0}};
    D3D12_ROOT_PARAMETER p[5] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 28};
    p[1].ParameterType = p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].Descriptor = {1, 0};
    p[2].Descriptor = {2, 0};
    p[3].ParameterType = p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[3].DescriptorTable = {1, &ranges[0]};
    p[4].DescriptorTable = {1, &ranges[1]};
    const D3D12_ROOT_SIGNATURE_DESC rd{5, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(d, 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&cam.root))))
        return cam.why = "its root signature", false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = cam.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 24,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           256,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&cam.pso))) ||
        FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cam.heap))) ||
        FAILED(d->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&cam.counter))))
        return cam.why = "its pipeline, heap or counter", false;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(d->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&cam.zero))) ||
        FAILED(d->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&cam.readback))))
        return cam.why = "its buffers", false;
    void* z = nullptr;
    if (SUCCEEDED(cam.zero->Map(0, nullptr, &z))) {
        std::memset(z, 0, 256);
        cam.zero->Unmap(0, nullptr);
    }
    cam.step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    cam.ready = true;
    return true;
}
const char* camera_motion(ID3D12GraphicsCommandList* l, const FinalCapture& f,
                          std::vector<ComPtr<ID3D12Resource>>& keep) {
    PackingCapture pc;
    {
        std::lock_guard<std::mutex> lock(packingCapture.lock);
        pc.frame = packingCapture.frame, pc.pso = packingCapture.pso, pc.n = packingCapture.n;
        pc.va[0] = packingCapture.va[0], pc.va[1] = packingCapture.va[1];
    }
    const uint64_t now = frames.load(std::memory_order_relaxed);
    if (!pc.n || pc.frame + 1 < now)
        return "deferred: the packing pass's dispatches not seen this frame (no camera motion)";
    if (pc.n != 2) return "deferred: the packing pass dispatched other than once per eye this frame (no camera motion)";
    const std::shared_ptr<const PackingPass> pp = packing_of(pc.pso);
    if (!pp) return "deferred: the packing pass's pipeline no longer known";
    RoleCopy d, v;
    {
        std::lock_guard<std::mutex> lock(roleLock);
        d = roleCopy[1];
        v = roleCopy[2];
    }
    if (!d.tex || !v.tex) return "deferred: our depth or vectors copy not made";
    ComPtr<ID3D12Device> dev;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return "deferred: our list's device not answered";
    std::lock_guard<std::mutex> lock(camLock);
    if (!camera_setup(dev.Get())) {
        if (say(kSayFocusAaCamera, 4)) logf("d3d12 multiview: focus aa: camera motion off: %s", cam.why.c_str());
        return "deferred: camera motion off (its line says why)";
    }
    Geometry g;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[f.plan.slot % kFrames];
    ReleaseSRWLockShared(&geometryLock);
    if (!g.eyeW || !g.focusW) return "deferred: no geometry in the final pass's slot";
    uint32_t rect[2][4];
    float density[2];
    focus_rects(g, rect, density);
    const FocusPlace p0 = focus_place(g, 0), p1 = focus_place(g, 1);
    const dxil::CameraMotionEncoding& e = pp->enc;
    uint32_t k[28] = {};
    auto fl = [](float x) {
        uint32_t u;
        std::memcpy(&u, &x, 4);
        return u;
    };
    k[0] = fl(static_cast<float>(g.eyeW)), k[1] = fl(static_cast<float>(g.eyeH));
    k[2] = g.focusW, k[3] = g.focusH;
    k[4] = rect[0][0], k[5] = rect[0][1], k[6] = rect[1][0], k[7] = rect[1][1];
    k[8] = fl(p0.origin[0]), k[9] = fl(p0.origin[1]), k[10] = fl(p1.origin[0]), k[11] = fl(p1.origin[1]);
    k[12] = fl(density[0]), k[13] = fl(density[1]);
    if (camShiftOn && density[0] > 0 && density[1] > 0) {  // (focus quality: the depth drawn moved by the shift)
        k[8] = fl(p0.origin[0] - camShift[0][0] / density[0]), k[9] = fl(p0.origin[1] - camShift[0][1] / density[1]);
        k[10] = fl(p1.origin[0] - camShift[1][0] / density[0]), k[11] = fl(p1.origin[1] - camShift[1][1] / density[1]);
    }
    k[14] = fl(e.factor[0]), k[15] = fl(e.factor[1]);
    k[16] = static_cast<uint32_t>(e.inverse), k[17] = static_cast<uint32_t>(e.current);
    k[18] = static_cast<uint32_t>(e.previous), k[19] = static_cast<uint32_t>(e.pixelOffsetRow);
    k[20] = e.yNegated ? 1 : 0;
    const UINT base = (cam.slot++ % 8) * 3;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = cam.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = cam.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * cam.step;
    gpu.ptr += static_cast<UINT64>(base) * cam.step;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = aa_typed(d.tex->GetDesc().Format);
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(d.tex.Get(), &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c1 = cpu, c2 = cpu;
    c1.ptr += cam.step;
    c2.ptr += 2ull * cam.step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = v.tex->GetDesc().Format;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev->CreateUnorderedAccessView(v.tex.Get(), nullptr, &uv, c1);
    D3D12_UNORDERED_ACCESS_VIEW_DESC cv{};
    cv.Format = DXGI_FORMAT_R32_TYPELESS;
    cv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    cv.Buffer = {0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
    dev->CreateUnorderedAccessView(cam.counter.Get(), nullptr, &cv, c2);
    D3D12_GPU_DESCRIPTOR_HANDLE g1 = gpu;
    g1.ptr += cam.step;
    Own own;
    l->CopyBufferRegion(cam.counter.Get(), 0, cam.zero.Get(), 0, 4);
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = {v.tex.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    b[1].Transition = {cam.counter.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(l, 2, b);
    ID3D12DescriptorHeap* heaps[] = {cam.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(cam.root.Get());
    l->SetPipelineState(cam.pso.Get());
    l->SetComputeRoot32BitConstants(0, 28, k, 0);
    l->SetComputeRootConstantBufferView(1, pc.va[0]);
    l->SetComputeRootConstantBufferView(2, pc.va[1]);
    l->SetComputeRootDescriptorTable(3, gpu);
    l->SetComputeRootDescriptorTable(4, g1);
    l->Dispatch((2 * g.focusW + 7) / 8, (g.focusH + 7) / 8, 1);
    b[0].Transition = {v.tex.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSceneRest};
    b[1].Transition = {cam.counter.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    barrierOriginal(l, 2, b);
    if (cam.counted == 0) {
        l->CopyBufferRegion(cam.readback.Get(), 0, cam.counter.Get(), 0, 4);
        cam.counted = 1;
        cam.countFrame = now;
        cam.enc = e;
        cam.pso0 = pc.pso;
    }
    b[1].Transition = {cam.counter.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    barrierOriginal(l, 1, &b[1]);
    keep.push_back(d.tex);
    keep.push_back(v.tex);
    return nullptr;
}
void camera_log() {  // (once a second: the first count read back, a few frames after its copy)
    std::lock_guard<std::mutex> lock(camLock);
    if (cam.counted != 1 || frames.load() < cam.countFrame + 4 || !cam.readback) return;
    uint32_t n = 0;
    void* q = nullptr;
    if (SUCCEEDED(cam.readback->Map(0, nullptr, &q))) {
        std::memcpy(&n, q, 4);
        cam.readback->Unmap(0, nullptr);
    }
    logf(
        "d3d12 multiview: focus aa: camera motion from the game's packing pass %p (rows %d-%d inverse, %d-%d current, "
        "%d-%d previous): %u focus texels/frame filled",
        cam.pso0, cam.enc.inverse, cam.enc.inverse + 3, cam.enc.current, cam.enc.current + 3, cam.enc.previous,
        cam.enc.previous + 3, n);
    cam.counted = 2;
}
// "Ours in, ours out" for a deferred job (the chain off): colour our scene copy, depth and vectors our copies made at
// the end of the stereo passes that drew them this frame, the result into our scene copy; the vectors' scale from the
// encoding of the pipeline that drew them. Null, or why not.
const char* deferred_ours(const AaJob& j, const FinalCapture& f, FocusAaInputs& a,
                          std::vector<ComPtr<ID3D12Resource>>& keep) {
    RoleCopy d, v;
    {
        std::lock_guard<std::mutex> lock(roleLock);
        d = roleCopy[1];
        v = roleCopy[2];
    }
    const uint64_t now = frames.load(std::memory_order_relaxed);
    if (!d.tex || d.frame + 1 < now)
        return "deferred: our depth copy not made this frame (no stereo pass into the scene colour with a depth target "
               "ended since)";
    if (d.room != j.in[1]) {
        static std::atomic<const void*> saidDepth{nullptr};
        if (saidDepth.exchange(j.in[1]) != j.in[1])
            logf(
                "d3d12 multiview: focus aa: depth from the scene's depth target %p (fmt %d), not the depth texture the "
                "game hands its upscaler (room %p, fmt %d, %u mips: made from it by a pass kept single, its slice 1 "
                "not drawn)",
                static_cast<void*>(d.room), static_cast<int>(real_desc(d.room).Format), static_cast<void*>(j.in[1]),
                static_cast<int>(real_desc(j.in[1]).Format), real_desc(j.in[1]).MipLevels);
        if (log_debug()) depth_check_compare(j.in[1]);
    }
    if (!v.tex || v.room != j.in[2] || v.frame + 1 < now)
        return "deferred: our vectors copy not made this frame (no stereo pass into its room ended since)";
    Velocity enc;
    if (!velocity_of(v.writer, enc))
        return "deferred: the vectors' pipeline has no motion-vector encoding the core recognises (its line says why)";
    Geometry g;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[f.plan.slot % kFrames];
    ReleaseSRWLockShared(&geometryLock);
    if (!g.eyeW || !g.eyeH) return "deferred: no geometry in the final pass's slot";
    // (focus textures: copies of the views at the final pass's size only, never another set's or slice 1's)
    const uint64_t epoch = slotEpoch[f.plan.slot % kFrames].load(std::memory_order_relaxed);
    if (d.epoch != epoch || v.epoch != epoch || post.sceneEpoch.load(std::memory_order_relaxed) != epoch)
        return "deferred: our scene, depth or vectors copy was taken from another focus texture set than the final "
               "pass's (a size change)";
    a.ours[0] = f.plan.sceneTex, a.ours[1] = d.tex.Get(), a.ours[2] = v.tex.Get();
    a.oursOut = f.plan.sceneTex;
    if (f.plan.upTex) a.oursOut = f.plan.upTex;  // (focus quality: at the output's size, the deferred redraw's read)
    a.oursState = kSceneRest;
    a.geometrySlot = static_cast<int>(f.plan.slot);
    a.motionScale[0] = enc.perNdc[0] * static_cast<float>(g.eyeW);
    a.motionScale[1] = enc.perNdc[1] * static_cast<float>(g.eyeH);
    keep.push_back(d.tex);  // (held until our list's fence passed, as the capture)
    keep.push_back(v.tex);
    return nullptr;
}
void deferred_exposure(ID3D12GraphicsCommandList* l, const AaJob& j, FocusAaInputs& a) {
    a.exposureWanted = true;
    a.exposure = nullptr;
    D3D12_RESOURCE_STATES st{};
    const char* why = "";
    if (!book_state(j.exposure, 0, st, why)) {
        if (say(kSayFocusAaExposure, 4))
            logf("d3d12 multiview: focus aa: deferred: the game's exposure not copied: %s: %s", why,
                 describe_read(j.exposure, UINT32_MAX).c_str());
        return;
    }
    const D3D12_RESOURCE_DESC ed = real_desc(j.exposure);
    ComPtr<ID3D12Resource>& ours = aaExposure[j.eye & 1];
    if (!ours || ours->GetDesc().Format != ed.Format || ours->GetDesc().Width != ed.Width ||
        ours->GetDesc().Height != ed.Height) {
        D3D12_RESOURCE_DESC d = ed;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        d.MipLevels = 1;
        d.DepthOrArraySize = 1;
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        Own own;
        ComPtr<ID3D12Resource> made;
        if (ed.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr,
                                                   IID_PPV_ARGS(&made))))
            return;
        bury(std::move(ours));
        ours = made;
    }
    D3D12_RESOURCE_BARRIER b[2] = {};
    UINT nb = 0;
    if (st != D3D12_RESOURCE_STATE_COPY_SOURCE)
        b[nb++].Transition = {j.exposure, 0, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[nb++].Transition = {ours.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_COPY_DEST};
    D3D12_TEXTURE_COPY_LOCATION to{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        from{j.exposure, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    {
        Own own;
        barrierOriginal(l, nb, b);
        copyRegionOriginal(l, &to, 0, 0, 0, &from, nullptr);
        for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        barrierOriginal(l, nb, b);
    }
    a.exposure = ours.Get();
    static std::atomic<bool> told{false};
    if (!told.exchange(true))
        logf(
            "d3d12 multiview: focus aa: deferred: the game's exposure %p (state 0x%x, from the queue's book) copied "
            "into ours for the mod's upscaler",
            static_cast<void*>(j.exposure), static_cast<unsigned>(st));
}
std::atomic<uint64_t> aaDeferredTicks{0};  // our time on the submitting thread (the book, our list, NGX)
std::atomic<uint64_t> aaBookTicks{0};      // ... of it, the book and the checks before anything is recorded
uint64_t aaDeferredTicksNow() {
    return aaDeferredTicks.load(std::memory_order_relaxed);
}
uint64_t aaBookTicksNow() {
    return aaBookTicks.load(std::memory_order_relaxed);
}
thread_local int64_t aaBookStart = 0;  // (aa_deferred_body: when it began; the book's share ends at recording)

}  // namespace impl
}  // namespace simqvfr::mv12
