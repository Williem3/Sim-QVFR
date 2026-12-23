// Mods in the launcher: the Settings panel's list (Built in, Third-party: a row per mod, its status in pills), a mod's
// Details over it (what loads and why, approval, Allow online, games, updates, Technical details), and the Game tab's
// card with the settings each mod's settings.json declares. The core's trust check decides what loads
// (mod_api/mod_trust.h). The launcher only reads the mods' files and hashes their DLLs; it never loads one.
// What the parts of src/launcher/ui/pane_mods/ share; each is defined in the file named above it here.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "../../../mod_api/mod_trust.h"
#include "../card.h"
#include "../controls.h"
#include "../window_state.h"

namespace simqvfr::launcher::ui::win {

namespace fs = std::filesystem;
using mod_api::ModTrust;

// details.cpp
void open_mod_details(size_t i);

namespace pane_mods_impl {

// actions.cpp
std::wstring mods_folder_path();
void start_mod_install(size_t i, bool back);
void ensure_read();
std::wstring signed_line(const ModStatus& st);
bool update_available(size_t i);
void remove_mod(size_t i);
void approve(size_t i);
void allow_online(size_t i);

// The list's and the Details' icons (list.cpp, details.cpp).
constexpr const char* kIconCheck = "M3.5 8.25l3 3 6-6.5";
constexpr const char* kIconWarn = "M8 2l6.5 11.5h-13zM8 6.5v3";
constexpr const char* kIconShield =
    "M8 1.75L2.75 3.9v3.8c0 3.35 2.25 5.65 5.25 6.55 3-.9 5.25-3.2 5.25-6.55V3.9zM8 5.6v3.1";
constexpr float kModCardRadius = 6;

// list.cpp
std::wstring clean_mod_title(const ModEntry& m, bool& experimental);
std::wstring mod_game_name(const std::wstring& id);
std::wstring games_line(const ModEntry& m);  // every game it covers, by name
float pill(float x, float y, int tone, const std::wstring& text, const char* icon, bool bare, bool draw,
           bool outline = false);

// details.cpp
bool details_press(Ctl id);

// mod_settings.cpp
// A PNG of a mod's folder (its game's icon, a settings image) decoded once (WIC) into premultiplied BGRA for
// Canvas::image; empty when it can't be (or is larger than kModImageSide).
struct Icon {
    std::vector<uint32_t> pixels;
    int w = 0, h = 0;
};
const Icon& mod_icon(const std::wstring& path);

// One card's worth of a mod's settings: the entries of section `section` (its index; -1: those before the first section),
// each shown and usable as its show_if and enable_if say. A section closed at first ("collapsed") keeps them behind More.
void settings_rows(Body& b, size_t i, int section);

}  // namespace pane_mods_impl

// The parts were one file's anonymous namespace; the public entry points use them as before.
using namespace pane_mods_impl;

}  // namespace simqvfr::launcher::ui::win
