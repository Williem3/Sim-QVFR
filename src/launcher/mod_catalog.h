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
// step), which every launch passes to the game. Up to kModSettingsMax entries; a choice has 2 to 4 options; a slider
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

#include "../mod_api/mod_trust.h"

namespace simqvfr::launcher {

inline constexpr int kModsMax = 8;
inline constexpr int kModSettingsMax = 32;  // entries of every type
inline constexpr int kModSliderSteps = 1000;
inline constexpr long long kModNumberSteps = 1000000000;  // a number's (max - min) / step at most
inline constexpr int kModPresetSets = 16;                 // the settings one preset option sets, at most
inline constexpr unsigned kModImageBytes = 512 * 1024;
inline constexpr unsigned kModImageSide = 1024;
inline constexpr float kModImageShownH = 200;
inline constexpr size_t kModStatusBytes = 16 * 1024;
inline constexpr size_t kModStatusLine = 160;
inline constexpr int kModPagesMax = 5;        // a layout's tabs: in the Picture and Headset tabs' places, and 3 more
inline constexpr int kModPageCards = 16;      // the cards of one tab, at most
inline constexpr size_t kModPageLabel = 16;   // a tab's name, at most

struct ModOption {
    std::string value;
    std::wstring label;
    // A preset's: the settings it sets (their keys) and their values, as the ini holds them.
    std::vector<std::pair<std::string, std::string>> set;
};

// show_if / enable_if: met when setting `key`'s value (as the ini holds it) is one of `values` (equals, in), none of
// them (not_equals), or above / below `bound` (a slider's or number's).
struct ModCondition {
    enum class Op { None, In, NotIn, Above, Below } op = Op::None;
    std::string key;
    std::vector<std::string> values;
    double bound = 0;
    bool any() const { return op != Op::None; }
};

struct ModSetting {
    enum class Kind { Toggle, Choice, Slider, Number, Section, Preset, Text, Image } kind = Kind::Toggle;
    std::string key;  // [a-z0-9_], 1..32; may be empty for a section, a static text or an image
    std::wstring label, help;  // help: the line under it (a section's description, an image's caption)
    std::wstring tooltip;      // shown while the pointer is over it; may be empty
    std::string def;  // toggle: "1" or "0"; choice: an option's value; slider, number: the number (mod_number_text)
    std::vector<ModOption> options;       // a choice's, a preset's
    double min = 0, max = 1, step = 0.1;  // a slider's, a number's
    std::wstring unit;                    // a slider's or number's, after its value ("%", " m"); may be empty
    bool integer = false;                 // a number's: whole numbers only
    bool collapsed = false;               // a section's: closed at first
    std::wstring text;                    // a static text's
    bool status = false;                  // a text: the mod's live status line `key` (status.json)
    std::wstring image;                   // an image's file name (in the mod's folder)
    ModCondition showIf, enableIf;
    int section = -1;                     // the section it is in (its index), -1: none
    std::string sectionId;                // a section's "id" (layout.json "mod" cards name it); may be empty
    int tab = 2;                          // a section's "tab": 0 Picture, 1 Headset, 2 Game
    int steps() const;                    // a slider's: (max - min) / step
    long long step_count() const;         // a slider's or number's: (max - min) / step
    bool has_value() const { return kind == Kind::Toggle || kind == Kind::Choice || kind == Kind::Slider || kind == Kind::Number; }
    bool numeric() const { return kind == Kind::Slider || kind == Kind::Number; }
};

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

// The settings' values, by key (mod_setting_value of each that has one).
using ModValues = std::map<std::string, std::string>;

struct ModEntry {
    std::wstring id;       // its folder's name, and mod.json's id
    std::wstring folder;   // <mods>\<id>
    std::wstring name, author, version;
    std::wstring dll;      // its file name
    std::wstring source;   // its source code (an https link; required of a mod not made by Sim-QVFR)
    std::wstring license;  // its source's licence (an SPDX id: "MIT", "GPL-3.0-only"; required with source)
    std::wstring dllPath;  // <folder>\<dll>
    std::wstring sdk;      // the SDK it was built with (mod.json "sdk", stamped by SqvfrMod.cmake); empty: unknown
    // The oldest Sim-QVFR it needs (mod.json "minSimQvfr", a version such as "1.2.4-nightly.20261126"); empty: any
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
    std::wstring error;    // why the mod is unusable (mod.json missing or wrong); settings.json errors go to settingsError
    std::wstring settingsError;
    bool developer = false;  // from developer mode's developer folder (mod_trust.h developer_folder), not the package's
    // Its live status lines (status.json, which the mod writes), as last read, and that file's write time (0: none).
    std::map<std::string, std::wstring> status;
    uint64_t statusStamp = 0;
    bool wants_status() const;  // a text entry shows a status line
};

// A name a mod or a setting key may have: 1..32 of a-z, 0-9, '_' and (`dash`) '-'.
bool valid_mod_name(const std::string& name, bool dash);

// mod.json's text into `mod` (id, name, author, version, dll, source, license, games). False, with `error`, when it
// can't be used: a mod not made by Sim-QVFR must link its source code and name its licence.
bool valid_source_link(const std::string& url);
bool parse_mod_manifest(const std::string& text, ModEntry& mod, std::wstring& error);
// mod.json's "updates" parts: a GitHub repository ("owner/name", or its https://github.com/owner/name link) as
// "owner/name", and an asset pattern (a file name ending ".zip" with exactly one "*"). Empty when not one.
std::wstring updates_repo(const std::string& text);
bool valid_updates_asset(const std::string& pattern);
// settings.json's text. False, with `error`, when it can't be used (then no settings show).
bool parse_mod_settings(const std::string& text, std::vector<ModSetting>& settings, std::wstring& error);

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

// What the core will decide for a mod (mod_api::decide_mod_trust), as the launcher shows it.
struct ModStatus {
    mod_api::ModFacts facts;
    mod_api::ModApproval approval;
    mod_api::TrustVerdict offline, online;
    bool approvable = false;  // third-party: the user's approval decides
};
// `coreOfficial`: the layer DLL is officially signed.
ModStatus mod_status(const ModEntry& mod, const std::wstring& ini, bool coreOfficial);

// A slider's (or number's) number as the ini and the mod see it: on its step, as few decimals as the step has ("0.35",
// "12").
std::string mod_number_text(double value, const ModSetting& slider);
// A slider's (or number's) value from text: on its step, within its range. False when it isn't a number.
bool mod_slider_value(const std::string& text, const ModSetting& slider, double& value);

// A setting's value in `ini` ([mod_<id>] <key>), its default when unset or not one of its values.
std::string mod_setting_value(const std::wstring& ini, const std::wstring& id, const ModSetting& setting);
bool write_mod_setting(const std::wstring& ini, const std::wstring& id, const ModSetting& setting, const std::string& value);
// Every setting's value in `ini`, by key.
ModValues mod_values(const std::wstring& ini, const std::wstring& id, const std::vector<ModSetting>& settings);

// Conditions: whether `c` holds for `values` (none: it does).
bool mod_condition_met(const ModCondition& c, const ModValues& values);
// Entry `k` shown (its show_if and its section's) / usable (its enable_if and its section's).
bool mod_setting_shown(const std::vector<ModSetting>& settings, size_t k, const ModValues& values);
bool mod_setting_enabled(const std::vector<ModSetting>& settings, size_t k, const ModValues& values);
// What a condition asks, for players: "Glare is On", "Mode is Fine or Sharp", "Strength is above 0.5".
std::wstring mod_condition_text(const ModCondition& c, const std::vector<ModSetting>& settings);
// A value as players read it: On/Off, a choice's label, a number with its unit.
std::wstring mod_value_text(const ModSetting& s, const std::string& value);

// Presets: the option whose every value `values` has, or -1 (Custom). Writing one sets each of its settings.
int mod_preset_selected(const ModSetting& preset, const ModValues& values);
bool apply_mod_preset(const std::wstring& ini, const std::wstring& id, const std::vector<ModSetting>& settings,
                      const ModSetting& preset, size_t option);

// A mod's status.json (written by the mod, mod_status.hpp): { "status": { "<key>": "<line>" } }. Lines trimmed to
// kModStatusLine, control characters dropped; a key that isn't a setting name left out. False when it isn't such a file.
bool parse_mod_status(const std::string& text, std::map<std::string, std::wstring>& lines);
// The mod's status.json read again when it changed since `mod.statusStamp`; true when its lines changed.
bool refresh_mod_status(ModEntry& mod);

// A PNG a settings.json "image" may name: a plain file name ending .png, in `folder`, at most kModImageBytes. Its full
// path, or empty.
std::wstring mod_image_path(const std::wstring& folder, const std::wstring& file);

}  // namespace simqvfr::launcher
