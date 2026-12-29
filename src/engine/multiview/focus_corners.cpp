// [experiment] multiview_focus_mask (0 by default; with the mod's SqvfrD3D12MultiViewStart::focusMask and the player's
// [quad] focus_mask, its corner radius and margin read live): the focus views' corners the compositor never shows get
// the near depth right after the game's focus depth clear (a second clear with rectangles of whole cells), so the
// scene's draws skip them; where an upscaler reads the focus views, focus AA's own copies of them get those texels
// filled from the nearest texel the scene drew before it reads them (never the game's textures). The rounded box only:
// a custom outline stays whole (recon: ace/four-views-focus-corner-mask). A frame's clear and fill take the shape it
// was drawn with (Geometry::cornerRadius, cornerMargin); the compositor takes the live setting, so a corner that opens
// up while the player moves the slider shows the fill's stretched neighbouring colour for the frames in flight.
#include "engine/multiview/focus_corners.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/census.h"
#include "engine/focus_corners_logic.h"

namespace simqvfr::mv12 {
namespace impl {

namespace {

// What the layer hands over (set_focus_corners), under shapeLock.
SRWLOCK shapeLock = SRWLOCK_INIT;
FocusArea shapeArea;
int shapeMargin = 0;
bool shapeOn = false;

// Each eye: whether focus AA's last call for it filled its copies (1) or not (0: not yet, failed, refused, or no
// fill possible): that eye's corners are cleared only after a fill (an upscaler never reads a masked texel).
std::atomic<uint8_t> eyeFilled[2] = {};
std::atomic<const char*> unfillable{nullptr};  // (a format of focus AA's copies takes no typed load and store)
std::atomic<uint64_t> clearsN{0}, cornerTexelsN{0}, fillsN{0}, fillsFailedN{0};
std::atomic<bool> noFillForTests{false};
std::atomic<int> marginForTests{-1};  // (the tests' margin in texels, past the floors; -1: none)

// The rectangles for one view at a size, kept while the shape, the size and the margin stay.
struct Cached {
    FocusArea area;
    uint32_t w = 0, h = 0, margin = 0;
    std::vector<CornerRect> rects;
    uint64_t texels = 0;
};
std::mutex cacheLock;
Cached cached;

// Each reason the mask isn't drawn, said once (all of them again once it is on again).
std::mutex saidLock;
std::vector<const char*> saidWhy;
void say_off(const char* why) {
    {
        std::lock_guard<std::mutex> guard(saidLock);
        if (std::find(saidWhy.begin(), saidWhy.end(), why) != saidWhy.end()) return;
        saidWhy.push_back(why);
    }
    logf("d3d12 multiview: focus corners: off: %s", why);
}

// Why a frame's shape has no mask: the live shape's reason (for the lines only).
const char* shape_off_why() {
    bool on = false;
    FocusArea a;
    AcquireSRWLockShared(&shapeLock);
    on = shapeOn, a = shapeArea;
    ReleaseSRWLockShared(&shapeLock);
    return !on           ? "the player's focus mask is off ([quad] focus_mask=0)"
           : a.outline() ? "a custom outline: the corner mask follows the rounded box only"
                         : "the box isn't rounded ([quad] corner_radius_percent 0)";
}
// The mask for a w x h view of the frame `g` (its own shape): false (and why) where it isn't drawn.
bool corners_now(const Geometry& g, uint32_t w, uint32_t h, FocusArea& area, uint32_t& margin, const char*& why) {
    why = nullptr;
    if (!opts.focusMask) return why = "not asked", false;
    if (!(g.cornerRadius > 0)) return why = shape_off_why(), false;
    if (!w || !h || !g.eyeW || !(g.box > 0)) return why = "no focus view size yet", false;
    area = FocusArea{};
    area.radius = g.cornerRadius;
    margin = focus_corner_margin(g.cornerMargin, static_cast<double>(w) / (g.eyeW * g.box));
    if (const int m = marginForTests.load(std::memory_order_relaxed); m >= 0) margin = static_cast<uint32_t>(m);
    return true;
}
const Cached& rects_for(const FocusArea& area, uint32_t w, uint32_t h, uint32_t margin) {  // (cacheLock held)
    if (cached.area == area && cached.w == w && cached.h == h && cached.margin == margin) return cached;
    cached = {area, w, h, margin, focus_corner_rects(area, w, h, margin), 0};
    for (const CornerRect& r : cached.rects) cached.texels += uint64_t{r.r - r.l} * (r.b - r.t);
    return cached;
}

// The fill's pass: per texel of a view, the masked ones (by the shape, as focus_corner_rects decides them) take the
// colour, depth and vectors of their source (corner_fill_source), never itself masked.
constexpr char kFillCs[] = R"(
cbuffer K : register(b0) { uint2 size; float2 s; float r; float margin; float fillAt; uint cell; float shorter;
                           float eps; };
RWTexture2D<float4> colour : register(u0);
RWTexture2D<float4> depth : register(u1);
RWTexture2D<float4> vectors : register(u2);
float outside(float2 f) {
    float2 q = abs((f - 0.5) * s) - (s * 0.5 - r);
    return length(max(q, 0)) + min(max(q.x, q.y), 0) - r;
}
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= size)) return;
    uint2 c0 = id.xy / cell * cell, c1 = min(c0 + cell, size);
    float half_ = length(float2(c1 - c0) * 0.5) / shorter;
    if (!(outside((float2(c0 + c1) * 0.5) / float2(size)) > margin + half_ - eps)) return;
    float2 p = ((float2(id.xy) + 0.5) / float2(size) - 0.5) * s;
    float2 k = s * 0.5 - r;
    float2 ctr = float2(p.x < 0 ? -k.x : k.x, p.y < 0 ? -k.y : k.y);
    float2 d = p - ctr;
    float len = length(d);
    d = len > 1e-6 ? d / len : float2(0, 0);
    float2 at = ctr + d * fillAt;
    int2 src = clamp(int2(floor((at / s + 0.5) * float2(size))), int2(0, 0), int2(size) - 1);
    colour[id.xy] = colour[src];
    depth[id.xy] = depth[src];
    vectors[id.xy] = vectors[src];
})";
constexpr uint32_t kFillConsts = 10, kFillSets = 64;
struct Fill {
    std::mutex lock;
    ComPtr<ID3D12Device> device;
    bool tried = false, ready = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT step = 0;
    uint32_t next = 0;
} fill;
bool fill_ready(ID3D12Device* d) {  // (fill.lock held)
    if (fill.device.Get() != d) {   // (another device: made again on it; the old one's kept, lists may hold them)
        static std::vector<ComPtr<ID3D12DeviceChild>> old;
        if (fill.root) old.push_back(fill.root);
        if (fill.pso) old.push_back(fill.pso);
        if (fill.heap) old.push_back(fill.heap);
        fill.root.Reset(), fill.pso.Reset(), fill.heap.Reset();
        fill.tried = fill.ready = false;
        fill.device = d;
    }
    if (fill.tried) return fill.ready;
    fill.tried = true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kFillCs, sizeof(kFillCs) - 1, "mv12_focus_corners", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &code, &errors)))
        return false;
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 0};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, kFillConsts};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {1, &range};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(d, 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&fill.root))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = fill.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3 * kFillSets,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&fill.pso))) ||
        FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&fill.heap))))
        return false;
    fill.step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    fill.ready = true;
    return true;
}
bool typed_rw(ID3D12Device* d, DXGI_FORMAT f) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{f};
    return SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
           (fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
           (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) &&
           (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
}

}  // namespace

bool focus_corners_copies_uav() {
    return opts.focusMask;
}
bool focus_corners_formats_ok(ID3D12Device* d, const DXGI_FORMAT (&f)[3]) {
    for (const DXGI_FORMAT one : f)
        if (!typed_rw(d, one)) {
            static std::atomic<int> formatSaid{0};
            if (formatSaid.fetch_add(1) < 4)
                logf(
                    "d3d12 multiview: focus corners: focus AA's copy format %d takes no typed UAV load and store here: "
                    "plain copies, the mask off (focus AA as before)",
                    static_cast<int>(one));
            unfillable.store("a format of focus AA's copies takes no typed load and store");
            eyeFilled[0].store(0), eyeFilled[1].store(0);
            return false;
        }
    unfillable.store(nullptr);
    return true;
}
void focus_corners_eye_refused(int eye) {
    eyeFilled[eye & 1].store(0, std::memory_order_relaxed);
}
void focus_corners_frame(Geometry& g) {
    g.cornerRadius = 0, g.cornerMargin = 0;
    if (!opts.focusMask) return;
    AcquireSRWLockShared(&shapeLock);
    if (shapeOn && !shapeArea.outline()) g.cornerRadius = shapeArea.radius, g.cornerMargin = shapeMargin;
    ReleaseSRWLockShared(&shapeLock);
}
bool focus_corners_history_reset(const Geometry& g, int eye) {
    // (the area drawn grows: a smaller radius, a wider margin, or the mask off: the upscaler's history once anew)
    static float lastRadius[2] = {};
    static int32_t lastMargin[2] = {};
    const int e = eye & 1;
    const bool grows = lastRadius[e] > 0 && (g.cornerRadius < lastRadius[e] || g.cornerMargin > lastMargin[e]);
    lastRadius[e] = g.cornerRadius, lastMargin[e] = g.cornerMargin;
    return grows;
}

void focus_corners_clear(List* l, ListState& s, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, float depth) {
    if (!opts.focusMask || !(flags & D3D12_CLEAR_FLAG_DEPTH)) return;
    Geometry g;
    if (!list_geometry(s, g)) return say_off("the list's focus geometry isn't known");
    FocusArea area;
    uint32_t margin = 0;
    const char* why = nullptr;
    if (!corners_now(g, g.focusW, g.focusH, area, margin, why)) return say_off(why);
    const float nearValue = focus_corner_near(depth);
    if (nearValue < 0) return say_off("the game's focus depth clear isn't 0 or 1 (no far plane known)");
    // (the safety rule, per eye: its corners cleared only once focus AA's last call for it filled its copies; not
    // yet, failed, refused, or no fill possible: that eye's view drawn whole)
    if (const char* noFill = unfillable.load()) return say_off(noFill);
    const bool eyes[2] = {eyeFilled[0].load(std::memory_order_relaxed) == 1,
                          eyeFilled[1].load(std::memory_order_relaxed) == 1};
    if (!eyes[0] && !eyes[1])
        return say_off("focus AA hasn't filled its copies of either eye (not yet, failed, refused, or no upscaler)");
    std::vector<D3D12_RECT> rects;
    uint64_t texels = 0;
    {
        std::lock_guard<std::mutex> guard(cacheLock);
        const Cached& c = rects_for(area, g.focusW, g.focusH, margin);
        texels = c.texels;
        for (int e = 0; e < 2; ++e)
            for (const CornerRect& r : c.rects)
                if (eyes[e])
                    rects.push_back({static_cast<LONG>(r.l + e * g.focusW), static_cast<LONG>(r.t),
                                     static_cast<LONG>(r.r + e * g.focusW), static_cast<LONG>(r.b)});
    }
    if (rects.empty()) return say_off("the margin covers the corners (nothing to mask)");
    {
        Own own;
        clearDsvOriginal(l, dsv, D3D12_CLEAR_FLAG_DEPTH, nearValue, 0, static_cast<UINT>(rects.size()), rects.data());
    }
    clearsN.fetch_add(1, std::memory_order_relaxed);
    cornerTexelsN.fetch_add((eyes[0] + eyes[1]) * texels, std::memory_order_relaxed);
    struct OnKey {  // (the line once a size, shape, margin, near value and eyes)
        uint32_t w = 0, h = 0, margin = 0;
        float radius = 0, nearValue = -1;
        bool left = false, right = false;
        bool operator==(const OnKey&) const = default;
    };
    static std::mutex onLock;
    static OnKey onSaid;
    const OnKey key{g.focusW, g.focusH, margin, area.radius, nearValue, eyes[0], eyes[1]};
    bool sayOn = false;
    {
        std::lock_guard<std::mutex> guard(onLock);
        sayOn = !(onSaid == key);
        onSaid = key;
    }
    if (sayOn) {
        {
            std::lock_guard<std::mutex> guard(saidLock);
            saidWhy.clear();
        }
        logf(
            "d3d12 multiview: focus corners: on: %zu rectangle(s) a view, %llu texels (%.1f%% of %ux%u) at the near "
            "depth %.0f after the game's clear to %.0f; margin %u texels (radius %.0f%%); eyes %s (each after focus "
            "AA filled its copies)",
            rects.size() / (eyes[0] + eyes[1]), static_cast<unsigned long long>(texels),
            100.0 * texels / (double(g.focusW) * g.focusH), g.focusW, g.focusH, nearValue, depth, margin,
            area.radius * 100.0,
            eyes[0] && eyes[1] ? "both"
            : eyes[0]          ? "left only"
                               : "right only");
    }
}

bool focus_corners_fill(ID3D12GraphicsCommandList* l, const Geometry& g, int eye, ID3D12Resource* colour,
                        ID3D12Resource* depth, ID3D12Resource* vectors, uint32_t w, uint32_t h,
                        D3D12_RESOURCE_STATES rest, const char*& why) {
    why = nullptr;
    FocusArea area;
    uint32_t margin = 0;
    if (!corners_now(g, w, h, area, margin, why)) {  // (nothing masked: nothing to fill)
        static std::atomic<const char*> skipSaid{nullptr};
        if (skipSaid.exchange(why) != why)
            logf("d3d12 multiview: focus corners: focus AA's copies (%ux%u) not filled: nothing masked (%s)", w, h,
                 why);
        return why = nullptr, true;
    }
    const auto fail_with = [&](const char* reason) {
        why = reason;
        eyeFilled[eye & 1].store(0, std::memory_order_relaxed);
        fillsFailedN.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (noFillForTests.load(std::memory_order_relaxed)) return fail_with("the tests' control: no fill");
    ComPtr<ID3D12Device> d;
    if (!colour || !depth || !vectors || FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) return fail_with("no copies to fill");
    const D3D12_RESOURCE_DESC cd = colour->GetDesc(), dd = depth->GetDesc(), vd = vectors->GetDesc();
    const D3D12_RESOURCE_FLAGS u = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (!(cd.Flags & u) || !(dd.Flags & u) || !(vd.Flags & u))
        return fail_with("focus AA's copies weren't made for unordered access");
    std::lock_guard<std::mutex> guard(fill.lock);
    if (!fill_ready(d.Get())) return fail_with("the fill's pass couldn't be made");
    if (!typed_rw(d.Get(), cd.Format) || !typed_rw(d.Get(), dd.Format) || !typed_rw(d.Get(), vd.Format))
        return fail_with("a copy's format takes no typed load and store here");
    const CornerShape c = corner_shape(area.radius, w, h);
    const double shorter = std::min(w, h);
    const UINT base = (fill.next++ % kFillSets) * 3;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = fill.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = fill.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * fill.step;
    gpu.ptr += static_cast<UINT64>(base) * fill.step;
    ID3D12Resource* t[3] = {colour, depth, vectors};
    D3D12_RESOURCE_BARRIER to[3] = {}, back[3] = {};
    Own own;
    for (int i = 0; i < 3; ++i) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = t[i]->GetDesc().Format;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        d->CreateUnorderedAccessView(t[i], nullptr, &uv, {cpu.ptr + static_cast<SIZE_T>(i) * fill.step});
        to[i].Transition = {t[i], 0, rest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        back[i] = to[i], std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
    }
    float k[kFillConsts] = {};
    const uint32_t sizes[2] = {w, h};
    std::memcpy(k, sizes, sizeof(sizes));
    k[2] = static_cast<float>(c.sx), k[3] = static_cast<float>(c.sy), k[4] = static_cast<float>(c.r);
    k[5] = static_cast<float>(margin / shorter);
    k[6] = static_cast<float>(c.r + 0.5 * margin / shorter);
    const uint32_t cell = kCornerCell;
    std::memcpy(&k[7], &cell, 4);
    k[8] = static_cast<float>(shorter), k[9] = static_cast<float>(0.5 / shorter);  // (a superset by half a texel)
    barrierOriginal(l, 3, to);
    ID3D12DescriptorHeap* heaps[] = {fill.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(fill.root.Get());
    l->SetPipelineState(fill.pso.Get());
    l->SetComputeRoot32BitConstants(0, kFillConsts, k, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    barrierOriginal(l, 3, back);
    eyeFilled[eye & 1].store(1, std::memory_order_relaxed);
    if (fillsN.fetch_add(1, std::memory_order_relaxed) == 0)
        logf(
            "d3d12 multiview: focus corners: focus AA's copies filled in the corners (%ux%u, margin %u, %u x %u "
            "groups)",
            w, h, margin, (w + 7) / 8, (h + 7) / 8);
    return true;
}

void focus_corners_second() {
    static uint64_t last[4] = {};
    const uint64_t now[4] = {clearsN.load(), cornerTexelsN.load(), fillsN.load(), fillsFailedN.load()};
    if (std::memcmp(now, last, sizeof(now)) == 0) return;
    logf(
        "d3d12 multiview: focus corners: last second: %llu focus depth clear(s) masked (%llu texels), %llu focus AA "
        "copy fill(s), %llu not filled",
        static_cast<unsigned long long>(now[0] - last[0]), static_cast<unsigned long long>(now[1] - last[1]),
        static_cast<unsigned long long>(now[2] - last[2]), static_cast<unsigned long long>(now[3] - last[3]));
    std::memcpy(last, now, sizeof(now));
}

}  // namespace impl

void set_focus_corners(bool on, float radius, int points, const float* point, int marginTexels) {
    FocusArea a;
    a.radius = std::clamp(radius, 0.0f, 1.0f);
    a.points = std::clamp(points, 0, kFocusPointsMax);
    for (int i = 0; i < 2 * a.points && point; ++i) a.point[i] = point[i];
    bool changed = false;
    AcquireSRWLockExclusive(&impl::shapeLock);
    changed = impl::shapeOn != on || !(impl::shapeArea == a) || impl::shapeMargin != marginTexels;
    impl::shapeOn = on, impl::shapeArea = a, impl::shapeMargin = marginTexels;
    ReleaseSRWLockExclusive(&impl::shapeLock);
    if (changed && opts.focusMask)
        logf("d3d12 multiview: focus corners: the player's mask %s, corners %.0f%%%s, margin %d (read live)",
             on ? "on" : "off", a.radius * 100.0, a.outline() ? ", a custom outline (not served)" : "", marginTexels);
}
void focus_corners_counts(uint64_t& clears, uint64_t& fills, uint64_t& notFilled) {
    clears = impl::clearsN.load(), fills = impl::fillsN.load(), notFilled = impl::fillsFailedN.load();
}
void focus_corners_no_fill_for_tests(bool on) {
    impl::noFillForTests.store(on, std::memory_order_relaxed);
}
void focus_corners_margin_for_tests(int texels) {
    impl::marginForTests.store(texels, std::memory_order_relaxed);
}
void focus_corners_filled_for_tests(bool left, bool right) {
    impl::eyeFilled[0].store(left ? 1 : 0), impl::eyeFilled[1].store(right ? 1 : 0);
    impl::unfillable.store(nullptr);
}
void focus_mask_for_tests(bool on) {
    impl::opts.focusMask = on;
}
bool focus_corners_fill_for_tests(ID3D12GraphicsCommandList* l, const Geometry& g, int eye, ID3D12Resource* colour,
                                  ID3D12Resource* depth, ID3D12Resource* vectors, uint32_t w, uint32_t h,
                                  D3D12_RESOURCE_STATES rest) {
    const char* why = nullptr;
    const bool ok = impl::focus_corners_fill(l, g, eye, colour, depth, vectors, w, h, rest, why);
    if (!ok) logf("d3d12 multiview: focus corners: the tests' copies not filled: %s", why ? why : "?");
    return ok;
}

}  // namespace simqvfr::mv12
