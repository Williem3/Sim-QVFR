// The launcher's view of the installed game mods (docs/architecture/mod-manager-plan.md phase 5): each
// <package>\mods\<id>\mod.json, its optional settings.json, and what the core's trust check (mod_api/mod_trust.h) will
// decide for it, offline and online. The launcher never loads a mod's DLL: it reads these files and hashes the DLL.
//
// settings.json (schema version 1):
//   { "settings": [ { "key": "glare", "type": "toggle", "label": "Glare", "help": "...", "default": true },
//                   { "key": "mode", "type": "choice", "label": "Mode", "default": "fast",
//                     "options": [ { "value": "fast", "label": "Fast" }, { "value": "fine", "label": "Fine" } ] },
//                   { "key": "strength", "type": "slider", "label": "Strength", "default": 0.5,
//                     "min": 0, "max": 1, "step": 0.05, "unit": "" } ] }
// Values go to [mod_<id>] <key> of sim-qvfr.ini (toggle: 1 or 0; choice: the option's value; slider: the number, on its
// step), which every launch passes to the game. Up to kModSettingsMax entries; a choice has 2 to kModChoiceOptions options (more than 4: a pop-up
// button in place of the segmented control); a slider
// min < max, a step > 0 and at most kModSliderSteps steps, a unit of up to 8 characters.
//
// Added to version 1 (a file using only the three types above reads as before):
//   { "type": "section", "label": "Look", "help": "what the group is for", "collapsed": false }
//       a heading over the entries after it, up to the next section; collapsible (closed at first with "collapsed").
//   { "type": "preset", "key": "quality", "label": "Quality", "options": [ { "value": "low", "label": "Low",
//         "set": { "samples": 4, "glare": false } }, ... ] }
//       2 to 4 options, each setting other entries at once; shows Custom when the values match none. Not stored.
//   { "type": "number", "key": "delay", "label": "Delay", "min": 0, "max": 250, "step": 0.5, "unit": " ms",
//     "integer": false, "default": 12.5 }  an exact value typed in (no step limit; step defaults to 1, or 0.01).
//   { "type": "text", "label": "About", "text": "static words" }  or, with "status": true and a "key", the line the
//       mod writes to its status.json (mod_status.hpp) under that key, re-read while the launcher runs.
//   { "type": "image", "file": "diagram.png", "caption": "..." }  a PNG of the mod's folder (kModImageBytes,
//       kModImageSide), shown at most kModImageShownH high.
//   A section also takes "id" (a name its mod's layout.json places it by) and "tab" ("picture", "headset" or "game",
//   the default): on a game the mod doesn't add, each section is a card of its own on that tab, headed "From <mod>".
//
// layout.json (a mod's own game only, the one its mod.json adds with an "exe"): the game's tabs after Overview, up to
// kModPagesMax, each named, marked ("icon": square, circle, diamond, ring; "color": blue, red, green, orange, yellow)
// and a list of cards: Sim-QVFR's by id (core_cards.h) or the mod's sections by their "id".
//   { "pages": [ { "id": "look", "label": "Look", "icon": "square", "color": "blue",
//                  "cards": [ { "core": "resolution" }, { "mod": "look" } ] } ] }
// The Game tab is always Sim-QVFR's own (launch checks, racing online, getting help, CPU, diagnostics, layers): a layout
// never holds its cards, nor removes it. Without a layout.json a mod's game has the default (Picture, Headset).
//   Any entry: "tooltip" (shown on hover), "show_if" / "enable_if": { "key": "<a toggle, choice, slider or number>",
//       and one of "equals": v, "not_equals": v, "in": [v, ...], "above": n, "below": n } (a section's applies to its
//       entries too).
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "../mod_api/mod_settings.h"
#include "../mod_api/mod_trust.h"

namespace simqvfr::launcher {

// settings.json's entries and their values in the ini: mod_api/mod_settings.h, shared with the core's headset menu.
using mod_api::kModChoiceOptions;
using mod_api::kModNumberSteps;
using mod_api::kModPresetSets;
using mod_api::kModSettingsMax;
using mod_api::kModSliderSteps;
using mod_api::ModCondition;
using mod_api::ModOption;
using mod_api::ModSetting;
using mod_api::ModValues;
using mod_api::apply_mod_preset;
using mod_api::mod_condition_met;
using mod_api::mod_condition_text;
using mod_api::mod_number_text;
using mod_api::mod_preset_selected;
using mod_api::mod_setting_enabled;
using mod_api::mod_setting_shown;
using mod_api::mod_setting_value;
using mod_api::mod_slider_value;
using mod_api::mod_value_text;
using mod_api::mod_values;
using mod_api::parse_mod_settings;
using mod_api::valid_mod_name;
using mod_api::write_mod_setting;

inline constexpr int kModsMax = 8;
inline constexpr unsigned kModImageBytes = 512 * 1024;
inline constexpr unsigned kModImageSide = 1024;
inline constexpr float kModImageShownH = 200;
inline constexpr size_t kModStatusBytes = 16 * 1024;
inline constexpr size_t kModStatusLine = 160;
inline constexpr int kModPagesMax = 5;        // a layout's tabs: in the Picture and Headset tabs' places, and 3 more
inline constexpr int kModPageCards = 16;      // the cards of one tab, at most
inline constexpr size_t kModPageLabel = 16;   // a tab's name, at most


// layout.json: a tab of a mod's own game, and its cards.
struct ModCardRef {
    bool core = false;  // one of Sim-QVFR's (core_cards.h), else a section of the mod's settings.json
    std::string id;
    bool operator==(const ModCardRef&) const = default;
};
struct ModPage {
    std::string id;
    std::wstring label;
    int icon = 0;   // 0 a square (the Picture tab's), 1 a circle (the Headset tab's), 2 a diamond, 3 a ring
    int color = 0;  // 0 blue (Picture's), 1 red (Headset's), 2 green, 3 orange, 4 yellow
    std::vector<ModCardRef> cards;
    bool operator==(const ModPage&) const = default;
};

struct ModEntry {
    std::wstring id;       // its folder's name, and mod.json's id
    std::wstring folder;   // <mods>\<id>
    std::wstring name, author, version;
    std::wstring dll;      // its file name
    std::wstring source;   // its source code (an https link; required of a mod not made by Sim-QVFR)
    std::wstring license;  // its source's licence (an SPDX id: "MIT", "GPL-3.0-only"; required with source)
    std::wstring dllPath;  // <folder>\<dll>
    std::wstring sdk;      // the SDK it was built with (mod.json "sdk", stamped by SqvfrMod.cmake); empty: unknown
    // The oldest Sim-QVFR it needs (mod.json "minSimQvfr", a version such as "2.0.0"); empty: any
    // with its ABI. The launcher won't add or update to a mod that needs a newer Sim-QVFR than it is.
    std::wstring minSimQvfr;
    // A community mod's own releases (mod.json "updates"): its GitHub repository ("owner/name") and the name of its
    // release asset with one "*" for the version ("community-demo-beta-*.zip"); `updatesPrerelease`: pre-releases
    // count too. Empty repo: none (a first-party mod's come from Sim-QVFR's own releases). `updatesProblem`: why the
    // block in its mod.json was left out.
    std::wstring updatesRepo, updatesAsset, updatesProblem;
    bool updatesPrerelease = false;
    int abi = 0;           // the mod ABI it says it uses (mod.json "abi"); 0: unknown
    // mod.json "patchesGameCode": true: it changes the game's own code or memory, not only what the game asks of the
    // API. It never runs while a game's anti-cheat runs (no Allow online), and is never curated (mod_trust.h).
    bool patchesGameCode = false;
    // mod.json "experimental": true (appended 2026-12-08, optional; older launchers ignore it): the mod and the games it
    // adds are marked Experimental (its row in Settings > Mods, its game's card on the Game tab). Anything but true: false.
    bool experimental = false;
    std::vector<std::wstring> games;  // the games it covers (their ids)
    std::vector<ModSetting> settings;
    // Its game's tabs (layout.json; only used for a game the mod adds), what was left out of them and why, and why the
    // file couldn't be used at all.
    std::vector<ModPage> pages;
    std::vector<std::wstring> layoutNotes;
    std::wstring layoutError;
    // Where players report problems with it (mod.json "issues": { "repo": "owner/name", "template": "<form>.yml",
    // "fields": { "<our key>": "<its form's field id>" } }): the repository (default: its GitHub source's), the issue
    // form (empty: a plain issue, its body filled in), and its form's ids for our keys (kModIssueKeys, report.h).
    // `issuesBlock`: mod.json has the block.
    std::wstring issuesRepo;
    std::string issuesTemplate;
    std::map<std::string, std::string> issuesFields;
    bool issuesBlock = false;
    // mod.json "importIni": { "path": "x64\\qvfr\\qvfr.ini", "map": { "<section>.<key>": "<setting key>" } }, a
    // standalone mod's own ini whose values the launcher copies into [mod_<id>] once (import_mod_ini). `path` relative
    // to the game's folder; empty: none. `importProblem`: why the block was left out.
    std::wstring importPath, importProblem;
    std::vector<std::pair<std::string, std::string>> importMap;  // "<section>.<key>", the setting's key
    std::wstring error;    // why the mod is unusable (mod.json missing or wrong); settings.json errors go to settingsError
    std::wstring settingsError;
    bool developer = false;  // from developer mode's developer folder (mod_trust.h developer_folder), not the package's
    // Its live status lines (status.json, which the mod writes), as last read, and that file's write time (0: none).
    std::map<std::string, std::wstring> status;
    uint64_t statusStamp = 0;
    bool wants_status() const;  // a text entry shows a status line
};


// importIni's entries, at most.
inline constexpr size_t kModImportMax = 64;

// mod.json's text into `mod` (id, name, author, version, dll, source, license, games). False, with `error`, when it
// can't be used: a mod not made by Sim-QVFR must link its source code and name its licence.
bool valid_source_link(const std::string& url);
bool parse_mod_manifest(const std::string& text, ModEntry& mod, std::wstring& error);
// mod.json's "updates" parts: a GitHub repository ("owner/name", or its https://github.com/owner/name link) as
// "owner/name", and an asset pattern (a file name ending ".zip" with exactly one "*"). Empty when not one.
std::wstring updates_repo(const std::string& text);
bool valid_updates_asset(const std::string& pattern);

// layout.json's text, against the mod's `settings` (its sections' ids). False, with `error`, when it can't be used (the
// game then has the default layout). A card that can't be placed (an unknown id, a Game tab card, a section that isn't
// there, twice) is left out, said in `notes`.
bool parse_mod_layout(const std::string& text, const std::vector<ModSetting>& settings, std::vector<ModPage>& pages,
                      std::vector<std::wstring>& notes, std::wstring& error);
// Today's tabs as a layout: Picture and Headset, every core card of each in order (core_cards.h).
std::vector<ModPage> default_layout();
// "owner/name" of a GitHub link's repository (https://github.com/owner/name[/tree/...]), or empty.
std::wstring github_repo_of(const std::wstring& link);

// The mods in `modsFolder` (each subfolder with a mod.json), by id, at most kModsMax. A folder that is a link or a
// junction is left out.
std::vector<ModEntry> scan_mods(const std::wstring& modsFolder);

// Whether the mod `id` in `folder` is among `mods` (scan_mods' list, any case), or, with the list full (kModsMax),
// still has its mod.json: a community mod's game keeps its tab only while its mod is there, so a removed mod's game
// leaves the rail at once.
bool mod_listed(const std::vector<ModEntry>& mods, const std::wstring& id, const std::wstring& folder);

// What the core will decide for a mod (mod_api::decide_mod_trust), as the launcher shows it.
struct ModStatus {
    mod_api::ModFacts facts;
    mod_api::ModApproval approval;
    mod_api::TrustVerdict offline, online;
    bool approvable = false;  // third-party: the user's approval decides
};
// `coreOfficial`: the layer DLL is officially signed.
ModStatus mod_status(const ModEntry& mod, const std::wstring& ini, bool coreOfficial);

// A mod's status.json (written by the mod, mod_status.hpp): { "status": { "<key>": "<line>" } }. Lines trimmed to
// kModStatusLine, control characters dropped; a key that isn't a setting name left out. False when it isn't such a file.
bool parse_mod_status(const std::string& text, std::map<std::string, std::wstring>& lines);
// The mod's status.json read again when it changed since `mod.statusStamp`; true when its lines changed.
bool refresh_mod_status(ModEntry& mod);

// A mod's settings import (mod.json "importIni"): due for `ini` while it hasn't run ([mods] <id>_imported), or when
// [mod_<id>] holds none of the mapped settings (the player's values gone: the standalone mod's ini again).
bool mod_import_due(const std::wstring& ini, const ModEntry& mod);
// One value of the standalone mod's ini as setting `s` takes it (the ini's form, as write_mod_setting writes it): a
// toggle 1/0 (also true/false, on/off, yes/no), a choice one of its options' values (or labels; any case), a slider or
// number a number in its range. False: none of those (not imported).
bool mod_import_value(const ModSetting& s, const std::wstring& text, std::string& value);
// Before a launch of a game the mod covers: <gameFolder>\<importPath> read, each mapped value converted
// (mod_import_value) and written to [mod_<id>] of `ini`, and the import recorded; the standalone mod's own ini is only
// read. Returns what it did, a line each, for the launch's log (a value out of range, unknown, or a setting that isn't
// a toggle, choice, slider or number: skipped, and said). Nothing when there is no file to read (not recorded: the
// next launch looks again).
std::vector<std::wstring> import_mod_ini(const std::wstring& ini, const ModEntry& mod, const std::wstring& gameFolder);

// A PNG a settings.json "image" may name: a plain file name ending .png, in `folder`, at most kModImageBytes. Its full
// path, or empty.
std::wstring mod_image_path(const std::wstring& folder, const std::wstring& file);

}  // namespace simqvfr::launcher
