// The launcher's own cards by their stable ids, the names a mod's layout.json uses for them ("core": "resolution"),
// in today's order on each page: Picture (0), Headset (1), Game (2). The default layout (every game Sim-QVFR ships, and
// a mod's game without a layout of its own) is this list, each card shown where its game has the feature, as before;
// the Game tab is always this list's page 2 (a layout places only Picture and Headset cards).
// An id is never renamed or reused: a mod's layout names it. "foveated_dlss" and "frame_generation" were Cheeky
// Foveated DLSS's cards, gone in 2.0.1: still known, so a layout naming them loads; no card shows for them.
#pragma once

#include <cstddef>
#include <cstring>

namespace simqvfr::launcher {

struct CoreCardId {
    const char* id;
    int page;  // its page in the default layout: 0 Picture, 1 Headset, 2 Game
};

inline constexpr CoreCardId kCoreCards[] = {
    {"resolution", 0},    {"foveation", 0},     {"preview", 0},       {"gpu_regulator", 0}, {"color", 0},
    {"game_lighting", 0}, {"view_helmet", 0},   {"rendering", 0},     {"fsr", 0},           {"dlss", 0},
    {"dlss_nr", 0},       {"sim_qvfr_frame_generation", 0}, {"foveated_dlss", 0}, {"frame_generation", 0},
    {"headset_menu", 1},  {"overlay", 1},       {"clock", 1},         {"vision", 1},        {"placement", 1},
    {"hotkeys", 1},
    {"launch_checks", 2}, {"online", 2},        {"get_help", 2},      {"cpu", 2},           {"composer", 2},      {"render_path", 2},
    {"diagnostics", 2},   {"openxr_layers", 2},
};

// The cards every game has, wherever a mod's layout puts its own: the Game tab's (page 2), Sim-QVFR's on every game.
// A layout naming one is told so (mod_catalog.cpp parse_mod_layout); these first, before CPU, diagnostics and layers.
inline constexpr const char* kGuardrailCards[] = {"launch_checks", "online", "get_help"};

inline bool known_core_card(const char* id) {
    for (const CoreCardId& c : kCoreCards)
        if (std::strcmp(c.id, id) == 0)
            return true;
    return false;
}

inline bool guardrail_card(const char* id) {
    for (const char* g : kGuardrailCards)
        if (std::strcmp(g, id) == 0)
            return true;
    return false;
}

}  // namespace simqvfr::launcher
