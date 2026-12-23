// launcher_state_test: the upscaler service for a game a mod brings.
#include "common.h"

// The upscaler service for a game a mod brings (mod.json "features": {"upscaler": true}): the launcher's DLSS / FSR card
// rows from its features (launcher/upscaler_card.h, as ui/picture.cpp reads them), and its first settings copy with
// DLSS off whatever another game left in use; later copies keep the player's choice; nothing changes for Sim-QVFR's own
// games or for a mod's game without the key.
void upscaler_service_game_checks() {
    using simqvfr::launcher::own_tuning_rows;
    using simqvfr::launcher::upscaler_card_game;
    using simqvfr::launcher::upscaler_service_game;
    using simqvfr::launcher::upscaler_switch_game;
    games::GameFeatures service{};
    service.upscalerService = true;
    games::GameFeatures plain{};
    check(upscaler_card_game(service) && upscaler_service_game(service) && upscaler_switch_game(service) &&
              !own_tuning_rows(service),
          "service game: the DLSS / FSR card, under one switch with the Upscaler row, no light glow, cars' motion or "
          "DLSS-NR");
    check(upscaler_card_game(::lmu::kGame.features) && !upscaler_service_game(::lmu::kGame.features) &&
              !upscaler_switch_game(::lmu::kGame.features) && own_tuning_rows(::lmu::kGame.features) &&
              upscaler_card_game(::ats::kGame.features) && upscaler_switch_game(::ats::kGame.features) &&
              !own_tuning_rows(::ats::kGame.features) && !upscaler_card_game(plain),
          "card control: LMU's card with its own rows, the SCS games' switch without them, a game without the key: no "
          "card (as before)");
    // Assetto Corsa (mod 0.9.22): the service's card, as a mod's service game gets it; frame generation offered, as for
    // LMU and ACE (GameFeatures::frameGen), and for no other game of Sim-QVFR's own.
    check(
        upscaler_card_game(::ac::kGame.features) && upscaler_service_game(::ac::kGame.features) &&
            upscaler_switch_game(::ac::kGame.features) && !own_tuning_rows(::ac::kGame.features),
        "Assetto Corsa: the DLSS / FSR card of the upscaler service, one switch with the Upscaler row, no light glow, "
        "cars' motion or DLSS-NR");
    check(::ac::kGame.features.frameGen && ::lmu::kGame.features.frameGen && ::ace::kGame.features.frameGen &&
              !::acc::kGame.features.frameGen && !::ats::kGame.features.frameGen && !plain.frameGen,
          "frame generation offered: Assetto Corsa, LMU and ACE; not ACC, the SCS games or a mod's game");

    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-upscaler-default-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"mods" / L"svcmod");
    {
        std::ofstream m(dir / L"mods" / L"svcmod" / L"mod.json", std::ios::binary);
        m << R"({"id":"svcmod","dll":"sim-qvfr-svcmod.dll","source":"https://github.com/someone/svc","license":"MIT",)"
          << R"("games":[{"id":"svcgame","exe":"SvcGame.exe","features":{"upscaler":true}},)"
          << R"({"id":"plaingame","exe":"PlainGame.exe"}]})";
    }
    games::add_mod_games_from((dir / L"mods").wstring());
    const games::GameInfo* svc = games::game_by_id("svcgame");
    check(svc && svc->features.upscalerService && games::game_by_id("plaingame") &&
              !games::game_by_id("plaingame")->features.upscalerService,
          "the mod's games: one declaring the upscaler service, one not");
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    Settings inUse;
    inUse.dlss.on = true;  // the player had DLSS on in the game last played
    save_settings(ini, inUse);
    WritePrivateProfileStringW(L"launcher", L"game", L"lmu", ini.c_str());
    check(switch_game_settings(ini, L"lmu", L"svcgame") && !load_settings(ini).dlss.on,
          "a service game's first copy: DLSS off, though the settings in use had it on");
    Settings mine = load_settings(ini);
    mine.dlss.on = true;  // the player turns it on for this game
    save_settings(ini, mine);
    check(switch_game_settings(ini, L"svcgame", L"lmu") && load_settings(ini).dlss.on &&
              switch_game_settings(ini, L"lmu", L"svcgame") && load_settings(ini).dlss.on,
          "its later launches keep the player's choice (on)");
    check(switch_game_settings(ini, L"svcgame", L"plaingame") && load_settings(ini).dlss.on,
          "control: a mod's game without the key starts from the settings in use (on), as before");
    DeleteFileW(game_settings_file(ini, L"acc").c_str());
    check(switch_game_settings(ini, L"plaingame", L"acc") && load_settings(ini).dlss.on,
          "control: a first-party game's first copy is unchanged (the settings in use, on)");
    // Assetto Corsa (mod 0.9.22): its first copy with DLSS and frame generation off, whatever the settings in use hold.
    {
        Settings fgOn = load_settings(ini);
        fgOn.dlss.on = fgOn.ownFg = true;
        save_settings(ini, fgOn);
        DeleteFileW(game_settings_file(ini, L"ac").c_str());
        const bool first = switch_game_settings(ini, L"acc", L"ac");
        const Settings acFirst = load_settings(ini);
        check(first && !acFirst.dlss.on && !acFirst.ownFg,
              "Assetto Corsa's first copy: DLSS and frame generation off, though the settings in use had both on");
        check(switch_game_settings(ini, L"ac", L"acc") && load_settings(ini).dlss.on && load_settings(ini).ownFg,
              "control: ACC's copy keeps both on (the settings in use)");
        // 0.9.24: LMU's first copy keeps the settings in use, as in 0.9.22 (the frame generation rule is Assetto
        // Corsa's own, profiles.h own_switches_game, not every frame generation game's).
        DeleteFileW(game_settings_file(ini, L"lmu").c_str());
        const bool lmuFirst = switch_game_settings(ini, L"acc", L"lmu");
        check(lmuFirst && load_settings(ini).ownFg && switch_game_settings(ini, L"lmu", L"acc"),
              "LMU's first copy, ACC shown with frame generation on: frame generation kept on (control: Assetto "
              "Corsa's first copy above, off)");
    }
    // A copy of Assetto Corsa's made before 0.9.22 (another game's DLSS and frame generation in it): both off once, in the
    // copy and in the ini while it is the game in use; the player's own choice after that is kept. 0.9.23: a line per
    // file changed naming each switch's old value, the marker only after every write, a game counted only then.
    {
        const std::wstring acCopy = game_settings_file(ini, L"ac");
        const auto line_has = [](const SwitchesReset& r, const wchar_t* text) {
            return std::any_of(r.lines.begin(), r.lines.end(),
                               [&](const std::wstring& l) { return l.find(text) != std::wstring::npos; });
        };
        const auto older_copy = [&]() {  // Assetto Corsa's copy as an older launcher left it, the marker gone
            WritePrivateProfileStringW(L"dlss", L"on", L"1", acCopy.c_str());
            WritePrivateProfileStringW(L"experiment", L"framegen", L"1", acCopy.c_str());
            WritePrivateProfileStringW(L"launcher", L"switches_reset_ac", nullptr, ini.c_str());
        };
        older_copy();
        check(new_switches_due(ini) && switch_game_settings(ini, L"acc", L"ac") && load_settings(ini).dlss.on &&
                  load_settings(ini).ownFg,
              "an older Assetto Corsa copy: both on (another game's) before the reset, the reset due");
        // Another game in use (ACC, both on in the ini): its switches are left alone, only Assetto Corsa's copy reset.
        check(switch_game_settings(ini, L"ac", L"acc"), "ACC in use");
        WritePrivateProfileStringW(L"launcher", L"game", L"acc", ini.c_str());
        older_copy();
        Settings accOn = load_settings(ini);
        accOn.dlss.on = accOn.ownFg = true;
        save_settings(ini, accOn);
        const SwitchesReset other = reset_new_switches(ini);
        for (const std::wstring& l : other.lines) std::printf("    %ls\n", l.c_str());
        check(other.games == 1 && ini_get(acCopy.c_str(), L"dlss", L"on", L"?") == L"0" &&
                  ini_get(acCopy.c_str(), L"experiment", L"framegen", L"?") == L"0" && load_settings(ini).dlss.on &&
                  load_settings(ini).ownFg && ini_get(ini.c_str(), L"launcher", L"switches_reset_ac", L"") == L"1",
              "another game in use: its [dlss] on and [experiment] framegen in the ini left alone, only Assetto "
              "Corsa's copy reset, the marker written");
        check(other.lines.size() == 2 &&
                  line_has(other, L"settings upgrade: Assetto Corsa's DLSS and frame generation, once") &&
                  line_has(other, L": its copy sim-qvfr-ac.ini: [dlss] on 1 -> 0, [experiment] framegen 1 -> 0") &&
                  line_has(other, L"done; [launcher] switches_reset_ac=1 written") &&
                  !line_has(other, L"sim-qvfr.ini (") &&
                  ini_get(ini.c_str(), L"launcher", L"switches_reset_ac_did", L"") ==
                      L"copy: dlss on 1, framegen 1; ini: another game's, left alone" &&
                  take_new_switches_lines().size() >= 2 && take_new_switches_lines().empty(),
              "its lines: one for the copy naming each old value, one for the marker; none for the ini; taken once "
              "for launch.txt; [launcher] switches_reset_ac_did says what it turned off");
        // Never twice; a switch the player turns on after the reset kept.
        check(switch_game_settings(ini, L"acc", L"ac"), "Assetto Corsa in use");
        WritePrivateProfileStringW(L"launcher", L"game", L"ac", ini.c_str());
        Settings mine2 = load_settings(ini);
        mine2.dlss.on = mine2.ownFg = true;  // the player turns both on for Assetto Corsa
        save_settings(ini, mine2);
        const SwitchesReset again = reset_new_switches(ini);
        check(again.games == 0 && again.lines.empty() && !new_switches_due(ini) && load_settings(ini).dlss.on &&
                  load_settings(ini).ownFg,
              "once done it never runs again: the player's own choice after it (both on) kept, no line");
        // Assetto Corsa in use: both off in its copy and in the ini, a line for each.
        older_copy();
        save_settings(ini, mine2);  // (both on in the ini, Assetto Corsa's game in use)
        const SwitchesReset acInUse = reset_new_switches(ini);
        check(acInUse.games == 1 && !load_settings(ini).dlss.on && !load_settings(ini).ownFg &&
                  line_has(acInUse, L": sim-qvfr.ini (Assetto Corsa the game in use): [dlss] on 1 -> 0") &&
                  ini_get(ini.c_str(), L"launcher", L"switches_reset_ac", L"") == L"1",
              "Assetto Corsa in use: both off in its copy and in the ini, each file's line, the marker");
        // A failed write (the copy read-only): the marker unset, said, tried again at the next start.
        check(switch_game_settings(ini, L"ac", L"acc"), "ACC in use again");
        WritePrivateProfileStringW(L"launcher", L"game", L"acc", ini.c_str());
        older_copy();
        SetFileAttributesW(acCopy.c_str(), FILE_ATTRIBUTE_READONLY);
        const SwitchesReset failed = reset_new_switches(ini);
        for (const std::wstring& l : failed.lines) std::printf("    %ls\n", l.c_str());
        check(failed.games == 0 && ini_get(ini.c_str(), L"launcher", L"switches_reset_ac", L"") != L"1" &&
                  new_switches_due(ini) && line_has(failed, L"FAILED") &&
                  line_has(failed, L"not marked done, tried again at the next start"),
              "a failed write: the marker left unset, the line says FAILED and that it is tried again");
        SetFileAttributesW(acCopy.c_str(), FILE_ATTRIBUTE_NORMAL);
        const SwitchesReset retried = reset_new_switches(ini);
        check(retried.games == 1 && ini_get(acCopy.c_str(), L"dlss", L"on", L"?") == L"0" && !new_switches_due(ini),
              "the next start: the copy writable again, reset and marked");
        // Assetto Corsa without a copy (never played), another game in use: nothing to change, the marker written.
        older_copy();
        DeleteFileW(acCopy.c_str());
        const SwitchesReset noCopy = reset_new_switches(ini);
        check(noCopy.games == 1 && GetFileAttributesW(acCopy.c_str()) == INVALID_FILE_ATTRIBUTES &&
                  load_settings(ini).dlss.on && line_has(noCopy, L"nothing on to turn off") && !new_switches_due(ini) &&
                  ini_get(ini.c_str(), L"launcher", L"switches_reset_ac_did", L"") == L"nothing on",
              "Assetto Corsa without a copy: nothing written but the marker, counted as reset");
        // The start paths: a launch's settings (-ac, and Content Manager's copy of the ini) carry the ini's marker.
        const std::wstring launchIni = (dir / L"launch-ac.ini").wstring();
        check(launch_game_settings(ini, L"ac", launchIni) &&
                  ini_get(launchIni.c_str(), L"launcher", L"switches_reset_ac", L"") == L"1" &&
                  ini_get(launchIni.c_str(), L"dlss", L"on", L"?") == L"0",
              "a -ac launch after the reset: its settings carry [launcher] switches_reset_ac=1, DLSS off (the first "
              "copy's)");
        // 0.9.24: a partial copy of Assetto Corsa's (the headset menu writes only what it changes): the switches it
        // lacks are off in the -ac launch's settings, never the shown game's (ACC's, both on).
        WritePrivateProfileStringW(L"quad", L"sharpen_percent", L"30", acCopy.c_str());
        check(load_settings(ini).dlss.on && load_settings(ini).ownFg && launch_game_settings(ini, L"ac", launchIni) &&
                  ini_get(launchIni.c_str(), L"dlss", L"on", L"?") == L"0" &&
                  ini_get(launchIni.c_str(), L"experiment", L"framegen", L"?") == L"0",
              "a -ac launch from a partial copy, ACC shown with both on: both off in its settings");
        DeleteFileW(acCopy.c_str());
        WritePrivateProfileStringW(L"launcher", L"switches_reset_ac", nullptr, ini.c_str());
        check(launch_game_settings(ini, L"ac", launchIni) &&
                  ini_get(launchIni.c_str(), L"launcher", L"switches_reset_ac", L"") != L"1",
              "control: settings never reset carry no marker (Assetto Corsa's mod then counts neither switch)");
        DeleteFileW(launchIni.c_str());
    }
    // The Texture sharpening row (picture.cpp, the headset's page): not for Assetto Corsa, whose mod applies no mip bias;
    // kept for a mod's game declaring the service (its mod may apply it) and LMU.
    check(!texture_sharpening_row(::ac::kGame.features) && texture_sharpening_row(svc->features) &&
              texture_sharpening_row(::lmu::kGame.features),
          "Texture sharpening: hidden for Assetto Corsa, shown for a mod's service game and LMU");
    fs::remove_all(dir, ec);
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int upscaler_failures() {
    return failures;
}
