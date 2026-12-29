// Offline check of the shared QVFR settings table (quad/qvfr_settings.h): the launcher (load_settings), the headset
// menu (read_menu_values) and the layer (read_live, views4_sizes) read the same values from an empty ini and clamp
// out-of-range values alike; [experiment] mode parses one way everywhere.
#include <cmath>
#include <cstring>
#include <string>

#include <windows.h>

#include "engine/d3d12_multiview_specks.h"
#include "launcher/settings.h"
#include "layer/config.h"
#include "layer/state.h"
#include "../src/games/ace/game.h"
#include "quad/qvfr_settings.h"
#include "quad/regulator_settings.h"
#include "quad/settings_menu.h"
#include "test_util.h"

using namespace simqvfr;

namespace {

void write_ini(const std::wstring& path, const char* text) {
    DeleteFileW(path.c_str());
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    WriteFile(f, text, static_cast<DWORD>(strlen(text)), &written, nullptr);
    CloseHandle(f);
}

int percent(double fraction) { return static_cast<int>(std::lround(fraction * 100)); }

// A game for the layer's game-dependent defaults: its info only.
class InfoGame final : public games::GameAdapter {
  public:
    explicit InfoGame(const games::GameInfo* i) : info_(i) {}
    const games::GameInfo* info() const override { return info_; }
    bool qvfr_start(const games::QvfrStart&) override { return true; }
    void qvfr_set_gaze(const float (&)[2][2], const bool (&)[2], bool) override {}
    bool qvfr_take_frame(Views4Frame&) override { return false; }
    bool qvfr_latest_frame(Views4Frame&) override { return false; }
    void qvfr_set_live_layout(const Views4Layout&) override {}
    void qvfr_set_live(double, double, double, bool) override {}
    bool qvfr_dlss_held() override { return false; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
        render[0] = render[1] = output[0] = output[1] = 0;
    }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_frame_end() override {}

  private:
    const games::GameInfo* info_;
};

// The three readers agree on the core keys of `ini`; `what` names the case.
void check_agree(const std::wstring& ini, const char* what, int width, int height, int outer, int density, int feather,
                 int corner, launcher::OutlineColor color) {
    const launcher::Settings s = launcher::load_settings(ini);
    const MenuValues m = read_menu_values(ini.c_str());
    const layer::LiveSettings l = layer::read_live(ini.c_str());
    const layer::Views4Sizes v = layer::views4_sizes(ini.c_str(), l.focusFraction, l.focusFractionY);
    const int layerHeight = l.focusFractionY > 0 ? percent(l.focusFractionY) : percent(l.focusFraction);
    const bool green = l.borderColor[0] == 0 && l.borderColor[1] == 1 && l.borderColor[2] == 0;
    const bool magenta = l.borderColor[0] == 1 && l.borderColor[1] == 0 && l.borderColor[2] == 1;
    const bool layerColor = color == launcher::OutlineColor::Green ? green : color == launcher::OutlineColor::Magenta ? magenta : !green && !magenta;
    std::printf("     %s: launcher %d x %d, outer %d, density %d, feather %d, corner %d; menu %d x %d, %d, %d, %d, %d; "
                "layer %d x %d, %d, %d, %d, %d\n", what, s.width, s.height, s.outer, s.inner, s.feather, s.corner, m.width,
                m.height, m.periphery, m.density, m.feather, m.corners, percent(l.focusFraction), layerHeight,
                percent(v.outer), percent(v.density), percent(l.feather), percent(l.cornerRadius));
    check(s.width == width && m.width == width && percent(l.focusFraction) == width && s.height == height && m.height == height &&
              layerHeight == height,
          (std::string(what) + ": the same focus box").c_str());
    check(s.outer == outer && m.periphery == outer && percent(v.outer) == outer && s.inner == density && m.density == density &&
              percent(v.density) == density,
          (std::string(what) + ": the same periphery and focus density").c_str());
    check(s.feather == feather && m.feather == feather && percent(l.feather) == feather && s.corner == corner &&
              m.corners == corner && percent(l.cornerRadius) == corner,
          (std::string(what) + ": the same feather and corners").c_str());
    check(s.color == color && layerColor, (std::string(what) + ": the same outline colour").c_str());
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring ini = temp_path(L"sim-qvfr-qvfr-settings-test.ini");

    // An empty ini: the table's defaults everywhere (eye_scale 50, the periphery at half, so the density is 50 / 35 = 143%).
    write_ini(ini, "");
    check_agree(ini, "empty ini", 35, 35, 50, 143, 10, 0, launcher::OutlineColor::Green);
    check(kFocusPercent.def == 35 && kFeatherPercent.def == 10 && launcher::Settings{}.width == 35 &&
              launcher::Settings{}.feather == 10 && launcher::Settings{}.color == launcher::OutlineColor::Green &&
              MenuValues{}.width == 35 && MenuValues{}.feather == 10,
          "defaults: focus 35%, feather 10%, outline green in the launcher's and the menu's own structs");

    // Out of range: clamped alike (periphery and eye_scale at 100, density at 50..400, the box at 10..100).
    write_ini(ini, "[experiment]\r\nmode=views4\r\nfocus_percent=150\r\nfocus_height_percent=5\r\nperiphery_scale=180\r\n"
                   "focus_density=20\r\neye_scale=190\r\n[quad]\r\nfeather_percent=90\r\ncorner_radius_percent=300\r\n"
                   "debug_border_color=purple\r\n");
    check_agree(ini, "too high / too low", 100, 10, 100, 50, 50, 100, launcher::OutlineColor::Green);
    write_ini(ini, "[experiment]\r\nmode=views4\r\nfocus_percent=40\r\nperiphery_scale=4\r\nfocus_density=900\r\n"
                   "[quad]\r\nfeather_percent=0\r\ndebug_border_color=Magenta\r\n");
    check_agree(ini, "periphery under, density over", 40, 40, 10, 400, 0, 0, launcher::OutlineColor::Magenta);
    // eye_scale past 100 (the layer took up to 200 before the shared table): 100 for the periphery and the density.
    write_ini(ini, "[experiment]\r\nmode=views4\r\nfocus_percent=50\r\neye_scale=150\r\n[quad]\r\ndebug_border_color=teal\r\n");
    check_agree(ini, "eye_scale 150", 50, 50, 100, 200, 10, 0, launcher::OutlineColor::Teal);

    // [experiment] mode: one parse. quad and two_loops, the removed Two-Loop, are Deprecated: run as QVFR.
    check(parse_render_mode(L"views4") == IniRenderMode::Qvfr && parse_render_mode(L"quad") == IniRenderMode::Deprecated &&
              parse_render_mode(L"Two_Loops") == IniRenderMode::Deprecated && parse_render_mode(L"") == IniRenderMode::Off &&
              parse_render_mode(L"off") == IniRenderMode::Off && parse_render_mode(L"views3") == IniRenderMode::Other &&
              parse_render_mode(nullptr) == IniRenderMode::Off,
          "mode: views4 QVFR, quad and two_loops Deprecated, empty or off Off, the research modes Other");
    // The launcher reads an ini still set to Two-Loop as QVFR: eye_scale its periphery (no periphery_scale), and its
    // save writes views4.
    write_ini(ini, "[experiment]\r\nmode=two_loops\r\neye_scale=60\r\n");
    const launcher::Settings loop = launcher::load_settings(ini);
    launcher::save_settings(ini, loop);
    wchar_t saved[32] = {};
    GetPrivateProfileStringW(L"experiment", L"mode", L"", saved, 32, ini.c_str());
    check(loop.outer == 60 && parse_render_mode(saved) == IniRenderMode::Qvfr,
          "mode=two_loops (removed) reads as QVFR in the launcher, saved as views4");
    write_ini(ini, "[experiment]\r\nmode=quad\r\n");
    launcher::save_settings(ini, launcher::load_settings(ini));
    GetPrivateProfileStringW(L"experiment", L"mode", L"", saved, 32, ini.c_str());
    check(parse_render_mode(saved) == IniRenderMode::Qvfr, "mode=quad (removed) too");
    write_ini(ini, "[regulator]\r\nfocus=1\r\nperiphery=1\r\nrequire_gpu_busy=0\r\n");
    GpuRegulatorSettings regulator = read_regulator(ini.c_str());
    check(regulator.focus && regulator.periphery && !regulator.requireGpuBusy,
          "regulator: require_gpu_busy=0 disables the GPU-load gate");
    regulator.requireGpuBusy = true;
    check(write_regulator(ini.c_str(), regulator) && read_regulator(ini.c_str()).requireGpuBusy,
          "regulator: require_gpu_busy writes and reads back on");
    write_ini(ini, "[regulator]\r\nfocus=1\r\n");
    check(read_regulator(ini.c_str()).requireGpuBusy,
          "regulator: missing require_gpu_busy defaults on");
    // [experiment] ace_multiview_live_patch_ahead: on by default for ACE, off with 0; off for any other game (its
    // patches in place, as before).
    {
        InfoGame aceGame(&ace::kGame);
        games::GameInfo otherInfo = ace::kGame;
        otherInfo.id = "other";
        InfoGame otherGame(&otherInfo);
        games::GameAdapter* const was = layer::game;
        write_ini(ini, "");
        layer::game = &aceGame;
        const bool aceDefault = layer::read_live(ini.c_str()).mvLivePatchAhead;
        layer::game = &otherGame;
        const bool otherDefault = layer::read_live(ini.c_str()).mvLivePatchAhead;
        layer::game = nullptr;
        const bool noGame = layer::read_live(ini.c_str()).mvLivePatchAhead;
        write_ini(ini, "[experiment]\r\nace_multiview_live_patch_ahead=0\r\n");
        layer::game = &aceGame;
        const bool aceOff = layer::read_live(ini.c_str()).mvLivePatchAhead;
        write_ini(ini, "[experiment]\r\nace_multiview_live_patch_ahead=1\r\n");
        layer::game = &otherGame;
        const bool otherAsked = layer::read_live(ini.c_str()).mvLivePatchAhead;
        layer::game = was;
        const bool ok = aceDefault && !otherDefault && !noGame && !aceOff && otherAsked;
        std::printf(
            "qvfr settings gate patch-ahead default: ACE %d, ACE with 0 %d, another game %d (asked 1: %d), no "
            "game %d -> %s\n",
            aceDefault ? 1 : 0, aceOff ? 1 : 0, otherDefault ? 1 : 0, otherAsked ? 1 : 0, noGame ? 1 : 0,
            ok ? "PASS" : "CHECK");
        check(ok, "patch ahead: on by default for ACE, off with 0; another game off unless it asks");
    }
    // [experiment] ace_multiview_sky_own_map: on by default for ACE, off with 0; off for any other game or none
    // unless the ini asks.
    {
        InfoGame aceGame(&ace::kGame);
        games::GameInfo otherInfo = ace::kGame;
        otherInfo.id = "other";
        InfoGame otherGame(&otherInfo);
        games::GameAdapter* const was = layer::game;
        write_ini(ini, "");
        layer::game = &aceGame;
        const bool aceDefault = layer::read_live(ini.c_str()).mvSkyOwnMap;
        layer::game = &otherGame;
        const bool otherDefault = layer::read_live(ini.c_str()).mvSkyOwnMap;
        layer::game = nullptr;
        const bool noGame = layer::read_live(ini.c_str()).mvSkyOwnMap;
        write_ini(ini, "[experiment]\r\nace_multiview_sky_own_map=0\r\n");
        layer::game = &aceGame;
        const bool aceOff = layer::read_live(ini.c_str()).mvSkyOwnMap;
        write_ini(ini, "[experiment]\r\nace_multiview_sky_own_map=1\r\n");
        layer::game = &otherGame;
        const bool otherAsked = layer::read_live(ini.c_str()).mvSkyOwnMap;
        layer::game = was;
        write_ini(ini, "");
        const bool ok = aceDefault && !otherDefault && !noGame && !aceOff && otherAsked;
        std::printf(
            "qvfr settings gate sky own map default: ACE %d, ACE with 0 %d, another game %d (asked 1: %d), no game "
            "%d -> %s\n",
            aceDefault ? 1 : 0, aceOff ? 1 : 0, otherDefault ? 1 : 0, otherAsked ? 1 : 0, noGame ? 1 : 0,
            ok ? "PASS" : "CHECK");
        check(ok, "sky own map: on by default for ACE, off with 0; another game off unless it asks");
    }
    // The MSAA live specks' fixes (engine/d3d12_multiview_specks.h): the veil fix and the resolve clear on (1) by
    // default for ACE, off for another game or none; a key the player set wins either way.
    {
        InfoGame aceGame(&ace::kGame);
        games::GameInfo otherInfo = ace::kGame;
        otherInfo.id = "other";
        InfoGame otherGame(&otherInfo);
        games::GameAdapter* const was = layer::game;
        const auto read = [&](games::GameAdapter* g, const char* text) {
            write_ini(ini, text);
            layer::game = g;
            layer::read_live(ini.c_str());
            bool veil = false, log = false;
            int clear = -1;
            mv12::live_specks_now(veil, clear, log);
            return std::make_pair(veil, clear);
        };
        const auto aceDefault = read(&aceGame, "");
        const auto otherDefault = read(&otherGame, "");
        const auto noGame = read(nullptr, "");
        const auto aceOff =
            read(&aceGame, "[experiment]\r\nace_multiview_live_veil_fix=0\r\nace_multiview_live_resolve_clear=0\r\n");
        const auto otherAsked =
            read(&otherGame, "[experiment]\r\nace_multiview_live_veil_fix=1\r\nace_multiview_live_resolve_clear=2\r\n");
        const auto aceClear2 = read(&aceGame, "[experiment]\r\nace_multiview_live_resolve_clear=2\r\n");
        const bool ok = aceDefault == std::make_pair(true, 1) && otherDefault == std::make_pair(false, 0) &&
                        noGame == std::make_pair(false, 0) && otherAsked == std::make_pair(true, 2) &&
                        aceClear2 == std::make_pair(true, 2);
        std::printf(
            "qvfr settings gate specks defaults: ACE veil %d clear %d; ACE with clear 2 veil %d clear %d; another game "
            "veil %d clear %d (asked: %d, %d); no game veil %d clear %d -> %s\n",
            aceDefault.first ? 1 : 0, aceDefault.second, aceClear2.first ? 1 : 0, aceClear2.second,
            otherDefault.first ? 1 : 0, otherDefault.second, otherAsked.first ? 1 : 0, otherAsked.second,
            noGame.first ? 1 : 0, noGame.second, ok ? "PASS" : "CHECK");
        check(ok, "specks: the veil fix and the resolve clear on by default for ACE; another game off unless it asks");
        // Control: ACE as before these defaults (both keys 0, the old defaults): the specks' fixes off.
        const bool asBefore = aceOff == std::make_pair(false, 0);
        std::printf(
            "qvfr settings gate specks defaults control: ACE with both keys 0 (the old defaults), veil %d clear %d -> "
            "%s\n",
            aceOff.first ? 1 : 0, aceOff.second, asBefore ? "FAIL as it must" : "CHECK");
        check(asBefore, "specks: the control: with the keys at 0 (as before) ACE's fixes are off");
        read(was, "");  // (the process's keys back as an empty ini gives them)
        layer::game = was;
    }
    DeleteFileW(ini.c_str());
    return test_result();
}
