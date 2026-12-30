// Offline check of the game-mod ABI (src/mod_api): PluginAdapter refuses tables of another ABI, too short or for
// another game; an entry beyond a table's size, a null one, or a query answered below 0 gets GameAdapter's default;
// every struct survives the trip core -> C table -> C++ mod -> core (AdapterMod over a recording GameAdapter); the mod
// is told which game it is in; and SCS Software's two games, still built in, reach the layer through one mod's tables.

#include "common.h"

using namespace mod_api_test_impl;

int SIM_QVFR_TEST_MAIN() {
    d3d12_multiview_append();
    refuses_other_tables();
    defaults_beyond_the_table();
    structs_round_trip();
    sized_structs();
    focus_images_through_the_tables();
    focus_images_path_for_any_mod();
    host_names_the_game();
    scs_through_the_tables();
    trust_rules();
    patches_game_code_tier();
    online_path_for_community_mods();
    core_refuses_newer_mods();
    scs_dll_through_the_loader();
    scs_dll_binds_older_cores();
    host_d3d11_hooks_on_warp();
    host_d3d11_copy_hooks_on_warp();
    host_table_filled();
    game_code_first_party_only();
    host_view_rects();
    host_view_rects_in_image();
    mod_reads_its_settings();
    sdk_example_loads();
    ac_mod_loads();
    mod_adds_a_game();
    online_path_fails_closed();
    mod_faults_turn_it_off();
    adapter_qvfr_through_the_tables();
    focus_views_through_the_tables();
    fixation_aim_through_the_tables();
    periphery_next_start_through_the_tables();
    framegen_paced_d3d12_through_the_tables();
    multi_view_remap_maths();
    framegen_through_the_tables();
    host_focus_mask_mesh();
    host_vectors_older_mod();
    host_vectors_volumes_older_mod();
    host_vectors_volumes_d3d12_older_mod();
    host_upscale_older_mod();
    if (failures) {
        std::printf("mod_api_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("mod_api_test: ok\n");
    return 0;
}
