// Settings from an older Sim-QVFR (1.2.x, or a nightly from before this step) brought up to this one's, once, and the
// player told what moved. Nothing is overridden behind their back:
// - First a backup of sim-qvfr.ini and every game's copy (backup\settings-before-2.0 beside the ini).
// - Each game's own settings move to where this launcher keeps them (profiles.h migrate_game_settings; copies, never
//   over a newer copy).
// - A tuning value Sim-QVFR ships in the ini whose shipped value changed (kShippedChanges) takes the new one only while
//   the ini still holds the old shipped value exactly; a value someone changed is kept and listed.
// - Keys this release no longer reads stay where they are, so going back to the older release still has them.
// - What moved is written beside the backup (what-moved.ini for the launcher's notice, what-moved.txt to read) and
//   [launcher] settings_upgrade_note names that folder until the launcher has shown the notice.
// [launcher] settings_version marks an ini as done (the shipped ini has it, so a new install has nothing to upgrade).
// Settings > Import from Sim-QVFR 1.2 (import_settings) runs the same steps on another folder's settings.
#pragma once

#include <string>
#include <vector>

namespace simqvfr::launcher {

inline constexpr int kSettingsVersion = 2;

// A tuning key Sim-QVFR ships in sim-qvfr.ini whose shipped value changed: `before` (what the older release shipped)
// becomes `now`; any other value is the player's or a tester's and is kept.
struct ShippedChange {
    const wchar_t* section;
    const wchar_t* key;
    const wchar_t* before;
    const wchar_t* now;
    const wchar_t* label;  // what it is, for the notice (English; the launcher translates it)
};
const std::vector<ShippedChange>& shipped_changes();

struct SettingsUpgrade {
    bool ran = false;                  // this ini was upgraded now
    std::wstring backup;               // the backup's folder ("" when none was made)
    std::vector<std::wstring> games;   // the games whose own settings came along (ids)
    std::vector<std::wstring> played;  // the games the older release was used with (the one selected, the sessions')
    int profiles = 0;                  // saved profiles in profiles\ (kept as they are)
    struct Value {
        std::wstring section, key, label, was, now;
    };
    std::vector<Value> updated;  // shipped tuning updated to this release's value (was = the older shipped value)
    std::vector<Value> kept;     // shipped tuning someone changed: kept (was = theirs, now = what this release ships)
    std::wstring error;          // what went wrong (the ini is then left as it was, no version written)
};

// The ini's [launcher] settings_version (0: none, an ini from before 2.0).
int settings_version(const std::wstring& ini);

// The upgrade, once (settings_version below kSettingsVersion): `backup` false skips the backup (an import has made its
// own). Returns what it did (ran false: nothing to do).
SettingsUpgrade upgrade_settings(const std::wstring& ini, bool backup = true);

// The lines a log gets: "settings upgrade: ..." (none when it didn't run).
std::vector<std::wstring> upgrade_lines(const SettingsUpgrade& upgrade);

// Whether `folder` holds a Sim-QVFR's settings (its sim-qvfr.ini).
bool settings_folder(const std::wstring& folder);

// Settings > Import from Sim-QVFR 1.2: `from`'s sim-qvfr.ini, profiles\, each game's copy and sessions\ into the ini's
// folder, after a backup of the ones there (backup\settings-before-import-<time>). The ini's own [mods] and [mod_*]
// sections (mods picked and approved, their settings) stay. Then the upgrade runs on what came in. False with `error`
// when nothing was copied.
bool import_settings(const std::wstring& ini, const std::wstring& from, SettingsUpgrade& out, std::wstring& error);

// The notice the launcher has yet to show: what the last upgrade or import wrote (ran false: none pending).
SettingsUpgrade pending_upgrade_note(const std::wstring& ini);
// The notice was shown.
void clear_upgrade_note(const std::wstring& ini);

// The games the older release was used with, as the upgrade recorded them ([launcher] settings_upgrade_games).
std::vector<std::wstring> upgrade_played_games(const std::wstring& ini);

}  // namespace simqvfr::launcher
