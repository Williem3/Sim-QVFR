// Assetto Corsa's mod 0.9.0, what a player's launch decides (src/games/ac/mod_release_logic.h): CSP's vr_tweaks.ini
// values as CSP writes them ("1 ; Active ..."), the player's file over CSP's defaults, single-pass stereo only with the VR
// tweaks on; the setups QVFR refuses before it starts (no multi-view service, no CSP in the game's process, CSP's
// single-pass stereo) and the ones it doesn't (a test program, ac_without_csp); the session's give-up (the eye's targets
// not widened, only one of them widened, eyes drawn but nothing composed in 600 scene frames) and when it doesn't; the
// health line's parts.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <cwchar>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "games/ac/crop_live.h"
#include "games/ac/mod_release_logic.h"
#include "games/ac/mod_w0_logic.h"
#include "games/ac/mod_w2_logic.h"
#include "quad/focus_layer_pick.h"
#include "quad/qvfr_settings.h"
#include "test_util.h"

using namespace acmod;

int SIM_QVFR_TEST_MAIN() {
    // ---- vr_tweaks.ini values ----
    check(csp_flag("1 ; Active (set to 0 to disable VR tweaks); 1 or 0") == 1 && csp_flag("0 ; Active; 1 or 0") == 0 &&
              csp_flag("  1") == 1 && csp_flag("") == -1 && csp_flag("yes") == -1,
          "a value's leading integer, comments after it ignored; unset or not a number: -1");
    check(csp_effective(-1, -1, true) && !csp_effective(-1, -1, false) && !csp_effective(0, 1, true) &&
              csp_effective(1, 0, false) && csp_effective(-1, 1, false),
          "the player's file over CSP's defaults, else CSP's own default");
    {
        CspSetup c;
        c.installed = true;
        check(!csp_single_pass(c), "CSP installed, nothing set: single-pass stereo off (CSP's default)");
        c.spsDefaults = 0;
        c.spsUser = 1;
        check(csp_single_pass(c), "the player's [SINGLE_PASS_STEREO] ENABLED=1 over CSP's 0: on");
        c.basicUser = 0;  // this PC's file: [BASIC] ENABLED=0 (the VR tweaks off altogether)
        check(!csp_single_pass(c), "with the VR tweaks off ([BASIC] ENABLED=0) single-pass stereo doesn't run");
        c.installed = false;
        c.basicUser = 1;
        check(!csp_single_pass(c), "no CSP: no single-pass stereo");
        // Issues 119, 127, 133: CSP's defaults without [SINGLE_PASS_STEREO] ENABLED, a leftover 1 in Documents.
        CspSetup newer;
        newer.installed = true;
        newer.basicDefaults = 1;
        newer.spsUser = 1;
        check(!csp_sps_readable(newer) && !csp_single_pass(newer),
              "CSP's defaults don't declare the switch: the player's leftover ENABLED=1 isn't read as on");
        newer.spsDefaults = 0;
        check(csp_sps_readable(newer) && csp_single_pass(newer), "CSP's defaults declare it (0.2.11): the player's 1 is on");
        // The newer CSP: [SINGLE_PASS_STEREO_REAL] ENABLED decides; [BASIC] ENABLED does nothing there.
        CspSetup real;
        real.installed = true;
        real.basicDefaults = 1;
        real.spsRealDefaults = 1;
        real.basicUser = 0;
        check(csp_sps_real(real) && csp_sps_readable(real) && csp_single_pass(real) &&
                  std::string(csp_sps_key(real)) == "[SINGLE_PASS_STEREO_REAL] ENABLED",
              "newer CSP: defaults' [SINGLE_PASS_STEREO_REAL] ENABLED=1, the player's unset, [BASIC] 0: on");
        real.spsRealUser = 0;
        check(!csp_single_pass(real), "newer CSP: the player's [SINGLE_PASS_STEREO_REAL] ENABLED=0 over CSP's 1: off");
        real.spsRealUser = 1;
        real.spsRealDefaults = 0;
        check(csp_single_pass(real), "newer CSP: the player's 1 over CSP's 0: on");
        real.spsUser = 1;  // a leftover old key doesn't count once the new one decides
        real.spsRealUser = -1;
        check(!csp_single_pass(real), "newer CSP: the old [SINGLE_PASS_STEREO] ENABLED=1 left in Documents isn't read");
        real.installed = false;
        real.spsRealDefaults = 1;
        check(!csp_single_pass(real), "newer CSP's keys, no CSP installed: off");
        check(std::string(csp_sps_key(newer)) == "[SINGLE_PASS_STEREO] ENABLED",
              "0.2.11: the key named is the old one");
        CspSetup neither;
        neither.installed = true;
        neither.spsUser = neither.spsRealUser = 1;
        check(!csp_sps_readable(neither) && !csp_single_pass(neither),
              "neither key declared in CSP's defaults: not readable, the player's values not used");
    }
    // ---- CSP read from files (csp_setup.h, shared with the launcher's card) ----
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path game = fs::temp_directory_path() / L"simqvfr-ac-csp-test";
        fs::remove_all(game, ec);
        std::wstring userFile;
        fs::create_directories(game, ec);
        check(!read_csp_setup(game.wstring(), userFile).installed, "csp files: an empty folder has no CSP");
        fs::create_directories(game / L"extension" / L"config", ec);
        std::ofstream(game / L"dwrite.dll") << "x";
        std::ofstream(game / L"extension" / L"config" / L"vr_tweaks.ini")
            << "[BASIC]\nENABLED=1 ; Active\n[SINGLE_PASS_STEREO]\nENABLED=1 ; Active\n";
        std::ofstream(game / L"extension" / L"config" / L"data_manifest.ini")
            << "[VERSION]\nSHADERS_PATCH=0.2.11\nSHADERS_PATCH_BUILD=3465\n";
        const CspSetup c = read_csp_setup(game.wstring(), userFile);
        check(c.installed && c.basicDefaults == 1 && c.spsDefaults == 1 && !userFile.empty() &&
                  userFile.find(L"Assetto Corsa\\cfg\\extension\\vr_tweaks.ini") != std::wstring::npos,
              "csp files: dwrite.dll + extension: installed; CSP's defaults read; the player's file named");
        check(c.version == "0.2.11", ("csp files: CSP's version from data_manifest.ini: " + c.version).c_str());
        check(c.spsRealDefaults == -1 && !csp_sps_real(c),
              "csp files: 0.2.11's defaults have no [SINGLE_PASS_STEREO_REAL]");
        // The newer CSP's layout (0.3.0-preview622's defaults), with a player's file of our own (Documents is not touched).
        std::ofstream(game / L"extension" / L"config" / L"vr_tweaks.ini")
            << "[BASIC]\nENABLED=1 ; this option doesn\xE2\x80\x99t do anything, added just in case, for "
               "compatibility; "
               "hidden\n[SINGLE_PASS_STEREO_REAL]\n; Single Pass Stereo\nENABLED=1 ; Active; 1 or 0\n"
               "USE_VS_INSTANCING=1\n[SINGLE_PASS_STEREO]\n; Variable Rate Shading\n; section is named weird to stay "
               "compatible with old settings\nUSE_VRS=1\n";
        std::ofstream(game / L"extension" / L"config" / L"data_manifest.ini")
            << "[VERSION]\nSHADERS_PATCH=0.3.0-preview622\n";
        const fs::path player = game / L"player_vr_tweaks.ini";
        std::ofstream(player) << "[BASIC]\nENABLED=0\n";
        const CspSetup n = read_csp_setup_at(game.wstring(), player.wstring());
        check(
            n.installed && n.basicDefaults == 1 && n.spsDefaults == -1 && n.spsRealDefaults == 1 && n.basicUser == 0 &&
                n.spsRealUser == -1 && n.version == "0.3.0-preview622" && csp_sps_readable(n) && csp_single_pass(n),
            "csp files: newer CSP's defaults read: [SINGLE_PASS_STEREO_REAL] ENABLED=1 decides, the player's [BASIC] 0 "
            "ignored: on");
        check(ac_refusal(true, n, false, true).find("[SINGLE_PASS_STEREO_REAL] ENABLED=1") != std::string::npos,
              "csp files: the newer CSP's refusal names [SINGLE_PASS_STEREO_REAL] ENABLED=1");
        std::ofstream(player) << "[SINGLE_PASS_STEREO_REAL]\nENABLED=0 ; Active; 1 or 0\n";
        const CspSetup off = read_csp_setup_at(game.wstring(), player.wstring());
        check(off.spsRealUser == 0 && !csp_single_pass(off) && ac_refusal(true, off, false, true).empty(),
              "csp files: the player's [SINGLE_PASS_STEREO_REAL] ENABLED=0 over CSP's 1: off, QVFR starts");
        std::ofstream(game / L"extension" / L"config" / L"vr_tweaks.ini")
            << "[BASIC]\nENABLED=1\n[SINGLE_PASS_STEREO]\nUSE_VRS=1\n";
        std::ofstream(player) << "[SINGLE_PASS_STEREO]\nENABLED=1\n[SINGLE_PASS_STEREO_REAL]\nENABLED=1\n";
        const CspSetup none = read_csp_setup_at(game.wstring(), player.wstring());
        check(none.spsUser == 1 && none.spsRealUser == 1 && !csp_sps_readable(none) && !csp_single_pass(none),
              "csp files: neither key in CSP's defaults: not readable, the player's 1s not used");
        fs::remove_all(game, ec);
    }
    // ---- What ships: the mod's manifest and settings, nothing of the developer's keys ----
    {
        namespace fs = std::filesystem;
        const fs::path root = fs::path(__FILE__).parent_path().parent_path();
        const auto text = [](const fs::path& p) {
            std::ifstream in(p, std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            return ss.str();
        };
        const std::string manifest = text(root / "src" / "games" / "ac" / "mod.json");
        check(manifest.find("\"experimental\": true") != std::string::npos &&
                  manifest.find("\"minSimQvfr\"") != std::string::npos && manifest.find("\"description\"") != std::string::npos &&
                  manifest.find("\"version\": \"dev\"") == std::string::npos,
              "ships: mod.json experimental, with a floor, a description and a version of its own");
        const std::string settings = text(root / "src" / "games" / "ac" / "settings.json");
        size_t keys = 0;
        for (size_t at = settings.find("\"key\""); at != std::string::npos; at = settings.find("\"key\"", at + 1))
            ++keys;
        check(keys == 1 && settings.find("\"ac_w3_follow\"") != std::string::npos,
              "ships: the settings page holds Focus box follows only (the developer's keys stay ini-only)");
        const std::string ini = text(root / "manifest" / "sim-qvfr.ini");
        check(!ini.empty() && ini.find("[mod_ac]") == std::string::npos && ini.find("\nac_") == std::string::npos,
              "ships: the shipped sim-qvfr.ini has no [mod_ac] section and no ac_ key");
    }
    // ---- Refused before QVFR starts ----
    {
        CspSetup none, ok, sps;
        ok.installed = sps.installed = true;
        sps.spsDefaults = 0;
        sps.spsUser = 1;
        check(ac_refusal(false, none, false, true).empty(), "a test program (not acs.exe): nothing read, QVFR starts");
        check(ac_refusal(true, none, false, false).find("multi-view shader service") != std::string::npos &&
                  ac_refusal(false, none, false, false).find("multi-view shader service") != std::string::npos,
              "no multi-view service: refused anywhere");
        check(ac_refusal(true, none, false, true).find("Custom Shaders Patch isn't installed") != std::string::npos,
              "the game without CSP: refused (never measured)");
        check(ac_refusal(true, none, true, true).empty(), "ac_without_csp=1: tried anyway");
        check(ac_refusal(true, ok, false, true).empty(), "CSP, single-pass stereo off: QVFR starts");
        const std::string r = ac_refusal(true, sps, false, true);
        check(r.find("single-pass stereo is on") != std::string::npos && r.find("Content Manager") != std::string::npos,
              ("CSP's single-pass stereo on: refused, the player told where to turn it off: " + r).c_str());
        check(r.find("(vr_tweaks.ini [SINGLE_PASS_STEREO] ENABLED=1)") != std::string::npos,
              "0.2.11's refusal names [SINGLE_PASS_STEREO] ENABLED=1 as before");
        CspSetup real;
        real.installed = true;
        real.spsRealDefaults = 1;
        const std::string rr = ac_refusal(true, real, false, true);
        check(rr.find("single-pass stereo is on (vr_tweaks.ini [SINGLE_PASS_STEREO_REAL] ENABLED=1)") !=
                  std::string::npos,
              ("newer CSP's single-pass stereo on: refused, naming its key: " + rr).c_str());
    }
    // ---- The session's give-up ----
    {
        check(ac_give_up(false, true, false, false, 9999, 0, "").empty(), "QVFR's focus view off (ac_w2 0): nothing to give up");
        check(ac_give_up(true, false, false, false, 10, 0, "").empty(), "the eyes' scene not bound yet: wait");
        check(ac_give_up(true, true, true, true, 599, 0, "").empty(), "widened, under 600 scene frames: wait");
        check(ac_give_up(true, true, true, true, 5000, 4990, "").empty(), "widened and composing: nothing");
        check(ac_give_up(true, true, false, false, 1, 0, "").find("weren't widened") != std::string::npos,
              "the targets not widened: given up at once");
        check(ac_give_up(true, true, true, false, 1, 0, "").find("only the eye's scene target was widened") !=
                      std::string::npos &&
                  ac_give_up(true, true, false, true, 1, 0, "").find("only the eye's depth was widened") != std::string::npos,
              "one widened, the other not: given up, said (the game's own picture may be broken)");
        const std::string g = ac_give_up(true, true, true, true, 600, 0, "no record this frame");
        check(g.find("no frame composed in the session's first 600 scene frames (no record this frame)") != std::string::npos,
              ("eyes drawn, nothing composed in 600 scene frames: given up with the first reason: " + g).c_str());
    }
    // ---- The health line ----
    {
        AcHealth h;
        h.session = 2;
        h.frame = 3000;
        h.sceneFrames = 2999;
        h.sceneWidened = h.depthWidened = true;
        h.widenedMiB = 498;
        h.backend = "NVIDIA's multi-view rendering";
        h.sceneDraws = 1000;
        h.doubled = 990;
        h.redrawn = 10;
        h.composed = 2998;
        h.notComposed = 1;
        h.focusW = 1298;
        h.focusH = 1042;
        h.roomW = 2984;
        h.roomBound = "the VRAM cap";
        h.views = 5996;
        h.replayed = 5996;
        h.boxAgeMs = 0.8;
        const std::string s = ac_health_text(h);
        std::printf("%s\n", s.c_str());
        check(s.find("health (session 2, frame 3000, 2999 scene frames): QVFR on; widened yes (+498 MiB); multi-view "
                     "NVIDIA's multi-view rendering; scene draws to the focus view 100.0% (doubled 99.0%, redrawn 1.0%") !=
                      std::string::npos &&
                  s.find("the focus picture by the game's post 5996 of 5996 (the colour transfer 0)") != std::string::npos,
              "the health line: what QVFR does, how much reaches the focus view, how the focus picture is made");
        h.gaveUp = "x";
        h.depthWidened = false;
        check(ac_health_text(h).find("QVFR GIVEN UP: x; widened PARTLY") != std::string::npos, "a give-up and a partial "
                                                                                                "widening said first");
    }
    // ---- 0.9.2, the FOV crop: an empty [mod_ac] with no crop runs as 0.9.1 ----
    {
        // No [crop] (the defaults: every side 0, or the crop off): the layout's kept shares 1 x 1, or no layout from the
        // core: the crop's code doesn't run (no box kept inside, no crop session line); the sizes are 0.9.1's (room_for
        // and w3_room unchanged, their crop factors 1).
        LayoutScales l;
        l.outer = 0.5;
        l.focus = 0.25;
        l.focusHeight = 0.25;
        check(!ac_crop_on(l, true) && !ac_crop_on(l, false) && !ac_crop_on(LayoutScales{}, false),
              "no crop (kept 1 x 1) or no layout: the crop's code off, as 0.9.1");
        LayoutScales c = l;
        c.cropWidth = 0.9;
        check(ac_crop_on(c, true) && !ac_crop_on(c, false), "a crop at the launch: on (with the core's layout)");
        const Room r = room_for(2595, 2084, l, 70);
        check(r.focusW == 1298 && r.focusH == 1042 && r.width == 1824,
              "no crop: the W5 run's room as 0.9.1 made it (the focus view 1298x1042 of the native 5190x4168)");
        // The keep, were it asked with the box inside (it isn't without a crop): nothing moves.
        const float eye[2][4] = {{-1.4322f, 1.0190f, 0.9843f, -0.9843f}, {-1.0190f, 1.4322f, 0.9843f, -0.9843f}};
        float centre[2][2] = {{0.0003f, 0}, {-0.0003f, 0}};
        const W2BoxKeep k = w2_keep_boxes_inside(eye, 0.25, 0.25, centre);
        check(!k.moved && centre[0][0] == 0.0003f && centre[1][0] == -0.0003f, "a box inside: nothing moves");
        // 0.9.3, the live crop's mask: no crop asked and none at launch: nothing shown beyond it, nothing waits, the boxes
        // and the composed eyes' rects as before.
        const simqvfr::FovCrop none{};
        check(!simqvfr::crop_masks(simqvfr::shown_crop(none, none), none) && !simqvfr::crop_waits(none, none),
              "no crop: no mask, nothing waits (0.9.2's composition)");
        float outside[2][2] = {{0.9f, 0.9f}, {0.9f, 0.9f}};  // even a box the mask would move
        check(!ac::keep_boxes_in_shown(eye, none, none, 0.25, 0.25, outside).moved && outside[0][0] == 0.9f,
              "no crop: the core's box keep does nothing");
        const float image[4] = {-1.4322f, 1.0190f, 0.9843f, -0.9843f};
        const simqvfr::ShownRect whole = simqvfr::shown_rect(image, 2595, 2084, image);
        check(whole.x == 0 && whole.y == 0 && whole.w == 2595 && whole.h == 2084, "no crop: the whole composed eye submitted");
    }
    // ---- 2.0.3, the focus layer: Assetto Corsa stays on the composed path ----
    {
        // A clean ini (nothing of the focus layer's in it) read as layer/config.cpp reads it: [quad] focus_layer_on 0,
        // [experiment] focus_layer unset (99), 2.0.2's [quad] focus_layer 0 -> mode 0 for Assetto Corsa, whose picture the
        // layer composes (separate views): the composed path, no focus layer.
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path ini = fs::temp_directory_path() / L"simqvfr-ac-focus-layer-test.ini";
        fs::remove(ini, ec);
        std::ofstream(ini) << "[quad]" << '\n' << "feather_percent=20" << '\n' << "[mod_ac]" << '\n' << "ac_checks=1" << '\n';
        const UINT quadKey = GetPrivateProfileIntW(L"quad", L"focus_layer_on", 0, ini.c_str());
        const UINT testKey = GetPrivateProfileIntW(L"experiment", L"focus_layer", 99, ini.c_str());
        const UINT oldKey = GetPrivateProfileIntW(L"quad", L"focus_layer", 0, ini.c_str());
        check(simqvfr::kFocusLayer.def == 0 && std::wcscmp(simqvfr::kFocusLayer.key, L"focus_layer_on") == 0,
              "the core's key is [quad] focus_layer_on, 0 by default");
        const simqvfr::FocusLayerPick clean = simqvfr::focus_layer_pick(quadKey, testKey, oldKey, "ac", true);
        check(clean.mode == 0 && clean.why == simqvfr::FocusLayerPick::Why::Off && !clean.oldKeyIgnored,
              "Assetto Corsa, a clean ini: the composed path, no focus layer");
        // 2.0.2's focus_layer=1 left in the ini: still off (no longer read), said once.
        // (another file: Windows keeps the profile file it read last cached)
        const fs::path ini202 = fs::temp_directory_path() / L"simqvfr-ac-focus-layer-202-test.ini";
        std::ofstream(ini202) << "[quad]" << '\n' << "feather_percent=20" << '\n' << "focus_layer=1" << '\n';
        const simqvfr::FocusLayerPick old = simqvfr::focus_layer_pick(
            GetPrivateProfileIntW(L"quad", L"focus_layer_on", 0, ini202.c_str()), testKey,
            GetPrivateProfileIntW(L"quad", L"focus_layer", 0, ini202.c_str()), "ac", true);
        fs::remove(ini202, ec);
        check(old.mode == 0 && old.oldKeyIgnored, "2.0.2's [quad] focus_layer=1: off, the old key named in the log");
        fs::remove(ini, ec);
        // The Settings toggle on (focus_layer_on=1): not Assetto Corsa's in this release (ACE and ACC only).
        const simqvfr::FocusLayerPick on = simqvfr::focus_layer_pick(1, 99, 0, "ac", true);
        check(on.mode == 0 && on.why == simqvfr::FocusLayerPick::Why::NotThisRelease,
              "focus_layer_on=1: off for Assetto Corsa in this release, said in the log");
        // The other games as the hotfix decides them (unchanged by moving the rule into focus_layer_pick).
        check(simqvfr::focus_layer_pick(0, 99, 0, "ace", true).mode == 0 &&
                  simqvfr::focus_layer_pick(0, 99, 0, "acc", true).mode == 0 &&
                  simqvfr::focus_layer_pick(0, 99, 0, "lmu", true).mode == 0,
              "every game off by default");
        check(simqvfr::focus_layer_pick(1, 99, 0, "ace", true).mode == 1 &&
                  simqvfr::focus_layer_pick(1, 99, 0, "acc", true).mode == 1 &&
                  simqvfr::focus_layer_pick(1, 99, 0, "lmu", true).mode == 0 &&
                  simqvfr::focus_layer_pick(1, 99, 0, "xplane", true).mode == 0,
              "focus_layer_on=1: ACE and ACC on; LMU and X-Plane not in this release");
        check(simqvfr::focus_layer_pick(0, 1, 0, "lmu", true).mode == 0 &&
                  simqvfr::focus_layer_pick(1, 1, 0, "ac", true).mode == 1 &&
                  simqvfr::focus_layer_pick(0, 2, 0, "ac", true).mode == 2,
              "the test key: focus_layer=1 with the toggle on any composed game, focus_layer=2 the quads");
        const simqvfr::FocusLayerPick na = simqvfr::focus_layer_pick(1, 99, 0, "ats", false);
        check(na.mode == 0 && na.why == simqvfr::FocusLayerPick::Why::NotApplicable,
              "a game the layer doesn't compose: not applicable");
    }
    return test_result();
}
