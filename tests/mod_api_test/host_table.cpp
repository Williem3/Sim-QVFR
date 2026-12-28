// mod_api_test: the host table: its D3D11 hooks and copy hooks with a mod's C observers on WARP, every entry filled,
// and the view rects.

#include "common.h"

namespace mod_api_test_impl {

namespace {

// The host's D3D11 hooks with a mod's C observers (what a mod DLL's context_hooks calls reach), on a WARP device: draws
// and render-target binds seen, a draw replaced, the bypass passing our own calls straight on.
int hookDraws = 0, hookTargets = 0, hookReplaced = 0;
void* hookContext = nullptr;

}  // namespace

void host_d3d11_hooks_on_warp() {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "a WARP device");
        return;
    }
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    hookContext = context.Get();
    SqvfrD3D11Observers o = sqvfr::sized<SqvfrD3D11Observers>();
    o.draw = [](void* c, int32_t, uint32_t, uint32_t) {
        if (c == hookContext)
            ++hookDraws;
    };
    o.targets = [](void* c, uint32_t, void* const*, void*) {
        if (c == hookContext)
            ++hookTargets;
    };
    o.draw_replace = [](void*, int32_t entry, const SqvfrDrawCall* call) -> int32_t {
        if (entry == SQVFR_D3D11_DRAW && call->count == 7) {
            ++hookReplaced;
            return 1;  // drawn in the game's place
        }
        return 0;
    };
    const uint32_t wanted = (1u << SQVFR_D3D11_DRAW) | (1u << SQVFR_D3D11_OM_SET_RENDER_TARGETS);
    check(h.d3d11_hooks_install(context.Get(), wanted, &o) == 1 && h.d3d11_hooks_installed() == 1,
          "the host's D3D11 hooks install with C observers");
    context->OMSetRenderTargets(0, nullptr, nullptr);
    context->Draw(3, 0);
    context->Draw(7, 0);
    check(hookDraws == 2 && hookTargets == 1, "draws and binds reach the C observers");
    check(hookReplaced == 1, "a draw replaced through the C observer");
    h.d3d11_hooks_bypass(1);
    context->Draw(3, 0);
    h.d3d11_hooks_bypass(0);
    check(hookDraws == 2, "a bypassed call goes straight on");
    h.d3d11_hooks_rescan();
    h.d3d11_hooks_uninstall();
    context->Draw(3, 0);
    check(hookDraws == 2 && h.d3d11_hooks_installed() == 0, "nothing observed after uninstall");
    SqvfrNvapiSupport nv = {sizeof(SqvfrNvapiSupport), -1, -1, -1, -1, -1};
    h.nvapi_query(device.Get(), &nv);
    check((nv.loaded == 0 || nv.loaded == 1) && nv.size == sizeof(SqvfrNvapiSupport),
          "nvapi_query answers (WARP: whatever the PC has), the out struct's size kept");
    // An out struct from an older mod (shorter): the host writes only as far as its size.
    SqvfrNvapiSupport shorter = {offsetof(SqvfrNvapiSupport, xyzw), -1, -1, -1, -1, -1};
    h.nvapi_query(device.Get(), &shorter);
    check(shorter.xyzw == -1 && shorter.multiView == -1 && shorter.status == -1 &&
              shorter.size == offsetof(SqvfrNvapiSupport, xyzw),
          "an out struct is written only as far as its size");
    check(h.nvapi_status_name(0) != nullptr, "nvapi_status_name");
}

void host_table_filled() {
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    check(h.size == sizeof(SqvfrHost) && h.abi == SQVFR_ABI_VERSION, "the host table's header");
    check(h.log && h.log_debug_on && h.ini_path && h.log_dir && h.captures_dir && h.core_dir && h.mod_setting &&
              h.view_rect && h.d3d11_hooks_install && h.d3d11_hooks_retarget && h.d3d11_hooks_rescan &&
              h.d3d11_hooks_uninstall && h.d3d11_hooks_installed && h.d3d11_hooks_bypass &&
              h.multi_view_shaders_install && h.multi_view_shaders_device && h.multi_view_shaders_option &&
              h.multi_view_shaders_frame_end && h.multi_view_shaders_backend && h.multi_view_shaders_count &&
              h.nvapi_query && h.nvapi_set_two_views && h.nvapi_status_name && h.gpu_load_latest &&
              h.hang_watch_on_fire && h.eye_off && h.extension && h.qvfr_off && h.qvfr_off_test && h.fixation_create &&
              h.fixation_destroy && h.fixation_request && h.fixation_frame_end && h.fixation_metres &&
              h.framegen_wanted && h.multi_view_shaders_slots && h.view_rect_in_image && h.compare_regions &&
              h.focus_mask_mesh && h.vectors_make && h.upscale_start && h.upscale_state && h.upscale_jitter &&
              h.upscale_evaluate && h.upscale_stop,
          "every host entry is filled");
    // Convergence through the host (sqvfr::Fixation): on WARP, a depth texture with a near plane 1 m in front at the box's
    // centre (reversed infinite: depth = near / z, so 0.5 at 2 m), read without stalling a few frames later: the distance
    // comes back; from a core without the service, nothing and 0.
    {
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        bool made = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &dev,
                                                nullptr, &ctx));
        double metres = 0;
        bool olderNone = false;
        if (made) {
            std::vector<float> texels(64 * 64, 0.5f);
            D3D11_TEXTURE2D_DESC td = {64, 64, 1, 1, DXGI_FORMAT_R32_TYPELESS, {1, 0}, D3D11_USAGE_DEFAULT,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, 0, 0};
            const D3D11_SUBRESOURCE_DATA init = {texels.data(), 64 * 4, 0};
            Microsoft::WRL::ComPtr<ID3D11Texture2D> depth;
            made = SUCCEEDED(dev->CreateTexture2D(&td, &init, &depth));
            sqvfr::Fixation fixation;
            made = made && fixation.start(&h, dev.Get(), "mod api test fixation");
            const int32_t rect[4] = {0, 0, 64, 64};
            for (int f = 0; made && f < 30 && !(metres > 0); ++f) {
                fixation.request(depth.Get(), rect, 32, 32, 2, 0.0, 0.0, 0.0, 1.0);
                ctx->Flush();
                Sleep(5);
                fixation.frame_end();
                metres = fixation.metres();
            }
            fixation.stop();
            SqvfrHost older = h;
            older.size = static_cast<uint32_t>(offsetof(SqvfrHost, fixation_create));
            sqvfr::Fixation none;
            olderNone = !none.start(&older, dev.Get(), "x") && none.metres() == 0;
        }
        char what[160];
        std::snprintf(what, sizeof(what), "convergence through the host: %.3f m read back (2 m: depth 0.5, near 1 m); a core "
                      "without it gives nothing", metres);
        check(made && std::fabs(metres - 2.0) < 0.05 && olderNone, what);
    }
    check(h.core_dir()[0] != 0 && simqvfr::core_directory() == h.core_dir(), "the host's folder is the core's");
    check(h.multi_view_shaders_count(SQVFR_MVS_COUNT_USABLE) == 0 && h.multi_view_shaders_count(99) == 0,
          "the multi-view shader service's counts (not installed: none; an unknown one: 0)");
    simqvfr::set_eye_off(1);
    check(h.eye_off() == 1, "eye_off through the host is the core's");
    simqvfr::set_eye_off(-1);

    // "Sim-QVFR is off" through the host: the core's one report and notice, the mod's id before its detail; a mod's
    // reason the core doesn't know is a game build's; sqvfr::qvfr_off reports, and answers false from an older core.
    {
        simqvfr::games::qvfr_off_reset_for_tests();
        SqvfrHost mine = h;
        mine.modId = "demo";
        simqvfr::games::QvfrOffNotice n;
        check(sqvfr::qvfr_off(&mine, 42, "no eye pass") && !sqvfr::qvfr_off(&mine, SQVFR_QVFR_OFF_RENDERING, "again") &&
                  simqvfr::games::qvfr_off_take_notice(&n) && n.reason == simqvfr::games::QvfrOffReason::GameBuild &&
                  n.detail == "demo: no eye pass",
              "qvfr_off through the host: one report, the mod's id in its detail");
        SqvfrHost older = h;
        older.size = static_cast<uint32_t>(offsetof(SqvfrHost, qvfr_off));
        simqvfr::games::qvfr_off_reset_for_tests();
        check(!sqvfr::qvfr_off(&older, SQVFR_QVFR_OFF_RENDERING, "x") && !simqvfr::games::qvfr_off_reported() &&
                  !sqvfr::qvfr_off_test(&older, SQVFR_QVFR_OFF_TEST_START),
              "qvfr_off from a core without it: nothing");
        simqvfr::games::qvfr_off_test_set_for_tests(1);
        check(sqvfr::qvfr_off_test(&mine, SQVFR_QVFR_OFF_TEST_START) &&
                  !sqvfr::qvfr_off_test(&mine, SQVFR_QVFR_OFF_TEST_RUNNING) &&
                  mine.qvfr_off_test(SQVFR_QVFR_OFF_TEST_VALUE) == 1,
              "qvfr_off_test through the host: the core's switch");
        simqvfr::games::qvfr_off_reset_for_tests();
    }

    // Sim-QVFR's internals: first-party extensions only, each the core's one copy.
    static SqvfrHost own = simqvfr::mod_api::host_table();
    own.modId = "internals";
    simqvfr::mod_api::mark_first_party(&own);
    const auto* diag = static_cast<const SqvfrExtDiagnostics*>(
        own.extension(&own, SQVFR_EXT_DIAGNOSTICS, SQVFR_EXT_DIAGNOSTICS_VERSION));
    const auto* sw =
        static_cast<const SqvfrExtSwitches*>(own.extension(&own, SQVFR_EXT_SWITCHES, SQVFR_EXT_SWITCHES_VERSION));
    const auto* am =
        static_cast<const SqvfrExtAftermath*>(own.extension(&own, SQVFR_EXT_AFTERMATH, SQVFR_EXT_AFTERMATH_VERSION));
    const auto* pc = static_cast<const SqvfrExtPassCensus*>(
        own.extension(&own, SQVFR_EXT_PASS_CENSUS, SQVFR_EXT_PASS_CENSUS_VERSION));
    const auto* mvc = static_cast<const SqvfrExtMultiViewCounters*>(
        own.extension(&own, SQVFR_EXT_MULTI_VIEW_COUNTERS, SQVFR_EXT_MULTI_VIEW_COUNTERS_VERSION));
    check(diag && diag->size == sizeof(SqvfrExtDiagnostics) && diag->probe_set_observer && diag->frame_part_add &&
              diag->d3d11_capture_armed && diag->request_game_exit,
          "sqvfr.diagnostics is filled");
    check(sw && sw->stock_wanted && sw->set_stock_active && sw->note_scene_frame && sw->car_lighting_bits,
          "sqvfr.switches is filled");
    check(am && am->built && am->enable_dumps && am->attach && am->mark && am->marking && am->set_marker_names &&
              am->after_removal && am->detach,
          "sqvfr.aftermath is filled");
    check(pc && pc->installed && pc->barrier_after_next_dispatch && pc->set_view_columns, "sqvfr.pass_census is filled");
    check(mvc && mvc->count && mvc->count(SQVFR_MVC_YEBIS_COPIES) == 0 && mvc->count(99) == 0,
          "sqvfr.multi_view_counters is filled");
    if (diag) {  // a frame part a mod times lands in the core's one copy
        (void)simqvfr::frame_part_take(simqvfr::FramePart::dlssEnd);
        diag->frame_part_add(static_cast<int32_t>(simqvfr::FramePart::dlssEnd), 1234);
        check(simqvfr::frame_part_take(simqvfr::FramePart::dlssEnd) == 1234, "a mod's frame part is the core's");
    }
    if (sw) {  // the shared switches are the core's one copy
        simqvfr::set_stock_wanted(true);
        check(sw->stock_wanted() == 1, "stock_wanted through the host is the core's");
        simqvfr::set_stock_wanted(false);
        sw->set_stock_active(1);
        check(simqvfr::stock_active(), "set_stock_active through the host reaches the core");
        sw->set_stock_active(0);
        const uint64_t frames = simqvfr::scene_frames();
        sw->note_scene_frame();
        check(simqvfr::scene_frames() == frames + 1, "note_scene_frame through the host counts in the core");
    }
    {  // a game's notice through the host (games/game_notice.h): the layer takes the latest once
        const auto* n = static_cast<const SqvfrExtNotice*>(own.extension(&own, SQVFR_EXT_NOTICE, SQVFR_EXT_NOTICE_VERSION));
        unsigned seen = 0;
        simqvfr::games::GameNotice before;
        simqvfr::games::game_notice_take(seen, before);
        bool shown = false;
        if (n && n->show) {
            n->show("ACC fixes ON", "automatic A/B\nframe 1800", 2500);
            simqvfr::games::GameNotice got;
            shown = simqvfr::games::game_notice_take(seen, got) && got.title == L"ACC fixes ON" && got.lines.size() == 2 &&
                    got.lines[1] == L"frame 1800" && got.ms == 2500 && !simqvfr::games::game_notice_take(seen, got);
        }
        check(shown, "sqvfr.notice: a first-party mod's headset notice reaches the core's queue, taken once");
    }
    {  // LMU's dash digits: the first-party mod's ask reaches the multi-view shader service
        const auto* sm = static_cast<const SqvfrExtScreenMarks*>(
            own.extension(&own, SQVFR_EXT_SCREEN_MARKS, SQVFR_EXT_SCREEN_MARKS_VERSION));
        const bool before = simqvfr::mvs::mvr_probe_screen_mark_twins_asked();
        bool reached = false;
        if (sm && sm->size == sizeof(SqvfrExtScreenMarks) && sm->want_twins) {
            sm->want_twins(1);
            reached = simqvfr::mvs::mvr_probe_screen_mark_twins_asked();
            sm->want_twins(0);
            reached = reached && !simqvfr::mvs::mvr_probe_screen_mark_twins_asked();
        }
        check(!before && reached,
              "sqvfr.screen_marks: off by default; a first-party mod's ask reaches the probe (and off "
              "again)");
    }
    static SqvfrHost community = simqvfr::mod_api::host_table();
    community.modId = "outsider";
    const char* internals[] = {
        SQVFR_EXT_DIAGNOSTICS,         SQVFR_EXT_SWITCHES, SQVFR_EXT_AFTERMATH,   SQVFR_EXT_PASS_CENSUS,
        SQVFR_EXT_MULTI_VIEW_COUNTERS, SQVFR_EXT_NOTICE,   SQVFR_EXT_SCREEN_MARKS};
    bool none = true;
    for (const char* name : internals)
        none = none && !community.extension(&community, name, 1);
    check(none, "a community mod gets none of Sim-QVFR's internals");
    // Nested bypasses balance (context_hooks.h's depth count).
    h.d3d11_hooks_bypass(1);
    h.d3d11_hooks_bypass(1);
    h.d3d11_hooks_bypass(0);
    h.d3d11_hooks_bypass(0);
    check(h.d3d11_hooks_installed() == 0, "no D3D11 hooks without an install");
    check(h.ini_path() != nullptr, "host entries answer");
    h.log(SQVFR_LOG_INFO, "mod_api_test: a line through the host table");
}

// SqvfrHost::view_rect: the compositor's rect for each view from the mod's start layout, then the live one; none before
// a start or for a view outside 0-3; an out struct written only as far as its size.
void host_view_rects() {
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    Recorder rec;  // eye columns
    simqvfr::mod_api::AdapterMod mod(rec);
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    if (!a) {
        check(false, "view_rect: the table is taken");
        return;
    }
    QvfrStart s;
    s.layout = simqvfr::views4_layout(0.6, 1.0, 1.0);
    check(a->qvfr_start(s), "view_rect: QVFR started");
    const int W = 4000, H = 3000;
    bool same = true;
    for (int v = 0; v < 4; ++v) {
        SqvfrRect r = sqvfr::sized<SqvfrRect>();
        const simqvfr::ViewRect want = simqvfr::views4_rect_eye_columns(s.layout, v, W, H);
        same = same && h.view_rect(&h, v, W, H, &r) == 1 && r.left == want.left && r.top == want.top &&
               r.width == want.width && r.height == want.height;
    }
    check(same, "view_rect: the eye-columns rects of the start's layout");
    SqvfrRect viaHelper;
    const simqvfr::ViewRect focus = simqvfr::views4_rect_eye_columns(s.layout, 2, W, H);
    check(sqvfr::view_rect(&h, 2, W, H, viaHelper) && viaHelper.top == focus.top && viaHelper.height == focus.height,
          "view_rect: mod.hpp's helper");
    SqvfrHost oldCore = h;
    oldCore.size = static_cast<uint32_t>(offsetof(SqvfrHost, view_rect));
    check(!sqvfr::view_rect(&oldCore, 2, W, H, viaHelper), "view_rect: a core without it, the helper says so");
    SqvfrRect r = sqvfr::sized<SqvfrRect>();
    r.left = 77;
    check(h.view_rect(&h, 4, W, H, &r) == 0 && h.view_rect(&h, -1, W, H, &r) == 0 && r.left == 77 &&
              h.view_rect(&h, 0, W, H, nullptr) == 0,
          "view_rect: no rect for a view outside 0-3");
    Views4Layout live = s.layout;
    live.live = true;
    live.width[0] = live.width[1] = live.width[2] = live.width[3] = 0.2;
    live.height[0] = 0.4;
    live.height[2] = live.height[3] = 0.5;
    a->qvfr_set_live_layout(live);
    const simqvfr::ViewRect want = simqvfr::views4_rect_eye_columns(live, 3, W, H);
    check(h.view_rect(&h, 3, W, H, &r) == 1 && r.left == want.left && r.top == want.top && r.width == want.width &&
              r.height == want.height,
          "view_rect: the live layout's rect after qvfr_set_live_layout");
    SqvfrRect older = {};
    older.size = static_cast<uint32_t>(offsetof(SqvfrRect, width));
    older.width = -5;
    check(h.view_rect(&h, 3, W, H, &older) == 1 && older.left == want.left && older.width == -5,
          "view_rect: an older out struct written only as far as its size");
}

// Separate views with room beside each eye (SqvfrHost::view_rect_in_image): each view's rect in its own eye's image, from
// the layout's own maths (Views4Layout: beside_scale, layer_width, views4_live_one_size); 0 for another layout.
void host_view_rects_in_image() {
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    struct Separate final : sqvfr::Mod {
        int32_t has_qvfr() override { return 1; }
        int32_t qvfr_separate_views() override { return 1; }
        bool qvfr_start(const SqvfrQvfrStart&) override { return true; }
    } mod;
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    if (!a) {
        check(false, "view_rect_in_image: the table is taken");
        return;
    }
    // Periphery 50%, focus views 60% x 45% of the native eye: the image the outer view's shape, beside_scale() times it.
    QvfrStart s;
    s.layout = simqvfr::views4_layout(0.5, 0.6, 0.45);
    s.layout.secondViewRoom = s.layout.secondViewBeside = true;
    check(a->qvfr_start(s), "view_rect_in_image: QVFR started (separate views, room beside)");
    const Views4Layout& l = s.layout;
    const int native = 2000;
    const int W = static_cast<int>(l.layer_width() * native), H = static_cast<int>(l.layer_height() * native);
    SqvfrRect r[4];
    bool all = true;
    for (int v = 0; v < 4; ++v) {
        r[v] = sqvfr::sized<SqvfrRect>();
        all = all && h.view_rect_in_image(&h, v, W, H, &r[v]) == 1;
    }
    char what[300];
    std::snprintf(what, sizeof(what),
                  "view_rect_in_image: image %dx%d (beside_scale %.4f): eye %dx%d at 0,0, focus %dx%d at %d,%d", W, H,
                  l.beside_scale(), r[0].width, r[0].height, r[2].width, r[2].height, r[2].left, r[2].top);
    // The eye: the outer view's size (the image 1 / beside_scale of it each way); its focus view beside it at its own
    // size, inside the image.
    check(all && r[0].left == 0 && r[0].top == 0 && std::abs(r[0].width - native * l.outer_width()) <= 1 &&
              std::abs(r[0].height - native * l.outer_height()) <= 1 &&
              std::abs(r[0].width - W / l.beside_scale()) <= 1 && r[2].left == r[0].width && r[2].top == 0 &&
              std::abs(r[2].width - native * l.focus) <= 1 && std::abs(r[2].height - native * l.focusHeight) <= 1 &&
              r[2].left + r[2].width <= W && r[2].height <= H && r[1].width == r[0].width && r[3].left == r[2].left &&
              r[3].width == r[2].width,
          what);
    SqvfrRect viaHelper;
    check(sqvfr::view_rect_in_image(&h, 2, W, H, viaHelper) && viaHelper.left == r[2].left && viaHelper.width == r[2].width,
          "view_rect_in_image: mod.hpp's helper");
    SqvfrHost oldCore = h;
    oldCore.size = static_cast<uint32_t>(offsetof(SqvfrHost, view_rect_in_image));
    check(!sqvfr::view_rect_in_image(&oldCore, 2, W, H, viaHelper), "view_rect_in_image: a core without it, the helper says so");
    SqvfrRect untouched = sqvfr::sized<SqvfrRect>();
    untouched.left = 77;
    check(h.view_rect_in_image(&h, 4, W, H, &untouched) == 0 && h.view_rect_in_image(&h, -1, W, H, &untouched) == 0 &&
              h.view_rect_in_image(&h, 0, 0, H, &untouched) == 0 && untouched.left == 77 &&
              h.view_rect_in_image(&h, 0, W, H, nullptr) == 0,
          "view_rect_in_image: none for a view outside 0-3 or an empty image");
    // Live sizes (the layer's live layout for separate views): periphery 40%, focus 50% x 40%, as the layer lays them out.
    const Views4Layout live = simqvfr::views4_live_one_size(l, 0.4, 0.5, 0.4);
    a->qvfr_set_live_layout(live);
    SqvfrRect e = sqvfr::sized<SqvfrRect>(), f = sqvfr::sized<SqvfrRect>();
    const bool liveOk = h.view_rect_in_image(&h, 0, W, H, &e) == 1 && h.view_rect_in_image(&h, 2, W, H, &f) == 1;
    std::snprintf(what, sizeof(what), "view_rect_in_image: live, eye %dx%d, focus %dx%d at %d", e.width, e.height, f.width,
                  f.height, f.left);
    check(liveOk && std::abs(e.width - 2 * live.width[0] * W) <= 1 && std::abs(e.width - native * 0.4 * l.cropWidth) <= 1 &&
              std::abs(e.height - native * 0.4) <= 1 && f.left == e.width && std::abs(f.width - native * 0.5) <= 1 &&
              std::abs(f.height - native * 0.4) <= 1,
          what);
    // Another layout: no room (the layer without multi-view), or twice each way (lmu_mvr_beside=0), or eye columns.
    QvfrStart plain;
    plain.layout = simqvfr::views4_layout(0.5, 0.6, 0.45);
    a->qvfr_start(plain);
    SqvfrRect none = sqvfr::sized<SqvfrRect>();
    const bool noRoom = h.view_rect_in_image(&h, 0, W, H, &none) == 0;
    plain.layout.secondViewRoom = true;
    a->qvfr_start(plain);
    check(noRoom && h.view_rect_in_image(&h, 2, W, H, &none) == 0,
          "view_rect_in_image: 0 without room beside the eyes (no multi-view, or twice each way)");
    Recorder columns;
    simqvfr::mod_api::AdapterMod columnsMod(columns);
    const SqvfrMod ct = sqvfr::mod_table(columnsMod, "testgame");
    auto c = PluginAdapter::create(&test_game(), &ct, why);
    if (c) {
        c->qvfr_start(s);
        check(h.view_rect_in_image(&h, 0, W, H, &none) == 0, "view_rect_in_image: 0 for eye columns (view_rect's)");
    }
}

}  // namespace mod_api_test_impl

using namespace mod_api_test_impl;

// The appended copy entries (SQVFR_D3D11_COPY_*: copy / copy_after) and resolve_replace, through the host with a mod's
// C observers on WARP: not wanted, nothing new is hooked and the copies are D3D11's own byte for byte (the observers,
// set, never called); wanted, each copy is seen with its arguments, a copy the observer answers isn't passed on (the
// destination untouched), one it lets through is D3D11's; a resolve the observer answers isn't passed on, `resolved`
// still runs. Run before anything in this process asks for the copy entries (the hooks stay in d3d11's code).
struct CopySeen {
    int copies = 0, afters = 0, afterReplaced = 0, resolves = 0, resolved = 0;
    SqvfrCopyCall last = {};
    void* replaceDst = nullptr;  // a copy into this one is answered by the observer
    bool replaceResolve = false;
} copySeen;
void* copyContext = nullptr;

void host_d3d11_copy_hooks_on_warp() {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "a WARP device (copies)");
        return;
    }
    copyContext = context.Get();
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    // Two 16x8 RGBA8 textures with known contents, a staging one to read back, and a multisampled one to resolve.
    const auto make = [&](UINT samples, D3D11_USAGE usage, UINT bind, UINT cpu, uint8_t fill, ComPtr<ID3D11Texture2D>& t) {
        D3D11_TEXTURE2D_DESC td = {16, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {samples, 0}, usage, bind, cpu, 0};
        std::vector<uint8_t> px(16 * 8 * 4, fill);
        D3D11_SUBRESOURCE_DATA init = {px.data(), 16 * 4, 0};
        return SUCCEEDED(device->CreateTexture2D(&td, samples > 1 ? nullptr : &init, &t));
    };
    ComPtr<ID3D11Texture2D> a, b, staging, ms;
    check(make(1, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0x11, a) &&
              make(1, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0x22, b) &&
              make(1, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, staging) &&
              make(4, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0, ms),
          "the copy test's textures");
    if (!a || !b || !staging || !ms)
        return;
    const auto first_byte = [&](ID3D11Texture2D* t) {
        context->CopyResource(staging.Get(), t);
        D3D11_MAPPED_SUBRESOURCE m = {};
        int v = -1;
        if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            v = static_cast<const uint8_t*>(m.pData)[0];
            context->Unmap(staging.Get(), 0);
        }
        return v;
    };
    SqvfrD3D11Observers o = sqvfr::sized<SqvfrD3D11Observers>();
    o.copy = [](void* c, const SqvfrCopyCall* call) -> int32_t {
        if (c != copyContext)
            return 0;
        ++copySeen.copies;
        copySeen.last = *call;
        return call->dst == copySeen.replaceDst ? 1 : 0;
    };
    o.copy_after = [](void* c, const SqvfrCopyCall*, int32_t replaced) {
        if (c != copyContext)
            return;
        ++copySeen.afters;
        copySeen.afterReplaced += replaced ? 1 : 0;
    };
    o.resolve_replace = [](void* c, void*, uint32_t, void*, uint32_t, uint32_t) -> int32_t {
        if (c != copyContext)
            return 0;
        ++copySeen.resolves;
        return copySeen.replaceResolve ? 1 : 0;
    };
    o.resolved = [](void* c, void*, uint32_t, void*, uint32_t, uint32_t) {
        if (c == copyContext)
            ++copySeen.resolved;
    };

    // ---- Not wanted: nothing new hooked, the copies D3D11's own ----
    const int hookedBefore = simqvfr::context_hooks::stats().functions;
    check(h.d3d11_hooks_install(context.Get(), 1u << SQVFR_D3D11_DRAW, &o) == 1, "install without the copy entries");
    const int hookedAfter = simqvfr::context_hooks::stats().functions;
    context->CopyResource(a.Get(), b.Get());
    const int plainCopy = first_byte(a.Get());
    const D3D11_BOX box = {0, 0, 0, 4, 4, 1};
    context->CopySubresourceRegion(b.Get(), 0, 2, 2, 0, staging.Get(), 0, &box);  // (staging -> default: allowed)
    h.d3d11_hooks_uninstall();
    char what[256];
    std::snprintf(what, sizeof(what), "copy entries not wanted: no new d3d11 function hooked (%d before, %d after), the "
                                      "observers never called, CopyResource D3D11's own (0x%02x)",
                  hookedBefore, hookedAfter, plainCopy);
    check(hookedAfter == hookedBefore && copySeen.copies == 0 && copySeen.afters == 0 && plainCopy == 0x22, what);

    // ---- Wanted ----
    const uint32_t wanted = (1u << SQVFR_D3D11_COPY_RESOURCE) | (1u << SQVFR_D3D11_COPY_SUBRESOURCE_REGION) |
                            (1u << SQVFR_D3D11_COPY_SUBRESOURCE_REGION1) | (1u << SQVFR_D3D11_RESOLVE_SUBRESOURCE);
    check(h.d3d11_hooks_install(context.Get(), wanted, &o) == 1, "install with the copy entries");
    check(simqvfr::context_hooks::stats().functions > hookedAfter, "the copy entries' d3d11 functions hooked");
    // Fresh contents: a = 0x11 again (UpdateSubresource isn't observed here).
    std::vector<uint8_t> px(16 * 8 * 4, 0x11);
    context->UpdateSubresource(a.Get(), 0, nullptr, px.data(), 16 * 4, 0);
    context->CopyResource(a.Get(), b.Get());  // let through
    check(copySeen.copies == 1 && copySeen.last.entry == SQVFR_D3D11_COPY_RESOURCE && copySeen.last.dst == a.Get() &&
              copySeen.last.src == b.Get() && copySeen.last.size == sizeof(SqvfrCopyCall) && copySeen.afters == 1 &&
              copySeen.afterReplaced == 0 && first_byte(a.Get()) == 0x22,
          "CopyResource seen with its arguments (dst, src), let through: D3D11's copy done, copy_after told");
    // (first_byte's own CopyResource into the staging texture is seen too: counts from here.)
    copySeen = CopySeen();
    context->UpdateSubresource(a.Get(), 0, nullptr, px.data(), 16 * 4, 0);
    copySeen.replaceDst = a.Get();
    context->CopyResource(a.Get(), b.Get());  // answered by the observer: not passed on
    copySeen.replaceDst = nullptr;
    check(copySeen.copies == 1 && copySeen.afterReplaced == 1 && first_byte(a.Get()) == 0x11,
          "a CopyResource the observer answers isn't passed on (the destination untouched), copy_after told replaced");
    copySeen = CopySeen();
    context->CopySubresourceRegion(b.Get(), 0, 3, 2, 0, a.Get(), 0, &box);
    check(copySeen.copies == 1 && copySeen.last.entry == SQVFR_D3D11_COPY_SUBRESOURCE_REGION && copySeen.last.dst == b.Get() &&
              copySeen.last.dstX == 3 && copySeen.last.dstY == 2 && copySeen.last.src == a.Get() && copySeen.last.box &&
              static_cast<const D3D11_BOX*>(copySeen.last.box)->right == 4,
          "CopySubresourceRegion seen with its arguments (place, box)");
    ComPtr<ID3D11DeviceContext1> context1;
    if (SUCCEEDED(context.As(&context1))) {
        copySeen = CopySeen();
        context1->CopySubresourceRegion1(b.Get(), 0, 1, 1, 0, a.Get(), 0, &box, D3D11_COPY_DISCARD);
        check(copySeen.copies == 1 && copySeen.last.entry == SQVFR_D3D11_COPY_SUBRESOURCE_REGION1 &&
                  copySeen.last.flags == D3D11_COPY_DISCARD && copySeen.last.dstX == 1,
              "CopySubresourceRegion1 seen with its flags");
    }
    copySeen = CopySeen();
    context->UpdateSubresource(b.Get(), 0, nullptr, px.data(), 16 * 4, 0);  // b = 0x11
    const float red[4] = {1, 0, 0, 1};
    ComPtr<ID3D11RenderTargetView> msRtv;
    device->CreateRenderTargetView(ms.Get(), nullptr, &msRtv);
    context->ClearRenderTargetView(msRtv.Get(), red);
    copySeen.replaceResolve = true;
    context->ResolveSubresource(b.Get(), 0, ms.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    const int kept = first_byte(b.Get());
    copySeen.replaceResolve = false;
    context->ResolveSubresource(b.Get(), 0, ms.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    const int resolved = first_byte(b.Get());
    check(copySeen.resolves == 2 && copySeen.resolved == 2 && kept == 0x11 && resolved == 0xff,
          "a ResolveSubresource the observer answers isn't passed on (`resolved` still told); one it lets through is "
          "D3D11's");
    h.d3d11_hooks_uninstall();
    copySeen = CopySeen();
    context->CopyResource(a.Get(), b.Get());
    check(copySeen.copies == 0, "nothing observed after uninstall");
}
