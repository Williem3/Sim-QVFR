// Offline check of LMU's dash digits (games/lmu/mvr_pass.h mvr_dash_digits, live_screen.h, mvr_pass_live.h) on a WARP
// device: car parts drawn in the eye passes with the car slots on, each sampling one texture: a screen the game draws
// into before every frame, first of 100 other targets drawn each frame (watched), the same kind of screen bound at t3
// (watched), a livery drawn into once (not), a cube drawn into every frame (not), a target of the scene's size (not: the
// pass's own), a texture that is no render target (not), a mirror drawn into every frame with a depth target (not: a 3D
// image). A slot given to another part's key later is looked at again. The screen at t3 then changes once: on that
// frame its part's slot words carry the mark (its screen mark twin, the mask and the selector bound), the frame after
// and before not, the slot itself always right; lmu_dlss_dash_digits=0 marks nothing (the control). The verdict lines'
// caps. Gaps: a screen the game stops drawing into (a paused replay) while its part is still drawn, for 8, 300 and 1000
// frames: still watched, no compare while paused, the first change after marked, only its texels; the replay's jump
// (all of it different on resume); a new screen and one dropped (drawn with a depth target) watched within a few frames
// of being drawn into, a once-baked livery and the mirror never; the key and DLSS off and on, a recreated texture:
// nothing marked on the first frame; two parts on one screen both picked up and both let go; a part with two screens and
// a slot another part took: nothing marked wrongly; liveries baked over 3-10 frames let go at once, the dash watched
// after them. And the pure rules: the texture rule, the render target note's counts and runs, redrawn since a watch,
// the verdicts, a screen kept while undrawn once earned, the parts a note names, the binds that ask for a look.
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "engine/dxbc_patch.h"
#include "engine/multi_view_shaders.h"
#include "engine/screen_changes.h"
#include "games/lmu/live_screen.h"
#include "games/lmu/mvr_pass.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

int fake_two_views(ID3D11DeviceContext*, bool) {
    return 0;
}

ComPtr<ID3DBlob> compile(const char* source, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), "t", nullptr, nullptr, "main", target, 0, 0, &code, &errors))) {
        std::printf("FAIL compile: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    char what[300];
    {  // The rules.
        D3D11_TEXTURE2D_DESC d = {256,
                                  64,
                                  1,
                                  1,
                                  DXGI_FORMAT_R8G8B8A8_UNORM,
                                  {1, 0},
                                  D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                  0,
                                  0};
        D3D11_TEXTURE2D_DESC cube = d, array = d, depthLike = d, scene = d, notTarget = d, ms = d;
        cube.ArraySize = 6, cube.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
        array.ArraySize = 2;
        depthLike.Format = DXGI_FORMAT_R32_TYPELESS;
        scene.Width = 1600, scene.Height = 1300;
        notTarget.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ms.SampleDesc.Count = 4;
        check(
            lmu::live_texture_candidate(d, 1600, 1300) && !lmu::live_texture_candidate(cube, 1600, 1300) &&
                !lmu::live_texture_candidate(array, 1600, 1300) &&
                !lmu::live_texture_candidate(depthLike, 1600, 1300) &&
                !lmu::live_texture_candidate(scene, 1600, 1300) &&
                !lmu::live_texture_candidate(notTarget, 1600, 1300) && lmu::live_texture_candidate(ms, 1600, 1300),
            "the texture rule: a 2D colour render target (no cube, array, depth format, the scene's size, non-target; "
            "multisampled ones get their own verdict)");
        lmu::RenderTargetNote every, once, mirror;
        for (uint64_t f = 10; f < 18; ++f) {
            lmu::note_bound(every, f, false);
            lmu::note_bound(mirror, f, true);
            if (f == 12) lmu::note_bound(once, f, false);
        }
        check(lmu::frames_bound(every, 17) == 8 && lmu::frames_bound(every, 17, true) == 0 &&
                  lmu::frames_bound(once, 17) == 1 && lmu::frames_bound(once, 30) == 0 &&
                  lmu::frames_bound(every, 17 + 64) == 0 && lmu::frames_bound(mirror, 17, true) == 8,
              "the render target note: every frame 8 of 8, once 1, long ago 0, with depth counted apart");
        once.looks = 1;
        check(lmu::live_verdict(d, 1600, 1300, every, 17) == lmu::LiveVerdict::marked &&
                  lmu::live_verdict(d, 1600, 1300, mirror, 17) == lmu::LiveVerdict::withDepth &&
                  lmu::live_verdict(d, 1600, 1300, once, 13) == lmu::LiveVerdict::notYet &&
                  lmu::live_verdict(d, 1600, 1300, lmu::RenderTargetNote{}, 17) == lmu::LiveVerdict::rarely &&
                  lmu::live_verdict(cube, 1600, 1300, every, 17) == lmu::LiveVerdict::notPlain &&
                  lmu::live_verdict(notTarget, 1600, 1300, every, 17) == lmu::LiveVerdict::notTarget,
              "the verdicts: redrawn marked, with depth refused, once looked at again, never rarely, a cube not plain");
        check(lmu::live_verdict(ms, 1600, 1300, every, 17) == lmu::LiveVerdict::multisampled,
              "the verdicts: a multisampled screen redrawn every frame: refused with its own reason");
        lmu::RenderTargetNote w = every;  // bound 10-17
        w.watched = 17;
        lmu::RenderTargetNote quiet = once;  // bound in 12 only
        quiet.watched = 14;
        lmu::RenderTargetNote fresh;
        check(lmu::redrawn_since_watch(w, 17) && lmu::redrawn_since_watch(w, 18) &&
                  !lmu::redrawn_since_watch(quiet, 16) && lmu::redrawn_since_watch(fresh, 16) &&
                  !lmu::redrawn_since_watch(quiet, 14 + 70),
              "redrawn since the watch: a bind in the watch's frame counts, none since: unchanged however long ago, "
              "never watched: redrawn");
        lmu::RenderTargetNote again = every;
        check(
            !lmu::note_bound(again, 17, false) && lmu::note_bound(again, 17, true) && lmu::note_bound(again, 18, true),
            "the note: a second bind in the frame as noted changes nothing; a depth bind or a new frame does");
        once.looks = 2;
        check(lmu::live_verdict(d, 1600, 1300, once, 13) == lmu::LiveVerdict::rarely,
              "the verdicts: still too few frames at the second look: rarely");

        // A run of binds: its first bind and the frames without one before it (a gap of up to kLiveWindowFrames is
        // the same run).
        lmu::RenderTargetNote run;
        lmu::note_bound(run, 100, false);
        const uint64_t firstSince = run.since, firstUndrawn = run.undrawn;
        for (uint64_t f = 101; f < 104; ++f) lmu::note_bound(run, f, false);
        lmu::note_bound(run, 110, false);
        const uint64_t shortGap = run.since;
        lmu::note_bound(run, 500, false);
        std::snprintf(
            what, sizeof(what),
            "lmu gate dash_digits runs: first since=%llu undrawn=%llu, after 6 frames since=%llu, after 389 "
            "since=%llu undrawn=%llu -> %s",
            static_cast<unsigned long long>(firstSince), static_cast<unsigned long long>(firstUndrawn),
            static_cast<unsigned long long>(shortGap), static_cast<unsigned long long>(run.since),
            static_cast<unsigned long long>(run.undrawn),
            firstSince == 100 && firstUndrawn == 0 && shortGap == 100 && run.since == 500 && run.undrawn == 389
                ? "PASS"
                : "CHECK");
        check(firstSince == 100 && firstUndrawn == 0 && shortGap == 100 && run.since == 500 && run.undrawn == 389,
              what);
        lmu::RenderTargetNote longQuiet = every;  // bound 10-17, watched at 1000
        longQuiet.watched = 1000;
        lmu::RenderTargetNote resumed = longQuiet;
        lmu::note_bound(resumed, 1500, false);
        check(!lmu::redrawn_since_watch(longQuiet, 1400) && lmu::redrawn_since_watch(resumed, 1500) &&
                  lmu::redrawn_since_watch(resumed, 1501),
              "redrawn since the watch: none in 400 frames: unchanged (no compare); drawn into again: redrawn");

        // Kept while undrawn: a live screen (drawn into in 70 frames running, 100-169, watched at its look), then not
        // drawn into: still watched at a recheck 300 and 1000 frames on, up to kLiveKeepUndrawnFrames after its last
        // bind; past it, too rarely; drawn with a depth target: refused, its count of frames drawn back to 0. A livery
        // baked in 8 frames and watched at its look hasn't earned the keep: too rarely once its binds are past the
        // window. The control: the same binds never watched: too rarely at the recheck.
        lmu::RenderTargetNote paused;
        for (uint64_t f = 100; f < 170; ++f) lmu::note_bound(paused, f, false);
        paused.looks = 3, paused.screen = true;
        lmu::note_looked_by(paused, 6);
        const uint64_t keep = lmu::kLiveKeepUndrawnFrames, last = 169;
        lmu::RenderTargetNote pausedDepth = paused;
        lmu::note_bound(pausedDepth, 400, true);
        lmu::RenderTargetNote bakedScreen = every;  // bound 10-17
        bakedScreen.looks = 3, bakedScreen.screen = true;
        lmu::note_looked_by(bakedScreen, 6);
        lmu::RenderTargetNote never = paused;
        never.screen = false;
        const bool keptOk = lmu::live_keep_earned(paused) &&
                            lmu::live_verdict(d, 1600, 1300, paused, last + 300) == lmu::LiveVerdict::marked &&
                            lmu::live_verdict(d, 1600, 1300, paused, last + 1000) == lmu::LiveVerdict::marked &&
                            lmu::live_verdict(d, 1600, 1300, paused, last + keep - 1) == lmu::LiveVerdict::marked &&
                            lmu::live_verdict(d, 1600, 1300, paused, last + keep) == lmu::LiveVerdict::rarely &&
                            lmu::live_verdict(d, 1600, 1300, pausedDepth, 400) == lmu::LiveVerdict::withDepth &&
                            pausedDepth.drawnFrames == 0;
        std::snprintf(what, sizeof(what),
                      "lmu gate dash_digits kept undrawn: earned %d, watched 300 and 1000 frames on, %llu on: %s, "
                      "with a depth target: %s (frames drawn %u) -> %s",
                      lmu::live_keep_earned(paused), static_cast<unsigned long long>(keep),
                      lmu::live_verdict_text(lmu::live_verdict(d, 1600, 1300, paused, last + keep)),
                      lmu::live_verdict_text(lmu::live_verdict(d, 1600, 1300, pausedDepth, 400)),
                      pausedDepth.drawnFrames, keptOk ? "PASS" : "CHECK");
        check(keptOk, what);
        // (not earned: kept kLiveKeepNewFrames after its last bind, then let go)
        const uint64_t keepNew = lmu::kLiveKeepNewFrames;
        const bool bakedOk =
            !lmu::live_keep_earned(bakedScreen) &&
            lmu::live_verdict(d, 1600, 1300, bakedScreen, 17) == lmu::LiveVerdict::marked &&
            lmu::live_verdict(d, 1600, 1300, bakedScreen, 17 + keepNew - 1) == lmu::LiveVerdict::marked &&
            lmu::live_verdict(d, 1600, 1300, bakedScreen, 17 + keepNew) == lmu::LiveVerdict::rarely;
        std::snprintf(what, sizeof(what),
                      "lmu gate dash_digits baked over 8 frames: frames drawn %u (keep from %u), %llu frames after: "
                      "%s, %llu after: %s -> %s",
                      bakedScreen.drawnFrames, lmu::kLiveKeepEarnFrames, static_cast<unsigned long long>(keepNew - 1),
                      lmu::live_verdict_text(lmu::live_verdict(d, 1600, 1300, bakedScreen, 17 + keepNew - 1)),
                      static_cast<unsigned long long>(keepNew),
                      lmu::live_verdict_text(lmu::live_verdict(d, 1600, 1300, bakedScreen, 17 + keepNew)),
                      bakedOk ? "PASS" : "CHECK");
        check(bakedOk, what);
        const bool neverKept = lmu::live_verdict(d, 1600, 1300, never, last + 300) == lmu::LiveVerdict::marked;
        std::snprintf(what, sizeof(what), "lmu gate dash_digits kept undrawn control: never watched: %s -> %s",
                      lmu::live_verdict_text(lmu::live_verdict(d, 1600, 1300, never, last + 300)),
                      neverKept ? "CHECK" : "FAIL as it must");
        check(!neverKept, what);
        // The parts a note names: each once, up to kLiveNoteParts (the rest: their recheck).
        lmu::RenderTargetNote many;
        for (const int s : {4, 9, 4, 12, 30, 9, 41, 50}) lmu::note_looked_by(many, s);
        const bool namedOk =
            many.lookedBy[0] == 5 && many.lookedBy[1] == 10 && many.lookedBy[2] == 13 && many.lookedBy[3] == 31;
        std::snprintf(
            what, sizeof(what), "lmu gate dash_digits parts named: %u %u %u %u (of 4, 9, 4, 12, 30, 9, 41, 50) -> %s",
            many.lookedBy[0], many.lookedBy[1], many.lookedBy[2], many.lookedBy[3], namedOk ? "PASS" : "CHECK");
        check(namedOk, what);

        // The binds that ask the parts to look again: a texture they didn't watch, now drawn into in 3 of the last 8
        // frames without a depth target; a screen they watched, now drawn with one. Never: a texture no part looked at,
        // a once-baked one, the mirror, a screen drawn without one.
        lmu::RenderTargetNote dash;
        lmu::note_looked_by(dash, 8);
        lmu::note_bound(dash, 200, false);
        lmu::note_bound(dash, 201, false);
        const bool twoFrames = lmu::live_relook_wanted(dash, 201, false);
        lmu::note_bound(dash, 202, false);
        const bool threeFrames = lmu::live_relook_wanted(dash, 202, false);
        lmu::RenderTargetNote nobody = dash;
        nobody.lookedBy[0] = 0;
        lmu::RenderTargetNote baked = once;  // bound in 12 only
        lmu::note_looked_by(baked, 1);
        lmu::RenderTargetNote mirrored = mirror;  // bound 10-17 with depth
        lmu::note_looked_by(mirrored, 5);
        lmu::RenderTargetNote watched = paused;
        const bool askOk = !twoFrames && threeFrames && !lmu::live_relook_wanted(nobody, 202, false) &&
                           !lmu::live_relook_wanted(baked, 12, false) && !lmu::live_relook_wanted(mirrored, 17, true) &&
                           !lmu::live_relook_wanted(watched, last, false) &&
                           lmu::live_relook_wanted(watched, last, true);
        std::snprintf(what, sizeof(what),
                      "lmu gate dash_digits binds ask: 2 frames %d, 3 frames %d, no look %d, once-baked %d, mirror %d, "
                      "screen %d, screen with depth %d -> %s",
                      twoFrames, threeFrames, lmu::live_relook_wanted(nobody, 202, false),
                      lmu::live_relook_wanted(baked, 12, false), lmu::live_relook_wanted(mirrored, 17, true),
                      lmu::live_relook_wanted(watched, last, false), lmu::live_relook_wanted(watched, last, true),
                      askOk ? "PASS" : "CHECK");
        check(askOk, what);
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        std::printf("FAIL no WARP device\n");
        return 1;
    }
    const ComPtr<ID3DBlob> vsCode = compile(
        "float4 main(uint id : SV_VertexID) : SV_Position {\n"
        "    float2 uv = float2((id << 1) & 2, id & 2);\n"
        "    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1); }\n",
        "vs_5_0");
    const ComPtr<ID3DBlob> psCode = compile(
        "Texture2D t : register(t0); Texture2D u : register(t3); SamplerState s : register(s0);\n"
        "float4 main(float4 p : SV_Position) : SV_Target0 "
        "{ return t.Sample(s, p.xy / 64) + u.Sample(s, p.xy / 64) + 0.25; }\n",
        "ps_5_0");
    if (!vsCode || !psCode) return 1;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> gamePs, slotPs, markPs;
    device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
    device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &gamePs);
    const simqvfr::dxbc::SlotOutput twin = simqvfr::dxbc::add_slot_output(
        static_cast<const uint8_t*>(psCode->GetBufferPointer()), psCode->GetBufferSize());
    if (!vs || !gamePs || twin.bytecode.empty() ||
        FAILED(device->CreatePixelShader(twin.bytecode.data(), twin.bytecode.size(), nullptr, &slotPs))) {
        std::printf("FAIL shaders\n");
        return 1;
    }
    // Its screen mark twin and where it looks the mask up, as the probe attaches them.
    const simqvfr::dxbc::ScreenMark mark = simqvfr::dxbc::add_screen_mark(twin.bytecode.data(), twin.bytecode.size());
    if (mark.bytecode.empty() ||
        FAILED(device->CreatePixelShader(mark.bytecode.data(), mark.bytecode.size(), nullptr, &markPs))) {
        std::printf("FAIL the screen mark twin: %s\n", mark.error.c_str());
        return 1;
    }
    simqvfr::mvs::ScreenMarkInfo info;
    info.registers = mark.registers;
    std::memcpy(info.samplers, mark.samplers, sizeof(info.samplers));
    const UINT place[2] = {3, 0};
    vs->SetPrivateData(simqvfr::mvs::kVsWorldMatrixGuid, sizeof(place), place);
    gamePs->SetPrivateDataInterface(simqvfr::mvs::kMvrSlotTwinGuid, slotPs.Get());
    gamePs->SetPrivateDataInterface(simqvfr::mvs::kMvrScreenMarkTwinGuid, markPs.Get());
    gamePs->SetPrivateData(simqvfr::mvs::kPsScreenMarkGuid, sizeof(info), &info);

    lmu::mvr_set_two_views(&fake_two_views);
    lmu::mvr_car_track(true);
    lmu::mvr_car_slots(2);                // DLSS takes the parts' motion: the slots handed to it
    lmu::mvr_live_for_tests(true, true);  // (the test's binds come from Sim-QVFR's own image; no DLSS on WARP)
    check(lmu::mvr_pass_install(device.Get()), "the immediate context hooked");

    constexpr UINT W = 64, H = 32;
    const auto texture = [&](UINT w, UINT h, DXGI_FORMAT f, UINT bind, UINT array = 1, UINT misc = 0) {
        const D3D11_TEXTURE2D_DESC t = {w, h, 1, array, f, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, misc};
        ComPtr<ID3D11Texture2D> tex;
        device->CreateTexture2D(&t, nullptr, &tex);
        return tex;
    };
    const UINT rt = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    const ComPtr<ID3D11Texture2D> scene = texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET),
                                  depth = texture(W, H, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL),
                                  screen = texture(32, 16, DXGI_FORMAT_R8G8B8A8_UNORM, rt),
                                  livery = texture(32, 16, DXGI_FORMAT_R8G8B8A8_UNORM, rt),
                                  cube = texture(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, rt, 6,
                                                 D3D11_RESOURCE_MISC_TEXTURECUBE),
                                  sceneSized = texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, rt),
                                  plain = texture(32, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE),
                                  mirror = texture(48, 16, DXGI_FORMAT_R16G16B16A16_FLOAT, rt),
                                  mirrorDepth =
                                      texture(48, 16, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL),
                                  screen2 = texture(40, 20, DXGI_FORMAT_R8G8B8A8_UNORM, rt);
    ComPtr<ID3D11RenderTargetView> sceneRtv, screenRtv, liveryRtv, cubeRtv, sceneSizedRtv, mirrorRtv, screen2Rtv;
    ComPtr<ID3D11DepthStencilView> dsv, mirrorDsv;
    device->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv);
    device->CreateDepthStencilView(depth.Get(), nullptr, &dsv);
    device->CreateRenderTargetView(screen.Get(), nullptr, &screenRtv);
    device->CreateRenderTargetView(livery.Get(), nullptr, &liveryRtv);
    D3D11_RENDER_TARGET_VIEW_DESC face{};
    face.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    face.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    face.Texture2DArray.ArraySize = 1;
    device->CreateRenderTargetView(cube.Get(), &face, &cubeRtv);
    device->CreateRenderTargetView(sceneSized.Get(), nullptr, &sceneSizedRtv);
    device->CreateRenderTargetView(mirror.Get(), nullptr, &mirrorRtv);
    device->CreateDepthStencilView(mirrorDepth.Get(), nullptr, &mirrorDsv);
    device->CreateRenderTargetView(screen2.Get(), nullptr, &screen2Rtv);
    // 100 other targets the game draws into every frame (more than any fixed table of them would hold).
    constexpr int kOthers = 100;
    std::vector<ComPtr<ID3D11Texture2D>> others(kOthers);
    std::vector<ComPtr<ID3D11RenderTargetView>> othersRtv(kOthers);
    for (int i = 0; i < kOthers; ++i) {
        others[i] = texture(16 + i % 7, 16, DXGI_FORMAT_R8G8B8A8_UNORM, rt);
        device->CreateRenderTargetView(others[i].Get(), nullptr, &othersRtv[i]);
    }
    // The parts: [i] samples sampled[i] at slot at[i].
    constexpr int kParts = 8;
    ID3D11Texture2D* const sampled[kParts] = {screen.Get(), livery.Get(), cube.Get(),    sceneSized.Get(),
                                              plain.Get(),  mirror.Get(), screen2.Get(), livery.Get()};
    const UINT at[kParts] = {0, 0, 0, 0, 0, 0, 3, 0};
    ComPtr<ID3D11ShaderResourceView> srvs[kParts];
    for (int i = 0; i < kParts; ++i) device->CreateShaderResourceView(sampled[i], nullptr, &srvs[i]);
    ComPtr<ID3D11Buffer> perDraw, ib, vbs[kParts + 1];
    {
        const D3D11_BUFFER_DESC d = {64, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        device->CreateBuffer(&d, nullptr, &perDraw);
        const float verts[16] = {};
        const D3D11_BUFFER_DESC vd = {sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA vi = {verts, 0, 0};
        for (auto& vb : vbs) device->CreateBuffer(&vd, &vi, &vb);
        const uint16_t indices[3] = {0, 1, 2};
        const D3D11_BUFFER_DESC id = {sizeof(indices), D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA ii = {indices, 0, 0};
        device->CreateBuffer(&id, &ii, &ib);
    }
    lmu::mvr_test_scene_target(scene.Get());

    const auto draw = [&](const float* world, ID3D11Buffer* vb, ID3D11ShaderResourceView* srv, UINT slot) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(perDraw.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, world, 64);
            context->Unmap(perDraw.Get(), 0);
        }
        const UINT stride = 16, offset = 0;
        context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        context->PSSetShaderResources(slot, 1, &srv);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        context->RSSetViewports(1, &vp);
        context->DrawIndexed(3, 0, 0);
        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(slot, 1, &none);
    };
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const float moved[2][16] = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 0, 0, 1},
                                {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 7, 0, 0, 1}};
    lmu::MvrPassView view;
    view.eyeW = W;
    view.eyeH = H;
    const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
    float screen2Level = 0.5f;               // the screen at t3: its content (changed once below)
    ComPtr<ID3D11DepthStencilState> always;  // every part's words written (all draw over the whole view)
    {
        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = TRUE, dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL, dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        device->CreateDepthStencilState(&dd, &always);
    }
    ComPtr<ID3D11SamplerState> linear;
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        device->CreateSamplerState(&sd, &linear);
    }
    std::vector<uint16_t> words;  // the slot words after the last frame's second pass
    const auto read_words = [&]() {
        words.clear();
        ID3D11Texture2D* slotTex = lmu::mvr_car_slot_texture();
        if (!slotTex) return;
        D3D11_TEXTURE2D_DESC sd{};
        slotTex->GetDesc(&sd);
        sd.Usage = D3D11_USAGE_STAGING, sd.BindFlags = 0, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> st;
        device->CreateTexture2D(&sd, nullptr, &st);
        context->CopyResource(st.Get(), slotTex);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
        words.resize(size_t(W) * H);
        for (UINT y = 0; y < H; ++y)
            std::memcpy(&words[size_t(y) * W], static_cast<const uint8_t*>(m.pData) + y * m.RowPitch, W * 2);
        context->Unmap(st.Get(), 0);
    };
    int frameNo = 0;
    // More parts, drawn after the others once `extrasFrom` is reached: 70 with a texture drawn into only at that frame
    // (refused: too rarely), then one with a screen drawn into every frame (marked).
    constexpr int kExtras = 71;
    std::vector<ComPtr<ID3D11Texture2D>> extraTex(kExtras);
    std::vector<ComPtr<ID3D11RenderTargetView>> extraRtv(kExtras);
    std::vector<ComPtr<ID3D11ShaderResourceView>> extraSrv(kExtras);
    std::vector<ComPtr<ID3D11Buffer>> extraVb(kExtras);
    for (int i = 0; i < kExtras; ++i) {
        extraTex[i] = texture(24 + i % 5, 12 + i % 3, DXGI_FORMAT_R8G8B8A8_UNORM, rt);
        device->CreateRenderTargetView(extraTex[i].Get(), nullptr, &extraRtv[i]);
        device->CreateShaderResourceView(extraTex[i].Get(), nullptr, &extraSrv[i]);
        const float verts[16] = {};
        const D3D11_BUFFER_DESC vd = {sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA vi = {verts, 0, 0};
        device->CreateBuffer(&vd, &vi, &extraVb[i]);
    }
    int extrasFrom = -1;
    // The gaps' screen: a part drawn last (lateOn) samples `dash` at t0; the game draws into it (dashDrawn) at dashLevel,
    // with dashBox at dashBoxLevel, with a depth target (dashWithDepth). The livery drawn into again (liveryAgain);
    // the slot words read back only when readWords.
    const auto make_dash = [&](ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11RenderTargetView>& rtv,
                               ComPtr<ID3D11ShaderResourceView>& srv) {
        tex = texture(32, 16, DXGI_FORMAT_R8G8B8A8_UNORM, rt);
        device->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
        device->CreateShaderResourceView(tex.Get(), nullptr, &srv);
    };
    ComPtr<ID3D11Texture2D> dash;
    ComPtr<ID3D11RenderTargetView> dashRtv;
    ComPtr<ID3D11ShaderResourceView> dashSrv;
    make_dash(dash, dashRtv, dashSrv);
    const ComPtr<ID3D11Texture2D> dashDepth = texture(32, 16, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL);
    ComPtr<ID3D11DepthStencilView> dashDsv;
    device->CreateDepthStencilView(dashDepth.Get(), nullptr, &dashDsv);
    ComPtr<ID3D11Buffer> lateVb;
    {
        const float verts[16] = {};
        const D3D11_BUFFER_DESC vd = {sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA vi = {verts, 0, 0};
        device->CreateBuffer(&vd, &vi, &lateVb);
    }
    ComPtr<ID3D11DeviceContext1> context1;
    context.As(&context1);
    bool lateOn = false, dashDrawn = false, dashWithDepth = false, liveryAgain = false, readWords = true;
    float dashLevel = 0.3f, dashBoxLevel = 0.9f;
    D3D11_RECT dashBox = {0, 0, 0, 0};
    // More 32x16 targets the game draws into (`drawn`, at `level` with `box` at `boxLevel`, with dashDsv as depth when
    // `depth`), and more parts sampling one at t0 and maybe another at t3, drawn before the gaps' part (`early`) or
    // after it; `drawLast`: that one of them drawn after everything (its slot words the view's).
    struct Target {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11ShaderResourceView> srv;
        bool drawn = false, depth = false;
        int every = 1;  // (drawn into in the frames this divides)
        float level = 0.3f, boxLevel = 0.9f;
        D3D11_RECT box = {0, 0, 0, 0};
    };
    struct Part {
        ComPtr<ID3D11Buffer> vb;
        Target* t0 = nullptr;
        Target* t3 = nullptr;
        bool on = false, early = false;
    };
    std::vector<std::unique_ptr<Target>> targets;
    std::vector<Part> moreParts;
    int drawLast = -1;
    const auto new_target = [&]() {
        targets.push_back(std::make_unique<Target>());
        Target* t = targets.back().get();
        make_dash(t->tex, t->rtv, t->srv);
        return t;
    };
    const auto new_part = [&](Target* a, Target* b, bool early) {
        Part p;
        const float verts[16] = {};
        const D3D11_BUFFER_DESC vd = {sizeof(verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA vi = {verts, 0, 0};
        device->CreateBuffer(&vd, &vi, &p.vb);
        p.t0 = a, p.t3 = b, p.early = early;
        moreParts.push_back(p);
        return static_cast<int>(moreParts.size()) - 1;
    };
    // Pass 1 ends with an empty command list executed without keeping the state (the context cleared), then the screen's
    // part drawn again; lmu_dlss_dash_digits=0 set between the passes.
    bool listInPass1 = false, offAfterPass0 = false;
    ComPtr<ID3D11DeviceContext> deferred;
    device->CreateDeferredContext(0, &deferred);
    // A frame: the game draws its screens (the first before 100 others), the cube's face, its scene-sized target, the
    // mirror with its depth (the livery only in the first frame), then two eye passes with the parts in `drawn`.
    const auto frame = [&](const bool (&drawn)[kParts]) {
        ID3D11RenderTargetView* first = screenRtv.Get();
        context->OMSetRenderTargets(1, &first, nullptr);
        context->ClearRenderTargetView(first, grey);
        for (auto& o : othersRtv) {
            context->OMSetRenderTargets(1, o.GetAddressOf(), nullptr);
            context->ClearRenderTargetView(o.Get(), grey);
        }
        ID3D11RenderTargetView* redrawn[3] = {cubeRtv.Get(), sceneSizedRtv.Get(), screen2Rtv.Get()};
        for (ID3D11RenderTargetView* r : redrawn) {
            context->OMSetRenderTargets(1, &r, nullptr);
            const float level[4] = {screen2Level, screen2Level, screen2Level, 1};
            context->ClearRenderTargetView(r, r == screen2Rtv.Get() ? level : grey);
        }
        context->OMSetRenderTargets(1, mirrorRtv.GetAddressOf(), mirrorDsv.Get());
        context->ClearRenderTargetView(mirrorRtv.Get(), grey);
        if (dashDrawn) {
            ID3D11RenderTargetView* r = dashRtv.Get();
            context->OMSetRenderTargets(1, &r, dashWithDepth ? dashDsv.Get() : nullptr);
            const float level[4] = {dashLevel, dashLevel, dashLevel, 1};
            context->ClearRenderTargetView(r, level);
            const float boxLevel[4] = {dashBoxLevel, dashBoxLevel * 0.5f, 0, 1};
            if (dashBox.right > dashBox.left && context1) context1->ClearView(r, boxLevel, &dashBox, 1);
        }
        for (const auto& t : targets) {
            if (!t->drawn || frameNo % t->every != 0) continue;
            ID3D11RenderTargetView* r = t->rtv.Get();
            context->OMSetRenderTargets(1, &r, t->depth ? dashDsv.Get() : nullptr);
            const float level[4] = {t->level, t->level, t->level, 1};
            context->ClearRenderTargetView(r, level);
            const float boxLevel[4] = {t->boxLevel, t->boxLevel * 0.5f, 0, 1};
            if (t->box.right > t->box.left && context1) context1->ClearView(r, boxLevel, &t->box, 1);
        }
        if (frameNo == 0 || liveryAgain) {
            context->OMSetRenderTargets(1, liveryRtv.GetAddressOf(), nullptr);
            context->ClearRenderTargetView(liveryRtv.Get(), grey);
        }
        for (int i = 0; extrasFrom >= 0 && i < kExtras; ++i)
            if (i == kExtras - 1 || frameNo == extrasFrom) {
                context->OMSetRenderTargets(1, extraRtv[i].GetAddressOf(), nullptr);
                context->ClearRenderTargetView(extraRtv[i].Get(), grey);
            }
        context->OMSetRenderTargets(0, nullptr, nullptr);
        for (int pass = 0; pass < 2; ++pass) {
            view.eye = pass;
            lmu::mvr_pass_begin(pass, &view, false, false);
            context->OMSetRenderTargets(1, sceneRtv.GetAddressOf(), dsv.Get());
            context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->PSSetShader(gamePs.Get(), nullptr, 0);
            context->VSSetConstantBuffers(3, 1, perDraw.GetAddressOf());
            context->OMSetDepthStencilState(always.Get(), 0);
            context->PSSetSamplers(0, 1, linear.GetAddressOf());
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            draw(identity, vbs[kParts].Get(), nullptr, 0);  // the world (teaches the per-draw buffer)
            for (int i = 0; i < kParts; ++i)
                if (drawn[i]) draw(moved[frameNo & 1], vbs[i].Get(), srvs[i].Get(), at[i]);
            for (int i = 0; extrasFrom >= 0 && i < kExtras; ++i)
                draw(moved[frameNo & 1], extraVb[i].Get(), extraSrv[i].Get(), 0);
            const auto draw_part = [&](const Part& p) {
                if (p.t3) context->PSSetShaderResources(3, 1, p.t3->srv.GetAddressOf());
                draw(moved[frameNo & 1], p.vb.Get(), p.t0->srv.Get(), 0);
                ID3D11ShaderResourceView* none = nullptr;
                if (p.t3) context->PSSetShaderResources(3, 1, &none);
            };
            for (int i = 0; i < static_cast<int>(moreParts.size()); ++i)
                if (moreParts[i].on && moreParts[i].early && i != drawLast) draw_part(moreParts[i]);
            if (lateOn) draw(moved[frameNo & 1], lateVb.Get(), dashSrv.Get(), 0);
            for (int i = 0; i < static_cast<int>(moreParts.size()); ++i)
                if (moreParts[i].on && !moreParts[i].early && i != drawLast) draw_part(moreParts[i]);
            if (drawLast >= 0 && moreParts[drawLast].on) draw_part(moreParts[drawLast]);
            if (pass == 1 && listInPass1) {
                ComPtr<ID3D11CommandList> list;
                deferred->FinishCommandList(FALSE, &list);
                context->ExecuteCommandList(list.Get(), FALSE);
                context->OMSetRenderTargets(1, sceneRtv.GetAddressOf(), dsv.Get());
                context->VSSetShader(vs.Get(), nullptr, 0);
                context->PSSetShader(gamePs.Get(), nullptr, 0);
                context->VSSetConstantBuffers(3, 1, perDraw.GetAddressOf());
                context->OMSetDepthStencilState(always.Get(), 0);
                context->PSSetSamplers(0, 1, linear.GetAddressOf());
                context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                draw(moved[frameNo & 1], vbs[6].Get(), srvs[6].Get(), at[6]);
            }
            if (pass == 1 && readWords) read_words();
            lmu::mvr_pass_end(pass);
            if (pass == 0 && offAfterPass0) lmu::mvr_dash_digits(0);
        }
        lmu::mvr_frame_end(static_cast<unsigned long long>(frameNo));
        ++frameNo;
    };
    const bool firstSeven[kParts] = {true, true, true, true, true, true, true, false};
    // (a texture drawn into in fewer than kLiveMinFrames frames yet is looked at again kLiveWindowFrames later)
    for (int f = 0; f < 16; ++f) frame(firstSeven);
    const char* names[7] = {"screen at t0, drawn first of 101 targets a frame",
                            "livery (drawn into once)",
                            "cube (redrawn every frame)",
                            "scene-sized target (redrawn every frame)",
                            "no render target",
                            "mirror (redrawn every frame with a depth target)",
                            "screen at t3"};
    for (int i = 0; i < 7; ++i) {
        const bool want = i == 0 || i == 6;
        const bool got = lmu::mvr_live_register(i) >= 0;
        std::snprintf(what, sizeof(what), "lmu gate dash_digits slot %d %s: register=%d -> %s", i, names[i],
                      lmu::mvr_live_register(i), got == want ? (want ? "PASS" : "PASS (not watched)") : "CHECK");
        check(got == want, what);
    }
    check(lmu::mvr_live_register(6) == 3, "the screen at t3: its part's register 3");

    // The screen at t3 changes once (its part, slot 6, is drawn last: its words are the view's).
    const auto marks = [&]() {
        unsigned marked = 0, slotOk = 0;
        for (const uint16_t w : words) {
            marked += (w & simqvfr::kSlotWordMark) ? 1 : 0;
            slotOk += (w & simqvfr::kSlotWordSlot) == 7 ? 1 : 0;  // slot 6 + 1
        }
        return std::pair<unsigned, unsigned>(marked, slotOk);
    };
    frame(firstSeven);  // (not changed: an empty mask)
    const auto before = marks();
    const uint64_t markDrawsBefore = lmu::mvr_live_mark_draws();
    screen2Level = 0.8f;
    frame(firstSeven);
    const auto onChange = marks();
    const uint32_t bit = lmu::mvr_live_mark_bit();
    frame(firstSeven);
    const auto after = marks();
    const bool marksOk = before.first == 0 && onChange.first == W * H && after.first == 0 && onChange.second == W * H &&
                         after.second == W * H && bit == simqvfr::kSlotWordMark &&
                         lmu::mvr_live_mark_draws() > markDrawsBefore;
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits marks: before %u, on the change %u/%u (slot right %u), after %u; mark bit to "
                  "DLSS 0x%x; mark twin draws %llu -> %s",
                  before.first, onChange.first, W * H, onChange.second, after.first, bit,
                  static_cast<unsigned long long>(lmu::mvr_live_mark_draws() - markDrawsBefore),
                  marksOk ? "PASS" : "CHECK");
    check(marksOk, what);
    const simqvfr::ScreenChanges::Stats& st = lmu::mvr_live_screen_stats();
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits once a frame: %llu compares for %llu watches (two passes, two screens a frame)",
                  static_cast<unsigned long long>(st.compares),
                  static_cast<unsigned long long>(st.verdicts[static_cast<int>(simqvfr::ScreenWatch::again)]));
    check(st.verdicts[static_cast<int>(simqvfr::ScreenWatch::again)] >= st.compares, what);
    // Control: lmu_dlss_dash_digits=0: the same change marks nothing, DLSS gets no bit.
    lmu::mvr_dash_digits(0);
    frame(firstSeven);
    screen2Level = 0.3f;
    frame(firstSeven);
    const auto off = marks();
    std::snprintf(what, sizeof(what), "lmu gate dash_digits control: lmu_dlss_dash_digits=0: marked %u, bit 0x%x -> %s",
                  off.first, lmu::mvr_live_mark_bit(),
                  off.first == 0 && !lmu::mvr_live_mark_bit() ? "FAIL as it must" : "CHECK");
    check(off.first == 0 && !lmu::mvr_live_mark_bit() && !lmu::mvr_live_on(), what);
    lmu::mvr_dash_digits(1);
    frame(firstSeven);  // (on from the frame's end: the next frame watches again, from its own content)
    frame(firstSeven);
    screen2Level = 0.6f;
    frame(firstSeven);
    const auto back = marks();
    std::snprintf(what, sizeof(what), "lmu gate dash_digits on again: marked %u/%u -> %s", back.first, W * H,
                  back.first == W * H ? "PASS" : "CHECK");
    check(back.first == W * H, what);

    // A command list executed without keeping the context's state: our mask and selector gone with it, bound again
    // at the screen part's next draw (without that, the stale record leaves the mark twin reading nothing).
    listInPass1 = true;
    screen2Level = 0.4f;
    frame(firstSeven);
    const auto afterList = marks();
    listInPass1 = false;
    std::snprintf(what, sizeof(what), "lmu gate dash_digits command list (state cleared): marked %u/%u -> %s",
                  afterList.first, W * H, afterList.first == W * H ? "PASS" : "CHECK");
    check(afterList.first == W * H, what);
    lmu::mvr_live_test_controls(true, false);  // control: our bindings kept across the list (the fix off)
    listInPass1 = true;
    screen2Level = 0.45f;
    frame(firstSeven);
    listInPass1 = false;
    lmu::mvr_live_test_controls(false, false);
    const auto listControl = marks();
    std::snprintf(what, sizeof(what), "lmu gate dash_digits command list control: bindings kept: marked %u -> %s",
                  listControl.first, listControl.first == 0 ? "FAIL as it must" : "CHECK");
    check(listControl.first == 0, what);
    frame(firstSeven);
    // The key off between the passes: the second pass marks nothing at once, the compares' counts dropped.
    frame(firstSeven);
    offAfterPass0 = true;
    screen2Level = 0.7f;
    frame(firstSeven);
    offAfterPass0 = false;
    const auto offNow = marks();
    std::snprintf(
        what, sizeof(what),
        "lmu gate dash_digits off at once: pass 1 marked %u, DLSS bit 0x%x, %d screens "
        "kept -> %s",
        offNow.first, lmu::mvr_live_mark_bit(), lmu::mvr_live_screens_watched(),
        offNow.first == 0 && !lmu::mvr_live_mark_bit() && lmu::mvr_live_screens_watched() == 0 ? "PASS" : "CHECK");
    check(offNow.first == 0 && !lmu::mvr_live_mark_bit() && lmu::mvr_live_screens_watched() == 0, what);
    lmu::mvr_dash_digits(1);
    frame(firstSeven);
    frame(firstSeven);
    lmu::mvr_live_test_controls(false, true);  // control: the key looked at only at the frame's end (the fix off)
    offAfterPass0 = true;
    screen2Level = 0.25f;
    frame(firstSeven);
    offAfterPass0 = false;
    lmu::mvr_live_test_controls(false, false);
    const auto offControl = marks();
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits off at once control: key at the frame's end: pass 1 marked "
                  "%u -> %s",
                  offControl.first, offControl.first == W * H ? "FAIL as it must" : "CHECK");
    check(offControl.first == W * H, what);
    lmu::mvr_dash_digits(1);
    frame(firstSeven);
    frame(firstSeven);

    // A slot reused: the screen's part (slot 0) stops drawing; once its key is let go of (car_motion's eviction), a new
    // part with a livery takes a slot: the count follows its own look, not the screen's old answer.
    const bool withoutScreen[kParts] = {false, true, true, true, true, true, true, false};
    for (int f = 0; f < 200; ++f)  // (car_motion evicts a key 120 frames unseen, checked every 64)
        frame(withoutScreen);
    const bool newPart[kParts] = {false, true, true, true, true, true, true, true};
    for (int f = 0; f < 4; ++f) frame(newPart);
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits reuse: slot 0 register=%d (the new part's livery), slot 6 register=%d, %u "
                  "watched -> %s",
                  lmu::mvr_live_register(0), lmu::mvr_live_register(6), lmu::mvr_live_marked(),
                  lmu::mvr_live_register(0) < 0 && lmu::mvr_live_register(6) == 3 ? "PASS" : "CHECK");
    check(lmu::mvr_live_register(0) < 0 && lmu::mvr_live_register(6) == 3, what);
    // The caps: 70 more refused textures don't take the line of a screen watched after them; each class its own cap.
    const unsigned markedBefore = lmu::mvr_live_lines(0), otherBefore = lmu::mvr_live_lines(2);
    extrasFrom = frameNo;
    for (int f = 0; f < 20; ++f) frame(newPart);
    const bool capsOk = lmu::mvr_live_lines(0) == markedBefore + 1 &&
                        lmu::mvr_live_lines(2) == lmu::kLiveLoggedTextures && otherBefore < lmu::kLiveLoggedTextures &&
                        lmu::mvr_live_lines(1) == 1;
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits caps: lines watched %u (was %u), with depth %u, other %u (was %u) -> %s",
                  lmu::mvr_live_lines(0), markedBefore, lmu::mvr_live_lines(1), lmu::mvr_live_lines(2), otherBefore,
                  capsOk ? "PASS" : "CHECK");
    check(capsOk, what);

    // ---- Gaps: the game stops drawing into a screen (a paused replay) while its part is still drawn. ----
    extrasFrom = -1;  // (the extras' parts no longer drawn; nor the screen at t3's: the only screen is `dash`)
    const bool gapParts[kParts] = {false, true, true, true, true, true, false, true};
    lateOn = true;
    frame(gapParts);
    frame(gapParts);  // (its slot words from its second frame: a part with a frame before)
    const int lateSlot = words.empty() ? -1 : static_cast<int>(words[0] & simqvfr::kSlotWordSlot) - 1;
    // The marked words and those outside the box's pixels (the part samples dash's top half at p / 64: texels 0-7 x
    // 0-3 are the view's x < 16, y < 16; a few more pixels at its edges, by the sampler's filter), and those whose slot
    // isn't the part's.
    struct Marks {
        unsigned marked = 0, outside = 0, wrongSlot = 0;
    };
    const auto late_marks = [&]() {
        Marks m;
        for (UINT y = 0; y < H && !words.empty(); ++y)
            for (UINT x = 0; x < W; ++x) {
                const uint16_t w = words[size_t(y) * W + x];
                const bool lit = (w & simqvfr::kSlotWordMark) != 0;
                m.marked += lit ? 1 : 0;
                m.outside += lit && (x >= 20 || y >= 20) ? 1 : 0;
                m.wrongSlot += static_cast<int>(w & simqvfr::kSlotWordSlot) != lateSlot + 1 ? 1 : 0;
            }
        return m;
    };
    const auto late_register = [&]() { return lmu::mvr_live_register(lateSlot); };
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits gaps' part: slot %d, register %d before its screen is drawn -> %s", lateSlot,
                  late_register(), lateSlot >= 0 && late_register() < 0 ? "PASS" : "CHECK");
    check(lateSlot >= 0 && late_register() < 0, what);

    // A new screen: picked up within a few frames of being drawn into (kLiveMinFrames), not at the recheck.
    dashDrawn = true;
    int pickedAfter = -1;
    for (int f = 1; f <= 40 && pickedAfter < 0; ++f) {
        frame(gapParts);
        if (late_register() == 0) pickedAfter = f;
    }
    const Marks onPick = late_marks();
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits new screen: watched after %d frames drawn into (recheck every %llu), marked "
                  "%u on that frame -> %s",
                  pickedAfter, static_cast<unsigned long long>(lmu::kLiveRecheckFrames), onPick.marked,
                  pickedAfter >= 1 && pickedAfter <= 4 && onPick.marked == 0 ? "PASS" : "CHECK");
    check(pickedAfter >= 1 && pickedAfter <= 4 && onPick.marked == 0, what);
    frame(gapParts);
    dashLevel = 0.5f;
    frame(gapParts);
    const Marks firstChange = late_marks();
    std::snprintf(what, sizeof(what), "lmu gate dash_digits new screen's change: marked %u/%u, slot wrong %u -> %s",
                  firstChange.marked, W * H, firstChange.wrongSlot,
                  firstChange.marked == W * H && firstChange.wrongSlot == 0 ? "PASS" : "CHECK");
    check(firstChange.marked == W * H && firstChange.wrongSlot == 0, what);

    // The dash runs a while (a live screen: kLiveKeepEarnFrames drawn into), then is paused for 8, 300 and 1000 frames
    // and a digit changes on resume: marked there only, on the resume frame only; no compare while paused. The part's
    // recheck (kLiveRecheckFrames + slot % kLiveRecheckFrames from its last look) falls inside the 300 frames, 150 in,
    // and inside the 1000.
    readWords = false;
    for (int f = 0; f < static_cast<int>(lmu::kLiveKeepEarnFrames) + 8; ++f) frame(gapParts);
    float boxLevel = 0.9f;
    for (const int pause : {8, 300, 1000}) {
        dashBox = {0, 0, 0, 0};
        readWords = false;
        constexpr int64_t kLookAtPauseStart = 152;  // (the 2 frames before the pause, then 150 into it)
        constexpr int kMostFramesToAlign = 700;     // (more than a recheck: 300 + slot % 300)
        for (int f = 0; pause == 300 && f < kMostFramesToAlign && lmu::mvr_live_look_in(lateSlot) != kLookAtPauseStart;
             ++f)
            frame(gapParts);
        readWords = true;
        frame(gapParts);
        frame(gapParts);
        dashDrawn = false;
        readWords = false;
        const int64_t lookIn = lmu::mvr_live_look_in(lateSlot);  // (its recheck in the pause: past the 8-frame window)
        const bool lookInside = lookIn > static_cast<int64_t>(lmu::kLiveWindowFrames) && lookIn < pause;
        const uint64_t comparesBefore = lmu::mvr_live_screen_stats().compares;
        bool keptAll = true;
        for (int f = 0; f < pause; ++f) {
            frame(gapParts);
            keptAll = keptAll && late_register() == 0;
        }
        const uint64_t pausedCompares = lmu::mvr_live_screen_stats().compares - comparesBefore;
        dashDrawn = true;
        readWords = true;
        dashBox = {0, 0, 8, 4};
        dashBoxLevel = boxLevel;
        boxLevel = boxLevel > 0.5f ? 0.2f : 0.9f;
        frame(gapParts);
        const Marks resume = late_marks();
        frame(gapParts);  // (the same content)
        const Marks next = late_marks();
        const bool ok = keptAll && pausedCompares == 0 && resume.marked >= 16 * 16 && resume.outside == 0 &&
                        resume.wrongSlot == 0 && next.marked == 0 && (pause == 8 || lookInside);
        std::snprintf(
            what, sizeof(what),
            "lmu gate dash_digits pause %d: its recheck %lld frames in, watched throughout %d, compares while "
            "paused %llu, on resume marked %u (outside the change %u), the frame after %u -> %s",
            pause, static_cast<long long>(lookIn), keptAll, static_cast<unsigned long long>(pausedCompares),
            resume.marked, resume.outside, next.marked, ok ? "PASS" : "CHECK");
        check(ok, what);
        std::snprintf(what, sizeof(what),
                      "lmu gate dash_digits pause %d control: no change after resume: marked %u -> %s", pause,
                      next.marked, next.marked > 0 ? "CHECK" : "FAIL as it must");
        check(next.marked == 0, what);
    }

    // "kept through a gap" only of a copy still compared with: its part drawn through the gap, said; its part not drawn
    // either (its watch starts again from its new content), not said, and nothing marked on that first frame.
    for (int partDrawn = 1; partDrawn >= 0; --partDrawn) {
        dashBox = {0, 0, 0, 0};
        frame(gapParts);
        const uint64_t keptBefore = lmu::mvr_live_kept_gaps();
        dashDrawn = false;
        lateOn = partDrawn != 0;
        readWords = false;
        for (int f = 0; f < 20; ++f) frame(gapParts);
        dashDrawn = lateOn = readWords = true;
        dashBox = {0, 0, 8, 4};
        dashBoxLevel = partDrawn ? 0.35f : 0.65f;
        frame(gapParts);
        const Marks onBack = late_marks();
        const uint64_t said = lmu::mvr_live_kept_gaps() - keptBefore;
        const bool ok =
            partDrawn ? said == 1 && onBack.marked >= 16 * 16 && onBack.outside == 0 : said == 0 && onBack.marked == 0;
        std::snprintf(what, sizeof(what),
                      "lmu gate dash_digits kept line, its part %s through a gap: kept lines %llu, marked on the first "
                      "frame %u (outside %u) -> %s",
                      partDrawn ? "drawn" : "not drawn", static_cast<unsigned long long>(said), onBack.marked,
                      onBack.outside, ok ? "PASS" : "CHECK");
        check(ok, what);
    }
    dashBox = {0, 0, 0, 0};

    // The replay's jump: paused, then everything different on resume: all of it marked once, then nothing; not held (a
    // camera's rule: over half of it changed in 3 compares running), so a digit after it is marked.
    dashBox = {0, 0, 0, 0};
    frame(gapParts);
    const uint64_t holdsBefore = lmu::mvr_live_screen_stats().holds;
    dashDrawn = false;
    readWords = false;
    for (int f = 0; f < 50; ++f) frame(gapParts);
    dashDrawn = true;
    readWords = true;
    dashLevel = 0.1f;
    frame(gapParts);
    const Marks jump = late_marks();
    frame(gapParts);
    const Marks afterJump = late_marks();
    for (int f = 0; f < 4; ++f) frame(gapParts);  // (the counts read back)
    dashBox = {0, 0, 8, 4};
    dashBoxLevel = 0.7f;
    frame(gapParts);
    const Marks digit = late_marks();
    const uint64_t holds = lmu::mvr_live_screen_stats().holds - holdsBefore;
    const bool jumpOk =
        jump.marked == W * H && afterJump.marked == 0 && digit.marked >= 16 * 16 && digit.outside == 0 && holds == 0;
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits replay jump: on resume marked %u/%u, then %u, a digit after %u (outside %u), "
                  "holds %llu -> %s",
                  jump.marked, W * H, afterJump.marked, digit.marked, digit.outside,
                  static_cast<unsigned long long>(holds), jumpOk ? "PASS" : "CHECK");
    check(jumpOk, what);

    // The key off and on, then DLSS off and on, while paused: kept anew, nothing marked on the first frames; the change
    // on resume marked.
    for (int which = 0; which < 2; ++which) {
        frame(gapParts);
        dashDrawn = false;
        for (int f = 0; f < 20; ++f) frame(gapParts);
        if (which == 0)
            lmu::mvr_dash_digits(0);
        else
            lmu::mvr_live_for_tests(true, false);  // (no DLSS on WARP: the frame's answer off)
        frame(gapParts);
        frame(gapParts);
        const int watchedOff = lmu::mvr_live_screens_watched();
        if (which == 0)
            lmu::mvr_dash_digits(1);
        else
            lmu::mvr_live_for_tests(true, true);
        frame(gapParts);
        const Marks on1 = late_marks();
        frame(gapParts);
        const Marks on2 = late_marks();
        dashDrawn = true;
        dashBoxLevel = which ? 0.3f : 0.95f;
        frame(gapParts);
        const Marks resume = late_marks();
        const bool ok =
            watchedOff == 0 && on1.marked == 0 && on2.marked == 0 && resume.marked >= 16 * 16 && resume.outside == 0;
        std::snprintf(what, sizeof(what),
                      "lmu gate dash_digits %s off and on while paused: screens kept while off %d, marked on the "
                      "first frames %u, %u, the change on resume %u (outside %u) -> %s",
                      which ? "DLSS" : "lmu_dlss_dash_digits", watchedOff, on1.marked, on2.marked, resume.marked,
                      resume.outside, ok ? "PASS" : "CHECK");
        check(ok, what);
    }

    // A recreated texture (the game's own resize or reload): nothing marked on its first frame, though its content
    // differs from the old one's copy; its change after marked.
    frame(gapParts);
    make_dash(dash, dashRtv, dashSrv);
    dashBox = {0, 0, 0, 0};
    dashLevel = 0.8f;
    frame(gapParts);
    const Marks recreated = late_marks();
    dashBox = {0, 0, 8, 4};
    dashBoxLevel = 0.2f;
    frame(gapParts);
    const Marks recreatedChange = late_marks();
    const bool recreatedOk = recreated.marked == 0 && recreatedChange.marked >= 16 * 16 && recreatedChange.outside == 0;
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits recreated: first frame marked %u, its change %u (outside %u) -> %s",
                  recreated.marked, recreatedChange.marked, recreatedChange.outside, recreatedOk ? "PASS" : "CHECK");
    check(recreatedOk, what);
    for (int f = 0; f < 4; ++f) frame(gapParts);  // (drawn into as a screen: its part's, unlooked at)

    // Dropped: drawn into with a depth target once (a 3D image now), its part looks again at once and lets it go; drawn
    // as a screen again, watched again once the depth bind is out of the last kLiveWindowFrames, nothing marked on that
    // frame (its copy anew), its change after marked.
    dashWithDepth = true;
    frame(gapParts);
    dashWithDepth = false;
    const int afterDepth = late_register();
    int backAfter = -1;
    for (int f = 1; f <= 40 && backAfter < 0; ++f) {
        frame(gapParts);
        if (late_register() == 0) backAfter = f;
    }
    const Marks backNow = late_marks();
    dashBoxLevel = 0.6f;
    frame(gapParts);
    const Marks backChange = late_marks();
    const bool backOk = afterDepth < 0 && backAfter >= 1 && backAfter <= static_cast<int>(lmu::kLiveWindowFrames) + 2 &&
                        backNow.marked == 0 && backChange.marked >= 16 * 16 && backChange.outside == 0;
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits dropped and back: register after the depth bind %d, watched again after %d "
                  "frames, marked on that frame %u, its change after %u (outside %u) -> %s",
                  afterDepth, backAfter, backNow.marked, backChange.marked, backChange.outside,
                  backOk ? "PASS" : "CHECK");
    check(backOk, what);

    // The once-baked livery drawn into once more and the mirror drawn every frame with its depth target: their parts
    // never watch them (no look asked, none at a recheck either).
    liveryAgain = true;
    frame(gapParts);
    liveryAgain = false;
    for (int f = 0; f < 12; ++f) frame(gapParts);
    const bool neverOk =
        lmu::mvr_live_register(0) < 0 && lmu::mvr_live_register(1) < 0 && lmu::mvr_live_register(5) < 0;
    std::snprintf(what, sizeof(what), "lmu gate dash_digits never watched: livery registers %d, %d, mirror %d -> %s",
                  lmu::mvr_live_register(0), lmu::mvr_live_register(1), lmu::mvr_live_register(5),
                  neverOk ? "PASS (not watched)" : "CHECK");
    check(neverOk, what);
    std::snprintf(what, sizeof(what), "lmu gate dash_digits never watched control: the dash's register %d -> %s",
                  late_register(), late_register() < 0 ? "CHECK" : "FAIL as it must");
    check(late_register() >= 0, what);

    // The slot of a part (drawn last for a frame: its words the view's).
    const auto slot_of = [&](int part) {
        const int was = drawLast;
        drawLast = part;
        readWords = true;
        frame(gapParts);
        drawLast = was;
        return words.empty() ? -1 : static_cast<int>(words[0] & simqvfr::kSlotWordSlot) - 1;
    };
    const auto marks_of = [&](int slot) {
        Marks m;
        for (UINT y = 0; y < H && !words.empty(); ++y)
            for (UINT x = 0; x < W; ++x) {
                const uint16_t w = words[size_t(y) * W + x];
                const bool lit = (w & simqvfr::kSlotWordMark) != 0;
                m.marked += lit ? 1 : 0;
                m.outside += lit && (x >= 20 || y >= 20) ? 1 : 0;
                m.wrongSlot += static_cast<int>(w & simqvfr::kSlotWordSlot) != slot + 1 ? 1 : 0;
            }
        return m;
    };

    // Two parts sampling one screen: a new screen picked up by both within a few frames; a depth bind lets it go for
    // both at once.
    Target* shared = new_target();
    const int partA = new_part(shared, nullptr, false), partB = new_part(shared, nullptr, false);
    moreParts[partA].on = moreParts[partB].on = true;
    frame(gapParts);
    const int slotA = slot_of(partA), slotB = slot_of(partB);
    const bool sharedBefore = lmu::mvr_live_register(slotA) < 0 && lmu::mvr_live_register(slotB) < 0;
    shared->drawn = true;
    int bothAfter = -1;
    for (int f = 1; f <= 40 && bothAfter < 0; ++f) {
        frame(gapParts);
        if (lmu::mvr_live_register(slotA) == 0 && lmu::mvr_live_register(slotB) == 0) bothAfter = f;
    }
    shared->depth = true;
    frame(gapParts);
    shared->depth = false;
    const int afterDepthA = lmu::mvr_live_register(slotA), afterDepthB = lmu::mvr_live_register(slotB);
    const bool sharedOk = slotA >= 0 && slotB >= 0 && slotA != slotB && sharedBefore && bothAfter >= 1 &&
                          bothAfter <= 4 && afterDepthA < 0 && afterDepthB < 0;
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits two parts on one screen: slots %d and %d, both watched after %d frames drawn "
                  "into, after a depth bind registers %d, %d -> %s",
                  slotA, slotB, bothAfter, afterDepthA, afterDepthB, sharedOk ? "PASS" : "CHECK");
    check(sharedOk, what);
    moreParts[partA].on = moreParts[partB].on = false;
    shared->drawn = false;

    // One part with two screens (t0 watched, t3 its second): a change of the second marks nothing, of the first marks
    // it; paused and resumed with only the second changed: nothing.
    Target* first = new_target();
    Target* second = new_target();
    first->drawn = second->drawn = true;
    const int partTwo = new_part(first, second, false);
    moreParts[partTwo].on = true;
    drawLast = partTwo;
    for (int f = 0; f < static_cast<int>(lmu::kLiveKeepEarnFrames) + 8; ++f) frame(gapParts);
    const int slotTwo = slot_of(partTwo);
    second->level = 0.7f;
    frame(gapParts);
    const Marks secondChange = marks_of(slotTwo);
    first->box = {0, 0, 8, 4};
    frame(gapParts);
    const Marks firstChange2 = marks_of(slotTwo);
    first->drawn = second->drawn = false;
    readWords = false;
    for (int f = 0; f < 20; ++f) frame(gapParts);
    readWords = true;
    first->drawn = second->drawn = true;
    second->level = 0.2f;
    frame(gapParts);
    const Marks secondResume = marks_of(slotTwo);
    const bool twoOk = lmu::mvr_live_register(slotTwo) == 0 && secondChange.marked == 0 &&
                       firstChange2.marked >= 16 * 16 && firstChange2.outside == 0 && secondResume.marked == 0;
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits two screens in one part: register %d, the second's change marked %u, the "
                  "first's %u (outside %u), the second's after a pause %u -> %s",
                  lmu::mvr_live_register(slotTwo), secondChange.marked, firstChange2.marked, firstChange2.outside,
                  secondResume.marked, twoOk ? "PASS" : "CHECK");
    check(twoOk, what);
    // That part gone (its key let go), its slot taken by another part sampling a texture never drawn into; the second
    // screen's note still names the slot: a depth bind of it asks the new part to look, which watches nothing, marks
    // nothing.
    moreParts[partTwo].on = false;
    drawLast = -1;
    readWords = false;
    for (int f = 0; f < 200; ++f) frame(gapParts);
    Target* plainTarget = new_target();
    const int partNew = new_part(plainTarget, nullptr, false);
    moreParts[partNew].on = true;
    drawLast = partNew;
    frame(gapParts);
    const int slotNew = slot_of(partNew);
    second->depth = true;
    first->box = {0, 0, 8, 6};
    frame(gapParts);
    second->depth = false;
    const Marks reused = marks_of(slotNew);
    frame(gapParts);
    const Marks reusedNext = marks_of(slotNew);
    const bool reuseOk = slotNew == slotTwo && lmu::mvr_live_register(slotNew) < 0 && reused.marked == 0 &&
                         reusedNext.marked == 0 && reused.wrongSlot == 0;
    std::snprintf(what, sizeof(what),
                  "lmu gate dash_digits slot taken by another part: slot %d (was %d), register %d, marked %u then %u "
                  "-> %s",
                  slotNew, slotTwo, lmu::mvr_live_register(slotNew), reused.marked, reusedNext.marked,
                  reuseOk ? "PASS" : "CHECK");
    check(reuseOk, what);
    moreParts[partNew].on = false;
    drawLast = -1;
    first->drawn = second->drawn = false;

    // Liveries baked over 3-10 frames, 9 at once (more than ScreenChanges::kScreens), drawn before the dash; the dash
    // recreated once they are watched (a new entry wanted while they hold them): each let go within a few frames of its
    // bake, its entry given back, and the dash watched again, its change marked.
    constexpr int kBaked = 9;
    int bakedParts[kBaked];
    Target* bakedTargets[kBaked];
    for (int i = 0; i < kBaked; ++i) {
        bakedTargets[i] = new_target();
        bakedParts[i] = new_part(bakedTargets[i], nullptr, true);
        moreParts[bakedParts[i]].on = true;
    }
    frame(gapParts);
    frame(gapParts);  // (their looks: too rarely, nothing drawn into yet)
    int bakedSlots[kBaked];
    for (int i = 0; i < kBaked; ++i) bakedSlots[i] = slot_of(bakedParts[i]);
    const int watchedBefore = lmu::mvr_live_screens_watched();
    dashBox = {0, 0, 0, 0};
    readWords = false;
    int bakedWatched = 0;
    for (int f = 0; f < 10; ++f) {
        for (int i = 0; i < kBaked; ++i) bakedTargets[i]->drawn = f < 3 + i % 8;
        if (f == 3) make_dash(dash, dashRtv, dashSrv);
        frame(gapParts);
        int now = 0;
        for (int i = 0; i < kBaked; ++i) now += lmu::mvr_live_register(bakedSlots[i]) >= 0 ? 1 : 0;
        bakedWatched = std::max(bakedWatched, now);
    }
    for (int i = 0; i < kBaked; ++i) bakedTargets[i]->drawn = false;
    int letGoAfter = -1;
    for (int f = 1; f <= 60 && letGoAfter < 0; ++f) {
        frame(gapParts);
        bool any = false;
        for (int i = 0; i < kBaked; ++i) any = any || lmu::mvr_live_register(bakedSlots[i]) >= 0;
        if (!any) letGoAfter = f;
    }
    frame(gapParts);
    frame(gapParts);
    const int watchedAfter = lmu::mvr_live_screens_watched();
    readWords = true;
    dashBox = {0, 0, 8, 4};
    dashBoxLevel = 0.4f;
    frame(gapParts);
    const Marks dashAfterBake = late_marks();
    const bool bakedOk = bakedWatched >= 3 && letGoAfter >= 1 &&
                         letGoAfter <= static_cast<int>(lmu::kLiveKeepNewFrames + lmu::kLiveWindowFrames) &&
                         watchedAfter <= watchedBefore + 1 && dashAfterBake.marked >= 16 * 16 &&
                         dashAfterBake.outside == 0;
    std::snprintf(
        what, sizeof(what),
        "lmu gate dash_digits baked liveries: %d baked over 3-10 frames, up to %d watched at once, all let go "
        "%d frames after the last bake, screens watched %d (before %d), the dash's change after %u (outside "
        "%u) -> %s",
        kBaked, bakedWatched, letGoAfter, watchedAfter, watchedBefore, dashAfterBake.marked, dashAfterBake.outside,
        bakedOk ? "PASS" : "CHECK");
    check(bakedOk, what);
    for (int i = 0; i < kBaked; ++i) moreParts[bakedParts[i]].on = false;

    // A dash drawn into every 3rd frame (3 of 8 frames at two phases, 2 at the third), and one every 6th once watched
    // (drawn every frame until then), before either earned the long keep: watched throughout 200 frames, no entry made
    // again, every change marked, only its texels, nothing on the frames between.
    for (const int every : {3, 6}) {
        Target* slow = new_target();
        slow->drawn = true;
        slow->every = every == 3 ? 3 : 1;
        slow->box = {0, 0, 8, 4};
        const int partSlow = new_part(slow, nullptr, false);
        moreParts[partSlow].on = true;
        frame(gapParts);
        const int slotSlow = slot_of(partSlow);
        drawLast = partSlow;
        int pickedSlow = -1;
        for (int f = 1; f <= 30 && pickedSlow < 0; ++f) {
            frame(gapParts);
            if (lmu::mvr_live_register(slotSlow) == 0) pickedSlow = f;
        }
        slow->every = every;
        frame(gapParts);  // (its first watch: its content kept)
        const auto anew = [&]() {
            const simqvfr::ScreenChanges::Stats& s = lmu::mvr_live_screen_stats();
            return s.verdicts[static_cast<int>(simqvfr::ScreenWatch::first)] +
                   s.verdicts[static_cast<int>(simqvfr::ScreenWatch::recreated)] +
                   s.verdicts[static_cast<int>(simqvfr::ScreenWatch::resized)];
        };
        const uint64_t anewBefore = anew();
        int watchedFrames = 0, changes = 0, changesOk = 0, quietWrong = 0, outside = 0;
        constexpr int kSlowFrames = 200;
        for (int f = 0; f < kSlowFrames; ++f) {
            const bool drawnNow = frameNo % every == 0;
            if (drawnNow) slow->boxLevel = slow->boxLevel > 0.5f ? 0.2f : 0.8f;
            frame(gapParts);
            const Marks m = marks_of(slotSlow);
            watchedFrames += lmu::mvr_live_register(slotSlow) == 0 ? 1 : 0;
            changes += drawnNow ? 1 : 0;
            changesOk += drawnNow && m.marked >= 16 * 16 && m.outside == 0 ? 1 : 0;
            quietWrong += !drawnNow && m.marked ? 1 : 0;
            outside += m.outside;
        }
        const uint64_t anewDuring = anew() - anewBefore;
        const bool ok = pickedSlow >= 1 && watchedFrames == kSlowFrames && anewDuring == 0 && changesOk == changes &&
                        quietWrong == 0 && outside == 0;
        std::snprintf(what, sizeof(what),
                      "lmu gate dash_digits dash every %d frames: watched after %d, then %d/%d frames, entries made "
                      "anew %llu, changes marked %d/%d, frames between marked %d, outside %d -> %s",
                      every, pickedSlow, watchedFrames, kSlowFrames, static_cast<unsigned long long>(anewDuring),
                      changesOk, changes, quietWrong, outside, ok ? "PASS" : "CHECK");
        check(ok, what);
        moreParts[partSlow].on = false;
        slow->drawn = false;
        drawLast = -1;
    }
    context->Flush();
    return test_result();
}
