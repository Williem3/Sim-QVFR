// The shaders and readback helpers the WARP gates share, and the pure checks of validation, video memory, doubling and
// masks.
#include "multiview/warp_shared_logic.h"
#include "multiview/logic_pure.h"

namespace mv12test {

// ---- end to end on WARP ----

constexpr char kInstanceOnlyVs[] = R"(
float4 main(float2 p : POSITION, uint id : SV_InstanceID) : SV_Position { return float4(p.x + id, p.y, 0.5, 1.0); })";

// The stereo classifier reads the container's signature parts (it runs on the game's threads at every pipeline: no
// compiler there), DXIL (ISG1/OSG1) and DXBC (ISGN/OSGN, from d3dcompiler_47 when Windows has it).
// Live eyes' constants: a cbuffer's declared rows (the bound of our copy where its buffer wasn't seen made) read on a
// worker as the pipeline is made, the render thread's first call finding them ready (its disassembly cost 1.4 ms median,
// 34 ms at most a shader on ACE's). Control: the worker off, the read on the render thread as before.
void live_declared_checks() {
    std::string err;
    const auto ps = dxil::compile_hlsl(R"(
cbuffer Game : register(b1, space2) { float4 a; float4 b; float4 c; float d; };
float4 main(float4 pos : SV_Position) : SV_Target { return a + b + c + d; }
)",
                                       {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
    uint64_t onWorker = 0, onRender = 0, ctlWorker = 0, ctlRender = 0;
    const uint32_t rows = mv::live_declared_for_tests(false, ps, 2, 1, onWorker, onRender);
    const uint32_t ctlRows = mv::live_declared_for_tests(true, ps, 2, 1, ctlWorker, ctlRender);
    const bool ok = !ps.empty() && rows == 4 && onWorker == 1 && onRender == 0;
    std::printf(
        "d3d12 multiview gate live declared rows: cbuffer b1 space2 %u row(s), disassemblies on the worker %llu, on "
        "the render thread %llu -> %s\n",
        rows, static_cast<unsigned long long>(onWorker), static_cast<unsigned long long>(onRender),
        ok ? "PASS" : "CHECK (see the numbers)");
    std::printf("     log: %s\n", log_last("as its pipeline was made").c_str());
    std::printf(
        "d3d12 multiview gate live declared rows control: the worker off, %u row(s), on the render thread %llu -> %s\n",
        ctlRows, static_cast<unsigned long long>(ctlRender),
        ctlRender == 1 && ctlRows == 4 ? "FAIL as it must" : "CHECK (not read on the render thread)");
    check(ok && ctlRender == 1, "live eyes: a cbuffer's declared rows read on the worker as its pipeline is made");
}

void signature_checks() {
    std::string err;
    const std::vector<std::wstring> vs60{L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"};
    const auto stereo = dxil::compile_hlsl(kStereoVs, vs60, &err);
    const auto oneView = dxil::compile_hlsl(kOneViewVs, vs60, &err);
    const auto instanceOnly = dxil::compile_hlsl(kInstanceOnlyVs, vs60, &err);
    const auto pixel = dxil::compile_hlsl(kPixel, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
    auto is = [](const std::vector<uint8_t>& c) { return mv::stereo_signature(c.data(), c.size()); };
    const bool dxilOk = !stereo.empty() && is(stereo) && !is(oneView) && !is(instanceOnly) && !is(pixel);
    check(dxilOk, "signature: DXIL stereo VS yes; one-view VS, instance-only VS, pixel shader no");
    // Damaged containers answer no (bounds-checked): cut short, a part offset past the end, its signature part renamed.
    std::vector<uint8_t> cut(stereo.begin(), stereo.begin() + static_cast<ptrdiff_t>(stereo.size() / 3));
    std::vector<uint8_t> wild = stereo, renamed = stereo;
    if (wild.size() > 36) std::memset(wild.data() + 32, 0xff, 4);
    for (size_t i = 0; i + 4 <= renamed.size(); ++i)
        if (std::memcmp(renamed.data() + i, "ISG1", 4) == 0) std::memcpy(renamed.data() + i, "XSG1", 4);
    const bool damaged = !is(cut) && !is(wild) && !is(renamed) && !mv::stereo_signature(nullptr, 100);
    check(damaged, "signature: a cut, out-of-bounds or renamed container answers no");

    // DXBC (SM5) signatures, through d3dcompiler_47 when Windows has it.
    bool dxbcOk = true;
    const char* dxbcNote = "d3dcompiler_47 not found: skipped";
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT,
                                       ID3DBlob**, ID3DBlob**);
    if (HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        const auto compile = reinterpret_cast<CompileFn>(GetProcAddress(m, "D3DCompile"));
        auto dxbc = [&](const char* src) {
            ComPtr<ID3DBlob> code, errors;
            if (!compile || FAILED(compile(src, std::strlen(src), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0,
                                           &code, &errors)))
                return std::vector<uint8_t>{};
            const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
            return std::vector<uint8_t>(b, b + code->GetBufferSize());
        };
        const auto s5 = dxbc(kStereoVs), o5 = dxbc(kOneViewVs);
        dxbcOk = !s5.empty() && !o5.empty() && is(s5) && !is(o5);
        dxbcNote = "DXBC stereo VS yes, one-view VS no";
    }
    check(dxbcOk, (std::string("signature: ") + dxbcNote).c_str());
    std::printf("d3d12 multiview gate F1a signature: dxil=%d damaged_no=%d dxbc=%d -> %s\n", dxilOk ? 1 : 0,
                damaged ? 1 : 0, dxbcOk ? 1 : 0, dxilOk && damaged && dxbcOk ? "PASS" : "CHECK (see the FAIL lines)");
    // Control: the old reading (the names anywhere in the container) also says yes for a container whose signature
    // part was renamed: the classifier must not.
    auto anywhere = [](const std::vector<uint8_t>& c, const char* name) {
        const size_t n = std::strlen(name) + 1;
        for (size_t i = 0; i + n <= c.size(); ++i)
            if (std::memcmp(c.data() + i, name, n) == 0) return true;
        return false;
    };
    const bool oldSays = anywhere(renamed, "SV_InstanceID") && anywhere(renamed, "SV_ViewportArrayIndex");
    std::printf(
        "d3d12 multiview gate F1a signature control: the names searched anywhere in a renamed container: %s -> %s\n",
        oldSays ? "stereo" : "not stereo", oldSays ? "FAIL as it must" : "CHECK (the control didn't fail)");
}

// The slice's pixels (kAtlasW x kEye RGBA32F).
std::vector<float> read_slice(Run& r, ID3D12Resource* t, UINT slice,
                              D3D12_RESOURCE_STATES state) {
    const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    const UINT pitch = kAtlasW * 16;  // (2048: 256-aligned)
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 pitch * kEye,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> back;
    r.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&back));
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    r.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, kAtlasW, kEye, 1, pitch};
    D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = slice;
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    r.list->ResourceBarrier(1, &b);
    r.list->Close();
    ID3D12CommandList* lists[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, lists);
    r.wait();
    std::vector<float> px(kAtlasW * kEye * 4);
    void* p = nullptr;
    back->Map(0, nullptr, &p);
    for (UINT y = 0; y < kEye; ++y)
        std::memcpy(&px[y * kAtlasW * 4], static_cast<uint8_t*>(p) + y * pitch, kAtlasW * 16);
    back->Unmap(0, nullptr);
    return px;
}

// Subresource 0 of `t` (in `state`, put back) read back row by row, `bpp` bytes a texel; w, h its size.
std::vector<uint8_t> read_sub0(Run& r, ID3D12Resource* t, D3D12_RESOURCE_STATES state, UINT bpp, UINT& w, UINT& h) {
    const D3D12_RESOURCE_DESC d = t->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    r.device->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> back;
    r.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&back));
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {t, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    r.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    r.list->ResourceBarrier(1, &b);
    r.list->Close();
    ID3D12CommandList* lists[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, lists);
    r.wait();
    w = static_cast<UINT>(d.Width), h = d.Height;
    std::vector<uint8_t> out(size_t(w) * h * bpp);
    void* m = nullptr;
    back->Map(0, nullptr, &m);
    for (UINT y = 0; y < h; ++y)
        std::memcpy(&out[size_t(y) * w * bpp], static_cast<uint8_t*>(m) + fp.Offset + size_t(y) * fp.Footprint.RowPitch,
                    size_t(w) * bpp);
    back->Unmap(0, nullptr);
    return out;
}
// A w x h texture of `f` (no flags) holding `fill(x, y, texel)`, left in COPY_DEST.
ComPtr<ID3D12Resource> make_filled(Run& r, DXGI_FORMAT f, UINT w, UINT h, UINT bpp,
                                   const std::function<void(UINT, UINT, uint8_t*)>& fill) {
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 w,
                                 h,
                                 1,
                                 1,
                                 f,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> t, u;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&t));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    r.device->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&u));
    void* m = nullptr;
    u->Map(0, nullptr, &m);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            fill(x, y, static_cast<uint8_t*>(m) + fp.Offset + size_t(y) * fp.Footprint.RowPitch + size_t(x) * bpp);
    u->Unmap(0, nullptr);
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{t.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{u.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    r.list->Close();
    ID3D12CommandList* lists[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, lists);
    r.wait();
    return t;
}

// Slice 1 against the projection: each focus view's pixels covered where the eye's square (clip -0.5..0 both ways)
// falls in its box, the colour its eye's pixel (as the eye pass would see it), cleared elsewhere. `w` x `h`: the texture
// read (the atlas's slice 1, or a focus texture of the focus views' own size).
int wrong_focus_in(const std::vector<float>& px, UINT w, UINT h, const mv::Geometry& g) {
    int wrong = 0;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const float* c = &px[(size_t(y) * w + x) * 4];
            const int e = x < g.focusW ? 0 : x < 2 * g.focusW ? 1 : -1;
            bool in = false;
            double ex = 0, ey = 0;
            if (e >= 0 && y < g.focusH) {
                const double fx = (x - e * g.focusW + 0.5) / g.focusW * 2 - 1,
                             fy = 1 - (y + 0.5) / g.focusH * 2;                                   // focus NDC
                const double nx = g.centre[e][0] + g.box * fx, ny = g.centre[e][1] + g.box * fy;  // eye NDC
                in = nx > -0.5 && nx < 0 && ny > -0.5 && ny < 0;
                ex = e * kEye + (nx + 1) * kEye / 2;
                ey = (1 - ny) * kEye / 2;
            }
            const bool ok = in ? close_to(c[0], ex, 1e-2) && close_to(c[1], ey, 1e-2) : c[0] == -1.0f;
            wrong += ok ? 0 : 1;
        }
    return wrong;
}
int wrong_focus_pixels(const std::vector<float>& px, const mv::Geometry& g) {
    return wrong_focus_in(px, kAtlasW, kEye, g);
}

// Safe validation's checks (d3d12_multiview_logic.h): run 7's hand-back into a room texture of ACE's size, with the
// slice-1 index right and as a whole mip chain with the mips taken as 1 would make it.
void validate_logic_checks() {
    D3D12_RESOURCE_DESC room{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                             0,
                             4152,
                             1667,
                             2,
                             1,
                             DXGI_FORMAT_R11G11B10_FLOAT,
                             {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC ours = room;
    ours.Width = 1312;
    ours.Height = 916;
    ours.DepthOrArraySize = 1;
    ours.Flags = D3D12_RESOURCE_FLAG_NONE;
    const D3D12_BOX box{0, 0, 0, 1312, 916, 1};
    const bool oneMip = !mv::copy_fault(room, mv::subresource(0, 1, 0, 1, 2), 1312, 0, 0, ours, 0, &box);
    D3D12_RESOURCE_DESC chain = room;
    chain.MipLevels = 0;
    const uint32_t mips = mv::mip_count(chain);
    const bool chainRight = !mv::copy_fault(chain, mv::subresource(0, 1, 0, mips, 2), 1312, 0, 0, ours, 0, &box);
    const char* chainOld = mv::copy_fault(chain, 1, 1312, 0, 0, ours, 0, &box);
    // Views: slice 1 of two; past it; a UAV of a texture without UAV access; a mip past the chain.
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = room.Format;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Texture2DArray = {0, 1, 1, 1, 0, 0.0f};
    const bool srvRight = !mv::srv_fault(&room, &sv, false);
    sv.Texture2DArray.FirstArraySlice = 2;
    const bool srvPast = mv::srv_fault(&room, &sv, false) != nullptr;
    sv.Texture2DArray = {1, 1, 1, 1, 0, 0.0f};
    const bool srvMip = mv::srv_fault(&room, &sv, false) != nullptr;  // (one mip only)
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = room.Format;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uv.Texture2DArray = {0, 1, 1, 0};
    const bool uavRight = !mv::uav_fault(&room, &uv, false);
    const bool uavNoFlag = mv::uav_fault(&ours, nullptr, false) != nullptr;
    // A probe footprint one row short of its buffer; a resolve of different sizes; a transition past the texture.
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER,
                               0,
                               2624u * 4 * 916,
                               1,
                               1,
                               1,
                               DXGI_FORMAT_UNKNOWN,
                               {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{0, {DXGI_FORMAT_R11G11B10_FLOAT, 2624, 916, 1, 2624 * 4 + 256}};
    const D3D12_BOX pbox{0, 0, 0, 2624, 916, 1};
    const bool footShort = mv::footprint_fault(buffer, fp, 0, 0, room, 1, &pbox) != nullptr;
    buffer.Width = static_cast<UINT64>(fp.Footprint.RowPitch) * 916;
    const bool footRight = !mv::footprint_fault(buffer, fp, 0, 0, room, 1, &pbox);
    D3D12_RESOURCE_DESC ms = room;
    ms.SampleDesc.Count = 4;
    const bool resolveRight = !mv::resolve_fault(room, 1, ms, 1, room.Format);
    const bool resolveSize = mv::resolve_fault(ours, 0, ms, 1, room.Format) != nullptr;
    const bool barrierPast = mv::barrier_fault(room, 2) != nullptr && !mv::barrier_fault(room, 1);
    // Launch 4: the probe's box (2076x724 of fmt 31) into a buffer GetCopyableFootprints sized (its last row unpadded);
    // ACE's Texture2DMS view of a single-sample room; a stale record (an 8-mip MSAA texture here before) refitted.
    D3D12_RESOURCE_DESC room4 = room;
    room4.Width = 2076;
    room4.Height = 833;
    room4.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
    D3D12_RESOURCE_DESC buf4 = buffer;
    buf4.Width = 6116208;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp4{0, {DXGI_FORMAT_R8G8B8A8_SNORM, 2076, 724, 1, 8448}};
    const D3D12_BOX box4{0, 0, 0, 2076, 724, 1};
    const bool foot4 = !mv::footprint_fault(buf4, fp4, 0, 0, room4, 1, &box4);
    const bool foot4Old =
        fp4.Offset + static_cast<uint64_t>(fp4.Footprint.RowPitch) * fp4.Footprint.Height > buf4.Width;
    room4.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    D3D12_SHADER_RESOURCE_VIEW_DESC aceMs{};
    aceMs.Format = room4.Format;
    aceMs.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    const bool msKept = mv::slice_srv(aceMs) && !mv::srv_fault(&room4, &aceMs, false);
    D3D12_SHADER_RESOURCE_VIEW_DESC stale{};
    stale.Format = room4.Format;
    stale.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    stale.Texture2D = {3, 1, 0, 0.0f};
    D3D12_SHADER_RESOURCE_VIEW_DESC staleSliced = stale, fit{};
    const char* staleAsIs = mv::slice_srv(staleSliced) ? mv::srv_fault(&room4, &staleSliced, false) : "not sliced";
    const bool refit = !mv::view_record_current(2076, 833, room4.Format, 8, 4, room4) &&
                       mv::view_record_current(2076, 833, room4.Format, 1, 1, room4) &&
                       mv::room_slice_srv_from_live(room4, false, &stale, false, fit) &&
                       fit.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && fit.Format == room4.Format &&
                       fit.Texture2DArray.FirstArraySlice == 1 && fit.Texture2DArray.ArraySize == 1 &&
                       fit.Texture2DArray.MostDetailedMip == 0 && fit.Texture2DArray.MipLevels == 1 &&
                       !mv::srv_fault(&room4, &fit, false);
    D3D12_RESOURCE_DESC room4ms = room4;
    room4ms.SampleDesc.Count = 4;
    D3D12_SHADER_RESOURCE_VIEW_DESC fitMs{};
    const bool refitMs = mv::room_slice_srv_from_live(room4ms, false, &stale, false, fitMs) &&
                         fitMs.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY &&
                         fitMs.Texture2DMSArray.FirstArraySlice == 1 && !mv::srv_fault(&room4ms, &fitMs, false);
    const bool launch4 = foot4 && msKept && refit && refitMs;
    std::printf(
        "d3d12 multiview gate F1b launch 4 views: probe_footprint=%d ace_ms_view=%d stale_refit=%d stale_refit_ms=%d "
        "-> "
        "%s\n",
        foot4, msKept, refit, refitMs, launch4 ? "PASS" : "CHECK (see the FAIL lines)");
    check(launch4, "validate: launch 4's probe footprint, ACE's MS view, a stale record refitted from the live desc");
    std::printf(
        "d3d12 multiview gate F1b launch 4 views control: the old footprint bound %s; the stale view as recorded %s "
        "(%s)\n",
        foot4Old ? "refuses (FAIL as it must)" : "passes (CHECK)", staleAsIs ? "FAIL as it must" : "CHECK (passed)",
        staleAsIs ? staleAsIs : "-");
    check(foot4Old && staleAsIs, "validate: control, the old bound and the stale view as recorded both refused");
    const bool ok = oneMip && chainRight && mips == 13 && srvRight && srvPast && srvMip && uavRight && uavNoFlag &&
                    footShort && footRight && resolveRight && resolveSize && barrierPast;
    std::printf(
        "d3d12 multiview gate F1b validate logic: one_mip=%d chain_mips=%u chain_right=%d srv=%d/%d/%d uav=%d/%d "
        "footprint=%d/%d resolve=%d/%d barrier=%d -> %s\n",
        oneMip, mips, chainRight, srvRight, srvPast, srvMip, uavRight, uavNoFlag, footShort, footRight, resolveRight,
        resolveSize, barrierPast, ok ? "PASS" : "CHECK (see the FAIL lines)");
    check(ok, "validate: copies, views, footprints, resolves and transitions checked against the desc");
    std::printf("d3d12 multiview gate F1b validate logic control: a whole chain at index 1 -> %s (%s)\n",
                chainOld ? "FAIL as it must" : "CHECK (passed)", chainOld ? chainOld : "-");
    check(chainOld != nullptr, "validate: control, a whole mip chain's slice 1 at index 1 is past mip 1");
}

// The video memory guard's decisions: something of ours made while usage plus it stays under guard x budget; a frame
// past it (or the OS's budget under the usage) fails safe; 0 is off; a budget not known allows.
void vram_logic_checks() {
    constexpr uint64_t kMB = 1ull << 20, kBudget = 12000 * kMB;
    check(mv::vram_guard_bytes(kBudget, 85) == 10200 * kMB && mv::vram_guard_bytes(UINT64_MAX, 100) == UINT64_MAX,
          "vram gate guard: budget=12000MB guard=85% -> 10200MB, no overflow at the top -> PASS");
    check(mv::vram_allows(9000 * kMB, kBudget, 1000 * kMB, 85) && mv::vram_allows(9200 * kMB, kBudget, 1000 * kMB, 85),
          "vram gate allow: usage=9000/9200MB extra=1000MB guard=10200MB -> made");
    check(!mv::vram_allows(9201 * kMB, kBudget, 1000 * kMB, 85),
          "vram gate refuse: usage=9201MB extra=1000MB guard=10200MB -> made as asked (control: one MB more refuses)");
    check(mv::vram_allows(11999 * kMB, kBudget, 1000 * kMB, 0) && mv::vram_allows(11999 * kMB, 0, 1000 * kMB, 85),
          "vram gate off: guard=0, or a budget not known -> made");
    check(!mv::vram_over(10200 * kMB, kBudget, 85, false) && mv::vram_over(10201 * kMB, kBudget, 85, false),
          "vram gate frame: usage=10200MB stays, 10201MB fails safe (guard 10200MB)");
    check(mv::vram_over(100 * kMB, kBudget, 85, true) && !mv::vram_over(11999 * kMB, kBudget, 0, true),
          "vram gate frame: the OS's budget under the usage fails safe; guard 0 never does");
    // The guard over time (VramGuard), on traces like f1d12's race: 90 fps frames, ACE at 95-99% of a budget that dips
    // for a frame; then over the budget itself (shed: nothing paused); a restore after 10 s under the lower mark;
    // flapping.
    {
        mv::VramGuard g;
        g.percent = 95;
        const uint64_t budget = 11885 * kMB;
        int sheds = 0, restores = 0;
        double t = 0, restoredAt = -1;
        auto run = [&](double ms, uint64_t usage, uint64_t b, bool os = false) {
            for (const double end = t + ms; t < end; t += 11) {
                const mv::VramGuard::Step st = g.step(t, usage, b, os);
                if (st == mv::VramGuard::kShed) ++sheds;
                if (st == mv::VramGuard::kRestore) ++restores, restoredAt = t;
            }
        };
        for (int s2 = 0; s2 < 60;
             ++s2) {  // a minute at 95-99% of the budget, a one-frame dip under the usage each 10 s
            run(989, (11290 + 40 * (s2 % 5)) * kMB, budget);
            run(11, 11316 * kMB, s2 % 10 == 0 ? 11300 * kMB : budget);
        }
        const bool stayedOn = sheds == 0 && !g.shedding;
        const bool oldLatch = mv::vram_over(11316 * kMB, 11843 * kMB, 95, false);
        run(400, 11900 * kMB, budget);  // over the budget for 0.4 s: nothing yet
        const bool notYet = sheds == 0;
        run(200, 11900 * kMB, budget);  // ... 0.6 s: shedding
        const bool shed = sheds == 1 && g.shedding;
        run(5000, 11600 * kMB, budget);  // 97.6%: under the budget, not under its lower mark (97%): still shedding
        const bool between = restores == 0;
        const double underStart = t;
        run(10500, 11300 * kMB, budget);  // 95%: restored after 10 s
        const bool restored = restores == 1 && !g.shedding;
        const double restoreAfter = restoredAt - underStart;
        // flapping: two more sheds within the minute: the third holds 30 s more
        run(600, 11900 * kMB, budget);
        run(10100, 11300 * kMB, budget);
        run(600, 11900 * kMB, budget);
        const bool flapping = sheds == 3 && g.flapping;
        run(10100, 11300 * kMB, budget);
        const bool held = g.shedding;
        run(30000, 11300 * kMB, budget);
        const bool afterHold = !g.shedding;
        const bool ok = stayedOn && notYet && shed && between && restored && restoreAfter >= 10000 &&
                        restoreAfter < 10100 && flapping && held && afterHold;
        std::printf(
            "d3d12 multiview gate vram guard: a minute at 95-99%% stayed_on=%d over_budget_0.4s_on=%d "
            "shedding_at_0.5s=%d between_marks_shedding=%d restored=%d (after %.0f ms under 97%%) flapping_held=%d/%d "
            "then_restored=%d -> %s\n",
            stayedOn, notYet, shed, between, restored, restoreAfter, flapping, held, afterHold, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate vram guard control: the old latch on the one-frame dip: over=%d (off for the "
            "session) -> %s\n",
            oldLatch, oldLatch ? "FAIL as it must" : "CHECK");
        check(ok && oldLatch,
              "vram guard: a minute at 95-99% of the budget stays on; over the budget 0.5 s sheds; "
              "under 97% for 10 s restores; a third shed in a minute holds 30 s");
        // Our count less bytes it never counted (made with the guard off): never below 0. Control: the plain
        // subtraction wraps (the log's 17592186044218 MB).
        const uint64_t clamped = mv::vram_less(0, 300 * kMB), wrapped = uint64_t{0} - 300 * kMB;
        std::printf("d3d12 multiview gate vram count: 0 less 300 MB = %llu MB, 1000 less 300 = %llu MB -> %s\n",
                    static_cast<unsigned long long>(clamped >> 20),
                    static_cast<unsigned long long>(mv::vram_less(1000 * kMB, 300 * kMB) >> 20),
                    clamped == 0 && mv::vram_less(1000 * kMB, 300 * kMB) == 700 * kMB ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate vram count control: the plain subtraction, %llu MB -> %s\n",
                    static_cast<unsigned long long>(wrapped >> 20), wrapped > clamped ? "FAIL as it must" : "CHECK");
        check(clamped == 0, "vram guard: a count of ours never wraps below 0");
    }
    // Our textures counted while they live (vram_alive): the final pass's, a veil, the focus image's copy and the focus
    // image (VramWhat 8, 1, 4, 5) booked, then out of the count once D3D12 destroys them. Control: one booked as before
    // (as made only) stays counted after it is gone.
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "vram count: a WARP device");
        return;
    }
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 256,
                                 256,
                                 1,
                                 1,
                                 DXGI_FORMAT_R8G8B8A8_UNORM,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_NONE};
    const uint64_t bytes = dev->GetResourceAllocationInfo(0, 1, &td).SizeInBytes;
    const auto lifetime = [&](uint32_t what, bool tracked, uint64_t& whileAlive) {
        const uint64_t before = mv::vram_counted_for_tests(what);
        ComPtr<ID3D12Resource> t;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                     IID_PPV_ARGS(&t));
        mv::vram_book_for_tests(t.Get(), what, bytes, tracked);
        whileAlive = mv::vram_counted_for_tests(what) - before;
        t.Reset();
        return mv::vram_counted_for_tests(what) - before;
    };
    bool fell = bytes > 0;
    for (const uint32_t what : {8u, 1u, 4u, 5u}) {
        uint64_t alive = 0;
        const uint64_t after = lifetime(what, true, alive);
        std::printf("  (vram count: kind %u: +%llu bytes while alive, +%llu after it is gone)\n", what,
                    static_cast<unsigned long long>(alive), static_cast<unsigned long long>(after));
        fell = fell && alive == bytes && after == 0;
    }
    uint64_t aliveOld = 0;
    const uint64_t afterOld = lifetime(8u, false, aliveOld);
    std::printf("d3d12 multiview gate vram count alive: 4 kinds, %llu bytes each counted while alive, 0 after -> %s\n",
                static_cast<unsigned long long>(bytes), fell ? "PASS" : "CHECK (a count didn't fall on release)");
    std::printf("d3d12 multiview gate vram count alive control: counted as made, +%llu bytes after it is gone -> %s\n",
                static_cast<unsigned long long>(afterOld), afterOld == bytes ? "FAIL as it must" : "CHECK");
    check(fell && afterOld == bytes, "vram count: our textures counted while they live, out of the count on release");
}

// Instance doubling's pure parts: the twin layout's step rates, a command signature's layout, the bytes copied, which
// draws are doubled.
void doubling_logic_checks() {
    D3D12_INPUT_ELEMENT_DESC el[4] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"A", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
        {"B", 0, DXGI_FORMAT_R32G32_FLOAT, 2, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 2},
        {"C", 0, DXGI_FORMAT_R32G32_FLOAT, 3, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    const uint8_t vs[4] = {1, 2, 3, 4};
    d.VS = {vs, sizeof(vs)};
    d.InputLayout = {el, 4};
    const std::vector<uint8_t> stream = mv::stream_of_desc(d);
    mv::StreamCopy c;
    uint32_t doubled = 0;
    std::string why;
    const bool copied = mv::copy_stream(stream.data(), stream.size(), c);
    const bool made = copied && mv::double_instance_steps(c, doubled, why);
    D3D12_INPUT_LAYOUT_DESC l{};
    if (made) std::memcpy(&l, c.bytes.data() + c.layoutAt, sizeof(l));
    const bool steps =
        made && doubled == 2 && l.NumElements == 4 && l.pInputElementDescs[0].InstanceDataStepRate == 0 &&
        l.pInputElementDescs[1].InstanceDataStepRate == 2 && l.pInputElementDescs[2].InstanceDataStepRate == 4 &&
        l.pInputElementDescs[3].InstanceDataStepRate == 0 && el[1].InstanceDataStepRate == 1 &&
        std::strcmp(l.pInputElementDescs[2].SemanticName, "B") == 0;
    check(steps,
          "doubling: per-instance step rates 1, 2 -> 2, 4; rate 0 and per-vertex as given; the game's desc untouched");
    el[1].InstanceDataStepRate = 0x80000001u;
    mv::StreamCopy big;
    const std::vector<uint8_t> bigStream = mv::stream_of_desc(d);
    const bool bigRefused = mv::copy_stream(bigStream.data(), bigStream.size(), big) &&
                            !mv::double_instance_steps(big, doubled, why) && !why.empty();
    check(bigRefused, ("doubling: a step rate past UINT_MAX/2 refuses the twin: " + why).c_str());

    D3D12_INDIRECT_ARGUMENT_DESC a[4] = {};
    a[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    a[0].Constant = {2, 1, 3};
    a[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
    a[1].ConstantBufferView.RootParameterIndex = 4;
    a[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
    a[2].VertexBuffer.Slot = 3;
    a[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    const mv::IndirectLayout li = mv::indirect_layout({64, 4, a, 0});  // 12 + 8 + 16, then 20
    const mv::IndirectLayout ld = mv::indirect_layout({16, 1, a + 3, 0});
    D3D12_INDIRECT_ARGUMENT_DESC dispatch{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
    const mv::IndirectLayout lx = mv::indirect_layout({12, 1, &dispatch, 0});
    D3D12_INDIRECT_ARGUMENT_DESC plain{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
    const mv::IndirectLayout lp = mv::indirect_layout({16, 1, &plain, 0});
    const bool layouts = li.kind == 2 && li.instanceOffset == 40 && li.commandBytes == 56 && li.before == 3 &&
                         ld.kind == 3 &&  // (DRAW_INDEXED's 20 bytes past a stride of 16)
                         lx.kind == 3 && lp.kind == 1 && lp.instanceOffset == 4 && lp.commandBytes == 16 &&
                         mv::indirect_bytes(li, 3) == 2 * 64 + 56 && mv::indirect_bytes(li, 3, 2 * 64 + 55) == 0 &&
                         mv::indirect_bytes(lx, 3) == 0 && mv::indirect_bytes(lp, 0) == 0;
    check(layouts,
          "doubling: signature layouts (constants + CBV + VBV before DRAW_INDEXED: InstanceCount at +40 of 56 B; a "
          "stride too short, a dispatch: left alone) and the bytes a copy reads");
    // What each signature's commands set (reset after the ExecuteIndirect): constants 1-3 of parameter 2, a CBV at 4,
    // vertex buffer slot 3; nothing for a plain draw; a dispatch's are compute's; an incrementing constant not all known.
    D3D12_INDIRECT_ARGUMENT_DESC inc[2] = {};
    inc[0].Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH + 1);
    inc[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    const mv::IndirectLayout lc = mv::indirect_layout({20, 2, inc, 0});
    const bool sets = li.setN == 3 && li.sets[0].what == mv::kSetConsts && li.sets[0].index == 2 &&
                      li.sets[0].first == 1 && li.sets[0].n == 3 && li.sets[1].what == mv::kSetCbv &&
                      li.sets[1].index == 4 && li.sets[2].what == mv::kSetVb && li.sets[2].index == 3 && !li.setsCut &&
                      !li.compute && lp.setN == 0 && !lp.setsCut && lx.compute && lc.setsCut;
    std::printf(
        "d3d12 multiview gate focus-group ei sets logic: sets=%u (consts %u:%u+%u, cbv %u, vb %u) plain=%u "
        "dispatch_compute=%d incrementing_cut=%d -> %s\n",
        li.setN, li.sets[0].index, li.sets[0].first, li.sets[0].n, li.sets[1].index, li.sets[2].index, lp.setN,
        lx.compute, lc.setsCut, sets ? "PASS" : "CHECK (see the numbers)");
    std::printf(
        "d3d12 multiview gate focus-group ei sets logic control: the plain draw's signature resets %u "
        "binding(s), the state one's %u -> %s\n",
        lp.setN, li.setN, lp.setN != li.setN ? "FAIL as it must" : "CHECK (they matched)");
    check(sets, "focus groups: what a signature's commands set, as ExecuteIndirect leaves it reset");
    const bool verdicts = mv::double_verdict(true, true, 2) == mv::DoubleVerdict::kDouble &&
                          mv::double_verdict(false, true, 2) == mv::DoubleVerdict::kTargetsNotRooms &&
                          mv::double_verdict(true, false, 2) == mv::DoubleVerdict::kSwitchOff &&
                          mv::double_verdict(true, true, 0x80000000u) == mv::DoubleVerdict::kTooManyInstances &&
                          !mv::Options{}.roomsExtra;
    check(verdicts,
          "doubling: doubled only into rooms with the second draw on; rooms for render targets and depth only "
          "by default");
    // All or none: on after 3 clean frames, off at a blocker or a pending twin, on again after 3, off for the session
    // when a refused twin is drawn (never on again).
    mv::DoublingMode m;
    m.frames = 3;
    using St = mv::DoublingMode::Step;
    bool modeOk = m.step(0, 0, false) == St::kSame && m.step(0, 0, false) == St::kSame &&
                  m.step(0, 0, false) == St::kOn && m.on && m.step(1, 0, false) == St::kOff && !m.on &&
                  m.step(0, 2, false) == St::kSame && m.step(0, 0, false) == St::kSame &&
                  m.step(0, 0, false) == St::kSame && m.step(0, 0, false) == St::kOn &&
                  m.step(0, 0, true) == St::kSessionOff && !m.on;
    for (int i = 0; i < 10; ++i) modeOk = modeOk && m.step(0, 0, false) == St::kSame && !m.on;
    check(modeOk,
          "all or none: on after the clean frames, off with a blocker or a pending twin, off for good after a "
          "refused twin drawn");
    std::printf(
        "d3d12 multiview gate F1 doubling logic: steps=%d big_refused=%d layouts=%d verdicts=%d mode=%d -> %s\n", steps,
        bigRefused, layouts, verdicts, modeOk,
        steps && bigRefused && layouts && verdicts && modeOk ? "PASS" : "CHECK (see the FAIL lines)");
    // Control: the game's layout as given (no doubling) fetches element Start + id for the twin's id' = 2 x id + focus:
    // the right eye's focus copy reads element Start + 3, not Start + 1.
    const uint32_t start = 1, gameRight = 1, twinRightFocus = 2 * gameRight + 1;
    const uint32_t kept = start + twinRightFocus / 1, twice = start + twinRightFocus / 2;
    std::printf(
        "d3d12 multiview gate F1 doubling logic control: step rate kept fetches %u, doubled %u (the game's %u) -> %s\n",
        kept, twice, start + gameRight,
        kept != start + gameRight && twice == start + gameRight ? "FAIL as it must" : "CHECK");

    // Batched argument copies: which game barriers end a run reading args/count (a write a later ExecuteIndirect reads
    // needs a transition into a read state after it, or names the buffers); the groups of a run.
    {
        int argsBuf = 0, countBuf = 0, other = 0;
        auto tr = [](void* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {static_cast<ID3D12Resource*>(r), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
            return b;
        };
        D3D12_RESOURCE_BARRIER uav{D3D12_RESOURCE_BARRIER_TYPE_UAV}, alias{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
        const D3D12_RESOURCE_STATES ia = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                    rt = D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                    cd = D3D12_RESOURCE_STATE_COPY_DEST;
        const bool cuts =
            mv::ei_batch_cut(tr(&argsBuf, ia, cd), &argsBuf, &countBuf) &&
            mv::ei_batch_cut(tr(&countBuf, ia, D3D12_RESOURCE_STATE_UNORDERED_ACCESS), &argsBuf, &countBuf) &&
            mv::ei_batch_cut(tr(&other, cd, ia), &argsBuf, &countBuf) &&
            mv::ei_batch_cut(tr(&other, cd, D3D12_RESOURCE_STATE_GENERIC_READ), &argsBuf, nullptr) &&
            mv::ei_batch_cut(uav, &argsBuf, nullptr) && mv::ei_batch_cut(alias, &argsBuf, nullptr);
        const bool keeps = !mv::ei_batch_cut(tr(&other, rt, ps), &argsBuf, &countBuf) &&
                           !mv::ei_batch_cut(tr(&other, ps, rt), &argsBuf, nullptr) &&
                           !mv::ei_batch_cut(tr(nullptr, ps, rt), &argsBuf, nullptr);
        const bool groups = mv::ei_batch_groups(0) == 0 && mv::ei_batch_groups(1) == 1 &&
                            mv::ei_batch_groups(256) == 1 && mv::ei_batch_groups(257) == 2 &&
                            mv::ei_batch_groups(mv::kArgBatchThreads) == 65535 &&
                            mv::kArgBatchHeader + mv::kArgBatchMost * mv::kArgBatchEntry <= 8192;
        std::printf("d3d12 multiview gate F1 ei batch logic: cuts=%d keeps=%d groups=%d -> %s\n", cuts, keeps, groups,
                    cuts && keeps && groups ? "PASS" : "CHECK (see the FAIL lines)");
        check(cuts && keeps && groups,
              "ei batch: a run ends at a barrier naming its buffers, one into INDIRECT_ARGUMENT, a UAV or aliasing "
              "barrier; render target barriers of other textures keep it; groups of 256 commands");
        // Control: a rule that only looks at the run's own buffers misses a COPY_DEST -> INDIRECT_ARGUMENT of another
        // buffer (one the run's next ExecuteIndirect may read with no barrier naming the old ones).
        const D3D12_RESOURCE_BARRIER x = tr(&other, cd, ia);
        const bool namesOnly = x.Transition.pResource == static_cast<void*>(&argsBuf) ||
                               x.Transition.pResource == static_cast<void*>(&countBuf);
        std::printf(
            "d3d12 multiview gate F1 ei batch logic control: names only, another buffer made readable cut=%d -> %s\n",
            namesOnly ? 1 : 0, !namesOnly ? "FAIL as it must" : "CHECK");
    }
}

// A mask the game draws at its own scale: a producer's eye found over a half-resolution target (an odd width's half
// eye at .5 too), never over a target larger than the atlas; one register's values in turn resolve for the one our
// producer drew, the one resolved before kept while it qualifies.
void mask_logic_checks() {
    mv::Geometry g;
    g.eyeW = 1089;
    g.eyeH = 875;
    int eye = -1;
    double sc[2] = {};
    const bool right = mv::eye_of_scaled_viewport(g, {544.5f, 0, 544.5f, 437, 0, 1}, 1089, 437, eye, sc) && eye == 1;
    const bool left = mv::eye_of_scaled_viewport(g, {0, 0, 544, 437, 0, 1}, 1089, 437, eye, sc) && eye == 0 &&
                      std::fabs(sc[0] - 0.5) < 1e-9 && std::fabs(sc[1] - 437.0 / 875) < 1e-9;
    const bool whole = mv::eye_of_scaled_viewport(g, {0, 0, 1089, 437, 0, 1}, 1089, 437, eye, sc);  // (both eyes)
    const bool bigger = mv::eye_of_scaled_viewport(g, {0, 0, 1089, 875, 0, 1}, 4356, 875, eye, sc);
    const bool atlas = mv::eye_of_scaled_viewport(g, {1089, 0, 1089, 875, 0, 1}, 2178, 875, eye, sc) && eye == 1;
    mv::MaskValueSeen v[3] = {{40, 100, 5, false}, {134, 99, 4, true}, {200, 100, 1, true}};
    const int pick = mv::mask_pick_value(v, 3, 101, 33, -1);  // 134: the hi-Z (40) not ours, 200 unstable
    v[2].stable = 3;                                          // 200 qualifies too and was read later
    const int later = mv::mask_pick_value(v, 3, 101, 33, -1);
    const int kept = mv::mask_pick_value(v, 3, 101, 33, 134);   // ... the one resolved before kept
    const int stale = mv::mask_pick_value(v, 3, 200, 33, 134);  // none read lately
    const bool ok = right && left && !whole && !bigger && atlas && pick == 1 && later == 2 && kept == 1 && stale == -1;
    std::printf(
        "d3d12 multiview gate screen masks logic: half-res eyes left=%d right=%d, both-eye viewport refused=%d, a "
        "target over the atlas refused=%d, atlas=%d; value picked %d (want 1), later %d (2), kept %d (1), stale %d "
        "(-1) -> %s\n",
        left, right, !whole, !bigger, atlas, pick, later, kept, stale, ok ? "PASS" : "CHECK");
    int oldEye = -1;  // (the control: the atlas-only rule)
    const bool oldHalf = mv::eye_of_viewport(g, {544.5f, 0, 544.5f, 437, 0, 1}, oldEye);
    std::printf(
        "d3d12 multiview gate screen masks logic control: the atlas-only eye rule on the half-res producer "
        "found=%d -> %s\n",
        oldHalf, !oldHalf ? "FAIL as it must" : "CHECK");
    check(ok && !oldHalf,
          "screen masks: a half-resolution producer's eye found at any scale; the value our producer "
          "drew picked among a register's values");
}

}  // namespace mv12test
