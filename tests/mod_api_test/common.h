// mod_api_test (tests/mod_api_test/): what its parts share: the check counter, the test game, the fake mod and the
// recording adapter (definitions that are not inline: common.cpp), and every test the main runs.
#pragma once

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include "games/scssoftware/adapter.h"
#include "version_compare.h"
#include "games/scssoftware/ats/game.h"
#include "games/scssoftware/ets2/game.h"
#include "games/ac/game.h"
#include "games/adapter.h"
#include "games/lmu/game.h"
#include "games/identity_adapter.h"
#include "games/qvfr_off.h"
#include "layer/framegen.h"
#include "engine/d3d12_multiview.h"
#include "games/ace/focus_quality.h"
#include "log.h"
#include "probe/frame_parts.h"
#include "quad/eye_off.h"
#include "quad/focus_mask.h"
#include "quad/showcase.h"
#include "mod_api/adapter_mod.h"
#include "mod_api/convert.h"
#include "mod_api/host_services.h"
#include "mod_api/mod_ext.h"
#include "games/game_notice.h"
#include "mod_api/mod_loader.h"
#include "mod_api/mod_trust.h"
#include "sha256_file.h"
#include "mod_api/mod.hpp"
#include "mod_api/mod_multi_view.hpp"
#include "engine/multi_view_shaders.h"
#include "engine/multi_view_shaders_abi.h"
#include "engine/context_hooks.h"
#include "engine/upscale_service.h"
#include "engine/vectors_service.h"
#include "mod_api/plugin_adapter.h"
#include "quad/regulator_settings.h"

namespace mod_api_test_impl {

using simqvfr::DlssSettings;
using simqvfr::FocusArea;
using simqvfr::NrSettings;
using simqvfr::Views4Frame;
using simqvfr::Views4Layout;
using simqvfr::games::GameAdapter;
using simqvfr::games::GameInfo;
using simqvfr::games::QvfrStart;
using simqvfr::mod_api::PluginAdapter;

extern int failures;
void check(bool ok, const char* what);
const GameInfo& test_game();

// A mod answering every query with `answer` (0, 1 or kDefault), counting its calls.
class FakeMod final : public sqvfr::Mod {
public:
    int32_t answer = sqvfr::Mod::kDefault;
    int starts = 0, frameEnds = 0;
    int32_t has_qvfr() override { return answer; }
    int32_t qvfr_eye_columns() override { return answer; }
    int32_t qvfr_live_resolution() override { return answer; }
    int32_t qvfr_composable() override { return answer; }
    uint32_t hang_watch_s() override { return answer > 0 ? 77u : 0u; }
    bool qvfr_start(const SqvfrQvfrStart&) override {
        ++starts;
        return true;
    }
    void qvfr_frame_end() override { ++frameEnds; }
};

// A core-side adapter keeping what it was given, and handing back a frame and views to check the way back.
class Recorder final : public GameAdapter {
public:
    QvfrStart start;
    std::wstring startIni;
    Views4Layout live;
    DlssSettings dlss;
    NrSettings nr;
    FocusArea area;
    int margin = 0;
    bool maskOn = false;
    LiveView view;
    Views4Frame frame;
    float gaze[2][2] = {};
    bool valid[2] = {};
    XrSwapchain chain = XR_NULL_HANDLE;
    const XrFrameEndInfo* frameEndIn = nullptr;

    const GameInfo* info() const override { return &test_game(); }
    bool qvfr_eye_columns() const override { return true; }
    unsigned hang_watch_s() const override { return 45; }
    bool qvfr_start(const QvfrStart& s) override {
        start = s;
        startIni = s.ini ? s.ini : L"";
        return true;
    }
    void qvfr_set_gaze(const float (&tan)[2][2], const bool (&v)[2], bool) override {
        std::memcpy(gaze, tan, sizeof(gaze));
        valid[0] = v[0];
        valid[1] = v[1];
    }
    void qvfr_set_live_layout(const Views4Layout& l) override { live = l; }
    void qvfr_set_live(double, double, double, bool) override {}
    void qvfr_set_focus_mask(bool on, const FocusArea& a, int m) override {
        maskOn = on;
        area = a;
        margin = m;
    }
    void qvfr_set_dlss(const DlssSettings& d) override { dlss = d; }
    void qvfr_set_nr(const NrSettings& n) override { nr = n; }
    bool qvfr_dlss_held() override { return true; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
        render[0] = 3000;
        render[1] = 1500;
        output[0] = 3100;
        output[1] = 1600;
    }
    bool qvfr_take_frame(Views4Frame& f) override {
        f = frame;
        return true;
    }
    bool qvfr_latest_frame(Views4Frame& f) override {
        f = frame;
        return true;
    }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_jitter_views(XrView* views, uint32_t count) override {
        for (uint32_t i = 0; i < count; ++i)
            views[i].fov.angleLeft += 0.25f;
    }
    void qvfr_frame_end() override {}
    simqvfr::games::QvfrMultiView qvfr_multi_view() const override { return simqvfr::games::QvfrMultiView::software; }
    void live_view(const LiveView& v) override { view = v; }
    void swapchain_releasing(XrSwapchain c) override { chain = c; }
    const XrFrameEndInfo* adjust_frame_end(const XrFrameEndInfo* info, PFN_xrEnumerateSwapchainImages) override {
        frameEndIn = info;
        return info;
    }
};

void refuses_other_tables();
void defaults_beyond_the_table();
void structs_round_trip();
void sized_structs();
void host_names_the_game();
void scs_through_the_tables();
void trust_rules();
void scs_dll_through_the_loader();
void scs_dll_binds_older_cores();
void host_d3d11_hooks_on_warp();
void host_table_filled();
void host_view_rects();
void host_view_rects_in_image();
void game_code_first_party_only();
void sdk_example_loads();
void ac_mod_loads();
void mod_adds_a_game();
void mod_reads_its_settings();
void focus_images_through_the_tables();
void adapter_qvfr_through_the_tables();
void focus_views_through_the_tables();
void mod_faults_turn_it_off();

}  // namespace mod_api_test_impl

void patches_game_code_tier();
void core_refuses_newer_mods();
void focus_images_path_for_any_mod();
void online_path_for_community_mods();
void online_path_fails_closed();
void multi_view_remap_maths();
void fixation_aim_through_the_tables();
void periphery_next_start_through_the_tables();
void framegen_paced_d3d12_through_the_tables();
void framegen_through_the_tables();
void host_d3d11_copy_hooks_on_warp();
void d3d12_multiview_append();
void host_focus_mask_mesh();
void host_vectors_older_mod();
void host_vectors_volumes_older_mod();
void host_vectors_volumes_d3d12_older_mod();
void host_upscale_older_mod();
