// launcher_state_test: the game tabs, per-game settings and folders, and settings from an older Sim-QVFR.
#include "common.h"

namespace launcher_state_test_impl {

// The game tabs (game_tabs.h; the Games pane): the hidden list, the colours as text, HSV, readable accents, and the
// settings keeping both launcher-wide.
void game_tabs_checks() {
    // [launcher] launch_counts: the tray menu's Run entries, the most launched first (tray.cpp).
    check(launch_count(L"", L"lmu") == 0 && launch_count(L"lmu:12, ACE:3", L"ace") == 3 &&
              launch_count(L"lmu:x,acc:-2", L"lmu") == 0 && launch_count(L"lmu:x,acc:-2", L"acc") == 0,
          "launch counts: read by id (any case); a bad or missing number counts 0");
    check(with_launch_counted(L"", L"LMU") == L"lmu:1" && with_launch_counted(L"lmu:1", L"ace") == L"lmu:1,ace:1" &&
              with_launch_counted(L"lmu:1,ace:1", L"lmu") == L"lmu:2,ace:1" &&
              with_launch_counted(L"lmu:junk,ace:4", L"ace") == L"ace:5",
          "launch counts: counted one up, new ids added at 1, bad pairs dropped");
    check(most_launched(L"ace:2,lmu:9", {L"acc", L"ace", L"lmu", L"ats", L"ets2", L"rf2"}, 5) ==
                  std::vector<std::wstring>{L"lmu", L"ace", L"acc", L"ats", L"ets2"} &&
              most_launched(L"", {L"acc", L"ace"}, 5) == std::vector<std::wstring>{L"acc", L"ace"},
          "launch counts: the most launched first, at most 5; the rest (none launched) in the given order");
    // The rail: a game shown by default (installed, or an approved mod's) unless hidden; any other only when shown.
    check(rail_shows(true, L"", L"", L"idgame") && !rail_shows(true, L"idgame", L"", L"idgame") &&
              !rail_shows(false, L"", L"", L"idgame") && rail_shows(false, L"", L"idgame", L"idgame") &&
              !rail_shows(false, L"idgame", L"", L"idgame"),
          "game tabs: an approved mod's game is in the rail unless hidden; an unapproved one only when shown");
    check(!game_hidden(L"", L"ace") && game_hidden(L"acc, xplane", L"xplane") && game_hidden(L"ACC", L"acc") &&
              !game_hidden(L"acc", L"ace"),
          "game tabs: the hidden list (commas, spaces, any case)");
    check(with_game_hidden(L"", L"acc", true) == L"acc" && with_game_hidden(L"acc", L"xplane", true) == L"acc,xplane" &&
              with_game_hidden(L"acc,xplane", L"acc", false) == L"xplane" && with_game_hidden(L"acc", L"acc", true) == L"acc",
          "game tabs: hiding and showing, no duplicates");
    uint32_t rgb = 0;
    check(parse_color(L"#1A2b3C", rgb) && rgb == 0x1a2b3c && parse_color(L"00ff00", rgb) && rgb == 0x00ff00 &&
              !parse_color(L"12345", rgb) && !parse_color(L"zzzzzz", rgb) && color_text(0x0a0b0c) == L"0A0B0C",
          "game tabs: colours as RRGGBB text");
    check(hsv_rgb(0, 1, 1) == 0xff0000 && hsv_rgb(120, 1, 1) == 0x00ff00 && hsv_rgb(240, 1, 1) == 0x0000ff &&
              hsv_rgb(0, 0, 1) == 0xffffff && hsv_rgb(77, 0.4f, 0) == 0,
          "game tabs: HSV to RGB");
    bool round = true;
    for (const uint32_t c : {0xd2691eu, 0x3dd6c6u, 0x7f00ffu, 0x808080u}) {
        float h = 0, s = 0, v = 0;
        rgb_hsv(c, h, s, v);
        const uint32_t back = hsv_rgb(h, s, v);
        for (int shift = 0; shift <= 16; shift += 8)
            round &= std::abs(static_cast<int>((back >> shift) & 0xff) - static_cast<int>((c >> shift) & 0xff)) <= 1;
    }
    check(round, "game tabs: RGB to HSV and back");
    bool readable = true, fillKept = true, textOnFill = true;
    for (const uint32_t c : {0xffff00u, 0xffffffu, 0x000000u, 0x00ffffu, 0x1010a0u, 0xff5f57u, 0x808080u})
        for (const bool dark : {false, true}) {
            const AccentColors a = accent_from(c, dark);
            readable &= contrast(a.accent, dark ? 0x1c1c1e : 0xf2f2f5) >= 3.0 && a.ring == a.accent;
            fillKept &= a.fill == c;
            textOnFill &= contrast(a.onAccent, a.fill) >= contrast(a.onAccent ^ 0xffffffu, a.fill);
        }
    check(readable, "game tabs: an accent from any colour reads against the window (3:1), light and dark");
    check(fillKept && textOnFill, "game tabs: the fill is the colour picked, with the better of black and white on it");

    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-game-tabs-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    Settings s;
    s.hiddenGames = L"acc";
    s.gameColors[L"xplane"] = 0x7f00ff;
    save_settings(ini, s);
    Settings back = load_settings(ini);
    check(back.hiddenGames == L"acc" && back.gameColors.size() == 1 && back.gameColors[L"xplane"] == 0x7f00ff,
          "game tabs: hidden games and colours round-trip");
    back.gameColors.clear();
    save_settings(ini, back);
    wchar_t value[16] = {};
    GetPrivateProfileStringW(L"launcher", L"color_xplane", L"gone", value, 16, ini.c_str());
    check(std::wstring(value) == L"gone" && load_settings(ini).gameColors.empty(), "game tabs: the default colour back removes the key");
    back.gameColors[L"ace"] = 0x123456;
    save_settings(ini, back);
    const Profile p = settings_profile(load_settings(ini), L"x");
    check(std::none_of(p.keys.begin(), p.keys.end(), [](const ProfileKey& k) { return k.section == L"launcher"; }),
          "game tabs: launcher-wide, never in a profile or a game's own settings");
    WritePrivateProfileStringW(L"launcher", L"game", L"ace", ini.c_str());
    switch_game_settings(ini, L"ace", L"xplane");
    const Settings after = load_settings(ini);
    check(after.hiddenGames == L"acc" && after.gameColors.count(L"ace") == 1, "game tabs: switching games keeps them");
    // Runtime composition (native_quad_views): auto (1) by default, read so from an ini without the key (one from
    // before the setting). No control any more: an off the old card saved reads as auto once, a hand-set value after
    // that is kept.
    {
        const std::wstring old = (dir / L"before-native.ini").wstring();
        WritePrivateProfileStringW(L"experiment", L"periphery_scale", L"40", old.c_str());
        check(Settings{}.nativeQuad == 1 && load_settings(old).nativeQuad == 1,
              "runtime composition: auto by default, also for an ini from before the setting");
        WritePrivateProfileStringW(L"experiment", L"native_quad_views", L"0", old.c_str());  // the old card's off
        check(load_settings(old).nativeQuad == 1, "runtime composition: the old card's off reads as auto");
        save_settings(old, load_settings(old));
        check(GetPrivateProfileIntW(L"experiment", L"native_quad_views", -1, old.c_str()) == 1 &&
                  GetPrivateProfileIntW(L"launcher", L"native_quad_reset", -1, old.c_str()) == 1,
              "runtime composition: saved as auto, the reset marked done");
        WritePrivateProfileStringW(L"experiment", L"native_quad_views", L"0", old.c_str());  // set by hand afterwards
        Settings kept = load_settings(old);
        check(kept.nativeQuad == 0, "runtime composition: a hand-set off after the reset is kept");
        save_settings(old, kept);
        check(load_settings(old).nativeQuad == 0, "runtime composition: and saved back as it was");
    }
    fs::remove_all(dir, ec);
}

// Per-game settings (settings.h store/restore/seed/switch_game_settings, profiles.h game_settings_target): an update
// starts every game from the settings in use, then each game's changes stay its own; the shared keys stay shared.
void per_game_settings_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-per-game-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    // A user's ini before the update: one set of settings, ACE selected, no games folder.
    Settings before;
    before.inner = 160;
    before.outer = 45;
    save_settings(ini, before);
    WritePrivateProfileStringW(L"launcher", L"game", L"ace", ini.c_str());
    WritePrivateProfileStringW(L"menu", L"yaw", L"7", ini.c_str());
    set_current_profile(ini.c_str(), L"Balanced");
    const std::string untouched = read_text(ini);

    std::size_t count = 0;
    games::all_games(count);
    check(seed_game_settings(ini) == static_cast<int>(count), "per-game: the first start after the update makes a copy for every game");
    const std::string afterSeed = read_text(ini);
    check(afterSeed == untouched, "per-game: seeding leaves the ini as it was (nothing changes for the user)");
    bool replicated = true;
    for (const wchar_t* id : {L"ace", L"acc", L"xplane"}) {
        const std::wstring copy = game_settings_file(ini, id);
        replicated &= ini_int(copy, L"experiment", L"focus_density") == 160 && ini_int(copy, L"experiment", L"periphery_scale") == 45 &&
                      current_profile(copy.c_str()) == L"Balanced";
    }
    check(replicated, "per-game: every game's copy holds the settings in use, and the profile in use");
    check(ini_int(game_settings_file(ini, L"xplane"), L"menu", L"yaw") == -1 &&
              ini_int(game_settings_file(ini, L"xplane"), L"launcher", L"game") == -1,
          "per-game: a copy holds no shared keys ([menu], [launcher])");
    check(seed_game_settings(ini) == 0, "per-game: seeding again makes nothing (existing copies are kept)");

    // ACE -> X-Plane: X-Plane starts from the replicated values; a change there stays X-Plane's.
    check(switch_game_settings(ini, L"ace", L"xplane"), "per-game: switching ACE -> X-Plane works");
    WritePrivateProfileStringW(L"launcher", L"game", L"xplane", ini.c_str());
    check(load_settings(ini).inner == 160, "per-game: X-Plane's first values are the replicated ones");
    Settings x = load_settings(ini);
    x.inner = 100;
    x.objectDetail = 50;
    save_settings(ini, x);
    set_current_profile(ini.c_str(), L"Performance");
    check(switch_game_settings(ini, L"xplane", L"ace"), "per-game: switching X-Plane -> ACE works");
    WritePrivateProfileStringW(L"launcher", L"game", L"ace", ini.c_str());
    const Settings ace = load_settings(ini);
    check(ace.inner == 160 && ace.outer == 45, "per-game: back on ACE, its 160% inner is as it was (X-Plane's 100% stayed X-Plane's)");
    check(current_profile(ini.c_str()) == L"Balanced", "per-game: ACE's profile in use comes back with it");
    check(ini_int(ini, L"menu", L"yaw") == 7, "per-game: shared keys ([menu]) aren't swapped");
    check(switch_game_settings(ini, L"ace", L"xplane"), "per-game: and back to X-Plane");
    const Settings xBack = load_settings(ini);
    check(xBack.inner == 100 && xBack.objectDetail == 50 && current_profile(ini.c_str()) == L"Performance",
          "per-game: X-Plane's own 100% inner, 50% object detail and profile come back");
    WritePrivateProfileStringW(L"launcher", L"game", L"xplane", ini.c_str());

    // A game without a copy (a new game in an update): it starts from the values in use.
    DeleteFileW(game_settings_file(ini, L"acc").c_str());
    check(switch_game_settings(ini, L"xplane", L"acc") && load_settings(ini).inner == 100 &&
              ini_int(game_settings_file(ini, L"acc"), L"experiment", L"focus_density") == 100,
          "per-game: a game without a copy starts from the settings in use, and gets its copy");
    WritePrivateProfileStringW(L"launcher", L"game", L"acc", ini.c_str());

    // A copy older than a setting (ACE's, saved before [quad] sharpen_percent): switching to it gives that setting its
    // default, not the value the last game left in the ini; the last game keeps its own.
    WritePrivateProfileStringW(L"quad", L"sharpen_percent", nullptr, game_settings_file(ini, L"ace").c_str());
    Settings sharp = load_settings(ini);
    sharp.sharpen = 100;
    save_settings(ini, sharp);
    check(switch_game_settings(ini, L"acc", L"ace") && load_settings(ini).sharpen == 0 && load_settings(ini).inner == 160,
          "per-game: a setting newer than the game's copy comes back at its default (ACC's 100% sharpening stays ACC's)");
    check(switch_game_settings(ini, L"ace", L"acc") && load_settings(ini).sharpen == 100,
          "per-game: and ACC's own 100% sharpening comes back with it");

    // The headset menu's writes (game_settings_target): the launcher's ini only for the game it shows.
    check(game_settings_target(ini, L"acc") == ini, "per-game: the game the launcher shows writes to the launcher's ini");
    check(game_settings_target(ini, L"ace") == game_settings_file(ini, L"ace"),
          "per-game: another game (running while the launcher shows this one) writes to its own copy");
    const std::wstring fresh = (dir / L"fresh.ini").wstring();
    WritePrivateProfileStringW(L"experiment", L"mode", L"views4", fresh.c_str());
    check(game_settings_target(fresh, L"ace") == fresh && game_settings_target(fresh, L"xplane") == game_settings_file(fresh, L"xplane"),
          "per-game: an ini without [launcher] game means ACE, as the launcher reads it");

    // The launcher's -<game id> (launch_game_settings): -ace while the launcher shows ACC launches with ACE's own
    // settings and [launcher] game=ace in the launch's copy; the ini and the games' copies stay as they are.
    const std::string iniBefore = read_text(ini), aceBefore = read_text(game_settings_file(ini, L"ace"));
    const std::wstring launch = (dir / L"launch.ini").wstring();
    check(launch_game_settings(ini, L"ace", launch) && load_settings(launch).inner == 160 && load_settings(launch).sharpen == 0 &&
              launcher_game_id(launch.c_str()) == L"ace" && ini_int(launch, L"menu", L"yaw") == 7,
          "per-game: -ace launches with ACE's own settings, ACE as its game, the shared keys kept");
    check(read_text(ini) == iniBefore && read_text(game_settings_file(ini, L"ace")) == aceBefore,
          "per-game: -ace writes nothing to the launcher's ini or ACE's copy");
    check(launch_game_settings(ini, L"acc", launch) && load_settings(launch).sharpen == 100 &&
              launcher_game_id(launch.c_str()) == L"acc",
          "per-game: -acc, the game the launcher shows, launches with the ini's own settings");
    DeleteFileW(game_settings_file(ini, L"lmu").c_str());
    check(launch_game_settings(ini, L"lmu", launch) && launcher_game_id(launch.c_str()) == L"lmu" &&
              GetFileAttributesW(game_settings_file(ini, L"lmu").c_str()) == INVALID_FILE_ATTRIBUTES,
          "per-game: -lmu without a copy launches from the settings in use and makes no copy");
    fs::remove_all(dir, ec);
}

// Per-game folders (profiles.h game_settings_file, game_logs_folder, migrate_game_settings): each game's copy is
// games\<id>\sim-qvfr-<id>.ini and its logs games\<id>\logs; an older launcher's games\<id>.ini is copied there once,
// and nothing is deleted or overwritten.
void per_game_folder_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-per-game-folder-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"games");
    const std::wstring ini = (dir / L"sim-qvfr.ini").wstring();
    WritePrivateProfileStringW(L"launcher", L"game", L"ats", ini.c_str());

    check(fs::path(game_settings_file(ini, L"ats")) == dir / L"games" / L"ats" / L"sim-qvfr-ats.ini",
          "per-game folder: a game's copy is games\\<id>\\sim-qvfr-<id>.ini");
    check(fs::path(game_logs_folder(ini, L"ats")) == dir / L"games" / L"ats" / L"logs",
          "per-game folder: a game's logs are games\\<id>\\logs");
    check(fs::path(legacy_game_settings_file(ini, L"ats")) == dir / L"games" / L"ats.ini",
          "per-game folder: the older copy was games\\<id>.ini");

    // Before the update: ATS and ACE have older copies; ACE already has a new one too (written by a newer launcher).
    const std::wstring oldAts = legacy_game_settings_file(ini, L"ats"), oldAce = legacy_game_settings_file(ini, L"ace");
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"140", oldAts.c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"120", oldAce.c_str());
    fs::create_directories(dir / L"games" / L"ace");
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"90", game_settings_file(ini, L"ace").c_str());
    // Not a game's copy: a preset's name, and a folder.
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"1", (dir / L"games" / L"Balanced.ini").c_str());
    const std::string atsBefore = read_text(oldAts);

    check(migrate_game_settings(ini) == 1, "per-game folder: only the copy without a new one is moved over");
    check(ini_int(game_settings_file(ini, L"ats"), L"experiment", L"focus_density") == 140,
          "per-game folder: ATS's new copy holds its old settings");
    check(read_text(oldAts) == atsBefore, "per-game folder: the old copy is kept as it was (a backup)");
    check(ini_int(game_settings_file(ini, L"ace"), L"experiment", L"focus_density") == 90,
          "per-game folder: a new copy already there is never overwritten");
    check(!fs::exists(dir / L"games" / L"Balanced" / L"sim-qvfr-Balanced.ini"),
          "per-game folder: a preset's name isn't taken for a game");
    check(migrate_game_settings(ini) == 0, "per-game folder: migrating again copies nothing");

    // Seeding migrates first: a game with an older copy keeps its own settings, not the ones in use.
    fs::remove(game_settings_file(ini, L"ats"), ec);
    Settings inUse;
    inUse.inner = 100;
    save_settings(ini, inUse);
    seed_game_settings(ini);
    check(ini_int(game_settings_file(ini, L"ats"), L"experiment", L"focus_density") == 140,
          "per-game folder: seeding after an update keeps a game's older copy (copied over, not reseeded)");
    fs::remove_all(dir, ec);
}

// Settings from an older Sim-QVFR (settings_upgrade.h): a 1.2.x folder is backed up, each game's settings move, a
// shipped tuning value moves only while it is the old shipped one, what moved is recorded for the notice, it runs once,
// and an import from another folder keeps this folder's mods and backs up what was here.
void settings_upgrade_checks() {
    const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-settings-upgrade-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    // A 1.2.4 folder: LMU selected (its settings in the ini), ACC and ATS with older copies, a profile, ACC's session.
    const fs::path old = dir / L"old";
    fs::create_directories(old / L"games");
    fs::create_directories(old / L"profiles");
    fs::create_directories(old / L"sessions");
    const std::wstring oldIni = (old / L"sim-qvfr.ini").wstring();
    WritePrivateProfileStringW(L"launcher", L"game", L"lmu", oldIni.c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"130", oldIni.c_str());
    WritePrivateProfileStringW(L"experiment", L"lmu_dlss_glow_low_x10000", L"100", oldIni.c_str());   // 1.2.4's shipped
    WritePrivateProfileStringW(L"experiment", L"lmu_dlss_glow_high_x10000", L"250", oldIni.c_str());  // a tester's
    WritePrivateProfileStringW(L"experiment", L"views4_callers", L"init,draw", oldIni.c_str());        // no longer read
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"140", (old / L"games" / L"acc.ini").c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"150", (old / L"games" / L"ats.ini").c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"90", (old / L"profiles" / L"Mine.ini").c_str());
    WritePrivateProfileStringW(L"session", L"game", L"acc", (old / L"sessions" / L"session-20261101-100000.ini").c_str());
    WritePrivateProfileStringW(L"session", L"fps", L"72", (old / L"sessions" / L"session-20261101-100000.ini").c_str());
    const fs::path upgraded = dir / L"upgraded";
    fs::copy(old, upgraded, fs::copy_options::recursive, ec);
    const std::wstring ini = (upgraded / L"sim-qvfr.ini").wstring();

    check(settings_version(ini) == 0, "settings upgrade: a 1.2.x ini has no settings_version");
    const SettingsUpgrade u = upgrade_settings(ini);
    check(u.ran && u.error.empty(), "settings upgrade: a 1.2.x ini is upgraded");
    check(settings_version(ini) == kSettingsVersion, "settings upgrade: settings_version written");
    check(fs::path(u.backup) == upgraded / L"backup" / L"settings-before-2.0", "settings upgrade: the backup is backup\\settings-before-2.0");
    check(ini_int((fs::path(u.backup) / L"sim-qvfr.ini").wstring(), L"experiment", L"lmu_dlss_glow_low_x10000") == 100,
          "settings upgrade: the backup holds the ini as it was");
    check(fs::exists(fs::path(u.backup) / L"games" / L"acc.ini"), "settings upgrade: the backup holds each game's copy");
    check(ini_int(game_settings_file(ini, L"acc"), L"experiment", L"focus_density") == 140 &&
              ini_int(game_settings_file(ini, L"ats"), L"experiment", L"focus_density") == 150,
          "settings upgrade: each game's older copy moved to games\\<id>\\sim-qvfr-<id>.ini");
    check(ini_int(ini, L"experiment", L"focus_density") == 130, "settings upgrade: the selected game's settings stay in the ini");
    const auto has = [](const std::vector<std::wstring>& list, const wchar_t* id) {
        return std::find(list.begin(), list.end(), std::wstring(id)) != list.end();
    };
    check(u.games.size() == 3 && u.games.front() == L"lmu" && has(u.games, L"acc") && has(u.games, L"ats"),
          "settings upgrade: the games that came along: the selected one first, then the moved copies");
    check(ini_int(ini, L"experiment", L"lmu_dlss_glow_low_x10000") == 500,
          "settings upgrade: a shipped tuning value never changed takes this release's");
    check(ini_int(ini, L"experiment", L"lmu_dlss_glow_high_x10000") == 250, "settings upgrade: a changed tuning value is kept");
    check(u.updated.size() == 1 && u.updated[0].key == L"lmu_dlss_glow_low_x10000" && u.updated[0].was == L"100" &&
              u.updated[0].now == L"500",
          "settings upgrade: the update is listed with both values");
    check(u.kept.size() == 1 && u.kept[0].key == L"lmu_dlss_glow_high_x10000" && u.kept[0].was == L"250" && u.kept[0].now == L"100",
          "settings upgrade: the kept value is listed with what this release ships");
    check(ini_get(ini.c_str(), L"experiment", L"views4_callers") == L"init,draw",
          "settings upgrade: a key this release no longer reads stays (going back still has it)");
    check(u.profiles == 1 && fs::exists(upgraded / L"profiles" / L"Mine.ini"), "settings upgrade: saved profiles counted and kept");
    check(u.played.size() == 2 && has(u.played, L"lmu") && has(u.played, L"acc"),
          "settings upgrade: used with the selected game and the session history's");
    check(upgrade_played_games(ini).size() == 2, "settings upgrade: the games used are kept for the game picker");

    const SettingsUpgrade note = pending_upgrade_note(ini);
    check(note.ran && note.backup == u.backup && note.games == u.games && note.profiles == 1 && note.updated.size() == 1 &&
              note.kept.size() == 1 && note.kept[0].was == L"250" && !note.updated[0].label.empty(),
          "settings upgrade: the notice reads back what moved");
    check(fs::exists(fs::path(u.backup) / L"what-moved.txt"), "settings upgrade: what moved, to read, beside the backup");
    const std::vector<std::wstring> lines = upgrade_lines(u);
    check(std::any_of(lines.begin(), lines.end(), [](const std::wstring& l) { return l.find(L"updated [experiment] lmu_dlss_glow_low_x10000 100 -> 500") != std::wstring::npos; }),
          "settings upgrade: the log says what was updated");
    clear_upgrade_note(ini);
    check(!pending_upgrade_note(ini).ran, "settings upgrade: the notice shows once");
    check(!upgrade_settings(ini).ran, "settings upgrade: runs once");

    // A fresh ini (the shipped one has settings_version): nothing to upgrade, no backup.
    const fs::path fresh = dir / L"fresh";
    fs::create_directories(fresh);
    const std::wstring freshIni = (fresh / L"sim-qvfr.ini").wstring();
    WritePrivateProfileStringW(L"launcher", L"settings_version", L"2", freshIni.c_str());
    WritePrivateProfileStringW(L"mods", L"picked", L"1", freshIni.c_str());
    WritePrivateProfileStringW(L"mod_acc", L"example_setting", L"50", freshIni.c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_density", L"100", freshIni.c_str());
    check(!upgrade_settings(freshIni).ran && !fs::exists(fresh / L"backup"), "settings upgrade: a fresh ini has nothing to upgrade");

    // Import into it from the 1.2.4 folder: ours backed up, our mods kept, theirs upgraded.
    SettingsUpgrade imported;
    std::wstring error;
    check(!import_settings(freshIni, fresh.wstring(), imported, error), "settings import: not from its own folder");
    check(!import_settings(freshIni, (dir / L"nowhere").wstring(), imported, error), "settings import: not from a folder with no ini");
    check(import_settings(freshIni, old.wstring(), imported, error) && imported.ran, "settings import: from a 1.2.x folder");
    check(ini_int((fs::path(imported.backup) / L"sim-qvfr.ini").wstring(), L"experiment", L"focus_density") == 100,
          "settings import: what was here is backed up first");
    check(ini_int(freshIni, L"experiment", L"focus_density") == 130, "settings import: the earlier settings are in use");
    check(ini_int(freshIni, L"mods", L"picked") == 1 && ini_int(freshIni, L"mod_acc", L"example_setting") == 50,
          "settings import: this folder's mods sections stay");
    check(ini_int(game_settings_file(freshIni, L"acc"), L"experiment", L"focus_density") == 140,
          "settings import: each game's copy comes along");
    check(ini_int(freshIni, L"experiment", L"lmu_dlss_glow_low_x10000") == 500 && settings_version(freshIni) == kSettingsVersion,
          "settings import: a 1.2.x ini is upgraded as it comes in");
    check(fs::exists(fresh / L"sessions" / L"session-20261101-100000.ini") && fs::exists(fresh / L"profiles" / L"Mine.ini"),
          "settings import: session history and profiles come along");
    check(ini_int(oldIni, L"experiment", L"lmu_dlss_glow_low_x10000") == 100, "settings import: the other folder is left as it was");
    check(pending_upgrade_note(freshIni).ran, "settings import: what moved is shown");

    // The game picker: the games used are ticked, others not, one that can't be installed not.
    std::vector<PickerEntry> entries(3);
    entries[0].id = L"lmu";
    entries[0].used = true;
    entries[0].release.tag = L"lmu-v1";
    entries[1].id = L"acc";
    entries[1].used = true;  // no release for this Sim-QVFR
    entries[2].id = L"rf2";
    entries[2].release.tag = L"rf2-v1";
    check(select_used(entries) == 1 && entries[0].ticked && !entries[1].ticked && !entries[2].ticked,
          "game picker: the games used are ticked first");
    fs::remove_all(dir, ec);
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int game_settings_failures() {
    return failures;
}

}  // namespace launcher_state_test_impl
