// A game mod's own settings (its settings.json, schema version 1) and their values in [mod_<id>] of sim-qvfr.ini:
// read by the launcher's Mod settings card (launcher/mod_catalog.h, which documents the schema) and by the core's
// headset menu (quad/settings_menu.h), so both show and write the same values the same way.
#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace simqvfr::mod_api {

inline constexpr int kModSettingsMax = 64;  // entries of every type
inline constexpr int kModChoiceOptions = 8;  // a choice's options, at most (at least 2)
inline constexpr int kModPresetOptions = 4;  // a preset's, at most (at least 2): its segments and Custom on one row
inline constexpr int kModSliderSteps = 1000;
inline constexpr long long kModNumberSteps = 1000000000;  // a number's (max - min) / step at most
inline constexpr int kModPresetSets = 16;                 // the settings one preset option sets, at most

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

// The settings' values, by key (mod_setting_value of each that has one).
using ModValues = std::map<std::string, std::string>;

// A name a mod or a setting key may have: 1..32 of a-z, 0-9, '_' and (`dash`) '-'.
bool valid_mod_name(const std::string& name, bool dash);

// settings.json's text. False, with `error`, when it can't be used (then no settings show).
bool parse_mod_settings(const std::string& text, std::vector<ModSetting>& settings, std::wstring& error);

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
// `values` into `ini` ([mod_<id>]), each as write_mod_setting writes it, only those that differ from what the ini reads
// as now (an unset key at its default stays unset): the headset menu's write, and the launcher's copy into a running
// game's ini. Other sections and keys are left as they are. False when a write failed.
bool write_mod_values(const std::wstring& ini, const std::wstring& id, const std::vector<ModSetting>& settings,
                      const ModValues& values);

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

}  // namespace simqvfr::mod_api
