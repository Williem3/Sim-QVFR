// What the parts of launcher_state_test share: the headers they check, and each part's checks and failure count
// (main.cpp runs them in order). The checks are in launcher_state_test_impl so they link into the one test program
// without meeting another test's names.
#pragma once

#include "../launcher_test_kit.h"
#include "launcher/crash_blame.h"
#include "launcher/core_cards.h"
#include "launcher/game_picker.h"
#include "launcher/settings_upgrade.h"
#include "ini.h"
#include "launcher/mod_catalog.h"
#include "launcher/report.h"
#include "launcher/safe_mode.h"
#include "launcher/upscaler_card.h"

namespace launcher_state_test_impl {

void crash_blame_checks();
void launch_status_checks();
int crash_launch_failures();

void log_retention_strict_checks();
void log_retention_checks();
void session_history_checks();
void leftovers_checks();
int logs_sessions_failures();

void game_tabs_checks();
void per_game_settings_checks();
void per_game_folder_checks();
void settings_upgrade_checks();
int game_settings_failures();

void mod_settings_types_checks();
void mod_layout_checks();
void mod_catalog_checks();
void mod_import_checks();
int mods_failures();

void explicit_layers_checks();
void implicit_layer_checks();
void implicit_release_checks();
void signature_checks();
int layer_registration_failures();

}  // namespace launcher_state_test_impl

void upscaler_service_game_checks();
int upscaler_failures();
