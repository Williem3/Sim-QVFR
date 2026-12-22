// mod_api_test: host services appended to ABI 1 as older mods and older cores meet them: the focus mask's mesh,
// the vector helper and its moving volumes, the upscaler service.

#include "common.h"

using namespace mod_api_test_impl;

// The focus mask's mesh as a host service (SqvfrHost::focus_mask_mesh, appended 2026-12-12): the compositor's own shape
// and margin (quad/focus_mask.h) as triangles; the plain box none; a buffer too small left untouched; and a core older
// than the entry (its table cut where the entry starts) offers none, so a mod asking goes on without a mask, as before.
void host_focus_mask_mesh() {
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    SqvfrFocusArea rounded = sqvfr::sized<SqvfrFocusArea>();
    rounded.radius = 0.5f;
    rounded.visible[2] = rounded.visible[3] = 1;
    const uint32_t W = 1000, H = 800;
    const int32_t margin = 16;
    simqvfr::FocusArea core;
    core.radius = 0.5f;
    core.aspect = static_cast<float>(W) / static_cast<float>(H);
    const std::vector<float> want = simqvfr::focus_mask_mesh(core, simqvfr::focus_mask_margin(margin, W, H));
    const double wantShare = simqvfr::focus_mask_share(core, W, H, margin);
    std::vector<float> got;
    double share = -1;
    const uint32_t n = sqvfr::focus_mask_mesh(&h, rounded, margin, W, H, got, &share);
    char what[200];
    std::snprintf(what, sizeof(what), "focus_mask_mesh: a rounded box, %u vertices (the core's %zu), %.1f%% saved (%.1f%%)",
                  n, want.size() / 2, 100 * share, 100 * wantShare);
    check(n > 0 && n % 3 == 0 && got == want && n == want.size() / 2 && std::fabs(share - wantShare) < 1e-12 &&
              share > 0 && share < 0.5,
          what);
    std::vector<float> tooSmall(6, 7.0f);
    check(h.focus_mask_mesh(&h, &rounded, margin, W, H, tooSmall.data(), static_cast<uint32_t>(tooSmall.size()), nullptr) ==
                  static_cast<int32_t>(n) &&
              tooSmall == std::vector<float>(6, 7.0f) &&
              h.focus_mask_mesh(&h, &rounded, margin, W, H, nullptr, 0, nullptr) == static_cast<int32_t>(n),
          "focus_mask_mesh: the count asked with no buffer, a buffer too small left as it was");
    SqvfrFocusArea box = rounded;
    box.radius = 0;
    check(sqvfr::focus_mask_mesh(&h, box, margin, W, H, got, &share) == 0 && got.empty() && share == 0 &&
              h.focus_mask_mesh(&h, &rounded, margin, 0, H, nullptr, 0, nullptr) == 0 &&
              h.focus_mask_mesh(&h, nullptr, margin, W, H, nullptr, 0, nullptr) == 0,
          "focus_mask_mesh: the plain box, a view of no size or no area: nothing to mask");
    // An area struct cut before `visible` reads as the whole box shown, not as a box shown nowhere.
    SqvfrFocusArea older = rounded;
    older.size = static_cast<uint32_t>(offsetof(SqvfrFocusArea, visible));
    older.visible[2] = older.visible[3] = 0;
    check(sqvfr::focus_mask_mesh(&h, older, margin, W, H, got, nullptr) == n && got == want,
          "focus_mask_mesh: an older area struct (no `visible`) masks as the whole box shown");
    // What a mod hands over, clamped as the core's own path does (focus_area_from), each against the core's mesh.
    const auto core_mesh = [&](simqvfr::FocusArea a, uint32_t w, uint32_t hh, unsigned m) {
        a.aspect = static_cast<float>(w) / static_cast<float>(hh);
        return simqvfr::focus_mask_mesh(a, simqvfr::focus_mask_margin(m, w, hh));
    };
    {
        SqvfrFocusArea big = rounded;
        big.radius = 1.5f;
        simqvfr::FocusArea one;
        one.radius = 1.0f;
        SqvfrFocusArea negative = rounded;
        negative.radius = -0.2f;
        SqvfrFocusArea nan = rounded;
        nan.radius = std::nanf("");
        SqvfrFocusArea inf = rounded;
        inf.visible[2] = HUGE_VALF;
        SqvfrFocusArea nowhere = rounded;
        nowhere.visible[2] = 0;
        check(sqvfr::focus_mask_mesh(&h, big, margin, W, H, got, nullptr) > 0 && got == core_mesh(one, W, H, margin) &&
                  sqvfr::focus_mask_mesh(&h, negative, margin, W, H, got, nullptr) == 0 &&
                  sqvfr::focus_mask_mesh(&h, nan, margin, W, H, got, nullptr) == 0 &&
                  sqvfr::focus_mask_mesh(&h, inf, margin, W, H, got, nullptr) == 0 &&
                  sqvfr::focus_mask_mesh(&h, nowhere, margin, W, H, got, nullptr) == 0,
              "focus_mask_mesh: a radius past 1 is 1 (no corner past the box), below 0 none; a non-finite value or a "
              "box shown nowhere: nothing to mask");
        // An outline (a trapezoid narrower at the top), its points past the box clamped, too many points cut to the
        // most allowed; a radius given with it ignored, as the compositor does.
        simqvfr::FocusArea trap;
        const float pts[8] = {0.2f, 0, 0.8f, 0, 1, 1, 0, 1};
        std::memcpy(trap.point, pts, sizeof(pts));
        trap.points = 4;
        SqvfrFocusArea outline = rounded;
        std::memcpy(outline.point, pts, sizeof(pts));
        outline.points = 4;
        outline.radius = 0.7f;
        const bool outlineOk = sqvfr::focus_mask_mesh(&h, outline, margin, W, H, got, nullptr) > 0 &&
                               got == core_mesh(trap, W, H, margin);
        SqvfrFocusArea past = outline;
        past.point[4] = 1.4f;   // x 1.4 -> 1
        past.point[7] = -0.3f;  // (the last point's y) -> 0 ... as the core's area with those values clamped
        simqvfr::FocusArea pastCore = trap;
        pastCore.point[4] = 1.0f;
        pastCore.point[7] = 0.0f;
        const bool pastOk = sqvfr::focus_mask_mesh(&h, past, margin, W, H, got, nullptr) > 0 &&
                            got == core_mesh(pastCore, W, H, margin);
        SqvfrFocusArea many = outline;
        many.points = 40;
        simqvfr::FocusArea tenCore = trap;
        tenCore.points = simqvfr::kFocusPointsMax;  // (the rest of the points 0,0: as the mod's struct has them)
        const bool manyOk = sqvfr::focus_mask_mesh(&h, many, margin, W, H, got, nullptr) == core_mesh(tenCore, W, H, margin).size() / 2;
        check(outlineOk && pastOk && manyOk,
              "focus_mask_mesh: an outline as the core's (its radius ignored), points past the box clamped to it, too "
              "many points cut to SQVFR_FOCUS_POINTS_MAX");
        // A clipped `visible` (the runtime shows the box's left 80%), and a focus view taller than wide (aspect < 1).
        SqvfrFocusArea clipped = rounded;
        clipped.visible[2] = 0.8f;
        simqvfr::FocusArea clippedCore = core;
        clippedCore.visible[2] = 0.8f;
        double clippedShare = 0;
        const bool clipOk = sqvfr::focus_mask_mesh(&h, clipped, margin, W, H, got, &clippedShare) > n &&
                            got == core_mesh(clippedCore, W, H, margin) && clippedShare > share + 0.15;
        const bool tallOk = sqvfr::focus_mask_mesh(&h, rounded, margin, 600, 900, got, nullptr) > 0 &&
                            got == core_mesh(core, 600, 900, margin);
        check(clipOk && tallOk, "focus_mask_mesh: a clipped visible part masked past it; a focus view taller than wide");
    }
    // The log: a set of inputs asked again (a mod's count-then-fill, or two asks alternating) logs once.
    {
        SqvfrHost mine = h;
        static const std::string id = "masklogtest" + std::to_string(GetTickCount64());  // (this run's lines only)
        mine.modId = id.c_str();
        SqvfrFocusArea a1 = rounded, a2 = rounded;
        a1.radius = 0.31f;
        a2.radius = 0.32f;
        for (int i = 0; i < 4; ++i) {
            sqvfr::focus_mask_mesh(&mine, a1, 8, 640, 480, got, nullptr);
            sqvfr::focus_mask_mesh(&mine, a2, 0, 640, 480, got, nullptr);
        }
        std::ifstream in(simqvfr::log_file(), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        size_t count = 0;
        const std::string tag = "focus mask mesh (" + id + ")";
        for (size_t at = text.find(tag); at != std::string::npos; at = text.find(tag, at + 1))
            ++count;
        char logWhat[160];
        std::snprintf(logWhat, sizeof(logWhat), "focus_mask_mesh: two input sets asked alternately four times: %zu lines (2 "
                      "wanted)", count);
        check(count == 2, logWhat);
    }
    SqvfrHost oldCore = h;
    oldCore.size = static_cast<uint32_t>(offsetof(SqvfrHost, focus_mask_mesh));
    got.assign(3, 1.0f);
    share = -1;
    check(!sqvfr::focus_mask_mesh_offered(&oldCore) && sqvfr::focus_mask_mesh_offered(&h) &&
              sqvfr::focus_mask_mesh(&oldCore, rounded, margin, W, H, got, &share) == 0 && got.empty() && share == 0,
          "focus_mask_mesh: a core older than the entry offers none (no mesh, nothing saved): the mod goes on unmasked");
}

// The vector helper's ABI (SqvfrHost::vectors_make, appended 2026-12-12), as an older mod and an older core meet it:
// a core cut before the entry offers nothing and leaves the mod's out struct as it was; a view struct cut before the
// head's options (garbage past its size) is made with them off, while the whole struct with them on takes the head out
// (the control: the options do work when the size reaches them); an out struct cut short is written only as far as its
// size; framegen_view_from fills frame generation's fields and no others. The numbers: tests/vectors_service_test.cpp.
void host_vectors_older_mod() {
    using Microsoft::WRL::ComPtr;
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    simqvfr::vectors::session_ended();
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "vectors_make: a WARP device");
        return;
    }
    constexpr unsigned W = 32, H = 16;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W, td.Height = H, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32_TYPELESS, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    std::vector<float> texels(W * H, 0.5f);
    const D3D11_SUBRESOURCE_DATA init{texels.data(), W * sizeof(float), 0};
    ComPtr<ID3D11Texture2D> depth;
    if (FAILED(device->CreateTexture2D(&td, &init, &depth))) {
        check(false, "vectors_make: the depth texture");
        return;
    }
    SqvfrVectorsView in = sqvfr::sized<SqvfrVectorsView>();
    in.view = 0;
    in.purpose = SQVFR_VECTORS_FRAMEGEN;
    in.depth = depth.Get();
    in.rect[2] = W, in.rect[3] = H;
    in.depthTerms[1] = 0.1;  // reversed infinite: a near plane 0.1 m
    const double ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const double proj[16] = {1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 1, 0, 0, 0.1, 0};  // w = z, depth = 0.1 / z
    std::memcpy(in.viewMatrix, ident, sizeof(ident));
    std::memcpy(in.viewMatrixBefore, ident, sizeof(ident));
    std::memcpy(in.projection, proj, sizeof(proj));
    std::memcpy(in.projectionBefore, proj, sizeof(proj));
    const float q[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}}, t[2][3] = {{0, 1.2f, 0}, {0.06f, 1.2f, 0}};
    simqvfr::vectors::note_eye_poses(q, t);

    // A core older than the entry.
    SqvfrHost oldCore = h;
    oldCore.size = static_cast<uint32_t>(offsetof(SqvfrHost, vectors_make));
    SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
    out.width = 777;
    out.motion = &out;
    check(!sqvfr::vectors_offered(&oldCore) && sqvfr::vectors_offered(&h) &&
              !sqvfr::vectors_make(&oldCore, context.Get(), in, out) && out.width == 777 && out.motion == &out,
          "vectors_make: a core older than the entry offers none, the out struct left as it was");

    // A view struct cut before the head's options, with garbage past its size: the options read as off.
    SqvfrVectorsView older = in;
    older.size = static_cast<uint32_t>(offsetof(SqvfrVectorsView, headBoxOn));
    older.headBoxOn = 1, older.removeHead = 1;
    for (float& b : older.headBox) b = 1e30f;
    bool ok = true;
    for (int call = 0; call < 2 && ok; ++call) {  // two frames: the second has a frame before's pose
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(q, t);
        out = sqvfr::sized<SqvfrVectorsOut>();
        ok = h.vectors_make(&h, context.Get(), &older, &out) == 1;
    }
    check(ok && out.headRemoved == 0 && out.headBox == 0 && out.fresh == 1 && out.width == W && out.height == H &&
              out.motion && out.depth && out.motionTexture && out.depthTexture,
          "vectors_make: a view struct cut before the head's options is made with them off");
    // Control: the same with its whole size, the options on, takes the head out (a size that reaches them is read).
    SqvfrVectorsView whole = in;
    whole.headBoxOn = 1, whole.removeHead = 1;
    whole.headBox[0] = whole.headBox[1] = whole.headBox[2] = whole.headBox[3] = whole.headBox[4] = whole.headBox[5] = 1;
    for (int call = 0; call < 2 && ok; ++call) {
        simqvfr::vectors::frame_ended();
        simqvfr::vectors::note_eye_poses(q, t);
        out = sqvfr::sized<SqvfrVectorsOut>();
        ok = h.vectors_make(&h, context.Get(), &whole, &out) == 1;
    }
    check(ok && out.headRemoved == 1 && out.headBox == 1,
          "vectors_make control: the whole struct with the options on takes the head out (the size is what decided)");

    // A view struct cut before the GPU cameras (garbage past its size: a camera buffer that isn't one, a post-projection
    // that isn't finite) is made from its matrices as numbers, as before them. Control: the same garbage within the
    // size is read (the non-finite post-projection refused).
    // Its vectors are compared, byte for byte, with those of the whole struct with the new fields zero (a camera that
    // moved, so they aren't zero).
    const auto motion_bytes = [&](void* texture) {
        auto* src = static_cast<ID3D11Texture2D*>(texture);
        D3D11_TEXTURE2D_DESC td;
        src->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING, td.BindFlags = 0, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ, td.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging;
        std::vector<unsigned char> bytes;
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &staging))) return bytes;
        context->CopyResource(staging.Get(), src);
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return bytes;
        for (unsigned row = 0; row < td.Height; ++row)
            bytes.insert(bytes.end(), static_cast<unsigned char*>(m.pData) + row * m.RowPitch,
                         static_cast<unsigned char*>(m.pData) + row * m.RowPitch + td.Width * 4);
        context->Unmap(staging.Get(), 0);
        return bytes;
    };
    SqvfrVectorsView moving = in;
    moving.purpose = SQVFR_VECTORS_UPSCALER;
    moving.viewMatrix[12] = 0.05;  // the camera 5 cm along x since the frame before
    moving.viewMatrix[13] = 0.02;
    SqvfrVectorsView beforeGpu = moving;
    beforeGpu.size = static_cast<uint32_t>(offsetof(SqvfrVectorsView, cameraBuffer));
    beforeGpu.cameraBuffer = &beforeGpu;  // (not a COM object: reading it would crash)
    beforeGpu.projectionForward = 7;
    for (double& v : beforeGpu.postProjection) v = std::nan("");
    simqvfr::vectors::frame_ended();
    out = sqvfr::sized<SqvfrVectorsOut>();
    const bool cutMade = h.vectors_make(&h, context.Get(), &beforeGpu, &out) == 1 && out.width == W;
    const std::vector<unsigned char> cutVectors =
        cutMade ? motion_bytes(out.motionTexture) : std::vector<unsigned char>();
    out = sqvfr::sized<SqvfrVectorsOut>();
    const bool wholeMade = h.vectors_make(&h, context.Get(), &moving, &out) == 1;
    const std::vector<unsigned char> wholeVectors =
        wholeMade ? motion_bytes(out.motionTexture) : std::vector<unsigned char>();
    bool moved = false;
    for (unsigned char byte : wholeVectors) moved = moved || byte != 0;
    SqvfrVectorsView wholeNaN = in;
    for (double& v : wholeNaN.postProjection) v = std::nan("");
    check(cutMade && wholeMade && moved && cutVectors == wholeVectors &&
              h.vectors_make(&h, context.Get(), &wholeNaN, &out) == 0,
          "vectors_make: a view struct cut before the GPU cameras makes the same vectors as the whole struct with them "
          "zero; control: within the size, a non-finite post-projection is refused");

    // An out struct cut before `headBox`: written only as far as its size.
    struct Padded {
        SqvfrVectorsOut out;
        unsigned char guard[8];
    } padded;
    std::memset(&padded, 0xAB, sizeof(padded));
    padded.out.size = static_cast<uint32_t>(offsetof(SqvfrVectorsOut, headBox));
    const int32_t made = h.vectors_make(&h, context.Get(), &in, &padded.out);
    const auto* bytes = reinterpret_cast<const unsigned char*>(&padded.out);
    bool untouched = true;
    for (size_t i = offsetof(SqvfrVectorsOut, headBox); i < sizeof(padded); ++i)
        untouched = untouched && bytes[i] == 0xAB;
    check(made == 1 && padded.out.size == offsetof(SqvfrVectorsOut, headBox) && padded.out.width == W &&
              padded.out.fresh == 1 && untouched,
          "vectors_make: an out struct cut short is written only as far as its size");

    // ABI 1 append (2026-12-21): an older mod's SqvfrVectorsView (cut before depthState) and SqvfrVectorsOut
    // (cut before flowBackend) still succeed with identical D3D11 behaviour and zero out-of-bounds writes.
    {
        SqvfrVectorsView preFlowIn = in;
        preFlowIn.size = static_cast<uint32_t>(offsetof(SqvfrVectorsView, depthState));
        struct PaddedFlow {
            SqvfrVectorsOut out;
            unsigned char guard[8];
        } pf;
        std::memset(&pf, 0xCD, sizeof(pf));
        pf.out.size = static_cast<uint32_t>(offsetof(SqvfrVectorsOut, flowBackend));
        const int32_t okFlow = h.vectors_make(&h, context.Get(), &preFlowIn, &pf.out);
        const auto* fbytes = reinterpret_cast<const unsigned char*>(&pf.out);
        bool fUntouched = true;
        for (size_t i = offsetof(SqvfrVectorsOut, flowBackend); i < sizeof(pf); ++i)
            fUntouched = fUntouched && fbytes[i] == 0xCD;
        check(okFlow == 1 && pf.out.size == offsetof(SqvfrVectorsOut, flowBackend) && pf.out.width == W &&
                  pf.out.fresh == 1 && fUntouched,
              "vectors_make: ABI 1 compat (2026-12-21): view/out cut before D3D12 flow fields still work and leave tail untouched");
    }

    // framegen_view_from: frame generation's fields, the rest as it was.
    SqvfrFramegenView fv = sqvfr::sized<SqvfrFramegenView>();
    fv.reactive = &fv;
    fv.reactiveBits = 5;
    sqvfr::framegen_view_from(out, fv);
    const bool copied = fv.motion == out.motion && fv.depth == out.depth && fv.width == out.width &&
                        fv.height == out.height && fv.viewWidth == out.viewWidth && fv.viewHeight == out.viewHeight &&
                        fv.depthTerms[1] == out.depthTerms[1] && fv.fresh == 1 && fv.headRemoved == out.headRemoved &&
                        fv.api == 0 && fv.reactive == &fv && fv.reactiveBits == 5;
    sqvfr::framegen_view_from(out, fv, false);
    check(copied && fv.fresh == 0,
          "framegen_view_from: frame generation's fields copied, the others kept; fresh false kept");
    simqvfr::vectors::session_ended();
}

// An older core's vectors_make as a newer mod meets it: the real entry answered into an out struct cut where the
// volumes' fields begin, as a core built before them writes only its own fields.
int32_t vectors_make_before_volumes(const SqvfrHost* host, void* context, const SqvfrVectorsView* in,
                                    SqvfrVectorsOut* out) {
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    (void)host;
    SqvfrVectorsOut old = sqvfr::sized<SqvfrVectorsOut>();
    old.size = static_cast<uint32_t>(offsetof(SqvfrVectorsOut, volumesTaken));
    SqvfrVectorsView seen = *in;  // (an older core reads only as far as its own struct)
    seen.size = (std::min)(in->size, static_cast<uint32_t>(offsetof(SqvfrVectorsView, volumes)));
    const int32_t made = h.vectors_make(&h, context, &seen, &old);
    if (made) {  // (its own fields only; the mod's size kept)
        const uint32_t size = out->size;
        std::memcpy(out, &old, (std::min)(size, old.size));
        out->size = size;
    }
    return made;
}

// The moving volumes' ABI (SqvfrVectorsView::volumes, SqvfrVectorsOut::volumes*, appended 2026-12-16): a view struct
// cut before them (garbage past its size, pointers that would crash if read) makes byte for byte the vectors of the
// whole struct with them zero; control: the whole struct with a moving volume over the view makes other vectors (the
// size is what decided). An out struct cut before the counts is written only as far as its size. A newer mod on a core
// built before the volumes gets its vectors and the counts 0 (none taken). The numbers: tests/vectors_service_test.cpp.
void host_vectors_volumes_older_mod() {
    using Microsoft::WRL::ComPtr;
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    simqvfr::vectors::session_ended();
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "vectors volumes: a WARP device");
        return;
    }
    simqvfr::vectors::volume_shaders_wait(30000);
    constexpr unsigned W = 32, H = 16;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W, td.Height = H, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32_TYPELESS, td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    std::vector<float> texels(W * H, 0.05f);  // 2 m everywhere (reversed: 0.1 / 2)
    const D3D11_SUBRESOURCE_DATA init{texels.data(), W * sizeof(float), 0};
    ComPtr<ID3D11Texture2D> depth;
    device->CreateTexture2D(&td, &init, &depth);
    const auto motion_bytes = [&](void* texture) {
        auto* src = static_cast<ID3D11Texture2D*>(texture);
        D3D11_TEXTURE2D_DESC d;
        src->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ, d.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging;
        std::vector<unsigned char> bytes;
        D3D11_MAPPED_SUBRESOURCE m;
        if (!src || FAILED(device->CreateTexture2D(&d, nullptr, &staging))) return bytes;
        context->CopyResource(staging.Get(), src);
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return bytes;
        for (unsigned row = 0; row < d.Height; ++row)
            bytes.insert(bytes.end(), static_cast<unsigned char*>(m.pData) + row * m.RowPitch,
                         static_cast<unsigned char*>(m.pData) + row * m.RowPitch + d.Width * 4);
        context->Unmap(staging.Get(), 0);
        return bytes;
    };
    SqvfrVectorsView in = sqvfr::sized<SqvfrVectorsView>();
    in.purpose = SQVFR_VECTORS_UPSCALER;
    in.depth = depth.Get();
    in.rect[2] = W, in.rect[3] = H;
    in.depthTerms[1] = 0.1;
    const double ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const double proj[16] = {1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 1, 0, 0, 0.1, 0};  // w = z, depth = 0.1 / z
    std::memcpy(in.viewMatrix, ident, sizeof(ident));
    std::memcpy(in.viewMatrixBefore, ident, sizeof(ident));
    std::memcpy(in.projection, proj, sizeof(proj));
    std::memcpy(in.projectionBefore, proj, sizeof(proj));
    in.viewMatrix[12] = 0.05;  // the camera 5 cm along x since the frame before

    // Cut before the volumes, garbage past the size.
    SqvfrVectorsView cut = in;
    cut.size = static_cast<uint32_t>(offsetof(SqvfrVectorsView, volumes));
    cut.volumes = reinterpret_cast<const SqvfrVectorsVolume*>(&cut);  // (not volumes: reading it would be garbage)
    cut.volumeCount = 7;
    cut.volumeMatrices = reinterpret_cast<const double*>(16);  // (reading it would crash)
    cut.volumeBuffer = &cut;
    SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
    const bool cutMade = h.vectors_make(&h, context.Get(), &cut, &out) == 1;
    const std::vector<unsigned char> cutBytes =
        cutMade ? motion_bytes(out.motionTexture) : std::vector<unsigned char>();
    const int cutTaken = out.volumesTaken, cutSkipped = out.volumesSkipped;
    out = sqvfr::sized<SqvfrVectorsOut>();
    const bool wholeMade = h.vectors_make(&h, context.Get(), &in, &out) == 1;
    const std::vector<unsigned char> wholeBytes =
        wholeMade ? motion_bytes(out.motionTexture) : std::vector<unsigned char>();
    bool moved = false;
    for (unsigned char b : wholeBytes) moved = moved || b != 0;
    check(cutMade && wholeMade && moved && cutBytes == wholeBytes && cutTaken == 0 && cutSkipped == 0,
          "vectors volumes: a view struct cut before the volumes (garbage past its size) makes byte for byte the "
          "vectors of the whole struct with them zero, none taken or skipped");
    // Control: within the size, a box about the view's points moving 10 cm takes them (other vectors).
    SqvfrVectorsVolume box = sqvfr::sized<SqvfrVectorsVolume>();
    box.shape = SQVFR_VOLUME_BOX;
    box.extents[0] = box.extents[1] = 5, box.extents[2] = 1;
    box.centre[2] = 2;
    double now[16], before[16];
    std::memcpy(now, ident, sizeof(ident));
    std::memcpy(before, ident, sizeof(ident));
    before[13] = 0.1;
    SqvfrVectorsView withBox = in;
    withBox.volumes = &box, withBox.volumeCount = 1;
    withBox.volumeMatrices = now, withBox.volumeMatricesBefore = before;
    out = sqvfr::sized<SqvfrVectorsOut>();
    const bool boxMade = h.vectors_make(&h, context.Get(), &withBox, &out) == 1;
    check(boxMade && out.volumesTaken == 1 && motion_bytes(out.motionTexture) != wholeBytes,
          "vectors volumes control: the whole struct with a moving box over the view makes other vectors -> FAIL as "
          "it must");

    // An out struct cut before the counts: written only as far as its size.
    struct Padded {
        SqvfrVectorsOut out;
        unsigned char guard[8];
    } padded;
    std::memset(&padded, 0xAB, sizeof(padded));
    padded.out.size = static_cast<uint32_t>(offsetof(SqvfrVectorsOut, volumesTaken));
    const int32_t made = h.vectors_make(&h, context.Get(), &withBox, &padded.out);
    const auto* bytes = reinterpret_cast<const unsigned char*>(&padded.out);
    bool untouched = true;
    for (size_t i = offsetof(SqvfrVectorsOut, volumesTaken); i < sizeof(padded); ++i)
        untouched = untouched && bytes[i] == 0xAB;
    check(made == 1 && padded.out.size == offsetof(SqvfrVectorsOut, volumesTaken) && padded.out.fresh == 1 && untouched,
          "vectors volumes: an out struct cut before the counts is written only as far as its size");

    // A newer mod (volumes handed, whole structs) on a core built before the volumes: its vectors, the counts 0.
    SqvfrHost oldCore = h;
    oldCore.vectors_make = vectors_make_before_volumes;
    SqvfrVectorsOut older = sqvfr::sized<SqvfrVectorsOut>();
    const bool olderMade = sqvfr::vectors_make(&oldCore, context.Get(), withBox, older);
    check(olderMade && older.width == W && older.motion && older.volumesTaken == 0 && older.volumesSkipped == 0 &&
              older.volumesWithBefore == 0 && older.volumesPaired == 0 && older.volumesLateCalls == 0 &&
              motion_bytes(older.motionTexture) == wholeBytes,
          "vectors volumes: a newer mod on a core built before the volumes gets the world's vectors and the counts 0 "
          "(none taken)");
    simqvfr::vectors::session_ended();
}

// The upscaler service's ABI (SqvfrHost::upscale_*, appended 2026-12-16), as older mods and older cores meet it: a
// core cut before the entries (or part way through them) offers none and every wrapper answers "not offered" with the
// mod's structs left as they were; a mod built before the entries (its table cut before them) sees every older entry
// as before, and the service does nothing without a start (no line, nothing held, every answer "no session"); each
// sized struct read and written only as far as its `size`, shorter (an older mod) or longer (a newer one). The
// service's behaviour: tests/upscale_service_test.cpp.
void host_upscale_older_mod() {
    using Microsoft::WRL::ComPtr;
    namespace up = simqvfr::upscale;
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    up::session_ended();

    // A core older than the entries, and one whose table ends part way through them.
    SqvfrHost oldCore = h;
    oldCore.size = static_cast<uint32_t>(offsetof(SqvfrHost, upscale_start));
    SqvfrHost partCore = h;
    partCore.size = static_cast<uint32_t>(offsetof(SqvfrHost, upscale_evaluate));
    SqvfrUpscaleStart start = sqvfr::sized<SqvfrUpscaleStart>();
    start.views = 0x3;
    SqvfrUpscaleState st = sqvfr::sized<SqvfrUpscaleState>();
    st.view = 0, st.on = 77, st.renderScale = 7.0;
    SqvfrUpscaleJitter j = sqvfr::sized<SqvfrUpscaleJitter>();
    j.view = 0, j.renderWidth = j.outputWidth = 32, j.renderHeight = j.outputHeight = 16, j.jitter[0] = 5, j.phase = 9;
    const SqvfrUpscaleView v = sqvfr::sized<SqvfrUpscaleView>();
    bool none = true;
    for (const SqvfrHost* core : {&oldCore, &partCore}) {
        none = none && !sqvfr::upscale_offered(core) && !sqvfr::upscale_start(core, &start, start) &&
               !sqvfr::upscale_state(core, st) && !sqvfr::upscale_jitter(core, j) &&
               !sqvfr::upscale_evaluate(core, nullptr, v);
        sqvfr::upscale_stop(core, nullptr);
    }
    check(
        none && sqvfr::upscale_offered(&h) && st.on == 77 && st.renderScale == 7.0 && j.jitter[0] == 5 && j.phase == 9,
        "upscale: a core older than the entries (or with part of them) offers none; every wrapper answers not "
        "offered and leaves the mod's structs as they were");
    // A mod built before the entries reads the table as far as it knew: everything before them is there as before.
    SqvfrHost olderMod = h;
    olderMod.size = static_cast<uint32_t>(offsetof(SqvfrHost, upscale_start));
    // It calls an older entry through its own cut copy and gets what the whole table gives (a rounded box's mask).
    SqvfrFocusArea rounded = sqvfr::sized<SqvfrFocusArea>();
    rounded.radius = 0.5f;
    rounded.visible[2] = rounded.visible[3] = 1;
    std::vector<float> olderMesh, wholeMesh;
    const uint32_t olderN = sqvfr::focus_mask_mesh(&olderMod, rounded, 16, 640, 480, olderMesh);
    const uint32_t wholeN = sqvfr::focus_mask_mesh(&h, rounded, 16, 640, 480, wholeMesh);
    check(sqvfr::vectors_offered(&olderMod) && !sqvfr::upscale_offered(&olderMod) && olderN > 0 && olderN == wholeN &&
              olderMesh == wholeMesh,
          "upscale: a mod built before the entries calls an older entry through its cut table and gets what the whole "
          "table gives; the new entries aren't offered to it");
    // Without a start the service does nothing: the frame boundary, settings and the session's end change nothing.
    simqvfr::DlssSettings on;
    on.on = true;
    up::settings_changed(on);
    up::frame_ended();
    up::session_ended();
    SqvfrUpscaleState idle = sqvfr::sized<SqvfrUpscaleState>();
    SqvfrUpscaleJitter idleJitter = sqvfr::sized<SqvfrUpscaleJitter>();
    idleJitter.renderWidth = idleJitter.outputWidth = 32, idleJitter.renderHeight = idleJitter.outputHeight = 16;
    check(
        h.upscale_state(&h, &idle) == 0 && h.upscale_jitter(&h, &idleJitter) == 0 && idleJitter.jitter[0] == 0 &&
            up::testing::held() == 0,
        "upscale: no start, nothing runs: no state, no jitter, nothing held (a mod that never calls it is unchanged)");

    // The sized structs, against a running session (NGX and FSR faked: no runtime on WARP).
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "upscale: a WARP device");
        return;
    }
    up::testing::Fake fake;
    up::testing::use_fake(&fake);
    up::testing::settle_ms(0);
    simqvfr::DlssSettings cfg;
    cfg.on = true;
    cfg.focusScale = 50;
    // A start struct cut before colourRange: refused; a longer one (a newer mod) read as far as the core knows.
    SqvfrUpscaleStart shortStart = start;
    shortStart.size = static_cast<uint32_t>(offsetof(SqvfrUpscaleStart, colourRange));
    struct LongStart {
        SqvfrUpscaleStart s;
        int32_t future[3];
    } longStart{start, {7, 7, 7}};
    longStart.s.size = sizeof(LongStart);
    longStart.s.views = 0xF;
    const bool shortRefused = h.upscale_start(&h, device.Get(), &shortStart) == 0;
    const bool longTaken = h.upscale_start(&h, device.Get(), &longStart.s) == 1;
    check(shortRefused && longTaken, "upscale_start: a struct cut before colourRange refused; a longer one taken");
    up::settings_changed(cfg);  // (after the start: whatever the launch's ini said, these settings)
    up::frame_ended();
    // A state struct cut before mipBias, with a guard after it: written only that far.
    struct PaddedState {
        SqvfrUpscaleState s;
        unsigned char guard[8];
    } ps;
    std::memset(&ps, 0xAB, sizeof(ps));
    ps.s.size = static_cast<uint32_t>(offsetof(SqvfrUpscaleState, mipBias));
    ps.s.view = 2;
    const bool answered = h.upscale_state(&h, &ps.s) == 1;
    bool untouched = true;
    const auto* bytes = reinterpret_cast<const unsigned char*>(&ps);
    for (size_t i = offsetof(SqvfrUpscaleState, mipBias); i < sizeof(ps); ++i)
        untouched = untouched && bytes[i] == 0xAB;
    check(answered && ps.s.on == 1 && ps.s.renderScale == 0.5 && untouched &&
              ps.s.size == offsetof(SqvfrUpscaleState, mipBias),
          "upscale_state: an older, shorter struct written only as far as its size");
    // A longer state struct (a newer mod): the core's fields written, the rest left.
    struct LongState {
        SqvfrUpscaleState s;
        float future[2];
    } ls;
    std::memset(&ls, 0, sizeof(ls));
    ls.s.size = sizeof(LongState);
    ls.s.view = 0;
    ls.future[0] = 3, ls.future[1] = 4;
    check(h.upscale_state(&h, &ls.s) == 1 && ls.s.on == 1 && ls.s.renderScale == 1.0 && ls.s.jitterPhases == 32 &&
              ls.future[0] == 3 && ls.future[1] == 4 && ls.s.size == sizeof(LongState),
          "upscale_state: a newer, longer struct: the known fields written, the rest left, its size kept");
    // One evaluation of the left eye (NGX faked), so the next frame's jitter is not zero.
    {
        const auto tex = [&](DXGI_FORMAT f, UINT bind, unsigned bytes) {
            std::vector<unsigned char> zero(32 * 16 * bytes, 0);
            D3D11_TEXTURE2D_DESC td{32, 16, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
            const D3D11_SUBRESOURCE_DATA init{zero.data(), 32 * bytes, 0};
            ComPtr<ID3D11Texture2D> t;
            device->CreateTexture2D(&td, &init, &t);
            return t;
        };
        std::vector<float> depthTexels(32 * 16, 0.5f);
        D3D11_TEXTURE2D_DESC dd{
            32, 16, 1, 1, DXGI_FORMAT_R32_TYPELESS, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA dinit{depthTexels.data(), 32 * 4, 0};
        ComPtr<ID3D11Texture2D> depthT;
        device->CreateTexture2D(&dd, &dinit, &depthT);
        const ComPtr<ID3D11Texture2D> colourT =
            tex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 8);
        const ComPtr<ID3D11Texture2D> vectorsT = tex(DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE, 4);
        SqvfrUpscaleView eye = sqvfr::sized<SqvfrUpscaleView>();
        eye.colour = colourT.Get(), eye.depth = depthT.Get(), eye.motion = vectorsT.Get(), eye.output = colourT.Get();
        eye.colourRect[2] = eye.outputRect[2] = 32, eye.colourRect[3] = eye.outputRect[3] = 16;
        eye.depthTerms[1] = 0.1;
        check(sqvfr::upscale_evaluate(&h, context.Get(), eye), "upscale: the left eye evaluated (in place)");
        up::frame_ended();
    }
    // A jitter struct cut before the clip shift: written only that far.
    struct PaddedJitter {
        SqvfrUpscaleJitter s;
        unsigned char guard[8];
    } pj;
    std::memset(&pj, 0xCD, sizeof(pj));
    pj.s.size = static_cast<uint32_t>(offsetof(SqvfrUpscaleJitter, clipShift));
    pj.s.view = 0, pj.s.renderWidth = pj.s.outputWidth = 32, pj.s.renderHeight = pj.s.outputHeight = 16;
    const bool shortOn = h.upscale_jitter(&h, &pj.s) == 1;
    const auto* jb = reinterpret_cast<const unsigned char*>(&pj);
    bool jitterUntouched = true;
    for (size_t i = offsetof(SqvfrUpscaleJitter, clipShift); i < sizeof(pj); ++i)
        jitterUntouched = jitterUntouched && jb[i] == 0xCD;
    check(shortOn && (pj.s.jitter[0] != 0 || pj.s.jitter[1] != 0) && jitterUntouched &&
              pj.s.size == offsetof(SqvfrUpscaleJitter, clipShift),
          "upscale_jitter: an older, shorter struct gets this frame's jitter and nothing past its size");
    // Control: the whole struct's own fields are written (phases, the clip shift zeroed).
    SqvfrUpscaleJitter whole = sqvfr::sized<SqvfrUpscaleJitter>();
    whole.renderWidth = whole.outputWidth = 32, whole.renderHeight = whole.outputHeight = 16;
    whole.clipShift[0] = 9;
    h.upscale_jitter(&h, &whole);
    check(whole.phases == 32 && whole.clipShift[0] == 2 * pj.s.jitter[0] / 32 && whole.jitter[0] == pj.s.jitter[0],
          "upscale_jitter control: a struct whose size reaches them gets every field (the same jitter, its shift)");
    sqvfr::upscale_stop(&h, context.Get());
    check(up::testing::held() == 0 && fake.created == fake.released, "upscale: stopped, nothing held");
    up::testing::use_fake(nullptr);
    up::testing::settle_ms(500);
}
