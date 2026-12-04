// Offline check of a mod's own settings in the headset menu: the core reads the settings.json beside a loaded mod's
// DLL (mod_api/mod_loader.h) with the launcher's parser (mod_api/mod_settings.h), the menu shows a page per mod
// (quad/settings_menu.h MenuPage::Mod) and steps each kind of entry, and the values go to [mod_<id>] as the launcher's
// Mod settings card writes them, leaving the rest of the ini as it was.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

#include <windows.h>

#include "ini_put.h"
#include "launcher/mod_catalog.h"
#include "mod_api/mod_loader.h"
#include "mod_api/mod_settings.h"
#include "quad/menu_panel.h"
#include "quad/settings_menu.h"
#include "test_util.h"

using namespace simqvfr;
namespace fs = std::filesystem;

namespace {

const char* const kSettings = R"({
  "settings": [
    { "key": "early", "type": "toggle", "label": "Early switch", "default": false },
    { "type": "section", "id": "look", "label": "Look", "help": "How it looks." },
    { "key": "glare", "type": "toggle", "label": "Glare", "help": "Glare on lights.", "default": true },
    { "key": "mode", "type": "choice", "label": "Mode", "default": "fast",
      "options": [ { "value": "fast", "label": "Fast" }, { "value": "fine", "label": "Fine" },
                   { "value": "best", "label": "Best" } ] },
    { "key": "quality", "type": "preset", "label": "Quality",
      "options": [ { "value": "low", "label": "Low", "set": { "mode": "fast", "strength": 0.2 } },
                   { "value": "high", "label": "High", "set": { "mode": "best", "strength": 0.9 } } ] },
    { "key": "strength", "type": "slider", "label": "Strength", "min": 0, "max": 1, "step": 0.05, "default": 0.5 },
    { "key": "sharp", "type": "slider", "label": "Sharpness", "min": 0, "max": 100, "step": 10, "default": 50,
      "unit": "%", "enable_if": { "key": "glare", "equals": true } },
    { "key": "fine_only", "type": "toggle", "label": "Fine only", "show_if": { "key": "mode", "equals": "fine" } },
    { "type": "text", "label": "About", "text": "Static words." },
    { "type": "section", "label": "Timing" },
    { "key": "delay", "type": "number", "label": "Delay", "min": 0, "max": 250, "step": 0.5, "unit": " ms",
      "default": 12.5 },
    { "key": "count", "type": "number", "label": "Count", "min": 1, "max": 32, "integer": true, "default": 6 }
  ]
})";

void write_file(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

fs::path fresh_folder(const wchar_t* name) {
    const fs::path folder = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder, ec);
    return folder;
}

int at(const SettingsMenu& m, MenuItem item) {
    const std::vector<MenuItem> items = menu_page_items(m);
    const auto it = std::find(items.begin(), items.end(), item);
    return it == items.end() ? -1 : static_cast<int>(it - items.begin());
}

// The entry with key `key` of the menu's first mod (its index in settings.json).
int entry(const SettingsMenu& m, const char* key) {
    const auto& s = m.mods[0].settings;
    for (size_t k = 0; k < s.size(); ++k)
        if (s[k].key == key)
            return static_cast<int>(k);
    return -1;
}

bool pick(SettingsMenu& m, const char* key) {
    const int i = at(m, menu_mod_item(entry(m, key)));
    if (i < 0)
        return false;
    m.selected = i;
    return true;
}

MenuLine selected_line(const SettingsMenu& m) { return menu_lines(m)[static_cast<size_t>(m.selected)]; }

// The mod folder's files read as the core reads them once the mod has loaded.
void reads_the_folder() {
    const fs::path folder = fresh_folder(L"simqvfr_mod_menu_read");
    write_file(folder / L"mod.json", R"({ "abi": 1, "id": "demo", "name": "Demo Mod", "dll": "demo.dll" })");
    write_file(folder / L"settings.json", kSettings);
    mod_api::LoadedModSettings m = mod_api::read_loaded_mod_settings(L"demo", folder.wstring());
    check(m.error.empty() && m.name == L"Demo Mod" && m.settings.size() == 12, "settings.json and mod.json's name read");
    // The launcher's catalog reads the same entries (one parser, shared).
    std::vector<launcher::ModSetting> launcherOnes;
    std::wstring error;
    check(launcher::parse_mod_settings(kSettings, launcherOnes, error) && launcherOnes.size() == m.settings.size() &&
              launcherOnes[5].key == m.settings[5].key && launcherOnes[5].step == m.settings[5].step,
          "the launcher's parser is the core's");

    write_file(folder / L"settings.json", R"({ "settings": [ { "key": "Bad Key", "type": "toggle" } ] })");
    m = mod_api::read_loaded_mod_settings(L"demo", folder.wstring());
    check(!m.error.empty() && m.settings.empty(), "a settings.json that can't be used: no settings, the reason kept");

    fs::remove(folder / L"settings.json");
    fs::remove(folder / L"mod.json");
    m = mod_api::read_loaded_mod_settings(L"demo", folder.wstring());
    check(m.error.empty() && m.settings.empty() && m.name == L"demo", "no files: no settings, named by its id");

    mod_api::note_loaded_mod({L"zz_test", L"First", {}, {}});
    mod_api::note_loaded_mod({L"zz_test", L"Second", {}, {}});
    const auto loaded = mod_api::loaded_mod_settings();
    const auto n = std::count_if(loaded.begin(), loaded.end(), [](const auto& l) { return l.id == L"zz_test"; });
    const auto it = std::find_if(loaded.begin(), loaded.end(), [](const auto& l) { return l.id == L"zz_test"; });
    check(n == 1 && it != loaded.end() && it->name == L"Second", "a mod noted twice is listed once, the latest kept");
    std::error_code ec;
    fs::remove_all(folder, ec);
}

SettingsMenu menu_with_mod() {
    SettingsMenu m;
    MenuMod mod;
    mod.id = L"demo";
    mod.name = L"Demo Mod";
    std::wstring error;
    mod_api::parse_mod_settings(kSettings, mod.settings, error);
    for (const auto& s : mod.settings)
        if (s.has_value())
            mod.values[s.key] = s.def;
    m.mods.push_back(std::move(mod));
    return m;
}

void the_page() {
    SettingsMenu m = menu_with_mod();
    const std::vector<MenuPage> pages = menu_pages(m);
    check(pages.back() == MenuPage::Mod && std::count(pages.begin(), pages.end(), MenuPage::Mod) == 1,
          "the mod's page is the last");
    check(menu_tabs(m).back() == L"Demo Mod", "its tab is the mod's name");
    m.page = static_cast<int>(pages.size()) - 1;
    check(menu_page(m) == MenuPage::Mod && menu_page_mod(m) == 0 && menu_page_name(m, false) == L"Demo Mod",
          "the page is the mod's");
    const std::vector<MenuItem> items = menu_page_items(m);
    const std::vector<MenuLine> lines = menu_lines(m);
    // Page, the mod's own heading, Early switch, Look, Glare, Mode, Quality, Strength, Sharpness, Timing, Delay, Count.
    check(items.size() == 12 && items[0] == MenuItem::Page && items[1] == menu_mod_head(mod_api::kModSettingsMax) &&
              items[2] == menu_mod_item(0) && items[3] == menu_mod_head(1),
          "its entries in settings.json's order, a heading over each section");
    check(lines[1].header && lines[1].label == L"Demo Mod" && lines[3].header && lines[3].label == L"Look" &&
              lines[9].header && lines[9].label == L"Timing",
          "the headings: the mod's name before its first section, then each section's label");
    check(at(m, menu_mod_item(entry(m, "fine_only"))) < 0, "show_if: Fine only hidden while Mode isn't Fine");
    check(std::none_of(items.begin(), items.end(), [&](MenuItem i) { return menu_mod_entry(i) == 8; }),
          "a text entry isn't a line");
    check(lines[4].label == L"Glare" && lines[4].value == L"On" && lines[5].value == L"Fast" &&
              lines[6].value == L"Custom" && lines[7].value == L"0.50" && lines[8].value == L"50%" &&
              lines[10].value == L"12.5 ms" && lines[11].value == L"6",
          "each value as the launcher's card shows it");

    // Up and Down skip the headings.
    m.selected = 0;
    menu_key(m, MenuKey::Down);
    check(m.selected == 2, "Down from the page switch skips the mod's heading");
    menu_key(m, MenuKey::Down);
    check(m.selected == 4, "and the section's");

    // A toggle flips; the menu says which mod changed.
    check(pick(m, "glare") && menu_key(m, MenuKey::Left) && m.mods[0].values["glare"] == "0" && m.modChanged == 0,
          "a toggle flips (either key), the mod marked changed");
    m.modChanged = -1;
    // enable_if: Sharpness off with Glare off; its keys do nothing, the note says why.
    check(pick(m, "sharp") && selected_line(m).disabled && !menu_key(m, MenuKey::Right) &&
              m.mods[0].values["sharp"] == "50" && m.modChanged == -1,
          "enable_if: a disabled entry is dim and keeps its value");
    const std::vector<std::wstring> notes = menu_notes(m);
    check(notes.size() == 1 && notes[0] == L"Available when Glare is On.", "the note says what turns it on");
    pick(m, "glare");
    menu_key(m, MenuKey::Right);
    check(pick(m, "sharp") && !selected_line(m).disabled && menu_key(m, MenuKey::Right) &&
              m.mods[0].values["sharp"] == "60" && menu_notes(m).empty(),
          "enabled again: it steps by its step");

    // A choice steps through its options, the ends hold; show_if follows at once.
    check(pick(m, "mode") && menu_key(m, MenuKey::Right) && m.mods[0].values["mode"] == "fine" &&
              at(m, menu_mod_item(entry(m, "fine_only"))) >= 0,
          "a choice steps to Fine, and Fine only shows");
    pick(m, "mode");
    menu_key(m, MenuKey::Right);
    check(!menu_key(m, MenuKey::Right) && m.mods[0].values["mode"] == "best", "a choice's last option holds");
    check(menu_key(m, MenuKey::Left) && m.mods[0].values["mode"] == "fine", "and Left steps back");

    // A slider: its step, its ends.
    pick(m, "strength");
    for (int i = 0; i < 30; ++i)
        menu_key(m, MenuKey::Right);
    check(m.mods[0].values["strength"] == "1.00" && !menu_key(m, MenuKey::Right), "a slider stops at its max");
    menu_key(m, MenuKey::Left);
    check(m.mods[0].values["strength"] == "0.95", "and steps by 0.05");

    // A number: a whole multiple of its step when it has more than 200 (0..250 by 0.5: 500 steps, so 1.5 a press).
    pick(m, "delay");
    check(menu_key(m, MenuKey::Right) && m.mods[0].values["delay"] == "14.0", "a long number steps by a multiple of its step");
    pick(m, "count");
    check(menu_key(m, MenuKey::Left) && m.mods[0].values["count"] == "5", "an integer number steps by 1");

    // A preset sets its settings at once; Custom when they match none.
    check(pick(m, "quality") && selected_line(m).value == L"Custom" && menu_key(m, MenuKey::Right) &&
              m.mods[0].values["mode"] == "fast" && m.mods[0].values["strength"] == "0.20" &&
              selected_line(m).value == L"Low",
          "a preset from Custom: its first option, its settings set");
    check(menu_key(m, MenuKey::Right) && m.mods[0].values["mode"] == "best" && selected_line(m).value == L"High" &&
              !menu_key(m, MenuKey::Right),
          "the next option, and the last holds");

    // The subtitle: the selected entry's help, else its section's.
    pick(m, "glare");
    check(menu_subtitle(m) == L"Glare on lights.", "the subtitle is the entry's help");
    pick(m, "mode");
    check(menu_subtitle(m) == L"How it looks.", "or its section's");

    // The panel draws a mod's page (a dim line among them).
    pick(m, "glare");
    menu_key(m, MenuKey::Right);  // off: Sharpness dim
    const std::vector<uint32_t> image = draw_menu_panel(menu_title(m), menu_resolution(m), menu_stats(m), menu_lines(m),
                                                        menu_notes(m), L"hint", menu_subtitle(m), L"", L"", false,
                                                        menu_tabs(m), m.page, 1);
    check(image.size() == static_cast<size_t>(kPanelWidth) * kPanelHeight &&
              std::any_of(image.begin(), image.end(), [](uint32_t p) { return p != 0; }),
          "the panel draws the mod's page");

    // A mod with only texts and images gets no page; Sim-QVFR's pages stay as they were.
    SettingsMenu plain;
    const size_t before = menu_pages(plain).size();
    MenuMod words;
    words.id = L"words";
    words.name = L"Words";
    std::wstring error;
    mod_api::parse_mod_settings(R"({ "settings": [ { "type": "text", "label": "About", "text": "Hi." } ] })",
                                words.settings, error);
    plain.mods.push_back(words);
    check(menu_pages(plain).size() == before && !menu_mod_has_page(words), "a mod with nothing to set has no page");
}

// [mod_<id>] written as the launcher writes it, the rest of the ini kept, read back by the launcher's card.
void ini_round_trip() {
    const fs::path folder = fresh_folder(L"simqvfr_mod_menu_ini");
    const std::wstring ini = (folder / L"sim-qvfr.ini").wstring();
    write_file(folder / L"sim-qvfr.ini",
               "[quad]\r\nfocus_percent=33\r\n[mod_other]\r\nglare=1\r\n[mod_demo]\r\nmode=fine\r\n[mods]\r\nabc=def\r\n");
    SettingsMenu m = menu_with_mod();
    MenuMod& mod = m.mods[0];
    mod.values = mod_api::mod_values(ini, mod.id, mod.settings);
    check(mod.values["mode"] == "fine" && mod.values["glare"] == "1" && mod.values["delay"] == "12.5",
          "the values from [mod_demo], defaults for the unset ones");
    mod.values["glare"] = "0";
    mod.values["strength"] = "0.35";
    check(mod_api::write_mod_values(ini, mod.id, mod.settings, mod.values), "written");
    const std::string text = read_text(ini);
    check(text.find("glare=0") != std::string::npos && text.find("strength=0.35") != std::string::npos &&
              text.find("mode=fine") != std::string::npos,
          "the changed values in [mod_demo]");
    check(text.find("delay=") == std::string::npos && text.find("count=") == std::string::npos,
          "unchanged defaults stay unset (a mod's new default still reaches the player)");
    check(text.find("[quad]") != std::string::npos && text.find("focus_percent=33") != std::string::npos &&
              text.find("[mods]") != std::string::npos && text.find("abc=def") != std::string::npos,
          "the other sections kept");
    wchar_t other[16] = {};
    GetPrivateProfileStringW(L"mod_other", L"glare", L"", other, 16, ini.c_str());
    check(std::wstring(other) == L"1", "another mod's section untouched");
    // The launcher's card reads what the menu wrote.
    for (const auto& s : mod.settings)
        if (s.has_value() && launcher::mod_setting_value(ini, L"demo", s) != mod.values[s.key]) {
            check(false, "the launcher's card reads the menu's values");
            return;
        }
    check(true, "the launcher's card reads the menu's values");
    // Values as the ini holds them: a slider on its step whatever was asked.
    MenuMod off = mod;
    off.values["strength"] = "0.333";
    mod_api::write_mod_values(ini, off.id, off.settings, off.values);
    check(mod_api::mod_values(ini, off.id, off.settings)["strength"] == "0.35", "a slider's value on its step");
    // The core's own save leaves the mod's section alone.
    write_menu_values(ini.c_str(), MenuValues{});
    check(read_text(ini).find("glare=0") != std::string::npos && read_text(ini).find("strength=0.35") != std::string::npos,
          "the core's menu save keeps [mod_demo]");
    std::error_code ec;
    fs::remove_all(folder, ec);
}

// A choice of 8 options (a pop-up on the launcher's card): the menu steps through all of them, its value the option's
// label; and a page of 64 entries (the most settings.json takes) lists every one.
void long_choice_and_many_entries() {
    std::string text = R"({ "settings": [ { "key": "upscaler", "type": "choice", "label": "Upscaler", "default": "o0",
      "options": [ )";
    for (int k = 0; k < 8; ++k)
        text += std::string(k ? ", " : "") + R"({ "value": "o)" + std::to_string(k) + R"(", "label": "Mode )" +
                std::to_string(k) + R"(" })";
    text += " ] }";
    for (int k = 1; k < mod_api::kModSettingsMax; ++k)
        text += R"(, { "key": "t)" + std::to_string(k) + R"(", "type": "toggle", "label": "T )" + std::to_string(k) + R"(" })";
    text += " ] }";
    SettingsMenu m;
    MenuMod mod;
    mod.id = L"many";
    mod.name = L"Many";
    std::wstring error;
    check(mod_api::parse_mod_settings(text, mod.settings, error) &&
              mod.settings.size() == static_cast<size_t>(mod_api::kModSettingsMax),
          "a settings.json of 64 entries with a choice of 8 reads");
    for (const auto& s : mod.settings)
        if (s.has_value())
            mod.values[s.key] = s.def;
    m.mods.push_back(std::move(mod));
    m.page = static_cast<int>(menu_pages(m).size()) - 1;
    const std::vector<MenuItem> items = menu_page_items(m);
    // Page, the mod's heading, then every entry.
    check(items.size() == 2 + static_cast<size_t>(mod_api::kModSettingsMax) &&
              items.back() == menu_mod_item(mod_api::kModSettingsMax - 1) &&
              menu_mod_entry(items.back()) == mod_api::kModSettingsMax - 1,
          "every one of the 64 entries is a line");
    check(pick(m, "upscaler") && selected_line(m).value == L"Mode 0", "the choice shows its option's label");
    int steps = 0;
    while (menu_key(m, MenuKey::Right))
        ++steps;
    check(steps == 7 && m.mods[0].values["upscaler"] == "o7" && selected_line(m).value == L"Mode 7",
          "Right steps through all 8 options, the last holds");
    check(menu_key(m, MenuKey::Left) && m.mods[0].values["upscaler"] == "o6", "and Left steps back");
    const std::vector<uint32_t> image = draw_menu_panel(menu_title(m), menu_resolution(m), menu_stats(m), menu_lines(m),
                                                        menu_notes(m), L"hint", menu_subtitle(m), L"", L"", false,
                                                        menu_tabs(m), m.page, 1);
    check(image.size() == static_cast<size_t>(kPanelWidth) * kPanelHeight, "the panel draws the long page");
}

// ACC's own settings.json (the first mod with settings): its leaf-edge sliders on its page.
void acc_settings() {
#ifdef SIM_QVFR_ACC_SETTINGS
    const fs::path folder = fs::path(SIM_QVFR_ACC_SETTINGS).parent_path();
    const mod_api::LoadedModSettings acc = mod_api::read_loaded_mod_settings(L"acc", folder.wstring());
    check(acc.error.empty() && acc.name == L"Assetto Corsa Competizione" && acc.settings.size() == 5,
          "ACC's settings.json and mod.json read");
    SettingsMenu m;
    m.mods.push_back({acc.id, acc.name, acc.settings, {}});
    for (const auto& s : acc.settings)
        if (s.has_value())
            m.mods[0].values[s.key] = s.def;
    m.page = static_cast<int>(menu_pages(m).size()) - 1;
    const std::vector<MenuLine> lines = menu_lines(m);
    // (the rendering method first: its section and choice, the API route by default; then the focus area's sliders)
    check(lines.size() == 6 && lines[1].header && lines[1].label == L"Rendering method" && lines[2].value == L"API route" &&
              lines[3].header && lines[3].label == L"Focus area" && lines[4].label == L"Leaf edges: trees" &&
              lines[4].value == L"110%" && lines[5].value == L"0%",
          "ACC's page: the rendering method, then Focus area, its two sliders");
    m.selected = 4;
    check(menu_key(m, MenuKey::Right) && m.mods[0].values["leaf_edges_trees"] == "120", "trees step by 10%");
#else
    check(true, "ACC's settings.json (not in this build)");
#endif
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    reads_the_folder();
    the_page();
    ini_round_trip();
    long_choice_and_many_entries();
    acc_settings();
    return test_result();
}
