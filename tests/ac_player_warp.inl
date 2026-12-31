// Assetto Corsa's mod 0.9.22, DLSS / FSR and frame generation as the player's features, on WARP through the core's real
// hooks, vector helper and upscaler service (NGX faked), with the game of tests/ac_dlss_warp_test.cpp (included there).
//
// ac_player_warp_test (SQVFR_AC_PLAYER), an EMPTY [mod_ac], the player's switches ([dlss] on=1, [experiment] framegen=1):
//  - the upscaler started at the session's first frame (the headset's DLSS page from then), four evaluations and four
//    fresh frame generation views in every frame, ordinary ones and those the game resolves by ResolveSubresource;
//  - the upscaler off live (the DLSS page): frame generation runs on; on again: four evaluations again; frame generation
//    off live (the core no longer asks for its views): the upscaler runs on;
//  - the verdict and the surface gate: "ac gate surface: defaults=1 dev_keys=0 settings=0 upscaler=on framegen=on ->
//    PASS" and its control; a developer key (ac_upscale=1): CHECK;
//  - [dlss] on=0: nothing of the upscaler's (no start, no page), frame generation alone;
//  - MSAA 2x and 8x: the same four evaluations (the counts taken by construction);
//  - each refusal with its line and the headset's notice, and where it can be built a control (the developer key, which
//    keeps the path running) that shows the state the refusal ends: the service can't start; the resolve not
//    recognised; the eye's colour not evaluable in place; the service failing every evaluation; the camera unreadable
//    (frame generation's and the upscaler's).
// 0.9.23: the upscaler refused, and switched off live, with the focus views drawn at 50%: the focus picture afterwards
// plain QVFR's (nothing left drawn smaller that no one upscales), its control the 50% picture nothing upscales; settings
// never reset by the launcher ([launcher] switches_reset_ac unset): the player's switches not counted, both off, no
// notice; both refused in one frame: one card naming both.
// ac_old_core_warp_test (SQVFR_AC_OLD_CORE): the mod given Sim-QVFR 2.0.4's host table (no vector helper, no upscaler
// service): it loads, plain QVFR composed, nothing of either feature, no DLSS page, the gate's tokens say why.
#include "engine/texture_widen.h"
#include "games/ac/mod_player_logic.h"
#include "games/game_notice.h"

namespace {

struct Player {
    simqvfr::mod_api::PluginAdapter* a = nullptr;
    Gpu gpu;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    UINT W = 400, H = 320;
    float head[3] = {};
    bool fresh[4] = {};
    bool askFramegen = true;  // false: the core's frame generation off live (it asks for no views)
    bool composed = false;
    bool jittered = false;  // a located FOV moved this frame
    std::wstring ini;
    unsigned noticeSeen = 0;
    ComPtr<ID3D11Texture2D> atlas;  // 0.9.23: the last frame's atlas and its views' rectangles (the focus picture read)
    float atlasUv[4][4] = {};

    // One frame as the layer plays it (ac_dlss_warp_test's).
    void frame(Game& gm, bool hw = false) {
        const SqvfrHost& host = simqvfr::mod_api::host_table();
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        for (int v = 0; v < 2; ++v) {
            views[v].pose.orientation.w = 1;
            views[v].fov = {std::atan(kEye[v][0]), std::atan(kEye[v][1]), std::atan(kEye[v][2]), std::atan(kEye[v][3])};
        }
        a->qvfr_note_views(views, 2);
        a->qvfr_jitter_views(views, 2);
        float located[2][4];
        jittered = false;
        for (int v = 0; v < 2; ++v) {
            located[v][0] = std::tan(views[v].fov.angleLeft);
            located[v][1] = std::tan(views[v].fov.angleRight);
            located[v][2] = std::tan(views[v].fov.angleUp);
            located[v][3] = std::tan(views[v].fov.angleDown);
            jittered = jittered || std::fabs(located[v][0] - kEye[v][0]) > 1e-6f;
        }
        ++seenFrame;
        gm.hwResolve = hw;
        gm.frame(head, located);
        simqvfr::vectors::frame_ended();
        up::frame_ended();
        a->frame_end();
        host.d3d11_hooks_bypass(1);
        simqvfr::Views4Frame r{};
        a->qvfr_take_frame(r);
        ID3D11Texture2D* const eyes[2] = {gm.swap[0][(gm.frames - 1) % 3].Get(), gm.swap[1][(gm.frames - 1) % 3].Get()};
        const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}},
                                    {{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}}};
        float u[4][4] = {};
        ID3D11Texture2D* at = a->qvfr_views_atlas_rects(eyes, rects, u);
        composed = at != nullptr;
        atlas = at;
        std::memcpy(atlasUv, u, sizeof(u));
        for (int v = 0; v < 4; ++v) {
            simqvfr::games::FramegenView fv;
            fresh[v] = askFramegen && composed && a->framegen_view(v, fv) && fv.fresh;
        }
        host.d3d11_hooks_bypass(0);
        ComPtr<ID3D11Query> done;
        const D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        if (SUCCEEDED(gpu.d->CreateQuery(&qd, &done))) {
            gpu.c->End(done.Get());
            BOOL finished = FALSE;
            while (gpu.c->GetData(done.Get(), &finished, sizeof(finished), 0) == S_FALSE) Sleep(0);
        }
    }
    bool fresh4() const { return fresh[0] && fresh[1] && fresh[2] && fresh[3]; }
    // A new session: the views offered, the game's device again, a fresh game.
    bool begin(Game& gm) {
        a->views_offered(W, H);
        a->d3d11_session(device.Get());
        gm.g = &gpu;
        gm.W = W;
        gm.H = H;
        return gm.make();
    }
    // The session's end as the layer ends it (the core's upscaler service lets the session go too: its page with it).
    void end() {
        a->session_destroyed();
        up::session_ended();
    }
    // Frames moving gently; `each` after each one.
    template <class F>
    void run(Game& gm, int frames, F&& each) {
        for (int f = 0; f < frames; ++f) {
            head[0] += (f / 10) % 2 ? -0.003f : 0.003f;
            seen.clear();
            frame(gm);
            each(f);
        }
    }
    // The latest notice posted since the last look (empty title: none).
    simqvfr::games::GameNotice notice() {
        simqvfr::games::GameNotice n;
        if (!simqvfr::games::game_notice_take(noticeSeen, n)) n = simqvfr::games::GameNotice();
        return n;
    }
};

// 0.9.23: eye 0's focus picture (the atlas's view 2), 8 bits, as ac_dlss_warp_test reads it.
struct FocusPic {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
};
// 0.9.24: both focus views (the atlas's views 2 and 3), one above the other.
FocusPic focus_pic(Player& p) {
    FocusPic f;
    if (!p.atlas) return f;
    UINT aw = 0, ah = 0;
    const std::vector<uint8_t> all = p.gpu.read8(p.atlas.Get(), aw, ah);
    for (int v = 2; v <= 3; ++v) {
        const int x0 = static_cast<int>(std::lround(p.atlasUv[v][0] * aw)),
                  y0 = static_cast<int>(std::lround(p.atlasUv[v][1] * ah)),
                  w = static_cast<int>(std::lround(p.atlasUv[v][2] * aw)),
                  h = static_cast<int>(std::lround(p.atlasUv[v][3] * ah));
        if (all.empty() || w <= 0 || h <= 0 || (f.w && w != f.w) || x0 + w > static_cast<int>(aw) ||
            y0 + h > static_cast<int>(ah))
            return FocusPic();
        f.w = w;
        for (int y = 0; y < h; ++y)
            f.px.insert(f.px.end(), all.begin() + (static_cast<size_t>(y0 + y) * aw + x0) * 4,
                        all.begin() + (static_cast<size_t>(y0 + y) * aw + x0 + w) * 4);
        f.h += h;
    }
    return f;
}
// The mean 8-bit difference of two pictures (255: not comparable).
double pic_differ(const FocusPic& a, const FocusPic& b) {
    if (a.px.empty() || a.w != b.w || a.h != b.h) return 255.0;
    double sum = 0;
    size_t n = 0;
    for (int y = 2; y < a.h - 2; ++y)
        for (int x = 2; x < a.w - 2; ++x)
            for (int c = 0; c < 3; ++c) {
                const size_t i = (static_cast<size_t>(y) * a.w + x) * 4 + c;
                sum += std::abs(static_cast<int>(a.px[i]) - static_cast<int>(b.px[i]));
                ++n;
            }
    return n ? sum / static_cast<double>(n) : 255.0;
}

std::string line_in(const std::string& s, const char* t) {
    const size_t at = s.find(t);
    return at == std::string::npos ? std::string() : s.substr(at, s.find('\n', at) - at);
}
bool notice_is(const simqvfr::games::GameNotice& n, const wchar_t* title, const wchar_t* line) {
    return n.title == title && n.lines.size() == 1 && n.lines[0] == line;
}
// 0.9.23: both features refused for the camera in one frame: one card naming both, its line once.
bool notice_both(const simqvfr::games::GameNotice& n) {
    return notice_is(n, acmod::kNoticeBothTitle, acmod::kNoticeInputs);
}

// The ini of a player's launch: the switches on, [mod_ac] empty (0.9.24: each test its own, never shared under -j).
#ifdef SQVFR_AC_OLD_CORE
constexpr const wchar_t* kPlayerIni = L"simqvfr-ac-old-core-warp-test.ini";
#else
constexpr const wchar_t* kPlayerIni = L"simqvfr-ac-player-warp-test.ini";
#endif
std::wstring player_ini() {
    const std::wstring ini = temp_path(kPlayerIni);
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"experiment", L"framegen", L"1", ini.c_str());
    WritePrivateProfileStringW(L"dlss", L"on", L"1", ini.c_str());
    // (0.9.23: the launcher's reset done, as in every launch's settings since: the player's switches count)
    WritePrivateProfileStringW(L"launcher", L"switches_reset_ac", L"1", ini.c_str());
    // (0.9.24: what that reset turned off, said by the mod's session line)
    WritePrivateProfileStringW(L"launcher", L"switches_reset_ac_did", L"copy: dlss on 1, framegen 1; ini: none",
                               ini.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());
    return ini;
}

std::wstring ac_dll_path() {
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& ch : path)
        if (ch == L'/') ch = L'\\';
    return path;
}

// The mod started and a device made, as the layer does it (the first session made and ended, as OpenComposite does).
bool player_start(Player& p) {
    p.a->instance_created(p.ini.c_str(), L"views4");
    simqvfr::games::QvfrStart start;
    start.layout = simqvfr::views4_layout(0.5, 0.35, 0.35);
    start.focusFraction = 0.35;
    start.focusFractionY = 0.35;
    start.ini = p.ini.c_str();
    check(p.a->qvfr_start(start), "QVFR started (an empty [mod_ac]: the shipped stages)");
    p.a->views_offered(p.W, p.H);
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                      &p.device, nullptr, &p.context)),
          "a WARP device");
    if (!p.device) return false;
    p.a->d3d11_session(p.device.Get());
    p.end();
    p.gpu.d = p.device.Get();
    p.gpu.c = p.context.Get();
    const bool made = p.gpu.make();
    check(made, "the game's shaders");
    fakeGpu = &p.gpu;
    return made;
}

#ifdef SQVFR_AC_OLD_CORE
// ---- ac_old_core_warp_test ----
int player_tests() {
    Player p;
    p.ini = player_ini();
    up::testing::Fake fake;
    fake.evaluate = fake_evaluate;
    up::testing::use_fake(&fake);
    up::testing::settle_ms(0);
    up::session_ended();
    const size_t logStart = log_text().size();
    HMODULE dll =
        LoadLibraryExW(ac_dll_path().c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto entry = dll ? reinterpret_cast<SqvfrModEntry>(GetProcAddress(dll, SQVFR_MOD_ENTRY_NAME)) : nullptr;
    check(entry != nullptr, "the mod DLL and its entry");
    if (!entry) return test_result();
    simqvfr::widen::own_module(dll);
    // Sim-QVFR 2.0.4's host table: up to texture_widened (no focus mask mesh, vector helper or upscaler service).
    auto* host = new SqvfrHost(simqvfr::mod_api::host_table());  // (the mod keeps it: for the process)
    host->size = static_cast<uint32_t>(offsetof(SqvfrHost, texture_widened) + sizeof(SqvfrHost::texture_widened));
    host->gameId = ::ac::kGame.id;
    host->modId = "ac";
    simqvfr::mod_api::mark_first_party(host);
    std::string why;
    auto adapter = simqvfr::mod_api::PluginAdapter::create(&::ac::kGame, entry(host), why);
    check(adapter != nullptr, ("the mod loads on 2.0.4's host table" + (why.empty() ? "" : ": " + why)).c_str());
    if (!adapter) return test_result();
    p.a = adapter.get();
    if (!player_start(p)) return test_result();
    Game gm;
    check(p.begin(gm), "a fresh game");
    size_t composed = 0;
    p.run(gm, 120, [&](int) { composed += p.composed ? 1 : 0; });
    const bool page = up::page_offered();
    const size_t evaluations = seen.size();
    p.end();
    const std::string log = log_text().substr(logStart);
    const std::string surface = line_in(log, "ac gate surface: ");
    char what[600];
    std::snprintf(what, sizeof(what),
                  "2.0.4's core: QVFR composed in %zu of 120 frames, evaluations %zu, the DLSS page %s, frame "
                  "generation's caps %d; %s",
                  composed, evaluations, page ? "OFFERED" : "not offered", p.a->framegen_caps().vectors ? 1 : 0,
                  surface.c_str());
    std::printf("    %s\n", what);
    check(composed >= 100 && evaluations == 0 && !page && !p.a->framegen_caps().vectors, what);
    check(log.find("ac upscale: off (session 2): this core has no upscaler service") != std::string::npos &&
              log.find("ac framegen: off (session 2): this core has no vector helper") != std::string::npos &&
              log.find("ac upscale: started") == std::string::npos,
          "the off lines name the older core; no start");
    check(surface.find("upscaler=refused:no-service framegen=refused:no-helper -> PASS") != std::string::npos,
          ("the surface gate on an older core: " + surface).c_str());
    check(log.find("an exception in") == std::string::npos, "no exception in any observer");
    up::testing::use_fake(nullptr);
    DeleteFileW(p.ini.c_str());
    return test_result();
}
#else
// ---- ac_player_warp_test ----
int player_tests() {
    Player p;
    p.ini = player_ini();
    up::testing::Fake fake;
    fake.evaluate = fake_evaluate;
    up::testing::use_fake(&fake);
    up::testing::settle_ms(0);
    up::session_ended();
    up::settings_changed(settings(true, 100));
    up::frame_ended();
    const size_t logStart = log_text().size();
    std::string why;
    auto loaded = simqvfr::mod_api::load_mod_dll(ac_dll_path(), &::ac::kGame, why, "ac", true);
    check(loaded != nullptr, ("Assetto Corsa's mod loads" + (why.empty() ? std::string() : ": " + why)).c_str());
    if (!loaded) return test_result();
    p.a = loaded.get();
    if (!player_start(p)) return test_result();
    char what[900];

    // ---- Session 2: both on by the player's switches ----
    {
        Game gm;
        check(p.begin(gm), "the player's session: a fresh game");
        const bool pageBefore = up::page_offered();
        p.frame(gm);
        const bool pageAfter = up::page_offered();
        std::snprintf(what, sizeof(what), "the headset's DLSS page: %s before the session's first frame, %s after it",
                      pageBefore ? "offered" : "not offered", pageAfter ? "offered" : "NOT offered");
        check(!pageBefore && pageAfter, what);
        int warm = 0;
        for (; warm < 400; ++warm) {
            seen.clear();
            p.frame(gm);
            if (seen.size() == 4 && p.fresh4()) break;
        }
        std::snprintf(what, sizeof(what), "four evaluations and four fresh views %d frames in", warm + 2);
        check(warm < 400, what);
        // Ordinary frames and every 10th resolved by ResolveSubresource.
        size_t frames = 0, four = 0, fresh4 = 0, hwFrames = 0, hwFour = 0, hwFresh = 0;
        for (int f = 0; f < 60; ++f) {
            const bool hw = f % 10 == 9;
            seen.clear();
            p.frame(gm, hw);
            (hw ? hwFrames : frames) += 1;
            (hw ? hwFour : four) += seen.size() == 4;
            (hw ? hwFresh : fresh4) += p.fresh4();
        }
        std::snprintf(
            what, sizeof(what),
            "ac_player_warp gate both-on: ordinary frames %zu: four evaluations in %zu, four fresh frame "
            "generation views in %zu; ResolveSubresource frames %zu: %zu, %zu -> %s",
            frames, four, fresh4, hwFrames, hwFour, hwFresh,
            four == frames && fresh4 == frames && hwFour == hwFrames && hwFresh == hwFrames ? "PASS" : "CHECK");
        std::printf("    %s\n", what);
        check(four == frames && fresh4 == frames && hwFour == hwFrames && hwFresh == hwFrames, what);
        // The upscaler off live (the headset's DLSS page): frame generation runs on.
        up::settings_changed(settings(false, 100));
        size_t offEvals = 0, offFresh = 0, offMoved = 0;
        p.run(gm, 24, [&](int f) {
            if (f < 4) return;  // (taken at the next frame boundary)
            offEvals += seen.size();
            offFresh += p.fresh4();
            offMoved += p.jittered;
        });
        up::settings_changed(settings(true, 100));
        size_t onFour = 0;
        p.run(gm, 30, [&](int f) { onFour += f >= 10 && seen.size() == 4; });
        // Frame generation off live (the core asks for none of its views): the upscaler runs on.
        p.askFramegen = false;
        size_t fgOffFour = 0;
        p.run(gm, 20, [&](int) { fgOffFour += seen.size() == 4; });
        p.askFramegen = true;
        size_t fgBack = 0;
        p.run(gm, 10, [&](int f) { fgBack += f >= 2 && p.fresh4(); });
        const bool live =
            offEvals == 0 && offFresh == 20 && offMoved == 0 && onFour == 20 && fgOffFour == 20 && fgBack == 8;
        std::snprintf(
            what, sizeof(what),
            "ac_player_warp gate live: the upscaler off: %zu evaluations, frame generation fresh in %zu of 20, "
            "views jittered %zu; on again: four in %zu of the last 20; frame generation off: four "
            "evaluations in %zu of 20; back: fresh in %zu of the last 8 -> %s",
            offEvals, offFresh, offMoved, onFour, fgOffFour, fgBack, live ? "PASS" : "CHECK");
        std::printf("    %s\n", what);
        check(live, what);
        // On past the verdict's scene frame: the verdict lines and the surface gate.
        p.run(gm, static_cast<int>(acmod::kPlayerVerdictFrames) + 40 - (warm + 146), [](int) {});
        p.end();
        const std::string log = log_text().substr(logStart);
        const std::string decision = line_in(log, "ac player: session 2: "),
                          surface = line_in(log, "ac gate surface: "),
                          control = line_in(log, "ac gate surface control: ");
        std::printf("    %s\n    %s\n    %s\n", decision.c_str(), surface.c_str(), control.c_str());
        check(decision.find("DLSS/FSR ON (the player's [dlss] on=1); frame generation ON (the player's frame "
                            "generation on); developer keys set: none (the shipped behaviour); the launcher's one-time "
                            "reset: copy: dlss on 1, framegen 1; ini: none") != std::string::npos,
              ("the session's decision line: " + decision).c_str());
        check(log.find("ac upscale: on (the player's [dlss] on=1, session 2)") != std::string::npos &&
                  log.find("ac framegen: on (the player's frame generation on)") != std::string::npos &&
                  log.find("ac cars: on (session 2") != std::string::npos &&
                  log.find("ac upscale: player switch (session 2, ") != std::string::npos &&
                  log.find("ac upscale: verdict (session 2, ") != std::string::npos &&
                  log.find("ac framegen: verdict (session 2, ") != std::string::npos,
              "the on lines (the player's), the cars on with them, the live switch said, the verdicts");
        check(surface.find("defaults=1 dev_keys=0 settings=0 upscaler=on framegen=on -> PASS") != std::string::npos,
              ("ac gate surface PASS on shipped defaults: " + surface).c_str());
        check(control.find("FAIL as it must") != std::string::npos, ("its control: " + control).c_str());
        check(log.find("refused (session 2") == std::string::npos, "nothing refused");
    }
    // ---- Session 3: a developer key set: the surface gate CHECK ----
    {
        WritePrivateProfileStringW(L"mod_ac", L"ac_upscale", L"1", p.ini.c_str());
        const size_t at = log_text().size();
        Game gm;
        check(p.begin(gm), "the developer key's session: a fresh game");
        p.run(gm, 60, [](int) {});
        p.end();
        WritePrivateProfileStringW(L"mod_ac", L"ac_upscale", nullptr, p.ini.c_str());
        const std::string surface = line_in(log_text().substr(at), "ac gate surface: ");
        std::printf("    %s\n", surface.c_str());
        check(surface.find("defaults=0 dev_keys=1 settings=0 upscaler=on framegen=on -> CHECK (developer keys set: "
                           "ac_upscale=1)") != std::string::npos,
              ("ac gate surface CHECK with ac_upscale=1: " + surface).c_str());
    }
    // ---- Session 4: the player's DLSS off: nothing of the upscaler's, frame generation alone ----
    {
        WritePrivateProfileStringW(L"dlss", L"on", L"0", p.ini.c_str());
        up::settings_changed(settings(false, 100));
        up::frame_ended();
        const size_t at = log_text().size();
        Game gm;
        check(p.begin(gm), "DLSS off: a fresh game");
        size_t evals = 0, fresh = 0, moved = 0;
        p.run(gm, 80, [&](int f) {
            evals += seen.size();
            fresh += f >= 40 && p.fresh4();
            moved += p.jittered;
        });
        const bool page = up::page_offered();
        p.end();
        WritePrivateProfileStringW(L"dlss", L"on", L"1", p.ini.c_str());
        up::settings_changed(settings(true, 100));
        up::frame_ended();
        const std::string log = log_text().substr(at);
        const std::string surface = line_in(log, "ac gate surface: ");
        std::snprintf(what, sizeof(what),
                      "[dlss] on=0: %zu evaluations, views jittered %zu, the DLSS page %s, no start line %s, frame "
                      "generation fresh in %zu of the last 40; %s",
                      evals, moved, page ? "OFFERED" : "not offered",
                      log.find("ac upscale: started") == std::string::npos ? "yes" : "NO", fresh, surface.c_str());
        std::printf("    %s\n", what);
        check(evals == 0 && moved == 0 && !page && log.find("ac upscale: started") == std::string::npos &&
                  fresh == 40 && surface.find("upscaler=off framegen=on -> PASS") != std::string::npos &&
                  log.find("DLSS/FSR off (the player's [dlss] on=0 at the race's start") != std::string::npos,
              what);
    }
    // ---- Sessions 5, 6: MSAA 2x and 8x ----
    for (const UINT samples : {2u, 8u}) {
        UINT q1 = 0, q2 = 0;
        p.device->CheckMultisampleQualityLevels(DXGI_FORMAT_R16G16B16A16_FLOAT, samples, &q1);
        p.device->CheckMultisampleQualityLevels(DXGI_FORMAT_R32_TYPELESS, samples, &q2);
        if (!q1 || !q2) {
            std::printf("    MSAA %ux: this device can't make the game's targets (not tested)\n", samples);
            continue;
        }
        const size_t at = log_text().size();
        Game gm;
        gm.samples = samples;
        check(p.begin(gm), "an MSAA session: a fresh game");
        int warm = 0;
        for (; warm < 300; ++warm) {
            seen.clear();
            p.frame(gm);
            if (seen.size() == 4 && p.fresh4()) break;
        }
        size_t four = 0, fresh = 0;
        p.run(gm, 30, [&](int) {
            four += seen.size() == 4;
            fresh += p.fresh4();
        });
        p.end();
        const std::string log = log_text().substr(at);
        const bool said =
            log.find(acmod::printf_string("x%u multisampled (2x, 4x and 8x taken", samples)) != std::string::npos;
        std::snprintf(what, sizeof(what),
                      "MSAA %ux: four evaluations in %zu of 30 frames, four fresh views in %zu, the scene line %s",
                      samples, four, fresh, said ? "said" : "MISSING");
        std::printf("    %s\n", what);
        check(warm < 300 && four == 30 && fresh == 30 && said && log.find("ac upscale: refused") == std::string::npos &&
                  log.find("ac framegen: refused") == std::string::npos,
              what);
    }
    // ---- Refusals ----
    struct Refused {
        std::string log;
        size_t afterEvals = 0, afterMoved = 0, afterFresh = 0, frames = 0;
        simqvfr::games::GameNotice notice;
        bool capsAfter = true;
    };
    // A session of `frames` (past the verdict), `setup` the game; what came after the verdict's frame counted.
    const auto refusal_run = [&](const std::vector<std::pair<const wchar_t*, const wchar_t*> >& keys, int frames,
                                 const auto& setup) {
        Refused r;
        for (const auto& kv : keys) WritePrivateProfileStringW(L"mod_ac", kv.first, kv.second, p.ini.c_str());
        p.notice();  // (any notice before)
        const size_t at = log_text().size();
        Game gm;
        setup(gm);
        check(p.begin(gm), "a refusal's session: a fresh game");
        p.run(gm, frames, [&](int f) {
            if (f < frames - 20) return;
            ++r.frames;
            r.afterEvals += seen.size();
            r.afterMoved += p.jittered;
            r.afterFresh += p.fresh4();
        });
        r.capsAfter = p.a->framegen_caps().vectors;
        r.notice = p.notice();
        p.end();
        for (const auto& kv : keys) WritePrivateProfileStringW(L"mod_ac", kv.first, nullptr, p.ini.c_str());
        r.log = log_text().substr(at);
        return r;
    };
    const int pastVerdict = static_cast<int>(acmod::kPlayerVerdictFrames) + 40;
    // The service can't start (neither NGX nor FSR, the fake's): refused at the session's first frame.
    {
        fake.dlssStarts = fake.fsrStarts = false;
        const Refused r = refusal_run({}, 40, [](Game&) {});
        fake.dlssStarts = fake.fsrStarts = true;
        const std::string line = line_in(r.log, "ac upscale: refused (session ");
        std::printf("    %s\n", line.c_str());
        check(line.find(": service: the core's upscale_start answered 0") != std::string::npos &&
                  notice_is(r.notice, acmod::kNoticeUpTitle, acmod::kNoticeService) && r.afterEvals == 0 &&
                  r.afterMoved == 0 && r.afterFresh == 20,
              "refused: the service can't start: its line, the headset's notice, nothing evaluated or jittered, frame "
              "generation runs on");
    }
    // The eyes left out on purpose (ac_upscale_eyes 0): past the verdict the focus views alone are
    // evaluated, every frame, their own jitter on and the eyes' located FOV untouched; no refusal, no notice.
    {
        const Refused r = refusal_run({{L"ac_upscale_eyes", L"0"}}, pastVerdict, [](Game&) {});
        const std::string verdict = line_in(r.log, "ac upscale: verdict (session ");
        std::printf("    %s\n    after the verdict: %zu evaluations and %zu moved locates in %zu frames\n",
                    verdict.c_str(), r.afterEvals, r.afterMoved, r.frames);
        check(verdict.find(": running: ") != std::string::npos &&
                  verdict.find("the eyes left out (ac_upscale_eyes 0), the focus views evaluated ") !=
                      std::string::npos &&
                  verdict.find("jittered 0") == std::string::npos &&
                  r.log.find("ac upscale: refused") == std::string::npos && !r.notice.sequence &&
                  r.afterEvals == 2 * r.frames && r.afterMoved == 0,
              "the focus views alone: two evaluations a frame past the verdict, jittered, no refusal");
    }
    // The same from the launcher's Periphery too ([dlss] periphery 0), and its 1 ahead of the developer key's 0.
    {
        WritePrivateProfileStringW(L"dlss", L"periphery", L"0", p.ini.c_str());
        const Refused off = refusal_run({}, pastVerdict, [](Game&) {});
        WritePrivateProfileStringW(L"dlss", L"periphery", L"1", p.ini.c_str());
        const Refused on = refusal_run({{L"ac_upscale_eyes", L"0"}}, pastVerdict, [](Game&) {});
        WritePrivateProfileStringW(L"dlss", L"periphery", nullptr, p.ini.c_str());
        std::printf("    periphery 0: %zu evaluations in %zu frames; periphery 1: %zu in %zu\n", off.afterEvals,
                    off.frames, on.afterEvals, on.frames);
        check(off.afterEvals == 2 * off.frames && off.afterMoved == 0 && !off.notice.sequence &&
                  off.log.find("ac upscale: refused") == std::string::npos,
              "[dlss] periphery 0: the focus views alone, no refusal");
        check(on.afterEvals == 4 * on.frames && on.log.find("ac upscale: refused") == std::string::npos,
              "[dlss] periphery 1: all four views, whatever ac_upscale_eyes says");
    }
    // The resolve not recognised (the game resolves straight into 8 bits): refused at the verdict; the control
    // (ac_upscale=1) keeps the service started with nothing evaluated.
    {
        const Refused r = refusal_run({}, pastVerdict, [](Game& g) { g.resolveTo8 = true; });
        const Refused c = refusal_run({{L"ac_upscale", L"1"}}, pastVerdict, [](Game& g) { g.resolveTo8 = true; });
        const std::string line = line_in(r.log, "ac upscale: refused (session "),
                          verdict = line_in(c.log, "ac upscale: verdict (session ");
        std::printf("    %s\n    %s\n", line.c_str(), verdict.c_str());
        check(line.find(": resolve: no eye evaluated in the session's first 600 scene frames") != std::string::npos &&
                  notice_is(r.notice, acmod::kNoticeUpTitle, acmod::kNoticeResolve) && r.afterEvals == 0 &&
                  r.afterMoved == 0,
              "refused: the resolve not recognised (post-processing off): its line and notice, nothing after");
        const bool fails = c.log.find("ac upscale: refused") == std::string::npos &&
                           verdict.find("would refuse, ac_upscale 1 keeps it") != std::string::npos &&
                           !c.notice.sequence;
        std::printf(
            "    ac_player_warp gate refusal-resolve control: ac_upscale=1: no refusal, the service kept "
            "started with nothing evaluated -> %s\n",
            fails ? "FAIL as it must" : "CHECK");
        check(fails, "refusal-resolve control: the developer key keeps the dead path (FAIL as it must)");
    }
    // The eye's colour not evaluable in place (a typeless resolve target): refused; the control (ac_upscale=1)
    // evaluates it in a copy of the mod's, the path never run in the headset.
    {
        const Refused r = refusal_run({}, pastVerdict, [](Game& g) { g.typelessResolve = true; });
        size_t ctlEye = 0;
        const Refused c = refusal_run({{L"ac_upscale", L"1"}}, 80, [](Game& g) { g.typelessResolve = true; });
        for (const Seen& s : seen) ctlEye += s.view < 2;
        const std::string line = line_in(r.log, "ac upscale: refused (session ");
        std::printf("    %s\n", line.c_str());
        check(line.find(": colour: ") != std::string::npos &&
                  line.find("not evaluable in place") != std::string::npos &&
                  notice_is(r.notice, acmod::kNoticeUpTitle, acmod::kNoticeColour) && r.afterEvals == 0,
              "refused: the eye's colour not evaluable in place: its line and notice, nothing after");
        const bool fails = c.log.find("ac upscale: refused") == std::string::npos && ctlEye > 0 &&
                           c.log.find("evaluated in a typed copy of the mod's") != std::string::npos;
        std::printf(
            "    ac_player_warp gate refusal-colour control: ac_upscale=1: the eye evaluated through the mod's "
            "copy (%zu in the last frame) -> %s\n",
            ctlEye, fails ? "FAIL as it must" : "CHECK");
        check(fails, "refusal-colour control: the developer key takes the copy path (FAIL as it must)");
    }
    // The service failing every evaluation: refused at the verdict; the control (ac_upscale=1) keeps asking.
    {
        fakeFails = true;
        const Refused r = refusal_run({}, pastVerdict, [](Game&) {});
        const Refused c = refusal_run({{L"ac_upscale", L"1"}}, pastVerdict, [](Game&) {});
        fakeFails = false;
        const std::string line = line_in(r.log, "ac upscale: refused (session ");
        std::printf("    %s\n", line.c_str());
        check(line.find(": failing: ") != std::string::npos &&
                  notice_is(r.notice, acmod::kNoticeUpTitle, acmod::kNoticeService) && r.afterEvals == 0,
              "refused: the service failing every evaluation: its line and notice, nothing asked after");
        const bool fails = c.log.find("ac upscale: refused") == std::string::npos && c.afterEvals >= 40;
        std::printf(
            "    ac_player_warp gate refusal-failing control: ac_upscale=1: %zu evaluations asked in the last "
            "20 frames -> %s\n",
            c.afterEvals, fails ? "FAIL as it must" : "CHECK");
        check(fails, "refusal-failing control: the developer key keeps asking (FAIL as it must)");
    }
    // The camera unreadable (cbCamera of another size): frame generation refused (framegen_caps no vectors: the core
    // stops generating) and the upscaler (its inputs); the control (both developer keys) keeps answering vectors with no
    // fresh view: the core would show the game at half rate with every frame repeated.
    {
        ComPtr<ID3D11Buffer> odd;
        const D3D11_BUFFER_DESC ob = {336, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0,
                                      0};
        p.device->CreateBuffer(&ob, nullptr, &odd);
        ID3D11Buffer* cam = odd.Get();
        const Refused r = refusal_run({}, pastVerdict, [&](Game& g) { g.cameraOverride = cam; });
        const Refused c = refusal_run({{L"ac_upscale", L"1"}, {L"ac_framegen", L"1"}}, pastVerdict,
                                      [&](Game& g) { g.cameraOverride = cam; });
        const std::string fg = line_in(r.log, "ac framegen: refused (session "),
                          upl = line_in(r.log, "ac upscale: refused (session "),
                          surface = line_in(r.log, "ac gate surface: ");
        std::printf("    %s\n    %s\n    %s\n", fg.c_str(), upl.c_str(), surface.c_str());
        check(fg.find(": camera: no vectors made") != std::string::npos && !r.capsAfter && r.afterFresh == 0 &&
                  upl.find(": inputs: ") != std::string::npos &&
                  notice_both(r.notice) &&
                  r.log.find("ac player: the headset's notice shown: DLSS, FSR and frame generation are off for this "
                             "race") != std::string::npos &&
                  surface.find("upscaler=refused:inputs framegen=refused:camera -> PASS") != std::string::npos,
              "refused: the camera unreadable: frame generation's line, its caps say no vectors, its notice; the "
              "upscaler's (inputs); the surface gate's tokens");
        const bool fails = c.capsAfter && c.afterFresh == 0 && c.log.find("refused (session") == std::string::npos;
        std::printf(
            "    ac_player_warp gate refusal-camera control: both developer keys: framegen_caps vectors %d with "
            "no fresh view in the last 20 frames -> %s\n",
            c.capsAfter ? 1 : 0, fails ? "FAIL as it must" : "CHECK");
        check(fails, "refusal-camera control: vectors promised, none made (FAIL as it must)");
    }
    // ---- 0.9.23: the focus views back at their full size once nothing upscales them (the focus mode at 50%) ----
    {
        // `frames` moving, then 16 still (the head at the origin): the last still frame's focus picture.
        const auto still_pic = [&](Game& gm, int frames) {
            p.run(gm, frames, [](int) {});
            p.head[0] = p.head[1] = p.head[2] = 0;
            for (int f = 0; f < 16; ++f) {
                seen.clear();
                p.frame(gm);
            }
            return focus_pic(p);
        };
        // The focus views' mode at 50% (the service takes the launch's [dlss] at its start). Plain QVFR (the player's
        // [dlss] on=0): the reference.
        WritePrivateProfileStringW(L"dlss", L"focus_scale", L"50", p.ini.c_str());
        WritePrivateProfileStringW(L"dlss", L"on", L"0", p.ini.c_str());
        up::settings_changed(settings(false, 50));
        up::frame_ended();
        FocusPic plain;
        {
            Game gm;
            check(p.begin(gm), "plain QVFR at 50%: a fresh game");
            plain = still_pic(gm, 60);
            p.end();
        }
        WritePrivateProfileStringW(L"dlss", L"on", L"1", p.ini.c_str());
        up::settings_changed(settings(true, 50));
        up::frame_ended();
        // Refused at the verdict (the service failing every evaluation) with the focus views drawn at 50%.
        size_t at = log_text().size();
        FocusPic refused;
        size_t smallBefore = 0;
        {
            fakeFails = true;
            Game gm;
            check(p.begin(gm), "refused at 50%: a fresh game");
            p.run(gm, 200, [&](int) {
                for (const Seen& x : seen) smallBefore += x.view >= 2 && x.width * 2 == x.outWidth;
            });
            refused = still_pic(gm, static_cast<int>(acmod::kPlayerVerdictFrames));
            p.end();
            fakeFails = false;
        }
        const std::string refusedLog = log_text().substr(at);
        // Switched off live (the headset's DLSS page) at 50%.
        at = log_text().size();
        FocusPic off;
        size_t smallOn = 0;
        {
            Game gm;
            check(p.begin(gm), "switched off live at 50%: a fresh game");
            p.run(gm, 120, [&](int) {
                for (const Seen& x : seen) smallOn += x.view >= 2 && x.width * 2 == x.outWidth;
            });
            up::settings_changed(settings(false, 50));
            off = still_pic(gm, 20);
            p.end();
            up::settings_changed(settings(true, 50));
        }
        const std::string offLog = log_text().substr(at);
        // Control: the focus views drawn at 50% with nothing upscaling them and no jitter (ac_upscale=1 keeps the failing
        // service asked: no refusal; ac_upscale_jitter=0), what a refusal left before 0.9.23.
        FocusPic shrunk;
        size_t smallCtl = 0;
        {
            fakeFails = true;
            WritePrivateProfileStringW(L"mod_ac", L"ac_upscale", L"1", p.ini.c_str());
            WritePrivateProfileStringW(L"mod_ac", L"ac_upscale_jitter", L"0", p.ini.c_str());
            Game gm;
            check(p.begin(gm), "the control at 50%: a fresh game");
            p.run(gm, 60, [&](int) {
                for (const Seen& x : seen) smallCtl += x.view >= 2 && x.width * 2 == x.outWidth;
            });
            shrunk = still_pic(gm, 0);
            p.end();
            WritePrivateProfileStringW(L"mod_ac", L"ac_upscale", nullptr, p.ini.c_str());
            WritePrivateProfileStringW(L"mod_ac", L"ac_upscale_jitter", nullptr, p.ini.c_str());
            fakeFails = false;
        }
        WritePrivateProfileStringW(L"dlss", L"focus_scale", nullptr, p.ini.c_str());
        up::settings_changed(settings(true, 100));
        up::frame_ended();
        const double dRefused = pic_differ(refused, plain), dOff = pic_differ(off, plain),
                     dSmall = pic_differ(shrunk, plain);
        // (the same still frame, nothing jittered or upscaled: the same picture; measured 0.000 in every run)
        constexpr double kBound = 0.02;
        const std::string full = line_in(refusedLog, "ac upscale: focus views at their full size (session "),
                          fullOff = line_in(offLog, "ac upscale: focus views at their full size (session ");
        std::printf("    %s\n    %s\n", full.c_str(), fullOff.c_str());
        std::snprintf(what, sizeof(what),
                      "ac_player_warp gate focus-full: both focus pictures (%dx%d) against plain QVFR's at 50%%: after a "
                      "refusal %.3f, after the switch off live %.3f (bound %.2f; drawn at 50%% before: %zu and %zu "
                      "focus evaluations) -> %s",
                      plain.w, plain.h, dRefused, dOff, kBound, smallBefore, smallOn,
                      dRefused < kBound && dOff < kBound && smallBefore > 0 && smallOn > 0 ? "PASS" : "CHECK");
        std::printf("    %s\n", what);
        check(dRefused < kBound && dOff < kBound && smallBefore > 0 && smallOn > 0 &&
                  refusedLog.find("ac upscale: refused (session ") != std::string::npos &&
                  full.find("the upscaler refused for the session") != std::string::npos &&
                  fullOff.find("every view off (the player's switch, live)") != std::string::npos,
              what);
        const bool fails = dSmall >= kBound && smallCtl > 0;
        std::printf("    ac_player_warp gate focus-full control: the focus views drawn at 50%% (%zu focus evaluations "
                    "asked at it) with nothing upscaling them: %.3f against plain QVFR's -> %s\n",
                    smallCtl, dSmall, fails ? "FAIL as it must" : "CHECK");
        check(fails, "focus-full control: a focus view drawn smaller, not upscaled, isn't plain QVFR's (FAIL as it must)");
    }
    // ---- 0.9.23: settings the launcher never reset: the player's switches not counted ----
    {
        WritePrivateProfileStringW(L"launcher", L"switches_reset_ac", nullptr, p.ini.c_str());
        WritePrivateProfileStringW(L"launcher", L"switches_reset_ac_did", nullptr, p.ini.c_str());
        p.notice();
        const size_t at = log_text().size();
        Game gm;
        check(p.begin(gm), "settings never reset: a fresh game");
        size_t evals = 0, fresh = 0;
        p.run(gm, 120, [&](int) {
            evals += seen.size();
            fresh += p.fresh4();
        });
        const bool page = up::page_offered(), caps = p.a->framegen_caps().vectors != 0;
        const simqvfr::games::GameNotice n = p.notice();
        p.end();
        WritePrivateProfileStringW(L"launcher", L"switches_reset_ac", L"1", p.ini.c_str());
        const std::string log = log_text().substr(at), before = log_text().substr(logStart, at - logStart);
        const std::string decision = line_in(log, "the player's [dlss] on=1 and frame generation not counted");
        std::printf("    %s\n", decision.c_str());
        std::snprintf(what, sizeof(what),
                      "settings never reset ([dlss] on=1, frame generation on): %zu evaluations, %zu fresh views, the "
                      "DLSS page %s, framegen_caps vectors %d, the notice %s (0.9.24: the launcher's step)",
                      evals, fresh, page ? "OFFERED" : "not offered", caps ? 1 : 0,
                      notice_is(n, acmod::kNoticeBothTitle, acmod::kNoticeUncounted) ? "shown" : "MISSING");
        std::printf("    %s\n", what);
        check(evals == 0 && fresh == 0 && !page && !caps && notice_is(n, acmod::kNoticeBothTitle, acmod::kNoticeUncounted) &&
                  !decision.empty() &&
                  log.find("ac upscale: started") == std::string::npos &&
                  log.find("DLSS/FSR off (the player's [dlss] on=1 not counted yet") != std::string::npos,
              what);
        // Control: every session before, the marker present, showed no such notice.
        const bool none = before.find("Open Sim-QVFR") == std::string::npos;
        std::printf("    ac_player_warp gate uncounted-notice control: the sessions with [launcher] switches_reset_ac=1: "
                    "the launcher's step %s -> %s\n",
                    none ? "never shown" : "SHOWN", none ? "FAIL as it must" : "CHECK");
        check(none, "uncounted-notice control: settings the launcher reset show no such notice (FAIL as it must)");
    }
    check(log_text().substr(logStart).find("an exception in") == std::string::npos, "no exception in any observer");
    up::testing::use_fake(nullptr);
    DeleteFileW(p.ini.c_str());
    return test_result();
}
#endif

}  // namespace
