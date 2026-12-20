// Profiles: named sets of the ini keys that shape the picture and what it costs, to switch between in the
// launcher's Profiles pane or from the headset menu (live, as any other change). Shared by the layer and the
// launcher; pure ini file work.
//
// - The presets (Performance, Balanced, Quality) are built in, a set for each foveated mode, and set only the
//   resolution and the focus area's edge: the outer views, the focus density, the focus area's size, its corner
//   radius and its feather. They put the pixels in the centre: low outer views, a native or denser focus area.
//   Eye tracked, the area follows the eyes and can be small; fixed, it is larger (the eyes move off the centre)
//   and at most as dense. The rest of the settings stay as they are.
// - A saved profile is every key the launcher writes for the picture (the launcher's settings_profile), in
//   profiles\<name>.ini next to the launcher's ini. Not in one: the panels' places, the hotkeys, the OpenXR
//   layers and the launcher's own keys.
// - Using one writes its keys into the ini; [profiles] current names it, and it shows as changed once a key
//   differs (profile_matches).
// - Shared as text: "QVFR1:" and the profile in base64 (the launcher shares only what differs from the
//   defaults and takes in only the keys a profile of its own has: settings.h's share_profile, shared_profile).
#pragma once

#include <string>
#include <vector>

namespace simqvfr {

struct ProfileKey {
    std::wstring section, key, value;
    bool operator==(const ProfileKey&) const = default;
};

struct Profile {
    std::wstring name;
    std::vector<ProfileKey> keys;
    bool builtIn = false;
};

// The presets for eye tracked foveation, or for fixed.
std::vector<Profile> builtin_profiles(bool eyeTracked);
// What a preset sets, for the launcher ("Periphery 45%, focus density 110%, focus 35 × 35%"); empty for a saved profile.
std::wstring preset_summary(const Profile& profile);

// <the launcher's ini folder>\profiles.
std::wstring profiles_folder(const std::wstring& settingsIni);

// Per-game settings: each game keeps its own copy of the keys a profile holds (the launcher's settings_profile), in
// <the launcher's ini folder>\games\<game id>\sim-qvfr-<game id>.ini, with its [profiles] current. The launcher's ini
// holds the selected game's ([launcher] game); switching games stores it into that game's copy and loads the other's
// (launcher/settings.h). Each game's folder also holds its launches' logs (game_logs_folder).
// <the launcher's ini folder>\games: every game's folder is in it.
std::wstring game_settings_folder(const std::wstring& settingsIni);
// <the launcher's ini folder>\games\<game id>.
std::wstring game_data_folder(const std::wstring& settingsIni, const std::wstring& gameId);
std::wstring game_settings_file(const std::wstring& settingsIni, const std::wstring& gameId);
// <the launcher's ini folder>\games\<game id>\logs: the game's session logs, run folders, captures and dumps.
std::wstring game_logs_folder(const std::wstring& settingsIni, const std::wstring& gameId);
// Where an older Sim-QVFR kept a game's copy: <the launcher's ini folder>\games\<game id>.ini.
std::wstring legacy_game_settings_file(const std::wstring& settingsIni, const std::wstring& gameId);
// Each older copy (games\<id>.ini) without a new one is copied to games\<id>\sim-qvfr-<id>.ini. Copy only: the old
// file stays as it was (a backup, and what an older launcher still reads), nothing is deleted or overwritten.
// Returns how many were copied.
int migrate_game_settings(const std::wstring& settingsIni);
// Where a game's per-game keys are written (the headset menu, a running game): the launcher's ini while that game is
// the one it shows, else the game's own copy, so a change never lands in another game's settings.
std::wstring game_settings_target(const std::wstring& settingsIni, const std::wstring& gameId);
// The game the launcher shows: [launcher] game in `ini`, "ace" when it is unset or empty.
std::wstring launcher_game_id(const wchar_t* ini);
// The presets, then the saved profiles by name.
std::vector<std::wstring> profile_names(const std::wstring& folder);
// A preset by name is the one for the mode (`eyeTracked`: [quad] gaze).
bool load_profile(const std::wstring& folder, const std::wstring& name, Profile& profile, bool eyeTracked);
// A profile from a file by its path (any name), named `name`. False if it is missing or holds no keys.
bool load_profile_file(const std::wstring& file, const std::wstring& name, Profile& profile);
// Writes <folder>\<name>.ini afresh (the folder made if needed). False for a preset's name or a bad one.
bool save_profile(const std::wstring& folder, const Profile& profile);
bool delete_profile(const std::wstring& folder, const std::wstring& name);
// A name a saved profile can have: 1..40 characters, none a file name can't hold, not a preset's.
bool valid_profile_name(const std::wstring& name);
bool is_preset_name(const std::wstring& name);

// Writes the profile's keys into `ini`. False if a write failed.
bool apply_profile(const wchar_t* ini, const Profile& profile);
// Every key of the profile has its value in `ini` (in QVFR but eye_scale, its fallback alone).
bool profile_matches(const wchar_t* ini, const Profile& profile);
// [profiles] current: the profile last used (empty: none).
std::wstring current_profile(const wchar_t* ini);
bool set_current_profile(const wchar_t* ini, const std::wstring& name);

// "QVFR1:" + base64 of the profile as UTF-8 lines ("name", then "[section]" and "key=value" lines), and back.
// import_profile is false for anything else, or a profile without a valid name or keys.
std::string export_profile(const Profile& profile);
bool import_profile(const std::string& text, Profile& profile);

// Games whose DLSS and frame generation switches ([dlss] on, [experiment] framegen) became their own in a release
// (Assetto Corsa's, mod 0.9.22): `marker` the [launcher] key the launcher's one-time reset writes
// (launcher/settings.h reset_new_switches). Null: not such a game.
struct OwnSwitchesGame {
    const wchar_t* game;
    const wchar_t* marker;
};
const std::vector<OwnSwitchesGame>& own_switches_games();
const OwnSwitchesGame* own_switches_game(const std::wstring& gameId);
inline constexpr const wchar_t* kOwnSwitches[2][2] = {{L"dlss", L"on"}, {L"experiment", L"framegen"}};
// For such a game, each switch its copy `copy` doesn't hold (no copy at all, or a partial one) written 0 into `into`:
// a run copy made over the shown game's ini never carries that game's choice. Any other game: nothing written.
void own_switches_off_where_missing(const std::wstring& gameId, const std::wstring& copy, const std::wstring& into);

}  // namespace simqvfr
