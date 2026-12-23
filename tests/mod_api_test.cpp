// Offline check of the game-mod ABI (src/mod_api): PluginAdapter refuses tables of another ABI, too short or for
// another game; an entry beyond a table's size, a null one, or a query answered below 0 gets GameAdapter's default;
// every struct survives the trip core -> C table -> C++ mod -> core (AdapterMod over a recording GameAdapter); the mod
// is told which game it is in; and SCS Software's two games, still built in, reach the layer through one mod's tables.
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
#include "engine/multi_view_shaders_abi.h"
#include "engine/context_hooks.h"
#include "engine/upscale_service.h"
#include "engine/vectors_service.h"
#include "mod_api/plugin_adapter.h"
#include "quad/regulator_settings.h"

namespace {

using simqvfr::DlssSettings;
using simqvfr::FocusArea;
using simqvfr::NrSettings;
using simqvfr::Views4Frame;
using simqvfr::Views4Layout;
using simqvfr::games::GameAdapter;
using simqvfr::games::GameInfo;
using simqvfr::games::QvfrStart;
using simqvfr::mod_api::PluginAdapter;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

// A game for the tests: live resolution on, so the defaults that read GameInfo are visible.
const GameInfo& test_game() {
    static const GameInfo g = [] {
        GameInfo i = {"testgame", L"Test Game", L"TG", L"test.exe", L"Test", L"", L"1", L"-vr"};
        i.features.liveResolution = true;
        return i;
    }();
    return g;
}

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

void refuses_other_tables() {
    std::string why;
    check(!PluginAdapter::create(&test_game(), nullptr, why) && !why.empty(), "a null table is refused");

    FakeMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    check(PluginAdapter::create(&test_game(), &t, why) != nullptr && why.empty(), "a good table is taken");

    SqvfrMod other = t;
    other.abi = SQVFR_ABI_VERSION + 1;
    check(!PluginAdapter::create(&test_game(), &other, why) && why.find("ABI") != std::string::npos,
          "another ABI version is refused");

    other = t;
    other.size = 8;  // size and abi only
    check(!PluginAdapter::create(&test_game(), &other, why), "a table shorter than its header is refused");

    other = t;
    other.gameId = "othergame";
    check(!PluginAdapter::create(&test_game(), &other, why) && why.find("othergame") != std::string::npos,
          "another game's table is refused");
    other.gameId = nullptr;
    check(!PluginAdapter::create(&test_game(), &other, why), "a table naming no game is refused");

    // A mod refusing the core (its entry returns null).
    check(!PluginAdapter::load(&test_game(), [](const SqvfrHost*) -> const SqvfrMod* { return nullptr; }, why),
          "an entry returning no table is refused");
    check(!PluginAdapter::load(&test_game(), nullptr, why), "no entry point is refused");
}

void defaults_beyond_the_table() {
    FakeMod mod;
    mod.answer = 0;  // every query "no": what the core must ignore where the table doesn't reach
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    t.size = offsetof(SqvfrMod, has_qvfr);  // the header alone: an "older" mod with no entries
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "a header-only table is taken");
    if (!a)
        return;
    check(a->info() == &test_game(), "the identity is the core's");
    check(a->has_qvfr(), "has_qvfr beyond the table: GameAdapter's true");
    check(a->qvfr_composable(), "qvfr_composable beyond the table: has_qvfr's");
    check(a->qvfr_live_resolution(), "qvfr_live_resolution beyond the table: from GameInfo");
    check(!a->qvfr_eye_columns(), "qvfr_eye_columns beyond the table: false");
    check(a->hang_watch_s() == 30, "hang_watch_s beyond the table: 30");
    check(!a->qvfr_start(QvfrStart{}), "qvfr_start beyond the table: refused (QVFR off)");
    check(mod.starts == 0, "an entry beyond the table is never called");
    a->qvfr_frame_end();
    check(mod.frameEnds == 0, "a void entry beyond the table is never called");
    int render[2] = {5, 5}, output[2] = {5, 5};
    a->qvfr_target_sizes(render, output);
    check(render[0] == 0 && output[1] == 0, "qvfr_target_sizes beyond the table: zeros");
    Views4Frame f;
    check(!a->qvfr_take_frame(f), "qvfr_take_frame beyond the table: no frame");

    // Cut in the middle: has_qvfr reached (answers 0), qvfr_start not.
    t.size = offsetof(SqvfrMod, qvfr_start);
    a = PluginAdapter::create(&test_game(), &t, why);
    check(a && !a->has_qvfr(), "an entry within the table is the mod's answer");
    check(a && !a->qvfr_composable(), "qvfr_composable reached: the mod's 0");
    check(a && !a->qvfr_start(QvfrStart{}) && mod.starts == 0, "qvfr_start just past the size is not called");

    // A null entry inside the table: the default too.
    t = sqvfr::mod_table(mod, "testgame");
    t.has_qvfr = nullptr;
    a = PluginAdapter::create(&test_game(), &t, why);
    check(a && a->has_qvfr(), "a null entry: the default");

    // The whole table: kDefault answers are the core's, others the mod's.
    t = sqvfr::mod_table(mod, "testgame");
    mod.answer = sqvfr::Mod::kDefault;
    a = PluginAdapter::create(&test_game(), &t, why);
    check(a && a->has_qvfr() && !a->qvfr_eye_columns() && a->hang_watch_s() == 30,
          "kDefault answers: GameAdapter's");
    mod.answer = 1;
    check(a && a->qvfr_eye_columns() && a->hang_watch_s() == 77, "1: the mod's");
    check(a && a->qvfr_start(QvfrStart{}) && mod.starts == 1, "qvfr_start in the table is called");
}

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

bool same(const Views4Layout& a, const Views4Layout& b) {
    bool ok = a.outer == b.outer && a.focus == b.focus && a.focusHeight == b.focusHeight && a.cropWidth == b.cropWidth &&
              a.cropHeight == b.cropHeight && a.layerFloor == b.layerFloor && a.live == b.live &&
              a.sharedColumnWidth == b.sharedColumnWidth && a.secondViewRoom == b.secondViewRoom &&
              a.secondViewBeside == b.secondViewBeside;
    for (int v = 0; v < 4; ++v)
        ok = ok && a.width[v] == b.width[v] && a.height[v] == b.height[v];
    return ok;
}

bool same(const Views4Frame& a, const Views4Frame& b) {
    bool ok = a.live == b.live && a.eyesOnly == b.eyesOnly;
    for (int e = 0; e < 2; ++e) {
        for (int i = 0; i < 4; ++i)
            ok = ok && a.outerTan[e][i] == b.outerTan[e][i] && a.focusTan[e][i] == b.focusTan[e][i];
        ok = ok && a.turn[e].x == b.turn[e].x && a.turn[e].y == b.turn[e].y && a.turn[e].z == b.turn[e].z &&
             a.turn[e].w == b.turn[e].w;
    }
    for (int v = 0; v < 4; ++v)
        ok = ok && a.width[v] == b.width[v] && a.height[v] == b.height[v] && a.renderWidth[v] == b.renderWidth[v] &&
             a.renderHeight[v] == b.renderHeight[v];
    return ok;
}

Views4Layout odd_layout() {
    Views4Layout l;
    l.outer = 0.61;
    l.focus = 1.37;
    l.focusHeight = 1.21;
    l.cropWidth = 0.93;
    l.cropHeight = 0.87;
    for (int v = 0; v < 4; ++v) {
        l.width[v] = 0.1 + 0.05 * v;
        l.height[v] = 0.9 - 0.1 * v;
    }
    l.layerFloor = 0.44;
    l.live = true;
    l.sharedColumnWidth = true;
    l.secondViewRoom = true;
    l.secondViewBeside = true;
    return l;
}

void structs_round_trip() {
    Recorder rec;
    simqvfr::mod_api::AdapterMod mod(rec);
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "the forwarding table is taken");
    if (!a)
        return;

    check(a->qvfr_eye_columns() && a->hang_watch_s() == 45 && a->qvfr_dlss_held(), "queries forward the adapter's");
    check(a->qvfr_multi_view() == simqvfr::games::QvfrMultiView::software, "the multi-view badge round-trips");

    QvfrStart s;
    s.layout = odd_layout();
    s.focusFraction = 0.31;
    s.focusFractionY = 0.27;
    s.dlssLive = false;
    s.focusCull = true;
    s.focusCullScale = 1.6;
    s.focusCullGaze = true;
    s.ini = L"C:\\run\\sim-qvfr.ini";
    check(a->qvfr_start(s), "qvfr_start forwards");
    check(same(rec.start.layout, s.layout) && rec.start.focusFraction == s.focusFraction &&
              rec.start.focusFractionY == s.focusFractionY && rec.start.dlssLive == s.dlssLive &&
              rec.start.focusCull == s.focusCull && rec.start.focusCullScale == s.focusCullScale &&
              rec.start.focusCullGaze == s.focusCullGaze && rec.startIni == s.ini,
          "QvfrStart round-trips");

    a->qvfr_set_live_layout(odd_layout());
    check(same(rec.live, odd_layout()), "Views4Layout round-trips");

    const float tan[2][2] = {{0.1f, -0.2f}, {0.3f, 0.4f}};
    const bool valid[2] = {true, false};
    a->qvfr_set_gaze(tan, valid, true);
    check(std::memcmp(rec.gaze, tan, sizeof(tan)) == 0 && rec.valid[0] && !rec.valid[1], "the gaze round-trips");

    DlssSettings d;
    d.on = true;
    d.folder = L"D:\\dlss";
    d.focusScale = 67;
    d.focusPreset = 6;
    d.eyePreset = 13;
    d.textureSharpening = 2;
    d.carVectors = false;
    d.upscaler = 1;
    d.lightGlow = 200;  // appended in 2.0.0: these three crossed as 0 before
    d.carMotion = 1;
    d.fsrVersion = 3;
    a->qvfr_set_dlss(d);
    check(rec.dlss == d, "DlssSettings round-trip (light glow, cars' motion and FSR version too)");

    NrSettings n;
    n.on = true;
    n.folder = L"E:\\nr";
    n.preset = 2;
    n.style = 1;
    n.intensity = 55;
    n.localTone = 150;
    n.localStructure = 20;
    n.autoMask = true;
    n.periphery = true;
    n.focusScale = 80;
    n.peripheryScale = 40;
    n.workingLimit = 25;
    n.peripheryCoverage = 70;
    n.edgeBlend = 15;
    n.beforeDlss = true;
    n.exposure = 120;
    n.inputGamma = false;
    n.autoExposure = false;
    n.maxGain = 200;
    n.saveFrames = 3;
    a->qvfr_set_nr(n);
    check(rec.nr == n, "NrSettings round-trip");

    FocusArea area;
    for (int i = 0; i < 2 * simqvfr::kFocusPointsMax; ++i)
        area.point[i] = 0.01f * i;
    area.points = 7;
    area.radius = 0.2f;
    area.aspect = 1.3f;
    area.visible[0] = 0.1f;
    area.visible[3] = 0.9f;
    a->qvfr_set_focus_mask(true, area, 9);
    check(rec.maskOn && rec.area == area && rec.margin == 9, "FocusArea round-trips");

    GameAdapter::LiveView v;
    v.periphery = 0.6;
    v.focusX = 0.33;
    v.focusY = 0.29;
    v.density = 1.4;
    v.feather = 0.2;
    v.cornerRadius = 0.5;
    v.border = true;
    v.borderColor[2] = 0.5f;
    v.gaze = false;
    v.sharpness = 0.45;
    v.grade[0] = 1.5f;
    v.grade[2] = 1002048.0f;
    a->live_view(v);
    check(rec.view.periphery == v.periphery && rec.view.focusX == v.focusX && rec.view.focusY == v.focusY &&
              rec.view.density == v.density && rec.view.feather == v.feather &&
              rec.view.cornerRadius == v.cornerRadius && rec.view.border == v.border &&
              std::memcmp(rec.view.borderColor, v.borderColor, sizeof(v.borderColor)) == 0 && rec.view.gaze == v.gaze &&
              rec.view.sharpness == v.sharpness && std::memcmp(rec.view.grade, v.grade, sizeof(v.grade)) == 0,
          "LiveView round-trips");

    for (int e = 0; e < 2; ++e) {
        for (int i = 0; i < 4; ++i) {
            rec.frame.outerTan[e][i] = 0.1f * (i + 1) + e;
            rec.frame.focusTan[e][i] = -0.05f * (i + 1) - e;
        }
        rec.frame.turn[e] = {0.01f * e, 0.02f, 0.03f, 0.99f};
    }
    rec.frame.live = true;
    rec.frame.eyesOnly = true;
    for (int i = 0; i < 4; ++i) {
        rec.frame.width[i] = 0.2 + i;
        rec.frame.height[i] = 0.3 + i;
        rec.frame.renderWidth[i] = 0.4 + i;
        rec.frame.renderHeight[i] = 0.5 + i;
    }
    Views4Frame got;
    check(a->qvfr_take_frame(got) && same(got, rec.frame), "Views4Frame round-trips (take)");
    Views4Frame latest;
    check(a->qvfr_latest_frame(latest) && same(latest, rec.frame), "Views4Frame round-trips (latest)");

    int render[2] = {}, output[2] = {};
    a->qvfr_target_sizes(render, output);
    check(render[0] == 3000 && render[1] == 1500 && output[0] == 3100 && output[1] == 1600, "target sizes round-trip");

    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    int marker = 0;
    views[1].next = &marker;
    for (int i = 0; i < 2; ++i) {
        views[i].pose.orientation = {0.1f, 0.2f, 0.3f, 0.9f};
        views[i].pose.position = {1.f, 2.f, 3.f};
        views[i].fov = {-0.8f, 0.7f, 0.6f, -0.5f};
    }
    a->qvfr_jitter_views(views, 2);
    check(views[0].fov.angleLeft == -0.8f + 0.25f && views[1].fov.angleRight == 0.7f &&
              views[1].pose.position.z == 3.f && views[1].type == XR_TYPE_VIEW && views[1].next == &marker,
          "XrView jitter comes back, type and next kept");

    const XrSwapchain chain = reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(0x1234567890ull));
    a->swapchain_releasing(chain);
    check(rec.chain == chain, "an XrSwapchain handle round-trips");

    XrFrameEndInfo fe = {XR_TYPE_FRAME_END_INFO};
    check(a->adjust_frame_end(&fe, nullptr) == &fe && rec.frameEndIn == &fe, "adjust_frame_end passes the frame");
}

// The sized-struct rules (mod_api.h): a struct read as far as its size, an out struct written as far as its, an array
// walked by its first element's size; and a mod built with an older, shorter struct still reads the fields it has.
void sized_structs() {
    SqvfrLiveView older = sqvfr::sized<SqvfrLiveView>();
    older.periphery = 0.5;
    older.focusX = 0.3;
    older.border = 1;
    older.size = static_cast<uint32_t>(offsetof(SqvfrLiveView, feather));  // a struct of a build before `feather`
    const SqvfrLiveView read = sqvfr::read_sized(&older);
    check(read.size == sizeof(SqvfrLiveView) && read.periphery == 0.5 && read.focusX == 0.3 && read.border == 0,
          "read_sized: the fields the size covers, zero past it");
    SqvfrLiveView core200 = sqvfr::sized<SqvfrLiveView>();  // a 2.0.0 core's struct: no sharpness or grade yet
    core200.gaze = 1;
    core200.sharpness = 0.7;
    core200.grade[0] = 2;
    core200.size = static_cast<uint32_t>(offsetof(SqvfrLiveView, sharpness));
    const SqvfrLiveView read200 = sqvfr::read_sized(&core200);
    check(read200.gaze == 1 && read200.sharpness == 0 && read200.grade[0] == 0,
          "read_sized: a 2.0.0 core's LiveView reads no sharpening and no colour correction");
    SqvfrLiveView none = sqvfr::read_sized(static_cast<const SqvfrLiveView*>(nullptr));
    check(none.size == sizeof(SqvfrLiveView) && none.periphery == 0, "read_sized of nothing: a zeroed struct");

    SqvfrViews4Frame full = sqvfr::sized<SqvfrViews4Frame>();
    full.live = 1;
    full.eyesOnly = 1;
    SqvfrViews4Frame out = {};
    out.size = static_cast<uint32_t>(offsetof(SqvfrViews4Frame, eyesOnly));
    sqvfr::write_sized(&out, full);
    check(out.live == 1 && out.eyesOnly == 0 && out.size == offsetof(SqvfrViews4Frame, eyesOnly),
          "write_sized: as far as the out struct's size, which stays");

    // An array whose elements are larger than this build's (a newer side): walked by the first's size.
    struct Wider {
        SqvfrView view;
        float extra;
    } wide[2] = {};
    for (int i = 0; i < 2; ++i) {
        wide[i].view.size = sizeof(Wider);
        wide[i].view.fov[0] = -0.5f - i;
        wide[i].extra = 99;
    }
    const SqvfrView* second = sqvfr::sized_at(&wide[0].view, 1);
    check(second == &wide[1].view && sqvfr::read_sized(second).fov[0] == -1.5f, "sized_at: the first element's stride");

    // The core's views reach a mod as its own array, and the jitter comes back into the core's elements.
    struct JitterMod final : sqvfr::Mod {
        float seen = 0;
        void qvfr_jitter_views(SqvfrView* v, uint32_t n) override {
            seen = n == 2 ? v[1].fov[0] : 0;
            for (uint32_t i = 0; i < n; ++i)
                v[i].fov[1] += 1;
        }
    } jm;
    const SqvfrMod t = sqvfr::mod_table(jm, "testgame");
    t.qvfr_jitter_views(t.self, &wide[0].view, 2);
    check(jm.seen == -1.5f && wide[1].view.fov[1] == 1 && wide[1].extra == 99 && wide[1].view.size == sizeof(Wider),
          "jitter through mod.hpp: read by the stride, written back as far as each element's size");

    // A start whose layout pointer is null still reaches the mod with a layout.
    struct StartMod final : sqvfr::Mod {
        bool layout = false;
        bool qvfr_start(const SqvfrQvfrStart& s) override {
            layout = s.layout && s.layout->size == sizeof(SqvfrLayout);
            return true;
        }
    } sm;
    const SqvfrMod st = sqvfr::mod_table(sm, "testgame");
    SqvfrQvfrStart start = sqvfr::sized<SqvfrQvfrStart>();
    check(st.qvfr_start(st.self, &start) == 1 && sm.layout, "a start without a layout: the mod gets a zeroed one");
}

// What a mod's entry was told: the game the core named in the host table.
std::string toldGame;

void host_names_the_game() {
    std::string why;
    auto a = PluginAdapter::load(
        &test_game(),
        [](const SqvfrHost* host) -> const SqvfrMod* {
            toldGame = host && host->gameId ? host->gameId : "";
            static FakeMod mod;
            static const SqvfrMod table = sqvfr::mod_table(mod, "testgame");
            return &table;
        },
        why);
    check(a != nullptr && toldGame == "testgame", "the entry is told the game in the host table");
}

void scs_through_the_tables() {
    const GameInfo* games[2] = {&::ats::kGame, &::ets2::kGame};
    GameAdapter* seen[2] = {};
    for (int g = 0; g < 2; ++g) {
        GameAdapter& a = simqvfr::games::adapter_for(games[g]);
        seen[g] = &a;
        check(dynamic_cast<PluginAdapter*>(&a) != nullptr, "the SCS game's adapter is a PluginAdapter");
        check(a.info() == games[g], "the SCS game's identity is its own");
        check(&simqvfr::games::adapter_for(games[g]) == &a, "one adapter per game for the process");
        GameAdapter& direct = scs::adapter(games[g]);
        const wchar_t* ini = nullptr;  // no ini: QVFR off, as the SCS adapter reads it
        check(a.has_qvfr() == direct.has_qvfr() && a.qvfr_composable() == direct.qvfr_composable() &&
                  a.qvfr_compose_d3d11() == direct.qvfr_compose_d3d11() &&
                  a.qvfr_eye_columns() == direct.qvfr_eye_columns() &&
                  a.qvfr_live_resolution() == direct.qvfr_live_resolution() &&
                  a.attaches_action_sets() == direct.attaches_action_sets() &&
                  a.hang_watch_s() == direct.hang_watch_s() && a.observes_d3d11() == direct.observes_d3d11() &&
                  a.wants_gaze() == direct.wants_gaze() && a.shows_overlay() == direct.shows_overlay() &&
                  a.own_qvfr(ini) == direct.own_qvfr(ini) && a.qvfr_multi_view() == direct.qvfr_multi_view() &&
                  a.qvfr_fixation_m() == direct.qvfr_fixation_m(),
              "the SCS game answers through the table as directly");
        XrFrameEndInfo fe = {XR_TYPE_FRAME_END_INFO};
        check(a.adjust_frame_end(&fe, nullptr) == direct.adjust_frame_end(&fe, nullptr),
              "the SCS game's frame end through the table is the direct one");
    }
    check(seen[0] != seen[1], "ATS and ETS2 have adapters of their own");

    // The one mod picks the game from the host table, and refuses a game that isn't SCS Software's.
    SqvfrHost host = simqvfr::mod_api::host_table();
    host.gameId = "ets2";
    const SqvfrMod* t = scs::mod_entry(&host);
    check(t && std::strcmp(t->gameId, "ets2") == 0, "the SCS mod answers ETS2's table for ets2");
    host.gameId = "ATS";
    t = scs::mod_entry(&host);
    check(t && std::strcmp(t->gameId, "ats") == 0, "the SCS mod answers ATS's table for ats (any case)");
    host.gameId = "acc";
    check(scs::mod_entry(&host) == nullptr, "the SCS mod refuses another game");
    host.gameId = "ats";
    host.abi = SQVFR_ABI_VERSION + 1;
    check(scs::mod_entry(&host) == nullptr, "the SCS mod refuses a core of another ABI");
}

// The trust rules (mod_api/mod_trust.h, option A): official only by the pinned certificate; a third-party mod only
// with the user's approval of that exact file; online (an anti-cheat running) only with its author's own trusted
// signature and the user's Allow online; nothing in an unsigned build lends a signature.
void trust_rules() {
    using simqvfr::mod_api::decide_mod_trust;
    using simqvfr::mod_api::ModTrust;
    using simqvfr::mod_api::TrustInput;
    const std::string hash(64, 'a'), other(64, 'b');
    const std::wstring official = L"4683DA63C881A76D5A1E803751B481F621ADF9C1";
    const std::wstring author = L"0123456789ABCDEF0123456789ABCDEF01234567";

    check(simqvfr::mod_api::official_thumbprint(official) &&
              simqvfr::mod_api::official_thumbprint(L"4683da63c881a76d5a1e803751b481f621adf9c1") &&
              !simqvfr::mod_api::official_thumbprint(author) && !simqvfr::mod_api::official_thumbprint(L""),
          "trust: only the pinned certificate is official");

    TrustInput in;
    in.mod.sha256 = hash;
    in.mod.signatureTrusted = true;
    in.mod.thumbprint = official;
    in.coreOfficial = true;
    in.firstPartyId = true;  // one of Sim-QVFR's own mod ids (under a community id: online_path_fails_closed)
    check(decide_mod_trust(in).trust == ModTrust::Official, "trust: the maintainer's signature is official");
    in.onlineLaunch = true;
    check(decide_mod_trust(in).trust == ModTrust::Official, "trust: and official online too, without an approval");

    // Someone else's DLL, even in the official mod's folder of a signed release: never official.
    TrustInput c;
    c.mod.sha256 = hash;
    c.coreOfficial = true;
    c.firstPartyPath = true;
    check(decide_mod_trust(c).trust == ModTrust::Refused, "trust: an unsigned DLL in a signed release isn't first-party");
    c.mod.signatureTrusted = true;
    c.mod.thumbprint = author;
    c.mod.signer = L"Some Author";
    check(decide_mod_trust(c).trust == ModTrust::Refused, "trust: another signer, not approved: refused");
    // A trust check that Windows failed can't pass for official because of a copied thumbprint.
    TrustInput forged = c;
    forged.mod.signatureTrusted = false;
    forged.mod.thumbprint = official;
    check(decide_mod_trust(forged).trust == ModTrust::Refused, "trust: the pinned thumbprint without a trusted signature isn't official");

    c.approval.sha256 = other;
    check(decide_mod_trust(c).trust == ModTrust::Refused &&
              decide_mod_trust(c).why.find("changed") != std::string::npos,
          "trust: a file changed since it was approved is refused");
    c.approval.sha256 = hash;
    const auto community = decide_mod_trust(c);
    check(community.trust == ModTrust::Community && community.why.find("not made by Sim-QVFR") != std::string::npos &&
              community.why.find("Some Author") != std::string::npos,
          "trust: approved, it loads as third-party, named by its author");

    c.onlineLaunch = true;
    check(decide_mod_trust(c).trust == ModTrust::Refused, "trust: online needs the user's Allow online");
    c.approval.online = true;
    check(decide_mod_trust(c).trust == ModTrust::Community, "trust: author-signed + Allow online: it loads online");
    c.mod.signatureTrusted = false;
    c.mod.signer.clear();
    c.mod.thumbprint.clear();
    check(decide_mod_trust(c).trust == ModTrust::Refused, "trust: unsigned never loads online, whatever the user allowed");
    c.onlineLaunch = false;
    check(decide_mod_trust(c).trust == ModTrust::Community, "trust: unsigned but approved loads offline");

    // An update (a changed file) of an approved community mod: approved again only by the user, unless its author signed
    // it with the certificate of the approved file (kSignedUpdatesKeepApproval).
    {
        TrustInput u;
        u.mod.sha256 = other;  // the update
        u.mod.signatureTrusted = true;
        u.mod.thumbprint = author;
        u.mod.signer = L"Some Author";
        u.approval.sha256 = hash;  // the approved file
        u.approval.signer = author;
        const auto kept = decide_mod_trust(u);
        check(kept.trust == (simqvfr::mod_api::kSignedUpdatesKeepApproval ? ModTrust::Community : ModTrust::Refused),
              "trust: an update signed by the approved file's author keeps the approval (the rule as set)");
        if (simqvfr::mod_api::kSignedUpdatesKeepApproval)
            check(kept.why.find("an update signed by the author") != std::string::npos, "trust: and the log says why");
        u.mod.thumbprint = L"1111111111111111111111111111111111111111";
        check(decide_mod_trust(u).trust == ModTrust::Refused, "trust: an update signed by someone else: approve it again");
        u.mod.thumbprint = author;
        u.mod.signatureTrusted = false;  // Windows doesn't trust the signature (or it is unsigned)
        check(decide_mod_trust(u).trust == ModTrust::Refused, "trust: an untrusted signature never keeps the approval");
        u.mod.signatureTrusted = true;
        u.approval.signer.clear();  // the approved file was unsigned
        check(decide_mod_trust(u).trust == ModTrust::Refused, "trust: an approval of an unsigned file never follows a signer");
        u.approval.signer = author;
        u.onlineLaunch = true;
        check(decide_mod_trust(u).trust == ModTrust::Refused, "trust: a kept approval still needs Allow online online");
        u.approval.online = true;
        check(decide_mod_trust(u).trust ==
                  (simqvfr::mod_api::kSignedUpdatesKeepApproval ? ModTrust::Community : ModTrust::Refused),
              "trust: and with it, the signed update runs online");
    }
    {  // the approval's signer is kept in the ini, and taken away with the approval
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring ini = std::wstring(temp) + L"sqvfr-approval-signer-test.ini";
        DeleteFileW(ini.c_str());
        simqvfr::mod_api::ModApproval a;
        a.sha256 = hash;
        a.signer = author;
        check(simqvfr::mod_api::write_mod_approval(ini, L"cool", a) &&
                  simqvfr::mod_api::read_mod_approval(ini, L"cool").signer == author,
              "trust: the approved file's signer is saved and read");
        simqvfr::mod_api::write_mod_approval(ini, L"cool", {});
        check(simqvfr::mod_api::read_mod_approval(ini, L"cool").signer.empty(), "trust: taking the approval back clears it");
        DeleteFileW(ini.c_str());
    }

    // An unsigned build (development, nightly): the package's own mods, offline only.
    TrustInput dev;
    dev.mod.sha256 = hash;
    dev.firstPartyPath = true;
    check(decide_mod_trust(dev).trust == ModTrust::FirstPartyUnsignedBuild, "trust: an unsigned build loads its own mods");
    dev.onlineLaunch = true;
    check(decide_mod_trust(dev).trust == ModTrust::Refused, "trust: but not while an anti-cheat runs");
    dev.onlineLaunch = false;
    dev.firstPartyPath = false;
    check(decide_mod_trust(dev).trust == ModTrust::Refused, "trust: and only its own (another path needs approval)");
    dev.mod.sha256.clear();
    dev.firstPartyPath = true;
    check(decide_mod_trust(dev).trust == ModTrust::Refused, "trust: a file that can't be read is refused");

    // Developer mode: a build in the developer's folder loads without approval, offline only, still third-party.
    {
        TrustInput d;
        d.mod.sha256 = hash;
        d.developerFolder = true;
        const auto offline = decide_mod_trust(d);
        check(offline.trust == ModTrust::Community && offline.why.find("developer folder") != std::string::npos,
              "trust: developer mode loads the developer's build without approval, as third-party");
        d.onlineLaunch = true;
        check(decide_mod_trust(d).trust == ModTrust::Refused, "trust: developer mode never runs online");
        d.approval.sha256 = hash;
        d.approval.online = true;
        d.mod.signatureTrusted = true;
        d.mod.thumbprint = author;
        d.mod.signer = L"Some Author";
        check(decide_mod_trust(d).trust == ModTrust::Refused,
              "trust: not even signed, approved and allowed online, from the developer folder");
        d.mod.thumbprint = official;
        d.firstPartyId = true;
        check(decide_mod_trust(d).trust == ModTrust::Refused, "trust: the maintainer's signature from there: never online");
        d.onlineLaunch = false;
        check(decide_mod_trust(d).trust == ModTrust::Official, "trust: the maintainer's signature stays official there offline");
    }
    {  // the folder setting: nightly builds only, a full path to a folder that exists; files inside it
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path root = fs::path(tmp) / L"sim-qvfr-devmode-test";
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root / L"build" / L"mods" / L"Release" / L"mymod", ec);
        const std::wstring ini = (root / L"sim-qvfr.ini").wstring();
        const std::wstring folder = (root / L"build" / L"mods" / L"Release").wstring();
        WritePrivateProfileStringW(L"mods", L"developer_folder", folder.c_str(), ini.c_str());
        check(simqvfr::mod_api::developer_folder(ini).empty(), "developer mode: off unless developer_mode=1");
        WritePrivateProfileStringW(L"mods", L"developer_mode", L"1", ini.c_str());
        const std::wstring got = simqvfr::mod_api::developer_folder(ini);
        {
            check(!got.empty(), "developer mode: on in every build (stable too), the folder named");
            const std::wstring dll = (fs::path(folder) / L"mymod" / L"sim-qvfr-mymod.dll").wstring();
            check(simqvfr::mod_api::in_developer_folder(dll, got), "developer mode: a mod built in it is in it");
            check(!simqvfr::mod_api::in_developer_folder((root / L"other" / L"x.dll").wstring(), got) &&
                      !simqvfr::mod_api::in_developer_folder(folder + L"-other\\x.dll", got) &&
                      !simqvfr::mod_api::in_developer_folder(dll, L""),
                  "developer mode: a file elsewhere (or a folder that only starts the same) isn't");
            WritePrivateProfileStringW(L"mods", L"developer_folder", L"relative\\folder", ini.c_str());
            check(simqvfr::mod_api::developer_folder(ini).empty(), "developer mode: a relative folder is no folder");
            WritePrivateProfileStringW(L"mods", L"developer_folder", (root / L"missing").wstring().c_str(), ini.c_str());
            check(simqvfr::mod_api::developer_folder(ini).empty(), "developer mode: a folder that isn't there is none");
        }
        fs::remove_all(root, ec);
    }

    // First-party is the package's own file, not the id: shipped_by_package checks the package's SHA256.txt.
    {
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path package = fs::path(tmp) / L"sim-qvfr-shipped-test";
        std::error_code ec;
        fs::remove_all(package, ec);
        fs::create_directories(package / L"mods" / L"scs", ec);
        const std::wstring dll = (package / L"mods" / L"scs" / L"sim-qvfr-scs.dll").wstring();
        check(simqvfr::mod_api::shipped_by_package(dll, hash), "shipped: a build tree (no SHA256.txt) goes by the path");
        {
            std::ofstream list(package / L"SHA256.txt", std::ios::binary);
            list << "ABC" << std::string(61, '0') << "  sim-qvfr-launcher.exe\r\n" << hash << "  mods/scs/sim-qvfr-scs.dll\r\n";
        }
        check(simqvfr::mod_api::shipped_by_package(dll, hash), "shipped: the hash the package lists is ours");
        check(!simqvfr::mod_api::shipped_by_package(dll, other), "shipped: another file in its place isn't");
        check(!simqvfr::mod_api::shipped_by_package((package / L"mods" / L"scs" / L"other.dll").wstring(), hash),
              "shipped: a file the package doesn't list isn't");
        check(!simqvfr::mod_api::shipped_by_package((package / L"x" / L"scs" / L"sim-qvfr-scs.dll").wstring(), hash),
              "shipped: only under mods\\");
        fs::remove_all(package, ec);
    }

    // Approvals in [mods].
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring ini = std::wstring(temp) + L"sim-qvfr-mod-trust-test.ini";
    DeleteFileW(ini.c_str());
    simqvfr::mod_api::ModApproval a;
    a.sha256 = hash;
    a.online = true;
    check(simqvfr::mod_api::write_mod_approval(ini, L"demo", a), "trust: an approval is written");
    const auto back = simqvfr::mod_api::read_mod_approval(ini, L"demo");
    check(back.sha256 == hash && back.online, "trust: and read back");
    check(simqvfr::mod_api::read_mod_approval(ini, L"other").sha256.empty(), "trust: another mod isn't approved");
    WritePrivateProfileStringW(L"mods", L"bad_sha256", L"not-a-hash", ini.c_str());
    check(simqvfr::mod_api::read_mod_approval(ini, L"bad").sha256.empty(), "trust: a malformed hash approves nothing");
    a.sha256.clear();
    simqvfr::mod_api::write_mod_approval(ini, L"demo", a);
    const auto gone = simqvfr::mod_api::read_mod_approval(ini, L"demo");
    check(gone.sha256.empty() && !gone.online, "trust: an approval taken away takes Allow online with it");
    DeleteFileW(ini.c_str());

    // This test program: unsigned, readable.
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const auto facts = simqvfr::mod_api::read_mod_facts(self);
    check(facts.sha256.size() == 64 && !facts.signatureTrusted && facts.thumbprint.empty(),
          "trust: an unsigned file's facts: its hash, no signature");
    check(!simqvfr::mod_api::module_officially_signed(reinterpret_cast<const void*>(&trust_rules)),
          "trust: a test build isn't officially signed");
}

// The module an address is in.
HMODULE module_of(const void* address) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(address), &m);
    return m;
}

// The SCS games' mod DLL (SIM_QVFR_SCS_AS_MOD) through the core's real loader: mods\scs\sim-qvfr-scs.dll beside the
// core (here the test program, in build\<config>), LoadLibraryExW by full path, sqvfr_mod_entry, the tables.
void scs_dll_through_the_loader() {
    const std::wstring folder = simqvfr::mod_api::mods_folder();
    check(folder.size() > 5 && _wcsicmp(folder.c_str() + folder.size() - 5, L"\\mods") == 0, "the mods folder");
    std::string why;
    check(!simqvfr::mod_api::load_mod_dll(L"mods\\scs\\sim-qvfr-scs.dll", &::ats::kGame, why) &&
              why.find("full path") != std::string::npos,
          "a relative path is refused");
    check(!simqvfr::mod_api::load_mod_dll(folder + L"\\none\\sim-qvfr-none.dll", &::ats::kGame, why) &&
              why.find("no mod") != std::string::npos,
          "a missing mod is refused");
#ifdef SIM_QVFR_SCS_AS_MOD
    const std::wstring path = simqvfr::mod_api::mod_dll_path(L"scs", L"sim-qvfr-scs.dll");
    const GameInfo* games[2] = {&::ats::kGame, &::ets2::kGame};
    for (const GameInfo* game : games) {
        auto a = simqvfr::mod_api::load_mod_dll(path, game, why, "scs", true);
        check(a != nullptr, "the SCS mod DLL loads");
        if (!a) {
            std::printf("  why: %s\n", why.c_str());
            continue;
        }
        const SqvfrMod& t = a->table();
        const HMODULE dll = GetModuleHandleW(L"sim-qvfr-scs.dll");
        check(dll != nullptr && module_of(reinterpret_cast<const void*>(t.has_qvfr)) == dll &&
                  module_of(t.self) == dll,
              "the table and its mod are the DLL's");
        check(t.abi == SQVFR_ABI_VERSION && t.size == sizeof(SqvfrMod) && std::strcmp(t.gameId, game->id) == 0,
              "the DLL's table: ABI, size, its game");
        check(a->info() == game && !a->has_qvfr() && !a->own_qvfr(nullptr) && !a->wants_gaze() && !a->shows_overlay() &&
                  !a->observes_d3d11() && a->hang_watch_s() == 30 &&
                  a->qvfr_multi_view() == simqvfr::games::QvfrMultiView::none,
              "the DLL's SCS adapter answers as the built-in one before a launch");
        XrFrameEndInfo fe = {XR_TYPE_FRAME_END_INFO};
        check(a->adjust_frame_end(&fe, nullptr) == &fe, "the DLL passes a frame on when the corner is off");
    }
    // Through the trust check: the package's own path in this unsigned build loads; the same file taken for a
    // third-party mod needs the user's approval of exactly it, and never loads online unsigned.
    {
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring ini = std::wstring(temp) + L"sim-qvfr-mod-loader-test.ini";
        DeleteFileW(ini.c_str());
        simqvfr::mod_api::TrustVerdict verdict;
        using simqvfr::mod_api::ModTrust;
        check(simqvfr::mod_api::load_checked_mod(path, L"scs", ini, &::ats::kGame, true, false, verdict, why) &&
                  verdict.trust == ModTrust::FirstPartyUnsignedBuild,
              "checked: the package's own mod loads in an unsigned build");
        check(!simqvfr::mod_api::load_checked_mod(path, L"scs", ini, &::ats::kGame, false, false, verdict, why) &&
                  verdict.trust == ModTrust::Refused,
              "checked: as a third-party mod, not approved: refused");
        simqvfr::mod_api::ModApproval a;
        a.sha256 = simqvfr::sha256_file(path.c_str());
        simqvfr::mod_api::write_mod_approval(ini, L"scs", a);
        check(simqvfr::mod_api::load_checked_mod(path, L"scs", ini, &::ats::kGame, false, false, verdict, why) &&
                  verdict.trust == ModTrust::Community,
              "checked: approved, it loads as third-party");
        a.online = true;
        simqvfr::mod_api::write_mod_approval(ini, L"scs", a);
        check(!simqvfr::mod_api::load_checked_mod(path, L"scs", ini, &::ats::kGame, false, true, verdict, why) &&
                  verdict.trust == ModTrust::Refused,
              "checked: unsigned, it never loads online");
        DeleteFileW(ini.c_str());
    }
    // The layer's own path for the game goes through the DLL too.
    GameAdapter& layer = simqvfr::games::adapter_for(&::ats::kGame);
    auto* plugin = dynamic_cast<PluginAdapter*>(&layer);
    check(plugin && module_of(plugin->table().self) == GetModuleHandleW(L"sim-qvfr-scs.dll"),
          "adapter_for(ATS) is the DLL's");
#else
    std::printf("mod_api_test: SIM_QVFR_SCS_AS_MOD off, the SCS DLL isn't built (its load not tested)\n");
#endif
}

// A first-party mod DLL (the SCS games', its core shim: mod_api/core_shim.cpp) given older cores' host tables, cut at
// each historical end: from Sim-QVFR 2.0.0's (the oldest minSimQvfr of a first-party mod) on it loads, saying so when the
// table is shorter than its own; an older one it refuses with a line naming both sizes. The forwarders' defaults on
// such a table: mod_api_shim_test.
std::vector<std::string> shimLines;
void shim_log(int32_t, const char* message) { shimLines.emplace_back(message ? message : ""); }

void scs_dll_binds_older_cores() {
#ifdef SIM_QVFR_SCS_AS_MOD
    const HMODULE dll = GetModuleHandleW(L"sim-qvfr-scs.dll");
    check(dll != nullptr, "the SCS mod DLL is loaded (scs_dll_through_the_loader)");
    const auto entry = dll ? reinterpret_cast<SqvfrModEntry>(GetProcAddress(dll, SQVFR_MOD_ENTRY_NAME)) : nullptr;
    if (!entry)
        return;
    constexpr std::uint32_t oldest = offsetof(SqvfrHost, framegen_wanted) + sizeof(SqvfrHost::framegen_wanted);
    check(oldest == 312, "Sim-QVFR 2.0.0's host table: 312 bytes (tests/sdk_abi1_snapshot_v2.0.1)");
    struct Cut {
        const char* name;
        std::uint32_t size;
    };
#define SQVFR_END(field) static_cast<std::uint32_t>(offsetof(SqvfrHost, field) + sizeof(SqvfrHost::field))
    const Cut cuts[] = {
        {"the first table", SQVFR_END(extension)},
        {"2026-11-27", SQVFR_END(qvfr_off_test)},
        {"2026-11-28", SQVFR_END(fixation_metres)},
        {"2.0.0 to 2.0.3", SQVFR_END(framegen_wanted)},
        {"2026-12-06 multi-view", SQVFR_END(view_rect_in_image)},
        {"2026-12-06 compare", SQVFR_END(compare_regions)},
        {"2026-12-06 compare back", SQVFR_END(save_region)},
        {"2.0.4", SQVFR_END(texture_widened)},
        {"2026-12-12 focus mask mesh", SQVFR_END(focus_mask_mesh)},
        {"2026-12-12 vectors", SQVFR_END(vectors_make)},
        {"2026-12-16 upscaler", SQVFR_END(upscale_stop)},
    };
#undef SQVFR_END
    for (const Cut& c : cuts) {
        auto* host = new SqvfrHost(simqvfr::mod_api::host_table());  // the DLL may keep it: for the process
        host->size = c.size;
        host->gameId = ::ats::kGame.id;
        host->modId = "scs";
        host->log = shim_log;
        shimLines.clear();
        const SqvfrMod* table = entry(host);
        const std::string line = shimLines.empty() ? "" : shimLines[0];
        std::printf("  scs DLL, %s's host table (%u bytes): %s; %s\n", c.name, c.size, table ? "loads" : "refused",
                    line.empty() ? "(no line)" : line.c_str());
        const std::string size = std::to_string(c.size);
        if (c.size < oldest) {
            check(!table && shimLines.size() == 1 &&
                      line == "scs: this core's host table is " + size +
                                  " bytes, shorter than Sim-QVFR 2.0.0's 312: the mod refuses this core",
                  "a pre-2.0.0 host table: the mod refuses it, saying why");
        } else if (c.size < sizeof(SqvfrHost)) {
            check(table && shimLines.size() == 1 &&
                      line == "scs: this core's host table is " + size + " bytes, the mod was built for " +
                                  std::to_string(sizeof(SqvfrHost)) + ": entries beyond it answer their defaults",
                  "an older host table from 2.0.0's on: the mod loads, saying so");
        } else {
            check(table && shimLines.empty(), "its own host table: the mod loads, no line");
        }
    }
    // The DLL bound to a table as the loader gives it again, for the tests after this one.
    auto* host = new SqvfrHost(simqvfr::mod_api::host_table());
    host->gameId = ::ats::kGame.id;
    host->modId = "scs";
    simqvfr::mod_api::mark_first_party(host);
    check(entry(host) != nullptr, "the SCS mod DLL bound to the core's own table again");
#else
    std::printf("mod_api_test: SIM_QVFR_SCS_AS_MOD off, the SCS DLL's older cores not tested\n");
#endif
}

// The host's D3D11 hooks with a mod's C observers (what a mod DLL's context_hooks calls reach), on a WARP device: draws
// and render-target binds seen, a draw replaced, the bypass passing our own calls straight on.
int hookDraws = 0, hookTargets = 0, hookReplaced = 0;
void* hookContext = nullptr;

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
    static SqvfrHost community = simqvfr::mod_api::host_table();
    community.modId = "outsider";
    const char* internals[] = {SQVFR_EXT_DIAGNOSTICS, SQVFR_EXT_SWITCHES, SQVFR_EXT_AFTERMATH, SQVFR_EXT_PASS_CENSUS,
                               SQVFR_EXT_MULTI_VIEW_COUNTERS, SQVFR_EXT_NOTICE};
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

// The patching services (mod_ext.h sqvfr.game_code) only for a table the core marked first-party: a community mod's
// table, or a copy a mod made of a first-party one, gets null; a name or version the core hasn't, null too.
void game_code_first_party_only() {
    using simqvfr::mod_api::first_party_host;
    using simqvfr::mod_api::mark_first_party;
    static SqvfrHost community = simqvfr::mod_api::host_table();
    community.modId = "community";
    check(!first_party_host(&community) &&
              !community.extension(&community, SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION),
          "a community mod gets no game-code services");
    static SqvfrHost own = simqvfr::mod_api::host_table();
    own.modId = "own";
    mark_first_party(&own);
    const auto* code =
        static_cast<const SqvfrExtGameCode*>(own.extension(&own, SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION));
    check(code && code->size == sizeof(SqvfrExtGameCode) && code->hook && code->code_write && code->vtable_slot &&
              code->hook_create && code->readable,
          "a first-party mod gets them");
    if (code) {
        check(code->module_base() != 0 && std::strcmp(code->hook_status_name(0), "MH_OK") == 0, "they answer");
        int local = 0;
        check(code->readable(&local, sizeof(local)) == 1 && code->readable(nullptr, 4) == 0, "readable");
    }
    SqvfrHost forged = own;  // a mod's own copy of a first-party table
    check(!forged.extension(&forged, SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION),
          "a copy of a first-party table isn't first-party");
    check(!own.extension(&own, SQVFR_EXT_GAME_CODE, SQVFR_EXT_GAME_CODE_VERSION + 1) &&
              !own.extension(&own, "sqvfr.nothing", 1) && !own.extension(&own, nullptr, 1),
          "another version, an unknown name: none");
}

// The SDK's example mod (sdk/examples/hello), built by sdk/cmake/SqvfrMod.cmake: it loads through the loader under its
// id, answers for the game it is asked for, and leaves the game alone.
void sdk_example_loads() {
    std::string why;
    std::wstring path = SQVFR_HELLO_DLL;
    for (wchar_t& c : path)
        if (c == L'/')
            c = L'\\';
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ats::kGame, why, "hello");
    check(a != nullptr, "the SDK's example mod loads");
    if (a) {
        check(!a->has_qvfr() && std::strcmp(a->table().gameId, "ats") == 0,
              "the example answers for ATS and leaves its rendering alone");
        a->instance_created(L"", L"");
    }
    wchar_t folder[MAX_PATH] = {};
    wcscpy_s(folder, path.c_str());
    *wcsrchr(folder, L'\\') = L'\0';
    check(GetFileAttributesW((std::wstring(folder) + L"\\mod.json").c_str()) != INVALID_FILE_ATTRIBUTES &&
              GetFileAttributesW((std::wstring(folder) + L"\\settings.json").c_str()) != INVALID_FILE_ATTRIBUTES,
          "sqvfr_add_mod puts mod.json and settings.json beside the DLL");
}

// Assetto Corsa's probe end to end on a WARP device, through the core's real D3D11 hooks: two sessions (OpenComposite
// makes several), frames shaped as the game's (eye A and eye B into one MSAA target with depth at the offered size, each
// followed by an eye-size non-MSAA pass, the 320-byte camera buffer at VS slot 0 rewritten between the eyes), and what
// the probe writes into the log.
void ac_mod_probe_on_warp(simqvfr::mod_api::PluginAdapter& a) {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "a WARP device for Assetto Corsa's probe");
        return;
    }
    constexpr UINT kW = 64, kH = 48;
    D3D11_TEXTURE2D_DESC td = {kW, kH, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {4, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET, 0, 0};
    ComPtr<ID3D11Texture2D> scene, depth, finalA, finalB;
    ComPtr<ID3D11RenderTargetView> sceneRtv, finalARtv, finalBRtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    bool made = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &scene)) &&
                SUCCEEDED(device->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv));
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    made = made && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &depth)) &&
           SUCCEEDED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv));
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc = {1, 0};
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    made = made && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &finalA)) &&
           SUCCEEDED(device->CreateRenderTargetView(finalA.Get(), nullptr, &finalARtv)) &&
           SUCCEEDED(device->CreateTexture2D(&td, nullptr, &finalB)) &&
           SUCCEEDED(device->CreateRenderTargetView(finalB.Get(), nullptr, &finalBRtv));
    D3D11_BUFFER_DESC bd = {320, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> camera, other;
    made = made && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &camera)) &&
           SUCCEEDED(device->CreateBuffer(&bd, nullptr, &other));
    check(made, "the probe's WARP targets and camera buffer");
    if (!made)
        return;
    const auto write_camera = [&](float offAxis) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(context->Map(camera.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return;
        float f[80] = {};
        f[16] = 0.62f;
        f[18] = offAxis;  // the projection's term at +72
        f[21] = 0.78f;
        f[30] = 1;
        f[48] = offAxis * 0.1f;  // the camera's position (+192): the eyes 5 cm apart
        f[56] = kW;
        f[57] = kH;
        std::memcpy(m.pData, f, sizeof(f));
        context->Unmap(camera.Get(), 0);
    };
    const auto eye = [&](float offAxis, ID3D11RenderTargetView* final) {
        write_camera(offAxis);
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);  // the eye's start (the clear rule)
        ID3D11RenderTargetView* rtv = sceneRtv.Get();
        context->OMSetRenderTargets(1, &rtv, dsv.Get());
        ID3D11Buffer* cb = camera.Get();
        context->VSSetConstantBuffers(0, 1, &cb);
        const D3D11_VIEWPORT vp = {0, 0, kW, kH, 0, 1};
        context->RSSetViewports(1, &vp);
        context->Draw(3, 0);
        context->DrawInstanced(3, 5, 0, 0);
        context->ResolveSubresource(finalA.Get(), 0, scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
        context->OMSetRenderTargets(1, &final, nullptr);
        context->Draw(3, 0);
    };

    const std::wstring logPath = simqvfr::log_file();
    const auto log_size = [&] {
        std::error_code ec;
        const auto n = std::filesystem::file_size(logPath, ec);
        return ec ? std::uintmax_t{0} : n;
    };
    const std::uintmax_t before = log_size();
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    a.views_offered(kW, kH);
    a.d3d11_session(device.Get());
    check(h.d3d11_hooks_installed() == 1, "Assetto Corsa's probe installs the core's D3D11 hooks at the session's device");
    const auto log_has = [&](const char* s) {
        std::ifstream in(logPath, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(before));
        return std::string(std::istreambuf_iterator<char>(in), {}).find(s) != std::string::npos;
    };
    int frame = 0;
    // The cameras come back a few frames after they were copied, once WARP has done the copies (later on a busy PC).
    for (; frame < 8 || (frame < 300 && (frame % 8 != 0 || !log_has("frame 2: cbCamera is"))); ++frame) {
        if (frame == 1) {  // something at VS slot 13 once
            ID3D11Buffer* cb = other.Get();
            context->VSSetConstantBuffers(13, 1, &cb);
            ID3D11Buffer* none = nullptr;
            context->VSSetConstantBuffers(13, 1, &none);
        }
        eye(-0.25f, finalARtv.Get());
        eye(0.25f, finalBRtv.Get());
        context->Flush();
        a.frame_end();
        if (frame >= 8)
            Sleep(1);
    }
    a.session_destroyed();
    check(h.d3d11_hooks_installed() == 0, "the session's end removes the hooks");
    a.d3d11_session(device.Get());  // OpenComposite's next session
    check(h.d3d11_hooks_installed() == 1, "the next session installs them again (no double install refused)");
    for (; frame < 608; ++frame) {  // on to the first summary (every 600 frames)
        eye(-0.25f, finalARtv.Get());
        eye(0.25f, finalBRtv.Get());
        a.frame_end();
    }
    a.session_destroyed();
    check(h.d3d11_hooks_installed() == 0, "and removes them at its end");

    std::string text;
    {
        std::ifstream in(logPath, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(before));
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    const auto has = [&](const char* s) { return text.find(s) != std::string::npos; };
    check(has("ac probe: session 1: observing") && has("ac probe: session 2: observing") &&
              has("ac probe: session 1 ended: hooks removed") && has("ac probe: session 2 ended: hooks removed") &&
              !has("d3d11_hooks_install refused"),
          "the probe's log: each session observed and ended, no install refused");
    check(has("frame 0 described (1 of 3)") && has("frame 2 described (3 of 3)") && !has("described (4 of 3)") &&
              has("3 frames described; from here one summary line every 600 frames"),
          "the probe's log: the first three frames with eyes described, then summaries");
    check(has("2 eyes by the clear rule (clear rule 2 eyes (2 eye-size MSAA depth clears), final rule 2 eyes)") &&
              has("eye A: clear rule: the eye-size MSAA depth was cleared before pass 0, its first scene group pass 0") &&
              has("eye B: clear rule: the eye-size MSAA depth was cleared before pass 2") &&
              has("clear before pass 0: eye-size MSAA depth 64x48 D32_FLOAT x4"),
          "the probe's log: eye A and eye B by the clear rule, the clears in the outline");
    check(has("1 scene group from pass 0 into 64x48 R16G16B16A16_FLOAT x4") && has("2 scene draws") &&
              has("0 side passes between its groups"),
          "the probe's log: each eye's scene groups, draws and side passes");
    check(has("eye A at its first scene draw: VS constant buffers 0:320 1:- 2:-") && has("nothing at VS slot 13") &&
              has("VS constant-buffer slots never bound (0-13): 1 2 3 4 5 6 7 8 9 10 11 12 13; PS: 0 1 2"),
          "the probe's log: the constant-buffer slots at each eye's start and those never bound");
    check(has("64x48 R16G16B16A16_FLOAT x4") && has("depth 64x48 D32_FLOAT x4") && has("plain 1, instanced 1"),
          "the probe's log: the passes' targets and draws by kind");
    check(has("largest instance count 5") && has("distinct vertex shaders 0"), "the probe's log: the multi-view counts");
    check(has("eye A ended in 64x48 R8G8B8A8_UNORM x1") && has("last drawn at pass 1, 1 pass drew into it") &&
              has("the eyes' final targets are two textures"),
          "the probe's log: the final target each eye ended in");
    check(has("cbCamera") && has("written 2 times (Map/Unmap 2, UpdateSubresource 0)"),
          "the probe's log: cbCamera recognised and its writes counted");
    check(has("projection (+64) [0.62 0 -0.25 0]") && has("off-axis (+72) 0.25") && has("screen (+224) 64 48") &&
              has("position (+192) -0.025 0 0 0") && has("positions 0.0500 m apart") &&
              has("cbCamera is the same buffer object for both eyes; eyes A and B: projections differ only in the "
                  "off-axis term (+72): -0.25 / 0.25"),
          "the probe's log: each eye's camera read back from a GPU copy, the eyes differing only off-axis");
    check(has("VS constant-buffer slot 13"), "the probe's log: a buffer at VS slot 13 noticed");
    check(has("summary frame 600: 2 eyes by the clear rule, scene draws A 2 (1 group), B 2 (1 group); 4 passes 6 draws; "
              "cbCamera writes 2 (Map 2, UpdateSubresource 0); VS slot 13 binds so far 1; ") &&
              !has("summary frame 0"),
          "the probe's log: a summary line every 600 frames after the described ones, in a later session too");
}
// Assetto Corsa's mod (src/games/ac), Sim-QVFR's own but built with the SDK alone: it loads through the loader under its
// first-party id, answers for AC only, gives it QVFR's W0 (separate views, the D3D11 compositor; tests/ac_w0_warp_test.cpp
// draws it), observes D3D11, runs its log-only probe when ac_probe=1 (off by default), and has its mod.json and
// settings.json beside it. instance_created isn't called here: it would install the multi-view shader service, which
// hooks device creation for the rest of this test's process.
void ac_mod_loads() {
    check(simqvfr::mod_api::first_party_mod(L"ac"), "\"ac\" is one of Sim-QVFR's own mod ids");
    std::string why;
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& c : path)
        if (c == L'/')
            c = L'\\';
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ac::kGame, why, "ac");
    check(a != nullptr, "Assetto Corsa's mod loads");
    if (a) {
        check(a->has_qvfr() && std::strcmp(a->table().gameId, "ac") == 0 && a->qvfr_separate_views() &&
                  !a->qvfr_composable() && a->qvfr_compose_d3d11(),
              "it answers for Assetto Corsa: QVFR on separate views, composed by the D3D11 compositor");
        check(a->observes_d3d11(), "it asks for the game's D3D11 device");
        // The probe on for its check ([mod_ac] ac_probe=1 in the launch's ini, read at the session's start).
        wchar_t before[MAX_PATH] = {};
        const DWORD had = GetEnvironmentVariableW(L"SIM_QVFR_INI", before, MAX_PATH);
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring probeIni = std::wstring(temp) + L"simqvfr-ac-probe-test.ini";
        DeleteFileW(probeIni.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_probe", L"1", probeIni.c_str());
        SetEnvironmentVariableW(L"SIM_QVFR_INI", probeIni.c_str());
        ac_mod_probe_on_warp(*a);
        SetEnvironmentVariableW(L"SIM_QVFR_INI", had && had < MAX_PATH ? before : nullptr);
        DeleteFileW(probeIni.c_str());
    }
    std::string otherWhy;
    check(!simqvfr::mod_api::load_mod_dll(path, &::ats::kGame, otherWhy, "ac"), "asked for another game, it refuses");
    const std::wstring folder = path.substr(0, path.find_last_of(L'\\'));
    const auto read_text = [](const std::wstring& file) {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const std::string manifest = read_text(folder + L"\\mod.json");
    check(manifest.find("\"id\": \"ac\"") != std::string::npos && manifest.find("\"games\": [{ \"id\": \"ac\", \"features\": { \"upscaler\": true } }]") != std::string::npos &&
              manifest.find("\"dll\": \"sim-qvfr-ac.dll\"") != std::string::npos,
          "its mod.json beside it: id ac, its DLL, the game ac");
    // 0.9.0: the player's page alone (the focus box's switch); the stage switches, the probe and the checks are ini-only.
    const std::string acSettings = read_text(folder + L"\\settings.json");
    check(acSettings.find("\"ac_w3_follow\"") != std::string::npos,
          "its settings.json beside it, with the player's switch (ac_w3_follow)");
    check(acSettings.find("\"ac_probe") == std::string::npos && acSettings.find("\"ac_widen") == std::string::npos &&
              acSettings.find("\"ac_w4\"") == std::string::npos && acSettings.find("\"ac_save\"") == std::string::npos &&
              acSettings.find("\"ac_checks\"") == std::string::npos && acSettings.find("\"ac_cut") == std::string::npos,
          "and no developer switch on it (the stages, the probe, the saves, the checks: ini-only)");
}

// A game a community mod adds (games/game.h mod games): listed after Sim-QVFR's own, found by id and exe, tied to its
// mod; a mod can't take a game Sim-QVFR has, nor give an exe with a folder.
void mod_adds_a_game() {
    namespace games = simqvfr::games;
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring mods = std::wstring(temp) + L"sqvfr-mod-games-test";
    const std::wstring folder = mods + L"\\newgame";
    CreateDirectoryW(mods.c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::string manifest =
        R"({"id":"newgame","dll":"sim-qvfr-newgame.dll","source":"https://github.com/someone/demo","license":"MIT","games":[
        {"id":"spacesim","name":"Space Sim","short":"SPC","exe":"SpaceSim.exe","steamFolder":"Space Sim","steamAppId":"123456",
         "launchArgs":"-openxr","features":{"liveResolution":true,"helmet":true,"carLighting":true},"image":"separateViews",
         "antiCheat":["EasyAntiCheat.exe"],"antiCheatStart":"start_protected_game.exe","accent":"#12ab34","icon":"space.png",
         "launchExe":"SpaceStart.exe","openvr":{"dll":"x64\\openvr_api.dll","provide":"opencomposite"}},
        {"id":"ats"},
        {"id":"lmu2","exe":"Le Mans Ultimate.exe"},
        {"id":"evil","exe":"..\\x.exe"},
        {"id":"eac","exe":"EasyAntiCheat_EOS.exe"},
        {"id":"selfstart","exe":"Self.exe","antiCheat":["EasyAntiCheat.exe"],"antiCheatStart":"self.EXE","launchExe":"SELF.exe",
         "openvr":{"dll":"bin\\openvr_api.dll","provide":"openvr_api.dll","accept":[{"contains":"self_proxy_mode"},
                   {"contains":"short"},"self_proxy_text",{"contains":"tab\there_text"},{"sha256":"00"},
                   {"contains":"second_one"},
                   {"contains":"third_one"},{"contains":"fourth_one"},{"contains":"fifth_one"}]}},
        {"id":"farm","exe":"Farm.exe","steamFolder":"C:\\Windows","steamAppId":"12ab","features":{"upscaler":true},
         "openvr":{"dll":"..\\openvr_api.dll","provide":"..\\x.dll"},"accent":"green","icon":"..\\x.png",
         "antiCheatStart":"start_protected_game.exe"}]})";
    HANDLE f = CreateFileW((folder + L"\\mod.json").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD written = 0;
    WriteFile(f, manifest.data(), static_cast<DWORD>(manifest.size()), &written, nullptr);
    CloseHandle(f);
    f = CreateFileW((folder + L"\\space.png").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    WriteFile(f, "png", 3, &written, nullptr);
    CloseHandle(f);

    std::size_t before = 0;
    games::all_games(before);
    check(games::add_mod_games_from(mods) == 3,
          "a mod adds its new games (not one Sim-QVFR has, nor a bad exe, nor an anti-cheat's exe)");
    check(games::add_mod_games_from(mods) == 0, "read again, nothing is added twice");
    std::size_t after = 0;
    const games::GameInfo* const* all = games::all_games(after);
    check(after == before + 3 && std::strcmp(all[before]->id, "spacesim") == 0, "listed after Sim-QVFR's own games");
    check(!games::game_by_id("eac"), "an anti-cheat's exe is never a mod's game");
    const games::GameInfo* self = games::game_by_id("selfstart");
    check(self && !self->antiCheatStart, "a bootstrapper that is the game's own exe is dropped");
    const games::GameInfo* g = games::game_for_exe(L"spacesim.EXE");
    check(g && g == games::game_by_id("spacesim") && std::wcscmp(g->name, L"Space Sim") == 0 &&
              std::wcscmp(g->steamAppId, L"123456") == 0 && g->features.liveResolution && g->features.helmet &&
              !g->features.carLighting && g->qvfrImage == games::QvfrImage::SeparateViews && g->anyBuild &&
              g->antiCheat && std::wcscmp(g->antiCheat[0], L"EasyAntiCheat.exe") == 0 && !g->antiCheat[1],
          "the game's entry as mod.json gives it (a feature of one game's own code isn't offered)");
    check(g && g->antiCheatStart && std::wcscmp(g->antiCheatStart, L"start_protected_game.exe") == 0,
          "its anti-cheat's bootstrapper (antiCheatStart), for Run with anti-cheat");
    const games::ModGame* m = games::mod_game(g);
    check(m && m->modId == L"newgame" && m->dll == L"sim-qvfr-newgame.dll", "the game is tied to its mod");
    check(m && m->hasAccent && m->accent == 0x12ab34 && m->icon == folder + L"\\space.png",
          "its accent and icon as mod.json gives them");
    check(!games::mod_game(&::ats::kGame) && games::game_for_exe(L"amtrucks.exe") == &::ats::kGame,
          "Sim-QVFR's own games stay its own");
    const games::GameInfo* farm = games::game_by_id("farm");
    check(farm && std::wcslen(farm->steamFolder) == 0 && std::wcslen(farm->steamAppId) == 0,
          "an absolute folder or an app id that isn't a number is dropped");
    const games::ModGame* fm = games::mod_game(farm);
    check(fm && !fm->hasAccent && fm->icon.empty(), "an accent that isn't #rrggbb, an icon outside the mod's folder: dropped");
    check(farm && !farm->antiCheatStart, "a bootstrapper without anti-cheat processes to watch is dropped");
    check(farm && farm->features.upscalerService && !farm->features.sideLoadedDlss && g &&
              !g->features.upscalerService && !::lmu::kGame.features.upscalerService &&
              !::ats::kGame.features.upscalerService,
          "features.upscaler: the game uses the upscaler service; a mod.json without it, and Sim-QVFR's own games, "
          "don't");
    check(g && g->launchExe && std::wcscmp(g->launchExe, L"SpaceStart.exe") == 0,
          "launchExe: the program the launcher starts in the exe's place");
    check(self && !self->launchExe && farm && !farm->launchExe && !::ats::kGame.launchExe,
          "launchExe: none, or the exe itself, starts the exe");
    check(g && g->openComposite && std::wcscmp(g->openComposite, L"x64\\openvr_api.dll") == 0 && m &&
              m->openvrDll == L"x64\\openvr_api.dll" && m->openvrProvide.empty(),
          "openvr: the game's openvr_api.dll, OpenComposite to go there (checked as ACC's)");
    const games::ModGame* sm = games::mod_game(self);
    check(sm && sm->openvrDll == L"bin\\openvr_api.dll" && sm->openvrProvide == folder + L"\\openvr_api.dll",
          "openvr: the mod's own file to go there, in its folder");
    const std::vector<std::string> accepted = {"self_proxy_mode", "second_one", "third_one", "fourth_one"};
    check(sm && sm->openvrAccept == accepted && m && m->openvrAccept.empty(),
          "openvr: accept's texts (8 to 64 printable characters, up to 4); a short, non-object or other entry dropped");
    check(farm && !farm->openComposite && fm && fm->openvrDll.empty(), "openvr: a path out of the folders is dropped");

    DeleteFileW((folder + L"\\mod.json").c_str());
    DeleteFileW((folder + L"\\space.png").c_str());
    RemoveDirectoryW(folder.c_str());
    RemoveDirectoryW(mods.c_str());
}

// A mod reads its own settings ([mod_<id>] of the ini SIM_QVFR_INI names) through its copy of the host table, and
// only its own: the section comes from the table's modId, never from the mod.
void mod_reads_its_settings() {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring ini = std::wstring(temp) + L"sqvfr-mod-settings-test.ini";
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"sharp", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"look", L"warm", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"gain", L"0.35", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"bad", L"loud", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"count", L"12", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"neg", L"-2.5", ini.c_str());
    WritePrivateProfileStringW(L"mods", L"cool_sha256", L"abc", ini.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());

    SqvfrHost host = simqvfr::mod_api::host_table();
    check(host.mod_setting && host.modId && *host.modId == '\0', "the shared host table names no mod");
    host.modId = "cool";
    char out[32] = {};
    check(host.mod_setting(&host, "sharp", out, sizeof(out)) == 1 && std::strcmp(out, "1") == 0, "a mod reads its toggle");
    check(sqvfr::setting_on(&host, "sharp", false) && sqvfr::setting_choice(&host, "look", "cool") == "warm",
          "mod.hpp's helpers read the toggle and the choice");
    check(!sqvfr::setting_on(&host, "missing", false) && sqvfr::setting_choice(&host, "missing", "def") == "def",
          "a setting not set gives the mod's default");
    check(sqvfr::setting_float(&host, "gain", 1.0) == 0.35 && sqvfr::setting_float(&host, "missing", 1.5) == 1.5 &&
              sqvfr::setting_float(&host, "bad", 2.0) == 2.0,
          "mod.hpp's setting_float reads a slider, its default when unset or not a number");
    check(sqvfr::setting_int(&host, "count", 0) == 12 && sqvfr::setting_int(&host, "gain", 7) == 0 &&
              sqvfr::setting_int(&host, "neg", 0) == -3 && sqvfr::setting_int(&host, "bad", 5) == 5 &&
              sqvfr::setting_int(&host, "missing", 9) == 9,
          "mod.hpp's setting_int reads a number, rounded; its default when unset or not a number");
    check(host.mod_setting(&host, "cool_sha256", out, sizeof(out)) == -1, "a mod can't read the approvals");
    check(host.mod_setting(&host, "../x", out, sizeof(out)) == -1, "a key that isn't a setting name is refused");
    check(host.mod_setting(&host, "look", out, 3) == -1, "a buffer too small is refused");
    host.modId = "other";
    check(host.mod_setting(&host, "sharp", out, sizeof(out)) == -1, "another mod doesn't see them");
    host.modId = "";
    check(host.mod_setting(&host, "sharp", out, sizeof(out)) == -1, "a mod loaded without an id has no settings");
    SqvfrHost old = host;
    old.size = static_cast<uint32_t>(offsetof(SqvfrHost, modId));
    old.modId = "cool";
    check(!sqvfr::setting_on(&old, "sharp", false), "an older core without the service: the default");

    SetEnvironmentVariableW(L"SIM_QVFR_INI", nullptr);
    DeleteFileW(ini.c_str());
}

// A game's own focus views (quad/focus_images.h), recorded: what the core sends reaches it, what it answers comes back.
class ImagesRecorder final : public simqvfr::FocusImages {
public:
    simqvfr::FocusImagesStart early_, start_;
    float gaze[2][2] = {};
    double k = 0, kY = 0, render = 0, box = 0, boxY = 0, eyeScale = 0, share = 0, mips = 0;
    bool stock = false, allowed = false, scope = false;
    unsigned censusFrames = 0, diag = 0;
    int frameEnds = 0;

    void early(const simqvfr::FocusImagesStart& s) override { early_ = s; }
    bool start(const simqvfr::FocusImagesStart& s) override {
        start_ = s;
        return true;
    }
    void frame_end() override { ++frameEnds; }
    void set_gaze(const float (&ndc)[2][2]) override { std::memcpy(gaze, ndc, sizeof(gaze)); }
    void set_size(double a, double b, double c) override {
        k = a;
        kY = b;
        render = c;
    }
    void set_box(double a, double b) override {
        box = a;
        boxY = b;
    }
    void set_eye_scale(double scale) override { eyeScale = scale; }
    void set_stock(bool on) override { stock = on; }
    void set_eye_texture_match(double a, double b) override {
        share = a;
        mips = b;
    }
    bool focus_image(simqvfr::FocusImage& out) override {
        out.image = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x1230));
        out.state = 0x800;
        out.box = 0.22;
        out.boxY = 0.18;
        out.offset[1][0] = -0.05f;
        out.offset[0][1] = 0.07f;
        return true;
    }
    bool eye_region(float& fx, float& fy) override {
        fx = 0.75f;
        fy = 0.5f;
        return true;
    }
    void eye_allow(bool composed) override { allowed = composed; }
    void gpu_scope(bool compositor) override { scope = compositor; }
    bool census(unsigned frames) override {
        censusFrames = frames;
        return true;
    }
    void set_live_diag(unsigned bits) override { diag = bits; }
    int eyePreset = 0, focusPreset = 0;
    void set_dlss_presets(int eye, int focus) override {
        eyePreset = eye;
        focusPreset = focus;
    }
    bool dlss_state(simqvfr::FocusDlssState& out) override {
        out.seen = true;
        out.gameQuality = 5;
        out.width = out.outWidth = 2000;
        out.height = out.outHeight = 1900;
        out.eyePreset = 6;
        out.focusPreset = 11;
        out.focusRunning = true;
        out.focusRefusedScale = refusedScale;
        out.liveHold = 3;
        out.focusWaitScale = 0.58f;
        out.focusWaitWhy = 1;
        out.gameAa = SQVFR_GAME_AA_FSR;
        return true;
    }
    float refusedScale = 0.67f;
};

class ImagesAdapter final : public GameAdapter {
public:
    explicit ImagesAdapter(simqvfr::FocusImages* images) : images_(images) {}
    simqvfr::FocusImages* focus_images() override { return images_; }

    const GameInfo* info() const override { return &test_game(); }
    bool qvfr_start(const QvfrStart&) override { return false; }
    void qvfr_set_gaze(const float (&)[2][2], const bool (&)[2], bool) override {}
    void qvfr_set_live_layout(const Views4Layout&) override {}
    void qvfr_set_live(double, double, double, bool) override {}
    bool qvfr_dlss_held() override { return false; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
        render[0] = render[1] = output[0] = output[1] = 0;
    }
    bool qvfr_take_frame(Views4Frame&) override { return false; }
    bool qvfr_latest_frame(Views4Frame&) override { return false; }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_frame_end() override {}

private:
    simqvfr::FocusImages* images_;
};

void focus_images_through_the_tables() {
    {  // a game without its own focus views: none on either side
        ImagesAdapter none(nullptr);
        simqvfr::mod_api::AdapterMod mod(none);
        const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
        std::string why;
        auto a = PluginAdapter::create(&test_game(), &t, why);
        check(a && !a->focus_images(), "no focus views when the game has none");
        SqvfrMod old = t;
        old.size = static_cast<uint32_t>(offsetof(SqvfrMod, focus_images));
        auto o = PluginAdapter::create(&test_game(), &old, why);
        check(o && !o->focus_images(), "an older mod's table offers no focus views");
    }
    ImagesRecorder rec;
    ImagesAdapter game(&rec);
    simqvfr::mod_api::AdapterMod mod(game);
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    simqvfr::FocusImages* images = a ? a->focus_images() : nullptr;
    check(images != nullptr, "the game's focus views reach the core");
    if (!images)
        return;
    check(a->focus_images() == images, "one focus-image bridge for the process");

    simqvfr::FocusImagesStart s;
    s.device = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x10));
    s.queue = reinterpret_cast<ID3D12CommandQueue*>(static_cast<uintptr_t>(0x20));
    s.ini = L"C:\\run\\sim-qvfr.ini";
    s.mode = 2;
    s.compose = true;
    s.apiPath = true;
    s.boxFraction = 0.21;
    s.boxFractionY = 0.19;
    s.pixelScale = 1.7;
    s.pixelScaleY = 1.5;
    s.post = true;
    s.dlss = 1;
    s.dlssScale = 0.67;
    check(images->start(s), "start forwards");
    const simqvfr::FocusImagesStart& r = rec.start_;
    check(r.device == s.device && r.queue == s.queue && std::wcscmp(r.ini, s.ini) == 0 && r.mode == 2 && r.compose &&
              r.apiPath && r.boxFraction == 0.21 && r.boxFractionY == 0.19 && r.pixelScale == 1.7 &&
              r.pixelScaleY == 1.5 && r.post && r.dlss == 1 && r.dlssScale == 0.67,
          "the focus views' start round-trips");
    s.device = nullptr;
    s.queue = nullptr;
    images->early(s);
    check(!rec.early_.device && rec.early_.compose && rec.early_.mode == 2, "early forwards without a device");

    const float gaze[2][2] = {{0.1f, -0.2f}, {0.3f, 0.4f}};
    images->set_gaze(gaze);
    images->set_size(1.1, 0.9, 0.5);
    images->set_box(0.25, 0.2);
    images->set_eye_scale(0.8);
    images->set_stock(true);
    images->set_eye_texture_match(0.5, 1.5);
    images->eye_allow(true);
    images->gpu_scope(true);
    images->set_live_diag(0x5);
    images->frame_end();
    check(std::memcmp(rec.gaze, gaze, sizeof(gaze)) == 0 && rec.k == 1.1 && rec.kY == 0.9 && rec.render == 0.5 &&
              rec.box == 0.25 && rec.boxY == 0.2 && rec.eyeScale == 0.8 && rec.stock && rec.share == 0.5 &&
              rec.mips == 1.5 && rec.allowed && rec.scope && rec.diag == 0x5 && rec.frameEnds == 1,
          "the live calls reach the game's focus views");
    check(images->census(4) && rec.censusFrames == 4, "the census forwards");
    images->set_dlss_presets(6, 13);
    check(rec.eyePreset == 6 && rec.focusPreset == 13, "the DLSS presets forward");
    simqvfr::FocusDlssState d;
    check(images->dlss_state(d) && d.seen && !d.forcedDlaa && d.gameQuality == 5 && d.width == 2000 &&
              d.outHeight == 1900 && d.eyePreset == 6 && d.focusPreset == 11 && d.focusRunning,
          "what DLSS runs comes back");
    // The mode the mod's upscaler couldn't make (appended 2026-12-22): through both tables; a mod built before it
    // (its struct cut before the field) reads 0 (none); a core built before it gets no byte past its own size.
    // Control: the cut struct read past its size.
    {
        const bool through = d.focusRefusedScale == 0.67f;
        SqvfrFocusDlssState modSide = sqvfr::sized<SqvfrFocusDlssState>();
        modSide.seen = 1;
        modSide.focusRefusedScale = 0.5f;  // (in memory past an older mod's struct: never written by it)
        const uint32_t cut = static_cast<uint32_t>(offsetof(SqvfrFocusDlssState, focusRefusedScale));
        SqvfrFocusDlssState coreSide = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&coreSide, &modSide, cut);  // (an older mod's write_sized: its own size)
        const float older = simqvfr::mod_api::from_c(coreSide).focusRefusedScale;
        SqvfrFocusDlssState naive = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&naive, &modSide, sizeof(naive));  // (the control: past the older mod's size)
        const float naiveRead = simqvfr::mod_api::from_c(naive).focusRefusedScale;
        struct OldCore {
            SqvfrFocusDlssState s;
        } oldCore{};
        unsigned char* const raw = reinterpret_cast<unsigned char*>(&oldCore.s);
        std::memset(raw, 0xAB, sizeof(oldCore.s));
        oldCore.s.size = cut;  // (an older core's struct: as far as focusRunning)
        sqvfr::write_sized(&oldCore.s, simqvfr::mod_api::to_c(d));
        const bool untouched = raw[cut] == 0xAB && raw[sizeof(oldCore.s) - 1] == 0xAB && oldCore.s.size == cut &&
                               oldCore.s.focusRunning == 1;
        const bool layout = offsetof(SqvfrFocusDlssState, focusRefusedScale) ==
                            offsetof(SqvfrFocusDlssState, focusRunning) + sizeof(int32_t);
        const bool ok = through && older == 0 && untouched && layout;
        std::printf(
            "mod_api gate focus refused mode: through the tables %.2f, an older mod's struct reads %.2f, an older "
            "core's struct untouched past its size %d, layout %d -> %s\n",
            d.focusRefusedScale, older, untouched ? 1 : 0, layout ? 1 : 0, ok ? "PASS" : "CHECK (see the numbers)");
        std::printf("mod_api gate focus refused mode control: the older mod's struct read past its size %.2f -> %s\n",
                    naiveRead, naiveRead != 0 ? "FAIL as it must" : "CHECK (it read 0)");
        check(ok && naiveRead != 0,
              "focusRefusedScale: forwarded, 0 from an older mod, nothing written past an older core's struct");
    }
    // Why the mod holds the live periphery (appended 2026-12-22, liveHold): through both tables; a mod built before it
    // (its struct cut before the field: the 2026-12-22 struct with focusRefusedScale, or older) reads 0 (no reason
    // given); an older core's struct gets nothing past its size. Control: the cut struct read past its size.
    {
        const bool through = d.liveHold == 3;
        SqvfrFocusDlssState modSide = sqvfr::sized<SqvfrFocusDlssState>();
        modSide.seen = 1;
        modSide.focusRefusedScale = 0.5f;
        modSide.liveHold = SQVFR_LIVE_HOLD_MSAA;  // (past an older mod's struct: never written by it)
        const uint32_t cut = static_cast<uint32_t>(offsetof(SqvfrFocusDlssState, liveHold));
        SqvfrFocusDlssState coreSide = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&coreSide, &modSide, cut);
        const simqvfr::FocusDlssState older = simqvfr::mod_api::from_c(coreSide);
        SqvfrFocusDlssState naive = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&naive, &modSide, sizeof(naive));
        const int naiveRead = simqvfr::mod_api::from_c(naive).liveHold;
        SqvfrFocusDlssState oldCore{};
        unsigned char* const raw = reinterpret_cast<unsigned char*>(&oldCore);
        std::memset(raw, 0xAB, sizeof(oldCore));
        oldCore.size = cut;  // (a core with focusRefusedScale but not liveHold)
        sqvfr::write_sized(&oldCore, simqvfr::mod_api::to_c(d));
        const bool untouched = raw[cut] == 0xAB && raw[sizeof(oldCore) - 1] == 0xAB && oldCore.size == cut &&
                               oldCore.focusRefusedScale == 0.67f;
        const bool layout =
            offsetof(SqvfrFocusDlssState, liveHold) == offsetof(SqvfrFocusDlssState, focusRefusedScale) + sizeof(float);
        const bool ok = through && older.liveHold == 0 && older.focusRefusedScale == 0.5f && untouched && layout;
        std::printf(
            "mod_api gate live hold: through the tables %d, an older mod's struct reads %d (its refused mode %.2f "
            "kept), an older core's struct untouched past its size %d, layout %d -> %s\n",
            d.liveHold, older.liveHold, older.focusRefusedScale, untouched ? 1 : 0, layout ? 1 : 0,
            ok ? "PASS" : "CHECK (see the numbers)");
        std::printf("mod_api gate live hold control: the older mod's struct read past its size %d -> %s\n", naiveRead,
                    naiveRead != 0 ? "FAIL as it must" : "CHECK (it read 0)");
        check(ok && naiveRead != 0, "liveHold: forwarded, 0 from an older mod, nothing written past an older core's");
    }
    // The mode that waits for the mod's budget (appended 2026-12-22, after liveHold): through both tables; a mod built
    // with liveHold but before these (its struct cut there) reads none and keeps its liveHold; an older core's struct
    // gets nothing past its size. Control: the cut struct read past its size.
    {
        const bool through = d.focusWaitScale == 0.58f && d.focusWaitWhy == 1;
        SqvfrFocusDlssState modSide = sqvfr::sized<SqvfrFocusDlssState>();
        modSide.seen = 1;
        modSide.liveHold = SQVFR_LIVE_HOLD_FSR;
        modSide.focusWaitScale = 0.5f;  // (past an older mod's struct: never written by it)
        modSide.focusWaitWhy = 2;
        const uint32_t cut = static_cast<uint32_t>(offsetof(SqvfrFocusDlssState, focusWaitScale));
        SqvfrFocusDlssState coreSide = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&coreSide, &modSide, cut);
        const simqvfr::FocusDlssState older = simqvfr::mod_api::from_c(coreSide);
        SqvfrFocusDlssState naive = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&naive, &modSide, sizeof(naive));
        const simqvfr::FocusDlssState naiveRead = simqvfr::mod_api::from_c(naive);
        struct OldCore {
            SqvfrFocusDlssState s;
        } oldCore{};
        unsigned char* const raw = reinterpret_cast<unsigned char*>(&oldCore.s);
        std::memset(raw, 0xAB, sizeof(oldCore.s));
        oldCore.s.size = cut;  // (a core built before them: as far as liveHold)
        sqvfr::write_sized(&oldCore.s, simqvfr::mod_api::to_c(d));
        const bool untouched = raw[cut] == 0xAB && raw[sizeof(oldCore.s) - 1] == 0xAB && oldCore.s.size == cut &&
                               oldCore.s.focusRefusedScale == d.focusRefusedScale && oldCore.s.liveHold == d.liveHold;
        const bool layout = offsetof(SqvfrFocusDlssState, focusWaitScale) ==
                                offsetof(SqvfrFocusDlssState, liveHold) + sizeof(int32_t) &&
                            offsetof(SqvfrFocusDlssState, focusWaitWhy) ==
                                offsetof(SqvfrFocusDlssState, focusWaitScale) + sizeof(float);
        SqvfrFocusDlssState junk = sqvfr::sized<SqvfrFocusDlssState>();
        junk.focusWaitScale = 3.0f, junk.focusWaitWhy = 7;  // (out of range: none)
        const simqvfr::FocusDlssState junkRead = simqvfr::mod_api::from_c(junk);
        SqvfrFocusDlssState sizeWait = sqvfr::sized<SqvfrFocusDlssState>();
        sizeWait.focusWaitScale = 0.67f, sizeWait.focusWaitWhy = 6;  // (+4: the focus size waits, the session's)
        const bool sizeOk = simqvfr::mod_api::from_c(sizeWait).focusWaitWhy == 6;
        const bool ok = through && older.focusWaitScale == 0 && older.focusWaitWhy == 0 &&
                        older.liveHold == SQVFR_LIVE_HOLD_FSR && untouched && layout && junkRead.focusWaitScale == 0 &&
                        junkRead.focusWaitWhy == 0 && sizeOk;
        std::printf(
            "mod_api gate focus mode waits: through the tables %.2f why %d, an older mod's struct reads %.2f why %d, "
            "an older core's struct untouched past its size %d, layout %d, out of range read as none %d -> %s\n",
            d.focusWaitScale, d.focusWaitWhy, older.focusWaitScale, older.focusWaitWhy, untouched ? 1 : 0,
            layout ? 1 : 0, junkRead.focusWaitScale == 0 ? 1 : 0, ok ? "PASS" : "CHECK (see the numbers)");
        std::printf("mod_api gate focus mode waits control: the older mod's struct read past its size %.2f -> %s\n",
                    naiveRead.focusWaitScale, naiveRead.focusWaitScale != 0 ? "FAIL as it must" : "CHECK (it read 0)");
        check(ok && naiveRead.focusWaitScale != 0,
              "focusWaitScale/focusWaitWhy: forwarded, none from an older mod, nothing past an older core's struct");
    }
    // The game's anti-aliasing (appended 2026-12-22, gameAa, after focusWaitWhy): through both tables; a mod built
    // before it (its struct cut there) reads 0 (not said: the menu's words as before) and keeps its wait; an older
    // core's struct gets nothing past its size; a value the core doesn't know reads 0. Control: the cut struct read
    // past its size.
    static_assert(sizeof(SqvfrFocusDlssState) == 64 && offsetof(SqvfrFocusDlssState, gameAa) == 60,
                  "SqvfrFocusDlssState: gameAa the last field, at 60 (ABI 1, appended 2026-12-22)");
    {
        const bool through = d.gameAa == SQVFR_GAME_AA_FSR;
        SqvfrFocusDlssState modSide = sqvfr::sized<SqvfrFocusDlssState>();
        modSide.seen = 1;
        modSide.focusWaitScale = 0.5f, modSide.focusWaitWhy = 2;
        modSide.gameAa = SQVFR_GAME_AA_MSAA;  // (past an older mod's struct: never written by it)
        const uint32_t cut = static_cast<uint32_t>(offsetof(SqvfrFocusDlssState, gameAa));
        SqvfrFocusDlssState coreSide = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&coreSide, &modSide, cut);
        const simqvfr::FocusDlssState older = simqvfr::mod_api::from_c(coreSide);
        SqvfrFocusDlssState naive = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&naive, &modSide, sizeof(naive));
        const int naiveRead = simqvfr::mod_api::from_c(naive).gameAa;
        struct OldCore {
            SqvfrFocusDlssState s;
        } oldCore{};
        unsigned char* const raw = reinterpret_cast<unsigned char*>(&oldCore.s);
        std::memset(raw, 0xAB, sizeof(oldCore.s));
        oldCore.s.size = cut;  // (a core built before it: as far as focusWaitWhy)
        sqvfr::write_sized(&oldCore.s, simqvfr::mod_api::to_c(d));
        const bool untouched = raw[cut] == 0xAB && raw[sizeof(oldCore.s) - 1] == 0xAB && oldCore.s.size == cut &&
                               oldCore.s.focusWaitWhy == d.focusWaitWhy;
        const bool layout =
            offsetof(SqvfrFocusDlssState, gameAa) == offsetof(SqvfrFocusDlssState, focusWaitWhy) + sizeof(int32_t);
        SqvfrFocusDlssState junk = sqvfr::sized<SqvfrFocusDlssState>();
        junk.gameAa = 9;
        const int junkRead = simqvfr::mod_api::from_c(junk).gameAa;
        const bool ok = through && older.gameAa == SQVFR_GAME_AA_UNKNOWN && older.focusWaitScale == 0.5f &&
                        older.focusWaitWhy == 2 && untouched && layout && junkRead == 0;
        std::printf(
            "mod_api gate game aa: through the tables %d, an older mod's struct reads %d (its wait %.2f why %d kept), "
            "an older core's struct untouched past its size %d, layout %d, unknown value read as %d -> %s\n",
            d.gameAa, older.gameAa, older.focusWaitScale, older.focusWaitWhy, untouched ? 1 : 0, layout ? 1 : 0,
            junkRead, ok ? "PASS" : "CHECK (see the numbers)");
        std::printf("mod_api gate game aa control: the older mod's struct read past its size %d -> %s\n", naiveRead,
                    naiveRead != 0 ? "FAIL as it must" : "CHECK (it read 0)");
        check(ok && naiveRead != 0, "gameAa: forwarded, 0 from an older mod, nothing past an older core's struct");
    }

    simqvfr::FocusImage f;
    check(images->focus_image(f) && reinterpret_cast<uintptr_t>(f.image) == 0x1230 && f.state == 0x800 &&
              f.box == 0.22 && f.boxY == 0.18 && f.offset[1][0] == -0.05f && f.offset[0][1] == 0.07f,
          "the focus image comes back whole");
    float fx = 0, fy = 0;
    check(images->eye_region(fx, fy) && fx == 0.75f && fy == 0.5f, "the eye region comes back");

    // A mod's focus-image table from before set_live_diag: the missing entry does nothing.
    SqvfrFocusImages shortTable = *mod.focus_images();
    shortTable.size = static_cast<uint32_t>(offsetof(SqvfrFocusImages, set_live_diag));
    rec.diag = 0;
    SqvfrMod withShort = t;
    static const SqvfrFocusImages* shortPtr = nullptr;
    shortPtr = &shortTable;
    withShort.focus_images = [](void*) { return shortPtr; };
    auto b = PluginAdapter::create(&test_game(), &withShort, why);
    simqvfr::FocusImages* older = b ? b->focus_images() : nullptr;
    check(older != nullptr, "a shorter focus-image table is taken");
    if (older) {
        older->set_live_diag(0x7);
        older->frame_end();
        check(rec.diag == 0 && rec.frameEnds == 2, "an entry beyond the focus-image table does nothing");
    }
}

// An adapter that makes QVFR itself (rFactor 2's): its regulator, sizes, focus look and status cross the tables whole.
class RegulatorRecorder final : public simqvfr::games::IdentityAdapter {
public:
    RegulatorRecorder() : IdentityAdapter(&test_game()) {}
    simqvfr::GpuRegulatorSettings regulator;
    double density = 0, periphery = 0, width = 0, height = 0, feather = 0, radius = 0, offset = 0, sharpness = -1;
    bool outline = false;
    float color[4] = {};
    bool adapter_qvfr() const override { return true; }
    void qvfr_set_regulator(const simqvfr::GpuRegulatorSettings& s, double d) override {
        regulator = s;
        density = d;
    }
    void qvfr_set_density(double p, double w, double h) override {
        periphery = p;
        width = w;
        height = h;
    }
    void qvfr_set_focus_look(double f, double r, bool o, const float (&c)[4], double off) override {
        feather = f;
        radius = r;
        outline = o;
        for (int i = 0; i < 4; ++i)
            color[i] = c[i];
        offset = off;
    }
    void qvfr_set_sharpness(double s) override { sharpness = s; }
    simqvfr::games::QvfrRegulatorStatus qvfr_regulator_status() const override {
        simqvfr::games::QvfrRegulatorStatus r;
        r.active = true;
        r.focus = true;
        r.peripheryPercent = 81.5;
        r.densityPercent = 77;
        r.cutDensity = 23;
        r.gpuMs = 9.5;
        return r;
    }
};

void adapter_qvfr_through_the_tables() {
    RegulatorRecorder rec;
    simqvfr::mod_api::AdapterMod mod(rec);
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    check(t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION) != nullptr &&
              !t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION + 1) &&
              !t.extension(t.self, "sqvfr.nothing", 1) && !t.extension(t.self, nullptr, 1),
          "adapter QVFR: the first-party mod answers its extension by name and version only");
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "adapter QVFR: the table is taken");
    if (!a)
        return;
    check(a->adapter_qvfr(), "adapter QVFR: adapter_qvfr forwards");
    simqvfr::GpuRegulatorSettings s;
    s.focus = true;
    s.decreaseAbove = 111;
    s.increaseBelow = 95;
    s.lowerFrames = 3;
    s.raiseFrames = 120;
    a->qvfr_set_regulator(s, 0.9);
    check(rec.regulator == s && rec.density == 0.9, "adapter QVFR: the regulator's settings arrive whole");
    s.requireGpuBusy = false;
    a->qvfr_set_regulator(s, 0.9);
    check(rec.regulator == s && !rec.regulator.requireGpuBusy, "adapter QVFR: require_gpu_busy off arrives");
    s.requireGpuBusy = true;
    a->qvfr_set_regulator(s, 0.9);
    check(rec.regulator == s && rec.regulator.requireGpuBusy, "adapter QVFR: require_gpu_busy on arrives");
    {
        // A host from before requireGpuBusy was appended: its struct ends before it, which means on (the default).
        const auto* ext = static_cast<const SqvfrModExtAdapterQvfr*>(
            t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION));
        SqvfrRegulatorSettings olderSettings = {sizeof(SqvfrRegulatorSettings), 1, 0, 111, 95, 3, 120, 0};
        olderSettings.size = static_cast<uint32_t>(offsetof(SqvfrRegulatorSettings, requireGpuBusy));
        rec.regulator.requireGpuBusy = false;
        ext->set_regulator(ext->self, &olderSettings, 0.9);
        check(rec.regulator.requireGpuBusy && rec.regulator.focus && rec.regulator.decreaseAbove == 111,
              "adapter QVFR: an older settings struct without require_gpu_busy: on");
    }
    a->qvfr_set_density(0.6, 0.4, 0.35);
    check(rec.periphery == 0.6 && rec.width == 0.4 && rec.height == 0.35, "adapter QVFR: the view sizes arrive");
    const float c[4] = {0.1f, 0.2f, 0.3f, 1.f};
    a->qvfr_set_focus_look(0.1, 0.2, true, c, -3.5);
    check(rec.feather == 0.1 && rec.radius == 0.2 && rec.outline && rec.color[2] == 0.3f && rec.offset == -3.5,
          "adapter QVFR: the focus look arrives");
    a->qvfr_set_sharpness(0.65);
    check(rec.sharpness == 0.65, "adapter QVFR: the sharpness arrives (set_sharpness, appended)");
    const simqvfr::games::QvfrRegulatorStatus r = a->qvfr_regulator_status();
    check(r.active && r.focus && !r.periphery && r.peripheryPercent == 81.5 && r.densityPercent == 77 &&
              r.cutDensity == 23 && r.gpuMs == 9.5,
          "adapter QVFR: the regulator's status comes back, its GPU time with it (gpuMs, appended)");
    {
        // A mod built before gpuMs was appended: its status struct ends at cutDensity, so it writes no further and the
        // host keeps -1 (not known); the rest still arrives.
        static SqvfrModExtAdapterQvfr preGpuMs = {};
        preGpuMs = *static_cast<const SqvfrModExtAdapterQvfr*>(
            t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION));
        preGpuMs.regulator_status = [](void*, SqvfrRegulatorStatus* out) {
            SqvfrRegulatorStatus c = {};
            c.size = static_cast<uint32_t>(offsetof(SqvfrRegulatorStatus, gpuMs));
            c.active = c.focus = 1;
            c.densityPercent = 77;
            c.cutDensity = 23;
            const uint32_t size = out->size;
            std::memcpy(out, &c, std::min(size, c.size));  // as an older sqvfr::write_sized: its own struct's size
            out->size = size;
            return int32_t{1};
        };
        SqvfrMod pre = t;
        pre.extension = [](void*, const char* name, uint32_t) -> const void* {
            return std::strcmp(name, SQVFR_MOD_EXT_ADAPTER_QVFR) == 0 ? &preGpuMs : nullptr;
        };
        auto p = PluginAdapter::create(&test_game(), &pre, why);
        const simqvfr::games::QvfrRegulatorStatus ps =
            p ? p->qvfr_regulator_status() : simqvfr::games::QvfrRegulatorStatus{};
        check(p && ps.active && ps.densityPercent == 77 && ps.cutDensity == 23 && ps.gpuMs == -1,
              "adapter QVFR: an older mod's status without gpuMs: the GPU time not known (-1), the rest arrives");
    }

    // A mod without the extension (a community mod): the core's defaults.
    SqvfrMod without = t;
    without.extension = nullptr;
    auto o = PluginAdapter::create(&test_game(), &without, why);
    check(o && !o->adapter_qvfr() && !o->qvfr_regulator_status().active, "adapter QVFR: no extension, the defaults");
    // An extension table too short for an entry: that entry is the default.
    static SqvfrModExtAdapterQvfr shortExt = {};
    shortExt = *static_cast<const SqvfrModExtAdapterQvfr*>(
        t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION));
    shortExt.size = static_cast<uint32_t>(offsetof(SqvfrModExtAdapterQvfr, regulator_status));
    SqvfrMod shorter = t;
    shorter.extension = [](void*, const char* name, uint32_t) -> const void* {
        return std::strcmp(name, SQVFR_MOD_EXT_ADAPTER_QVFR) == 0 ? &shortExt : nullptr;
    };
    auto sh = PluginAdapter::create(&test_game(), &shorter, why);
    check(sh && sh->adapter_qvfr() && !sh->qvfr_regulator_status().active,
          "adapter QVFR: an entry past the extension's size is the default");
    // A first-party mod built before set_sharpness was appended: its table ends at regulator_status, so the host never
    // calls past it, and everything before still forwards.
    static SqvfrModExtAdapterQvfr oldExt = {};
    oldExt = *static_cast<const SqvfrModExtAdapterQvfr*>(
        t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION));
    oldExt.size = static_cast<uint32_t>(offsetof(SqvfrModExtAdapterQvfr, set_sharpness));
    oldExt.set_sharpness = [](void*, double) { std::abort(); };  // past the size: must never be called
    SqvfrMod older = t;
    older.extension = [](void*, const char* name, uint32_t) -> const void* {
        return std::strcmp(name, SQVFR_MOD_EXT_ADAPTER_QVFR) == 0 ? &oldExt : nullptr;
    };
    auto old = PluginAdapter::create(&test_game(), &older, why);
    check(old != nullptr, "adapter QVFR: a table from before set_sharpness is taken");
    if (old) {
        old->qvfr_set_sharpness(0.3);
        check(rec.sharpness == 0.65, "adapter QVFR: an older table without set_sharpness: the sharpness is not sent");
        old->qvfr_set_focus_look(0.25, 0.2, true, c, -3.5);
        check(rec.feather == 0.25 && old->qvfr_regulator_status().active,
              "adapter QVFR: an older table without set_sharpness: the rest still forwards");
    }
}

// QVFR with the focus views in the mod's own textures: SqvfrMod's entries appended (a community mod's
// through sqvfr::Mod), read only where the table's size reaches them; a shorter table's "sqvfr.focus_views" extension
// (first-party builds from before) answers instead; neither: GameAdapter's defaults.
int atlasTag = 0, rectsTag = 0;
class FocusViewsMod final : public sqvfr::Mod {
public:
    int32_t own = 1, dlss = 1, defer = 1;
    double scale = 1.5;
    int32_t rects[2][4] = {};
    double layoutOuter = 0;
    int32_t qvfr_focus_own_targets() override { return own; }
    double qvfr_offer_scale(const SqvfrLayout& l) override {
        layoutOuter = l.outer;
        return scale;
    }
    int32_t qvfr_focus_dlss() override { return dlss; }
    int32_t defer_swapchain_destroy() override { return defer; }
    void* qvfr_views_atlas(void* const (&)[2], float (&)[4][4]) override { return &atlasTag; }
    void* qvfr_views_atlas_rects(void* const (&)[2], const int32_t (&r)[2][4], float (&uv)[4][4]) override {
        std::memcpy(rects, r, sizeof(rects));
        uv[3][2] = 0.25f;
        return &rectsTag;
    }
};
class OwnTargetsAdapter final : public simqvfr::games::IdentityAdapter {
public:
    OwnTargetsAdapter() : IdentityAdapter(&test_game()) {}
    bool qvfr_focus_own_targets() const override { return true; }
    bool qvfr_focus_dlss() const override { return true; }
    bool defer_swapchain_destroy() const override { return true; }
    double qvfr_offer_scale(const Views4Layout&) const override { return 1.25; }
    ID3D11Texture2D* qvfr_views_atlas_rects(ID3D11Texture2D* const (&)[2], const XrRect2Di (&r)[2],
                                            float (&)[4][4]) override {
        lastWidth = r[1].extent.width;
        return reinterpret_cast<ID3D11Texture2D*>(&rectsTag);
    }
    int lastWidth = 0;
};
void focus_views_through_the_tables() {
    ID3D11Texture2D* const eyes[2] = {nullptr, nullptr};
    const XrRect2Di rects[2] = {{{0, 0}, {800, 600}}, {{800, 0}, {700, 500}}};
    Views4Layout layout;
    layout.outer = 0.7;
    std::string why;

    // A community mod with the whole table: its answers.
    FocusViewsMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "focus views: the table is taken");
    if (!a)
        return;
    check(a->qvfr_focus_own_targets() && a->qvfr_focus_dlss() && a->defer_swapchain_destroy(),
          "focus views: the public queries are the mod's");
    check(a->qvfr_offer_scale(layout) == 1.5 && mod.layoutOuter == 0.7, "focus views: offer scale with the layout");
    float uv[4][4] = {};
    check(a->qvfr_views_atlas_rects(eyes, rects, uv) == reinterpret_cast<ID3D11Texture2D*>(&rectsTag) &&
              mod.rects[1][0] == 800 && mod.rects[1][2] == 700 && mod.rects[1][3] == 500 && uv[3][2] == 0.25f,
          "focus views: the atlas with the eyes' rects");
    mod.own = mod.dlss = mod.defer = sqvfr::Mod::kDefault;
    check(!a->qvfr_focus_own_targets() && !a->qvfr_focus_dlss() && !a->defer_swapchain_destroy(),
          "focus views: kDefault answers are GameAdapter's");
    mod.scale = 99;
    check(a->qvfr_offer_scale(layout) == 1.0, "focus views: an offer scale out of range is 1");
    mod.scale = 0;
    check(a->qvfr_offer_scale(layout) == 1.0, "focus views: an offer scale of 0 is 1");

    // sqvfr::Mod's defaults: the rects form falls back to the mod's qvfr_views_atlas.
    FakeMod plain;
    SqvfrMod p = sqvfr::mod_table(plain, "testgame");
    auto pa = PluginAdapter::create(&test_game(), &p, why);
    check(pa && !pa->qvfr_focus_own_targets() && !pa->qvfr_focus_dlss() && !pa->defer_swapchain_destroy() &&
              pa->qvfr_offer_scale(layout) == 1.0 && pa->qvfr_views_atlas_rects(eyes, rects, uv) == nullptr,
          "focus views: a mod overriding none gets the defaults");

    // A table from before the entries (its size stops after extension), no extension: the defaults, the entries never
    // called, the atlas from qvfr_views_atlas.
    mod.own = mod.dlss = mod.defer = 1;
    mod.scale = 1.5;
    mod.layoutOuter = 0;
    std::memset(mod.rects, 0, sizeof(mod.rects));
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_focus_own_targets));
    older.extension = nullptr;
    auto o = PluginAdapter::create(&test_game(), &older, why);
    check(o && !o->qvfr_focus_own_targets() && !o->qvfr_focus_dlss() && !o->defer_swapchain_destroy() &&
              o->qvfr_offer_scale(layout) == 1.0 && mod.layoutOuter == 0,
          "focus views: entries beyond the table are the defaults");
    check(o && o->qvfr_views_atlas_rects(eyes, rects, uv) == reinterpret_cast<ID3D11Texture2D*>(&atlasTag) &&
              mod.rects[1][2] == 0,
          "focus views: beyond the table, the atlas from qvfr_views_atlas");
    // Cut inside the new entries: the ones reached are the mod's.
    SqvfrMod partial = older;
    partial.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_focus_dlss));
    auto pt = PluginAdapter::create(&test_game(), &partial, why);
    check(pt && pt->qvfr_focus_own_targets() && pt->qvfr_offer_scale(layout) == 1.5 && !pt->qvfr_focus_dlss(),
          "focus views: a table cut inside the entries answers what it reaches");

    // A first-party adapter (ACC's API path) through AdapterMod: the public entries with the whole table; the
    // "sqvfr.focus_views" extension from a table too short for them.
    OwnTargetsAdapter acc;
    simqvfr::mod_api::AdapterMod accMod(acc);
    const SqvfrMod at = sqvfr::mod_table(accMod, "testgame");
    auto fa = PluginAdapter::create(&test_game(), &at, why);
    check(fa && fa->qvfr_focus_own_targets() && fa->qvfr_focus_dlss() && fa->defer_swapchain_destroy() &&
              fa->qvfr_offer_scale(layout) == 1.25,
          "focus views: a first-party adapter through the public entries");
    check(fa && fa->qvfr_views_atlas_rects(eyes, rects, uv) == reinterpret_cast<ID3D11Texture2D*>(&rectsTag) &&
              acc.lastWidth == 700,
          "focus views: a first-party adapter's atlas with the rects");
    SqvfrMod accOld = at;
    accOld.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_focus_own_targets));
    acc.lastWidth = 0;
    auto fo = PluginAdapter::create(&test_game(), &accOld, why);
    check(fo && fo->qvfr_focus_own_targets() && fo->qvfr_focus_dlss() && fo->defer_swapchain_destroy() &&
              fo->qvfr_offer_scale(layout) == 1.25,
          "focus views: an older first-party table through the extension");
    check(fo && fo->qvfr_views_atlas_rects(eyes, rects, uv) == reinterpret_cast<ID3D11Texture2D*>(&rectsTag) &&
              acc.lastWidth == 700,
          "focus views: an older first-party table's atlas through the extension");
}

// Fail-soft (mod_guard.h): a fault in a mod's entry turns the mod off for the session; the core's calls answer as if
// it had no entries, and the game runs on. A C++ exception leaving the mod is a fault too; the entry point is guarded.
volatile int* volatile faultAt = nullptr;
int guardFrameEnds = 0;
void mod_faults_turn_it_off() {
    using simqvfr::mod_api::fault_line;
    using simqvfr::mod_api::stops_fault;
    SqvfrMod t = {};
    t.size = sizeof t;
    t.abi = SQVFR_ABI_VERSION;
    t.gameId = "testgame";
    t.frame_end = [](void*) { ++guardFrameEnds; };
    t.has_qvfr = [](void*) -> int32_t { return 1; };
    t.qvfr_start = [](void*, const SqvfrQvfrStart*) -> int32_t { return *faultAt; };
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "guard: the table is taken");
    if (!a)
        return;
    a->frame_end();
    check(guardFrameEnds == 1 && !a->guard().off, "guard: a good entry runs");
    check(!a->qvfr_start(QvfrStart{}) && a->guard().off && a->guard().faults == 1,
          "guard: a fault in an entry is stopped and turns the mod off");
    a->frame_end();
    check(guardFrameEnds == 1, "guard: once off, its entries aren't called");
    check(a->has_qvfr(), "guard: once off, a query gets GameAdapter's answer");

    SqvfrMod th = t;
    th.qvfr_start = [](void*, const SqvfrQvfrStart*) -> int32_t { throw std::runtime_error("from the mod"); };
    auto c = PluginAdapter::create(&test_game(), &th, why);
    check(c && !c->qvfr_start(QvfrStart{}) && c->guard().off, "guard: a C++ exception leaving the mod is a fault");

    check(!PluginAdapter::load(&test_game(), [](const SqvfrHost*) -> const SqvfrMod* { return reinterpret_cast<const SqvfrMod*>(static_cast<intptr_t>(*faultAt)); }, why, "crashy") &&
              why.find("faulted in its entry point") != std::string::npos,
          "guard: a fault in the entry point refuses the mod");

    check(stops_fault(0xC0000005) && stops_fault(0xE06D7363) && !stops_fault(0xC00000FD) && !stops_fault(0x80000003),
          "guard: faults stopped, a stack overflow and a breakpoint not");
    const std::string line = fault_line("hello", "frame_end", 0xC0000005, "sqvfr-mod-hello.dll+0x1a2b0", false);
    check(line == "mod: hello faulted in frame_end (exception 0xC0000005 at sqvfr-mod-hello.dll+0x1a2b0): it is off for "
                  "the rest of this session, the game runs on without it",
          "guard: the log line the launcher reads");
    check(fault_line("hello", "qvfr_start", 5, "sim-qvfr.dll+0x9", true).find("Sim-QVFR's own code") != std::string::npos,
          "guard: a fault in the core during a mod's call says so");

    using simqvfr::mod_api::safe_mode_names;
    check(safe_mode_names(L"a, hello", L"hello", false) && safe_mode_names(L"HELLO", L"hello", false) &&
              !safe_mode_names(L"hello", L"hello", true) && !safe_mode_names(L"", L"hello", false) &&
              !safe_mode_names(L"hello2", L"hello", false),
          "safe mode: the layer leaves out a named community mod, never a first-party one");
}

}  // namespace

// The "patches game code" tier (mod.json "patchesGameCode"): never while an anti-cheat runs, whatever else the mod is;
// offline it loads as its tier says, the log saying it patches game code; never curated.
void patches_game_code_tier() {
    using simqvfr::mod_api::decide_mod_trust;
    using simqvfr::mod_api::ModTrust;
    using simqvfr::mod_api::TrustInput;
    const std::string hash(64, 'a');
    TrustInput c;
    c.mod.sha256 = hash;
    c.mod.signatureTrusted = true;
    c.mod.thumbprint = L"0123456789ABCDEF0123456789ABCDEF01234567";
    c.mod.signer = L"Some Author";
    c.approval.sha256 = hash;
    c.approval.online = true;
    c.patchesGameCode = true;
    const auto offline = decide_mod_trust(c);
    check(offline.trust == ModTrust::Community && offline.why.find("patches game code") != std::string::npos,
          "tier: approved, a mod that patches game code loads offline, and the log says it patches game code");
    c.onlineLaunch = true;
    const auto online = decide_mod_trust(c);
    check(online.trust == ModTrust::Refused && online.why.find("patches game code") != std::string::npos,
          "tier: never while an anti-cheat runs, even signed and allowed online");
    TrustInput official = c;
    official.mod.thumbprint = L"4683DA63C881A76D5A1E803751B481F621ADF9C1";
    official.coreOfficial = true;
    check(decide_mod_trust(official).trust == ModTrust::Refused, "tier: not even an official one");
    TrustInput developer = c;
    developer.developerFolder = true;
    developer.onlineLaunch = false;
    check(decide_mod_trust(developer).trust == ModTrust::Community, "tier: a developer's own build, offline: as before");
    c.patchesGameCode = false;
    check(decide_mod_trust(c).trust == ModTrust::Community && decide_mod_trust(c).why.find("patches") == std::string::npos,
          "tier: the same mod without the flag runs online as allowed");
    check(!simqvfr::mod_api::may_be_curated(true) && simqvfr::mod_api::may_be_curated(false),
          "tier: never curated");

    // mod.json's flag, as the core reads it beside the DLL.
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / L"sqvfr-tier-test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    const auto manifest = [&](const char* text) {
        std::ofstream(dir / L"mod.json", std::ios::binary) << text;
        return simqvfr::mod_api::manifest_patches_game_code(dir.wstring());
    };
    check(manifest(R"({"id":"x","patchesGameCode":true})"), "tier: the core reads patchesGameCode");
    check(!manifest(R"({"id":"x","patchesGameCode":false})") && !manifest(R"({"id":"x"})") &&
              !manifest(R"({"id":"x","patchesGameCode":"yes"})") && !manifest("not json"),
          "tier: false, absent, not a bool or no JSON: not that tier");
    std::filesystem::remove_all(dir, ec);
    check(!simqvfr::mod_api::manifest_patches_game_code(dir.wstring()), "tier: no mod.json: not that tier");
}

// A mod made for a newer Sim-QVFR (mod.json minSimQvfr): the core refuses it at load, before the trust check, with the
// launcher's comparison (version_compare.h); a development core ("dev") and a mod without a floor load as before.
void core_refuses_newer_mods() {
    namespace fs = std::filesystem;
    using simqvfr::mod_api::mod_needs_newer_core;
    const fs::path dir = fs::temp_directory_path() / L"sqvfr-floor-test" / L"later";
    std::error_code ec;
    fs::remove_all(dir.parent_path(), ec);
    fs::create_directories(dir);
    std::ofstream(dir / L"mod.json", std::ios::binary) << R"({"id":"later","version":"1.0.0","minSimQvfr":"2.1.0","dll":"later.dll"})";
    std::ofstream(dir / L"later.dll", std::ios::binary) << "not loaded";
    const std::string why = mod_needs_newer_core(dir.wstring(), L"2.0.0-nightly (abc1234)");
    check(why.find("2.1.0") != std::string::npos && why.find("2.0.0-nightly") != std::string::npos,
          "floor: a mod that needs 2.1.0 on a 2.0.0-nightly core: refused, both versions said");
    check(mod_needs_newer_core(dir.wstring(), L"2.1.0").empty() && mod_needs_newer_core(dir.wstring(), L"2.1.1-nightly").empty() &&
              mod_needs_newer_core(dir.wstring(), L"dev").empty(),
          "floor: a core as new or newer, or a development core: loads");
    simqvfr::mod_api::TrustVerdict verdict;
    std::string loadWhy;
    const auto refused = simqvfr::mod_api::load_checked_mod((dir / L"later.dll").wstring(), L"later",
                                                            (dir.parent_path() / L"sim-qvfr.ini").wstring(), nullptr, false,
                                                            false, verdict, loadWhy, L"2.0.0-nightly (abc1234)");
    check(!refused && loadWhy.find("needs Sim-QVFR 2.1.0") != std::string::npos && verdict.why == loadWhy,
          "floor: load_checked_mod refuses it before the trust check, the reason for the log");
    std::ofstream(dir / L"mod.json", std::ios::binary) << R"({"id":"later","version":"1.0.0","dll":"later.dll"})";
    check(mod_needs_newer_core(dir.wstring(), L"2.0.0").empty(), "floor: none in mod.json: any core");
    // One of Sim-QVFR's own mods older than this core runs (version_compare.h first_party_mod_floor: LMU 1.0.1 since
    // 2.0.2): refused whatever the core's version; the floor's release and newer load.
    std::ofstream(dir / L"mod.json", std::ios::binary) << R"({"id":"lmu","version":"1.0.0","dll":"later.dll"})";
    const std::string old = mod_needs_newer_core(dir.wstring(), L"2.0.2");
    check(old.find("lmu mod 1.0.1") != std::string::npos && old.find("this is 1.0.0") != std::string::npos &&
              !mod_needs_newer_core(dir.wstring(), L"dev").empty(),
          "mod floor: LMU mod 1.0.0 refused, the floor and its version said");
    std::ofstream(dir / L"mod.json", std::ios::binary) << R"({"id":"lmu","version":"1.0.1","dll":"later.dll"})";
    check(mod_needs_newer_core(dir.wstring(), L"2.0.2").empty(), "mod floor: LMU mod 1.0.1 loads");
    check(simqvfr::mod_older_than_floor(L"lmu", L"1.0.0") && !simqvfr::mod_older_than_floor(L"lmu", L"1.0.1") &&
              !simqvfr::mod_older_than_floor(L"lmu", L"1.1.0") && !simqvfr::mod_older_than_floor(L"ace", L"1.0.0") &&
              !simqvfr::mod_older_than_floor(L"lmu", L"dev"),
          "mod floor: only LMU below 1.0.1; other mods and unversioned ones never");
    fs::remove_all(dir.parent_path(), ec);
}

// The focus-image path (quad/focus_images.h focus_images_path, the layer's apiPath): ACE's as before, and any other game
// whose mod offers focus images through its table.
void focus_images_path_for_any_mod() {
    int asked = 0;
    const auto never = [&] {
        ++asked;
        return false;
    };
    check(simqvfr::focus_images_path("ace", true, never) && asked == 0, "ACE: the path on with QVFR, images not asked");
    check(!simqvfr::focus_images_path("ace", false, never) && asked == 0, "ACE: no path without QVFR");
    check(!simqvfr::focus_images_path("testgame", false, never) && asked == 0, "no QVFR: images not asked");
    std::string why;
    {  // a mod without focus images: no path
        ImagesAdapter none(nullptr);
        simqvfr::mod_api::AdapterMod mod(none);
        const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
        auto a = PluginAdapter::create(&test_game(), &t, why);
        check(a && !simqvfr::focus_images_path("testgame", true, [&] { return a->focus_images() != nullptr; }),
              "a mod without focus images: no focus-image path");
    }
    ImagesRecorder rec;
    ImagesAdapter game(&rec);
    simqvfr::mod_api::AdapterMod mod(game);
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a && simqvfr::focus_images_path("testgame", true, [&] { return a->focus_images() != nullptr; }),
          "a mod with a focus-images table: the focus-image path");
    check(a && !simqvfr::focus_images_path("testgame", false, [&] { return a->focus_images() != nullptr; }),
          "a mod with a table, but no QVFR this launch: no path");
}

// A community mod in a launch its game's anti-cheat protects (README.md section 9): the gate (games/game.h
// anticheat_gate, as adapters.cpp uses it) and the trust check (mod_trust.h), every combination.
void online_path_for_community_mods() {
    using simqvfr::games::anticheat_gate;
    using simqvfr::mod_api::decide_mod_trust;
    using simqvfr::mod_api::ModTrust;
    using simqvfr::mod_api::TrustInput;
    // Sim-QVFR's own games, as before: guarded while the anti-cheat runs unless chosen with a bootstrapper; the mod is
    // judged online exactly when the anti-cheat runs.
    for (int running = 0; running < 2; ++running)
        for (int chosen = 0; chosen < 2; ++chosen)
            for (int start = 0; start < 2; ++start) {
                const auto g = anticheat_gate(running != 0, chosen != 0, start != 0, false);
                check(g.guarded == (running && !(chosen && start)) && g.online == (running != 0),
                      "anti-cheat gate: Sim-QVFR's own games unchanged");
            }
    // A mod-added game: the same guard; through its bootstrapper it is judged online even before the process shows.
    check(anticheat_gate(true, false, true, true).guarded, "a mod's game: the anti-cheat runs, not chosen: only logs");
    check(anticheat_gate(true, true, false, true).guarded, "a mod's game without antiCheatStart: only logs, chosen or not");
    check(!anticheat_gate(true, true, true, true).guarded && anticheat_gate(true, true, true, true).online,
          "a mod's game run with its anti-cheat: its mod judged online");
    check(!anticheat_gate(false, true, true, true).guarded && anticheat_gate(false, true, true, true).online,
          "through the bootstrapper before the anti-cheat shows: still judged online (fails closed)");
    check(!anticheat_gate(false, false, true, true, true).online,
          "the launcher's direct start of a mod's game, no anti-cheat seen: offline");

    // The trust check online: only approved + signed by its author + Allow online + no game-code patching.
    const std::string hash(64, 'a');
    const std::wstring author = L"0123456789ABCDEF0123456789ABCDEF01234567";
    for (int signedByAuthor = 0; signedByAuthor < 2; ++signedByAuthor)
        for (int allowOnline = 0; allowOnline < 2; ++allowOnline)
            for (int patches = 0; patches < 2; ++patches)
                for (int online = 0; online < 2; ++online) {
                    TrustInput in;
                    in.mod.sha256 = hash;
                    in.mod.signatureTrusted = signedByAuthor != 0;
                    in.mod.thumbprint = signedByAuthor ? author : L"";
                    in.mod.signer = signedByAuthor ? L"Some Author" : L"";
                    in.approval.sha256 = hash;
                    in.approval.online = allowOnline != 0;
                    in.patchesGameCode = patches != 0;
                    in.onlineLaunch = online != 0;
                    in.coreOfficial = true;
                    const bool runs = decide_mod_trust(in).trust == ModTrust::Community;
                    const bool expected = online ? (signedByAuthor && allowOnline && !patches) : true;
                    check(runs == expected, "online path: signed x Allow online x patchesGameCode x anti-cheat");
                }
    {  // never online: the developer folder, or a file changed since its approval, or Allow online taken back
        TrustInput in;
        in.mod.sha256 = hash;
        in.mod.signatureTrusted = true;
        in.mod.thumbprint = author;
        in.approval.sha256 = hash;
        in.approval.online = true;
        in.onlineLaunch = true;
        in.developerFolder = true;
        check(decide_mod_trust(in).trust == ModTrust::Refused, "online path: never from the developer folder");
        in.developerFolder = false;
        in.approval.sha256 = std::string(64, 'b');
        check(decide_mod_trust(in).trust == ModTrust::Refused, "online path: a changed, unapproved file fails closed");
        in.approval.sha256 = hash;
        in.approval.online = false;
        check(decide_mod_trust(in).trust == ModTrust::Refused, "online path: Allow online taken back fails closed");
    }
    // Willie's decision: an update signed with the approved file's certificate keeps the approval and
    // Allow online (trust_rules tests the update itself).
    check(simqvfr::mod_api::kSignedUpdatesKeepApproval, "signed updates keep their approval (as decided)");
}

// The online path's fail-closed rules (the security review): the verdict for a mod's game, Run with
// anti-cheat per game, the well-known anti-cheats, an official signature under a community id, an unreadable mod.json,
// other DLLs in a mod's folder, and a mod turned off when its game's anti-cheat shows after it loaded.
void online_path_fails_closed() {
    namespace games = simqvfr::games;
    using games::anticheat_gate;
    using simqvfr::mod_api::decide_mod_trust;
    using simqvfr::mod_api::ModTrust;
    using simqvfr::mod_api::TrustInput;
    // The verdict for a mod's game: online unless the launcher started it directly and no anti-cheat is seen at all.
    check(anticheat_gate(false, false, false, true, false, false).online,
          "a mod's game not started directly by the launcher (Steam, the mark lost): judged online");
    check(!anticheat_gate(false, false, false, true, true, false).online, "the launcher's direct start: offline");
    check(anticheat_gate(false, false, false, true, true, true).online &&
              !anticheat_gate(false, false, false, true, true, true).guarded,
          "another known anti-cheat on the PC: judged online, Sim-QVFR not switched off");
    check(anticheat_gate(true, false, true, true, true, false).guarded, "its own anti-cheat running: only logs");
    for (int chosen = 0; chosen < 2; ++chosen)
        for (int start = 0; start < 2; ++start)
            for (int direct = 0; direct < 2; ++direct)
                for (int elsewhere = 0; elsewhere < 2; ++elsewhere)
                    for (int running = 0; running < 2; ++running) {
                        const auto g = anticheat_gate(running != 0, chosen != 0, start != 0, false, direct != 0,
                                                      elsewhere != 0);
                        check(g.guarded == (running && !(chosen && start)) && g.online == (running != 0),
                              "Sim-QVFR's own games: the new inputs change nothing");
                    }

    // The launcher's mark: "direct:<its pid>", taken only from a near ancestor.
    {
        const unsigned long parent[3] = {1234, 0, 0}, grand[3] = {5, 1234, 0}, other[3] = {5, 6, 7}, none[3] = {};
        check(games::launch_mark_value(false, 1234) == L"direct:1234" && games::launch_mark_value(true, 1234) == L"anticheat",
              "the launcher's mark: direct with its id, or anticheat");
        check(games::direct_launch_mark(L"direct:1234", parent) && games::direct_launch_mark(L"direct:1234", grand),
              "a direct mark from the parent or a near ancestor is taken");
        check(!games::direct_launch_mark(L"direct:1234", other) && !games::direct_launch_mark(L"direct:1234", none),
              "a direct mark another process left in the environment isn't");
        check(!games::direct_launch_mark(L"direct", parent) && !games::direct_launch_mark(L"direct:12x4", parent) &&
                  !games::direct_launch_mark(L"anticheat", parent) && !games::direct_launch_mark(L"", parent),
              "anything else isn't a direct start");
    }

    // The process scan: this test's own exe named as a game's anti-cheat is found as the game's own.
    {
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const std::wstring exeName = std::filesystem::path(self).filename().wstring();
        const wchar_t* list[] = {exeName.c_str(), nullptr};
        games::GameInfo g{};
        g.id = "scantest";
        g.name = L"Scan test";
        g.exeName = L"ScanTest.exe";
        g.antiCheat = list;
        const games::AntiCheatScan scan = games::anticheat_scan(g);
        check(scan.own && !scan.unreadable && scan.found.find(exeName) != std::wstring::npos && scan.ancestors[0] != 0 &&
                  scan.parent == scan.ancestors[0],
              "anticheat_scan: a running process the game names is its own anti-cheat; the parent is known");
        std::wstring found;
        check(games::anticheat_running(g, found) && !found.empty(), "anticheat_running (Sim-QVFR's own games): found");
        g.antiCheat = nullptr;
        check(!games::anticheat_running(g, found), "anticheat_running: no names, nothing (the known list isn't theirs)");
        check(!games::anticheat_scan(g).own, "anticheat_scan: no names and not started by a known one: not its own");

        // The session check's step: once an anti-cheat runs, the mod is turned off and the notice shown.
        g.antiCheat = list;
        ImagesAdapter none(nullptr);
        simqvfr::mod_api::AdapterMod mod(none);
        const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
        std::string why;
        auto a = PluginAdapter::create(&test_game(), &t, why);
        simqvfr::games::qvfr_off_reset_for_tests();
        check(a && games::anticheat_drop_if_running(g, *a) && a->guard().off.load() && games::qvfr_off_reported() &&
                  games::qvfr_dropped(),
              "the session check turns the mod off, drops the core's QVFR and shows Sim-QVFR is off");
        simqvfr::games::qvfr_off_reset_for_tests();
        // With the mod's file: the online trust check again first; one that fails it (here: no such file) is dropped.
        auto b = PluginAdapter::create(&test_game(), &t, why);
        check(b && games::anticheat_drop_if_running(g, *b, L"C:\\nowhere\\sim-qvfr-x.dll", L"x", false) &&
                  b->guard().off.load(),
              "a mod that fails the online trust check again is dropped");
        simqvfr::games::qvfr_off_reset_for_tests();
    }

    // Well-known anti-cheats, for every mod's game.
    check(games::known_anticheat(L"EasyAntiCheat_EOS.exe") && games::known_anticheat(L"beservice.EXE") &&
              !games::known_anticheat(L"SpaceSim.exe") && !games::known_anticheat(L""),
          "known anti-cheat process names, any case");

    // Run with anti-cheat per game: a first-party game takes the old shared switch until it has its own key; a mod's
    // game never does.
    {
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring ini = std::wstring(temp) + L"sqvfr-anticheat-test.ini";
        DeleteFileW(ini.c_str());
        WritePrivateProfileStringW(L"launcher", L"anticheat", L"1", ini.c_str());
        check(games::anticheat_chosen(ini.c_str(), ::lmu::kGame), "a choice made before it was per game carries over");
        check(games::anticheat_key(::lmu::kGame) == L"anticheat_lmu", "the per-game key");
        WritePrivateProfileStringW(L"launcher", L"anticheat_lmu", L"0", ini.c_str());
        check(!games::anticheat_chosen(ini.c_str(), ::lmu::kGame), "the game's own key decides once it has one");
        WritePrivateProfileStringW(L"launcher", L"anticheat_lmu", L"1", ini.c_str());
        WritePrivateProfileStringW(L"launcher", L"anticheat", L"0", ini.c_str());
        check(games::anticheat_chosen(ini.c_str(), ::lmu::kGame), "and on");
        const games::GameInfo* mod = games::game_by_id("spacesim");  // mod_adds_a_game's
        if (mod) {
            WritePrivateProfileStringW(L"launcher", L"anticheat", L"1", ini.c_str());
            check(!games::anticheat_chosen(ini.c_str(), *mod), "a mod's game never takes the shared switch");
            WritePrivateProfileStringW(L"launcher", L"anticheat_spacesim", L"1", ini.c_str());
            check(games::anticheat_chosen(ini.c_str(), *mod), "a mod's game: its own opt-in");
        } else {
            check(false, "mod_adds_a_game's game is listed (run order)");
        }
        DeleteFileW(ini.c_str());
    }

    const std::string hash(64, 'a');
    const std::wstring official = L"4683DA63C881A76D5A1E803751B481F621ADF9C1";
    const std::wstring author = L"0123456789ABCDEF0123456789ABCDEF01234567";
    {  // the maintainer's signature under a community id: refused, online and offline, approved or not
        TrustInput in;
        in.mod.sha256 = hash;
        in.mod.signatureTrusted = true;
        in.mod.thumbprint = official;
        in.approval.sha256 = hash;
        in.approval.online = true;
        for (int online = 0; online < 2; ++online) {
            in.onlineLaunch = online != 0;
            const auto v = decide_mod_trust(in);
            check(v.trust == ModTrust::Refused && v.why.find("community mod's folder") != std::string::npos,
                  "an officially signed DLL under a community id is refused, and the log says why");
        }
        in.firstPartyId = true;
        in.onlineLaunch = true;
        check(decide_mod_trust(in).trust == ModTrust::Official, "under Sim-QVFR's own id it stays official");
        in.foreignCompanion = "vendor.dll";
        check(decide_mod_trust(in).trust == ModTrust::Official, "Sim-QVFR's own mod: its folder isn't held to the rule");
        in.foreignCompanion.clear();
        in.modAddedGame = true;
        check(decide_mod_trust(in).trust == ModTrust::Refused,
              "the maintainer's signature for a game a mod adds: refused, even under a first-party folder name");
    }
    {  // online, what can't be checked refuses; offline it doesn't matter
        TrustInput in;
        in.mod.sha256 = hash;
        in.mod.signatureTrusted = true;
        in.mod.thumbprint = author;
        in.approval.sha256 = hash;
        in.approval.online = true;
        in.onlineLaunch = true;
        check(decide_mod_trust(in).trust == ModTrust::Community, "signed, approved, allowed online: runs (the base case)");
        in.manifestUnreadable = true;
        check(decide_mod_trust(in).trust == ModTrust::Refused, "online: a mod.json that can't be read refuses");
        in.onlineLaunch = false;
        check(decide_mod_trust(in).trust == ModTrust::Community, "offline: approval is enough");
        in.manifestUnreadable = false;
        in.onlineLaunch = true;
        in.foreignCompanion = "helper.dll";
        const auto v = decide_mod_trust(in);
        check(v.trust == ModTrust::Refused && v.why.find("helper.dll") != std::string::npos,
              "online: another DLL in its folder not signed by its author refuses, named");
        in.mod.signatureTrusted = false;
        in.mod.thumbprint.clear();
        check(decide_mod_trust(in).why.find("not signed") != std::string::npos,
              "an unsigned mod with a companion is refused for its own signature first");
    }
    {  // the folder scan and the manifest read
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path folder = fs::path(tmp) / L"sqvfr-companion-test";
        std::error_code ec;
        fs::remove_all(folder, ec);
        fs::create_directories(folder, ec);
        const auto put = [&](const wchar_t* name, const char* text) {
            std::ofstream(folder / name, std::ios::binary) << text;
        };
        put(L"sim-qvfr-x.dll", "not a real dll");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"sim-qvfr-x.dll").wstring(), author).empty(),
              "a mod's folder with its one DLL: nothing foreign");
        put(L"notes.txt", "just text");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"sim-qvfr-x.dll").wstring(), author).empty(),
              "a file that isn't code doesn't count");
        put(L"helper.bin", "MZ and then some code");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"sim-qvfr-x.dll").wstring(), author) == L"helper.bin",
              "code under another extension (an MZ header) is named");
        fs::remove(folder / L"helper.bin", ec);
        put(L"helper.dll", "unsigned");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"sim-qvfr-x.dll").wstring(), author) == L"helper.dll",
              "an unsigned second DLL is named");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"missing" / L"x.dll").wstring(), author) ==
                  L"(the folder can't be listed)",
              "a folder that can't be listed counts as foreign");
        check(!simqvfr::mod_api::read_manifest_flags(folder.wstring()).readable, "no mod.json: not readable");
        put(L"mod.json", "{ not json");
        check(!simqvfr::mod_api::read_manifest_flags(folder.wstring()).readable, "a broken mod.json: not readable");
        put(L"mod.json", R"({"patchesGameCode": "yes"})");
        check(!simqvfr::mod_api::read_manifest_flags(folder.wstring()).readable, "a flag that isn't a bool: not trusted");
        put(L"mod.json", R"({"patchesGameCode": true})");
        const auto flags = simqvfr::mod_api::read_manifest_flags(folder.wstring());
        check(flags.readable && flags.patchesGameCode, "a good mod.json: read, its flag");
        fs::remove_all(folder, ec);
    }
    {  // a mod turned off for the rest of the session (its game's anti-cheat came up after it loaded)
        ImagesAdapter none(nullptr);
        simqvfr::mod_api::AdapterMod mod(none);
        const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
        std::string why;
        auto a = PluginAdapter::create(&test_game(), &t, why);
        check(a && !a->guard().off.load(), "loaded, on");
        if (a) {
            a->turn_off("a test");
            check(a->guard().off.load(), "turned off: its entries are no longer called");
        }
    }
}

// Sim-QVFR's frame generation through the tables (appended to ABI 1): a mod's caps, its views' SRVs as they
// are (one device), its UI mask; a first-party adapter through AdapterMod; a table from before the entries (an older
// size) delivers nothing, so the layer's guard keeps frame generation off there (FramegenBlock::NoVectors).
int motionTag = 0, depthTag = 0, uiMaskTag = 0;
class FramegenMod final : public sqvfr::Mod {
public:
    int views = 0;
    SqvfrFramegenCaps framegen_caps() override {
        SqvfrFramegenCaps c = sqvfr::sized<SqvfrFramegenCaps>();
        c.vectors = c.depth = c.focusVectors = 1;
        return c;
    }
    bool framegen_view(int32_t view, SqvfrFramegenView& out) override {
        ++views;
        if (view < 0 || view > 3)
            return false;
        out.motion = &motionTag;
        out.depth = &depthTag;
        out.width = 640 + static_cast<uint32_t>(view);
        out.height = 480;
        out.viewWidth = 1280;
        out.viewHeight = 960;
        out.depthTerms[0] = 0.0;
        out.depthTerms[1] = 0.05;
        out.fresh = 1;
        out.headRemoved = 1;
        out.jitter[0] = 0.25f;
        out.jitter[1] = -0.25f;
        return true;
    }
    void* qvfr_ui_mask() override { return &uiMaskTag; }
};
class FramegenAdapter final : public simqvfr::games::IdentityAdapter {
public:
    FramegenAdapter() : IdentityAdapter(&test_game()) {}
    simqvfr::games::FramegenCaps framegen_caps() const override {
        simqvfr::games::FramegenCaps c;
        c.vectors = c.depth = true;
        c.uiMask = true;
        return c;
    }
    bool framegen_view(int view, simqvfr::games::FramegenView& out) override {
        if (view != 1)
            return false;
        out.motion = reinterpret_cast<ID3D11ShaderResourceView*>(&motionTag);
        out.width = 320;
        out.fresh = true;
        out.jitter[1] = 0.5f;
        return true;
    }
    ID3D11Texture2D* qvfr_ui_mask() override { return reinterpret_cast<ID3D11Texture2D*>(&uiMaskTag); }
};
simqvfr::layer::FramegenBlock block_with(bool vectors) {
    simqvfr::layer::FramegenGuards g;
    g.wanted = g.cpuSettings = g.composited = true;
    g.vectors = vectors;
    return simqvfr::layer::framegen_block(g);
}
// Convergence's aim (SqvfrMod::qvfr_set_fixation_aim, appended ): the core's aim reaches a mod's table and a
// first-party adapter behind AdapterMod; a table from before the entry never gets it.
class AimMod final : public sqvfr::Mod {
public:
    float tan[2] = {};
    bool valid = false;
    int calls = 0;
    void qvfr_set_fixation_aim(const float (&t)[2], bool v) override {
        tan[0] = t[0];
        tan[1] = t[1];
        valid = v;
        ++calls;
    }
};
class AimAdapter final : public simqvfr::games::IdentityAdapter {
public:
    AimAdapter() : IdentityAdapter(&test_game()) {}
    float tan[2] = {};
    bool valid = false;
    int calls = 0;
    void qvfr_set_fixation_aim(const float (&t)[2], bool v) override {
        tan[0] = t[0];
        tan[1] = t[1];
        valid = v;
        ++calls;
    }
};
// The SDK's multi-view remap (mod_multi_view.hpp): the focus view's clip position from its eye's, as the twins apply it.
void multi_view_remap_maths() {
    // An eye of +-1 tangent each way, a focus box of a quarter of it centred at (0.25, -0.1).
    const float eye[4] = {-1.0f, 1.0f, 1.0f, -1.0f}, focus[4] = {0.0f, 0.5f, 0.15f, -0.35f};
    const sqvfr::MultiViewRemap r = sqvfr::multi_view_remap(eye, focus);
    const auto ndc = [&](float tx, float ty, float& x, float& y) {  // the eye's NDC of a tangent, remapped
        x = r.a * tx + r.b;
        y = r.c * ty + r.d;
    };
    float x = 0, y = 0;
    ndc(0.25f, -0.1f, x, y);
    const bool centre = std::fabs(x) < 1e-5f && std::fabs(y) < 1e-5f;
    ndc(0.0f, 0.15f, x, y);
    const bool corner = std::fabs(x + 1) < 1e-5f && std::fabs(y - 1) < 1e-5f;
    ndc(0.5f, -0.35f, x, y);
    check(centre && corner && std::fabs(x - 1) < 1e-5f && std::fabs(y + 1) < 1e-5f && std::fabs(r.a - 4) < 1e-5f,
          "multi-view remap: the box's centre lands at the focus view's middle, its corners at its corners");
    // An eye off its axis (a canted headset): the same holds in the eye's own NDC.
    const float canted[4] = {-1.2f, 0.8f, 0.9f, -1.1f};
    const sqvfr::MultiViewRemap c = sqvfr::multi_view_remap(canted, focus);
    const float ex = (2 * 0.25f - (canted[0] + canted[1])) / (canted[1] - canted[0]);
    const float ey = (2 * -0.1f - (canted[3] + canted[2])) / (canted[2] - canted[3]);
    check(std::fabs(c.a * ex + c.b) < 1e-5f && std::fabs(c.c * ey + c.d) < 1e-5f,
          "multi-view remap: an off-axis eye's projection is taken into account");
    const float flat[4] = {0, 0, 0, 0};
    const sqvfr::MultiViewRemap none = sqvfr::multi_view_remap(eye, flat);
    check(none.a == 1 && none.b == 0 && none.c == 1 && none.d == 0, "multi-view remap: a box of no size is no remap");
    check(sizeof(sqvfr::MultiViewRemap) == 16 && sqvfr::kMultiViewRemapSlot == 13 &&
              std::memcmp(&simqvfr::mvs::kMvrTwinGuid, &sqvfr::kMultiViewTwin, sizeof(GUID)) == 0 &&
              std::memcmp(&simqvfr::mvs::kMvrInstancedTwinGuid, &sqvfr::kMultiViewInstancedTwin, sizeof(GUID)) == 0 &&
              std::memcmp(&simqvfr::mvs::kMvrInstancedLayoutGuid, &sqvfr::kMultiViewInstancedLayout, sizeof(GUID)) == 0 &&
              std::memcmp(&simqvfr::mvs::kMvrLayoutKindGuid, &sqvfr::kMultiViewLayoutKind, sizeof(GUID)) == 0,
          "multi-view: the SDK's names are the service's own");
}
void fixation_aim_through_the_tables() {
    std::string why;
    const float aim[2] = {0.125f, -0.25f}, none[2] = {0, 0};
    AimMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "fixation aim: the table is taken");
    if (!a)
        return;
    a->qvfr_set_fixation_aim(aim, true);
    check(mod.calls == 1 && mod.valid && mod.tan[0] == 0.125f && mod.tan[1] == -0.25f,
          "fixation aim: the core's aim reaches the mod, its tangents as given");
    a->qvfr_set_fixation_aim(none, false);
    check(mod.calls == 2 && !mod.valid, "fixation aim: no aim reaches it as not valid");

    // A table from before the entry: never called (the mod reads at the box's centre, as before).
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_set_fixation_aim));
    auto o = PluginAdapter::create(&test_game(), &older, why);
    if (o)
        o->qvfr_set_fixation_aim(aim, true);
    check(o && mod.calls == 2, "fixation aim: an entry beyond the table is never called");

    // A first-party adapter (LMU's, the truck sims', ACC's) built as a mod: through AdapterMod and back.
    AimAdapter game;
    simqvfr::mod_api::AdapterMod gameMod(game);
    const SqvfrMod gt = sqvfr::mod_table(gameMod, "testgame");
    auto ga = PluginAdapter::create(&test_game(), &gt, why);
    if (ga)
        ga->qvfr_set_fixation_aim(aim, true);
    check(ga && game.calls == 1 && game.valid && game.tan[0] == 0.125f && game.tan[1] == -0.25f,
          "fixation aim: a first-party adapter built as a mod gets the aim");
}
// The periphery at the next start (SqvfrMod::qvfr_periphery_next_start, appended 2026-12-08): a mod's answer reaches the
// core and a first-party adapter behind AdapterMod; a table from before the entry, a mod that doesn't answer and every
// built-in game answer no (the menu as before).
class NextStartMod final : public sqvfr::Mod {
public:
    int32_t answer = kDefault;
    int calls = 0;
    int32_t qvfr_periphery_next_start() override {
        ++calls;
        return answer;
    }
};
class NextStartAdapter final : public simqvfr::games::IdentityAdapter {
public:
    NextStartAdapter() : IdentityAdapter(&test_game()) {}
    bool qvfr_periphery_next_start() const override { return true; }
};
void periphery_next_start_through_the_tables() {
    std::string why;
    NextStartMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "periphery next start: the table is taken");
    if (!a)
        return;
    check(!a->qvfr_periphery_next_start() && mod.calls == 1, "periphery next start: a mod that doesn't answer: no");
    mod.answer = 1;
    check(a->qvfr_periphery_next_start(), "periphery next start: the mod's 1 reaches the core");
    mod.answer = 0;
    check(!a->qvfr_periphery_next_start(), "periphery next start: its 0 too");
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_periphery_next_start));
    mod.answer = 1;
    const int before = mod.calls;
    auto o = PluginAdapter::create(&test_game(), &older, why);
    check(o && !o->qvfr_periphery_next_start() && mod.calls == before,
          "periphery next start: an entry beyond the table is never called (no)");
    NextStartAdapter game;
    simqvfr::mod_api::AdapterMod gameMod(game);
    const SqvfrMod gt = sqvfr::mod_table(gameMod, "testgame");
    auto ga = PluginAdapter::create(&test_game(), &gt, why);
    check(ga && ga->qvfr_periphery_next_start(), "periphery next start: a first-party adapter built as a mod");
    simqvfr::games::IdentityAdapter plain(&test_game());
    check(!plain.qvfr_periphery_next_start(), "periphery next start: a built-in game's default is no");
}
void framegen_through_the_tables() {
    using simqvfr::layer::FramegenBlock;
    std::string why;
    FramegenMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "framegen: the table is taken");
    if (!a)
        return;
    const simqvfr::games::FramegenCaps caps = a->framegen_caps();
    check(caps.vectors && caps.depth && caps.focusVectors && !caps.uiMask, "framegen: the mod's caps");
    simqvfr::games::FramegenView v;
    check(a->framegen_view(2, v) && v.motion == reinterpret_cast<ID3D11ShaderResourceView*>(&motionTag) &&
              v.depth == reinterpret_cast<ID3D11ShaderResourceView*>(&depthTag) && v.width == 642 && v.height == 480 &&
              v.viewWidth == 1280 && v.viewHeight == 960 && v.depthTerms[1] == 0.05 && v.fresh && v.headRemoved &&
              v.jitter[0] == 0.25f && v.jitter[1] == -0.25f,
          "framegen: a view's inputs, its SRVs as they are");
    check(!a->framegen_view(7, v) && v.motion == nullptr, "framegen: no view, nothing");
    check(a->qvfr_ui_mask() == reinterpret_cast<ID3D11Texture2D*>(&uiMaskTag), "framegen: the mod's UI mask");
    check(block_with(a->framegen_caps().vectors) == FramegenBlock::None, "framegen: armed for a mod with vectors");

    // A table from before the entries: nothing delivered, the entries never called, frame generation off.
    mod.views = 0;
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, framegen_caps));
    auto o = PluginAdapter::create(&test_game(), &older, why);
    check(o && !o->framegen_caps().vectors && !o->framegen_view(0, v) && o->qvfr_ui_mask() == nullptr && mod.views == 0,
          "framegen: entries beyond the table deliver nothing");
    check(o && block_with(o->framegen_caps().vectors) == FramegenBlock::NoVectors,
          "framegen: an older table leaves frame generation off (NoVectors)");
    // sqvfr::Mod's defaults: nothing either.
    FakeMod plain;
    SqvfrMod p = sqvfr::mod_table(plain, "testgame");
    auto pa = PluginAdapter::create(&test_game(), &p, why);
    check(pa && !pa->framegen_caps().vectors && !pa->framegen_view(0, v) && pa->qvfr_ui_mask() == nullptr &&
              block_with(pa->framegen_caps().vectors) == FramegenBlock::NoVectors,
          "framegen: a mod overriding none delivers nothing");

    // A first-party adapter (LMU's) through AdapterMod: its caps, views and UI mask.
    FramegenAdapter lmu;
    simqvfr::mod_api::AdapterMod lmuMod(lmu);
    const SqvfrMod lt = sqvfr::mod_table(lmuMod, "testgame");
    auto la = PluginAdapter::create(&test_game(), &lt, why);
    check(la && la->framegen_caps().vectors && la->framegen_caps().uiMask && !la->framegen_caps().focusVectors,
          "framegen: a first-party adapter's caps");
    check(la && la->framegen_view(1, v) && v.motion == reinterpret_cast<ID3D11ShaderResourceView*>(&motionTag) &&
              v.width == 320 && v.fresh && v.jitter[1] == 0.5f && !la->framegen_view(0, v),
          "framegen: a first-party adapter's views");
    check(la && la->qvfr_ui_mask() == reinterpret_cast<ID3D11Texture2D*>(&uiMaskTag),
          "framegen: a first-party adapter's UI mask");

    // A D3D12 game's textures (ACE): `api` 1 with the resting states, through a mod's table and a first-party adapter.
    class Framegen12Mod final : public sqvfr::Mod {
    public:
        SqvfrFramegenCaps framegen_caps() override {
            SqvfrFramegenCaps c = sqvfr::sized<SqvfrFramegenCaps>();
            c.vectors = c.depth = 1;
            return c;
        }
        bool framegen_view(int32_t view, SqvfrFramegenView& out) override {
            if (view > 1)
                return false;
            out.api = 1;
            out.motion = &motionTag;
            out.depth = &depthTag;
            out.motionState = 0x40;  // NON_PIXEL_SHADER_RESOURCE
            out.depthState = 0xc0;
            out.width = out.viewWidth = 1297;
            out.fresh = 1;
            return true;
        }
    } mod12;
    const SqvfrMod t12 = sqvfr::mod_table(mod12, "testgame");
    auto a12 = PluginAdapter::create(&test_game(), &t12, why);
    check(a12 && a12->framegen_view(0, v) && v.motion == nullptr && v.depth == nullptr &&
              v.motion12 == reinterpret_cast<ID3D12Resource*>(&motionTag) &&
              v.depth12 == reinterpret_cast<ID3D12Resource*>(&depthTag) && v.motionState == 0x40 &&
              v.depthState == 0xc0 && v.width == 1297,
          "framegen: a D3D12 game's textures and their states, not taken for D3D11 views");
    check(a && a->framegen_view(0, v) && v.motion12 == nullptr && v.motion != nullptr,
          "framegen: a mod that sets no api: D3D11 views as before");
    class Framegen12Adapter final : public simqvfr::games::IdentityAdapter {
    public:
        Framegen12Adapter() : IdentityAdapter(&test_game()) {}
        simqvfr::games::FramegenCaps framegen_caps() const override {
            simqvfr::games::FramegenCaps c;
            c.vectors = c.depth = true;
            return c;
        }
        bool framegen_view(int view, simqvfr::games::FramegenView& out) override {
            if (view != 0)
                return false;
            out.motion12 = reinterpret_cast<ID3D12Resource*>(&motionTag);
            out.depth12 = reinterpret_cast<ID3D12Resource*>(&depthTag);
            out.motionState = out.depthState = 0x40;
            out.reactive12 = reinterpret_cast<ID3D12Resource*>(&uiMaskTag);
            out.reactiveState = 0xc0;
            out.glassOpaque12 = reinterpret_cast<ID3D12Resource*>(&depthTag);
            out.glassComposed12 = reinterpret_cast<ID3D12Resource*>(&motionTag);
            out.glassState = 0x40;
            out.reactiveBits = 0xff;
            out.frameTimeMs = 16.25f;
            out.width = 1297;
            return true;
        }
    } ace;
    simqvfr::mod_api::AdapterMod aceMod(ace);
    const SqvfrMod at = sqvfr::mod_table(aceMod, "testgame");
    auto aa = PluginAdapter::create(&test_game(), &at, why);
    check(aa && aa->framegen_view(0, v) && v.motion12 == reinterpret_cast<ID3D12Resource*>(&motionTag) &&
              v.depth12 == reinterpret_cast<ID3D12Resource*>(&depthTag) && v.motion == nullptr && v.motionState == 0x40,
          "framegen: a first-party D3D12 adapter's textures cross as api 1");
    check(v.reactive12 == reinterpret_cast<ID3D12Resource*>(&uiMaskTag) && v.reactiveState == 0xc0 && v.reactive == nullptr,
          "framegen: a first-party D3D12 adapter's reactive mask crosses with its state");
    check(v.glassOpaque12 == reinterpret_cast<ID3D12Resource*>(&depthTag) &&
              v.glassComposed12 == reinterpret_cast<ID3D12Resource*>(&motionTag) && v.glassState == 0x40 &&
              v.glassOpaque == nullptr && v.glassComposed == nullptr,
          "framegen: a first-party D3D12 adapter's glass inputs cross with their state");
    check(v.reactiveBits == 0xff, "framegen: a first-party adapter's reactive default (ACE's 0xff) crosses");
    check(std::fabs(v.frameTimeMs - 16.25f) < 1e-5f, "framegen: a first-party adapter's frameTimeMs crosses");
    check(a12 && a12->framegen_view(0, v) && v.reactive12 == nullptr && v.reactive == nullptr && v.reactiveBits == 0 &&
              v.frameTimeMs == 0.0f,
          "framegen: a mod that sets no reactive mask or frameTimeMs: defaults (0)");
    check(v.glassOpaque12 == nullptr && v.glassComposed12 == nullptr && v.glassOpaque == nullptr,
          "framegen: a mod that sets no glass inputs: none");
    // A core built before the reactive mask passes a shorter struct: the mod writes nothing past it.
    struct Short {
        SqvfrFramegenView v;
    } shortView{};
    std::memset(&shortView, 0xab, sizeof(shortView));
    shortView.v.size = static_cast<uint32_t>(offsetof(SqvfrFramegenView, reactive));
    const bool answered = at.framegen_view && at.framegen_view(at.self, 0, &shortView.v) != 0;
    const unsigned char* tail = reinterpret_cast<const unsigned char*>(&shortView.v) + offsetof(SqvfrFramegenView, reactive);
    bool untouched = true;
    for (size_t i = 0; i < sizeof(SqvfrFramegenView) - offsetof(SqvfrFramegenView, reactive); ++i)
        untouched = untouched && tail[i] == 0xab;
    check(answered && untouched, "framegen: a core's shorter view struct: the reactive mask not written past its size");
    std::memset(&shortView, 0xab, sizeof(shortView));
    shortView.v.size = static_cast<uint32_t>(offsetof(SqvfrFramegenView, glassOpaque));
    const bool answered2 = at.framegen_view && at.framegen_view(at.self, 0, &shortView.v) != 0;
    const unsigned char* tail2 = reinterpret_cast<const unsigned char*>(&shortView.v) + offsetof(SqvfrFramegenView, glassOpaque);
    bool untouched2 = true;
    for (size_t i = 0; i < sizeof(SqvfrFramegenView) - offsetof(SqvfrFramegenView, glassOpaque); ++i)
        untouched2 = untouched2 && tail2[i] == 0xab;
    check(answered2 && untouched2 && shortView.v.reactiveState == 0xc0,
          "framegen: a core's view struct from before the glass inputs: the reactive mask written, the glass not past it");
    std::memset(&shortView, 0xab, sizeof(shortView));
    shortView.v.size = static_cast<uint32_t>(offsetof(SqvfrFramegenView, frameTimeMs));
    const bool answered3 = at.framegen_view && at.framegen_view(at.self, 0, &shortView.v) != 0;
    const unsigned char* tail3 = reinterpret_cast<const unsigned char*>(&shortView.v) + offsetof(SqvfrFramegenView, frameTimeMs);
    bool untouched3 = true;
    for (size_t i = 0; i < sizeof(SqvfrFramegenView) - offsetof(SqvfrFramegenView, frameTimeMs); ++i)
        untouched3 = untouched3 && tail3[i] == 0xab;
    check(answered3 && untouched3 && shortView.v.reactiveBits == 0xff,
          "framegen: a core's view struct from before frameTimeMs: reactiveBits written, frameTimeMs not written past it");
}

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

// The D3D12 multi-view service (appended 2026-12-20): an older core's table (2.0.4's, ending at texture_widened, or
// one ending at the upscaler service's upscale_stop) doesn't reach the entry, so a mod reading it as far as `size` sees
// "not offered"; the core's own table offers a full table; and nothing of it runs in a process where no mod started it
// (every mod built before it: behaviour as before).
void d3d12_multiview_append() {
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    constexpr std::uint32_t old204 =
        static_cast<std::uint32_t>(offsetof(SqvfrHost, texture_widened) + sizeof(SqvfrHost::texture_widened));
    constexpr std::uint32_t upscaler =
        static_cast<std::uint32_t>(offsetof(SqvfrHost, upscale_stop) + sizeof(SqvfrHost::upscale_stop));
    const std::size_t end = offsetof(SqvfrHost, d3d12_multiview) + sizeof(SqvfrHost::d3d12_multiview);
    check(end > upscaler && upscaler > old204 && end == sizeof(SqvfrHost) &&
              offsetof(SqvfrHost, d3d12_multiview) == upscaler,
          "d3d12_multiview: appended right after the upscaler service's last entry (upscale_stop), the table's new end");
    SqvfrHost older = h;
    older.size = old204;
    SqvfrHost beforeIt = h;
    beforeIt.size = upscaler;
    check(older.size < end && beforeIt.size < end && sqvfr::d3d12_multiview(&beforeIt) == nullptr,
          "d3d12_multiview: a 2.0.4 core's table, and one ending at upscale_stop, don't reach it (a mod then answers "
          "its default: not offered)");
    const SqvfrD3D12MultiView* t = h.d3d12_multiview ? h.d3d12_multiview() : nullptr;
    check(
        t && t->size == sizeof(SqvfrD3D12MultiView) && t->early && t->session && t->frame && t->debug_image && t->count,
        "d3d12_multiview: the core's own table offers every entry");
    check(!simqvfr::mv12::running() && t && t->count(SQVFR_MV12_ROOM_TEXTURES) == 0 &&
              t->count(SQVFR_MV12_ROOTS_APPENDED) == 0 && t->count(999) == 0,
          "d3d12_multiview: off in a process where no mod started it (no hooks, no room, no root signature changed)");
    // What a mod sees (mod.hpp's sqvfr::d3d12_multiview, ACE's path): null from 2.0.4's table, so it keeps its replay.
    check(sqvfr::d3d12_multiview(&older) == nullptr && sqvfr::d3d12_multiview(&h) == t,
          "d3d12_multiview: a mod gets null from a 2.0.4 core (its own path runs), the table from this one");
    // The sized structs cut short, as a mod built before a field sends them: that field's default.
    SqvfrD3D12MultiViewStart start{sizeof(SqvfrD3D12MultiViewStart), 2076, 1667, 1};
    start.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, debugImage));
    const simqvfr::mv12::Options o = simqvfr::mod_api::mv12_start_options(&start);
    check(o.eyeW == 2076 && o.eyeH == 1667 && !o.debugImage,
          "d3d12_multiview: a start cut before debugImage: no debug image");
    // twinsAfterFirstFrame / twinThreads (appended 2026-12-15): cut before them, twins from creation on, 3 threads.
    SqvfrD3D12MultiViewStart later{sizeof(SqvfrD3D12MultiViewStart)};
    later.twinsAfterFirstFrame = 1;
    later.twinThreads = 6;
    const simqvfr::mv12::Options full = simqvfr::mod_api::mv12_start_options(&later);
    later.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, twinsAfterFirstFrame));
    const simqvfr::mv12::Options cut = simqvfr::mod_api::mv12_start_options(&later);
    check(!full.twinsEarly && full.twinThreads == 6 && cut.twinsEarly && cut.twinThreads == 3,
          "d3d12_multiview: a start cut before twinsAfterFirstFrame: twins from creation on, on 3 threads");
    // stages (appended 2026-12-15): a mod built before it asks for no stage (the focus views from stereo passes only, as
    // that core did); bits this core doesn't know are dropped.
    SqvfrD3D12MultiViewStart staged{sizeof(SqvfrD3D12MultiViewStart)};
    staged.stages = SQVFR_MV12_STAGE_POST | 64u;
    const simqvfr::mv12::Options withStages = simqvfr::mod_api::mv12_start_options(&staged);
    staged.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, stages));
    const simqvfr::mv12::Options beforeStages = simqvfr::mod_api::mv12_start_options(&staged);
    check(withStages.stages == SQVFR_MV12_STAGE_POST && beforeStages.stages == 0 &&
              offsetof(SqvfrD3D12MultiViewStart, stages) ==
                  offsetof(SqvfrD3D12MultiViewStart, twinThreads) + sizeof(staged.twinThreads),
          "d3d12_multiview: stages appended after twinThreads; a start cut before it asks for none (F1a's behaviour)");
    SqvfrD3D12MultiViewFrame frame{sizeof(SqvfrD3D12MultiViewFrame), 0.23, 0.2, {{0.1f, 0}, {-0.1f, 0}}, 2.75, 2.5};
    frame.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewFrame, scale));
    simqvfr::mv12::Geometry g;
    double scale = 0, scaleY = -1;
    bool offAxis = true;
    const bool read = simqvfr::mod_api::mv12_frame_args(&frame, g, scale, scaleY, offAxis);
    check(read && g.box == 0.23 && g.boxY == 0.2 && g.centre[0][0] == 0.1f && scale == 1.0 && scaleY == 0.0,
          "d3d12_multiview: a frame cut before scale: density 1, the box and centres as sent");
    frame.size = sizeof(frame);
    frame.scale = std::nan("");
    simqvfr::mod_api::mv12_frame_args(&frame, g, scale, scaleY, offAxis);
    check(scale == 1.0 && scaleY == 2.5, "d3d12_multiview: a NaN density read as 1");
    // centreOffAxis (appended 2026-12-15): a frame cut before it keeps its centres in the eye's NDC, as before.
    frame.scale = 2.75;
    frame.centreOffAxis = 1;
    frame.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewFrame, centreOffAxis));
    offAxis = true;
    simqvfr::mod_api::mv12_frame_args(&frame, g, scale, scaleY, offAxis);
    const bool olderNdc = !offAxis && g.centre[0][0] == 0.1f;
    frame.size = sizeof(frame);
    simqvfr::mod_api::mv12_frame_args(&frame, g, scale, scaleY, offAxis);
    check(olderNdc && offAxis, "d3d12_multiview: a frame cut before centreOffAxis: NDC centres; with it: off axis");
    // debug_frame (appended 2026-12-15): a table as an earlier core of this branch built it ends before it.
    const std::size_t beforeDebugFrame = offsetof(SqvfrD3D12MultiView, debug_frame);
    check(t && t->debug_frame && offsetof(SqvfrD3D12MultiView, count) + sizeof(t->count) == beforeDebugFrame,
          "d3d12_multiview: debug_frame appended after count");
    check(t && t->debug_serial &&
              offsetof(SqvfrD3D12MultiView, debug_serial) == beforeDebugFrame + sizeof(t->debug_frame) &&
              offsetof(SqvfrD3D12MultiView, debug_serial) + sizeof(t->debug_serial) <= sizeof(SqvfrD3D12MultiView) &&
              t->debug_serial() == 0,
          "d3d12_multiview: debug_serial appended after debug_frame (entries appended after it since); 0 before any image");
    // SqvfrFocusImage::serial (appended 2026-12-15): an image from a mod built before it reads 0 (always composed).
    SqvfrFocusImage oldImage = sqvfr::sized<SqvfrFocusImage>();
    oldImage.serial = 77;
    SqvfrFocusImage cutImage = sqvfr::sized<SqvfrFocusImage>();
    cutImage.size = static_cast<uint32_t>(offsetof(SqvfrFocusImage, serial));
    sqvfr::write_sized(&cutImage, oldImage);
    check(cutImage.serial == 0 && simqvfr::mod_api::from_c(oldImage).serial == 77,
          "focus image: a mod's struct cut before serial leaves it 0 (no stale check); a new one carries it");
    {  // SqvfrFocusImage::drawnBox/drawnBoxY (appended 2026-12-22): a mod's struct cut before them is never read past
        // its size (the image as it is, no crop); a new one carries them; a new mod writing into an older core's struct
        // stops at that core's size. Control: the fields read whatever the size says.
        SqvfrFocusImage olderMod = sqvfr::sized<SqvfrFocusImage>();
        olderMod.drawnBox = olderMod.drawnBoxY = 0.45;  // (bytes past an older mod's struct, never its own)
        olderMod.size = static_cast<uint32_t>(offsetof(SqvfrFocusImage, drawnBox));
        SqvfrFocusImage newer = sqvfr::sized<SqvfrFocusImage>();
        newer.box = 0.25, newer.drawnBox = newer.drawnBoxY = 0.45;
        SqvfrFocusImage olderCore = sqvfr::sized<SqvfrFocusImage>();
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrFocusImage, drawnBox));
        olderCore.drawnBox = olderCore.drawnBoxY = -7.0;  // (past an older core's struct: not to be touched)
        sqvfr::write_sized(&olderCore, newer);
        const simqvfr::FocusImage fromOlder = simqvfr::mod_api::from_c(olderMod),
                                  fromNewer = simqvfr::mod_api::from_c(newer);
        const bool appended =
            offsetof(SqvfrFocusImage, drawnBox) == offsetof(SqvfrFocusImage, serial) + sizeof(uint64_t) &&
            offsetof(SqvfrFocusImage, drawnBoxY) + sizeof(double) == sizeof(SqvfrFocusImage);
        const bool ok = appended && fromOlder.drawnBox == 0 && fromOlder.drawnBoxY == 0 && fromNewer.drawnBox == 0.45 &&
                        fromNewer.drawnBoxY == 0.45 && olderCore.drawnBox == -7.0 && olderCore.box == 0.25;
        std::printf(
            "mod_api gate focus-image drawn box: appended=%d; an older mod's cut struct read %.2f x %.2f; a new one "
            "%.2f x %.2f; written into an older core's struct: past it untouched=%d, box %.2f -> %s\n",
            appended ? 1 : 0, fromOlder.drawnBox, fromOlder.drawnBoxY, fromNewer.drawnBox, fromNewer.drawnBoxY,
            olderCore.drawnBox == -7.0 ? 1 : 0, olderCore.box, ok ? "PASS" : "CHECK");
        std::printf("mod_api gate focus-image drawn box control: read past the size: %.2f -> %s\n", olderMod.drawnBox,
                    olderMod.drawnBox != 0 ? "FAIL as it must" : "CHECK");
        check(
            ok && olderMod.drawnBox != 0,
            "focus image: drawnBox appended; never read past an older mod's size; never written past an older core's");
    }
    SqvfrD3D12MultiViewFrame none{sizeof(none)};
    check(t && t->debug_frame(&none) == 0, "d3d12_multiview: debug_frame answers 0 before any image");
    // Stage DLSS (appended 2026-12-15): focusShift after centreOffAxis (a frame cut before it: no shift); focus_source
    // and focus_hand_back after debug_serial, the table's new end; refused while no mod started the service.
    SqvfrD3D12MultiViewFrame shifted{sizeof(SqvfrD3D12MultiViewFrame), 0.23, 0.2, {}, 2.0, 0.0, 1};
    shifted.focusShift[1][0] = 0.25f;
    shifted.focusShift[1][1] = std::nanf("");
    simqvfr::mod_api::mv12_frame_args(&shifted, g, scale, scaleY, offAxis);
    const bool withShift = g.shift[1][0] == 0.25f && g.shift[1][1] == 0.0f;
    shifted.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewFrame, focusShift));
    simqvfr::mod_api::mv12_frame_args(&shifted, g, scale, scaleY, offAxis);
    check(withShift && g.shift[1][0] == 0.0f &&
              offsetof(SqvfrD3D12MultiViewFrame, focusShift) ==
                  offsetof(SqvfrD3D12MultiViewFrame, centreOffAxis) + sizeof(shifted.centreOffAxis),
          "d3d12_multiview: focusShift appended (a NaN read as 0); a frame cut before it shifts nothing");
    // Focus quality (appended 2026-12-22): renderScale after focusShift (a frame cut before it, a mod built before
    // it: 1, DLAA; 0 or NaN: 1; clamped to 0.5..1); SqvfrFocusUpscale's outWidth/outHeight after exposureWanted; the
    // drawn size's rounding. Control: the cut frame read past its size (as a core ignoring `size` would).
    {
        SqvfrD3D12MultiViewFrame q{sizeof(SqvfrD3D12MultiViewFrame), 0.23, 0.2, {}, 2.0, 0.0, 1};
        q.renderScale = 0.67f;
        simqvfr::mod_api::mv12_frame_args(&q, g, scale, scaleY, offAxis);
        const float asked = g.renderScale;
        q.renderScale = std::nanf("");
        simqvfr::mod_api::mv12_frame_args(&q, g, scale, scaleY, offAxis);
        const float nanRead = g.renderScale;
        q.renderScale = 0.3f;
        simqvfr::mod_api::mv12_frame_args(&q, g, scale, scaleY, offAxis);
        const float low = g.renderScale;
        q.renderScale = 0.5f;  // (left in the memory past the cut: a mod built before it never wrote it)
        q.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewFrame, renderScale));
        simqvfr::mod_api::mv12_frame_args(&q, g, scale, scaleY, offAxis);
        const float cutBefore = g.renderScale;
        // (the control: the same reader run on the cut frame as if its size were whole, as a core ignoring `size`)
        SqvfrD3D12MultiViewFrame naive = q;
        naive.size = sizeof(naive);
        simqvfr::mod_api::mv12_frame_args(&naive, g, scale, scaleY, offAxis);
        const float naiveRead = g.renderScale;
        uint32_t w67 = 0, h67 = 0, w58 = 0, h58 = 0, w50 = 0, h50 = 0, w100 = 0, h100 = 0, wMin = 0, hMin = 0;
        simqvfr::mv12::focus_drawn_size(3282, 2634, 0.67f, w67, h67);
        simqvfr::mv12::focus_drawn_size(3282, 2634, 0.58f, w58, h58);
        simqvfr::mv12::focus_drawn_size(3282, 2634, 0.5f, w50, h50);
        simqvfr::mv12::focus_drawn_size(3282, 2634, 1.0f, w100, h100);
        simqvfr::mv12::focus_drawn_size(20, 18, 0.5f, wMin, hMin);
        const bool layout =
            offsetof(SqvfrD3D12MultiViewFrame, renderScale) ==
                offsetof(SqvfrD3D12MultiViewFrame, focusShift) + sizeof(q.focusShift) &&
            offsetof(SqvfrFocusUpscale, outWidth) == offsetof(SqvfrFocusUpscale, exposureWanted) + sizeof(int32_t) &&
            offsetof(SqvfrFocusUpscale, outHeight) == offsetof(SqvfrFocusUpscale, outWidth) + 4 &&
            int{SQVFR_MV12_FOCUS_UPSCALED} == int{SQVFR_MV12_FOCUS_TEXTURES_FAILED} + 1;
        const bool sizesOk = w67 == 2198 && h67 == 1764 && w58 == 1904 && h58 == 1528 && w50 == 1640 && h50 == 1316 &&
                             w100 == 3282 && h100 == 2634 && wMin == 16 && hMin == 16;
        const bool ok = asked == 0.67f && nanRead == 1.0f && low == 0.5f && cutBefore == 1.0f && layout && sizesOk;
        std::printf(
            "mod_api gate focus quality: renderScale read=%.2f nan=%.2f 0.3->%.2f cut_before=%.2f layout=%d drawn of "
            "3282x2634: 67%% %ux%u, 58%% %ux%u, 50%% %ux%u, 100%% %ux%u; 20x18 at 50%% %ux%u -> %s\n",
            asked, nanRead, low, cutBefore, layout ? 1 : 0, w67, h67, w58, h58, w50, h50, w100, h100, wMin, hMin,
            ok ? "PASS" : "CHECK (see the numbers)");
        std::printf(
            "mod_api gate focus quality control: the reader run past the cut frame's size, renderScale=%.2f -> %s\n",
            naiveRead, naiveRead != 1.0f ? "FAIL as it must" : "CHECK (it read 1)");
        // ACE's mod reading a core's SqvfrFocusUpscale cut before outWidth (a core before focus quality): DLAA, the
        // input's size. Control: the same struct read whole (the memory past the cut holds a larger size).
        SqvfrFocusUpscale up = sqvfr::sized<SqvfrFocusUpscale>();
        up.width = 1640, up.height = 1316, up.outWidth = 3282, up.outHeight = 2634;
        const size_t outEnd = offsetof(SqvfrFocusUpscale, outHeight) + sizeof(up.outHeight);
        unsigned ow = 0, oh = 0, fow = 0, foh = 0, cow = 0, coh = 0;
        ace::upscale_out_size(up, outEnd, fow, foh);
        up.size = static_cast<uint32_t>(offsetof(SqvfrFocusUpscale, outWidth));
        ace::upscale_out_size(up, outEnd, ow, oh);
        SqvfrFocusUpscale whole = up;
        whole.size = sizeof(whole);
        ace::upscale_out_size(whole, outEnd, cow, coh);
        const bool upOk = ow == 1640 && oh == 1316 && fow == 3282 && foh == 2634;
        std::printf(
            "mod_api gate focus quality ace input: a core's struct cut before outWidth: output %ux%u (DLAA at "
            "1640x1316); whole: %ux%u -> %s\n",
            ow, oh, fow, foh, upOk ? "PASS" : "CHECK");
        std::printf("mod_api gate focus quality ace input control: the cut struct read whole: %ux%u -> %s\n", cow, coh,
                    cow != 1640 ? "FAIL as it must" : "CHECK (DLAA without the size check)");
        check(upOk && cow != 1640, "ACE's mod: a core before outWidth asks DLAA (the input's size)");
        check(ok && naiveRead != 1.0f,
              "d3d12_multiview: renderScale appended after focusShift (a frame cut before it: DLAA), SqvfrFocusUpscale "
              "outWidth/outHeight after exposureWanted, SQVFR_MV12_FOCUS_UPSCALED 58; drawn sizes even, at least 16");
    }
    SqvfrD3D12MultiViewSource source{sizeof(source)};
    check(t && t->focus_source && t->focus_hand_back &&
              offsetof(SqvfrD3D12MultiView, focus_source) ==
                  offsetof(SqvfrD3D12MultiView, debug_serial) + sizeof(t->debug_serial) &&
              t->focus_source(nullptr, nullptr, &source) == 0 &&
              t->focus_hand_back(nullptr, nullptr, 0, nullptr, 0) == 0,
          "d3d12_multiview: focus_source / focus_hand_back appended after debug_serial; refused with nothing started");
    // focus_copy (appended 2026-12-15) after focus_hand_back, the table's new end; SqvfrD3D12MultiViewSource::stateFrom
    // after format: a source cut before it (a mod built before it) reads "not known", and focus_copy copies nothing
    // (never an assumed state). Refused with nothing started.
    SqvfrD3D12MultiViewSource oldSource{sizeof(oldSource)};
    oldSource.stateFrom = 1;
    oldSource.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewSource, stateFrom));
    const SqvfrD3D12MultiViewSource readOldSource = sqvfr::read_sized(&oldSource);
    check(t && t->focus_copy &&
              offsetof(SqvfrD3D12MultiView, focus_copy) ==
                  offsetof(SqvfrD3D12MultiView, focus_hand_back) + sizeof(t->focus_hand_back) &&
              offsetof(SqvfrD3D12MultiView, focus_copy) + sizeof(t->focus_copy) ==
                  offsetof(SqvfrD3D12MultiView, focus_aa) &&
              offsetof(SqvfrD3D12MultiViewSource, stateFrom) ==
                  offsetof(SqvfrD3D12MultiViewSource, format) + sizeof(oldSource.format) &&
              readOldSource.stateFrom == 0 && t->focus_copy(nullptr, &oldSource, 0, nullptr, 0) == 0 &&
              t->focus_copy(nullptr, nullptr, 0, nullptr, 0) == 0,
          "d3d12_multiview: focus_copy appended after focus_hand_back; a source cut before stateFrom reads it not "
          "known; refused with nothing started");
    // A table as this branch's core built it before focus_copy (cut at focus_hand_back): a mod's reach test says no.
    SqvfrD3D12MultiView cutTable = *t;
    cutTable.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_copy));
    const auto* cutAt = &cutTable;
    check(offsetof(SqvfrD3D12MultiView, focus_copy) + sizeof(cutAt->focus_copy) > cutAt->size,
          "d3d12_multiview: a core's table cut before focus_copy doesn't reach it (ACE then runs no focus DLSS)");
    // focus_aa (appended 2026-12-17) after focus_copy, the table's new end: a core's table before it (cut at
    // focus_aa, as every core up to 2026-12-16 built it) doesn't reach it, so a mod keeps the game's own focus output;
    // refused with nothing started; SqvfrFocusAaInputs read as far as its size (a mod's struct cut before `flags`:
    // no flags, the defaults after it).
    SqvfrD3D12MultiView beforeAa = *t;
    beforeAa.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_aa));
    const auto* oldCore = &beforeAa;
    SqvfrFocusAaInputs aaIn{sizeof(SqvfrFocusAaInputs)};
    aaIn.eye = 1;
    aaIn.jitter[0] = 0.25f;
    aaIn.motionScale[1] = std::nanf("");
    aaIn.flags = SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_RESET | 64;
    aaIn.frameMs = 11.0f;
    aaIn.fovY = -1.0f;
    const simqvfr::mv12::FocusAaInputs fullAa = simqvfr::mod_api::mv12_focus_aa_args(&aaIn);
    SqvfrFocusAaInputs cutAa = aaIn;
    cutAa.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, flags));
    const simqvfr::mv12::FocusAaInputs readCut = simqvfr::mod_api::mv12_focus_aa_args(&cutAa);
    check(t->focus_aa &&
              offsetof(SqvfrD3D12MultiView, focus_aa) + sizeof(t->focus_aa) ==
                  offsetof(SqvfrD3D12MultiView, set_focus_upscaler) &&
              offsetof(SqvfrD3D12MultiView, focus_aa) + sizeof(oldCore->focus_aa) > oldCore->size &&
              t->focus_aa(&aaIn) == 0 && t->focus_aa(nullptr) == 0,
          "d3d12_multiview: focus_aa appended after focus_copy (the table's end); a core's table before it doesn't "
          "reach it; refused with nothing started");
    check(fullAa.eye == 1 && fullAa.jitter[0] == 0.25f && fullAa.motionScale[1] == 0.0f &&
              fullAa.flags == (SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_RESET) && fullAa.frameMs == 11.0f &&
              fullAa.fovY == 0.0f && readCut.eye == 1 && readCut.jitter[0] == 0.25f && readCut.flags == 0 &&
              readCut.frameMs == 0.0f,
          "focus aa inputs: read as far as their size (cut before flags: no flags, the defaults after); a NaN or "
          "negative value its default; flags the core doesn't know dropped");
    {  // exposure (appended 2026-12-17): a mod's struct ending before it (every mod built before) gives none
        SqvfrFocusAaInputs withExposure = aaIn;
        withExposure.exposure = reinterpret_cast<void*>(0x70);
        SqvfrFocusAaInputs olderMod = withExposure;
        olderMod.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, exposure));
        const auto fullExp = simqvfr::mod_api::mv12_focus_aa_args(&withExposure);
        const auto cutExp = simqvfr::mod_api::mv12_focus_aa_args(&olderMod);
        check(fullExp.exposure == reinterpret_cast<ID3D12Resource*>(0x70) && cutExp.exposure == nullptr &&
                  cutExp.eye == 1 && cutExp.flags == fullExp.flags,
              "focus aa inputs: exposure appended at the end; an olderMod mod's struct (cutExp before it) gives none, "
              "the "
              "rest as before");
    }
    // SqvfrD3D12MultiViewStart::focusAa (appended 2026-12-17) after stages: a start cut before it (every mod built
    // before it) asks for no automatic focus AA; with it, only the flags the core knows.
    SqvfrD3D12MultiViewStart aaStart{sizeof(SqvfrD3D12MultiViewStart)};
    aaStart.focusAa = SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_HDR | 256;
    const simqvfr::mv12::Options withAa = simqvfr::mod_api::mv12_start_options(&aaStart);
    aaStart.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusAa));
    const simqvfr::mv12::Options startBeforeAa = simqvfr::mod_api::mv12_start_options(&aaStart);
    check(withAa.focusAaFlags == (SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_HDR) && startBeforeAa.focusAaFlags == 0 &&
              offsetof(SqvfrD3D12MultiViewStart, focusAa) ==
                  offsetof(SqvfrD3D12MultiViewStart, stages) + sizeof(aaStart.stages),
          "d3d12_multiview: focusAa appended after stages; a start cut before it asks for no automatic focus AA");
    // focusAaMotionScale (appended 2026-12-17) after focusAa: a start cut before it reads 1, 1; NaN or 0 reads 1.
    SqvfrD3D12MultiViewStart scaled{sizeof(SqvfrD3D12MultiViewStart)};
    scaled.focusAaMotionScale[0] = 0.5f;
    scaled.focusAaMotionScale[1] = std::nanf("");
    const simqvfr::mv12::Options withScale = simqvfr::mod_api::mv12_start_options(&scaled);
    scaled.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusAaMotionScale));
    const simqvfr::mv12::Options noScale = simqvfr::mod_api::mv12_start_options(&scaled);
    check(withScale.focusAaMotionScale[0] == 0.5f && withScale.focusAaMotionScale[1] == 1.0f &&
              noScale.focusAaMotionScale[0] == 1.0f && noScale.focusAaMotionScale[1] == 1.0f &&
              offsetof(SqvfrD3D12MultiViewStart, focusAaMotionScale) ==
                  offsetof(SqvfrD3D12MultiViewStart, focusAa) + sizeof(scaled.focusAa),
          "d3d12_multiview: focusAaMotionScale appended after focusAa; cut before it, NaN or 0: 1");
    // screenMasks (appended 2026-12-17) after focusAaMotionScale: a start cut before it (every mod built before it)
    // asks for none, whatever the player's key says: the focus views read the eye masks, as that core did.
    SqvfrD3D12MultiViewStart masked{sizeof(SqvfrD3D12MultiViewStart)};
    masked.screenMasks = 1;
    masked.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, screenMasks));
    const simqvfr::mv12::Options beforeMasks = simqvfr::mod_api::mv12_start_options(&masked);
    SqvfrD3D12MultiViewStart unmasked{sizeof(SqvfrD3D12MultiViewStart)};
    const simqvfr::mv12::Options notAsked = simqvfr::mod_api::mv12_start_options(&unmasked);
    check(!beforeMasks.screenMasks && !notAsked.screenMasks &&
              offsetof(SqvfrD3D12MultiViewStart, screenMasks) ==
                  offsetof(SqvfrD3D12MultiViewStart, focusAaMotionScale) + sizeof(masked.focusAaMotionScale),
          "d3d12_multiview: screenMasks appended after focusAaMotionScale; cut before it, or 0: no screen masks");
    // peripheryMip (appended 2026-12-18) after screenMasks: a start cut before it (every mod built before it) asks for
    // none: the twins sample as the game's shaders and split lists draw the eyes by the game's pipelines, as that core
    // did. Control: the same start at full size asks for it.
    SqvfrD3D12MultiViewStart mipped{sizeof(SqvfrD3D12MultiViewStart)};
    mipped.peripheryMip = 1;
    const simqvfr::mv12::Options withMip = simqvfr::mod_api::mv12_start_options(&mipped);
    mipped.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, peripheryMip));
    const simqvfr::mv12::Options beforeMip = simqvfr::mod_api::mv12_start_options(&mipped);
    SqvfrD3D12MultiViewStart unmipped{sizeof(SqvfrD3D12MultiViewStart)};
    const simqvfr::mv12::Options mipNotAsked = simqvfr::mod_api::mv12_start_options(&unmipped);
    std::printf("mod_api gate periphery-mip: full=%d cut=%d unasked=%d offset=%zu -> %s\n",
                withMip.peripheryMip ? 1 : 0, beforeMip.peripheryMip ? 1 : 0, mipNotAsked.peripheryMip ? 1 : 0,
                offsetof(SqvfrD3D12MultiViewStart, peripheryMip),
                withMip.peripheryMip && !beforeMip.peripheryMip && !mipNotAsked.peripheryMip ? "PASS" : "CHECK");
    check(withMip.peripheryMip && !beforeMip.peripheryMip && !mipNotAsked.peripheryMip &&
              offsetof(SqvfrD3D12MultiViewStart, peripheryMip) ==
                  offsetof(SqvfrD3D12MultiViewStart, screenMasks) + sizeof(mipped.screenMasks),
          "d3d12_multiview: peripheryMip appended after screenMasks; cut before it, or 0: no per-view mip bias");
    // widenQuarterStereo (appended 2026-12-19) after peripheryMip: a start cut before it (every mod built before it)
    // asks for none: a quarter-width stereo pair is taken as it is, as that core did. Control: the full start asks.
    SqvfrD3D12MultiViewStart widened{sizeof(SqvfrD3D12MultiViewStart)};
    widened.widenQuarterStereo = 1;
    const simqvfr::mv12::Options withWiden = simqvfr::mod_api::mv12_start_options(&widened);
    widened.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, widenQuarterStereo));
    const simqvfr::mv12::Options beforeWiden = simqvfr::mod_api::mv12_start_options(&widened);
    SqvfrD3D12MultiViewStart unwidened{sizeof(SqvfrD3D12MultiViewStart)};
    const simqvfr::mv12::Options widenNotAsked = simqvfr::mod_api::mv12_start_options(&unwidened);
    const bool widenOk = withWiden.widenQuarterStereo && !beforeWiden.widenQuarterStereo &&
                         !widenNotAsked.widenQuarterStereo &&
                         offsetof(SqvfrD3D12MultiViewStart, widenQuarterStereo) ==
                             offsetof(SqvfrD3D12MultiViewStart, peripheryMip) + sizeof(widened.peripheryMip);
    std::printf("mod_api gate widen-quarter-stereo: full=%d cut=%d unasked=%d offset=%zu -> %s\n",
                withWiden.widenQuarterStereo ? 1 : 0, beforeWiden.widenQuarterStereo ? 1 : 0,
                widenNotAsked.widenQuarterStereo ? 1 : 0, offsetof(SqvfrD3D12MultiViewStart, widenQuarterStereo),
                widenOk ? "PASS" : "CHECK");
    check(widenOk,
          "d3d12_multiview: widenQuarterStereo appended after peripheryMip; cut before it, or 0: pairs taken as they "
          "are");
    {  // Frame generation's inputs from the service (appended 2026-12-20): SqvfrD3D12MultiViewStart::framegen after
        // widenQuarterStereo, SqvfrFocusAaInputs' reactive, reactiveBits and inputBase after exposure, the table's
        // framegen_view and framegen_caps after focus_aa_after_upscaler. A mod built before them (each cut at its old
        // size) asks for nothing and gets the defaults; a core built before them doesn't reach the entries (ACE then
        // keeps its replay for frame generation).
        SqvfrD3D12MultiViewStart fgStart{sizeof(SqvfrD3D12MultiViewStart)};
        fgStart.framegen = 1;
        const simqvfr::mv12::Options fgFull = simqvfr::mod_api::mv12_start_options(&fgStart);
        fgStart.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, framegen));
        const simqvfr::mv12::Options fgCut = simqvfr::mod_api::mv12_start_options(&fgStart);
        SqvfrFocusAaInputs fgIn{sizeof(SqvfrFocusAaInputs)};
        fgIn.eye = 1;
        fgIn.exposure = reinterpret_cast<void*>(0x70);
        fgIn.reactive = reinterpret_cast<void*>(0x80);
        fgIn.reactiveBits = 0xff;
        fgIn.inputBase[1][0] = 2076;
        fgIn.inputSize[0] = 1800, fgIn.inputSize[1] = 1500;
        const simqvfr::mv12::FocusAaInputs inFull = simqvfr::mod_api::mv12_focus_aa_args(&fgIn);
        SqvfrFocusAaInputs fgNoSize = fgIn;
        fgNoSize.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, inputSize));
        const simqvfr::mv12::FocusAaInputs inNoSize = simqvfr::mod_api::mv12_focus_aa_args(&fgNoSize);
        SqvfrFocusAaInputs fgOld = fgIn;
        fgOld.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, reactive));
        const simqvfr::mv12::FocusAaInputs inOld = simqvfr::mod_api::mv12_focus_aa_args(&fgOld);
        SqvfrFocusAaInputs fgNoBase = fgIn;
        fgNoBase.size = static_cast<uint32_t>(offsetof(SqvfrFocusAaInputs, inputBase));
        const simqvfr::mv12::FocusAaInputs inNoBase = simqvfr::mod_api::mv12_focus_aa_args(&fgNoBase);
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, framegen_view));
        const auto* preFg = &olderCore;
        SqvfrFramegenView noView{sizeof(SqvfrFramegenView)};
        SqvfrFramegenCaps noCaps{sizeof(SqvfrFramegenCaps)};
        noCaps.vectors = noCaps.depth = noCaps.focusVectors = 7;
        const bool tableOk =
            t->framegen_view && t->framegen_caps &&
            offsetof(SqvfrD3D12MultiView, framegen_view) ==
                offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler) + sizeof(t->focus_aa_after_upscaler) &&
            offsetof(SqvfrD3D12MultiView, framegen_caps) + sizeof(t->framegen_caps) ==
                offsetof(SqvfrD3D12MultiView, set_eye_region) &&
            t->framegen_view(0, &noView) == 0 && t->framegen_view(2, nullptr) == 0;
        t->framegen_caps(&noCaps);
        const bool startOk =
            fgFull.framegen && !fgCut.framegen &&
            offsetof(SqvfrD3D12MultiViewStart, framegen) ==
                offsetof(SqvfrD3D12MultiViewStart, widenQuarterStereo) + sizeof(fgStart.widenQuarterStereo);
        const bool inputsOk =
            inFull.reactive == reinterpret_cast<ID3D12Resource*>(0x80) && inFull.reactiveBits == 0xff &&
            inFull.basesGiven && inFull.inputBase[1][0] == 2076 && inOld.reactive == nullptr &&
            inOld.reactiveBits == 0 && !inOld.basesGiven && inOld.exposure == reinterpret_cast<ID3D12Resource*>(0x70) &&
            inOld.eye == 1 && inNoBase.reactive == reinterpret_cast<ID3D12Resource*>(0x80) && !inNoBase.basesGiven &&
            inFull.sizeGiven && inFull.inputSize[0] == 1800 && inFull.inputSize[1] == 1500 && !inNoSize.sizeGiven &&
            inNoSize.basesGiven && !inOld.sizeGiven &&
            offsetof(SqvfrFocusAaInputs, inputSize) ==
                offsetof(SqvfrFocusAaInputs, inputBase) + sizeof(fgIn.inputBase) &&
            offsetof(SqvfrFocusAaInputs, reactive) == offsetof(SqvfrFocusAaInputs, exposure) + sizeof(fgIn.exposure);
        const bool capsOk = noCaps.vectors == 0 && noCaps.depth == 0 && noCaps.focusVectors == 0;
        const bool olderOk = offsetof(SqvfrD3D12MultiView, framegen_view) + sizeof(preFg->framegen_view) > preFg->size;
        const bool pass = tableOk && startOk && inputsOk && capsOk && olderOk;
        std::printf(
            "ace gate p1-abi: start full=%d cut=%d; inputs full reactive=%d bits=0x%x bases=%d, old reactive=%d "
            "bases=%d; table entries=%d caps(nothing started)=%d/%d/%d; older core reaches=%d -> %s\n",
            fgFull.framegen ? 1 : 0, fgCut.framegen ? 1 : 0, inFull.reactive ? 1 : 0,
            static_cast<unsigned>(inFull.reactiveBits), inFull.basesGiven ? 1 : 0, inOld.reactive ? 1 : 0,
            inOld.basesGiven ? 1 : 0, tableOk ? 1 : 0, noCaps.vectors, noCaps.depth, noCaps.focusVectors,
            olderOk ? 0 : 1, pass ? "PASS" : "CHECK (an append moved, or an old size reads a new field)");
        check(pass,
              "d3d12_multiview: framegen appended after widenQuarterStereo, reactive / reactiveBits / inputBase after "
              "exposure, framegen_view / framegen_caps after focus_aa_after_upscaler; old sizes: none asked, no mask, "
              "the default bases; an older core's table doesn't reach them; nothing started: no view, no caps");
        // Control: a mod's own ABI reach test against the older core says no (ACE then keeps the replay for frame
        // generation, as before this core).
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, framegen_view) + sizeof(preFg->framegen_view) <= preFg->size;
        std::printf("ace gate p1-abi control: an older core's table reaches framegen_view=%d -> %s\n",
                    olderReaches ? 1 : 0, olderReaches ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
        check(!olderReaches, "d3d12_multiview: a table cut before framegen_view doesn't offer it");
        // A mod built before it (its own caps say no vectors) with the provider asked but no session: no vectors, as
        // before (the service's answer only once its copies run).
        simqvfr::mv12::set_framegen_for_tests(true);
        const bool offStill = !simqvfr::mv12::framegen_on() && !simqvfr::mv12::framegen_caps().vectors;
        simqvfr::mv12::FramegenView fv;
        const bool noneHanded = !simqvfr::mv12::framegen_view(0, fv) && fv.motion == nullptr;
        simqvfr::mv12::set_framegen_for_tests(false);
        check(offStill && noneHanded,
              "framegen provider: asked but no session: no vectors, nothing handed (a mod without vectors keeps "
              "frame generation off as before)");
    }
    {  // focusTextures (appended 2026-12-21) after framegen: with the player's key on, a start cut before it (every mod
        // built before it) and a new one that leaves it 0 get no focus textures (the key ignored, said); one that sets
        // it gets them; the key off, none.
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"sim-qvfr-ft-optin-test";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::wstring keyOn = (dir / L"on.ini").wstring(), keyOff = (dir / L"off.ini").wstring();
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_focus_textures", L"1", keyOn.c_str());
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_focus_textures", L"0", keyOff.c_str());
        SqvfrD3D12MultiViewStart ft{sizeof(SqvfrD3D12MultiViewStart)};
        ft.focusTextures = 1;
        const bool optedOn = simqvfr::mod_api::mv12_start_options(&ft, keyOn.c_str()).focusTextures;
        const bool optedOff = simqvfr::mod_api::mv12_start_options(&ft, keyOff.c_str()).focusTextures;
        SqvfrD3D12MultiViewStart ftZero{sizeof(SqvfrD3D12MultiViewStart)};
        const bool zeroOn = simqvfr::mod_api::mv12_start_options(&ftZero, keyOn.c_str()).focusTextures;
        SqvfrD3D12MultiViewStart ftOld = ft;  // (an older mod: cut where the opt-in starts, its byte past the size)
        ftOld.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusTextures));
        const bool oldOn = simqvfr::mod_api::mv12_start_options(&ftOld, keyOn.c_str()).focusTextures;
        const bool appended = offsetof(SqvfrD3D12MultiViewStart, focusTextures) ==
                                  offsetof(SqvfrD3D12MultiViewStart, framegen) + sizeof(ft.framegen) &&
                              offsetof(SqvfrD3D12MultiViewStart, focusTextures) + sizeof(ft.focusTextures) ==
                                  offsetof(SqvfrD3D12MultiViewStart, liveEyes);
        const bool ok = optedOn && !optedOff && !zeroOn && !oldOn && appended;
        std::printf(
            "mod_api gate focus-textures opt-in: key on: opted=%d zero=%d older(cut)=%d; key off: opted=%d; "
            "appended=%d -> %s\n",
            optedOn ? 1 : 0, zeroOn ? 1 : 0, oldOn ? 1 : 0, optedOff ? 1 : 0, appended ? 1 : 0,
            ok ? "PASS" : "CHECK (an older or unopted mod got them, or the field moved)");
        check(ok,
              "d3d12_multiview: focusTextures appended after framegen; with the key on only a mod that set it gets "
              "focus textures (an older mod, cut at its size, and a 0 get slice 1 as before)");
        // Control: the older start's bytes read whole (its size ignored): the byte past it would opt in.
        SqvfrD3D12MultiViewStart ftWhole = ftOld;
        ftWhole.size = sizeof(SqvfrD3D12MultiViewStart);
        const bool wholeOn = simqvfr::mod_api::mv12_start_options(&ftWhole, keyOn.c_str()).focusTextures;
        std::printf("mod_api gate focus-textures opt-in control: the older start read whole, opted=%d -> %s\n",
                    wholeOn ? 1 : 0, wholeOn ? "FAIL as it must" : "CHECK (the control should fail)");
        check(wholeOn, "d3d12_multiview: the control: the same bytes read whole opt in");
        fs::remove_all(dir, ec);
    }
    {  // Live eyes (appended 2026-12-22): SqvfrD3D12MultiViewStart::liveEyes after focusTextures, the table's
        // set_eye_region and drawn_eye_region after framegen_caps. With the key on, a start cut before liveEyes (every
        // mod built before it) and one that leaves it 0 keep the launch size; one that sets it gets live eyes; the key
        // off, none. A core's table cut before the entries doesn't reach them (the mod keeps the launch size), and
        // with nothing started set_eye_region holds and drawn_eye_region answers the launch size (1, 1).
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"sim-qvfr-live-eyes-optin-test";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::wstring keyOn = (dir / L"on.ini").wstring(), keyOff = (dir / L"off.ini").wstring(),
                           keyNone = (dir / L"none.ini").wstring();
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_live_eyes", L"1", keyOn.c_str());
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_live_eyes", L"0", keyOff.c_str());
        WritePrivateProfileStringW(L"experiment", L"ace_multiview_focus_textures", L"1", keyNone.c_str());
        SqvfrD3D12MultiViewStart le{sizeof(SqvfrD3D12MultiViewStart)};
        le.liveEyes = 1;
        le.focusTextures = 1;
        const bool optedOn = simqvfr::mod_api::mv12_start_options(&le, keyOn.c_str()).liveEyes;
        const bool optedOff = simqvfr::mod_api::mv12_start_options(&le, keyOff.c_str()).liveEyes;
        const bool byDefault = simqvfr::mod_api::mv12_start_options(&le, keyNone.c_str()).liveEyes;  // (textures on)
        SqvfrD3D12MultiViewStart leZero{sizeof(SqvfrD3D12MultiViewStart)};
        const bool zeroOn = simqvfr::mod_api::mv12_start_options(&leZero, keyOn.c_str()).liveEyes;
        SqvfrD3D12MultiViewStart leOld = le;
        leOld.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, liveEyes));
        const bool oldOn = simqvfr::mod_api::mv12_start_options(&leOld, keyOn.c_str()).liveEyes;
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, set_eye_region));
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, drawn_eye_region) + sizeof(t->drawn_eye_region) <= olderCore.size;
        float fx = 0, fy = 0;
        const bool idle = t->set_eye_region && t->drawn_eye_region && t->set_eye_region(0.5, 0.5, 0) == 0 &&
                          t->drawn_eye_region(&fx, &fy) == 0 && fx == 1.0f && fy == 1.0f;
        const bool appended =
            offsetof(SqvfrD3D12MultiViewStart, liveEyes) + sizeof(le.liveEyes) == sizeof(SqvfrD3D12MultiViewStart) &&
            offsetof(SqvfrD3D12MultiView, drawn_eye_region) ==
                offsetof(SqvfrD3D12MultiView, set_eye_region) + sizeof(t->set_eye_region) &&
            offsetof(SqvfrD3D12MultiView, drawn_eye_region) + sizeof(t->drawn_eye_region) ==
                offsetof(SqvfrD3D12MultiView, set_live_constants);
        const bool ok = optedOn && !optedOff && byDefault && !zeroOn && !oldOn && !olderReaches && idle && appended;
        std::printf(
            "mod_api gate live-eyes opt-in: key on: opted=%d zero=%d older(cut)=%d; key off: opted=%d; default with "
            "focus textures=%d; older core reaches=%d; idle set/drawn=%d (%.1f, %.1f); appended=%d -> %s\n",
            optedOn ? 1 : 0, zeroOn ? 1 : 0, oldOn ? 1 : 0, optedOff ? 1 : 0, byDefault ? 1 : 0, olderReaches ? 1 : 0,
            idle ? 1 : 0, fx, fy, appended ? 1 : 0, ok ? "PASS" : "CHECK (an older or unopted mod got live eyes)");
        check(ok,
              "d3d12_multiview: liveEyes appended after focusTextures, set_eye_region / drawn_eye_region after "
              "framegen_caps; only a mod that set it gets live eyes; an older mod and an older core keep the launch "
              "size");
        // Control: the older start's bytes read whole (its size ignored): the byte past it would opt in.
        SqvfrD3D12MultiViewStart leWhole = leOld;
        leWhole.size = sizeof(SqvfrD3D12MultiViewStart);
        const bool wholeOn = simqvfr::mod_api::mv12_start_options(&leWhole, keyOn.c_str()).liveEyes;
        std::printf("mod_api gate live-eyes opt-in control: the older start read whole, opted=%d -> %s\n",
                    wholeOn ? 1 : 0, wholeOn ? "FAIL as it must" : "CHECK (the control should fail)");
        check(wholeOn, "d3d12_multiview: the control: the same bytes read whole opt in to live eyes");
        fs::remove_all(dir, ec);
    }
    {  // Live constants (appended 2026-12-22): set_live_constants after drawn_eye_region, the table's new end. A core's
        // table cut before it (every core up to drawn_eye_region) doesn't reach it (the mod holds the launch size). A
        // rule is read up to its own size (the first's is the stride); a bad one is refused; count 0 clears them.
        // (t: the core's table, above)
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, set_live_constants));
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, set_live_constants) + sizeof(t->set_live_constants) <= olderCore.size;
        const bool appended = offsetof(SqvfrD3D12MultiView, set_live_constants) + sizeof(t->set_live_constants) ==
                              offsetof(SqvfrD3D12MultiView, list_eye_region);
        SqvfrLiveConstantRule rules[3] = {};
        for (SqvfrLiveConstantRule& r : rules) {
            r.size = sizeof(SqvfrLiveConstantRule);
            r.stage = SQVFR_LIVE_STAGE_PS;
            r.reg = 1;
            r.rows = 128;
            r.row = 98;
            r.components = 4;
            r.op = SQVFR_LIVE_OP_INV_X;
        }
        rules[1].shader = 0x1234;
        rules[1].op = SQVFR_LIVE_OP_KEEP;
        rules[2].row = 500;  // (past its 128 rows: refused)
        const int32_t taken = t->set_live_constants ? t->set_live_constants(rules, 3) : -1;
        const int32_t cleared = t->set_live_constants ? t->set_live_constants(nullptr, 0) : -1;
        const bool ok = !olderReaches && appended && taken == 2 && cleared == 0;
        std::printf(
            "mod_api gate live-constants: older core reaches=%d; appended=%d; 3 rules taken=%d (one past its rows); "
            "cleared=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, taken, cleared, ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: set_live_constants appended after drawn_eye_region; an older core doesn't reach it; "
              "rules checked one by one");
        // Control: the same table read whole by an older core's size would reach it.
        const bool wholeReaches = offsetof(SqvfrD3D12MultiView, set_live_constants) + sizeof(t->set_live_constants) <=
                                  static_cast<size_t>(t->size);
        std::printf("mod_api gate live-constants control: the table read at this core's size reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches set_live_constants");
    }
    {  // An evaluation's region (appended 2026-12-22): list_eye_region after set_live_constants, the table's new end.
        // A core's table cut before it (every core up to set_live_constants) doesn't reach it: the mod holds the launch
        // size (ACE's DLAA can't be told the region). With live eyes off it answers 0 and zeros; null out: 0. The
        // game's MSAA resolves counter after SQVFR_MV12_FOCUS_UPSCALED; the hold codes 5 and 6 after FRAMEGEN.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, list_eye_region));
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, list_eye_region) + sizeof(t->list_eye_region) <= olderCore.size;
        const bool appended = offsetof(SqvfrD3D12MultiView, list_eye_region) + sizeof(t->list_eye_region) ==
                              offsetof(SqvfrD3D12MultiView, focus_upscale_wait);  // (the next append follows it)
        uint32_t out[4] = {7, 7, 7, 7};
        const int32_t idle = t->list_eye_region ? t->list_eye_region(nullptr, out) : -1;
        const int32_t noOut = t->list_eye_region ? t->list_eye_region(nullptr, nullptr) : -1;
        const bool zeros = out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0;
        const bool counter = int{SQVFR_MV12_GAME_MSAA_RESOLVES} == int{SQVFR_MV12_FOCUS_UPSCALED} + 1 &&
                             t->count(SQVFR_MV12_GAME_MSAA_RESOLVES) != UINT64_MAX;
        const bool codes = SQVFR_LIVE_HOLD_DLSS_MODE == SQVFR_LIVE_HOLD_FRAMEGEN + 1 &&
                           SQVFR_LIVE_HOLD_NO_DLSS == SQVFR_LIVE_HOLD_DLSS_MODE + 1;
        const bool ok = !olderReaches && appended && idle == 0 && noOut == 0 && zeros && counter && codes;
        std::printf(
            "mod_api gate list-eye-region: older core reaches=%d; appended=%d; idle answer=%d zeros=%d, null out=%d; "
            "msaa resolves counter 59=%d; hold codes 5,6=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, idle, zeros ? 1 : 0, noOut, counter ? 1 : 0, codes ? 1 : 0,
            ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: list_eye_region appended after set_live_constants; an older core doesn't reach it; "
              "nothing started answers 0; the MSAA resolves counter and the hold codes appended");
        const bool wholeReaches =
            offsetof(SqvfrD3D12MultiView, list_eye_region) + sizeof(t->list_eye_region) <= static_cast<size_t>(t->size);
        std::printf("mod_api gate list-eye-region control: the table read at this core's size reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches list_eye_region");
    }
    {  // Live eyes under MSAA offered (appended 2026-12-22): SQVFR_MV12_LIVE_MSAA_OFFERED after the MSAA resolves
        // counter, a state read through count(): 1 with the core's switch on (the default), 0 with it off; a core before
        // it answers 0 for a counter it doesn't know (999 here), so an older core keeps the mod's MSAA hold.
        const bool after = int{SQVFR_MV12_LIVE_MSAA_OFFERED} == int{SQVFR_MV12_GAME_MSAA_RESOLVES} + 1;
        const uint64_t byDefault = t->count(SQVFR_MV12_LIVE_MSAA_OFFERED);
        simqvfr::mv12::set_live_slice1_msaa(false);
        const uint64_t off = t->count(SQVFR_MV12_LIVE_MSAA_OFFERED);
        simqvfr::mv12::set_live_slice1_msaa(true);
        const uint64_t back = t->count(SQVFR_MV12_LIVE_MSAA_OFFERED), unknown = t->count(999);
        const bool ok = after && byDefault == 1 && off == 0 && back == 1 && unknown == 0;
        std::printf(
            "mod_api gate live-msaa-offered: appended as 60=%d; default %llu, switch off %llu, on again %llu; a "
            "counter "
            "an older core doesn't know answers %llu -> %s\n",
            after ? 1 : 0, static_cast<unsigned long long>(byDefault), static_cast<unsigned long long>(off),
            static_cast<unsigned long long>(back), static_cast<unsigned long long>(unknown), ok ? "PASS" : "CHECK");
        check(ok, "d3d12_multiview: SQVFR_MV12_LIVE_MSAA_OFFERED appended, 1 by default, 0 off and from an older core");
        std::printf(
            "mod_api gate live-msaa-offered control: with the switch off the mod reads it as not offered=%d -> %s\n",
            off == 0 ? 1 : 0, off == 0 ? "FAIL as it must" : "CHECK");
    }
    {  // The mod's upscaler waits (appended 2026-12-22): focus_upscale_wait after list_eye_region, the table's new end.
        // A core's table cut before it (every core up to list_eye_region) doesn't reach it: the mod doesn't call it and
        // the core's 1 s hand-back rule stands as it was. Bad eye or why: 0; a good one: 1.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_upscale_wait));
        const bool olderReaches =
            offsetof(SqvfrD3D12MultiView, focus_upscale_wait) + sizeof(t->focus_upscale_wait) <= olderCore.size;
        const bool appended = offsetof(SqvfrD3D12MultiView, focus_upscale_wait) + sizeof(t->focus_upscale_wait) ==
                              offsetof(SqvfrD3D12MultiView, focus_aa_restart);  // (the next append follows it)
        const int32_t good = t->focus_upscale_wait ? t->focus_upscale_wait(0, SQVFR_FOCUS_WAIT_BUDGET) : -1;
        const int32_t badEye = t->focus_upscale_wait ? t->focus_upscale_wait(2, SQVFR_FOCUS_WAIT_BUDGET) : -1;
        const int32_t badWhy = t->focus_upscale_wait ? t->focus_upscale_wait(1, 9) : -1;
        const bool whys = SQVFR_FOCUS_WAIT_SIZE_RESTS == 1 && SQVFR_FOCUS_WAIT_MAKING == 4;
        const bool ok = !olderReaches && appended && good == 1 && badEye == 0 && badWhy == 0 && whys;
        std::printf(
            "mod_api gate focus-upscale-wait: older core reaches=%d; appended=%d; good=%d bad eye=%d bad why=%d; whys "
            "1..4=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, good, badEye, badWhy, whys ? 1 : 0, ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: focus_upscale_wait appended after list_eye_region; an older core doesn't reach it; bad "
              "arguments refused");
        const bool wholeReaches = offsetof(SqvfrD3D12MultiView, focus_upscale_wait) + sizeof(t->focus_upscale_wait) <=
                                  static_cast<size_t>(t->size);
        std::printf("mod_api gate focus-upscale-wait control: the table read at this core's size reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches focus_upscale_wait");
    }
    {  // The game's FSR handed over (appended 2026-12-22): focus_aa_restart after focus_upscale_wait, the table's new
        // end; SQVFR_FOCUS_AA_GAME_FSR (32) kept by this core's reading of the inputs, never set by an older mod (its
        // struct, cut before `flags` or with the flags it knew, reads as before: no bit, the start's vector scale);
        // the FSR past-guard counter after the live MSAA state (61); the menu's FSR words 4 and 5 after FSR.
        SqvfrD3D12MultiView olderCore = *t;
        olderCore.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_aa_restart));
        // (the mod's own reader, mod.hpp's reaches: what ACE's mod checks before it calls the entry)
        const bool olderReaches = sqvfr::reaches(&olderCore, &SqvfrD3D12MultiView::focus_aa_restart);
        const bool appended = offsetof(SqvfrD3D12MultiView, focus_aa_restart) + sizeof(t->focus_aa_restart) ==
                              sizeof(SqvfrD3D12MultiView);
        const int32_t restarted = t->focus_aa_restart ? t->focus_aa_restart() : -1;
        SqvfrFocusAaInputs fsrIn{sizeof(SqvfrFocusAaInputs)};
        fsrIn.eye = 1;
        fsrIn.flags = SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_GAME_FSR;
        fsrIn.motionScale[0] = 1816.0f, fsrIn.motionScale[1] = 1458.0f;
        SqvfrFocusAaInputs olderMod = fsrIn;  // (what a mod built before it sends: the flags it knew)
        olderMod.flags = SQVFR_FOCUS_AA_HDR;
        const auto readFsr = simqvfr::mod_api::mv12_focus_aa_args(&fsrIn);
        const auto readOlder = simqvfr::mod_api::mv12_focus_aa_args(&olderMod);
        // (the direct focus_aa entry drops it: the flag is focus_aa_after_upscaler's)
        const auto readDirect = simqvfr::mod_api::mv12_focus_aa_direct_args(&fsrIn);
        const bool flag = (readFsr.flags & simqvfr::mv12::kFocusAaGameFsr) != 0 &&
                          (readOlder.flags & simqvfr::mv12::kFocusAaGameFsr) == 0 &&
                          (readDirect.flags & simqvfr::mv12::kFocusAaGameFsr) == 0 &&
                          (readDirect.flags & simqvfr::mv12::kFocusAaHdr) != 0 && readFsr.motionScale[0] == 1816.0f;
        const bool counter = int{SQVFR_MV12_FOCUS_FSR_PAST_GUARD} == int{SQVFR_MV12_LIVE_MSAA_OFFERED} + 1 &&
                             t->count(SQVFR_MV12_FOCUS_FSR_PAST_GUARD) == 0;
        SqvfrFocusDlssState native = sqvfr::sized<SqvfrFocusDlssState>(), below = native, junk = native;
        native.gameAa = SQVFR_GAME_AA_FSR_NATIVE, below.gameAa = SQVFR_GAME_AA_FSR_BELOW, junk.gameAa = 6;
        const bool words = SQVFR_GAME_AA_FSR_NATIVE == SQVFR_GAME_AA_FSR + 1 &&
                           SQVFR_GAME_AA_FSR_BELOW == SQVFR_GAME_AA_FSR_NATIVE + 1 &&
                           simqvfr::mod_api::from_c(native).gameAa == SQVFR_GAME_AA_FSR_NATIVE &&
                           simqvfr::mod_api::from_c(below).gameAa == SQVFR_GAME_AA_FSR_BELOW &&
                           simqvfr::mod_api::from_c(junk).gameAa == SQVFR_GAME_AA_UNKNOWN;
        const bool ok = !olderReaches && appended && restarted == 1 && flag && counter && words;
        std::printf(
            "mod_api gate focus-aa-restart: older core reaches=%d (the mod's reader); appended=%d; restart=%d; game "
            "fsr flag kept=%d (an older mod's read without it, the direct focus_aa drops it); past-guard counter "
            "60=%d; "
            "menu words 4,5=%d -> %s\n",
            olderReaches ? 1 : 0, appended ? 1 : 0, restarted, flag ? 1 : 0, counter ? 1 : 0, words ? 1 : 0,
            ok ? "PASS" : "CHECK");
        check(ok,
              "d3d12_multiview: focus_aa_restart appended after focus_upscale_wait; an older core doesn't reach it; "
              "the game FSR flag read only when set (an older mod's inputs as before); the counter and words appended");
        const bool wholeReaches = sqvfr::reaches(t, &SqvfrD3D12MultiView::focus_aa_restart);
        std::printf("mod_api gate focus-aa-restart control: the mod's reader on this core's table reaches=%d -> %s\n",
                    wholeReaches ? 1 : 0, wholeReaches ? "FAIL as it must" : "CHECK");
        check(wholeReaches, "d3d12_multiview: the control: this core's table reaches focus_aa_restart");
    }
    // set_focus_upscaler (appended 2026-12-17) after focus_aa, the table's new end: a core's table cut before it (as
    // every core up to focus_aa built it) doesn't reach it, so a mod asks for no upscaler of its own and FSR runs as
    // before; SQVFR_FOCUS_AA_MOD_UPSCALER kept by this core, dropped from a start cut before focusAa. Set and removed
    // with nothing started.
    SqvfrD3D12MultiView beforeUpscaler = *t;
    beforeUpscaler.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, set_focus_upscaler));
    const auto* preUpscalerCore = &beforeUpscaler;
    SqvfrD3D12MultiViewStart upStart{sizeof(SqvfrD3D12MultiViewStart)};
    upStart.focusAa = SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_MOD_UPSCALER;
    const simqvfr::mv12::Options withUp = simqvfr::mod_api::mv12_start_options(&upStart);
    upStart.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiViewStart, focusAa));
    const simqvfr::mv12::Options upCut = simqvfr::mod_api::mv12_start_options(&upStart);
    const auto upscale = [](void*, const SqvfrFocusUpscale*) -> int32_t { return 0; };
    check(t->set_focus_upscaler &&
              offsetof(SqvfrD3D12MultiView, set_focus_upscaler) + sizeof(t->set_focus_upscaler) ==
                  offsetof(SqvfrD3D12MultiView, list_state) &&
              offsetof(SqvfrD3D12MultiView, set_focus_upscaler) + sizeof(preUpscalerCore->set_focus_upscaler) >
                  preUpscalerCore->size &&
              withUp.focusAaFlags == (SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_MOD_UPSCALER) && upCut.focusAaFlags == 0 &&
              t->set_focus_upscaler(upscale, nullptr) == 1 && t->set_focus_upscaler(nullptr, nullptr) == 1,
          "d3d12_multiview: set_focus_upscaler appended after focus_aa; a core's table before it doesn't reach it "
          "(FSR as before); the start flag kept, none from a start cut before focusAa");
    // The mod's upscaler as the core calls it (mv12_upscale): the core's FocusUpscale marshalled into the ABI's struct
    // (its size set), 1 the only answer taken as done (0 and anything else: FSR), none set: FSR.
    struct Seen {
        SqvfrFocusUpscale in{};
        int calls = 0;
        int32_t answer = 1;
    } seen;
    const auto fake = [](void* context, const SqvfrFocusUpscale* in) -> int32_t {
        auto* s = static_cast<Seen*>(context);
        s->in = *in;
        ++s->calls;
        return s->answer;
    };
    simqvfr::mv12::FocusUpscale u;
    u.list = reinterpret_cast<ID3D12GraphicsCommandList*>(0x10);
    u.eye = 1;
    u.colour = reinterpret_cast<ID3D12Resource*>(0x20);
    u.depth = reinterpret_cast<ID3D12Resource*>(0x30);
    u.motion = reinterpret_cast<ID3D12Resource*>(0x40);
    u.output = reinterpret_cast<ID3D12Resource*>(0x50);
    u.width = 640, u.height = 480;
    u.density[0] = 5.0f, u.density[1] = 4.5f;
    u.jitter[0] = 0.25f, u.jitter[1] = -0.5f;
    u.reset = true;
    u.gameList = reinterpret_cast<const void*>(0x60);
    u.exposure = reinterpret_cast<ID3D12Resource*>(0x70);
    u.exposureWanted = true;
    u.shift[0] = 0.125f, u.shift[1] = -0.375f;  // (focus quality's shift, appended 2026-12-22)
    t->set_focus_upscaler(fake, &seen);
    const bool done1 = simqvfr::mod_api::mv12_upscale(&seen, u);
    const bool marshalled =
        seen.calls == 1 && seen.in.size == sizeof(SqvfrFocusUpscale) && seen.in.list == u.list && seen.in.eye == 1 &&
        seen.in.colour == u.colour && seen.in.depth == u.depth && seen.in.motion == u.motion &&
        seen.in.output == u.output && seen.in.width == 640 && seen.in.height == 480 && seen.in.density[0] == 5.0f &&
        seen.in.density[1] == 4.5f && seen.in.jitter[0] == 0.25f && seen.in.jitter[1] == -0.5f && seen.in.reset == 1 &&
        seen.in.gameList == reinterpret_cast<void*>(0x60) && seen.in.exposure == reinterpret_cast<void*>(0x70) &&
        seen.in.exposureWanted == 1 && offsetof(SqvfrFocusUpscale, exposure) > offsetof(SqvfrFocusUpscale, gameList) &&
        seen.in.shift[0] == 0.125f && seen.in.shift[1] == -0.375f &&
        offsetof(SqvfrFocusUpscale, shift) == offsetof(SqvfrFocusUpscale, outHeight) + sizeof(uint32_t) &&
        offsetof(SqvfrFocusUpscale, shift) + sizeof(seen.in.shift) <= sizeof(SqvfrFocusUpscale);
    seen.answer = 0;
    const bool done0 = simqvfr::mod_api::mv12_upscale(&seen, u);
    seen.answer = 2;
    const bool done2 = simqvfr::mod_api::mv12_upscale(&seen, u);
    t->set_focus_upscaler(nullptr, nullptr);
    const bool doneNone = simqvfr::mod_api::mv12_upscale(&seen, u);
    check(done1 && marshalled && !done0 && !done2 && !doneNone && seen.calls == 3,
          "focus upscaler: the core's view marshalled into SqvfrFocusUpscale (size set); 1 done, 0 or 2 declined "
          "(FSR), none set: FSR without a call");
    // list_state (appended 2026-12-17) after set_focus_upscaler, the table's new end: a core's table before it
    // doesn't reach it (a mod then declines what needs a state); refused with nothing started or no list.
    SqvfrD3D12MultiView beforeState = *t;
    beforeState.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, list_state));
    const auto* preStateCore = &beforeState;
    int32_t st = -1;
    check(t->list_state &&
              offsetof(SqvfrD3D12MultiView, list_state) + sizeof(t->list_state) ==
                  offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler) &&
              offsetof(SqvfrD3D12MultiView, list_state) + sizeof(preStateCore->list_state) > preStateCore->size &&
              t->list_state(nullptr, nullptr, 0, &st) == 0 && st == -1,
          "d3d12_multiview: list_state appended after set_focus_upscaler (the table's end); a core's table before it "
          "doesn't reach it; refused with no list");
    // focus_aa_after_upscaler (appended 2026-12-17) after list_state, the table's new end: a core's table before it
    // doesn't reach it (a mod's observer then arms nothing: the copy site only, as before); refused with nothing
    // started.
    SqvfrD3D12MultiView beforeArm = *t;
    beforeArm.size = static_cast<uint32_t>(offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler));
    const auto* preArmCore = &beforeArm;
    SqvfrFocusAaInputs armIn{sizeof(SqvfrFocusAaInputs)};
    check(t->focus_aa_after_upscaler &&
              offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler) + sizeof(t->focus_aa_after_upscaler) ==
                  offsetof(SqvfrD3D12MultiView, framegen_view) &&  // (framegen's entries appended after it since)
              offsetof(SqvfrD3D12MultiView, focus_aa_after_upscaler) + sizeof(preArmCore->focus_aa_after_upscaler) >
                  preArmCore->size &&
              t->focus_aa_after_upscaler(&armIn) == 0 && t->focus_aa_after_upscaler(nullptr) == 0,
          "d3d12_multiview: focus_aa_after_upscaler appended after list_state (framegen_view after it); a core's table "
          "before it doesn't reach it; refused with nothing started");
    check(SQVFR_MV12_FOCUS_AA == 53 && SQVFR_MV12_FOCUS_AA_RESETS == 54 && t->count(SQVFR_MV12_FOCUS_AA) == 0 &&
              t->count(SQVFR_MV12_FOCUS_AA_RESETS) == 0,
          "d3d12_multiview: the focus AA counters appended after FOCUS_COPIES (53, 54), 0 with nothing run");
    // The counters appended after HAND_BACKS_DROPPED keep their numbers (a mod built before them never asks).
    check(SQVFR_MV12_PER_EYE_UAV_KEPT == SQVFR_MV12_HAND_BACKS_DROPPED + 1 && SQVFR_MV12_FOCUS_COPIES == 52 &&
              t->count(SQVFR_MV12_FOCUS_COPIES) == 0 && t->count(SQVFR_MV12_POST_HELD) == 0,
          "d3d12_multiview: counters appended after HAND_BACKS_DROPPED, 0 in a process where nothing started");
    // Focus textures' counters (appended 2026-12-21): after FOCUS_AA_RESETS, 0 with nothing run; the old numbers and
    // an unknown one unchanged (a mod built before them never asks; an older core answers 0 for them, no notice).
    check(SQVFR_MV12_FOCUS_TEXTURES_MADE == 55 && SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD == 56 &&
              SQVFR_MV12_FOCUS_TEXTURES_FAILED == 57 && t->count(SQVFR_MV12_FOCUS_TEXTURES_MADE) == 0 &&
              t->count(SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD) == 0 && t->count(SQVFR_MV12_FOCUS_TEXTURES_FAILED) == 0 &&
              t->count(SQVFR_MV12_FOCUS_AA_RESETS) == 0 && t->count(58) == 0,
          "d3d12_multiview: the focus textures' counters appended after FOCUS_AA_RESETS (55-57), 0 with nothing run; "
          "an unknown counter 0");
}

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

int SIM_QVFR_TEST_MAIN() {
    d3d12_multiview_append();
    refuses_other_tables();
    defaults_beyond_the_table();
    structs_round_trip();
    sized_structs();
    focus_images_through_the_tables();
    focus_images_path_for_any_mod();
    host_names_the_game();
    scs_through_the_tables();
    trust_rules();
    patches_game_code_tier();
    online_path_for_community_mods();
    core_refuses_newer_mods();
    scs_dll_through_the_loader();
    scs_dll_binds_older_cores();
    host_d3d11_hooks_on_warp();
    host_d3d11_copy_hooks_on_warp();
    host_table_filled();
    game_code_first_party_only();
    host_view_rects();
    host_view_rects_in_image();
    mod_reads_its_settings();
    sdk_example_loads();
    ac_mod_loads();
    mod_adds_a_game();
    online_path_fails_closed();
    mod_faults_turn_it_off();
    adapter_qvfr_through_the_tables();
    focus_views_through_the_tables();
    fixation_aim_through_the_tables();
    periphery_next_start_through_the_tables();
    multi_view_remap_maths();
    framegen_through_the_tables();
    host_focus_mask_mesh();
    host_vectors_older_mod();
    host_vectors_volumes_older_mod();
    host_upscale_older_mod();
    if (failures) {
        std::printf("mod_api_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("mod_api_test: ok\n");
    return 0;
}
