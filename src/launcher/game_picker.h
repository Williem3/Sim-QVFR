// The nightly's games come as mods (docs/architecture/mod-manager-plan.md "Choosing games"): a core-only package has
// none, so the first start offers Sim-QVFR's own mods from the mods index (mod_update.h) to pick from, and Settings >
// Mods lists the ones not installed under "More games from Sim-QVFR". What is decided here, apart from the window:
// whether the picker shows and its rows (badges: found on this PC, used with the stable release). Taking a first-party
// mod out again is mod_update.h remove_first_party_mod.
#pragma once

#include <functional>
#include <set>
#include <string>
#include <vector>

#include "mod_update.h"

namespace simqvfr::launcher {

// The game ids a first-party mod covers ("scs": ats and ets2; the others: their own id).
std::vector<std::wstring> first_party_mod_games(const std::wstring& modId);

// Whether game `gameId` (one of Sim-QVFR's own games) has its mod among `installed` (first-party mod ids): a nightly's
// rail shows a game only then (SCS's mod brings ATS and ETS2).
bool game_has_installed_mod(const std::wstring& gameId, const std::set<std::wstring>& installed);

// The first-party mods in `modsFolder` (a folder named by a first-party id, with its mod.json).
std::set<std::wstring> installed_first_party_mods(const std::wstring& modsFolder);

// Whether the first start shows the picker: Show (no [mods] picked in `ini` and no first-party mod in `modsFolder`),
// Silent (no key, but mods are there: an install from before the picker; picked=1 is written, nothing shown) or No.
enum class PickerStart { No, Show, Silent };
PickerStart picker_start(const std::wstring& ini, const std::wstring& modsFolder);
// [mods] picked=1: the picker isn't shown again (after Install or Skip).
bool mark_picked(const std::wstring& ini);

// One mod the picker or More games offers.
struct PickerEntry {
    std::wstring id, title, description, version;
    std::vector<std::wstring> games;
    unsigned long long size = 0;
    bool found = false;   // one of its games is on this PC (the launcher's game detection)
    bool used = false;    // the earlier release was used with one of its games (`played`, else games\<id>.ini there)
    bool ticked = false;  // nothing is ticked at first (the first start's picker ticks the used ones: game_picker_ui.cpp)
    ModRelease release;   // the newest release this Sim-QVFR can run (mods index), fromIndex
    std::wstring needsNewer;  // set (and no release) when only a release for a newer Sim-QVFR exists
};
// The index's first-party mods not in `installed`, each with the newest release `core` can run (pick_mod_release);
// `found(gameId)` says whether a game is on this PC. `played`: the games the earlier release was used with, as the
// settings upgrade recorded them (settings_upgrade.h upgrade_played_games); none recorded: the games with a
// games\<id>.ini in `iniFolder` (a 1.2.x launcher made one for every game, so that says less).
// In the index's order. Mods with no release for this Sim-QVFR are kept, with needsNewer said.
std::vector<PickerEntry> picker_entries(const ModsIndex& index, const std::set<std::wstring>& installed,
                                        const std::wstring& core, const std::function<bool(const std::wstring&)>& found,
                                        const std::wstring& iniFolder, const std::vector<std::wstring>& played = {});
// The first start's picker: every used one that can be installed ticked; returns how many.
int select_used(std::vector<PickerEntry>& entries);
// "Select found games": every found one ticked (one that can't be installed stays unticked); returns how many.
int select_found(std::vector<PickerEntry>& entries);
// "12.3 MB", "540 KB".
std::wstring download_size(unsigned long long bytes);

}  // namespace simqvfr::launcher
