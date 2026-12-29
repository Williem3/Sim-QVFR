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
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/d3d12_multiview_live_mirror.h"
#include "engine/d3d12_multiview.h"

namespace simqvfr::mv12 {
namespace impl {

std::string live_name_copy(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
                           const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box);  // (live_passes.cpp)

std::atomic<bool> liveMirrorFix{false};        // ([experiment] ace_multiview_live_mirror_fix: 0 by default)
std::atomic<uint64_t> liveMirrorWork{0};       // (the tests: work past the key's check, nothing with it at 0)
std::atomic<bool> liveMirrorKeepState{false};  // (the tests' control: our compute state left bound)
std::atomic<bool> liveMirrorOwnHeap{true};     // (the tests' control off: no heap of our own, as before)
std::atomic<bool> liveMirrorAnyHookGen{false};  // (the tests' control: heaps taken as known though the hooks moved)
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
    ComPtr<ID3D12Device> device;  // (the device everything below belongs to)
    bool tried = false, ready = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    // Our two textures (the region's copy, the stretched result), made for one size and copy family.
    ComPtr<ID3D12Resource> in, out;
    uint64_t w = 0;
    uint32_t h = 0;
    DXGI_FORMAT family = DXGI_FORMAT_UNKNOWN;
    std::unordered_map<int, bool> viewable;  // (by view format: typed load and store on this device)
    // Our own shader-visible heap, for a list without the game's tailed heap set (a copy-only list: its heaps known
    // empty, or another heap of the game's): our two views in it, the list's heaps set back after the pass.
    ComPtr<ID3D12DescriptorHeap> ownHeap;
    std::shared_ptr<HeapRec> ownRec;
    bool ownTried = false;
    // Another device's pipeline and root signature, kept for the frames in flight (kGraveFrames, as the engine's own
    // grave): lists recorded before may still use them; then let go, and the old device with them.
    std::vector<std::pair<uint64_t, ComPtr<ID3D12DeviceChild>>> retired;
} mirror;
std::atomic<uint32_t> retiredN{0};  // (mirror.retired's size: looked at without the lock)

// The retired objects whose frames have passed, taken out (mirror.lock held) into `out`: the caller lets them go once
// the lock is released (the last one may take its whole device with it).
void retired_take(std::vector<ComPtr<ID3D12DeviceChild>>& out) {
    if (mirror.retired.empty()) return;
    const uint64_t now = frames.load(std::memory_order_relaxed);
    auto& v = mirror.retired;
    for (auto& e : v)
        if (now >= e.first) out.push_back(std::move(e.second));
    v.erase(std::remove_if(v.begin(), v.end(), [](const auto& e) { return !e.second; }), v.end());
    retiredN.store(static_cast<uint32_t>(v.size()), std::memory_order_relaxed);
}
void reset_queues(const char* why);  // (below)

// Our objects let go (mirror.lock held): a device change buries the textures and keeps the pipeline (lists in flight);
// a removed device lets everything go at once (its GPU work is gone).
void mirror_drop(bool removed) {
    if (removed) {
        mirror.in.Reset(), mirror.out.Reset(), mirror.retired.clear();
    } else {
        bury(std::move(mirror.in));
        bury(std::move(mirror.out));
        mirror.in.Reset(), mirror.out.Reset();
        const uint64_t due = frames.load(std::memory_order_relaxed) + kGraveFrames;
        if (mirror.root) mirror.retired.emplace_back(due, mirror.root);
        if (mirror.pso) mirror.retired.emplace_back(due, mirror.pso);
        if (mirror.ownHeap) mirror.retired.emplace_back(due, mirror.ownHeap);
    }
    retiredN.store(static_cast<uint32_t>(mirror.retired.size()), std::memory_order_relaxed);
    mirror.root.Reset(), mirror.pso.Reset();
    mirror.ownHeap.Reset(), mirror.ownRec.reset(), mirror.ownTried = false;
    mirror.viewable.clear();
    mirror.tried = mirror.ready = false;
    mirror.w = 0, mirror.h = 0, mirror.family = DXGI_FORMAT_UNKNOWN;
    mirror.device.Reset();
}
// Everything ours on `d`: made again for another device than the last one's.
void mirror_device(ID3D12Device* d) {
    if (mirror.device.Get() == d) return;
    if (mirror.device) {
        logf("d3d12 multiview: live mirror fix: the list's device %p isn't our pass's %p: made again on it",
             static_cast<void*>(d), static_cast<void*>(mirror.device.Get()));
        mirror_drop(false);
        reset_queues("another device");
    }
    mirror.device = d;
}

std::mutex saidLock;
std::set<std::pair<const char*, const void*>> saidWhy;  // (reason, source image)

bool say_left(const char* why, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
              const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    {
        std::lock_guard<std::mutex> guard(saidLock);
        if (saidWhy.size() > 512) saidWhy.clear();
        if (!saidWhy.insert({why, src->pResource}).second) return false;
    }
    logf("d3d12 multiview: live mirror fix: a copy left as it is: %s: %s (each reason said once an image)", why,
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

// One of our textures on `d`, through the memory guard (kept counted while it lives).
bool mirror_make(ID3D12Device* d, const D3D12_RESOURCE_DESC& td, D3D12_RESOURCE_STATES state,
                 ComPtr<ID3D12Resource>& made) {
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const uint64_t bytes = alloc_bytes(d, td);
    if (!vram_room_for(d, bytes, kVramLiveMirror)) return false;
    const HRESULT hr = d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, state, nullptr, IID_PPV_ARGS(&made));
    vram_alive(SUCCEEDED(hr) ? made.Get() : nullptr, kVramLiveMirror, bytes);
    return SUCCEEDED(hr);
}

// Our two textures for `w` x `h` of `family` on `d`: the region's copy (resting in COPY_DEST) and the result (resting
// in COPY_SOURCE). Made again on a change; the old ones buried (lists recorded before may still use them).
bool textures_ready(ID3D12Device* d, uint64_t w, uint32_t h, DXGI_FORMAT family) {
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
    if (!mirror_make(d, td, D3D12_RESOURCE_STATE_COPY_DEST, mirror.in)) return false;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (!mirror_make(d, td, D3D12_RESOURCE_STATE_COPY_SOURCE, mirror.out)) {
        bury(std::move(mirror.in));
        mirror.in.Reset();
        return false;
    }
    mirror.w = w, mirror.h = h, mirror.family = family;
    return true;
}

// Our own heap on `d` (mirror.lock held): 64 descriptors, two a pass, taken as a ring (stamped at the submission).
std::shared_ptr<HeapRec> own_heap(ID3D12Device* d) {
    if (mirror.ownTried) return mirror.ownRec;
    mirror.ownTried = true;
    Own own;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&mirror.ownHeap)))) return nullptr;
    auto rec = std::make_shared<HeapRec>();
    rec->heap = mirror.ownHeap.Get();
    rec->cpu = mirror.ownHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    rec->gpu = mirror.ownHeap->GetGPUDescriptorHandleForHeapStart().ptr;
    rec->step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rec->visible = true;
    rec->ring.reset(64);
    mirror.ownRec = rec;
    return rec;
}
// The list's heaps as followed, for the lines: "none", or each one's descriptors and whether it has our tail.
std::string heaps_named(const ListState& s) {
    if (!s.heapN) return "none";
    std::string out;
    AcquireSRWLockShared(&descRecordLock);
    for (UINT i = 0; i < s.heapN; ++i) {
        const HeapRec* known = nullptr;
        for (const auto& h : recHeaps)
            if (h->heap == s.heaps[i]) known = h.get();
        char one[96];
        std::snprintf(one, sizeof(one), "%s%p (%s)", i ? ", " : "", static_cast<void*>(s.heaps[i]),
                      !known            ? "not recorded"
                      : !known->visible ? "not shader-visible"
                      : known->tail     ? "with our tail"
                                        : "shader-visible, no tail of ours");
        out += one;
    }
    ReleaseSRWLockShared(&descRecordLock);
    return out;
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

// Calls into the runtime on this thread (runtime_call; presenter_runtime_call: the paced presenter's, inside its
// OwnScope), and the lists made inside one.
thread_local int runtimeCalls = 0;
thread_local int presenterCalls = 0;
std::mutex runtimeListsLock;
std::unordered_set<const void*> runtimeLists;
bool runtime_list(const void* list) {
    std::lock_guard<std::mutex> guard(runtimeListsLock);
    return runtimeLists.count(list) != 0;
}
// The lists that recorded our pass and aren't submitted yet, and the one queue they go to.
std::mutex queueLock;
std::unordered_set<const void*> passLists;
std::atomic<bool> passListsAny{false};    // (none: a submission takes no lock)
ID3D12CommandQueue* passQueue = nullptr;  // (identity only)
std::atomic<bool> twoQueues{false};
// The queue check starts again (a new session, another device): "for the session" holds.
void reset_queues(const char* why) {
    std::lock_guard<std::mutex> guard(queueLock);
    if (twoQueues.exchange(false))
        logf("d3d12 multiview: live mirror fix: on again (%s): its queue check starts over", why);
    passLists.clear();
    passQueue = nullptr;
}
std::atomic<bool> unlatchedForTests{false};  // (the tests: the writing list's region not known, as list_geometry's)

// Each swapchain image's region as last written (live_image_written).
SRWLOCK imageLock = SRWLOCK_INIT;
std::unordered_map<const void*, LiveImageRegion> imageRegions;

// Each swapchain image's live tag (live_final_tag): its region (0, 0 the launch size), the frame it was set in,
// whether it is still trusted (a final pass seen since the image's acquire, nothing written over it since) and whether
// that pass was a live one (later full-screen passes in the same acquire don't change it then).
struct ImageTag {
    LiveEyes le;
    uint64_t frame = 0;
    bool trusted = false, liveFinal = false;
    int why = kTagNone;  // (untrusted: by what, d3d12_multiview.h TagState)
};
SRWLOCK tagLock = SRWLOCK_INIT;
std::unordered_map<const void*, ImageTag> imageTags;
std::atomic<bool> tagRulesOff{false};  // (the tests' control: the acquire and same-acquire rules off)
std::atomic<bool> tagOldKeep{false};   // (the tests' control: a live tag kept for any list's later pass)
std::atomic<bool> tagLaunchList{false};  // (the tests: the writing list taken as one at the launch size)
bool tag_fresh(uint64_t at, uint64_t now) {
    return now >= at && now - at <= 1;  // (this frame's or the last's: a list recorded across the frame's edge)
}
// The final passes' decisions as runs (one line when a run ends; short runs counted into the next line).
struct TagRun {
    std::mutex lock;
    uint32_t w = UINT32_MAX, h = 0, launchW = 0, launchH = 0;
    uint64_t passes = 0, shortRuns = 0;
    const char* why = nullptr;
} tagRun;
void tag_run_note(const LiveEyes& le, const char* why) {
    std::lock_guard<std::mutex> guard(tagRun.lock);
    if (tagRun.w == le.w && tagRun.h == le.h && tagRun.launchW == le.launchW) {
        ++tagRun.passes;
        return;
    }
    if (tagRun.w != UINT32_MAX) {
        if (tagRun.passes < 30) {
            ++tagRun.shortRuns;
        } else {
            logf(
                "d3d12 multiview: live eyes: %llu final pass(es) tagged their swapchain image %s %ux%u (an eye of "
                "%ux%u; %s), %llu shorter run(s) before; now %ux%u (%s)",
                static_cast<unsigned long long>(tagRun.passes), tagRun.w ? "at the live size" : "at the launch size",
                tagRun.w ? tagRun.w : tagRun.launchW, tagRun.w ? tagRun.h : tagRun.launchH, tagRun.launchW,
                tagRun.launchH, tagRun.why, static_cast<unsigned long long>(tagRun.shortRuns), le.w ? le.w : le.launchW,
                le.w ? le.h : le.launchH, why);
            tagRun.shortRuns = 0;
        }
    } else {
        logf("d3d12 multiview: live eyes: the first final pass tags its swapchain image %s %ux%u (an eye of %ux%u): %s",
             le.on() ? "at the live size" : "at the launch size", le.on() ? le.w : le.launchW,
             le.on() ? le.h : le.launchH, le.launchW, le.launchH, why);
    }
    tagRun.w = le.w, tagRun.h = le.h, tagRun.launchW = le.launchW, tagRun.launchH = le.launchH;
    tagRun.passes = 1, tagRun.why = why;
}
// (under tagLock) the table's entry for `image`; the table emptied if it ever holds 64 images (`emptied`: say it
// with tag_emptied_say once the lock is let go).
ImageTag& tag_entry(const void* image, bool& emptied) {
    if (imageTags.size() >= 64 && !imageTags.count(image)) {
        imageTags.clear();
        emptied = true;
    }
    return imageTags[image];
}
void tag_emptied_say() {
    static std::atomic<uint64_t> emptied{0};
    const uint64_t n = ++emptied;
    if (n <= 4 || n % 100 == 0)
        logf(
            "d3d12 multiview: live eyes: the swapchain images' tag table held 64 images: emptied (%llu time(s)): "
            "their frames go out as before until their next final pass",
            static_cast<unsigned long long>(n));
}
// A write over the image after its final pass: its tag no longer trusted (the old behaviour for it). Said once a
// reason.
void tag_untrust(const void* image, int reason, const char* what) {
    if (tagRulesOff.load(std::memory_order_relaxed)) return;
    bool was = false;
    AcquireSRWLockExclusive(&tagLock);
    const auto it = imageTags.find(image);
    if (it != imageTags.end()) {
        was = it->second.trusted && it->second.le.on();
        if (it->second.trusted) it->second.why = reason;
        it->second.trusted = it->second.liveFinal = false;
    }
    ReleaseSRWLockExclusive(&tagLock);
    static std::atomic<uint32_t> untrustSaid{0};
    if (was && !(untrustSaid.fetch_or(1u << reason) & (1u << reason)))
        logf(
            "d3d12 multiview: live eyes: the swapchain image %p's live tag no longer trusted: %s (its frame goes out "
            "as before, said once)",
            const_cast<void*>(image), what);
}

bool chain_image(const void* r) {
    AcquireSRWLockShared(&chainLock);
    const bool chain = chainOf.count(static_cast<ID3D12Resource*>(const_cast<void*>(r))) != 0;
    ReleaseSRWLockShared(&chainLock);
    return chain;
}

}  // namespace

ID3D12Resource* live_chain_target(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts) {
    PlainRtv p;
    return n && rts && plain_rtv(rts[0], p) && p.resource && chain_image(p.resource) ? p.resource : nullptr;
}
void live_image_written(List* l, ListState& s, ID3D12Resource* image) {
    // (only the game's own writes, and only while the fix is asked: the mod's opt-in and the key)
    if (!opts.liveEyes || !opts.liveMirror || !liveMirrorFix.load(std::memory_order_relaxed) || ownCalls ||
        runtimeCalls || runtime_list(l))
        return;
    liveMirrorWork.fetch_add(1, std::memory_order_relaxed);
    LiveEyes le;
    const bool armed = liveArmed.load(std::memory_order_relaxed);
    live_list(s, le);  // (the writing list's region: latched by its work, the game's)
    LiveImageRegion r;
    r.frame = frames.load(std::memory_order_relaxed);
    if (!armed)
        r.le = {};  // (live eyes never asked: the launch size for every list)
    else if (s.liveLatched && !unlatchedForTests.load(std::memory_order_relaxed))
        r.le = s.live;
    else
        r.latched = false;  // (armed, yet this list's region not known: not taken for the launch size)
    bool kept = false;
    AcquireSRWLockExclusive(&imageLock);
    if (imageRegions.size() > 64) imageRegions.clear();
    LiveImageRegion& at = imageRegions[image];
    if (!r.latched && at.latched && at.frame == r.frame)
        kept = true;  // (this frame's known region stays: a later write by such a list doesn't overwrite it)
    else
        at = r;
    ReleaseSRWLockExclusive(&imageLock);
    static std::atomic<bool> keptSaid{false}, unlatchedSaid{false};
    if (kept && !keptSaid.exchange(true))
        logf(
            "d3d12 multiview: live mirror fix: a write into the image %p by a list whose region isn't known (not "
            "latched) after one whose region is, in frame %llu: the known region kept (said once)",
            static_cast<void*>(image), static_cast<unsigned long long>(r.frame));
    else if (!kept && !r.latched && !unlatchedSaid.exchange(true))
        logf(
            "d3d12 multiview: live mirror fix: the image %p written in frame %llu by a list whose region isn't known "
            "(not latched): its mirror copy left as it is until a known write (said once)",
            static_cast<void*>(image), static_cast<unsigned long long>(r.frame));
}
void live_image_copied(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst,
                       const D3D12_TEXTURE_COPY_LOCATION* src) {
    if (!opts.liveMirror || !liveMirrorFix.load(std::memory_order_relaxed)) return;  // (as the draws' records)
    if (dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && !chain_image(src->pResource) &&
        chain_image(dst->pResource))
        live_image_written(l, s, dst->pResource);
}
void live_final_tag(ListState& s) {
    if (!opts.liveEyes || ownCalls || !s.finalTarget.resource || !liveArmed.load(std::memory_order_relaxed) ||
        !chain_image(s.finalTarget.resource))
        return;
    LiveEyes le;
    const bool liveNow = live_list(s, le) && le.on() && !tagLaunchList.load(std::memory_order_relaxed);
    // (the eye passes scaled since the last final pass: this frame's eyes drawn into the region)
    static std::atomic<uint64_t> scaledAtFinal{0};
    const uint64_t scaled = liveScaledPasses.load(std::memory_order_relaxed);
    const bool ran = scaledAtFinal.exchange(scaled, std::memory_order_relaxed) != scaled;
    LiveEyes put = le;
    if (!(liveNow && ran)) put.w = put.h = 0;
    const char* why = liveNow && ran ? "its final pass by a live list, its eyes scaled"
                      : liveNow      ? "its final pass by a live list, no eye pass scaled since the last"
                                     : "its final pass at the launch size";
    bool kept = false, dropped = false, emptied = false;
    AcquireSRWLockExclusive(&tagLock);
    ImageTag& at = tag_entry(s.finalTarget.resource, emptied);
    if (at.trusted && at.liveFinal && !put.on() && !tagRulesOff.load(std::memory_order_relaxed)) {
        // (a further full-screen pass into it in the same acquire: by a live list the live tag stands; by one at the
        // launch size the image is no longer the live one's alone: untrusted, the old behaviour)
        if (liveNow || tagOldKeep.load(std::memory_order_relaxed))
            kept = true;
        else
            dropped = true, at.trusted = at.liveFinal = false, at.why = kTagLaunchFinal;
    }
    if (!kept && !dropped) {
        at.le = put;
        at.frame = frames.load(std::memory_order_relaxed);
        at.trusted = true;
        at.liveFinal = put.on();
        at.why = kTagTrusted;
    }
    ReleaseSRWLockExclusive(&tagLock);
    if (emptied) tag_emptied_say();
    if (dropped) {
        static std::atomic<bool> droppedSaid{false};
        if (!droppedSaid.exchange(true))
            logf(
                "d3d12 multiview: live eyes: the swapchain image %p's live tag no longer trusted: a full-screen pass "
                "into it by a list at the launch size after its live final pass (its frame goes out as before, said "
                "once)",
                static_cast<void*>(s.finalTarget.resource));
        return;
    }
    if (kept) {
        static std::atomic<uint64_t> keptN{0};
        const uint64_t n = ++keptN;
        if (n == 1 || n % 3600 == 0)
            logf(
                "d3d12 multiview: live eyes: a further full-screen pass into the swapchain image %p after its live "
                "final pass (%s): its live tag kept (%llu such passes)",
                static_cast<void*>(s.finalTarget.resource), why, static_cast<unsigned long long>(n));
        return;
    }
    tag_run_note(put, why);
}
void live_image_whole(List* l, ListState& s, ID3D12Resource* image) {
    if (!opts.liveEyes || ownCalls || !image || runtimeCalls || runtime_list(l)) return;
    LiveEyes le;
    if (live_list(s, le) && le.on() && !tagLaunchList.load(std::memory_order_relaxed))
        return;  // (a live list's write: the final pass's tag stands)
    bool untrusted = false;
    AcquireSRWLockExclusive(&tagLock);  // (read and write under one hold)
    const auto it = imageTags.find(image);
    if (it != imageTags.end() && it->second.trusted && it->second.le.on() &&
        !tagRulesOff.load(std::memory_order_relaxed) &&
        !(it->second.liveFinal && tagOldKeep.load(std::memory_order_relaxed))) {
        it->second.trusted = it->second.liveFinal = false;  // (a launch-size draw over a live tag)
        it->second.why = kTagLaunchDraw;
        untrusted = true;
    }
    ReleaseSRWLockExclusive(&tagLock);
    static std::atomic<bool> wholeSaid{false};
    if (untrusted && !wholeSaid.exchange(true))
        logf(
            "d3d12 multiview: live eyes: the swapchain image %p's live tag no longer trusted: drawn by a list at the "
            "launch size (its frame goes out as before, said once)",
            static_cast<void*>(image));
}
void live_image_copied_tag(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst) {
    (void)l, (void)s;
    if (!opts.liveEyes || !dst || !dst->pResource || ownCalls || !liveArmed.load(std::memory_order_relaxed) ||
        !chain_image(dst->pResource))
        return;
    tag_untrust(dst->pResource, kTagCopyRegion, "a copy into it");
}
void live_image_written_tag(ID3D12Resource* image, int reason, const char* what) {
    if (!opts.liveEyes || !image || ownCalls || runtimeCalls || !liveArmed.load(std::memory_order_relaxed) ||
        !chain_image(image))
        return;
    tag_untrust(image, reason, what);
}
void live_tags_forget(const void* image) {
    AcquireSRWLockExclusive(&tagLock);
    imageTags.erase(image);
    ReleaseSRWLockExclusive(&tagLock);
}
bool live_image_region(const void* image, LiveImageRegion& out) {
    AcquireSRWLockShared(&imageLock);
    const auto it = imageRegions.find(image);
    const bool found = it != imageRegions.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&imageLock);
    return found && live_carried_fresh(out.frame, frames.load(std::memory_order_relaxed));
}

bool presenter_call_now() {
    return presenterCalls > 0;
}
void live_mirror_list_made(const void* list) {
    std::lock_guard<std::mutex> guard(runtimeListsLock);
    if (runtimeCalls || presenterCalls)  // (inside a call into the runtime: never the game's)
        runtimeLists.insert(list);
    else
        runtimeLists.erase(list);  // (an address the game's list took again)
}
void live_mirror_submitted(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    if (!opts.liveMirror || !passListsAny.load(std::memory_order_relaxed)) return;
    liveMirrorWork.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> guard(queueLock);
    passListsAny.store(!passLists.empty(), std::memory_order_relaxed);
    if (passLists.empty()) return;
    for (UINT i = 0; i < n; ++i) {
        if (!passLists.erase(cmds[i])) continue;
        if (!passQueue) passQueue = q;
        if (passQueue != q && !twoQueues.exchange(true))
            logf(
                "d3d12 multiview: live mirror fix: off for the session: lists with our pass went to two queues (%p, "
                "then %p): our one pair of textures can't be shared between them",
                static_cast<void*>(passQueue), static_cast<void*>(q));
    }
}
void live_mirror_reset_for(ID3D12Device* d) {
    {
        std::lock_guard<std::mutex> guard(mirror.lock);
        if (mirror.device && mirror.device.Get() != d) {
            mirror_drop(false);
        } else {  // (the same device, maybe another queue while the old lists still run: the textures made again)
            bury(std::move(mirror.in));
            bury(std::move(mirror.out));
            mirror.in.Reset(), mirror.out.Reset();
            mirror.w = 0, mirror.h = 0, mirror.family = DXGI_FORMAT_UNKNOWN;
        }
    }
    reset_queues("a new session");
    AcquireSRWLockExclusive(&tagLock);
    imageTags.clear();  // (a new session's images: tagged again by their own final passes)
    ReleaseSRWLockExclusive(&tagLock);
}
// Each frame, where the engine empties its own grave: another device's objects let go once their frames passed,
// outside our lock and outside the game's submissions.
void live_mirror_frame() {
    if (!retiredN.load(std::memory_order_relaxed)) return;
    std::vector<ComPtr<ID3D12DeviceChild>> gone;
    {
        std::lock_guard<std::mutex> guard(mirror.lock);
        retired_take(gone);
    }
    gone.clear();
}

bool live_mirror_copy(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                      const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    // (a mod that didn't opt in, the key off, a source that isn't a submitted image: silently as given)
    if (ownCalls || !opts.liveEyes || !opts.liveMirror || src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
        !liveMirrorFix.load(std::memory_order_relaxed) || !chain_image(src->pResource))
        return false;
    liveMirrorWork.fetch_add(1, std::memory_order_relaxed);
    LiveMirrorCopy c;
    c.mirrorSource = true;
    c.inRuntimeCall = runtimeCalls > 0;
    c.runtimeList = runtime_list(l);
    // (the region the image holds: the game's write into it this frame or the last, never this list's own latch)
    LiveImageRegion rec;
    c.regionKnown = live_image_region(src->pResource, rec);
    c.regionLatched = !c.regionKnown || rec.latched;
    const LiveEyes le = rec.le;
    c.live = le.on();
    if (c.regionKnown && c.regionLatched && !c.live && !c.inRuntimeCall && !c.runtimeList)
        return false;  // (the launch size: as given)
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
    c.dstChain = c.texToTex && chain_image(dst->pResource);
    LiveMirrorFormats fs, fd;
    const bool knownS = live_mirror_formats(sd.Format, fs), knownD = live_mirror_formats(dd.Format, fd);
    c.formatsJoin = !(knownS && knownD) || fs.family == fd.family;
    ComPtr<ID3D12Device> d;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) return false;
    std::lock_guard<std::mutex> guard(mirror.lock);
    if (FAILED(d->GetDeviceRemovedReason())) {
        mirror_drop(true);
        return say_left("the device was removed", dst, x, y, src, box);
    }
    mirror_device(d.Get());
    c.viewable = knownS && knownD && view_supported(d.Get(), fs.view);
    c.direct = l->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT;
    c.listRefused = live_record_refused(s.renderPass, l->GetType(), LiveRecord::kPatch);
    c.twoQueues = twoQueues.load(std::memory_order_relaxed);
    if (const char* why = live_mirror_refused(c)) return say_left(why, dst, x, y, src, box);
    if (!opts.executeHook)
        return say_left("the game's submissions aren't followed (no queue to check our textures against)", dst, x, y,
                        src, box);
    if (!pass_ready(d.Get()))
        return say_left("our pass couldn't be made (its shader or pipeline)", dst, x, y, src, box);
    std::shared_ptr<HeapRec> heap = tailed_heap(s);
    // (without the game's tailed heap: our own, set on the list for the pass, the list's heaps set back after; only
    // where the list's heaps are followed, so "none" is known)
    const bool ownHeap = !heap;
    if (ownHeap) {
        if (!liveMirrorOwnHeap.load(std::memory_order_relaxed))
            return say_left("no shader-visible heap with a tail of ours set on this list (our two views go there)", dst,
                            x, y, src, box);
        if (!aaStateHooked)
            return say_left(
                "no heap with a tail of ours on this list and its heaps aren't followed (the state hooks "
                "aren't in): ours can't be set and theirs put back",
                dst, x, y, src, box);
        // (the hooks went in or out after this list began: heaps it set before them aren't known, so "none" isn't)
        if (s.grp.hookGen != stateHookGen.load(std::memory_order_relaxed) &&
            !liveMirrorAnyHookGen.load(std::memory_order_relaxed))
            return say_left(
                "no heap with a tail of ours on this list, and its heaps aren't known from its start (the state "
                "hooks went in after it began): ours can't be set and theirs put back",
                dst, x, y, src, box);
        heap = own_heap(d.Get());
        if (!heap)
            return say_left("no heap with a tail of ours on this list and our own heap couldn't be made", dst, x, y,
                            src, box);
    }
    if (!textures_ready(d.Get(), sd.Width, sd.Height, fs.family))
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
        if (ownHeap) {
            ID3D12DescriptorHeap* ours[] = {mirror.ownHeap.Get()};
            l->SetDescriptorHeaps(1, ours);
        }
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
            if (ownHeap) {  // (the list's heaps back, or none, then its tables: D3D12 drops them with a heap change)
                if (!s.heapN) {  // (none set before: none after; the array can't be null even for none)
                    ID3D12DescriptorHeap* none[1] = {};
                    l->SetDescriptorHeaps(0, none);
                }
                restore_after_ours(l, s);
            } else {
                restore_compute(l, s);  // (the game's pipeline and compute bindings back)
            }
            s.boundTwin = nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> q(queueLock);
        if (passLists.size() > 256) passLists.clear();
        passLists.insert(l);
        passListsAny.store(true, std::memory_order_relaxed);
    }
    static std::atomic<uint64_t> drewSaid{0};  // (once a region and heap way)
    if (const uint64_t key = live_pack(le) ^ (ownHeap ? 1ull << 63 : 0); drewSaid.exchange(key) != key) {
        if (ownHeap)
            logf(
                "d3d12 multiview: live mirror fix: our own shader-visible heap set for the pass on list %p: its heaps "
                "were %s; set back after (or none), its tables with them",
                static_cast<void*>(l), heaps_named(s).c_str());
        logf(
            "d3d12 multiview: live mirror fix: drew: the game's copy of the swapchain image %p (%llux%u fmt %d) into "
            "%p (%llux%u fmt %d, flags 0x%x) replaced by our pass: the region %ux%u an eye (launch %ux%u, as the image "
            "was written in frame %llu, both eyes from the top left) stretched over the whole, each eye's half clamped "
            "half a texel inside; read and written as fmt %d (no sRGB view); whether the target is a desktop back "
            "buffer isn't known here (said once a region)",
            static_cast<void*>(src->pResource), static_cast<unsigned long long>(sd.Width), sd.Height,
            static_cast<int>(sd.Format), static_cast<void*>(dst->pResource), static_cast<unsigned long long>(dd.Width),
            dd.Height, static_cast<int>(dd.Format), static_cast<unsigned>(dd.Flags), le.w, le.h, le.launchW, le.launchH,
            static_cast<unsigned long long>(rec.frame), static_cast<int>(fs.view));
    }
    liveMirrorDraws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

}  // namespace impl

void set_live_mirror_fix(bool on) {
    impl::liveMirrorFix.store(on, std::memory_order_relaxed);
}
void live_scaled_pass_for_tests() {
    impl::liveScaledPasses.fetch_add(1, std::memory_order_relaxed);
}
uint64_t live_mirror_work_for_tests() {
    return impl::liveMirrorWork.load(std::memory_order_relaxed);
}
void live_mirror_any_hook_gen_for_tests(bool on) {
    impl::liveMirrorAnyHookGen.store(on, std::memory_order_relaxed);
}
void live_mirror_own_heap_for_tests(bool on) {
    impl::liveMirrorOwnHeap.store(on, std::memory_order_relaxed);
}
void live_mirror_keep_state_for_tests(bool on) {
    impl::liveMirrorKeepState.store(on, std::memory_order_relaxed);
}
void live_mirror_opt_for_tests(bool on) {
    impl::opts.liveMirror = on;
}
uint64_t live_mirror_draws() {
    return impl::liveMirrorDraws.load(std::memory_order_relaxed);
}
void live_mirror_unlatched_for_tests(bool on) {
    impl::unlatchedForTests.store(on, std::memory_order_relaxed);
}
void live_mirror_session_for_tests(ID3D12Device* d) {
    impl::live_mirror_reset_for(d);
}
bool live_mirror_device_for_tests(ID3D12Device* d) {
    std::lock_guard<std::mutex> guard(impl::mirror.lock);
    if (!d) {  // (the change's own path without a device of its own: our objects retired)
        if (impl::mirror.device) impl::mirror_drop(false);
        return true;
    }
    impl::mirror_device(d);
    return impl::pass_ready(d);
}
uint32_t live_mirror_retired_for_tests() {
    impl::live_mirror_frame();  // (as the frame does)
    std::lock_guard<std::mutex> guard(impl::mirror.lock);
    return static_cast<uint32_t>(impl::mirror.retired.size());
}
int runtime_call_depth() {
    return impl::runtimeCalls;
}
void runtime_call(bool enter) {
    impl::runtimeCalls += enter ? 1 : (impl::runtimeCalls > 0 ? -1 : 0);
}
void presenter_runtime_call(bool enter) {
    impl::presenterCalls += enter ? 1 : (impl::presenterCalls > 0 ? -1 : 0);
}
bool runtime_list_for_tests(const void* list) {
    return impl::runtime_list(list);
}
bool image_live_tag(const void* image, uint32_t& w, uint32_t& h, uint32_t& launchW, uint32_t& launchH) {
    w = h = launchW = launchH = 0;
    if (!image) return false;
    impl::ImageTag t;
    AcquireSRWLockShared(&impl::tagLock);
    const auto it = impl::imageTags.find(image);
    const bool found = it != impl::imageTags.end();
    if (found) t = it->second;
    ReleaseSRWLockShared(&impl::tagLock);
    // (only a tag its final pass set for this acquire, this frame or the last: in doubt, the old behaviour)
    if (!found || !t.trusted || !impl::tag_fresh(t.frame, impl::frames.load(std::memory_order_relaxed))) return false;
    w = t.le.w, h = t.le.h, launchW = t.le.launchW, launchH = t.le.launchH;
    return true;
}
int image_live_tag_state(const void* image) {
    if (!image) return kTagNone;
    impl::ImageTag t;
    AcquireSRWLockShared(&impl::tagLock);
    const auto it = impl::imageTags.find(image);
    const bool found = it != impl::imageTags.end();
    if (found) t = it->second;
    ReleaseSRWLockShared(&impl::tagLock);
    if (!found) return kTagNone;
    if (!t.trusted) return t.why == kTagTrusted ? kTagAcquired : t.why;
    return impl::tag_fresh(t.frame, impl::frames.load(std::memory_order_relaxed)) ? kTagTrusted : kTagStale;
}
void live_tag_old_keep_for_tests(bool on) {
    impl::tagOldKeep.store(on, std::memory_order_relaxed);
}
void live_tag_launch_list_for_tests(bool on) {
    impl::tagLaunchList.store(on, std::memory_order_relaxed);
}
void image_tag_acquired(const void* image) {
    if (!image || impl::tagRulesOff.load(std::memory_order_relaxed)) return;
    AcquireSRWLockExclusive(&impl::tagLock);
    const auto it = impl::imageTags.find(image);
    if (it != impl::imageTags.end()) {
        it->second.trusted = it->second.liveFinal = false;
        it->second.why = kTagAcquired;
    }
    ReleaseSRWLockExclusive(&impl::tagLock);
}
void live_tag_rules_for_tests(bool off) {
    impl::tagRulesOff.store(off, std::memory_order_relaxed);
}
void image_live_tag_set_for_tests(const void* image, uint32_t w, uint32_t h, uint32_t launchW, uint32_t launchH) {
    bool emptied = false;
    AcquireSRWLockExclusive(&impl::tagLock);
    impl::ImageTag& t = impl::tag_entry(image, emptied);
    t.le.launchW = launchW, t.le.launchH = launchH, t.le.w = w, t.le.h = h;
    t.frame = impl::frames.load(std::memory_order_relaxed);
    t.trusted = true;
    t.liveFinal = t.le.on();
    t.why = kTagTrusted;
    ReleaseSRWLockExclusive(&impl::tagLock);
    if (emptied) impl::tag_emptied_say();
}
bool submitted_image_region(const void* image, uint32_t& launchW, uint32_t& launchH, uint32_t& w, uint32_t& h) {
    impl::LiveImageRegion r;
    launchW = launchH = w = h = 0;
    if (!image || !impl::live_image_region(image, r)) return false;
    launchW = r.le.launchW, launchH = r.le.launchH, w = r.le.w, h = r.le.h;
    return true;
}

}  // namespace simqvfr::mv12
