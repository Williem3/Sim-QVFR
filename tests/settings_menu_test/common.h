// What the parts of settings_menu_test share: the headers they check, the menu helpers (common.cpp) and each
// part's checks and failure count (main.cpp runs them in order). In settings_menu_test_impl so they link
// into the one test program without meeting another test's names.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include <windows.h>

#include "games/ac/game.h"
#include "games/ace/game.h"
#include "games/acc/game.h"
#include "games/lmu/game.h"
#include "games/xplane/game.h"
#include "ini_put.h"
#include "lang.h"
#include "layer/menu_features.h"
#include "quad/corner_fit.h"
#include "quad/look_to_show.h"
#include "quad/menu_panel.h"
#include "quad/settings_menu.h"
#include "quad/views4_layout.h"
#include "engine/multiview/focus_cap.h"
#include "../test_util.h"

namespace settings_menu_test_impl {

int at(const simqvfr::SettingsMenu& m, simqvfr::MenuItem item);
bool has(const simqvfr::SettingsMenu& m, simqvfr::MenuItem item);
bool pick(simqvfr::SettingsMenu& m, simqvfr::MenuItem item);
simqvfr::MenuLine line_of(const simqvfr::SettingsMenu& m, simqvfr::MenuItem item);
bool go(simqvfr::SettingsMenu& m, simqvfr::MenuPage page);
bool has_page(const simqvfr::SettingsMenu& m, simqvfr::MenuPage page);

void pages_and_steps_checks(simqvfr::SettingsMenu& m);
void launch_size_checks(simqvfr::SettingsMenu& run);
void ini_lines_and_panel_checks(simqvfr::SettingsMenu& run);
void panel_place_checks();
int menu_basics_failures();

void game_pages_checks();
void view_helmet_checks();
void profile_checks();
void scroll_checks();
void hotkey_footer_checks();
void main_thread_core_checks();
void frame_generation_checks();
int pages_failures();

void focus_shape_checks();
void whole_shape_checks();
void shape_points_checks();
void horizontal_offset_checks();
void road_focus_checks();
int focus_shape_failures();

void only_changes_written_checks();
void own_dlss_checks();
void dlss_nr_checks();
int ini_and_dlss_failures();

}  // namespace settings_menu_test_impl
