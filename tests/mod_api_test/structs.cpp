// mod_api_test: the tables and structs: other tables refused, defaults beyond a table, every struct's round trip,
// the sized-struct rules, the game named to the mod, and the SCS games through one mod's tables.

#include "common.h"

namespace mod_api_test_impl {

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

namespace {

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

}  // namespace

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

namespace {

// What a mod's entry was told: the game the core named in the host table.
std::string toldGame;

}  // namespace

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

}  // namespace mod_api_test_impl
