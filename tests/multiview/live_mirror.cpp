// Live eyes' mirror fix (ace_multiview_live_mirror_fix): the game's whole copy of a submitted swapchain image into a
// texture of its size (its desktop mirror) replaced, while the eyes are live, by our stretch of the live region.
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"
#include "multiview/dlss_root_logic.h"
#include "engine/d3d12_multiview_live_mirror.h"

namespace mv12test {

namespace {

// The pure part: each reason a copy is left alone, the formats, and the sample points' clamps.
void live_mirror_logic_checks() {
    mv::LiveMirrorCopy ok;
    ok.live = ok.mirrorSource = ok.texToTex = true;
    ok.launchW = 64, ok.launchH = 48;
    ok.srcW = ok.dstW = 128, ok.srcH = ok.dstH = 48;
    ok.box = true, ok.boxR = 128, ok.boxB = 48;
    const bool served = mv::live_mirror_refused(ok) == nullptr;
    int left = 0, cases = 0;
    auto refuses = [&](const std::function<void(mv::LiveMirrorCopy&)>& change) {
        mv::LiveMirrorCopy c = ok;
        change(c);
        ++cases;
        left += mv::live_mirror_refused(c) ? 1 : 0;
    };
    refuses([](mv::LiveMirrorCopy& c) { c.key = false; });
    refuses([](mv::LiveMirrorCopy& c) { c.live = false; });
    refuses([](mv::LiveMirrorCopy& c) { c.mirrorSource = false; });
    refuses([](mv::LiveMirrorCopy& c) { c.texToTex = false; });
    refuses([](mv::LiveMirrorCopy& c) { c.dstSub = 1; });
    refuses([](mv::LiveMirrorCopy& c) { c.x = 2; });
    refuses([](mv::LiveMirrorCopy& c) { c.boxR = 64; });  // (a part)
    refuses([](mv::LiveMirrorCopy& c) { c.boxT = 1; });
    refuses([](mv::LiveMirrorCopy& c) { c.srcW = c.dstW = c.boxR = 256; });  // (not the atlas's size)
    refuses([](mv::LiveMirrorCopy& c) { c.dstW = 256; });
    refuses([](mv::LiveMirrorCopy& c) { c.dstSamples = 4; });
    refuses([](mv::LiveMirrorCopy& c) { c.srcSamples = 2; });
    refuses([](mv::LiveMirrorCopy& c) { c.dstRoom = true; });
    refuses([](mv::LiveMirrorCopy& c) { c.dstChain = true; });
    refuses([](mv::LiveMirrorCopy& c) { c.formatsJoin = false; });
    refuses([](mv::LiveMirrorCopy& c) { c.viewable = false; });
    refuses([](mv::LiveMirrorCopy& c) {
        c.listRefused =
            simqvfr::mv12::live_record_refused(true, D3D12_COMMAND_LIST_TYPE_DIRECT, simqvfr::mv12::LiveRecord::kPatch);
    });
    refuses([](mv::LiveMirrorCopy& c) {
        c.listRefused =
            simqvfr::mv12::live_record_refused(false, D3D12_COMMAND_LIST_TYPE_COPY, simqvfr::mv12::LiveRecord::kPatch);
    });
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
    const bool lok = served && noBoxServed && left == cases && srgb && bgra && uintOut;
    std::printf(
        "d3d12 multiview gate live-mirror logic: a whole mirror copy served=%d (no box=%d), left alone %d of %d "
        "conditions, sRGB read raw=%d, BGRA=%d, UINT refused=%d -> %s\n",
        served ? 1 : 0, noBoxServed ? 1 : 0, left, cases, srgb ? 1 : 0, bgra ? 1 : 0, uintOut ? 1 : 0,
        lok ? "PASS" : "CHECK");
    check(lok, "live mirror: the copies it takes and the ones it leaves alone");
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
// `t` (4 bytes a texel, in COPY_DEST) given `px`, then left in `after`.
void mirror_upload(Run& r, ID3D12Resource* t, const std::vector<uint8_t>& px, D3D12_RESOURCE_STATES after) {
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
    u->Map(0, nullptr, reinterpret_cast<void**>(&m));
    for (UINT y = 0; y < d.Height; ++y)
        std::memcpy(m + fp.Offset + size_t(y) * fp.Footprint.RowPitch, &px[size_t(y) * d.Width * 4],
                    size_t(d.Width) * 4);
    u->Unmap(0, nullptr);
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{u.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (after != D3D12_RESOURCE_STATE_COPY_DEST) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {t, 0, D3D12_RESOURCE_STATE_COPY_DEST, after};
        r.list->ResourceBarrier(1, &b);
    }
    r.list->Close();
    ID3D12CommandList* lists[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, lists);
    r.wait();
}

}  // namespace

// A swapchain image (128 x 64: two 64 x 64 eyes) holding the live region at 75% x 50% (48 x 32 an eye: the left eye
// a gradient across and two bands down, the right eye a gradient down and two bands across), rubbish outside, copied
// whole by the game into a texture of its size (an sRGB format, the image typeless) as a mirror. Our pass: the region
// stretched over the whole, against a reference; the left half's blue (10 everywhere there) and the right half's red
// (20 everywhere there) exactly as stored (no sRGB conversion, no mixing across the middle, no rubbish at any edge).
// Key off and the launch size: the raw copy byte for byte. The game's next dispatch after our pass, with no binding
// of its own again: its picture right. Each condition that leaves a copy alone: the raw copy, its reason said.
void live_mirror_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    live_mirror_logic_checks();
    const int logAt = log_print("d3d12 multiview: live mirror fix", 1 << 30);
    mv::live_eyes_for_tests(true);
    constexpr UINT W = kAtlasW, H = kEye;
    const D3D12_RESOURCE_FLAGS notRoom =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    ComPtr<ID3D12Resource> image =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_TYPELESS, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> target =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    const uint32_t lw = 48, lh = 32;  // (75% x 50% of 64 in 16-pixel blocks)
    std::vector<uint8_t> src(size_t(W) * H * 4);
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            uint8_t* p = &src[(size_t(y) * W + x) * 4];
            const uint8_t rubbish[4] = {255, 0, 255, 255};
            std::memcpy(p, rubbish, 4);
            if (y >= lh || x >= 2 * lw) continue;
            if (x < lw) {
                p[0] = static_cast<uint8_t>(200 - 2 * x), p[1] = y < lh / 2 ? 40 : 160, p[2] = 10;
            } else {
                p[0] = 20, p[1] = static_cast<uint8_t>(60 + 3 * y), p[2] = x - lw < lw / 2 ? 220 : 120;
            }
            p[3] = 255;
        }
    mirror_upload(r, image.Get(), src, D3D12_RESOURCE_STATE_COPY_SOURCE);
    // The game's own compute pass after the copy: its heap (large: made with our tail), root signature, pipeline,
    // constant and table bound before the copy, dispatched after it with nothing bound again.
    ComPtr<ID3D12DescriptorHeap> big;
    const D3D12_DESCRIPTOR_HEAP_DESC bigDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 70000,
                                             D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    mv::set_stages(mv::kStagePost, true);  // (a heap gets our tail only with the post stage; off again at once)
    r.device->CreateDescriptorHeap(&bigDesc, IID_PPV_ARGS(&big));
    mv::set_stages(0, true);
    const bool tail = big && mv::heap_tail(big.Get()) > 0;
    ComPtr<ID3D12Resource> u =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (big && u)
        r.device->CreateUnorderedAccessView(u.Get(), nullptr, nullptr, big->GetCPUDescriptorHandleForHeapStart());
    constexpr char kGameCs[] = R"(
cbuffer C : register(b0) { uint k; };
RWTexture2D<float4> u : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { u[id.xy] = float4(k / 255.0, id.x / 255.0, id.y / 255.0, 1); })";
    std::string err;
    const auto gameCs = dxil::compile_hlsl(kGameCs, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, 1};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &uavRange};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> gameRoot;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&gameRoot));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
    cpd.pRootSignature = gameRoot.Get();
    cpd.CS = {gameCs.data(), gameCs.size()};
    ComPtr<ID3D12PipelineState> gamePso;
    r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&gamePso));
    const bool made =
        image && target && u && tail && gamePso && !mv::is_room(image.Get()) && !mv::is_room(target.Get());
    const int chainKey = 0;
    ID3D12Resource* const chain = image.Get();
    mv::swapchain_images(&chainKey, &chain, 1);
    // One recording: the game's bindings, its copy (`into`, a box or none), its dispatch writing `k`.
    auto record = [&](const D3D12_TEXTURE_COPY_LOCATION& into, const D3D12_BOX* box, bool heaps, uint32_t k,
                      ID3D12Resource* from = nullptr) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        if (heaps) {
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            r.list->SetDescriptorHeaps(1, hs);
            r.list->SetComputeRootSignature(gameRoot.Get());
            r.list->SetPipelineState(gamePso.Get());
            r.list->SetComputeRoot32BitConstant(0, k, 0);
            r.list->SetComputeRootDescriptorTable(1, big->GetGPUDescriptorHandleForHeapStart());
        }
        D3D12_TEXTURE_COPY_LOCATION at{from ? from : image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        r.list->CopyTextureRegion(&into, 0, 0, 0, &at, box);
        if (heaps) r.list->Dispatch(2, 2, 1);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    const D3D12_BOX whole{0, 0, 0, W, H, 1};
    D3D12_TEXTURE_COPY_LOCATION intoTarget{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    auto frames = [&](double sx, double sy, const std::function<void()>& rec) {
        mv::set_eye_region(sx, sy);
        for (int i = 0; i < 6; ++i) mv::frame_from(g, 3.0, 0), rec();
        const mv::LiveEyesState st = mv::live_eyes_state();
        return st.hold == 0 && st.liveW == lw && st.liveH == lh;
    };
    auto readTarget = [&](ID3D12Resource* t) {
        UINT w = 0, h = 0;
        return read_sub0(r, t, D3D12_RESOURCE_STATE_COPY_DEST, 4, w, h);
    };
    auto rawWrong = [&](const std::vector<uint8_t>& got) {
        if (got.size() != src.size()) return -1;
        int n = 0;
        for (size_t i = 0; i < src.size(); i += 4) n += std::memcmp(&got[i], &src[i], 4) ? 1 : 0;
        return n;
    };
    auto uWrong = [&](uint32_t k) {
        UINT w = 0, h = 0;
        const std::vector<uint8_t> px = read_sub0(r, u.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4, w, h);
        int n = 0;
        for (UINT y = 0; y < 16 && px.size() >= 16 * 16 * 4; ++y)
            for (UINT x = 0; x < 16; ++x) {
                const uint8_t* p = &px[(size_t(y) * 16 + x) * 4];
                n += (p[0] != k || p[1] != x || p[2] != y || p[3] != 255) ? 1 : 0;
            }
        return px.size() >= 16 * 16 * 4 ? n : -1;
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
    for (int i = 0; i < 2; ++i) mv::frame_from(g, 3.0, 0), record(intoTarget, &whole, true, 30);
    // The stretch: against the reference, the invariants, the brightness, the debug layer.
    const uint64_t draws0 = mv::live_mirror_draws();
    const bool live = frames(0.75, 0.5, [&] { record(intoTarget, &whole, true, 77); });
    const uint64_t drawn = mv::live_mirror_draws() - draws0;
    const std::vector<uint8_t> got = readTarget(target.Get());
    int refWrong = 0, leftBlue = 0, rightRed = 0, rubbish = 0;
    double sumGot = 0, sumRef = 0;
    for (UINT y = 0; y < H && got.size() == src.size(); ++y)
        for (UINT x = 0; x < W; ++x) {
            const mv::LiveMirrorTaps t = mv::live_mirror_taps(x, y, kEye, kEye, lw, lh);
            const uint8_t* p = &got[(size_t(y) * W + x) * 4];
            for (int c = 0; c < 4; ++c) {
                auto at = [&](uint32_t sx, uint32_t sy) {
                    return static_cast<float>(src[(size_t(sy) * W + sx) * 4 + c]);
                };
                const float top = at(t.x0, t.y0) + (at(t.x1, t.y0) - at(t.x0, t.y0)) * t.ax;
                const float bottom = at(t.x0, t.y1) + (at(t.x1, t.y1) - at(t.x0, t.y1)) * t.ax;
                const float want = top + (bottom - top) * t.ay;
                refWrong += std::fabs(p[c] - want) > 1.0f ? 1 : 0;
                sumGot += p[c], sumRef += want;
            }
            if (x < kEye) leftBlue += p[2] != 10 ? 1 : 0;
            if (x >= kEye) rightRed += p[0] != 20 ? 1 : 0;
            rubbish += p[0] == 255 && p[1] == 0 && p[2] == 255 ? 1 : 0;
        }
    const double brightness = got.empty() ? 1e9 : std::fabs(sumGot - sumRef) / (double(W) * H * 4);
    const int stretchErrors = errors("live mirror stretch");
    const int stateWrong = uWrong(77);
    const bool sok = made && live && drawn >= 6 && got.size() == src.size() && refWrong == 0 && leftBlue == 0 &&
                     rightRed == 0 && rubbish == 0 && brightness < 0.5 && stretchErrors == 0;
    std::printf(
        "d3d12 multiview gate live-mirror stretch: region %ux%u of %ux%u an eye, drawn=%llu, texels off the "
        "reference=%d, left blue not 10=%d, right red not 20=%d, rubbish=%d, mean diff=%.3f, debug errors=%d -> %s\n",
        lw, lh, kEye, kEye, static_cast<unsigned long long>(drawn), refWrong, leftBlue, rightRed, rubbish, brightness,
        stretchErrors, sok ? "PASS" : "CHECK");
    check(sok, "live mirror: the region stretched over the whole, each eye its own, no rubbish, brightness kept");
    const std::string drewLine = log_last_here("live mirror fix: drew:");
    std::printf("d3d12 multiview gate live-mirror said: the first draw named=%d -> %s\n", drewLine.empty() ? 0 : 1,
                !drewLine.empty() ? "PASS" : "CHECK");
    check(!drewLine.empty(), "live mirror: its first draw is said");
    std::printf("d3d12 multiview gate live-mirror state: the game's dispatch after our pass, wrong texels=%d -> %s\n",
                stateWrong, stateWrong == 0 ? "PASS" : "CHECK");
    check(stateWrong == 0, "live mirror: the game's pipeline and compute bindings are back after our pass");
    // Control of the state: our compute state left bound: the game's dispatch runs ours, its own texture not written.
    mv::live_mirror_keep_state_for_tests(true);
    mv::frame_from(g, 3.0, 0);
    record(intoTarget, &whole, true, 91);
    mv::live_mirror_keep_state_for_tests(false);
    errors("live mirror state control (expected)");
    const int keptWrong = uWrong(91);
    std::printf("d3d12 multiview gate live-mirror state control: our state left bound, wrong texels=%d -> %s\n",
                keptWrong, keptWrong > 0 ? "FAIL as it must" : "CHECK");
    check(keptWrong > 0, "live mirror: the control: without the restore the game's dispatch goes wrong");
    // The key off: the raw copy (control of the stretch: the rubbish shows).
    mv::set_live_mirror_fix(false);
    const uint64_t offDraws0 = mv::live_mirror_draws();
    const bool liveOff = frames(0.75, 0.5, [&] { record(intoTarget, &whole, true, 77); });
    const std::vector<uint8_t> raw = readTarget(target.Get());
    const int offWrong = rawWrong(raw);
    int offRubbish = 0;
    for (size_t i = 0; i + 3 < raw.size(); i += 4) offRubbish += raw[i] == 255 && raw[i + 1] == 0 && raw[i + 2] == 255;
    const bool offDrew = mv::live_mirror_draws() != offDraws0;
    const bool saidOff = !log_last_here("live mirror fix: in force: off (ace_multiview_live_mirror_fix=0").empty();
    mv::set_live_mirror_fix(true);
    std::printf(
        "d3d12 multiview gate live-mirror key off: live=%d, drawn=%d, bytes off the raw copy=%d, said=%d -> %s\n",
        liveOff ? 1 : 0, offDrew ? 1 : 0, offWrong, saidOff ? 1 : 0,
        liveOff && !offDrew && offWrong == 0 && saidOff ? "PASS" : "CHECK");
    check(liveOff && !offDrew && offWrong == 0 && saidOff, "live mirror: the key off gives the raw copy");
    std::printf("d3d12 multiview gate live-mirror stretch control: the key off, rubbish texels=%d -> %s\n", offRubbish,
                offRubbish > 0 ? "FAIL as it must" : "CHECK");
    check(offRubbish > 0, "live mirror: the control: the game's raw copy shows the stale area");
    // The launch size: the raw copy, nothing drawn.
    mv::set_eye_region(1, 1);
    const uint64_t fullDraws0 = mv::live_mirror_draws();
    for (int i = 0; i < 6; ++i) mv::frame_from(g, 3.0, 0), record(intoTarget, &whole, true, 77);
    const int fullWrong = rawWrong(readTarget(target.Get()));
    const bool fullDrew = mv::live_mirror_draws() != fullDraws0;
    std::printf("d3d12 multiview gate live-mirror launch size: drawn=%d, bytes off the raw copy=%d -> %s\n",
                fullDrew ? 1 : 0, fullWrong, !fullDrew && fullWrong == 0 ? "PASS" : "CHECK");
    check(!fullDrew && fullWrong == 0, "live mirror: at the launch size the game's copy goes as given");
    std::printf("d3d12 multiview gate live-mirror launch size control: live, bytes off the raw copy=%d -> %s\n",
                rawWrong(got), rawWrong(got) > 0 ? "FAIL as it must" : "CHECK");
    // Each condition that leaves a copy alone, live: nothing drawn, the copy as given, its reason said. Control: the
    // whole copy above, every condition met, drawn.
    struct Alone {
        const char* name;
        const char* reason;
        bool ok = false;
    };
    std::vector<Alone> alone;
    auto leftAlone = [&](const char* name, const char* reason, const std::function<void()>& rec,
                         const std::function<bool()>& asGiven) {
        const uint64_t d0 = mv::live_mirror_draws();
        const bool liveNow = frames(0.75, 0.5, rec);
        const bool none = mv::live_mirror_draws() == d0;
        const bool given = asGiven();
        const bool said = log_count(reason) > 0;
        const bool ok = liveNow && none && given && said;
        std::printf("d3d12 multiview gate live-mirror left alone (%s): live=%d, drawn=%d, as given=%d, said=%d -> %s\n",
                    name, liveNow ? 1 : 0, none ? 0 : 1, given ? 1 : 0, said ? 1 : 0, ok ? "PASS" : "CHECK");
        check(ok, (std::string("live mirror: left alone: ") + name).c_str());
        alone.push_back({name, reason, ok});
    };
    // (a part: the left half)
    const D3D12_BOX half{0, 0, 0, kEye, H, 1};
    leftAlone(
        "a part of the source", "a copy left as it is: a part of the source",
        [&] { record(intoTarget, &half, true, 77); },
        [&] {
            const std::vector<uint8_t> px = readTarget(target.Get());
            int n = px.size() == src.size() ? 0 : 1;
            for (UINT y = 0; y < H && !n; ++y)
                n += std::memcmp(&px[size_t(y) * W * 4], &src[size_t(y) * W * 4], kEye * 4) ? 1 : 0;
            return n == 0;
        });
    // (a larger destination)
    ComPtr<ID3D12Resource> wide =
        mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UNORM, 2 * W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION intoWide{wide.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    leftAlone(
        "another size", "a copy left as it is: its destination isn't the source's size",
        [&] { record(intoWide, &whole, true, 77); },
        [&] {
            const std::vector<uint8_t> px = readTarget(wide.Get());
            int n = px.size() == size_t(2) * src.size() ? 0 : 1;
            for (UINT y = 0; y < H && !n; ++y)
                n += std::memcmp(&px[size_t(y) * 2 * W * 4], &src[size_t(y) * W * 4], W * 4) ? 1 : 0;
            return n == 0;
        });
    // (a readback: a buffer footprint)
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
    D3D12_TEXTURE_COPY_LOCATION intoBuffer{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    intoBuffer.PlacedFootprint = fp;
    leftAlone(
        "a readback buffer", "a copy left as it is: a side is a buffer footprint",
        [&] { record(intoBuffer, &whole, true, 77); },
        [&] {
            uint8_t* m = nullptr;
            if (!rb || FAILED(rb->Map(0, nullptr, reinterpret_cast<void**>(&m)))) return false;
            int n = 0;
            for (UINT y = 0; y < H; ++y)
                n += std::memcmp(m + fp.Offset + size_t(y) * fp.Footprint.RowPitch, &src[size_t(y) * W * 4], W * 4) ? 1
                                                                                                                    : 0;
            rb->Unmap(0, nullptr);
            return n == 0;
        });
    // (no heap with our tail set on the list)
    leftAlone(
        "no heap with our tail", "a copy left as it is: no shader-visible heap with a tail of ours",
        [&] { record(intoTarget, &whole, false, 77); }, [&] { return rawWrong(readTarget(target.Get())) == 0; });
    // (a format our pass doesn't view: UINT)
    ComPtr<ID3D12Resource> uimage =
                               mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UINT, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST),
                           utarget =
                               mirror_tex(r, DXGI_FORMAT_R8G8B8A8_UINT, W, H, notRoom, D3D12_RESOURCE_STATE_COPY_DEST);
    if (uimage) mirror_upload(r, uimage.Get(), src, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const int uKey = 1;
    ID3D12Resource* const uchain = uimage.Get();
    mv::swapchain_images(&uKey, &uchain, 1);
    D3D12_TEXTURE_COPY_LOCATION intoU{utarget.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    leftAlone(
        "a format it can't view", "a copy left as it is: a format our pass can't view",
        [&] { record(intoU, &whole, true, 77, uimage.Get()); },
        [&] { return rawWrong(readTarget(utarget.Get())) == 0; });
    mv::swapchain_gone(&uKey);
    // (the destination a swapchain image itself; last: the target is one from here)
    const int tKey = 2;
    ID3D12Resource* const tchain = target.Get();
    mv::swapchain_images(&tKey, &tchain, 1);
    leftAlone(
        "into a swapchain image", "a copy left as it is: its destination is a swapchain image",
        [&] { record(intoTarget, &whole, true, 77); }, [&] { return rawWrong(readTarget(target.Get())) == 0; });
    mv::swapchain_gone(&tKey);
    std::printf(
        "d3d12 multiview gate live-mirror left alone control: the whole copy, every condition met, drawn=%llu -> %s\n",
        static_cast<unsigned long long>(drawn), drawn > 0 ? "FAIL as it must" : "CHECK");
    bool aloneOk = true;
    for (const Alone& a : alone) aloneOk = aloneOk && a.ok;
    if (!sok || stateWrong || !aloneOk || offWrong || fullWrong) log_print("d3d12 multiview: live mirror fix", logAt);
    errors("live mirror left alone");
    mv::swapchain_gone(&chainKey);
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

}  // namespace mv12test
