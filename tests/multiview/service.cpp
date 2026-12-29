// The multi-view service end to end on WARP: one device and one session through every gate.
#include "multiview/service.h"
#include "multiview/logic_pure.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/warp_shared_logic.h"
#include "multiview/screen_mask_ao.h"
#include "multiview/screen_tiles_run.h"
#include "multiview/screen_reads_run.h"
#include "multiview/sky_eye_run.h"
#include "multiview/live_eyes_dlaa_quality.h"
#include "multiview/live_consts_dispatch.h"
#include "multiview/live_rows_queue.h"
#include "multiview/live_exposure.h"
#include "multiview/live_specks.h"
#include "multiview/msaa_census.h"
#include "multiview/leave_out_logic.h"
#include "multiview/framegen_maker_run.h"

namespace mv12test {

bool service_checks() {
    // The debug layer on before any device (ours in early too: its objects share one set of tables), so every list
    // below is validated; the twins' cache a folder of this test's own, emptied first.
    ComPtr<ID3D12Debug> debugLayer;
    const bool layer = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugLayer)));
    if (layer) {
        debugLayer->EnableDebugLayer();
        // GPU-based validation too (as d3d12_debug=2 does in a run): our copies and views checked on the GPU.
        ComPtr<ID3D12Debug1> gbv;
        if (SUCCEEDED(debugLayer.As(&gbv))) gbv->SetEnableGPUBasedValidation(TRUE);
        std::printf("note GPU-based validation %s\n", gbv ? "on" : "not available");
    } else
        std::puts("note no D3D12 debug layer (Graphics Tools): the error checks below see nothing");
    const std::wstring cache = proc_temp(L"mv12-twin-cache");
    std::error_code ec;
    std::filesystem::remove_all(cache, ec);
    // The service's hooks first (as a mod's early does, before the game's device).
    mv::Options o;
    o.eyeW = kEye;
    o.eyeH = kEye;
    o.debugImage = true;
    o.census = true;  // (the table census's hooks go in at early only; switched off just below, on where checked)
    o.stages = mv::kStagePost;  // (F1b stage 1's hooks too; its passes switched on where checked: set_stages)
    o.cacheDir = cache;
    o.roomsExtra = true;  // (stage 1's checks below need the UAV and plain rooms; the default is off)
    const bool on = mv::early(o);
    check(on, "service: its hooks are on");
    if (!on) return false;
    mv::set_switches(true, true, false);
    mv::set_stages(0, true);
    mv::doubling_frames(1);  // (all or none: on after one clean frame here; a game's 30)
    // (the post chain's own checks below run with it on, as ace_multiview_post_chain=1; the chain-off final pass has its
    // own; the source shown at once: the hysteresis has its own checks)
    mv::set_post_chain(true);
    mv::set_source_hold(0);
    Run r;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&r.device)))) {
        check(false, "service: a WARP device");
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    r.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&r.queue));
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.allocator));
    r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.allocator.Get(), nullptr, IID_PPV_ARGS(&r.list));
    r.list->Close();
    r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r.fence));
    ComPtr<ID3D12InfoQueue> iq;
    r.device.As(&iq);
    auto errors = [&](const char* when) {  // the debug layer's errors since the last call, printed
        int n = 0;
        if (!iq) return 0;
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            iq->GetMessage(i, m, &len);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                std::printf("     debug layer (%s): %s\n", when, m->pDescription);
                ++n;
            }
        }
        iq->ClearStoredMessages();
        return n;
    };

    // The game's root signature (its constants at b0) and its stereo pipeline.
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp.Constants = {0, 0, 4};
    const std::vector<uint8_t> rootBlob =
        serialize({1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    check(root && mv::count(mv::kRootsAppended) >= 1, "service: the game's root signature made with our parameter");
    std::string err;
    const auto vs = dxil::compile_hlsl(kStereoVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    const auto ps = dxil::compile_hlsl(kPixel, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.VS = {vs.data(), vs.size()};
    pd.PS = {ps.data(), ps.size()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pd.InputLayout = {layout, 1};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    // Twins are made from the game's pipeline creations on (no frame yet: a game's launch), its shaders a cache miss.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == 0 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    uint64_t hits = 0, misses = 0;
    mv::twin_queue(hits, misses);
    check(pso && mv::count(mv::kTwinsMade) == 1 && hits == 0 && misses == 1,
          "service: the stereo pipeline's twin made before any frame (a cache miss: dxil_rewrite, validated)");
    // The game's first frame (no geometry yet: ignored, but counted).
    mv::frame(mv::Geometry{});

    // The game's eye-atlas colour and depth: the room slice, GetDesc still one.
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kAtlasW,
                           kEye,
                           1,
                           1,
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> colour, depth, vb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&colour));
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    const D3D12_CLEAR_VALUE dc{DXGI_FORMAT_D32_FLOAT, {1.0f, 0}};
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                      IID_PPV_ARGS(&depth));
    check(colour && depth && mv::count(mv::kRoomTextures) == 2 && colour->GetDesc().DepthOrArraySize == 1 &&
              depth->GetDesc().DepthOrArraySize == 1,
          "service: the atlas colour and depth made with a room slice; their GetDesc answers one layer");
    {  // Our own textures (the compositor's outer copy: an atlas-size colour texture) never become room textures
        const D3D12_RESOURCE_DESC od = colour->GetDesc();
        const uint64_t rooms0 = mv::count(mv::kRoomTextures);
        ComPtr<ID3D12Resource> ours, game;
        {
            const mv::OwnScope own;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&ours));
        }
        const bool oursNot = ours && mv::count(mv::kRoomTextures) == rooms0;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&game));
        const bool gameRoom = game && mv::count(mv::kRoomTextures) == rooms0 + 1;
        std::printf("d3d12 multiview gate F1b own textures: ours_room=%d -> %s\n", oursNot ? 0 : 1,
                    oursNot ? "PASS" : "CHECK (our texture became a room)");
        std::printf("d3d12 multiview gate F1b own textures control: the same texture made by the game, room=%d -> %s\n",
                    gameRoom ? 1 : 0, gameRoom ? "FAIL as it must" : "CHECK (not a room)");
        check(oursNot && gameRoom, "service: a texture made in our own scope is never a room texture (the game's is)");
    }

    const float verts[8] = {-0.5f, -0.5f, -0.5f, 0.0f, 0.0f, -0.5f, 0.0f, 0.0f};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 sizeof(verts),
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&vb));
    void* p = nullptr;
    vb->Map(0, nullptr, &p);
    std::memcpy(p, verts, sizeof(verts));
    vb->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart(),
                                      dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rv{};  // as a game makes them: Texture2D views
    rv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    r.device->CreateRenderTargetView(colour.Get(), &rv, rtv);
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    r.device->CreateDepthStencilView(depth.Get(), &dv, dsv);

    check(mv::session(r.device.Get(), r.queue.Get()), "service: the session started");
    // Stage 1 reaches slice 1 through views proven on NVIDIA (and WARP): on any other adapter it stays off. WARP isn't
    // NVIDIA: off until the tests' override.
    const bool gatedOff = !mv::post_on();
    mv::post_any_adapter(true);
    const bool overrideOn = mv::post_on();
    std::printf("d3d12 multiview gate F1b adapter: warp_held_off=%d override_on=%d -> %s\n", gatedOff ? 1 : 0,
                overrideOn ? 1 : 0, gatedOff && overrideOn ? "PASS" : "CHECK (see the FAIL lines)");
    check(gatedOff && overrideOn,
          "post: stage 1 held off on an adapter that isn't NVIDIA's (WARP), on when overridden");
    check(errors("setup") == 0,
          "service: no debug layer error making the room, its views, the root signature, the twin");
    // The screen and sky sections first (the service's gates below turn doubling off for the session at their end).
    // (four parts: each its own process; the stages as each left them)
    if (section("screen-masks")) screen_mask_checks(r, errors), mv::set_stages(0, true), mv::set_post_chain(true);
    if (section("screen-ao")) ao_dispatch_checks(r, errors), mv::set_stages(0, true), mv::set_post_chain(true);
    if (section("screen-tiles")) screen_tile_checks(r, errors), mv::set_stages(0, true), mv::set_post_chain(true);
    if (section("screen-reads")) screen_read_checks(r, errors), mv::set_stages(0, true), mv::set_post_chain(true);
    sky_eye_run_checks(r, errors);  // (its own sections)
    mv::set_stages(0, true);
    mv::set_post_chain(true);
    if (!section("service")) return true;
#include "multiview/service_first_pass_focus_sizes.inl"
#include "multiview/service_focus_groups_mix.inl"
#include "multiview/service_focus_groups_putback.inl"
#include "multiview/service_focus_groups_keep_reasons.inl"
#include "multiview/service_focus_texture_sets.inl"
#include "multiview/service_switches_rooms_census.inl"
#include "multiview/service_focus_cases_twin_cache.inl"
#include "multiview/service_instancing_culling_setup.inl"
#include "multiview/service_culling_split.inl"
#include "multiview/service_culling_guards.inl"
#include "multiview/service_live_slice1.inl"
#include "multiview/service_live_slice1_msaa.inl"
#include "multiview/service_focus_textures_msaa.inl"
#include "multiview/service_culling_chain_setup.inl"
#include "multiview/service_culling_chain_frames.inl"
#include "multiview/service_ei_batch_msaa_copy.inl"
#include "multiview/service_post_setup.inl"
#include "multiview/service_post_final_pass.inl"
#include "multiview/service_focus_aa_redraw_cases.inl"
#include "multiview/service_post_freshness_chain_off.inl"
#include "multiview/service_focus_aa_fixture.inl"
#include "multiview/service_focus_aa_fxaa_quality.inl"
#include "multiview/service_focus_quality_hold.inl"
#include "multiview/service_focus_textures_tonemap_oit.inl"
#include "multiview/service_composite_views_upscaler.inl"
#include "multiview/service_ace_frame_freshness_dlss.inl"
#include "multiview/service_dlss_per_eye_lifetimes.inl"
    // All or none, in the service: (1) doubling on, a stereo pipeline made just now and drawn at once: its twin is made
    // (or waited for) on the drawing thread, the draw doubled, the eyes never mixed; (2) a stereo pipeline whose twin
    // is refused, drawn into the room targets: doubling off for the session from the next frame, every eye the game's.
    {
        focus_textures_cases();
        const auto settle = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::doubling_counts().pending > 0 && std::chrono::steady_clock::now() < settle)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));  // (the launch-cost pipelines' twins)
        mv::frame_from(g, 1.0, 0);
        mv::frame_from(g, 1.0, 0);
        const bool onBefore = mv::doubling_on();
        constexpr char kFreshVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, 0.5, 1.0);
    o.inst = (id >> 1) * 3u;
    o.vp = id & 1;
    return o;
})";
        const auto fvs = dxil::compile_hlsl(kFreshVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC fd = pd;
        fd.VS = {fvs.data(), fvs.size()};
        const mv::DoublingCounts c0 = mv::doubling_counts();
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        ComPtr<ID3D12PipelineState> fresh;
        r.device->CreateGraphicsPipelineState(&fd, IID_PPV_ARGS(&fresh));
        ComPtr<ID3D12PipelineState> keep = pso;
        pso = fresh;
        record(true);
        pso = keep;
        const mv::DoublingCounts c1 = mv::doubling_counts();
        const int freshEyes = wrong_eyes(), freshFocus = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
        const bool waited = onBefore && mv::count(mv::kDoubledDraws) == d0 + 1 && c1.twinWaits == c0.twinWaits + 1 &&
                            c1.mixed == c0.mixed && freshEyes == 0 && freshFocus == 0 && errors("twin now") == 0;
        std::printf(
            "d3d12 multiview gate F1 all or none, a new pipeline: on=%d doubled=%llu waits=%llu mixed=%llu eyes=%d "
            "focus=%d -> %s\n",
            onBefore, static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - d0),
            static_cast<unsigned long long>(c1.twinWaits - c0.twinWaits),
            static_cast<unsigned long long>(c1.mixed - c0.mixed), freshEyes, freshFocus,
            waited ? "PASS" : "CHECK (see the FAIL lines)");
        check(waited, "all or none: a stereo pipeline made while doubling is on gets its twin at its first draw");
        mv::frame_from(g, 1.0, 0);
        // (2): a stereo VS that writes SV_RenderTargetArrayIndex already: its twin refused.
        constexpr char kTakenVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; uint rt : SV_RenderTargetArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, 0.5, 1.0);
    o.vp = id & 1;
    o.rt = 0;
    return o;
})";
        const auto tvs = dxil::compile_hlsl(kTakenVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC td2 = pd;
        td2.VS = {tvs.data(), tvs.size()};
        const uint64_t refused0 = mv::count(mv::kTwinsRefused);
        ComPtr<ID3D12PipelineState> taken;
        r.device->CreateGraphicsPipelineState(&td2, IID_PPV_ARGS(&taken));
        const auto by2 = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (mv::count(mv::kTwinsRefused) == refused0 && std::chrono::steady_clock::now() < by2)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const mv::DoublingCounts c2 = mv::doubling_counts();
        pso = taken;
        record(true);
        pso = keep;
        const mv::DoublingCounts c3 = mv::doubling_counts();
        mv::frame_from(g, 1.0, 0);
        const bool offNow = !mv::doubling_on();
        const uint64_t d1 = mv::count(mv::kDoubledDraws);
        record(true);  // (the game's pipeline with a twin ready: drawn as the game made it, eyes right)
        const int offEyes = wrong_eyes();
        mv::frame_from(g, 1.0, 0);
        const bool sessionOff = offNow && !mv::doubling_on() && c3.sessionOff && c3.mixed == c2.mixed + 1 &&
                                mv::count(mv::kDoubledDraws) == d1 && offEyes == 0 && errors("session off") == 0;
        std::printf(
            "d3d12 multiview gate F1 all or none, a refused twin drawn: mixed=%llu session_off=%d then doubled=%llu "
            "eyes=%d -> %s\n",
            static_cast<unsigned long long>(c3.mixed - c2.mixed), c3.sessionOff ? 1 : 0,
            static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - d1), offEyes,
            sessionOff ? "PASS" : "CHECK (see the FAIL lines)");
        check(sessionOff,
              "all or none: a refused twin drawn into the room targets turns doubling off for the "
              "session, every stereo draw then the game's");
    }
    std::printf(
        "d3d12 multiview gate F1a: roots=%llu rooms=%llu twins=%llu doubled=%llu eyes_wrong=%d focus_wrong=%d cache=%s "
        "-> %s\n",
        static_cast<unsigned long long>(mv::count(mv::kRootsAppended)),
        static_cast<unsigned long long>(mv::count(mv::kRoomTextures)),
        static_cast<unsigned long long>(mv::count(mv::kTwinsMade)),
        static_cast<unsigned long long>(mv::count(mv::kDoubledDraws)), wrongEyes, wrongFocus,
        t.fromCache ? "hit" : "miss",
        wrongEyes == 0 && wrongFocus == 0 && t.fromCache ? "PASS" : "CHECK (see the FAIL lines)");
    return true;
}

}  // namespace mv12test
