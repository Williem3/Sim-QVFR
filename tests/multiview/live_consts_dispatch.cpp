// The live eyes gates for constants and compute dispatches.
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// Live eyes' constants (d3d12_multiview_live_consts.h) through the real hooks: a stereo pass whose pixel shader turns
// SV_Position into the eye's uv with a game's constants (b1, a root CBV: 1 / eye size at 0.zw, the eye's half width at
// 1.x, 2.x a value no rule names), written into an upload buffer after the list is recorded (as a game may: the copy
// must be made on the GPU where the draw reads them). At 100%, 75% and 50%: the eyes equal to what a game of that eye
// size draws (uv = (x + 0.5) / w); the focus image byte-identical to the launch size's; at 100% nothing copied or bound.
// Controls: the rules cleared (the eyes read the launch size's constants: wrong), and the focus twins given the
// patched copy (the focus image changes).
constexpr char kLivePixel[] = R"(
cbuffer Pass : register(b1) { float4 r0; float4 r1; float4 r2; };
float4 main(float4 pos : SV_Position) : SV_Target {
    const float x = pos.x >= r1.x ? pos.x - r1.x : pos.x;
    return float4(x * r0.z, pos.y * r0.w, r2.x, 1.0);
})";
void live_consts_gate(Run& r, ID3D12Resource* colour, D3D12_CPU_DESCRIPTOR_HANDLE rtv, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                      ID3D12Resource* vb, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, 4};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[1].Descriptor = {1, 0};
    const std::vector<uint8_t> rootBlob =
        serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    std::string err;
    const auto vs = dxil::compile_hlsl(kStereoVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    const auto ps = dxil::compile_hlsl(kLivePixel, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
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
    mv::live_eyes_for_tests(true);  // (before the pipeline: its shaders are noted as made)
    const uint64_t twins0 = mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused);
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == twins0 &&
           std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    // The game's constants: an upload buffer written after the list is recorded, before it is executed.
    const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> cb;
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    auto pass = [&]() {
        float* mapped = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        std::memset(mapped, 0, 256);  // (stale until after recording)
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());
        const float clear[4] = {-1, -1, -1, -1};
        r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        r.list->SetGraphicsRootSignature(root.Get());
        const float shift[4] = {};
        r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
        r.list->SetGraphicsRootConstantBufferView(1, cb->GetGPUVirtualAddress());
        D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                               {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        D3D12_RECT s[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        r.list->RSSetScissorRects(2, s);
        r.list->RSSetViewports(2, v);
        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), 32, 8};
        r.list->IASetVertexBuffers(0, 1, &vbv);
        r.list->DrawInstanced(4, 2, 0, 0);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {colour, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        const float rows[12] = {0, 0, 1.0f / kEye, 1.0f / kEye, float(kEye), 0, 0, 0, 0.75f, 0, 0, 0};
        std::memcpy(mapped, rows, sizeof(rows));  // (the values the draw reads: written now)
        cb->Unmap(0, nullptr);
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    // The eyes against a game of eye size w x h: uv in the triangle, -1 elsewhere in the region, 0 outside it.
    auto wrong_eyes = [&](UINT w, UINT h, bool outsideZero) {
        const std::vector<float> eyes = read_slice(r, colour, 0);
        int wrong = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &eyes[(y * kAtlasW + x) * 4];
                if (x >= 2 * w || y >= h) {
                    wrong += outsideZero && c[0] != 0.0f ? 1 : 0;
                    continue;
                }
                const UINT lx = x % w;
                const bool in = lx >= w / 4 && lx < w / 2 && y >= h / 2 && y < h * 3 / 4;
                wrong +=
                    (in ? close_to(c[0], (lx + 0.5) / w, 1e-5) && close_to(c[1], (y + 0.5) / h, 1e-5) && c[2] == 0.75f
                        : c[0] == -1.0f)
                        ? 0
                        : 1;
            }
        return wrong;
    };
    auto focus_image = [&]() {
        ID3D12Resource* img = nullptr;
        D3D12_RESOURCE_STATES st{};
        std::vector<uint8_t> px;
        UINT w = 0, h = 0;
        if (mv::debug_image(img, st) && img) px = read_sub0(r, img, st, 4, w, h);
        return px;
    };
    mv::LiveRule rule;
    rule.stage = mv::kLiveStagePs;
    rule.shader = mv::live_hash(ps.data(), ps.size());
    rule.reg = 1;
    rule.rows = 3;
    std::vector<mv::LiveRule> rules;
    rule.row = 0, rule.components = 4, rule.op = mv::kLiveInvX;
    rules.push_back(rule);
    rule.components = 8, rule.op = mv::kLiveInvY;
    rules.push_back(rule);
    rule.row = 1, rule.components = 1, rule.op = mv::kLiveScaleX;
    rules.push_back(rule);
    const int taken = mv::set_live_constants(rules);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    uint64_t c0 = 0, b0 = 0, c1 = 0, b1 = 0;
    // The launch size: the reference focus image; nothing copied, nothing bound. Density 3 (96 a focus view past the
    // 64 eye): focus textures made, every stereo draw split into the eyes' call and the focus views' (a few frames
    // first: the set made).
    mv::set_eye_region(1, 1);
    for (int i = 0; i < 4; ++i) {
        mv::frame_from(g, 3.0, 0);
        pass();
        mv::frame_from(g, 3.0, 0);
        focus_image();
    }
    mv::frame_from(g, 3.0, 0);
    mv::live_consts_counts(c0, b0);
    pass();
    mv::live_consts_counts(c1, b1);
    const int launchWrong = wrong_eyes(kEye, kEye, false);
    mv::frame_from(g, 3.0, 0);
    const std::vector<uint8_t> launchFocus = focus_image();
    const bool idle = c1 == c0 && b1 == b0;
    std::printf(
        "d3d12 multiview gate live-consts 100%%: rules taken=%d, eyes wrong=%d, copies=%llu bound=%llu, focus image "
        "%zu bytes -> %s\n",
        taken, launchWrong, static_cast<unsigned long long>(c1 - c0), static_cast<unsigned long long>(b1 - b0),
        launchFocus.size(), taken == 3 && launchWrong == 0 && idle && !launchFocus.empty() ? "PASS" : "CHECK");
    check(taken == 3 && launchWrong == 0 && idle && !launchFocus.empty(),
          "live constants: at the launch size the eyes as before, nothing copied or bound");
    errors("live constants at 100%");
    {  // The census of draws at the launch size: the stereo pixel shader with no rule (rules for another shader only):
        // off, not named (the control); on, named once, the eyes as drawn, no hold.
        mv::LiveRule other = rule;
        other.shader = 0x5555;
        mv::set_live_constants({other});
        char pneedle[64];
        std::snprintf(pneedle, sizeof(pneedle), "census: would hold: ps %016llx",
                      static_cast<unsigned long long>(rule.shader));
        mv::set_live_census(false);
        mv::frame_from(g, 3.0, 0);
        pass();
        const bool offNamed = !log_last_here(pneedle).empty();
        mv::set_live_census(true);
        mv::frame_from(g, 3.0, 0);
        pass();
        const bool named = !log_last_here(pneedle).empty();
        const int cwrong = wrong_eyes(kEye, kEye, false);
        mv::frame_from(g, 3.0, 0);
        const bool cok = named && cwrong == 0 && mv::live_eyes_state().hold == 0;
        std::printf("d3d12 multiview gate live-census draws: at the launch size, named=%d, eyes wrong=%d -> %s\n",
                    named ? 1 : 0, cwrong, cok ? "PASS" : "CHECK");
        check(cok, "live census: a draw that would hold named at the launch size, nothing drawn changed");
        std::printf("d3d12 multiview gate live-census draws control: the census off, named=%d -> %s\n",
                    offNamed ? 1 : 0, !offNamed ? "FAIL as it must" : "CHECK");
        check(!offNamed, "live census: the control: off, no draw is named");
        mv::set_live_census(false);
        mv::set_live_constants(rules);
        mv::frame_from(g, 3.0, 0);
        pass();
    }
    bool allOk = true;
    for (const double share : {0.75, 0.5}) {
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, share, share);
        mv::set_eye_region(share, share);
        mv::frame_from(g, 3.0, 0);
        mv::live_consts_counts(c0, b0);
        pass();
        mv::live_consts_counts(c1, b1);
        const int wrong = wrong_eyes(le.w, le.h, true);
        mv::frame_from(g, 3.0, 0);
        const std::vector<uint8_t> focus = focus_image();
        const bool same = focus == launchFocus;
        const int errs = errors("live constants");
        const bool ok = wrong == 0 && same && c1 - c0 == 1 && b1 > b0 && errs == 0;
        allOk = allOk && ok;
        std::printf(
            "d3d12 multiview gate live-consts %.0f%%: eyes %ux%u wrong=%d against a game of that size, focus image "
            "byte-identical=%d, copies=%llu eye calls patched=%llu, debug errors=%d -> %s\n",
            share * 100, le.w, le.h, wrong, same ? 1 : 0, static_cast<unsigned long long>(c1 - c0),
            static_cast<unsigned long long>(b1 - b0), errs, ok ? "PASS" : "CHECK");
        check(ok, "live constants: the eyes drawn with the region's constants, the focus image unchanged");
    }
    // A constant buffer made while live eyes were off (its allocation not known): our patch would read p.rows rows at
    // its address with nothing to bound them, so the launch size holds, named. Control: the buffer seen made goes live
    // (the hold is the unknown allocation's; the patch before read any address unbounded).
    {
        mv::live_eyes_for_tests(false);
        ComPtr<ID3D12Resource> unseen;
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&unseen));
        mv::live_eyes_for_tests(true);
        ComPtr<ID3D12Resource> seen = cb;
        cb = unseen;
        mv::set_eye_region(0.75, 0.75);  // (a new share: earlier holds tried again)
        mv::frame_from(g, 3.0, 0);
        pass();
        mv::frame_from(g, 3.0, 0);
        pass();
        const bool named = !log_last_here("its constant buffer's allocation isn't known").empty();
        const int heldWrong = wrong_eyes(kEye, kEye, false);
        mv::frame_from(g, 3.0, 0);
        focus_image();
        cb = seen;
        mv::set_eye_region(0.5, 0.5);
        mv::frame_from(g, 3.0, 0);
        pass();
        mv::frame_from(g, 3.0, 0);
        pass();
        const int seenWrong = wrong_eyes(kEye / 2, kEye / 2, false);
        mv::frame_from(g, 3.0, 0);
        focus_image();
        const bool bOk = named && heldWrong == 0;
        std::printf(
            "d3d12 multiview gate live-consts bounds: a buffer not seen made: held named=%d, eyes at the launch size "
            "wrong=%d -> %s\n",
            named ? 1 : 0, heldWrong, bOk ? "PASS" : "CHECK");
        check(bOk, "live constants: a constant buffer whose allocation isn't known holds the launch size, named");
        std::printf(
            "d3d12 multiview gate live-consts bounds control: the buffer seen made, eyes live 32x32 wrong=%d -> %s\n",
            seenWrong, seenWrong == 0 ? "FAIL as it must" : "CHECK");
        check(seenWrong == 0, "live constants: the control: a known buffer is patched (the hold was the bound's)");
        errors("live constants bounds");
    }
    // Control 1: no rules at 50%: the eyes read the launch size's constants (uv over twice the width: wrong).
    mv::set_live_constants({});
    mv::frame_from(g, 3.0, 0);
    pass();
    const int noRules = wrong_eyes(kEye / 2, kEye / 2, true);
    mv::frame_from(g, 3.0, 0);
    focus_image();
    std::printf("d3d12 multiview gate live-consts control: no rules at 50%%, eyes wrong=%d -> %s\n", noRules,
                noRules > 0 ? "FAIL as it must" : "CHECK");
    check(noRules > 0, "live constants: the control: without the rules the eyes are wrong");
    // Control 2: the focus twins given the patched copy too: the focus image is no longer the launch size's.
    mv::set_live_constants(rules);
    mv::live_consts_control(true);
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::frame_from(g, 3.0, 0);
    const std::vector<uint8_t> patchedFocus = focus_image();
    mv::live_consts_control(false);
    const bool differs = !patchedFocus.empty() && patchedFocus != launchFocus;
    std::printf(
        "d3d12 multiview gate live-consts control: the focus twins read the patched copy, focus image "
        "differs=%d -> %s\n",
        differs ? 1 : 0, differs ? "FAIL as it must" : "CHECK");
    check(differs, "live constants: the control: the focus given the patched copy is no longer the launch size's");
    errors("live constants controls");
    // Density 1 (the focus views fit slice 1: without a set, eyes and focus views are one call, one constant buffer):
    // the live region asks for the focus textures anyway; the region is decided after comp_frame, so the frame that
    // makes the set already draws the eyes live with their own constants. Control: the region decided before
    // comp_frame (the order before) holds that first frame at the launch size (the region's reference wrong).
    auto start_small = [&](bool oldOrder, int& firstWrong, int& firstLaunch, mv::Geometry& first) {
        mv::live_order_old_for_tests(oldOrder);
        mv::set_eye_region(1, 1);
        mv::set_focus_textures(false);  // (the set dropped first: density 1 starts without one)
        mv::frame_from(g, 1.0, 0);
        pass();
        mv::set_focus_textures(true);
        mv::set_eye_region(0.75, 0.75);  // (a new share: a hold before is tried again)
        mv::frame_from(g, 1.0, 0);
        pass();
        mv::geometry_latest(first);
        firstWrong = wrong_eyes(48, 48, true), firstLaunch = wrong_eyes(kEye, kEye, false);
    };
    mv::set_live_constants(rules);
    int firstWrong = -1, firstLaunch = -1;
    mv::Geometry first;
    start_small(false, firstWrong, firstLaunch, first);
    int liveWrong = -1;
    for (int i = 0; i < 4 && liveWrong != 0; ++i) {  // (outside: the pass's own full clear after the first frame)
        mv::frame_from(g, 1.0, 0);
        pass();
        liveWrong = wrong_eyes(48, 48, false);
    }
    const bool asked = !log_last_here("focus textures asked for the live region").empty();
    const bool smallOk = firstWrong == 0 && first.liveW == 48 && first.companion && liveWrong == 0 && asked;
    std::printf(
        "d3d12 multiview gate live-consts small focus: density 1, the frame that makes the set live %ux%u "
        "companion=%d wrong=%d, the frames after wrong=%d, set asked for the region=%d -> %s\n",
        first.liveW, first.liveH, first.companion ? 1 : 0, firstWrong, liveWrong, asked ? 1 : 0,
        smallOk ? "PASS" : "CHECK");
    check(smallOk, "live constants: a focus that fits slice 1 gets focus textures for the live region, live at once");
    // The set in use refused (as a reader's refusal drops it in comp_frame): that frame's region is the launch size,
    // never a live region without its set. Control: the order before gives that frame a live region with no set.
    mv::focus_textures_refuse_for_tests("the tests' refusal");
    mv::frame_from(g, 1.0, 0);
    mv::Geometry dropped;
    mv::geometry_latest(dropped);
    pass();
    const bool dropSaid =
        !log_last_here("the focus textures for the live region aren't made: the tests' refusal").empty();
    const bool dropOk = dropped.liveW == 0 && !dropped.companion && dropSaid && wrong_eyes(kEye, kEye, false) == 0;
    std::printf(
        "d3d12 multiview gate live-order drop: the set refused, that frame live %ux%u companion=%d, named=%d -> %s\n",
        dropped.liveW, dropped.liveH, dropped.companion ? 1 : 0, dropSaid ? 1 : 0, dropOk ? "PASS" : "CHECK");
    check(dropOk, "live eyes: a frame whose set comp_frame drops draws the eyes at the launch size");
    int oldWrong = -1, oldLaunch = -1;
    mv::Geometry oldFirst;
    start_small(true, oldWrong, oldLaunch, oldFirst);
    for (int i = 0; i < 4; ++i) {  // (the set in use again, live)
        mv::frame_from(g, 1.0, 0);
        pass();
    }
    mv::focus_textures_refuse_for_tests("the tests' refusal");
    mv::frame_from(g, 1.0, 0);
    mv::Geometry oldDrop;
    mv::geometry_latest(oldDrop);
    pass();
    mv::live_order_old_for_tests(false);
    const bool oldBroken =
        oldFirst.liveW == 0 && oldWrong > 0 && oldLaunch == 0 && oldDrop.liveW != 0 && !oldDrop.companion;
    std::printf(
        "d3d12 multiview gate live-order control: the region before comp_frame: the set's first frame live %ux%u "
        "(region wrong=%d), the refused frame live %ux%u companion=%d -> %s\n",
        oldFirst.liveW, oldFirst.liveH, oldWrong, oldDrop.liveW, oldDrop.liveH, oldDrop.companion ? 1 : 0,
        oldBroken ? "FAIL as it must" : "CHECK");
    check(oldBroken, "live eyes: the control: the order before decides the region with last frame's set");
    // Focus quality at a share too small for any mode (50% of a 24 focus: 12 px) with the live region asked: the set is
    // still made for the region (the eyes live, the menu not stuck at "Starting"). Control: the need before (the live
    // region left out) waits for a set that never comes.
    mv::focus_upscale_gate_open_for_tests(true);
    auto too_small = [&](bool old, mv::Geometry& now, int& hold) {
        mv::focus_too_small_old_for_tests(old);
        mv::set_eye_region(1, 1);
        mv::set_focus_textures(false);
        mv::frame_from(g, 1.0, 0);
        pass();
        mv::set_focus_textures(true);
        mv::set_eye_region(0.75, 0.75);
        mv::Geometry x = g;
        x.renderScale = 0.5f;
        for (int i = 0; i < 4; ++i) {
            mv::frame_from(x, 0.75, 0);  // (density 0.75: a 24-pixel focus)
            pass();
        }
        mv::geometry_latest(now);
        hold = mv::live_eyes_state().hold;
        mv::focus_too_small_old_for_tests(false);
    };
    mv::Geometry tiny, tinyOld;
    int smallHold = -1, smallOldHold = -1;
    too_small(false, tiny, smallHold);
    const int smallEyes = wrong_eyes(48, 48, false);
    too_small(true, tinyOld, smallOldHold);
    mv::focus_upscale_gate_open_for_tests(false);
    const bool tsOk = tiny.liveW == 48 && tiny.companion && smallHold == 0 && smallEyes == 0;
    std::printf(
        "d3d12 multiview gate live-quality too small: 50%% of a 24 focus (no mode takes it) + 75%% live: live %ux%u "
        "companion=%d hold=%d eyes wrong=%d -> %s\n",
        tiny.liveW, tiny.liveH, tiny.companion ? 1 : 0, smallHold, smallEyes, tsOk ? "PASS" : "CHECK");
    check(tsOk, "live eyes: a too-small focus quality share still makes the set the live region wants");
    const bool tsOld = tinyOld.liveW == 0 && smallOldHold == static_cast<int>(mv::LiveHold::kWaitSet);
    std::printf(
        "d3d12 multiview gate live-quality too small control: the need before, live %ux%u hold=%d (waiting for a "
        "set) -> %s\n",
        tinyOld.liveW, tinyOld.liveH, smallOldHold, tsOld ? "FAIL as it must" : "CHECK");
    check(tsOld, "live eyes: the control: the need before leaves the live region waiting");
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::frame_from(g, 3.0, 0);
    focus_image();
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    log_print("d3d12 multiview: live eyes:", 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
    (void)allOk;
}

// Live eyes' dispatches: a by-pixel compute pass over a room texture (8x8 threads, each writes (id + 0.5) x rcpSize,
// its 1 / size from a root CBV the rules patch), at 100%, 75% and 50%: inside the region what a game of that eye size
// writes, the groups cut (outside the region left as it was: the sentinel). Controls: the cut off (no rules: every
// group runs, outside written over); a dispatch that writes a room with no rule holds the launch size.
constexpr char kLiveCompute[] = R"(
cbuffer Pass : register(b0) { float4 rcpSize; };
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
    dst[id] = float4((id.x + 0.5) * rcpSize.x, (id.y + 0.5) * rcpSize.y, 0.0, 1.0);
})";
void live_dispatch_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].Descriptor = {0, 0};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &range};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    std::string err;
    const auto cs = dxil::compile_hlsl(kLiveCompute, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 kAtlasW,
                                 kEye,
                                 1,
                                 1,
                                 DXGI_FORMAT_R32G32B32A32_FLOAT,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> tex, cb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&tex));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    ComPtr<ID3D12DescriptorHeap> heap, cpuHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpuHeap));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    r.device->CreateUnorderedAccessView(tex.Get(), nullptr, &uv, heap->GetCPUDescriptorHandleForHeapStart());
    r.device->CreateUnorderedAccessView(tex.Get(), nullptr, &uv, cpuHeap->GetCPUDescriptorHandleForHeapStart());
    auto pass = [&]() {
        float* mapped = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        r.list->SetDescriptorHeaps(1, heaps);
        const float sentinel[4] = {-2, -2, -2, -2};
        r.list->ClearUnorderedAccessViewFloat(heap->GetGPUDescriptorHandleForHeapStart(),
                                              cpuHeap->GetCPUDescriptorHandleForHeapStart(), tex.Get(), sentinel, 0,
                                              nullptr);
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = tex.Get();
        r.list->ResourceBarrier(1, &ub);
        r.list->SetComputeRootSignature(root.Get());
        r.list->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress());
        r.list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
        r.list->ResourceBarrier(1, &ub);
        r.list->Close();
        const float rcp[4] = {1.0f / kAtlasW, 1.0f / kEye, 0, 0};
        std::memcpy(mapped, rcp, sizeof(rcp));
        cb->Unmap(0, nullptr);
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    // Inside the region (2w x h): a game of eye size w x h; outside: the sentinel (not run) unless `outsideAny`.
    auto wrong_at = [&](UINT w, UINT h, bool outsideAny) {
        const std::vector<float> px = read_slice(r, tex.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        int wrong = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &px[(y * kAtlasW + x) * 4];
                if (x >= 2 * w || y >= h) {
                    wrong += outsideAny || c[0] == -2.0f ? 0 : 1;
                    continue;
                }
                wrong += close_to(c[0], (x + 0.5) / (2.0 * w), 1e-5) && close_to(c[1], (y + 0.5) / h, 1e-5) ? 0 : 1;
            }
        return wrong;
    };
    mv::LiveRule rule;
    rule.stage = mv::kLiveStageCs;
    rule.shader = mv::live_hash(cs.data(), cs.size());
    rule.rows = 1;
    std::vector<mv::LiveRule> rules;
    rule.components = 1, rule.op = mv::kLiveInvX;
    rules.push_back(rule);
    rule.components = 2, rule.op = mv::kLiveInvY;
    rules.push_back(rule);
    mv::set_live_constants(rules);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    for (const double share : {1.0, 0.75, 0.5}) {
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, share, share);
        const UINT w = le.on() ? le.w : kEye, h = le.on() ? le.h : kEye;
        mv::set_eye_region(share, share);
        mv::frame_from(g, 3.0, 0);
        uint64_t c0 = 0, b0 = 0, c1 = 0, b1 = 0;
        mv::live_consts_counts(c0, b0);
        pass();
        mv::live_consts_counts(c1, b1);
        const int wrong = wrong_at(w, h, false);
        const int errs = errors("live dispatch");
        const bool ok = wrong == 0 && errs == 0 && (share < 1.0 ? c1 - c0 == 1 : c1 == c0 && b1 == b0);
        std::printf(
            "d3d12 multiview gate live-dispatch %.0f%%: region %ux%u of each eye, wrong=%d (outside not run), "
            "copies=%llu, "
            "debug errors=%d -> %s\n",
            share * 100, w, h, wrong, static_cast<unsigned long long>(c1 - c0), errs, ok ? "PASS" : "CHECK");
        check(ok, "live dispatch: groups cut to the region, its constants the region's, outside untouched");
    }
    // Control: no rules at 50%: every group runs with the launch size's constants (outside written, inside wrong).
    mv::set_live_constants({});
    mv::frame_from(g, 3.0, 0);
    pass();
    const int noRules = wrong_at(kEye / 2, kEye / 2, false);
    std::printf("d3d12 multiview gate live-dispatch control: no rules at 50%%, wrong=%d -> %s\n", noRules,
                noRules > 0 ? "FAIL as it must" : "CHECK");
    check(noRules > 0, "live dispatch: the control: without rules the pass runs at the launch size");
    // A rule for another shader only (the post stage on: it finds the room the dispatch writes): this pass has none,
    // so the launch size from the next frame on (the composed frame's region back to 1).
    rule.shader = 0x1234;
    mv::set_live_constants({rule});
    mv::set_stages(mv::kStagePost, true);
    mv::set_eye_region(0.75, 0.75);
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::frame_from(g, 3.0, 0);
    pass();
    ID3D12Resource* img = nullptr;
    D3D12_RESOURCE_STATES ist{};
    mv::frame_from(g, 3.0, 0);
    mv::debug_image(img, ist);
    float fx = 0, fy = 0;
    const bool live = mv::drawn_eye_region(fx, fy);
    const bool named = !log_last_here("a dispatch with no rule writes a room texture").empty();
    std::printf(
        "d3d12 multiview gate live-dispatch unknown: a room written with no rule: named=%d, the composed region "
        "live=%d "
        "(%.2f) -> %s\n",
        named ? 1 : 0, live ? 1 : 0, fx, !live && named ? "PASS" : "CHECK");
    check(!live && named, "live dispatch: a pass with no rule that writes a room holds the launch size");
    // A room written by compute, cleared outside the region (the post stage finds the rooms a dispatch writes): the
    // first live frame at 50% leaves 0 outside (the sentinel the pass starts from wiped), the next frame at the same
    // region leaves the sentinel (cleared once per region). Control: that second frame's outside isn't 0.
    rules.pop_back();  // (the rule for another shader gone: this pass's own rules back)
    rule.shader = mv::live_hash(cs.data(), cs.size());
    rule.components = 1, rule.op = mv::kLiveInvX;
    std::vector<mv::LiveRule> own{rule};
    rule.components = 2, rule.op = mv::kLiveInvY;
    own.push_back(rule);
    mv::set_live_constants(own);
    mv::set_eye_region(0.5, 0.5);
    mv::frame_from(g, 3.0, 0);
    pass();
    auto outside = [&](float want) {
        const std::vector<float> px = read_slice(r, tex.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        int wrong = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x)
                if (x >= kEye || y >= kEye / 2) wrong += px[(y * kAtlasW + x) * 4] == want ? 0 : 1;
        return wrong;
    };
    for (int i = 0; i < 3 && outside(0.0f) != 0; ++i) {  // (a new region: the first frame it runs live)
        mv::set_eye_region(0.75, 0.75);
        mv::frame_from(g, 3.0, 0);
        pass();
        mv::set_eye_region(0.5, 0.5);
        mv::frame_from(g, 3.0, 0);
        pass();
    }
    const int firstOutside = outside(0.0f), firstInside = wrong_at(kEye / 2, kEye / 2, true);
    mv::frame_from(g, 3.0, 0);
    pass();
    const int againSentinel = outside(-2.0f);
    const int uavErrs = errors("live compute clear");
    const bool cleared = firstOutside == 0 && firstInside == 0 && againSentinel == 0 && uavErrs == 0;
    std::printf(
        "d3d12 multiview gate live-uav clear: first frame at 50%%, outside not 0=%d, inside wrong=%d, debug "
        "errors=%d -> %s\n",
        firstOutside, firstInside, uavErrs, cleared ? "PASS" : "CHECK");
    check(cleared, "live dispatch: a room written by compute cleared outside the region once per region");
    std::printf(
        "d3d12 multiview gate live-uav clear control: the next frame at the same region, outside 0 (cleared "
        "again)=%d -> %s\n",
        againSentinel == 0 ? 0 : 1, againSentinel == 0 ? "FAIL as it must" : "CHECK");
    check(againSentinel == 0, "live dispatch: the control: the same region isn't cleared again");
    mv::set_stages(0, true);
    errors("live dispatch controls");
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    log_print("d3d12 multiview: live eyes: shader", 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

// A pass that isn't an eye pass (ACE's environment mips, clouds: textures outside the eyes) under live eyes. With no
// rule it holds the launch size though it writes no room (the run's hold, the control), named once with its call; a
// WHOLE_GROUPS rule (groups as given, nothing patched) lets the region stay, the pass run whole with the game's
// constants; one that writes a room all the same holds, named, and holds still: a new share asked isn't tried again
// until the rules change. Control of the whole rule: KEEP alone cuts its groups by the share.
constexpr char kLiveNotEye[] = R"(
cbuffer Pass : register(b0) { float4 rcpSize; };
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
    dst[id] = float4((id.x + 0.5) * rcpSize.x, (id.y + 0.5) * rcpSize.y, 0.25, 1.0);
})";
void live_whole_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    constexpr UINT kW = 40, kH = 24;  // (no eye's or atlas's size at any scale: not a room, not eye-shaped)
    const int logAt = log_print("d3d12 multiview: live eyes", 1 << 30);  // (its lines printed when a rung fails)
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].Descriptor = {0, 0};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &range};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    std::string err;
    const auto cs = dxil::compile_hlsl(kLiveNotEye, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
    const uint64_t hash = mv::live_hash(cs.data(), cs.size());
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    auto texture = [&](UINT w, UINT h) {
        const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                     0,
                                     w,
                                     h,
                                     1,
                                     1,
                                     DXGI_FORMAT_R32G32B32A32_FLOAT,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ComPtr<ID3D12Resource> t;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&t));
        return t;
    };
    ComPtr<ID3D12Resource> env = texture(kW, kH), room = texture(kAtlasW, kEye), half = texture(kEye / 2, kEye / 2), cb;
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    ComPtr<ID3D12DescriptorHeap> heap, cpuHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpuHeap));
    const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ID3D12Resource* const target[3] = {env.Get(), room.Get(), half.Get()};  // (half: half an eye, not a room)
    for (UINT i = 0; i < 3; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE a = heap->GetCPUDescriptorHandleForHeapStart(),
                                    b = cpuHeap->GetCPUDescriptorHandleForHeapStart();
        a.ptr += i * step, b.ptr += i * step;
        r.device->CreateUnorderedAccessView(target[i], nullptr, &uv, a);
        r.device->CreateUnorderedAccessView(target[i], nullptr, &uv, b);
    }
    // One dispatch over all of `which` (0 the texture outside the eyes, 1 the room), the sentinel -2 cleared first;
    // `scoped`: inside the mod's scope of the game's upscaler call (live_upscaler_scope).
    bool scoped = false;
    auto pass = [&](UINT which) {
        const UINT w = which == 2 ? kEye / 2 : which ? kAtlasW : kW, h = which == 2 ? kEye / 2 : which ? kEye : kH;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = cpuHeap->GetCPUDescriptorHandleForHeapStart();
        gpu.ptr += which * step, cpu.ptr += which * step;
        float* mapped = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        r.list->SetDescriptorHeaps(1, heaps);
        const float sentinel[4] = {-2, -2, -2, -2};
        r.list->ClearUnorderedAccessViewFloat(gpu, cpu, target[which], sentinel, 0, nullptr);
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = target[which];
        r.list->ResourceBarrier(1, &ub);
        r.list->SetComputeRootSignature(root.Get());
        r.list->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress());
        r.list->SetComputeRootDescriptorTable(1, gpu);
        if (scoped) mv::live_upscaler_scope(r.list.Get(), true);  // (as a mod's hook around the game's upscaler)
        r.list->Dispatch(w / 8, h / 8, 1);
        if (scoped) mv::live_upscaler_scope(r.list.Get(), false);
        r.list->ResourceBarrier(1, &ub);
        r.list->Close();
        const float rcp[4] = {1.0f / w, 1.0f / h, 0, 0};
        std::memcpy(mapped, rcp, sizeof(rcp));
        cb->Unmap(0, nullptr);
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    // The texture outside the eyes as the game makes it at the launch size: every pixel its own uv.
    auto wrong_env = [&]() {
        const std::vector<float> px = read_slice(r, env.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        int wrong = 0;
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x) {
                const float* c = &px[(y * kAtlasW + x) * 4];  // (read_slice's rows: the atlas's pitch)
                wrong += close_to(c[0], (x + 0.5) / kW, 1e-6) && close_to(c[1], (y + 0.5) / kH, 1e-6) && c[2] == 0.25f
                             ? 0
                             : 1;
            }
        return wrong;
    };
    // Frames at `share` running `which` (the set for the live region made on the way), then the composed frame's
    // region: live or held.
    auto frames = [&](double share, UINT which) {
        mv::set_eye_region(share, share);
        for (int i = 0; i < 6; ++i) {
            mv::frame_from(g, 3.0, 0);
            pass(which);
        }
        mv::frame_from(g, 3.0, 0);
        const mv::LiveEyesState st = mv::live_eyes_state();  // (no focus image here: the frame's own region)
        return st.hold == 0 && st.liveW && st.liveW < st.launchW;
    };
    mv::LiveRule other;  // (rules given, none for this shader)
    other.stage = mv::kLiveStageCs;
    other.shader = 0x5678;
    other.rows = 1;
    mv::set_live_constants({other});
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    mv::set_stages(mv::kStagePost, true);
    // The census at the launch size (live periphery not asked): off, nothing named; on, the room pass named as one that
    // would hold (writes a room=1), the pass outside the eyes as let through; its output as the game's, no hold.
    {
        char cneedle[64], pneedle[80];
        std::snprintf(cneedle, sizeof(cneedle), "census: would hold: cs %016llx",
                      static_cast<unsigned long long>(hash));
        std::snprintf(pneedle, sizeof(pneedle), "census: no rule, let through: cs %016llx",
                      static_cast<unsigned long long>(hash));
        mv::set_eye_region(1, 1);
        mv::set_live_census(false);
        for (int i = 0; i < 2; ++i) {
            mv::frame_from(g, 3.0, 0);
            pass(1);
        }
        const bool offNamed = !log_last_here(cneedle).empty();
        mv::set_live_census(true);
        for (int i = 0; i < 2; ++i) {
            mv::frame_from(g, 3.0, 0);
            pass(1);
            pass(0);
        }
        mv::frame_from(g, 3.0, 0);
        const std::string cline = log_last_here(cneedle);
        const mv::LiveEyesState st = mv::live_eyes_state();
        const bool named =
            cline.find("writes a room=1") != std::string::npos && cline.find("dispatch 16x8x1") != std::string::npos;
        const bool passedNamed = !log_last_here(pneedle).empty();
        const int cwrong = wrong_env();
        const bool cok = named && passedNamed && cwrong == 0 && st.hold == 0 && !offNamed;
        std::printf(
            "d3d12 multiview gate live-census dispatch: at the launch size, the room pass named=%d, the pass outside "
            "the eyes named as let through=%d, output wrong=%d, hold=%d -> %s\n",
            named ? 1 : 0, passedNamed ? 1 : 0, cwrong, st.hold, cok ? "PASS" : "CHECK");
        check(cok, "live census: the verdicts named at the launch size, nothing drawn changed");
        std::printf("d3d12 multiview gate live-census dispatch control: the census off, named=%d -> %s\n",
                    offNamed ? 1 : 0, !offNamed ? "FAIL as it must" : "CHECK");
        check(!offNamed, "live census: the control: off, nothing is named");
        mv::set_live_census(false);
    }
    // No rule, a pass outside the eyes (it reads nothing, writes 40x24, all of it recorded): let through, the region
    // stays, the pass whole with the game's constants, named once with why it passed.
    const bool passLive = frames(0.75, 0);
    char needle[80];
    std::snprintf(needle, sizeof(needle), "no rule, let through: cs %016llx", static_cast<unsigned long long>(hash));
    const std::string line = log_last_here(needle);
    const bool namedCall = line.find("dispatch 5x3x1") != std::string::npos &&
                           line.find("40x24x1 fmt 2") != std::string::npos && line.find("census") == std::string::npos;
    const int passWrong = wrong_env();
    const bool passOk = passLive && namedCall && passWrong == 0;
    std::printf(
        "d3d12 multiview gate live-compute pass: no rule, outside the eyes: live=%d, named=%d, wrong=%d -> %s\n",
        passLive ? 1 : 0, namedCall ? 1 : 0, passWrong, passOk ? "PASS" : "CHECK");
    check(passOk, "live compute pass: a dispatch with no rule that touches no eye's image is let through");
    // Control: the key off (ace_multiview_live_compute_pass=0): every dispatch with no rule holds, as before.
    mv::set_live_compute_pass(false);
    mv::set_live_constants({other});  // (the rules again: a hold before them tried again)
    const bool offLive = frames(0.6, 0);
    const bool offSaid = !log_last_here("ace_multiview_live_compute_pass=0: every one holds").empty();
    std::printf("d3d12 multiview gate live-compute pass control: the key off, live=%d, said=%d -> %s\n",
                offLive ? 1 : 0, offSaid ? 1 : 0, !offLive && offSaid ? "FAIL as it must" : "CHECK");
    check(!offLive && offSaid, "live compute pass: the control: the key off holds as before");
    mv::set_live_compute_pass(true);
    // An output half an eye in size (32x32 at a 64-pixel eye): eye-shaped, held, named.
    mv::set_live_constants({other});
    const bool halfLive = frames(0.75, 2);
    const bool halfSaid = !log_last_here("writes an eye-shaped texture").empty();
    std::printf("d3d12 multiview gate live-compute pass eye-shaped: a 32x32 output, live=%d, said=%d -> %s\n",
                halfLive ? 1 : 0, halfSaid ? 1 : 0, !halfLive && halfSaid ? "PASS" : "CHECK");
    check(!halfLive && halfSaid, "live compute pass: an eye-shaped output holds");
    const bool noRuleLive = halfLive;  // (the log below on a failed rung)
    // The same eye-shaped pass inside the mod's scope of the game's upscaler call: let through, named as such, the
    // region stays. The scope around a room pass: held, named. Control: outside the scope (the rung above, today's
    // verdict): held.
    char sneedle[96];
    std::snprintf(sneedle, sizeof(sneedle), "the game's upscaler call (the mod's scope): cs %016llx",
                  static_cast<unsigned long long>(hash));
    mv::set_live_constants({other});  // (the hold above tried again)
    scoped = true;
    const bool scopedLive = frames(0.75, 2);
    const std::string sline = log_last_here(sneedle);
    const bool scopedNamed =
        sline.find("dispatch 4x4x1 let through") != std::string::npos && sline.find("census") == std::string::npos;
    mv::set_live_constants({other});
    const bool scopedRoomLive = frames(0.75, 1);
    const bool scopedRoomSaid =  // (its own no-rule line, though the shader was named outside a scope above)
        !log_last_here("the game's upscaler call (the mod's scope) writes a room texture; writes").empty();
    scoped = false;
    const bool unopened = !mv::live_upscaler_scope(r.list.Get(), false);  // (a close without an open: refused)
    // A scope left open (never closed) ends with the list's Reset: the eye-shaped pass recorded after it holds.
    mv::live_upscaler_scope(r.list.Get(), true);
    mv::set_live_constants({other});
    const bool afterResetLive = frames(0.75, 2);
    const bool afterResetGone = !mv::live_upscaler_scope(r.list.Get(), false);
    const bool scopeOk =
        scopedLive && scopedNamed && !scopedRoomLive && scopedRoomSaid && unopened && !afterResetLive && afterResetGone;
    std::printf(
        "d3d12 multiview gate live-upscaler scope: an eye-shaped pass inside the scope: live=%d, named=%d; a room pass "
        "inside it: live=%d, said=%d; a close without an open refused=%d; a scope left open ended by the list's "
        "Reset: live after=%d, gone=%d -> %s\n",
        scopedLive ? 1 : 0, scopedNamed ? 1 : 0, scopedRoomLive ? 1 : 0, scopedRoomSaid ? 1 : 0, unopened ? 1 : 0,
        afterResetLive ? 1 : 0, afterResetGone ? 1 : 0, scopeOk ? "PASS" : "CHECK");
    check(scopeOk, "live upscaler scope: the game's upscaler call let through, a room written inside it still held");
    std::printf(
        "d3d12 multiview gate live-upscaler scope control: the same eye-shaped pass outside the scope, live=%d -> %s\n",
        halfLive ? 1 : 0, !halfLive ? "FAIL as it must" : "CHECK");
    check(!halfLive, "live upscaler scope: the control: outside the scope the eye-shaped pass holds");
    mv::set_live_constants({other});
    // The rule: groups as given, nothing patched: the region stays, the texture whole with the game's constants.
    mv::LiveRule whole = other;
    whole.shader = hash;
    whole.op = mv::kLiveWholeGroups;
    mv::set_live_constants({whole});
    const bool wholeLive = frames(0.75, 0);
    const int wholeWrong = wrong_env();
    const int errs = errors("live whole");
    const bool ok = wholeLive && wholeWrong == 0 && errs == 0;
    std::printf(
        "d3d12 multiview gate live-whole: a pass outside the eyes, groups as given: live=%d, wrong=%d of %u, "
        "debug errors=%d -> %s\n",
        wholeLive ? 1 : 0, wholeWrong, kW * kH, errs, ok ? "PASS" : "CHECK");
    check(ok, "live whole: a pass outside the eyes runs whole and the region stays");
    // Control: KEEP alone: the groups cut by the share (the texture's last columns never written).
    mv::LiveRule keep = whole;
    keep.op = mv::kLiveKeep;
    mv::set_live_constants({keep});
    frames(0.75, 0);
    const int keepWrong = wrong_env();
    std::printf("d3d12 multiview gate live-whole control: KEEP alone at 75%%, wrong=%d -> %s\n", keepWrong,
                keepWrong > 0 ? "FAIL as it must" : "CHECK");
    check(keepWrong > 0, "live whole: the control: KEEP alone cuts a pass outside the eyes");
    // The guard: the same whole rule, the pass writing a room: held, named, and held still at a new share.
    mv::set_live_constants({whole});
    const bool roomLive = frames(0.75, 1);
    const bool guardNamed = !log_last_here(
                                 "its rules leave it whole (groups as given, nothing patched) and it writes a "
                                 "room texture")
                                 .empty();
    const bool stillHeld = !frames(0.6, 1);
    const bool saidStill = !log_last_here("held still at the launch size, no new try").empty();
    mv::set_live_constants({whole, other});  // (the rules change: tried again)
    frames(0.6, 0);
    const bool triedAgain = !log_last_here("'s pass tried again").empty();
    const bool guard = !roomLive && guardNamed && stillHeld && saidStill && triedAgain;
    std::printf(
        "d3d12 multiview gate live-whole guard: a whole pass writing a room: live=%d, named=%d; a new share: "
        "held still=%d (said=%d); new rules: tried again=%d -> %s\n",
        roomLive ? 1 : 0, guardNamed ? 1 : 0, stillHeld ? 1 : 0, saidStill ? 1 : 0, triedAgain ? 1 : 0,
        guard ? "PASS" : "CHECK");
    check(guard, "live whole: a whole pass writing a room holds, still until the rules change");
    if (noRuleLive || !passOk || !ok || !guard || !scopeOk) log_print("d3d12 multiview: live eyes", logAt);
    mv::set_stages(0, true);
    errors("live whole controls");
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    pass(0);
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

}  // namespace mv12test
