// Live eyes' mirror fix (SqvfrD3D12MultiViewStart::liveMirror, ace_multiview_live_mirror_fix): the game's whole copy of
// a submitted swapchain image into a texture of its size (its desktop mirror) replaced, while the eyes are live, by our
// stretch of the region the image was written with.
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"
#include "multiview/dlss_root_logic.h"
#include "engine/d3d12_multiview_live_mirror.h"
#include "engine/d3d12_multiview_live_gpu_time.h"

namespace mv12test {

namespace {

// The pure part: which reason each condition gives, the formats, and the sample points' clamps.
void live_mirror_logic_checks() {
    mv::LiveMirrorCopy ok;
    ok.live = ok.mirrorSource = ok.texToTex = true;
    ok.launchW = 64, ok.launchH = 48;
    ok.srcW = ok.dstW = 128, ok.srcH = ok.dstH = 48;
    ok.box = true, ok.boxR = 128, ok.boxB = 48;
    const bool served = mv::live_mirror_refused(ok) == nullptr;
    int right = 0, cases = 0;
    std::string wrong;
    auto refuses = [&](const char* name, const std::function<void(mv::LiveMirrorCopy&)>& change, const char* want) {
        mv::LiveMirrorCopy c = ok;
        change(c);
        ++cases;
        const char* got = mv::live_mirror_refused(c);
        if (got && std::strcmp(got, want) == 0)
            ++right;
        else
            wrong += std::string(" ") + name + "=" + (got ? got : "(none)");
    };
    refuses("key", [](mv::LiveMirrorCopy& c) { c.key = false; }, "the key is off (ace_multiview_live_mirror_fix=0)");
    refuses(
        "runtime call", [](mv::LiveMirrorCopy& c) { c.inRuntimeCall = true; },
        "recorded inside a call into the OpenXR runtime (the runtime's own work, or ours)");
    refuses(
        "runtime list", [](mv::LiveMirrorCopy& c) { c.runtimeList = true; },
        "on a list made inside a call into the OpenXR runtime (not the game's)");
    refuses("source", [](mv::LiveMirrorCopy& c) { c.mirrorSource = false; }, "its source isn't a swapchain image");
    refuses(
        "no record", [](mv::LiveMirrorCopy& c) { c.regionKnown = false; },
        "no write of the game's into the image seen this frame or the last (its region unknown)");
    refuses("launch", [](mv::LiveMirrorCopy& c) { c.live = false; }, "the image holds the eyes at their launch size");
    refuses(
        "footprint", [](mv::LiveMirrorCopy& c) { c.texToTex = false; }, "a side is a buffer footprint (a readback)");
    refuses("sub", [](mv::LiveMirrorCopy& c) { c.dstSub = 1; }, "a subresource past 0");
    refuses("point", [](mv::LiveMirrorCopy& c) { c.x = 2; }, "its destination point isn't 0,0,0");
    refuses("part", [](mv::LiveMirrorCopy& c) { c.boxR = 64; }, "a part of the source (its box isn't the whole image)");
    refuses(
        "part top", [](mv::LiveMirrorCopy& c) { c.boxT = 1; }, "a part of the source (its box isn't the whole image)");
    refuses(
        "atlas size", [](mv::LiveMirrorCopy& c) { c.srcW = c.dstW = c.boxR = 256; },
        "its source isn't the eye atlas's size");
    refuses("dst size", [](mv::LiveMirrorCopy& c) { c.dstW = 256; }, "its destination isn't the source's size");
    refuses("dst ms", [](mv::LiveMirrorCopy& c) { c.dstSamples = 4; }, "a side is multisampled");
    refuses("src ms", [](mv::LiveMirrorCopy& c) { c.srcSamples = 2; }, "a side is multisampled");
    refuses("room", [](mv::LiveMirrorCopy& c) { c.dstRoom = true; }, "its destination is a room");
    refuses("chain", [](mv::LiveMirrorCopy& c) { c.dstChain = true; }, "its destination is a swapchain image");
    refuses("family", [](mv::LiveMirrorCopy& c) { c.formatsJoin = false; }, "its formats aren't one copy family");
    refuses(
        "view", [](mv::LiveMirrorCopy& c) { c.viewable = false; },
        "a format our pass can't view (no typed load and store of its family)");
    refuses(
        "compute list", [](mv::LiveMirrorCopy& c) { c.direct = false; },
        "not a direct list (our one pair of textures serves one direct queue)");
    refuses(
        "render pass",
        [](mv::LiveMirrorCopy& c) {
            c.listRefused = simqvfr::mv12::live_record_refused(true, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                               simqvfr::mv12::LiveRecord::kPatch);
        },
        "inside a render pass (no barrier, dispatch, clear or copy of ours there)");
    refuses(
        "two queues", [](mv::LiveMirrorCopy& c) { c.twoQueues = true; },
        "lists with our pass went to two queues (the pass off for the session)");
    const bool noBoxServed = [&] {
        mv::LiveMirrorCopy c = ok;
        c.box = false;
        return mv::live_mirror_refused(c) == nullptr;
    }();
    mv::LiveMirrorFormats f;
    const bool srgb = mv::live_mirror_formats(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, f) &&
                      f.view == DXGI_FORMAT_R8G8B8A8_UNORM && f.family == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    const bool bgra =
        mv::live_mirror_formats(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, f) && f.view == DXGI_FORMAT_B8G8R8A8_UNORM;
    const bool uintOut = !mv::live_mirror_formats(DXGI_FORMAT_R8G8B8A8_UINT, f);
    const bool lok = served && noBoxServed && right == cases && srgb && bgra && uintOut;
    std::printf(
        "d3d12 multiview gate live-mirror logic: a whole mirror copy served=%d (no box=%d), the right reason for %d of "
        "%d conditions%s, sRGB read raw=%d, BGRA=%d, UINT refused=%d -> %s\n",
        served ? 1 : 0, noBoxServed ? 1 : 0, right, cases, wrong.empty() ? "" : (" (wrong:" + wrong + ")").c_str(),
        srgb ? 1 : 0, bgra ? 1 : 0, uintOut ? 1 : 0, lok ? "PASS" : "CHECK");
    check(lok, "live mirror: the copies it takes, and the reason for each one it leaves alone");
    // The taps: every texel of the result reads its own eye's half of the region, inside it (the right and bottom
    // edges, the middle). Control: the sample point not clamped reads past the half at the edges.
    const uint32_t launchW = 64, launchH = 64, w = 48, h = 32;
    int outside = 0, unclampedOutside = 0;
    for (uint32_t Y = 0; Y < launchH; ++Y)
        for (uint32_t X = 0; X < 2 * launchW; ++X) {
            const mv::LiveMirrorTaps t = mv::live_mirror_taps(X, Y, launchW, launchH, w, h);
            const uint32_t e = X >= launchW ? 1 : 0, lo = e * w, hi = e * w + w - 1;
            outside += (t.x0 < lo || t.x1 > hi || t.x0 > hi || t.y0 > h - 1 || t.y1 > h - 1) ? 1 : 0;
            const float sx = lo + (static_cast<float>(X - e * launchW) + 0.5f) * w / launchW - 0.5f;
            const float sy = (static_cast<float>(Y) + 0.5f) * h / launchH - 0.5f;
            const int ux = static_cast<int>(std::floor(sx)), uy = static_cast<int>(std::floor(sy));
            unclampedOutside += (ux < static_cast<int>(lo) || ux + 1 > static_cast<int>(hi) || uy < 0 ||
                                 uy + 1 > static_cast<int>(h) - 1)
                                    ? 1
                                    : 0;
        }
    std::printf("d3d12 multiview gate live-mirror taps: texels reading outside their eye's half=%d -> %s\n", outside,
                outside == 0 ? "PASS" : "CHECK");
    check(outside == 0, "live mirror: each texel reads only its own eye's half of the region");
    std::printf("d3d12 multiview gate live-mirror taps control: the point not clamped, outside=%d -> %s\n",
                unclampedOutside, unclampedOutside > 0 ? "FAIL as it must" : "CHECK");
    check(unclampedOutside > 0, "live mirror: the control: unclamped taps read past the half");
}

ComPtr<ID3D12Resource> mirror_tex(Run& r, DXGI_FORMAT f, UINT w, UINT h, D3D12_RESOURCE_FLAGS flags,
                                  D3D12_RESOURCE_STATES st) {
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0,    w, h, 1, 1, f, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,       flags};
    ComPtr<ID3D12Resource> t;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, st, nullptr, IID_PPV_ARGS(&t));
    return t;
}
// `t` (4 bytes a texel, in `before`) given `px`, then left in `after`.
void mirror_upload(Run& r, ID3D12Resource* t, const std::vector<uint8_t>& px, D3D12_RESOURCE_STATES before,
                   D3D12_RESOURCE_STATES after) {
    const D3D12_RESOURCE_DESC d = t->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    r.device->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> u;
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&u));
    uint8_t* m = nullptr;
    if (!u || FAILED(u->Map(0, nullptr, reinterpret_cast<void**>(&m)))) return;
    for (UINT y = 0; y < d.Height; ++y)
        std::memcpy(m + fp.Offset + size_t(y) * fp.Footprint.RowPitch, &px[size_t(y) * d.Width * 4],
                    size_t(d.Width) * 4);
    u->Unmap(0, nullptr);
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_RESOURCE_BARRIER b{};
    if (before != D3D12_RESOURCE_STATE_COPY_DEST) {
        b.Transition = {t, 0, before, D3D12_RESOURCE_STATE_COPY_DEST};
        r.list->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{u.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (after != D3D12_RESOURCE_STATE_COPY_DEST) {
        b.Transition = {t, 0, D3D12_RESOURCE_STATE_COPY_DEST, after};
        r.list->ResourceBarrier(1, &b);
    }
    r.list->Close();
    ID3D12CommandList* lists[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, lists);
    r.wait();
}

constexpr uint8_t kRubbish[4] = {255, 0, 255, 255};

// The image for a region of lw x lh an eye: the left eye a gradient across (red) and two bands down (green), blue 10;
// the right eye red 20, a gradient down (green) and two bands across (blue); rubbish outside.
std::vector<uint8_t> mirror_pattern(uint32_t lw, uint32_t lh) {
    std::vector<uint8_t> px(size_t(kAtlasW) * kEye * 4);
    for (UINT y = 0; y < kEye; ++y)
        for (UINT x = 0; x < kAtlasW; ++x) {
            uint8_t* p = &px[(size_t(y) * kAtlasW + x) * 4];
            std::memcpy(p, kRubbish, 4);
            if (y >= lh || x >= 2 * lw) continue;
            if (x < lw) {
                p[0] = static_cast<uint8_t>(200 - 2 * x), p[1] = y < lh / 2 ? 40 : 160, p[2] = 10;
            } else {
                p[0] = 20, p[1] = static_cast<uint8_t>(60 + 3 * y), p[2] = x - lw < lw / 2 ? 220 : 120;
            }
            p[3] = 255;
        }
    return px;
}

// The expected result, worked out here apart from live_mirror_taps: result texel X of eye e covers [X, X + 1) of its
// launch half; its centre at the same fraction of the eye's region (e x lw + u x lw), held half a texel inside the
// region's half, bilinear between the two texels about it.
int mirror_reference_wrong(const std::vector<uint8_t>& got, const std::vector<uint8_t>& src, uint32_t lw, uint32_t lh) {
    if (got.size() != src.size()) return -1;
    int wrong = 0;
    for (UINT Y = 0; Y < kEye; ++Y)
        for (UINT X = 0; X < kAtlasW; ++X) {
            const int e = X >= kEye ? 1 : 0;
            const double u = (X - e * double(kEye) + 0.5) / kEye, v = (Y + 0.5) / kEye;
            const double lo = e * double(lw), hi = lo + lw;
            const double px = std::min(std::max(lo + u * lw, lo + 0.5), hi - 0.5) - 0.5;
            const double py = std::min(std::max(v * lh, 0.5), lh - 0.5) - 0.5;
            const int i0 = int(std::floor(px)), j0 = int(std::floor(py));
            const int i1 = std::min(i0 + 1, int(hi) - 1), j1 = std::min(j0 + 1, int(lh) - 1);
            const double a = px - i0, b = py - j0;
            for (int c = 0; c < 4; ++c) {
                auto at = [&](int i, int j) { return double(src[(size_t(j) * kAtlasW + i) * 4 + c]); };
                const double want =
                    (at(i0, j0) * (1 - a) + at(i1, j0) * a) * (1 - b) + (at(i0, j1) * (1 - a) + at(i1, j1) * a) * b;
                wrong += std::fabs(got[(size_t(Y) * kAtlasW + X) * 4 + c] - want) > 1.0 ? 1 : 0;
            }
        }
    return wrong;
}

}  // namespace

// A swapchain image (128 x 64: two 64 x 64 eyes) written by the game's draw each frame (its region recorded there),
// holding the region (75% x 50%: 48 x 32 an eye), rubbish outside, copied whole by the game into a texture of its size
// (an sRGB format, the image typeless) as a mirror. Our pass: the region stretched over the whole, against a reference
// of the test's own; the left half's blue (10 there) and the right half's red (20 there) exactly as stored. The game's
// next dispatch and next draw, with no binding of their own again, right. A size change; the region from the image's
// write, not from the copying list; the mod not opted in, the key off, the launch size, a copy inside a call into the
// runtime and on a list made inside one, no write seen: the copy as given. Each condition that leaves a copy alone.
void live_mirror_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    live_mirror_logic_checks();
    const int logAt = log_print("d3d12 multiview: live mirror fix", 1 << 30);
    mv::live_eyes_for_tests(true);
    mv::live_mirror_opt_for_tests(true);
    constexpr UINT W = kAtlasW, H = kEye;
    const D3D12_RESOURCE_FLAGS notRoom =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    ComPtr<ID3D12Resource> image =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_TYPELESS, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> target =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> u =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> drawn =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
    const int chainKey = 0;
    ID3D12Resource* const chain = image.Get();
    if (image) mv::swapchain_images(&chainKey, &chain, 1);  // (before its view: the game's target is known as one)
    // The game's heap (large: made with our tail) and its views, made while the post stage is on (then off again).
    ComPtr<ID3D12DescriptorHeap> big, rtvs;
    const D3D12_DESCRIPTOR_HEAP_DESC bigDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 70000,
                                             D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
        rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
    mv::set_stages(mv::kStagePost, true);
    r.device->CreateDescriptorHeap(&bigDesc, IID_PPV_ARGS(&big));
    r.device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvs));
    const UINT rtvStep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE imageRtv{}, drawnRtv{};
    if (rtvs) {
        imageRtv = rtvs->GetCPUDescriptorHandleForHeapStart();
        drawnRtv = {imageRtv.ptr + rtvStep};
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        if (image) r.device->CreateRenderTargetView(image.Get(), &rv, imageRtv);
        if (drawn) r.device->CreateRenderTargetView(drawn.Get(), &rv, drawnRtv);
    }
    mv::set_stages(0, true);
    const bool tail = big && mv::heap_tail(big.Get()) > 0;
    if (big && u)
        r.device->CreateUnorderedAccessView(u.Get(), nullptr, nullptr, big->GetCPUDescriptorHandleForHeapStart());
    // The game's compute pass (its constant into a texture), and its graphics pass (a colour from its constants; mode
    // 1 draws nothing: the game's write into the image that records its region, the picture kept).
    constexpr char kGameCs[] = R"(
cbuffer C : register(b0) { uint k; };
RWTexture2D<float4> u : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { u[id.xy] = float4(k / 255.0, id.x / 255.0, id.y / 255.0, 1); })";
    constexpr char kGameVs[] = R"(
cbuffer K : register(b0) { float4 c; uint mode; };
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return mode == 1 ? float4(2, 2, 0.5, 1) : float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
})";
    constexpr char kGamePs[] = R"(
cbuffer K : register(b0) { float4 c; uint mode; };
float4 main() : SV_Target { return c; })";
    std::string err;
    const auto gameCs = dxil::compile_hlsl(kGameCs, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    const auto gameVs = dxil::compile_hlsl(kGameVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    const auto gamePs = dxil::compile_hlsl(kGamePs, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, 1};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &uavRange};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_ROOT_PARAMETER gp{};
    gp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    gp.Constants = {0, 0, 5};
    const std::vector<uint8_t> gfxBlob = serialize({1, &gp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> gameRoot, gfxRoot;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&gameRoot));
    r.device->CreateRootSignature(0, gfxBlob.data(), gfxBlob.size(), IID_PPV_ARGS(&gfxRoot));
    ComPtr<ID3D12PipelineState> gamePso, gfxPso;
    if (gameRoot && !gameCs.empty()) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = gameRoot.Get();
        cpd.CS = {gameCs.data(), gameCs.size()};
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&gamePso));
    }
    if (gfxRoot && !gameVs.empty() && !gamePs.empty()) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = gfxRoot.Get();
        pd.VS = {gameVs.data(), gameVs.size()};
        pd.PS = {gamePs.data(), gamePs.size()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        r.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&gfxPso));
    }
    const bool made = image && target && u && drawn && tail && rtvs && gamePso && gfxPso && !mv::is_room(image.Get()) &&
                      !mv::is_room(target.Get());
    if (!made) {  // (nothing below can run without them)
        std::printf(
            "d3d12 multiview gate live-mirror setup: made=0 (image %d, target %d, heap tail %d, pipelines %d %d) -> "
            "CHECK\n",
            image ? 1 : 0, target ? 1 : 0, tail ? 1 : 0, gamePso ? 1 : 0, gfxPso ? 1 : 0);
        check(false, "live mirror: the gate's textures, heaps and pipelines are made");
        if (image) mv::swapchain_gone(&chainKey);
        mv::live_mirror_opt_for_tests(false);
        mv::live_eyes_for_tests(false);
        return;
    }
    // One recording, as a game's: its write into the image (`marker`), its compute bindings, then its graphics ones
    // with `drawAfter` (the bound pipeline the last one set), the copy (`into`, `box`), its dispatch or its draw.
    struct Rec {
        const D3D12_TEXTURE_COPY_LOCATION* into = nullptr;
        const D3D12_BOX* box = nullptr;
        bool heaps = true, marker = true, drawAfter = false;
        ID3D12DescriptorHeap* heap = nullptr;  // (with `heaps`: the game's heap set, the big tailed one by default)
        uint32_t k = 77;
        ID3D12Resource* from = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        ID3D12CommandAllocator* alloc = nullptr;
        bool runtime = false;        // (recorded inside a call into the runtime)
        bool unlatched = false;      // (the game's write into the image again, by a list whose region isn't known)
        bool onlyUnlatched = false;  // (... its only write this frame)
        ID3D12CommandQueue* queue = nullptr;
        std::function<void()> beforeHeaps, beforeCopy;  // (the state hooks moved mid-list)
        bool noDispatch = false;                        // (no game dispatch after the copy)
    };
    const D3D12_VIEWPORT vpImage{0, 0, float(W), float(H), 0, 1}, vpDrawn{0, 0, 16, 16, 0, 1};
    const D3D12_RECT scImage{0, 0, LONG(W), LONG(H)}, scDrawn{0, 0, 16, 16};
    auto record = [&](const Rec& c) {
        ID3D12GraphicsCommandList* l = c.list ? c.list : r.list.Get();
        ID3D12CommandAllocator* a = c.alloc ? c.alloc : r.allocator.Get();
        a->Reset();
        l->Reset(a, nullptr);
        if (c.runtime) mv::runtime_call(true);
        if (c.marker) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {image.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
            l->ResourceBarrier(1, &b);
            l->OMSetRenderTargets(1, &imageRtv, FALSE, nullptr);
            l->RSSetViewports(1, &vpImage);
            l->RSSetScissorRects(1, &scImage);
            l->SetGraphicsRootSignature(gfxRoot.Get());
            const uint32_t none[5] = {0, 0, 0, 0, 1};
            l->SetGraphicsRoot32BitConstants(0, 5, none, 0);
            l->SetPipelineState(gfxPso.Get());
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            if (!c.onlyUnlatched) l->DrawInstanced(3, 1, 0, 0);
            if (c.unlatched || c.onlyUnlatched) {  // (a late draw, as a UI's, by a list whose region isn't known)
                mv::live_mirror_unlatched_for_tests(true);
                l->DrawInstanced(3, 1, 0, 0);
                mv::live_mirror_unlatched_for_tests(false);
            }
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
        }
        if (c.beforeHeaps) c.beforeHeaps();
        if (c.heaps) {
            ID3D12DescriptorHeap* hs[] = {c.heap ? c.heap : big.Get()};
            l->SetDescriptorHeaps(1, hs);
            l->SetComputeRootSignature(gameRoot.Get());
            l->SetPipelineState(gamePso.Get());
            l->SetComputeRoot32BitConstant(0, c.k, 0);
            l->SetComputeRootDescriptorTable(1, hs[0]->GetGPUDescriptorHandleForHeapStart());
        }
        if (c.drawAfter) {
            l->OMSetRenderTargets(1, &drawnRtv, FALSE, nullptr);
            l->RSSetViewports(1, &vpDrawn);
            l->RSSetScissorRects(1, &scDrawn);
            l->SetGraphicsRootSignature(gfxRoot.Get());
            const float colour[4] = {c.k / 255.0f, 40 / 255.0f, 200 / 255.0f, 1};
            uint32_t k5[5] = {};
            std::memcpy(k5, colour, sizeof(colour));
            l->SetGraphicsRoot32BitConstants(0, 5, k5, 0);
            l->SetPipelineState(gfxPso.Get());
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        }
        if (c.beforeCopy) c.beforeCopy();
        D3D12_TEXTURE_COPY_LOCATION at{c.from ? c.from : image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        l->CopyTextureRegion(c.into, 0, 0, 0, &at, c.box);
        if (c.drawAfter)
            l->DrawInstanced(3, 1, 0, 0);
        else if (c.heaps && !c.noDispatch)
            l->Dispatch(2, 2, 1);
        if (c.runtime) mv::runtime_call(false);
        l->Close();
        ID3D12CommandList* lists[] = {l};
        ID3D12CommandQueue* q = c.queue ? c.queue : r.queue.Get();
        q->ExecuteCommandLists(1, lists);
        if (q == r.queue.Get()) return r.wait();
        q->Signal(r.fence.Get(), ++r.value);
        const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        r.fence->SetEventOnCompletion(r.value, e);
        WaitForSingleObject(e, INFINITE);
        CloseHandle(e);
    };
    const D3D12_BOX whole{0, 0, 0, W, H, 1};
    D3D12_TEXTURE_COPY_LOCATION intoTarget{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    Rec plain;
    plain.into = &intoTarget;
    plain.box = &whole;
    auto frames = [&](double sx, double sy, uint32_t lw, uint32_t lh, const std::function<void()>& rec) {
        mv::set_eye_region(sx, sy);
        for (int i = 0; i < 6; ++i) mv::frame_from(g, 3.0, 0), rec();
        const mv::LiveEyesState st = mv::live_eyes_state();
        return st.hold == 0 && st.liveW == lw && st.liveH == lh;
    };
    auto readBack = [&](ID3D12Resource* t, D3D12_RESOURCE_STATES st) {
        UINT w = 0, h = 0;
        return read_sub0(r, t, st, 4, w, h);
    };
    auto rawWrong = [&](const std::vector<uint8_t>& got, const std::vector<uint8_t>& src) {
        if (got.size() != src.size()) return -1;
        int n = 0;
        for (size_t i = 0; i < src.size(); i += 4) n += std::memcmp(&got[i], &src[i], 4) ? 1 : 0;
        return n;
    };
    auto rubbishIn = [&](const std::vector<uint8_t>& px) {
        int n = 0;
        for (size_t i = 0; i + 3 < px.size(); i += 4) n += std::memcmp(&px[i], kRubbish, 3) ? 0 : 1;
        return n;
    };
    auto uWrong = [&](uint32_t k) {
        const std::vector<uint8_t> px = readBack(u.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (px.size() < 16 * 16 * 4) return -1;
        int n = 0;
        for (UINT y = 0; y < 16; ++y)
            for (UINT x = 0; x < 16; ++x) {
                const uint8_t* p = &px[(size_t(y) * 16 + x) * 4];
                n += (p[0] != k || p[1] != x || p[2] != y || p[3] != 255) ? 1 : 0;
            }
        return n;
    };
    auto drawnWrong = [&](uint32_t k) {
        const std::vector<uint8_t> px = readBack(drawn.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (px.size() < 16 * 16 * 4) return -1;
        int n = 0;
        for (size_t i = 0; i < px.size(); i += 4) n += (px[i] != k || px[i + 1] != 40 || px[i + 2] != 200) ? 1 : 0;
        return n;
    };
    mv::LiveRule other;  // (rules given, none for a pass here)
    other.stage = mv::kLiveStageCs;
    other.shader = 0x5678;
    other.rows = 1;
    mv::set_live_constants({other});
    mv::set_focus_textures(true);  // (the state hooks in: the list's heaps followed)
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    mv::set_live_mirror_fix(true);
    mv::set_eye_region(1, 1);
    std::vector<uint8_t> src = mirror_pattern(48, 32);
    mirror_upload(r, image.Get(), src, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (int i = 0; i < 2; ++i) mv::frame_from(g, 3.0, 0), record(plain);
    // The stretch: against the reference, the invariants, the brightness, the debug layer.
    const int drew0 = log_count("live mirror fix: drew:");
    const uint64_t draws0 = mv::live_mirror_draws();
    const bool live = frames(0.75, 0.5, 48, 32, [&] { record(plain); });
    const uint64_t drawn75 = mv::live_mirror_draws() - draws0;
    const std::vector<uint8_t> got = readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
    const int refWrong = mirror_reference_wrong(got, src, 48, 32);
    int leftBlue = 0, rightRed = 0;
    double sumGot = 0, sumRaw = 0;
    for (UINT y = 0; y < H && got.size() == src.size(); ++y)
        for (UINT x = 0; x < W; ++x) {
            const uint8_t* p = &got[(size_t(y) * W + x) * 4];
            if (x < kEye) leftBlue += p[2] != 10 ? 1 : 0;
            if (x >= kEye) rightRed += p[0] != 20 ? 1 : 0;
        }
    // (the brightness: the region's mean against the result's, channel by channel; a stretch keeps it to a level)
    for (UINT y = 0; y < 32; ++y)
        for (UINT x = 0; x < 96; ++x) sumRaw += src[(size_t(y) * W + x) * 4] + src[(size_t(y) * W + x) * 4 + 2];
    for (size_t i = 0; i + 3 < got.size(); i += 4) sumGot += got[i] + got[i + 2];
    const double brightness = got.empty() ? 1e9 : std::fabs(sumGot / (double(W) * H) - sumRaw / (96.0 * 32.0));
    const int stretchErrors = errors("live mirror stretch");
    const bool drewSaid = log_count("live mirror fix: drew:") > drew0;
    const bool sok = live && drawn75 >= 6 && refWrong == 0 && leftBlue == 0 && rightRed == 0 && rubbishIn(got) == 0 &&
                     brightness < 3.0 && stretchErrors == 0 && drewSaid;
    std::printf(
        "d3d12 multiview gate live-mirror stretch: region 48x32 of 64x64 an eye, drawn=%llu, texels off the "
        "reference=%d, left blue not 10=%d, right red not 20=%d, rubbish=%d, mean red+blue off the region's=%.2f, "
        "debug errors=%d, drew line new=%d -> %s\n",
        static_cast<unsigned long long>(drawn75), refWrong, leftBlue, rightRed, rubbishIn(got), brightness,
        stretchErrors, drewSaid ? 1 : 0, sok ? "PASS" : "CHECK");
    check(sok, "live mirror: the region stretched over the whole, each eye its own, no rubbish, brightness kept");
    const int stateWrong = uWrong(77);
    std::printf("d3d12 multiview gate live-mirror state: the game's dispatch after our pass, wrong texels=%d -> %s\n",
                stateWrong, stateWrong == 0 ? "PASS" : "CHECK");
    check(stateWrong == 0, "live mirror: the game's pipeline and compute bindings are back after our pass");
    // Control of the state: our compute state left bound: the game's dispatch runs ours, its own texture not written.
    mv::live_mirror_keep_state_for_tests(true);
    mv::frame_from(g, 3.0, 0);
    Rec kept = plain;
    kept.k = 91;
    record(kept);
    mv::live_mirror_keep_state_for_tests(false);
    errors("live mirror state control (expected)");
    const int keptWrong = uWrong(91);
    std::printf("d3d12 multiview gate live-mirror state control: our state left bound, wrong texels=%d -> %s\n",
                keptWrong, keptWrong > 0 ? "FAIL as it must" : "CHECK");
    check(keptWrong > 0, "live mirror: the control: without the restore the game's dispatch goes wrong");
    // The game's draw after our pass, its graphics state and pipeline set before the copy (no control: with our
    // pipeline left bound the draw would run a compute pipeline, which D3D12 doesn't define; the dispatch's control
    // above stands for the same restore).
    Rec draw = plain;
    draw.drawAfter = true;
    draw.k = 120;
    const uint64_t drawDraws0 = mv::live_mirror_draws();
    mv::frame_from(g, 3.0, 0);
    record(draw);
    const int drawWrong = drawnWrong(120), drawErrors = errors("live mirror draw after");
    const bool drawOk = mv::live_mirror_draws() > drawDraws0 && drawWrong == 0 && drawErrors == 0;
    std::printf(
        "d3d12 multiview gate live-mirror draw after: the game's draw after our pass, our pass ran=%d, wrong "
        "texels=%d, debug errors=%d -> %s\n",
        mv::live_mirror_draws() > drawDraws0 ? 1 : 0, drawWrong, drawErrors, drawOk ? "PASS" : "CHECK");
    check(drawOk, "live mirror: the game's draw after our pass draws its own picture");
    // The region from the image's write, not the copying list's: written at 48 x 32, then the region asked at
    // 32 x 48 and a list with only the copy (the image as written a frame before). Control: against the new size.
    mv::set_eye_region(0.5, 0.75);
    Rec copyOnly = plain;
    copyOnly.marker = false;
    for (int i = 0; i < 4; ++i) {  // (the game's write each frame until the new size is drawn: then only the copy)
        mv::frame_from(g, 3.0, 0);
        if (mv::live_eyes_state().liveW == 32) break;
        record(plain);
    }
    record(copyOnly);
    const mv::LiveEyesState moved = mv::live_eyes_state();
    const std::vector<uint8_t> fromImage = readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
    const int asWritten = mirror_reference_wrong(fromImage, src, 48, 32);
    const int asList = mirror_reference_wrong(fromImage, src, 32, 48);
    const bool imageOk = moved.liveW == 32 && moved.liveH == 48 && asWritten == 0;
    std::printf(
        "d3d12 multiview gate live-mirror image region: the region now %ux%u, the image written at 48x32: off the "
        "image's reference=%d -> %s\n",
        moved.liveW, moved.liveH, asWritten, imageOk ? "PASS" : "CHECK");
    check(imageOk, "live mirror: the region the image was written with, not the copying list's");
    std::printf("d3d12 multiview gate live-mirror image region control: against the new size, off=%d -> %s\n", asList,
                asList > 0 ? "FAIL as it must" : "CHECK");
    check(asList > 0, "live mirror: the control: the new size's picture differs");
    // A size change: the image written at 32 x 48 from here (its pattern for that size), the stretch with it.
    std::vector<uint8_t> src2 = mirror_pattern(32, 48);
    mirror_upload(r, image.Get(), src2, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const int drew1 = log_count("live mirror fix: drew:");
    const bool live2 = frames(0.5, 0.75, 32, 48, [&] { record(plain); });
    const std::vector<uint8_t> got2 = readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
    const int ref2 = mirror_reference_wrong(got2, src2, 32, 48), old2 = mirror_reference_wrong(got2, src2, 48, 32);
    const bool resized = live2 && ref2 == 0 && rubbishIn(got2) == 0 && log_count("live mirror fix: drew:") > drew1;
    std::printf(
        "d3d12 multiview gate live-mirror size change: region 32x48, off the reference=%d, rubbish=%d, drew line for "
        "it=%d -> %s\n",
        ref2, rubbishIn(got2), log_count("live mirror fix: drew:") > drew1 ? 1 : 0, resized ? "PASS" : "CHECK");
    check(resized, "live mirror: a size change stretches the new region");
    std::printf("d3d12 multiview gate live-mirror size change control: against the old size, off=%d -> %s\n", old2,
                old2 > 0 ? "FAIL as it must" : "CHECK");
    check(old2 > 0, "live mirror: the control: the old size's picture differs");
    // A late write into the image by a list whose region isn't known, after the game's known one in the same frame:
    // the known region kept, the stretch drawn. Then such a write alone: the copy as given, its reason said. Control:
    // the same frames without it, drawn (above).
    {
        Rec late = plain;
        late.unlatched = true;
        const int keptLines = log_count("the known region kept");
        const uint64_t d0 = mv::live_mirror_draws();
        const bool liveLate = frames(0.5, 0.75, 32, 48, [&] { record(late); });
        const int lateRef =
            mirror_reference_wrong(readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST), src2, 32, 48);
        const bool lateOk = liveLate && mv::live_mirror_draws() - d0 >= 6 && lateRef == 0 &&
                            log_count("the known region kept") > keptLines;
        std::printf(
            "d3d12 multiview gate live-mirror unlatched after latched: drawn=%llu, off the reference=%d, kept line "
            "new=%d -> %s\n",
            static_cast<unsigned long long>(mv::live_mirror_draws() - d0), lateRef,
            log_count("the known region kept") > keptLines ? 1 : 0, lateOk ? "PASS" : "CHECK");
        check(lateOk, "live mirror: a later write by a list whose region isn't known keeps this frame's region");
        Rec alone1 = plain;
        alone1.onlyUnlatched = true;
        const int reason0 = log_count("a copy left as it is: the image was last written by a list whose region");
        const uint64_t d1 = mv::live_mirror_draws();
        frames(0.5, 0.75, 32, 48, [&] { record(alone1); });
        const bool none = mv::live_mirror_draws() == d1;
        const bool raw = rawWrong(readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST), src2) == 0;
        const bool said =
            log_count("a copy left as it is: the image was last written by a list whose region") > reason0;
        std::printf(
            "d3d12 multiview gate live-mirror unlatched alone: drawn=%d, as given=%d, new reason line=%d -> %s\n",
            none ? 0 : 1, raw ? 1 : 0, said ? 1 : 0, none && raw && said ? "PASS" : "CHECK");
        check(none && raw && said, "live mirror: a write only by a list whose region isn't known leaves the copy");
        std::printf("d3d12 multiview gate live-mirror unlatched control: the known write only, drawn=%llu -> %s\n",
                    static_cast<unsigned long long>(mv::live_mirror_draws() - d0),
                    lateOk ? "FAIL as it must" : "CHECK");
    }
    // A list with our pass on a second queue: the pass off for the session (said), the copies as given; a new
    // session's reset (what session() calls) turns it on again. Control: before the reset, still off.
    {
        ComPtr<ID3D12CommandQueue> q2;
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        r.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&q2));
        if (q2) {
            const int offLines = log_count("off for the session: lists with our pass went to two queues");
            Rec other2 = plain;
            other2.queue = q2.Get();
            mv::frame_from(g, 3.0, 0);
            record(other2);  // (our pass recorded, then submitted on the second queue)
            const int reason0 = log_count("a copy left as it is: lists with our pass went to two queues");
            const uint64_t d0 = mv::live_mirror_draws();
            frames(0.5, 0.75, 32, 48, [&] { record(plain); });
            const bool offSaid = log_count("off for the session: lists with our pass went to two queues") > offLines;
            const bool stillOff = mv::live_mirror_draws() == d0 &&
                                  log_count("a copy left as it is: lists with our pass went to two queues") > reason0;
            const int onLines = log_count("live mirror fix: on again (a new session)");
            mv::live_mirror_session_for_tests(r.device.Get());
            const uint64_t d1 = mv::live_mirror_draws();
            frames(0.5, 0.75, 32, 48, [&] { record(plain); });
            const bool backOn =
                mv::live_mirror_draws() - d1 >= 6 && log_count("live mirror fix: on again (a new session)") > onLines;
            std::printf("d3d12 multiview gate live-mirror two queues: off said=%d, the new session on again=%d -> %s\n",
                        offSaid ? 1 : 0, backOn ? 1 : 0, offSaid && backOn ? "PASS" : "CHECK");
            check(offSaid && backOn, "live mirror: a second queue turns it off; a new session on again");
            std::printf("d3d12 multiview gate live-mirror two queues control: before the reset, drawn=%d -> %s\n",
                        stillOff ? 0 : 1, stillOff ? "FAIL as it must" : "CHECK");
            check(stillOff, "live mirror: the control: off until the new session");
        } else {
            std::printf("d3d12 multiview gate live-mirror two queues: a second queue not made -> CHECK\n");
            check(false, "live mirror: a second queue for the two-queue gate");
        }
    }
    // Another device: our pass made on it, then back on the game's: its objects retired, let go once the frames in
    // flight passed, and the other device with them. Control: before those frames, still held.
    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> warp;
        ComPtr<ID3D12Device> otherDevice;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))))
            D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&otherDevice));
        auto refs = [](IUnknown* o) {
            o->AddRef();
            return o->Release();
        };
        if (otherDevice && otherDevice.Get() != r.device.Get()) {
            const bool madeThere = mv::live_mirror_device_for_tests(otherDevice.Get());
            mv::live_mirror_device_for_tests(r.device.Get());
            const uint32_t heldNow = mv::live_mirror_retired_for_tests();
            const ULONG refsNow = refs(otherDevice.Get());
            for (int i = 0; i < 20; ++i) mv::frame_from(g, 3.0, 0);
            const uint32_t heldAfter = mv::live_mirror_retired_for_tests();
            const ULONG refsAfter = refs(otherDevice.Get());
            const bool released = madeThere && heldNow > 0 && heldAfter == 0 && refsAfter == 1;
            std::printf(
                "d3d12 multiview gate live-mirror device change: made on the otherDevice=%d, retired then %u, after "
                "the "
                "frames %u, its refs %lu -> %lu -> %s\n",
                madeThere ? 1 : 0, heldNow, heldAfter, refsNow, refsAfter, released ? "PASS" : "CHECK");
            check(released, "live mirror: another device's objects let go after the frames in flight, the device too");
            std::printf(
                "d3d12 multiview gate live-mirror device change control: before the frames, held=%u refs=%lu -> %s\n",
                heldNow, refsNow, heldNow > 0 && refsNow > 1 ? "FAIL as it must" : "CHECK");
            check(heldNow > 0 && refsNow > 1, "live mirror: the control: held while lists may use them");
            const uint64_t d0 = mv::live_mirror_draws();
            frames(0.5, 0.75, 32, 48, [&] { record(plain); });  // (made again on the game's device)
            check(mv::live_mirror_draws() - d0 >= 6, "live mirror: drawn again on the game's device after the change");
        } else {
            // (D3D12 hands back the one device an adapter has: the change's own path, retiring our objects, taken
            // without a device of its own; the otherDevice device's release isn't seen here)
            mv::live_mirror_device_for_tests(nullptr);
            const uint32_t heldNow = mv::live_mirror_retired_for_tests();
            for (int i = 0; i < 20; ++i) mv::frame_from(g, 3.0, 0);
            const uint32_t heldAfter = mv::live_mirror_retired_for_tests();
            const bool released = heldNow > 0 && heldAfter == 0;
            std::printf(
                "d3d12 multiview gate live-mirror device change: one device an adapter here: retired %u, after the "
                "frames in flight %u -> %s\n",
                heldNow, heldAfter, released ? "PASS" : "CHECK");
            check(released, "live mirror: retired objects let go after the frames in flight, not by count");
            std::printf("d3d12 multiview gate live-mirror device change control: before the frames, held=%u -> %s\n",
                        heldNow, heldNow > 0 ? "FAIL as it must" : "CHECK");
            check(heldNow > 0, "live mirror: the control: held while lists may use them");
            const uint64_t d0 = mv::live_mirror_draws();
            frames(0.5, 0.75, 32, 48, [&] { record(plain); });  // (made again)
            check(mv::live_mirror_draws() - d0 >= 6, "live mirror: drawn again after the objects were retired");
        }
    }
    // Each case that leaves the copy as the game gave it, live: nothing drawn, the copy as given, its reason said in a
    // new line (none for the mod not opted in). Control: the whole copy above, every condition met, drawn.
    struct Alone {
        const char* name;
        bool ok;
    };
    std::vector<Alone> alone;
    auto leftAlone = [&](const char* name, const char* reason, const std::function<void()>& rec,
                         const std::function<bool()>& asGiven) {
        const int lines0 = log_count(reason ? reason : "live mirror fix: a copy left as it is");
        const uint64_t d0 = mv::live_mirror_draws();
        const bool liveNow = frames(0.5, 0.75, 32, 48, rec);
        const bool none = mv::live_mirror_draws() == d0;
        const bool given = asGiven();
        const int lines = log_count(reason ? reason : "live mirror fix: a copy left as it is") - lines0;
        const bool said = reason ? lines > 0 : lines == 0;
        const bool ok = liveNow && none && given && said;
        std::printf("d3d12 multiview gate live-mirror left alone (%s): live=%d, drawn=%d, as given=%d, %s=%d -> %s\n",
                    name, liveNow ? 1 : 0, none ? 0 : 1, given ? 1 : 0, reason ? "new reason line" : "no line",
                    said ? 1 : 0, ok ? "PASS" : "CHECK");
        check(ok, (std::string("live mirror: left alone: ") + name).c_str());
        alone.push_back({name, ok});
    };
    auto targetRaw = [&] { return rawWrong(readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST), src2) == 0; };
    mv::live_mirror_opt_for_tests(false);
    leftAlone("the mod not opted in", nullptr, [&] { record(plain); }, targetRaw);
    mv::live_mirror_opt_for_tests(true);
    mv::set_live_mirror_fix(false);
    leftAlone("the key off", "in force: off (ace_multiview_live_mirror_fix=0", [&] { record(plain); }, targetRaw);
    {   // The key at 0 (its default): nothing of the fix runs past its check (no write recorded, no copy looked at, no
        // submission's lists looked up, so no heap or texture made), the game's copy as given. Control: the key at 1.
        const uint64_t w0 = mv::live_mirror_work_for_tests();
        frames(0.5, 0.75, 32, 48, [&] { record(plain); });
        const uint64_t offWork = mv::live_mirror_work_for_tests() - w0;
        const bool raw = targetRaw();
        std::printf("d3d12 multiview gate live-mirror key 0: work past the check %llu, the copy as given %d -> %s\n",
                    static_cast<unsigned long long>(offWork), raw ? 1 : 0, offWork == 0 && raw ? "PASS" : "CHECK");
        check(offWork == 0 && raw, "live mirror: the key at 0: nothing of the fix runs, the copy goes as given");
        mv::set_live_mirror_fix(true);
        const uint64_t w1 = mv::live_mirror_work_for_tests();
        frames(0.5, 0.75, 32, 48, [&] { record(plain); });
        const uint64_t onWork = mv::live_mirror_work_for_tests() - w1;
        std::printf("d3d12 multiview gate live-mirror key 0 control: the key at 1, work %llu -> %s\n",
                    static_cast<unsigned long long>(onWork), onWork > 0 ? "FAIL as it must" : "CHECK");
        check(onWork > 0, "live mirror: the control: the key at 1 runs the fix");
    }
    mv::set_live_mirror_fix(true);
    Rec inRuntime = plain;
    inRuntime.runtime = true;
    leftAlone(
        "inside a call into the runtime", "a copy left as it is: recorded inside a call into the OpenXR runtime",
        [&] { record(inRuntime); }, targetRaw);
    ComPtr<ID3D12CommandAllocator> runtimeAlloc;
    ComPtr<ID3D12GraphicsCommandList> runtimeList;
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&runtimeAlloc));
    mv::runtime_call(true);  // (as a runtime makes its lists inside xrCreateSession)
    if (runtimeAlloc)
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, runtimeAlloc.Get(), nullptr,
                                    IID_PPV_ARGS(&runtimeList));
    mv::runtime_call(false);
    if (runtimeList) {
        runtimeList->Close();
        Rec onRuntimeList = plain;
        onRuntimeList.list = runtimeList.Get();
        onRuntimeList.alloc = runtimeAlloc.Get();
        leftAlone(
            "a list made inside a call into the runtime",
            "a copy left as it is: on a list made inside a call into the OpenXR runtime",
            [&] { record(onRuntimeList); }, targetRaw);
    }
    // A runtime's list made inside the paced D3D12 presenter's call to it (its thread in mv12::OwnScope, the call marked
    // by mv12::PresenterRuntimeCall), recorded later outside it, as a runtime's own thread would. Control: a list made
    // in our own scope alone (the compositor's, our deferred lists) isn't taken for the runtime's.
    ComPtr<ID3D12CommandAllocator> ownAlloc;
    ComPtr<ID3D12GraphicsCommandList> ownList;
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ownAlloc));
    ComPtr<ID3D12CommandAllocator> scopeAlloc;  // (its own: an allocator takes one open list at a time)
    ComPtr<ID3D12GraphicsCommandList> scopeList;
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&scopeAlloc));
    if (ownAlloc && scopeAlloc) {
        const mv::OwnScope own;
        {
            const mv::PresenterRuntimeCall call;
            r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ownAlloc.Get(), nullptr,
                                        IID_PPV_ARGS(&ownList));
        }
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, scopeAlloc.Get(), nullptr,
                                    IID_PPV_ARGS(&scopeList));
    }
    if (scopeList) {
        scopeList->Close();
        const bool taken = mv::runtime_list_for_tests(scopeList.Get());
        std::printf(
            "d3d12 multiview gate live-mirror presenter list control: a list made in our own scope alone kept as the "
            "runtime's=%d -> %s\n",
            taken ? 1 : 0, taken ? "CHECK (any own scope's list taken for the runtime's)" : "FAIL as it must");
        check(!taken, "live mirror: the control: a list of our own scope alone isn't the runtime's");
    }
    if (ownList) {
        ownList->Close();
        Rec onOwnList = plain;
        onOwnList.list = ownList.Get();
        onOwnList.alloc = ownAlloc.Get();
        // (its reason is the runtime list's, said once an image by the gate above: no new line)
        leftAlone("a list made inside the paced presenter's call into the runtime", nullptr,
                  [&] { record(onOwnList); }, targetRaw);
    }
    // (no fresh write here: the gates above wrote the image only inside the runtime's call or on its lists)
    leftAlone(
        "no write into the image seen", "a copy left as it is: no write of the game's into the image seen",
        [&] { record(copyOnly); }, targetRaw);
    const D3D12_BOX half{0, 0, 0, kEye, H, 1};
    Rec part = plain;
    part.box = &half;
    leftAlone(
        "a part of the source", "a copy left as it is: a part of the source", [&] { record(part); },
        [&] {
            const std::vector<uint8_t> px = readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
            int n = px.size() == src2.size() ? 0 : 1;
            for (UINT y = 0; y < H && !n; ++y)
                n += std::memcmp(&px[size_t(y) * W * 4], &src2[size_t(y) * W * 4], kEye * 4) ? 1 : 0;
            return n == 0;
        });
    ComPtr<ID3D12Resource> wide =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UNORM, 2 * W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    if (wide) {
        D3D12_TEXTURE_COPY_LOCATION intoWide{wide.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        Rec wider = plain;
        wider.into = &intoWide;
        leftAlone(
            "another size", "a copy left as it is: its destination isn't the source's size", [&] { record(wider); },
            [&] {
                const std::vector<uint8_t> px = readBack(wide.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
                int n = px.size() == size_t(2) * src2.size() ? 0 : 1;
                for (UINT y = 0; y < H && !n; ++y)
                    n += std::memcmp(&px[size_t(y) * 2 * W * 4], &src2[size_t(y) * W * 4], W * 4) ? 1 : 0;
                return n == 0;
            });
    }
    const D3D12_RESOURCE_DESC id = image->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    r.device->GetCopyableFootprints(&id, 0, 1, 0, &fp, nullptr, nullptr, &total);
    const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> rb;
    r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&rb));
    if (rb) {
        D3D12_TEXTURE_COPY_LOCATION intoBuffer{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        intoBuffer.PlacedFootprint = fp;
        Rec readback = plain;
        readback.into = &intoBuffer;
        leftAlone(
            "a readback buffer", "a copy left as it is: a side is a buffer footprint", [&] { record(readback); },
            [&] {
                uint8_t* m = nullptr;
                if (FAILED(rb->Map(0, nullptr, reinterpret_cast<void**>(&m)))) return false;
                int n = 0;
                for (UINT y = 0; y < H; ++y)
                    n += std::memcmp(m + fp.Offset + size_t(y) * fp.Footprint.RowPitch, &src2[size_t(y) * W * 4], W * 4)
                             ? 1
                             : 0;
                rb->Unmap(0, nullptr);
                return n == 0;
            });
    }
    // ACE's copy to its desktop window: on a list with none of the game's heaps set (a copy-only list), and on one
    // with another shader-visible heap of the game's (no tail of ours) whose table the game's dispatch after it uses.
    // Our own heap for the pass, the list's heaps (or none) and tables set back. Controls: without our own heap (as
    // before: the copy left as it is, ACE's line), and our heap left set (the game's dispatch after reads ours).
    {
        ComPtr<ID3D12DescriptorHeap> otherGame;
        const D3D12_DESCRIPTOR_HEAP_DESC sd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
                                            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        r.device->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&otherGame));
        if (otherGame && u)
            r.device->CreateUnorderedAccessView(u.Get(), nullptr, nullptr,
                                                otherGame->GetCPUDescriptorHandleForHeapStart());
        Rec noHeap = plain;
        noHeap.heaps = false;
        Rec otherHeap = plain;
        otherHeap.heap = otherGame.Get();
        otherHeap.k = 63;
        const char* kOwn = "live mirror fix: our own shader-visible heap set for the pass";
        auto way = [&](const Rec& c, int& refWrongOut, uint64_t& drawnOut) {
            const uint64_t d0 = mv::live_mirror_draws();
            const bool liveNow = frames(0.5, 0.75, 32, 48, [&] { record(c); });
            drawnOut = mv::live_mirror_draws() - d0;
            refWrongOut = mirror_reference_wrong(readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST), src2, 32, 48);
            return liveNow;
        };
        const int own0 = log_count(kOwn);
        int noRef = -1, otherRef = -1;
        uint64_t noDrawn = 0, otherDrawn = 0;
        const bool noLive = way(noHeap, noRef, noDrawn);
        const bool otherLive = way(otherHeap, otherRef, otherDrawn);
        const int otherState = uWrong(63);
        const int ownErrors = errors("live mirror own heap");
        const int ownLines = log_count(kOwn) - own0;
        const bool ownOk = otherGame && noLive && otherLive && noDrawn >= 6 && otherDrawn >= 6 && noRef == 0 &&
                           otherRef == 0 && otherState == 0 && ownErrors == 0 && ownLines >= 1;
        std::printf(
            "d3d12 multiview gate live-mirror own heap: no heap on the list drawn=%llu texels off=%d; another heap of "
            "the game's drawn=%llu texels off=%d, the game's dispatch after it wrong=%d; own-heap lines %d, debug "
            "errors %d -> %s\n",
            static_cast<unsigned long long>(noDrawn), noRef, static_cast<unsigned long long>(otherDrawn), otherRef,
            otherState, ownLines, ownErrors, ownOk ? "PASS" : "CHECK");
        check(ownOk, "live mirror: a list without our tailed heap: drawn with our own, the list's heaps set back");
        // Control 1: no heap of our own (the code before): ACE's line, the copy left as it is.
        mv::live_mirror_own_heap_for_tests(false);
        const int left0 = log_count("a copy left as it is: no shader-visible heap with a tail of ours");
        uint64_t beforeDrawn = 0;
        int beforeRef = -1;
        way(noHeap, beforeRef, beforeDrawn);
        mv::live_mirror_own_heap_for_tests(true);
        const bool aceLine = log_count("a copy left as it is: no shader-visible heap with a tail of ours") > left0;
        std::printf(
            "d3d12 multiview gate live-mirror own heap control: without it, drawn=%llu, ACE's line said=%d -> %s\n",
            static_cast<unsigned long long>(beforeDrawn), aceLine ? 1 : 0,
            beforeDrawn == 0 && aceLine ? "FAIL as it must" : "CHECK");
        check(beforeDrawn == 0 && aceLine, "live mirror: the control: no heap of our own, the copy left as it is");
        // Control 2: our heap and state left set: the game's dispatch after it reads our heap, not its own.
        mv::live_mirror_keep_state_for_tests(true);
        mv::frame_from(g, 3.0, 0);
        Rec kept2 = otherHeap;
        kept2.k = 92;
        record(kept2);
        mv::live_mirror_keep_state_for_tests(false);
        errors("live mirror own heap control (expected)");
        const int kept2Wrong = uWrong(92);
        std::printf(
            "d3d12 multiview gate live-mirror own heap control: our heap left set, the game's dispatch wrong=%d -> "
            "%s\n",
            kept2Wrong, kept2Wrong > 0 ? "FAIL as it must" : "CHECK");
        check(kept2Wrong > 0, "live mirror: the control: without the heaps set back the game's dispatch goes wrong");
        // The state hooks going in after the list began (its heaps set while they were out: not known): the copy
        // left as it is (its own reason), the game's dispatch after it right. Control: the heaps taken as known (as
        // before): our pass drawn and "none" set back on a list that had the game's heap.
        Rec mid = otherHeap;
        mid.k = 71;
        mid.beforeHeaps = [] { mv::state_hooks_for_tests(false); };
        mid.beforeCopy = [] { mv::state_hooks_for_tests(true); };
        const char* kMid = "its heaps aren't known from its start";
        const int mid0 = log_count(kMid);
        const uint64_t midD0 = mv::live_mirror_draws();
        frames(0.5, 0.75, 32, 48, [&] { record(mid); });
        const uint64_t midDrawn = mv::live_mirror_draws() - midD0;
        const int midWrong = uWrong(71), midErrors = errors("live mirror hooks mid-list");
        const bool midSaid = log_count(kMid) > mid0;
        const bool midOk = midDrawn == 0 && midWrong == 0 && midSaid && midErrors == 0;
        std::printf(
            "d3d12 multiview gate live-mirror hooks mid-list: drawn=%llu, the game's dispatch after it wrong=%d, its "
            "reason said=%d, debug errors %d -> %s\n",
            static_cast<unsigned long long>(midDrawn), midWrong, midSaid ? 1 : 0, midErrors, midOk ? "PASS" : "CHECK");
        check(midOk, "live mirror: a list whose heaps aren't known from its start: the copy left as it is");
        Rec midTrust = mid;
        midTrust.noDispatch = true;  // (the list left with no heap: no game dispatch after it here)
        mv::live_mirror_any_hook_gen_for_tests(true);
        const uint64_t trustD0 = mv::live_mirror_draws();
        mv::frame_from(g, 3.0, 0);
        record(midTrust);
        mv::live_mirror_any_hook_gen_for_tests(false);
        errors("live mirror hooks mid-list control (expected)");
        const uint64_t trustDrawn = mv::live_mirror_draws() - trustD0;
        std::printf(
            "d3d12 multiview gate live-mirror hooks mid-list control: heaps taken as known, drawn=%llu (the game's "
            "heap replaced by none) -> %s\n",
            static_cast<unsigned long long>(trustDrawn), trustDrawn > 0 ? "FAIL as it must" : "CHECK");
        check(trustDrawn > 0, "live mirror: the control: heaps taken as known, our pass drawn on that list");
    }
    // (a format our pass doesn't view: UINT; that image written by the game's copy into it, its region recorded there)
    ComPtr<ID3D12Resource> uimage =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UINT, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> ufrom =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UINT, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> utarget =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UINT, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    if (uimage && ufrom && utarget) {
        mirror_upload(r, ufrom.Get(), src2, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const int uKey = 1;
        ID3D12Resource* const uchain = uimage.Get();
        mv::swapchain_images(&uKey, &uchain, 1);
        D3D12_TEXTURE_COPY_LOCATION intoU{utarget.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            intoUimage{uimage.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            fromU{ufrom.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        bool readable = false;
        auto uframe = [&] {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b{};
            if (readable) {
                b.Transition = {uimage.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
                r.list->ResourceBarrier(1, &b);
            }
            r.list->CopyTextureRegion(&intoUimage, 0, 0, 0, &fromU, nullptr);  // (the game's write into the image)
            b.Transition = {uimage.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
            readable = true;
            D3D12_TEXTURE_COPY_LOCATION at{uimage.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            r.list->CopyTextureRegion(&intoU, 0, 0, 0, &at, &whole);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        leftAlone("a format it can't view", "a copy left as it is: a format our pass can't view", uframe,
                  [&] { return rawWrong(readBack(utarget.Get(), D3D12_RESOURCE_STATE_COPY_DEST), src2) == 0; });
        mv::swapchain_gone(&uKey);
    }
    const int tKey = 2;  // (last: the target is a swapchain image from here)
    ID3D12Resource* const tchain = target.Get();
    mv::swapchain_images(&tKey, &tchain, 1);
    leftAlone(
        "into a swapchain image", "a copy left as it is: its destination is a swapchain image", [&] { record(plain); },
        targetRaw);
    mv::swapchain_gone(&tKey);
    // The launch size: the copy as given, nothing drawn, nothing said.
    mv::set_eye_region(1, 1);
    const uint64_t fullDraws0 = mv::live_mirror_draws();
    for (int i = 0; i < 6; ++i) mv::frame_from(g, 3.0, 0), record(plain);
    const int fullWrong = rawWrong(readBack(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST), src2);
    const bool fullDrew = mv::live_mirror_draws() != fullDraws0;
    std::printf("d3d12 multiview gate live-mirror launch size: drawn=%d, bytes off the raw copy=%d -> %s\n",
                fullDrew ? 1 : 0, fullWrong, !fullDrew && fullWrong == 0 ? "PASS" : "CHECK");
    check(!fullDrew && fullWrong == 0, "live mirror: at the launch size the game's copy goes as given");
    const int liveRaw = rawWrong(got2, src2);
    std::printf("d3d12 multiview gate live-mirror launch size control: live, bytes off the raw copy=%d -> %s\n",
                liveRaw, liveRaw > 0 ? "FAIL as it must" : "CHECK");
    check(liveRaw > 0, "live mirror: the control: while live the result isn't the raw copy");
    std::printf(
        "d3d12 multiview gate live-mirror left alone control: the whole copy, every condition met, drawn=%llu -> %s\n",
        static_cast<unsigned long long>(drawn75), drawn75 > 0 ? "FAIL as it must" : "CHECK");
    check(drawn75 > 0, "live mirror: the control: the whole copy with every condition met is drawn");
    // [experiment] ace_multiview_live_gpu_time: off, nothing timed; on, the game's direct lists read four frames after
    // their submission and a line a second. (The pairs around patches are the live constants gates'; none here.)
    {
        const mv::LiveGpuTimeCounts off0 = mv::live_gpu_time_counts();
        for (int i = 0; i < 8; ++i) mv::frame_from(g, 3.0, 0), record(plain);
        const mv::LiveGpuTimeCounts off1 = mv::live_gpu_time_counts();
        const bool offQuiet = off1.listsRead == off0.listsRead && off1.lines == off0.lines && off1.full == off0.full;
        mv::set_live_gpu_time(true);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (mv::live_gpu_time_counts().lines == off1.lines && std::chrono::steady_clock::now() < until) {
            mv::frame_from(g, 3.0, 0), record(plain);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        for (int i = 0; i < 6; ++i) mv::frame_from(g, 3.0, 0);  // (the last lists' frames passed)
        mv::set_live_gpu_time(false);
        const mv::LiveGpuTimeCounts on1 = mv::live_gpu_time_counts();
        const bool timed = on1.listsRead > off1.listsRead && on1.lines > off1.lines &&
                           !log_last_here("live gpu time last second:").empty();
        std::printf("d3d12 multiview gate live-gpu-time: on: lists read %llu, lines %llu, not ready %llu -> %s\n",
                    static_cast<unsigned long long>(on1.listsRead - off1.listsRead),
                    static_cast<unsigned long long>(on1.lines - off1.lines),
                    static_cast<unsigned long long>(on1.notReady - off1.notReady), timed ? "PASS" : "CHECK");
        check(timed, "live gpu time: the key on times the game's direct lists, a line a second");
        std::printf("d3d12 multiview gate live-gpu-time control: off, lists read %llu, lines %llu -> %s\n",
                    static_cast<unsigned long long>(off1.listsRead - off0.listsRead),
                    static_cast<unsigned long long>(off1.lines - off0.lines), offQuiet ? "FAIL as it must" : "CHECK");
        check(offQuiet, "live gpu time: the control: off, nothing timed or said");
    }
    // The image's live tag (the layer's uncomposed frames), each frame acquired as the layer says it: the final pass
    // into it by a live list, its eyes scaled, tags the live size before post_prepare (which refuses it here: no
    // doubled pass to stand on); one with no eye pass scaled tags the launch size. A further full-screen pass in the
    // same acquire keeps a live tag; an acquire with no final pass (a loading image drawn whole), a clear or a copy
    // into the image after its final pass, or the chain made again at the same address leave no trusted tag. Control:
    // with the acquire and same-acquire rules off, the old tag stays trusted and the second pass tags the launch size.
    {
        mv::set_stages(mv::kStagePost, false);
        const uint64_t copies0 = mv::count(mv::kFinalCopies);
        uint32_t tw = 0, th = 0, tlw = 0, tlh = 0;
        const auto tag = [&] { return mv::image_live_tag(image.Get(), tw, th, tlw, tlh); };
        Rec fin = plain;
        fin.heaps = false;  // (no game dispatch: with the post stage on, one with no rule would hold the launch size)
        const auto acquire = [&] { mv::image_tag_acquired(image.Get()); };
        const auto liveFrame = [&] {
            acquire();
            mv::live_scaled_pass_for_tests();
            record(fin);
        };
        // (a list of the game's own into the image: a clear of it, or a copy of `target` into it)
        const auto write = [&](bool clear) {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b[2] = {};
            b[0].Transition = {image.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                               clear ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_COPY_DEST};
            b[1].Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(clear ? 1 : 2, b);
            if (clear) {
                const float black[4] = {0, 0, 0, 1};
                r.list->ClearRenderTargetView(imageRtv, black, 0, nullptr);
            } else {
                D3D12_TEXTURE_COPY_LOCATION to{image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                    from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            }
            for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(clear ? 1 : 2, b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        bool stood = false;
        for (int t = 0; t < 10 && !stood; ++t) stood = frames(0.5, 0.75, 32, 48, liveFrame);
        const bool liveTag = tag() && tw == 32 && th == 48 && tlw == W / 2;
        const uint32_t lw1 = tw, lh1 = th;
        const bool refused = mv::count(mv::kFinalCopies) == copies0;
        acquire();
        record(fin);  // (a new acquire, no eye pass scaled since the last final pass: the launch size)
        const bool noPass = tag() && tw == 0 && th == 0;
        liveFrame();
        record(fin);  // (a second full-screen pass in the same acquire, no eye pass scaled for it)
        const bool twoKept = tag() && tw == 32;
        acquire();
        mv::set_stages(0, true);
        record(fin);  // (a new acquire, the image drawn whole with no final pass: a loading image)
        mv::set_stages(mv::kStagePost, false);
        const bool loadingUntrusted = !tag();
        liveFrame();
        write(true);
        const bool clearUntrusted = !tag() && mv::image_live_tag_state(image.Get()) == mv::kTagClear;
        liveFrame();
        write(false);
        const bool copyUntrusted = !tag() && mv::image_live_tag_state(image.Get()) == mv::kTagCopyRegion;
        // A full-screen pass, then a draw, by a list at the launch size after the live final pass: untrusted.
        liveFrame();
        mv::live_tag_launch_list_for_tests(true);
        record(fin);
        mv::live_tag_launch_list_for_tests(false);
        const bool launchPass = !tag() && mv::image_live_tag_state(image.Get()) == mv::kTagLaunchFinal;
        liveFrame();
        mv::set_stages(0, true);
        mv::live_tag_launch_list_for_tests(true);
        record(fin);
        mv::live_tag_launch_list_for_tests(false);
        mv::set_stages(mv::kStagePost, false);
        const bool launchDraw = !tag() && mv::image_live_tag_state(image.Get()) == mv::kTagLaunchDraw;
        // (control: the first review's keep, for any list: the launch-size list's pass leaves the live tag)
        liveFrame();
        mv::live_tag_old_keep_for_tests(true);
        mv::live_tag_launch_list_for_tests(true);
        record(fin);
        mv::live_tag_launch_list_for_tests(false);
        mv::live_tag_old_keep_for_tests(false);
        const bool oldKept = tag() && tw == 32;
        liveFrame();
        mv::swapchain_gone(&chainKey);
        mv::swapchain_images(&chainKey, &chain, 1);  // (the chain made again, its image at the same address)
        const bool remadeUntagged = !tag();
        for (int t = 0; t < 10; ++t)
            if (frames(1.0, 1.0, 0, 0, liveFrame)) break;
        const bool wholeTag = tag() && tw == 0 && th == 0;
        const bool tagOk = stood && liveTag && refused && noPass && twoKept && loadingUntrusted && clearUntrusted &&
                           copyUntrusted && launchPass && launchDraw && remadeUntagged && wholeTag &&
                           log_count("final pass tags its swapchain image at the live size") +
                                   log_count("final pass(es) tagged their swapchain image at the live size") >
                               0;
        std::printf(
            "d3d12 multiview gate live-tag: live %ux%u, post_prepare refused %d, no eye pass launch %d, two passes "
            "kept %d, loading untrusted %d, clear %d, copy %d, a launch-size list's pass %d and draw %d, chain remade "
            "%d, a launch-size frame launch %d -> %s\n",
            lw1, lh1, refused ? 1 : 0, noPass ? 1 : 0, twoKept ? 1 : 0, loadingUntrusted ? 1 : 0,
            clearUntrusted ? 1 : 0, copyUntrusted ? 1 : 0, launchPass ? 1 : 0, launchDraw ? 1 : 0,
            remadeUntagged ? 1 : 0, wholeTag ? 1 : 0, tagOk ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate live-tag launch-list control: any list's later pass keeps the tag, live "
            "%d -> %s\n",
            oldKept ? 1 : 0, oldKept ? "FAIL as it must" : "CHECK");
        check(oldKept, "live tag: the control: kept for any list, a launch-size list's pass leaves the live tag");
        check(tagOk,
              "live tag: trusted from the live final pass to the next acquire, kept by a second pass, never "
              "after a loading image, a clear, a copy or the chain made again");
        // Control: the rules off (the first patch's way): the old live tag trusted after a new acquire drawn whole,
        // and a second pass in one acquire tags the launch size.
        mv::live_tag_rules_for_tests(true);
        for (int t = 0; t < 10; ++t)
            if (frames(0.5, 0.75, 32, 48, liveFrame)) break;
        acquire();
        mv::set_stages(0, true);
        record(fin);
        mv::set_stages(mv::kStagePost, false);
        const bool oldTrusted = tag() && tw == 32;
        liveFrame();
        record(fin);
        const bool secondLaunch = tag() && tw == 0;
        mv::live_tag_rules_for_tests(false);
        std::printf(
            "d3d12 multiview gate live-tag control: rules off, an old live tag trusted after a loading frame %d, a "
            "second pass tags the launch size %d -> %s\n",
            oldTrusted ? 1 : 0, secondLaunch ? 1 : 0, oldTrusted && secondLaunch ? "FAIL as it must" : "CHECK");
        check(oldTrusted && secondLaunch, "live tag: the control: without the rules both faults show");
        mv::set_stages(0, true);
    }
    bool aloneOk = true;
    for (const Alone& a : alone) aloneOk = aloneOk && a.ok;
    if (!sok || stateWrong || !drawOk || !imageOk || !resized || !aloneOk || fullWrong)
        log_print("d3d12 multiview: live mirror fix", logAt);
    errors("live mirror left alone");
    mv::swapchain_gone(&chainKey);
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_mirror_opt_for_tests(false);
    mv::live_eyes_for_tests(false);
}

}  // namespace mv12test
