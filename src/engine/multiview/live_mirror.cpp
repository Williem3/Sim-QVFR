// Live eyes' mirror fix: while the eyes are live they lie packed in the top left of the game's launch-size image, the
// rest stale. The game's whole copy of its submitted swapchain image into a texture of that size (its desktop mirror)
// is replaced by a pass of ours on the same list at the same point: the region copied into a texture of ours, stretched
// by a dispatch into another, that one copied into the game's texture. The game's textures stay in the states its copy
// had them in (no barrier on them); only the compute state is changed and put back, as our other dispatches do.
#include "engine/multiview/live_mirror.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/census.h"
#include "engine/d3d12_multiview_live_mirror.h"

namespace simqvfr::mv12 {
namespace impl {

std::string live_name_copy(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
                           const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box);  // (live_passes.cpp)

std::atomic<bool> liveMirrorFix{true};
std::atomic<bool> liveMirrorKeepState{false};  // (the tests' control: our compute state left bound)
std::atomic<uint64_t> liveMirrorDraws{0};

namespace {

// Each texel of the result: its eye's half of the region, bilinear, clamped half a texel inside that half and the
// region's rows (d3d12_multiview_live_mirror.h live_mirror_taps). a: result w, h, launch eye w, h; b: region eye w, h.
constexpr char kMirrorCs[] = R"(
cbuffer K : register(b0) { uint4 a; uint4 b; };
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
float4 mixed(float4 p, float4 q, float t) { return p + (q - p) * t; }
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= a.x || id.y >= a.y) return;
    uint e = id.x >= a.z ? 1 : 0;
    float lo = (float)(e * b.x);
    float sx = clamp(lo + ((float)(id.x - e * a.z) + 0.5) * (float)b.x / (float)a.z, lo + 0.5, lo + (float)b.x - 0.5);
    float sy = clamp(((float)id.y + 0.5) * (float)b.y / (float)a.w, 0.5, (float)b.y - 0.5);
    float fx = sx - 0.5, fy = sy - 0.5;
    uint x0 = (uint)floor(fx), y0 = (uint)floor(fy);
    float ax = fx - (float)x0, ay = fy - (float)y0;
    uint x1 = min(x0 + 1, e * b.x + b.x - 1), y1 = min(y0 + 1, b.y - 1);
    float4 top = mixed(src.Load(int3(x0, y0, 0)), src.Load(int3(x1, y0, 0)), ax);
    float4 bottom = mixed(src.Load(int3(x0, y1, 0)), src.Load(int3(x1, y1, 0)), ax);
    dst[id.xy] = mixed(top, bottom, ay);
})";

struct MirrorPass {
    std::mutex lock;
    bool tried = false, ready = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    // Our two textures (the region's copy, the stretched result), made for one size and copy family.
    ComPtr<ID3D12Resource> in, out;
    uint64_t w = 0;
    uint32_t h = 0;
    DXGI_FORMAT family = DXGI_FORMAT_UNKNOWN;
    std::unordered_map<int, bool> viewable;  // (by view format: typed load and store on this device)
} mirror;

std::mutex saidLock;
std::unordered_set<const char*> saidWhy;

bool say_left(const char* why, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
              const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    {
        std::lock_guard<std::mutex> guard(saidLock);
        if (!saidWhy.insert(why).second) return false;
    }
    logf("d3d12 multiview: live mirror fix: a copy left as it is: %s: %s (each reason said once)", why,
         live_name_copy(dst, x, y, src, box).c_str());
    return false;
}

bool pass_ready(ID3D12Device* d) {
    if (mirror.tried) return mirror.ready;
    mirror.tried = true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kMirrorCs, sizeof(kMirrorCs) - 1, "mv12_live_mirror", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors)))
        return false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 8};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {2, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(d, 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mirror.root))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = mirror.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mirror.pso)))) return false;
    mirror.ready = true;
    return true;
}

bool view_supported(ID3D12Device* d, DXGI_FORMAT view) {
    if (const auto it = mirror.viewable.find(static_cast<int>(view)); it != mirror.viewable.end()) return it->second;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{view};
    const bool ok = SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
                    (fs.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) &&
                    (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    mirror.viewable[static_cast<int>(view)] = ok;
    return ok;
}

// Our two textures for `w` x `h` of `family`: the region's copy (resting in COPY_DEST) and the result (resting in
// COPY_SOURCE). Made again on a change; the old ones buried (lists recorded before may still use them).
bool textures_ready(uint64_t w, uint32_t h, DXGI_FORMAT family) {
    if (mirror.in && mirror.out && mirror.w == w && mirror.h == h && mirror.family == family) return true;
    bury(std::move(mirror.in));
    bury(std::move(mirror.out));
    mirror.in.Reset(), mirror.out.Reset();
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           w,
                           h,
                           1,
                           1,
                           family,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    Own own;
    if (focus_make(kVramLiveMirror, td, D3D12_RESOURCE_STATE_COPY_DEST, mirror.in, nullptr) != S_OK) return false;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (focus_make(kVramLiveMirror, td, D3D12_RESOURCE_STATE_COPY_SOURCE, mirror.out, nullptr) != S_OK) {
        bury(std::move(mirror.in));
        mirror.in.Reset();
        return false;
    }
    mirror.w = w, mirror.h = h, mirror.family = family;
    return true;
}

// The shader-visible heap this list has set with a tail of ours (our two descriptors go there: the game's heaps stay
// bound), or null.
std::shared_ptr<HeapRec> tailed_heap(const ListState& s) {
    std::shared_ptr<HeapRec> heap;
    AcquireSRWLockShared(&descRecordLock);
    for (const auto& h : recHeaps)
        for (UINT i = 0; i < s.heapN; ++i)
            if (h->visible && h->tail && h->heap == s.heaps[i]) heap = h;
    ReleaseSRWLockShared(&descRecordLock);
    return heap;
}

}  // namespace

bool live_mirror_copy(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                      const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    if (ownCalls || !opts.liveEyes || src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) return false;
    bool chainSource = false, dstChain = false;
    AcquireSRWLockShared(&chainLock);
    chainSource = chainOf.count(src->pResource) != 0;
    dstChain = chainOf.count(dst->pResource) != 0;
    ReleaseSRWLockShared(&chainLock);
    LiveEyes le;
    // (only a submitted image's copy is looked at; at the launch size or with the key off, silently as given)
    if (!chainSource || !liveMirrorFix.load(std::memory_order_relaxed) || !live_list(s, le)) return false;
    LiveMirrorCopy c;
    c.live = le.on();
    c.mirrorSource = true;
    c.texToTex = dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    c.srcSub = src->SubresourceIndex;
    c.dstSub = c.texToTex ? dst->SubresourceIndex : 0;
    c.x = x, c.y = y, c.z = z;
    if (box) {
        c.box = true;
        c.boxL = box->left, c.boxT = box->top, c.boxF = box->front;
        c.boxR = box->right, c.boxB = box->bottom, c.boxK = box->back;
    }
    const D3D12_RESOURCE_DESC sd = real_desc(src->pResource);
    const D3D12_RESOURCE_DESC dd = c.texToTex ? real_desc(dst->pResource) : D3D12_RESOURCE_DESC{};
    c.srcW = sd.Width, c.srcH = sd.Height, c.srcDepth = sd.DepthOrArraySize, c.srcSamples = sd.SampleDesc.Count;
    c.dstW = dd.Width, c.dstH = dd.Height, c.dstDepth = dd.DepthOrArraySize, c.dstSamples = dd.SampleDesc.Count;
    c.dstTexture2d = dd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    c.launchW = le.launchW, c.launchH = le.launchH;
    c.dstRoom = c.texToTex && room_of(dst->pResource);
    c.dstChain = dstChain;
    LiveMirrorFormats fs, fd;
    const bool knownS = live_mirror_formats(sd.Format, fs), knownD = live_mirror_formats(dd.Format, fd);
    c.formatsJoin = !(knownS && knownD) || fs.family == fd.family;
    ComPtr<ID3D12Device> d;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) return false;
    std::lock_guard<std::mutex> guard(mirror.lock);
    c.viewable = knownS && knownD && view_supported(d.Get(), fs.view);
    c.listRefused = live_record_refused(s.renderPass, l->GetType(), LiveRecord::kPatch);
    if (const char* why = live_mirror_refused(c)) return say_left(why, dst, x, y, src, box);
    if (!pass_ready(d.Get()))
        return say_left("our pass couldn't be made (its shader or pipeline)", dst, x, y, src, box);
    const std::shared_ptr<HeapRec> heap = tailed_heap(s);
    if (!heap)
        return say_left("no shader-visible heap with a tail of ours set on this list (our two views go there)", dst, x,
                        y, src, box);
    if (!textures_ready(sd.Width, sd.Height, fs.family))
        return say_left("our two textures weren't made (the memory guard, or refused)", dst, x, y, src, box);
    // (both eyes of the region, from the top left)
    const D3D12_BOX region{0, 0, 0, 2 * le.w, le.h, 1};
    D3D12_TEXTURE_COPY_LOCATION inAt{mirror.in.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        outAt{mirror.out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = fs.view;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D = {0, 1, 0, 0.0f};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = fs.view;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_RESOURCE_BARRIER to[2] = {}, back[2] = {};
    to[0].Transition = {mirror.in.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    to[1].Transition = {mirror.out.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    for (int i = 0; i < 2; ++i)
        back[i] = to[i], std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
    if (!safe_copy(kSiteLiveMirror, inAt, 0, 0, 0, *src, &region) ||
        !safe_copy(kSiteLiveMirror, *dst, 0, 0, 0, outAt, nullptr) ||
        !safe_srv(kSiteLiveMirror, mirror.in.Get(), &sv) || !safe_uav(kSiteLiveMirror, mirror.out.Get(), &uv) ||
        !safe_barriers(kSiteLiveMirror, to, 2))
        return say_left("refused by our validation", dst, x, y, src, box);
    uint32_t at = 0;
    if (!ring_take(s, heap, 2, at))
        return say_left("our heap tail is full (slots still in flight)", dst, x, y, src, box);
    const D3D12_CPU_DESCRIPTOR_HANDLE c0{heap->cpu + static_cast<SIZE_T>(heap->count + at) * heap->step},
        c1{c0.ptr + heap->step};
    const UINT64 gpu = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
    const uint32_t k[8] = {static_cast<uint32_t>(sd.Width), sd.Height, le.launchW, le.launchH, le.w, le.h, 0, 0};
    {
        Own own;
        srvOriginal(d.Get(), mirror.in.Get(), &sv, c0);
        uavOriginal(d.Get(), mirror.out.Get(), nullptr, &uv, c1);
        copyRegionOriginal(l, &inAt, 0, 0, 0, src, &region);
        barrierOriginal(l, 2, to);
        psoOriginal(l, mirror.pso.Get());
        computeRootSigOriginal(l, mirror.root.Get());
        computeConstsOriginal(l, 0, 8, k, 0);
        computeTableOriginal(l, 1, {gpu});
        const UINT gx = static_cast<UINT>((sd.Width + 7) / 8), gy = (sd.Height + 7) / 8;
        if (dispatchOriginal)  // (hooked with the stages or the census only)
            dispatchOriginal(l, gx, gy, 1);
        else
            l->Dispatch(gx, gy, 1);
        barrierOriginal(l, 2, back);
        copyRegionOriginal(l, dst, 0, 0, 0, &outAt, nullptr);
        if (!liveMirrorKeepState.load(std::memory_order_relaxed)) {
            restore_compute(l, s);  // (the game's pipeline and compute bindings back)
            s.boundTwin = nullptr;
        }
    }
    if (liveMirrorDraws.fetch_add(1, std::memory_order_relaxed) == 0)
        logf(
            "d3d12 multiview: live mirror fix: drew: the game's copy of the swapchain image %p (%llux%u fmt %d) into "
            "%p (%llux%u fmt %d, flags 0x%x) replaced by our pass: the region %ux%u an eye (launch %ux%u, both eyes "
            "from the top left) stretched over the whole, each eye's half clamped half a texel inside; read and "
            "written as fmt %d (no sRGB view); whether the target is a desktop back buffer isn't known here (said "
            "once)",
            static_cast<void*>(src->pResource), static_cast<unsigned long long>(sd.Width), sd.Height,
            static_cast<int>(sd.Format), static_cast<void*>(dst->pResource), static_cast<unsigned long long>(dd.Width),
            dd.Height, static_cast<int>(dd.Format), static_cast<unsigned>(dd.Flags), le.w, le.h, le.launchW, le.launchH,
            static_cast<int>(fs.view));
    return true;
}

}  // namespace impl

void set_live_mirror_fix(bool on) {
    impl::liveMirrorFix.store(on, std::memory_order_relaxed);
}
void live_mirror_keep_state_for_tests(bool on) {
    impl::liveMirrorKeepState.store(on, std::memory_order_relaxed);
}
uint64_t live_mirror_draws() {
    return impl::liveMirrorDraws.load(std::memory_order_relaxed);
}

}  // namespace simqvfr::mv12
