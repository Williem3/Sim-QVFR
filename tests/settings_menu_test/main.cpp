// Offline check of the in-headset settings menu: selection, steps and ranges, the items per method,
// the ini round trip and the launch-size note; and that the panel image draws text and highlight.
// This file: the setup and the order the parts run in (common.h lists them).
#include "common.h"

using namespace simqvfr;
using namespace settings_menu_test_impl;

namespace {

// `sim_qvfr_tests settings_menu_test --render <lang folder> <code> <out folder>`: each page of the menu, drawn in that
// language, as page-<n>.bmp (32-bit, top-down), to look at a translation's fit without a game. Not part of the suite.
int render_pages(const char* folder, const char* code, const char* out) {
    lang::select(folder, std::wstring(code, code + std::strlen(code)));  // an ASCII code: de, pl, pt-BR
    SettingsMenu m;
    m.launch = {50, 39, 39};
    std::filesystem::create_directories(out);
    for (int page = 0; page < static_cast<int>(menu_pages(m).size()); ++page) {
        m.page = page;
        m.selected = 1;
        const std::vector<MenuLine> lines = menu_lines(m);
        const std::vector<uint32_t> px = draw_menu_panel(menu_title(m), menu_resolution(m), menu_stats(m), lines,
                                                         menu_notes(m), L"", menu_subtitle(m), L"", L"", false,
                                                         menu_tabs(m), m.page, 1);
        BITMAPFILEHEADER file{};
        BITMAPINFOHEADER info{sizeof(info), kPanelWidth, -kPanelHeight, 1, 32, BI_RGB};
        file.bfType = 0x4d42;
        file.bfOffBits = sizeof(file) + sizeof(info);
        file.bfSize = file.bfOffBits + static_cast<DWORD>(px.size() * 4);
        std::vector<uint8_t> bgra(px.size() * 4);
        for (size_t i = 0; i < px.size(); ++i) {  // RGBA8 premultiplied, over black
            const uint32_t c = px[i];
            bgra[i * 4 + 0] = static_cast<uint8_t>(c >> 16);
            bgra[i * 4 + 1] = static_cast<uint8_t>(c >> 8);
            bgra[i * 4 + 2] = static_cast<uint8_t>(c);
            bgra[i * 4 + 3] = 255;
        }
        std::ofstream f(std::filesystem::path(out) / ("page-" + std::to_string(page) + ".bmp"), std::ios::binary);
        f.write(reinterpret_cast<const char*>(&file), sizeof(file));
        f.write(reinterpret_cast<const char*>(&info), sizeof(info));
        f.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(bgra.size()));
    }
    return 0;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc >= 5 && std::strcmp(argv[1], "--render") == 0)
        return render_pages(argv[2], argv[3], argv[4]);
    SettingsMenu m;
    m.launch = {50, 39, 39};
    pages_and_steps_checks(m);
    SettingsMenu run;
    launch_size_checks(run);
    ini_lines_and_panel_checks(run);
    panel_place_checks();
    game_pages_checks();
    view_helmet_checks();
    focus_shape_checks();
    whole_shape_checks();
    shape_points_checks();
    horizontal_offset_checks();
    profile_checks();
    scroll_checks();
    hotkey_footer_checks();
    main_thread_core_checks();
    frame_generation_checks();
    only_changes_written_checks();
    own_dlss_checks();
    dlss_nr_checks();
    road_focus_checks();
    failures += menu_basics_failures() + pages_failures() + focus_shape_failures() + ini_and_dlss_failures();
    return test_result();
}
