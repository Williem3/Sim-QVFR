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
// step), which every launch passes to the game. Up to kModSettingsMax settings; a choice has 2 to 4 options; a slider
// min < max, a step > 0 and at most kModSliderSteps steps, a unit of up to 8 characters.
#pragma once

#include <string>
#include <vector>

#include "../mod_api/mod_trust.h"

namespace simqvfr::launcher {

inline constexpr int kModsMax = 8;
inline constexpr int kModSettingsMax = 16;
inline constexpr int kModSliderSteps = 1000;

struct ModOption {
    std::string value;
    std::wstring label;
};

struct ModSetting {
    enum class Kind { Toggle, Choice, Slider } kind = Kind::Toggle;
    std::string key;  // [a-z0-9_], 1..32
    std::wstring label, help;
    std::string def;  // toggle: "1" or "0"; choice: an option's value; slider: the number (mod_number_text)
    std::vector<ModOption> options;
    double min = 0, max = 1, step = 0.1;  // a slider's
    std::wstring unit;                    // a slider's, after its value ("%", " m"); may be empty
    int steps() const;                    // a slider's: (max - min) / step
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
    std::vector<std::wstring> games;  // the games it covers (their ids)
    std::vector<ModSetting> settings;
    std::wstring error;    // why the mod is unusable (mod.json missing or wrong); settings.json errors go to settingsError
    std::wstring settingsError;
    bool developer = false;  // from developer mode's developer folder (mod_trust.h developer_folder), not the package's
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

// A slider's number as the ini and the mod see it: on its step, as few decimals as the step has ("0.35", "12").
std::string mod_number_text(double value, const ModSetting& slider);
// A slider's value from text: on its step, within its range. False when it isn't a number.
bool mod_slider_value(const std::string& text, const ModSetting& slider, double& value);

// A setting's value in `ini` ([mod_<id>] <key>), its default when unset or not one of its values.
std::string mod_setting_value(const std::wstring& ini, const std::wstring& id, const ModSetting& setting);
bool write_mod_setting(const std::wstring& ini, const std::wstring& id, const ModSetting& setting, const std::string& value);

}  // namespace simqvfr::launcher
