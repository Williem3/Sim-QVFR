// Offline check of the launcher's state: what the action bar says after Launch (launch_watch.h), the logs folder's
// retention, the session history, the game tabs, per-game settings, older versions' leftovers, and an elevated
// launch's explicit registrations (explicit_layers.h) on a scratch registry key.
// This file: the order the checks run in (the parts are listed in common.h).
#include "common.h"

using namespace launcher_state_test_impl;

int SIM_QVFR_TEST_MAIN() {
    signature_checks();
    per_game_settings_checks();
    per_game_folder_checks();
    settings_upgrade_checks();
    mod_catalog_checks();
    mod_import_checks();
    mod_settings_types_checks();
    mod_layout_checks();
    game_tabs_checks();
    launch_status_checks();
    crash_blame_checks();
    session_history_checks();
    log_retention_checks();
    log_retention_strict_checks();
    explicit_layers_checks();
    implicit_layer_checks();
    implicit_release_checks();
    leftovers_checks();
    upscaler_service_game_checks();  // last: it adds a mod's games to the process's list
    failures += crash_launch_failures() + logs_sessions_failures() + game_settings_failures() + mods_failures() +
                layer_registration_failures() + upscaler_failures();
    return test_result();
}
