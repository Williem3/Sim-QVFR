// Offline check of the in-headset settings menu: selection, steps and ranges, the items per method,
// the ini round trip and the launch-size note; and that the panel image draws text and highlight.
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
#include "test_util.h"

using namespace simqvfr;

namespace {

// `item`'s line on the current page (-1: not there).
int at(const SettingsMenu& m, MenuItem item) {
    const std::vector<MenuItem> items = menu_page_items(m);
    const auto it = std::find(items.begin(), items.end(), item);
    return it == items.end() ? -1 : static_cast<int>(it - items.begin());
}
bool has(const SettingsMenu& m, MenuItem item) { return at(m, item) >= 0; }
// Selects `item` on the current page; false when it isn't there.
bool pick(SettingsMenu& m, MenuItem item) {
    const int i = at(m, item);
    if (i < 0)
        return false;
    m.selected = i;
    return true;
}
// `item`'s line (an empty one when it isn't on the page).
MenuLine line_of(const SettingsMenu& m, MenuItem item) {
    const int i = at(m, item);
    return i < 0 ? MenuLine{} : menu_lines(m)[static_cast<size_t>(i)];
}
// Goes to `page`, the page switch selected; false when the menu has none.
bool go(SettingsMenu& m, MenuPage page) {
    const std::vector<MenuPage> pages = menu_pages(m);
    const auto it = std::find(pages.begin(), pages.end(), page);
    if (it == pages.end())
        return false;
    m.page = static_cast<int>(it - pages.begin());
    m.selected = 0;
    return true;
}
bool has_page(const SettingsMenu& m, MenuPage page) {
    const std::vector<MenuPage> pages = menu_pages(m);
    return std::find(pages.begin(), pages.end(), page) != pages.end();
}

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
    check(menu_items().size() == 10 && menu_items().front() == MenuItem::Periphery, "QVFR lists resolution first");
    // The tabs (the user's layout): Picture, Foveation, View, Headset, Game; their sections the launcher's cards.
    check(menu_pages(m) == std::vector<MenuPage>{MenuPage::Picture, MenuPage::Foveation, MenuPage::View, MenuPage::Headset,
                                                 MenuPage::Game} &&
              menu_tabs(m) == std::vector<std::wstring>{L"Picture", L"Foveation", L"View", L"Headset", L"Perf. Enhancers"},
          "the pages: Picture, Foveation, View, Headset and Game");
    {
        const std::vector<MenuItem> items = menu_page_items(m);
        check(items == std::vector<MenuItem>{MenuItem::Page, MenuItem::HeadResolution, MenuItem::Periphery, MenuItem::Density,
                                             MenuItem::Optimize},
              "Picture: the page switch, then the Resolution card, Auto-fit last");
        const std::vector<MenuLine> lines = menu_lines(m);
        check(lines[1].header && lines[1].label == L"Resolution" && lines[1].value.empty() && !lines[2].header,
              "the sections' headings: the launcher's card names, no value");
        check(menu_title(m) == L"Headset menu" && menu_page_name(m) == L"Picture" && lines[0].label == L"Page" &&
                  lines[0].value == L"Picture  1 of 5",
              "the title is the panel's launcher name; the page switch says which page of how many");
        SettingsMenu f = m;
        go(f, MenuPage::Foveation);
        check(menu_page_items(f) == std::vector<MenuItem>{MenuItem::Page, MenuItem::HeadFoveation, MenuItem::EyeTracking,
                                                          MenuItem::Width, MenuItem::Height, MenuItem::Shape, MenuItem::Corners,
                                                          MenuItem::Feather, MenuItem::FocusOffset, MenuItem::FocusOffsetX, MenuItem::GazeDeadzone,
                                                          MenuItem::Outline} &&
                  menu_page_name(f) == L"Foveation" && line_of(f, MenuItem::HeadFoveation).label == L"Foveation",
              "Foveation: its own tab, the launcher's Foveation card in its order");
    }
    check(menu_title(m) == L"Headset menu", "the title: the panel's name");

    // Up and Down skip the headings.
    menu_key(m, MenuKey::Down);
    check(m.selected == at(m, MenuItem::Periphery), "Down from the page switch skips the Resolution heading");
    menu_key(m, MenuKey::Up);
    check(m.selected == 0, "and Up from Periphery resolution skips it back to the page switch");
    menu_key(m, MenuKey::Up);
    check(m.selected == at(m, MenuItem::Optimize), "Up from the page switch wraps to the last line");
    menu_key(m, MenuKey::Down);
    check(m.selected == 0, "Down from the last wraps to the first");
    check(menu_section(m) == MenuItem::HeadResolution, "the section: the page's first for the page switch");
    {
        SettingsMenu f = m;
        go(f, MenuPage::Foveation);
        check(menu_section(f) == MenuItem::HeadFoveation && (pick(f, MenuItem::Feather), menu_section(f)) == MenuItem::HeadFoveation,
              "and the heading above a line");
    }
    {
        SettingsMenu o = m;
        pick(o, MenuItem::Optimize);
        const MenuValues before = o.values;
        check(!menu_key(o, MenuKey::Right) && o.optimizeRequest == 1 && o.values.periphery == before.periphery,
              "Optimize: Right asks the layer to run it, no value changes");
        check(!menu_key(o, MenuKey::Left) && o.optimizeRequest == -1, "Optimize: Left asks to undo");
        check(line_of(o, MenuItem::Optimize).label == L"Auto-fit to headset rate" &&
                  !line_of(o, MenuItem::Optimize).value.empty(),
              "Optimize's line before a run: how to use it");
        o.optimizeStatus = L"Running…";
        o.optimizeDetail = L"Measuring… keep driving";
        check(line_of(o, MenuItem::Optimize).value == L"Running…" && menu_subtitle(o) == L"Measuring… keep driving",
              "Optimize's status on its line, its detail under the title");
    }
    pick(m, MenuItem::Periphery);
    bool changed = menu_key(m, MenuKey::Left);
    check(changed && m.values.periphery == 45, "periphery steps by 5");
    for (int i = 0; i < 30; ++i)
        menu_key(m, MenuKey::Left);
    check(m.values.periphery == 10 && !menu_key(m, MenuKey::Left), "periphery stops at 10%, no change reported");
    go(m, MenuPage::Foveation);
    pick(m, MenuItem::Width);
    menu_key(m, MenuKey::Right);
    check(m.values.width == 36, "focus width steps by 1 (from the default 35)");
    pick(m, MenuItem::Outline);
    check(menu_key(m, MenuKey::Right) && m.values.outline && menu_key(m, MenuKey::Left) && !m.values.outline,
          "outline toggles either way");

    // Launch-size note: periphery or focus pixels above the launch.
    SettingsMenu over;
    over.launch = {50, 39, 39};
    check(!menu_over_launch(over), "the default values fit a launch at the defaults");
    over.values.density = 120;
    check(menu_over_launch(over), "more density than the launch is flagged");

    // The 14:19 run: launched at periphery 10%, density 120% over 30% x 25% (focus views 36% x 30% of
    // a 5190x4168 eye); then periphery 30% and density 100% over 43% x 42%.
    SettingsMenu run;
    run.launch = {10, 36, 30, 5190, 4168};
    run.values.periphery = 30;
    run.values.density = 100;
    run.values.width = 43;
    run.values.height = 42;
    const MenuFit fit = menu_fit(run);
    check(fit.peripheryCapped && std::lround(fit.periphery) == 10 && fit.focusCapped && std::lround(fit.densityX) == 84 &&
              std::lround(fit.densityY) == 71,
          "the run's values: periphery held at 10%, density 84% x 71% in effect (as the layer logged)");
    pick(run, MenuItem::Periphery);
    check(line_of(run, MenuItem::Periphery).capped && line_of(run, MenuItem::Periphery).value == L"30%  (10% now)" &&
              line_of(run, MenuItem::Density).capped && line_of(run, MenuItem::Density).value == L"100%  (84% x 71% now)" &&
              !line_of(run, MenuItem::Optimize).capped,
          "capped lines show the asked value and what is in effect");
    const std::vector<std::wstring> notes = menu_notes(run);
    check(notes.size() == 2 &&
              notes[0] == L"Focus area needs 2232x1751 px, 1868x1250 fits: lower Focus density, width or height" &&
              notes[1] == L"Periphery needs 1557x1250 px, the focus area leaves 519x417: lower Focus density or size to make room",
          "the notes say why, in pixels, and what to lower");
    const MenuResolution res = menu_resolution(run);
    check(res.shown && res.capped && res.max == L"4774x1250 (6.0 MP)" && res.current == L"4774x1250 (6.0 MP)" &&
              res.asked == L"7578x1751 (13.3 MP)",
          "the render target: max, now and asked");

    // The second test: inner lowered to 80% over a 30% x 25% box (focus 24% x 20%), then periphery 30%.
    SettingsMenu traded;
    traded.launch = run.launch;
    traded.values.periphery = 30;
    traded.values.density = 80;
    traded.values.width = 30;
    traded.values.height = 25;
    const MenuFit tradedFit = menu_fit(traded);
    const std::vector<std::wstring> tradedNotes = menu_notes(traded);
    check(tradedFit.peripheryCapped && tradedFit.peripheryByRoom && std::lround(tradedFit.periphery) == 22 &&
              !tradedFit.focusCapped && tradedNotes.size() == 1 &&
              tradedNotes[0] == L"Periphery needs 1557x1250 px, the focus area leaves 1142x917: lower Focus density or size to make room",
          "lowering the focus area makes room: periphery 22% in effect (above the launch 10%), the note says how much");
    traded.values.density = 50;  // focus 15% x 12.5%: room for 31%, the target's height allows 30%
    check(!menu_over_launch(traded) && menu_notes(traded).empty() && std::lround(menu_fit(traded).periphery) == 30,
          "with inner at 50% the asked periphery 30% fits");
    check(menu_resolution(traded).current == L"4672x1250 (5.8 MP)" && !menu_resolution(traded).capped,
          "and the target now is under the max");

    // The SCS corner path (quad/corner_fit.h), tester: the Performance profile asked a 20% periphery, the path
    // drew 25% (its least) and the menu said 20%. Now the menu says what the path draws.
    {
        const CornerFit raised = corner_fit(20, 25, 25, 140);
        check(raised.periphery == 25 && raised.peripheryRaised && !raised.peripheryByRoom && !raised.densityCapped &&
                  std::lround(raised.density * 100) == 140,
              "corner fit: 20% asked is raised to 25%, the 25% box at 140% kept");
        const CornerFit room = corner_fit(80, 25, 25, 140);
        check(room.periphery == 65 && room.peripheryByRoom && !room.peripheryRaised,
              "corner fit: 80% asked is held to the 65% the focus region leaves");
        const CornerFit dense = corner_fit(40, 60, 60, 200);
        check(dense.densityCapped && std::lround(dense.density * 100) == 125 && dense.periphery == 25,
              "corner fit: a 60% box at 200% is held to 125% (room for the least corner)");
        check(corner_fit(40, 0, 0, 100).periphery == 40 && corner_fit(40, 0, 0, 100).focusX == 0,
              "corner fit: no focus view, the corner as asked");

        SettingsMenu scs;
        scs.launch = {40, 35, 35, 6240, 6280};
        scs.launch.cornerFit = true;
        scs.values.periphery = 20;
        scs.values.density = 140;
        scs.values.width = 25;
        scs.values.height = 25;
        const MenuFit f = menu_fit(scs);
        check(f.peripheryCapped && f.peripheryRaised && std::lround(f.periphery) == 25 && !f.focusCapped &&
                  std::lround(f.densityX) == 140,
              "corner path: the menu has the periphery in effect (25%) and the density as asked");
        pick(scs, MenuItem::Periphery);
        check(line_of(scs, MenuItem::Periphery).capped && line_of(scs, MenuItem::Periphery).value == L"20%  (25% now)",
              "corner path: the periphery line shows 20% asked, 25% now");
        const std::vector<std::wstring> n = menu_notes(scs);
        check(n.size() == 1 && n[0] == L"Periphery below 25% isn't used in this game: 25% now",
              "corner path: the note says why");
        scs.values.periphery = 50;  // room for 65%: as asked, nothing capped
        check(!menu_fit(scs).peripheryCapped && std::lround(menu_fit(scs).periphery) == 50 && menu_notes(scs).empty(),
              "corner path: 50% fits beside the focus region");
        scs.values.periphery = 80;
        check(menu_fit(scs).peripheryByRoom && std::lround(menu_fit(scs).periphery) == 65,
              "corner path: 80% held to the room the focus region leaves, not the four views' launch rule");
    }

    // Center PPD and pixels saved, from what is in effect. 45.32 PPD at 100% density.
    SettingsMenu stats = run;
    stats.launch.nativePpd = 45.32;
    stats.values.periphery = 30;
    stats.values.density = 100;
    stats.values.width = 43;
    stats.values.height = 42;  // the capped run: density 84% in effect, views 10% and 36% x 30%
    const MenuStats st = menu_stats(stats);
    check(st.centerPpd == 38 && st.savedPercent == 88,
          "Center PPD follows the density in effect (45.32 x 84% = 38); 88% of the native pixels saved");
    SettingsMenu unknownPpd = stats;
    unknownPpd.launch.nativePpd = 0;
    check(menu_stats(unknownPpd).centerPpd == 0, "no PPD before ACE has rendered");
    {  // The focus mask: a game that masks (GameFeatures::focusMask) leaves the cut corners out of the pixels saved.
        SettingsMenu trap = stats;
        trap.values.shape = focus_shape_of({{-20, 50}, {20, 50}, {50, -50}, {-50, -50}});  // the top corners 30% in
        SettingsMenu masks = trap;
        masks.launch.focusMask = true;
        SettingsMenu maskOff = masks;
        maskOff.values.focusMask = false;
        SettingsMenu rounded = stats;
        rounded.launch.focusMask = true;
        rounded.values.corners = 100;
        const int plain = menu_stats(trap).savedPercent, masked = menu_stats(masks).savedPercent,
                  round = menu_stats(rounded).savedPercent;
        std::printf("     pixels saved: %d%% box, %d%% trapezoid masked, %d%% rounded masked\n", plain, masked, round);
        check(plain == st.savedPercent && menu_stats(maskOff).savedPercent == plain && masked > plain && round > plain &&
                  round < masked,
              "pixels saved: the trapezoid and the rounding count their masked corners where the game masks; nothing "
              "with focus_mask=0 or another game");
    }
    run.values.periphery = 10;
    run.values.density = 84;
    run.values.height = 35;  // 84% x 43% = 36.1%: still over 36%
    check(menu_notes(run).size() == 1 && menu_fit(run).focusCapped, "a value just over the launch still flags");
    run.values.width = 42;  // 84% x 42% = 35.3%, 84% x 35% = 29.4%: fits
    check(menu_notes(run).empty() && !line_of(run, MenuItem::Density).capped, "lowering the box makes it fit: no notes, no red");
    run.launch.nativeWidth = 0;
    run.values.density = 150;
    check(menu_notes(run).size() == 1 && menu_notes(run)[0].find(L"px") == std::wstring::npos,
          "without the native size the note has no pixels");

    // The ini: written keys read back.
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring ini = std::wstring(temp) + L"sim-qvfr-menu-test.ini";
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"experiment", L"eye_scale", L"40", ini.c_str());
    WritePrivateProfileStringW(L"experiment", L"focus_percent", L"31", ini.c_str());
    const MenuValues fromEyeScale = read_menu_values(ini.c_str());
    check(fromEyeScale.periphery == 40 && fromEyeScale.density == 129 && fromEyeScale.height == 31,
          "unset periphery and density follow eye_scale, as the launcher reads them");
    MenuValues v;
    v.periphery = 35;
    v.density = 110;
    v.width = 30;
    v.height = 25;
    v.feather = 12;
    v.corners = 60;
    v.outline = true;
    v.eyeTracking = false;
    v.overlay = {true, -12, 20, 30};
    check(write_menu_values(ini.c_str(), v), "the menu's keys are written");
    const MenuValues back = read_menu_values(ini.c_str());
    check(back.periphery == 35 && back.density == 110 && back.width == 30 && back.height == 25 && back.feather == 12 &&
              back.corners == 60 && back.outline && !back.eyeTracking && back.overlay == v.overlay,
          "and read back");
    check(GetPrivateProfileIntW(L"experiment", L"object_detail", -1, ini.c_str()) == -1,
          "object detail isn't written for a game without it");
    v.objectDetail = 40;
    write_menu_values(ini.c_str(), v, true);
    check(read_menu_values(ini.c_str()).objectDetail == 40, "object detail is written for a game with it, and read back");
    check(GetPrivateProfileIntW(L"quad", L"sharpen_percent", -1, ini.c_str()) == -1 && read_menu_values(ini.c_str()).sharpen == 0,
          "sharpening: not written for a game without it; unset reads as off");
    v.sharpen = 35;
    write_menu_values(ini.c_str(), v, false, false, true);
    check(GetPrivateProfileIntW(L"quad", L"sharpen_percent", -1, ini.c_str()) == 35 && read_menu_values(ini.c_str()).sharpen == 35,
          "sharpening: written for a game with it ([quad] sharpen_percent), and read back");
    v.sharpen = 0;
    check(GetPrivateProfileIntW(L"quad", L"periphery_texture_match", -1, ini.c_str()) == -1 &&
              read_menu_values(ini.c_str()).textureMatch == 100,
          "periphery texture match: not written for a game without it; unset reads as 100%");
    v.textureMatch = 40;
    write_menu_values(ini.c_str(), v, false, false, false, false, false, false, true);
    check(GetPrivateProfileIntW(L"quad", L"periphery_texture_match", -1, ini.c_str()) == 40 &&
              read_menu_values(ini.c_str()).textureMatch == 40,
          "periphery texture match: written for a game with it ([quad] periphery_texture_match), and read back");
    v.textureMatch = 100;
    check(GetPrivateProfileIntW(L"experiment", L"focus_quad_distance", -1, ini.c_str()) == -1 &&
              read_menu_values(ini.c_str()).focusQuadStep == kFocusQuadSteps - 1,
          "focus quad distance: not written without focus_layer=2; unset reads as 100 m");
    v.focusQuadStep = focus_quad_step(5);
    write_menu_values(ini.c_str(), v, false, true);
    check(GetPrivateProfileIntW(L"experiment", L"focus_quad_distance", -1, ini.c_str()) == 5 &&
              focus_quad_metres(read_menu_values(ini.c_str()).focusQuadStep) == 5,
          "focus quad distance: written in metres with focus_layer=2, and read back");
    DeleteFileW(ini.c_str());

    // Lines and the panel image: the launcher's names and values.
    SettingsMenu shown;
    pick(shown, MenuItem::Density);
    const std::vector<MenuLine> lines = menu_lines(shown);
    SettingsMenu shownFoveation = shown;
    go(shownFoveation, MenuPage::Foveation);
    check(lines[static_cast<size_t>(at(shown, MenuItem::Density))].selected && line_of(shown, MenuItem::Density).value == L"100%" &&
              line_of(shown, MenuItem::Periphery).label == L"Periphery resolution",
          "Picture's lines carry the launcher's labels and values, and the selection");
    shown = shownFoveation;
    check(line_of(shown, MenuItem::EyeTracking).label == L"Foveated mode" &&
              line_of(shown, MenuItem::EyeTracking).value == L"Eye tracked" &&
              line_of(shown, MenuItem::Shape).value == L"Rectangle" && line_of(shown, MenuItem::Corners).label == L"Corner radius" &&
              line_of(shown, MenuItem::FocusOffset).label == L"Gaze offset" && line_of(shown, MenuItem::FocusOffset).value == L"0°" &&
              line_of(shown, MenuItem::Outline).label == L"Show focus outline" && line_of(shown, MenuItem::Outline).value == L"Off",
          "Foveation's lines carry the launcher's labels and values");
    shown = SettingsMenu{};
    pick(shown, MenuItem::Density);

    // The vertical offset: each mode keeps its own, stepped by the one item, written to [quad].
    {
        SettingsMenu o;
        go(o, MenuPage::Foveation);
        pick(o, MenuItem::FocusOffset);
        o.values.eyeTracking = false;
        check(menu_key(o, MenuKey::Left) && menu_key(o, MenuKey::Left) && o.values.offset.fixed == -2 &&
                  o.values.offset.gaze == 0 && line_of(o, MenuItem::FocusOffset).value == L"2° down" &&
                  line_of(o, MenuItem::FocusOffset).label == L"Vertical position",
              "Fixed: the line is Vertical position (the launcher's), stepping the fixed offset");
        o.values.eyeTracking = true;
        check(menu_key(o, MenuKey::Right) && o.values.offset.gaze == 1 && o.values.offset.fixed == -2 &&
                  line_of(o, MenuItem::FocusOffset).value == L"1° up" && line_of(o, MenuItem::FocusOffset).label == L"Gaze offset",
              "Eye tracked: Gaze offset, leaving the fixed one");
        o.values.offset.gaze = kFocusOffsetMax;
        check(!menu_key(o, MenuKey::Right) && o.values.offset.gaze == kFocusOffsetMax, "clamped at the most");
        const std::wstring offsetIni = std::wstring(temp) + L"sim-qvfr-menu-test-offset.ini";
        DeleteFileW(offsetIni.c_str());
        check(write_menu_values(offsetIni.c_str(), o.values), "offsets written");
        const FocusOffset read = read_menu_values(offsetIni.c_str()).offset;
        check(read.fixed == -2 && read.gaze == kFocusOffsetMax, "negative and positive offsets read back");
        WritePrivateProfileStringW(L"quad", L"fixed_offset_y", L"-99", offsetIni.c_str());
        check(read_focus_offset(offsetIni.c_str()).fixed == -kFocusOffsetMax, "out-of-range offsets clamp");
        DeleteFileW(offsetIni.c_str());
        check(std::abs(offset_tan_y(0, 0)) < 1e-9 && std::abs(offset_tan_y(0, 45) - 1) < 1e-9 &&
                  std::abs(offset_tan_y(1, -45)) < 1e-9 && std::abs(offset_tan_y(std::tan(0.5), 10) - std::tan(0.5 + 3.14159265358979 / 18)) < 1e-9,
              "offset_tan_y turns the tangent by the angle");
    }

    // The gaze dead-zone: tenths of a degree, 0.5 a step, written to [quad] gaze_deadzone as degrees.
    {
        SettingsMenu d;
        go(d, MenuPage::Foveation);
        pick(d, MenuItem::GazeDeadzone);
        check(line_of(d, MenuItem::GazeDeadzone).label == L"Gaze dead-zone" && line_of(d, MenuItem::GazeDeadzone).value == L"1.5°",
              "the dead-zone at 1.5° by default");
        check(menu_key(d, MenuKey::Right) && d.values.gazeDeadzone == 20 && line_of(d, MenuItem::GazeDeadzone).value == L"2.0°",
              "it steps by 0.5°");
        for (int i = 0; i < 10; ++i)
            menu_key(d, MenuKey::Left);
        check(d.values.gazeDeadzone == 0 && line_of(d, MenuItem::GazeDeadzone).value == L"Off (follows every sample)", "down to 0: off");
        d.values.eyeTracking = false;
        check(!has(d, MenuItem::GazeDeadzone), "Fixed: no dead-zone line, as the launcher hides it");
        const std::wstring deadzoneIni = std::wstring(temp) + L"sim-qvfr-menu-test-deadzone.ini";
        DeleteFileW(deadzoneIni.c_str());
        check(read_gaze_deadzone(deadzoneIni.c_str()) == kGazeDeadzoneDefault, "unset reads as the default");
        d.values.gazeDeadzone = 25;
        write_menu_values(deadzoneIni.c_str(), d.values);
        wchar_t text[16] = {};
        GetPrivateProfileStringW(L"quad", L"gaze_deadzone", L"", text, 16, deadzoneIni.c_str());
        check(std::wstring(text) == L"2.5" && read_menu_values(deadzoneIni.c_str()).gazeDeadzone == 25,
              "written as degrees (2.5) and read back");
        WritePrivateProfileStringW(L"quad", L"gaze_deadzone", L"9", deadzoneIni.c_str());
        check(read_gaze_deadzone(deadzoneIni.c_str()) == kGazeDeadzoneMax, "out-of-range clamps to 5°");
        DeleteFileW(deadzoneIni.c_str());
    }

    // The Headset page (the launcher's Headset tab): the Headset menu, Performance overlay and Clock cards, their places
    // shown while they are on, stepped and written to [menu], [osd] and [clock] for the layer to move them.
    SettingsMenu moving;
    check(go(moving, MenuPage::Headset) && menu_page_name(moving) == L"Headset" && menu_subtitle(moving).empty() &&
              menu_page_items(moving) == std::vector<MenuItem>{MenuItem::Page, MenuItem::HeadMenu, MenuItem::MenuYaw,
                                                               MenuItem::MenuPitch, MenuItem::MenuWidth, MenuItem::HotkeyFooter,
                                                               MenuItem::HeadOverlay, MenuItem::Overlay, MenuItem::HeadClock,
                                                               MenuItem::Clock, MenuItem::Clock24},
          "the Headset page: the menu's card, the overlay's and the clock's, their places hidden while they're off");
    check(line_of(moving, MenuItem::MenuYaw).label == L"Horizontal" && line_of(moving, MenuItem::MenuYaw).value == L"22° left" &&
              line_of(moving, MenuItem::MenuPitch).label == L"Vertical" && line_of(moving, MenuItem::MenuPitch).value == L"23° down" &&
              line_of(moving, MenuItem::MenuWidth).label == L"Size" && line_of(moving, MenuItem::MenuWidth).value == L"20°" &&
              line_of(moving, MenuItem::Overlay).label == L"Show the overlay" && line_of(moving, MenuItem::Overlay).value == L"Off" &&
              line_of(moving, MenuItem::Clock).label == L"Show the clock" && line_of(moving, MenuItem::Clock).value == L"Off" &&
              line_of(moving, MenuItem::HeadOverlay).label == L"Performance overlay" && line_of(moving, MenuItem::HeadClock).label == L"Clock" &&
              line_of(moving, MenuItem::HeadMenu).label == L"Headset menu",
          "the launcher's names: Horizontal, Vertical, Size under each card's heading");
    pick(moving, MenuItem::Overlay);
    menu_key(moving, MenuKey::Right);  // overlay on: its place shows
    check(line_of(moving, MenuItem::OverlayYaw).value == L"0°" && line_of(moving, MenuItem::OverlayPitch).value == L"25° down" &&
              line_of(moving, MenuItem::OverlayWidth).value == L"19°",
          "the overlay on: its place in degrees (the default: low ahead)");
    pick(moving, MenuItem::OverlayYaw);
    for (int i = 0; i < 3; ++i)
        menu_key(moving, MenuKey::Right);
    pick(moving, MenuItem::OverlayPitch);
    menu_key(moving, MenuKey::Left);
    pick(moving, MenuItem::Clock);
    menu_key(moving, MenuKey::Right);
    check(line_of(moving, MenuItem::ClockYaw).value == L"22° right" && line_of(moving, MenuItem::ClockPitch).value == L"23° down" &&
              line_of(moving, MenuItem::ClockWidth).label == L"Size" && line_of(moving, MenuItem::ClockWidth).value == L"8°",
          "the clock on: its place and size (the launcher's Size, new on the menu)");
    pick(moving, MenuItem::ClockYaw);
    menu_key(moving, MenuKey::Left);
    pick(moving, MenuItem::ClockPitch);
    menu_key(moving, MenuKey::Right);
    pick(moving, MenuItem::ClockWidth);
    menu_key(moving, MenuKey::Right);
    check(line_of(moving, MenuItem::Clock24).label == L"24-hour clock" && line_of(moving, MenuItem::Clock24).value == L"Off",
          "the clock's 24-hour switch: off by default");
    pick(moving, MenuItem::Clock24);
    menu_key(moving, MenuKey::Right);
    pick(moving, MenuItem::MenuYaw);
    menu_key(moving, MenuKey::Left);
    menu_key(moving, MenuKey::Left);
    pick(moving, MenuItem::MenuWidth);
    menu_key(moving, MenuKey::Right);
    const auto movingIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_moving.ini").wstring();
    write_menu_values(movingIni.c_str(), moving.values);
    const MenuPlacement moved = read_menu_placement(movingIni.c_str());
    const OsdPlacement overlayMoved = read_osd_placement(movingIni.c_str());
    const ClockPlacement clockMoved = read_clock_placement(movingIni.c_str());
    const MenuValues reread = read_menu_values(movingIni.c_str());
    DeleteFileW(movingIni.c_str());
    check(overlayMoved == OsdPlacement{true, 3, -26, 19} && reread.overlay == overlayMoved &&
              line_of(moving, MenuItem::OverlayYaw).value == L"3° right",
          "the overlay turns on and moves: right 3 degrees and down 1, written to [osd] and read back");
    check(clockMoved == ClockPlacement{true, 21, -22, 9, true} && reread.clock == clockMoved &&
              line_of(moving, MenuItem::Clock).value == L"On" && line_of(moving, MenuItem::ClockYaw).value == L"21° right" &&
              line_of(moving, MenuItem::Clock24).value == L"On",
          "the clock turns on, moves left 1 and up 1, grows a degree and goes 24-hour, written to [clock] and read back");
    check(moved.yaw == -24 && moved.pitch == -23 && moved.width == 21 && reread.placement == moved &&
              line_of(moving, MenuItem::MenuYaw).value == L"24° left",
          "the menu moves itself: left 2 degrees and 1 degree wider, written to [menu] and read back");
    {  // The overlay's style and each card's look to show: on the Headset page while that card shows, written to [osd]
       // and [clock].
        SettingsMenu look;
        go(look, MenuPage::Headset);
        look.values.overlay.enabled = true;
        check(has(look, MenuItem::OverlayStyle) && line_of(look, MenuItem::OverlayStyle).value == L"Full" &&
                  line_of(look, MenuItem::LookToShow).value == L"Off" && !has(look, MenuItem::LookToShowDim),
              "overlay style Full and look to show Off by default; the opacity hidden while it is off");
        pick(look, MenuItem::OverlayStyle);
        menu_key(look, MenuKey::Right);
        pick(look, MenuItem::LookToShow);
        menu_key(look, MenuKey::Right);
        pick(look, MenuItem::LookToShowDim);
        menu_key(look, MenuKey::Right);
        menu_key(look, MenuKey::Right);
        check(line_of(look, MenuItem::OverlayStyle).value == L"Compact" && line_of(look, MenuItem::LookToShow).value == L"On" &&
                  line_of(look, MenuItem::LookToShowDim).label == L"Hidden opacity" &&
                  line_of(look, MenuItem::LookToShowDim).value == L"20%",
              "the style compact, look to show on, hidden opacity stepped 10% at a time");
        for (int i = 0; i < 10; ++i)
            menu_key(look, MenuKey::Right);
        check(look.values.overlay.lookDim == kLookDimMax, "hidden opacity: at most 60%");
        const auto lookIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_look.ini").wstring();
        write_menu_values(lookIni.c_str(), look.values);
        const OsdPlacement written = read_osd_placement(lookIni.c_str());
        DeleteFileW(lookIni.c_str());
        check(written.compact && written.lookToShow && written.lookDim == kLookDimMax,
              "the menu's style and look to show written as the layer reads them");
        look.values.eyeTracking = false;  // fixed foveation: nothing reveals the head-locked cards
        check(line_of(look, MenuItem::LookToShow).capped &&
                  line_of(look, MenuItem::LookToShow).value.find(L"eye tracking") != std::wstring::npos,
              "look to show without eye tracking says the cards stay visible");
        SettingsMenu clockOnly;
        go(clockOnly, MenuPage::Headset);
        clockOnly.values.clock.enabled = true;
        check(has(clockOnly, MenuItem::ClockLookToShow) && !has(clockOnly, MenuItem::LookToShow) &&
                  !has(clockOnly, MenuItem::OverlayStyle) && !has(clockOnly, MenuItem::ClockLookDim),
              "the clock alone: its own look to show, not the overlay's, no overlay style");
        // The clock's own look to show and opacity, apart from the overlay's.
        look.values.eyeTracking = true;
        look.values.clock.enabled = true;
        pick(look, MenuItem::ClockLookToShow);
        menu_key(look, MenuKey::Right);
        pick(look, MenuItem::ClockLookDim);
        menu_key(look, MenuKey::Right);
        menu_key(look, MenuKey::Right);
        check(line_of(look, MenuItem::ClockLookToShow).value == L"On" && line_of(look, MenuItem::ClockLookDim).value == L"20%" &&
                  look.values.overlay.lookDim == kLookDimMax,
              "the clock's look to show on at 20%, the overlay's 60% left as it was");
        const auto bothIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_look2.ini").wstring();
        write_menu_values(bothIni.c_str(), look.values);
        const ClockPlacement clockWritten = read_clock_placement(bothIni.c_str());
        const OsdPlacement overlayWritten = read_osd_placement(bothIni.c_str());
        DeleteFileW(bothIni.c_str());
        check(clockWritten.lookToShow && clockWritten.lookDim == 20 && overlayWritten.lookDim == kLookDimMax,
              "each card's look to show written to its own section");
        pick(look, MenuItem::LookToShow);
        menu_key(look, MenuKey::Right);
        check(!look.values.overlay.lookToShow && look.values.clock.lookToShow,
              "the overlay's look to show off, the clock's stays on");
    }
    {  // The overlay's Regulator gauges: only for a game with a GPU regulator (RF2), while the overlay shows;
       // written to [osd] regulator_gauges.
        SettingsMenu g;
        go(g, MenuPage::Headset);
        g.values.overlay.enabled = true;
        check(!has(g, MenuItem::RegulatorGauges), "regulator gauges: no switch in a game without a GPU regulator");
        g.launch.regulator = true;
        check(has(g, MenuItem::RegulatorGauges) && line_of(g, MenuItem::RegulatorGauges).label == L"Regulator gauges" &&
                  line_of(g, MenuItem::RegulatorGauges).value == L"On",
              "regulator gauges: on by default, with the overlay's settings");
        pick(g, MenuItem::RegulatorGauges);
        menu_key(g, MenuKey::Right);
        check(!g.values.overlay.regulatorGauges && line_of(g, MenuItem::RegulatorGauges).value == L"Off",
              "regulator gauges: switched off");
        const auto gaugesIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_gauges.ini").wstring();
        write_menu_values(gaugesIni.c_str(), g.values);
        const OsdPlacement written = read_osd_placement(gaugesIni.c_str());
        DeleteFileW(gaugesIni.c_str());
        check(!written.regulatorGauges, "regulator gauges: the menu's off written as the layer reads it");
        g.values.overlay.regulatorGauges = true;
        g.values.overlay.compact = true;
        check(line_of(g, MenuItem::RegulatorGauges).value.find(L"full style") != std::wstring::npos,
              "regulator gauges: in the compact style it says they show with the full one");
        g.values.overlay.enabled = false;
        check(!has(g, MenuItem::RegulatorGauges), "regulator gauges: hidden with the overlay off");
    }
    {  // Vision (a game with one eye off, LMU): the Picture page's last card.
        SettingsMenu e;
        e.launch.eyeOff = true;
        const std::vector<MenuItem> items = menu_page_items(e);
        check(items.size() >= 2 && items[items.size() - 2] == MenuItem::HeadVision && items.back() == MenuItem::EyeOff &&
                  line_of(e, MenuItem::HeadVision).label == L"Vision" && (go(e, MenuPage::Headset), !has(e, MenuItem::EyeOff)),
              "Eye off: under Vision, the Picture page's last card (not on Headset)");
    }
    const std::vector<uint32_t> pixels = draw_menu_panel(menu_title(shown), menu_resolution(shown), menu_stats(shown), lines,
                                                         {}, L"hint", L"", L"", L"", false, menu_tabs(shown), shown.page);
    bool alpha = !pixels.empty(), highlight = false, bright = false, red = false;
    const auto alphaAt = [&](int x, int y) { return pixels[static_cast<size_t>(y) * kPanelWidth + x] >> 24; };
    // Translucent inside, rounded corners clear (and black: premultiplied).
    alpha = alphaAt(kPanelWidth / 2, kPanelHeight / 2) == 0xe6 && alphaAt(40, 0) == 0xe6 && alphaAt(0, 0) == 0 &&
            alphaAt(kPanelWidth - 1, kPanelHeight - 1) == 0 && alphaAt(0, kPanelHeight - 1) == 0 && pixels[0] == 0;
    const uint32_t highlightRgb = panel_rgba(0x0a6e78, 0xe6) & 0xffffff;  // kHighlight, premultiplied
    for (uint32_t p : pixels) {
        highlight |= (p & 0xffffff) == highlightRgb;
        bright |= (p & 0xff) > 0xc0 && ((p >> 8) & 0xff) > 0xc0;
        red |= (p & 0xff) > 0xc0 && ((p >> 8) & 0xff) < 0x90;
    }
    check(pixels.size() == static_cast<size_t>(kPanelWidth) * kPanelHeight && alpha && highlight && bright && !red,
          "the panel draws its background, the tabs and the selected row and text; nothing red when everything fits");
    {  // The tab strip: the current page's tab filled with the highlight, under the title.
        int filled = 0;
        for (int x = 0; x < kPanelWidth; ++x)
            filled += (pixels[static_cast<size_t>(80 + 24) * kPanelWidth + x] & 0xffffff) == highlightRgb;
        check(filled > 60, "the tab strip marks the current page");
    }
    run.launch.nativeWidth = 5190;
    run.values = MenuValues{};
    run.values.periphery = 30;
    const std::vector<uint32_t> cappedPixels =
        draw_menu_panel(L"Picture", menu_resolution(run), menu_stats(run), menu_lines(run), menu_notes(run), L"hint");
    bool cappedRed = false;
    for (uint32_t p : cappedPixels)
        cappedRed |= (p & 0xff) > 0xc0 && ((p >> 8) & 0xff) < 0x90;
    check(cappedRed, "a capped value and its note draw in red");

    // The panel's place: straight ahead and a little low, 33 degrees (its first place); turned, it still faces the eye.
    const MenuPose first = menu_pose(MenuPlacement{0, -4, 33}, static_cast<float>(kPanelHeight) / kPanelWidth);
    check(std::fabs(first.width - 0.48f) < 0.01f && std::fabs(first.position[1] + 0.056f) < 0.005f &&
              std::fabs(first.position[2] + 0.8f) < 0.005f && std::fabs(first.position[0]) < 1e-6f,
          "menu placement: 33 degrees a little low is 0.48 m wide, 0.8 m ahead");
    const MenuPose lowLeft = menu_pose(MenuPlacement{}, static_cast<float>(kPanelHeight) / kPanelWidth);
    check(lowLeft.position[0] < 0 && lowLeft.position[1] < 0 && std::fabs(lowLeft.width - 0.28f) < 0.01f,
          "menu placement: the default is low on the left, 0.28 m wide");
    const MenuPose turned = menu_pose(MenuPlacement{30, 20, 40}, 0.75f);
    // The quad's +Z, rotated by its orientation, points back along -position.
    const float qx = turned.orientation[0], qy = turned.orientation[1], qz = turned.orientation[2], qw = turned.orientation[3];
    const float zx = 2 * (qx * qz + qw * qy), zy = 2 * (qy * qz - qw * qx), zz = 1 - 2 * (qx * qx + qy * qy);
    check(turned.position[0] > 0 && turned.position[1] > 0 && std::fabs(zx + turned.position[0] / kMenuDistance) < 1e-4f &&
              std::fabs(zy + turned.position[1] / kMenuDistance) < 1e-4f &&
              std::fabs(zz + turned.position[2] / kMenuDistance) < 1e-4f,
          "menu placement: right of and above ahead, the panel faces the eye");
    const auto placementIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_placement.ini").wstring();
    WritePrivateProfileStringW(L"menu", L"yaw", L"-50", placementIni.c_str());
    WritePrivateProfileStringW(L"menu", L"pitch", L"-7", placementIni.c_str());
    const MenuPlacement read = read_menu_placement(placementIni.c_str());
    DeleteFileW(placementIni.c_str());
    check(read.yaw == -kMenuYawMax && read.pitch == -7 && read.width == MenuPlacement{}.width,
          "menu placement: [menu] reads negative degrees, clamps them and defaults the rest");

    // The pages a game's features give, and the page switch.
    {
        SettingsMenu c;
        c.launch = {50, 39, 39};
        check(menu_pages(c).size() == 5 && menu_subtitle(c).empty(), "five pages, nothing under the title");
        {
            // The upscaler service's page (a game a mod brings, its mod's upscale_start done: layer/menu.cpp sets
            // ownDlss with serviceDlss): on, the focus views' mode, the presets and texture sharpening under DLSS; the
            // Upscaler row and FSR's version under FSR; never the light glow (one game's tuning). Before a start
            // (ownDlss false) no DLSS section. Control: Sim-QVFR's own DLSS page (serviceDlss false) keeps its light glow.
            SettingsMenu none = c;
            SettingsMenu svc = c;
            svc.launch.ownDlss = svc.launch.serviceDlss = svc.launch.fsr = svc.launch.sharpeningReady = true;
            svc.values.dlss.on = true;
            SettingsMenu own = svc;
            own.launch.serviceDlss = false;
            const bool pagesOk =
                go(none, MenuPage::Picture) && go(svc, MenuPage::Picture) && go(own, MenuPage::Picture);
            check(pagesOk && !has(none, MenuItem::HeadDlss) && has(svc, MenuItem::HeadDlss) &&
                      has(svc, MenuItem::DlssOn) && has(svc, MenuItem::DlssUpscaler) &&
                      has(svc, MenuItem::DlssFocusMode) && has(svc, MenuItem::DlssFocusPreset) &&
                      has(svc, MenuItem::DlssEyePreset) && has(svc, MenuItem::DlssSharpening) &&
                      !has(svc, MenuItem::DlssLightGlow) && !has(svc, MenuItem::DlssFsrVersion),
                  "the upscaler service's DLSS page: on, upscaler, focus mode, presets, texture sharpening; no light "
                  "glow; none before a mod's start");
            svc.values.dlss.upscaler = 1;
            check(has(svc, MenuItem::DlssFsrVersion) && has(svc, MenuItem::DlssFocusMode) &&
                      has(svc, MenuItem::DlssSharpening) && !has(svc, MenuItem::DlssFocusPreset) &&
                      !has(svc, MenuItem::DlssLightGlow),
                  "the upscaler service under FSR: FSR's version, focus mode, texture sharpening; no presets, no light "
                  "glow");
            check(has(own, MenuItem::DlssLightGlow), "control: Sim-QVFR's own DLSS page keeps its light glow");
            // The flags as layer/menu.cpp computes them (layer/menu_features.h menu_dlss_flags), not set by hand.
            layer::MenuDlssInputs in;
            in.ngxBuilt = in.fsrBuilt = in.rtx = true;
            in.views4Room = true;
            MenuLaunch lmuL{}, atsL{}, acOff{}, acOn{}, acNone{}, lmuSvc{};
            layer::menu_dlss_flags(lmuL, lmu::kGame.features, in);
            games::GameFeatures scs{};
            scs.sideLoadedDlss = scs.layerMultiView = true;  // the SCS games' DLSS in their TAA chain
            layer::menu_dlss_flags(atsL, scs, in);
            layer::menu_dlss_flags(acOff, ac::kGame.features, in);  // no mod's start yet
            layer::MenuDlssInputs svcIn = in;
            svcIn.servicePage = true;
            layer::menu_dlss_flags(acOn, ac::kGame.features, svcIn);
            layer::menu_dlss_flags(lmuSvc, lmu::kGame.features, svcIn);
            layer::MenuDlssInputs bare = svcIn;
            bare.ngxBuilt = bare.fsrBuilt = false;
            layer::menu_dlss_flags(acNone, ac::kGame.features, bare);
            check(lmuL.ownDlss && !lmuL.serviceDlss && lmuL.nrPage && !lmuL.fsr && !lmuL.fsrPc && atsL.ownDlss &&
                      atsL.dlssInGameChain && atsL.fsr && !atsL.nrPage && !atsL.serviceDlss && lmuSvc.ownDlss &&
                      !lmuSvc.serviceDlss && lmuSvc.nrPage,
                  "menu_dlss_flags: LMU's own page with DLSS-NR, the SCS games' in their chain with FSR, as before (a "
                  "mod's start in LMU's process changes nothing)");
            check(!acOff.ownDlss && !acOff.serviceDlss && acOn.ownDlss && acOn.serviceDlss && acOn.fsr &&
                      acOn.sharpeningReady && !acOn.nrPage && !acOn.dlssInGameChain && !acNone.ownDlss,
                  "menu_dlss_flags: a mod's game gets the service's page only after a start (FSR's row, texture "
                  "sharpening live, no DLSS-NR); none in a build without NGX and FSR");
            SettingsMenu fromFlags = c;
            layer::menu_dlss_flags(fromFlags.launch, ac::kGame.features, svcIn);
            fromFlags.values.dlss.on = true;
            check(go(fromFlags, MenuPage::Picture) && has(fromFlags, MenuItem::DlssOn) &&
                      has(fromFlags, MenuItem::DlssUpscaler) && !has(fromFlags, MenuItem::DlssLightGlow),
                  "the service's page from the computed flags: on, the Upscaler row, no light glow");
            // 2026-12-17: Assetto Corsa's mod applies no mip bias: no Texture sharpening row, and the rebuild note
            // doesn't except it. Control: a service game whose mod may apply it (svc above) keeps the row.
            const auto names_sharpening = [](SettingsMenu m) {  // the DLSS section's notes
                bool named = false;
                if (pick(m, MenuItem::DlssOn))
                    for (const std::wstring& n : menu_notes(m))
                        named |= n.find(L"texture sharpening") != std::wstring::npos;
                return named;
            };
            bool sharpeningNoted = names_sharpening(fromFlags);
            fromFlags.values.dlss.upscaler = 1;
            const bool fsrRow = has(fromFlags, MenuItem::DlssSharpening);
            sharpeningNoted |= names_sharpening(fromFlags);
            fromFlags.values.dlss.upscaler = 0;
            SettingsMenu withRow = fromFlags;
            withRow.launch.noTextureSharpening = false;
            check(acOn.noTextureSharpening && !lmuL.noTextureSharpening && !has(fromFlags, MenuItem::DlssSharpening) &&
                      !fsrRow && !sharpeningNoted && has(svc, MenuItem::DlssSharpening) &&
                      has(withRow, MenuItem::DlssSharpening) && names_sharpening(withRow),
                  "Assetto Corsa's DLSS page: no Texture sharpening under DLSS or FSR, no note naming it; a service "
                  "game's page without the flag keeps it");
        }
        {
            // A game without the FOV crop, the helmet or live resolution (ACC): no View page, and a note
            // that resolution changes apply at the next launch.
            SettingsMenu g = c;
            g.launch.cropPage = g.launch.helmetPage = g.launch.liveResolution = false;
            bool next = false;
            for (const std::wstring& n : menu_notes(g))
                next |= n.find(L"next launch") != std::wstring::npos;
            check(menu_pages(g).size() == 4 && !has_page(g, MenuPage::View) && next,
                  "a game without crop, helmet or live resolution: no View page, resolution at the next launch");
        }
        {
            // ACE's Four views (the API path on the core's multi-view service): its focus views at DLAA, so no Focus
            // views mode row, the two presets kept with a note saying when they apply; the periphery at its launch
            // size until the next launch: the next-launch note and "(N% now)". ACE's replay route (API path, no
            // multi-view) and ACC (its DLSS on four views) keep their rows and notes as before.
            SettingsMenu ace = c;
            ace.launch.apiPath = ace.launch.apiDlss = true;
            ace.launch.liveResolution = ace.launch.peripheryNextStart = false;  // the replay route (menu.cpp)
            SettingsMenu four = ace;
            four.launch.apiMultiView = four.launch.liveResolution = four.launch.peripheryNextStart = true;
            SettingsMenu accDlss = c;
            accDlss.launch.apiDlss = true;
            const auto noted = [](const SettingsMenu& m, const wchar_t* text) {
                bool found = false;
                for (const std::wstring& n : menu_notes(m)) found |= n.find(text) != std::wstring::npos;
                return found;
            };
            const auto dlssPage = [&](SettingsMenu m, bool& mode, bool& presets, bool& dlaaNote, bool& stutterNote) {
                go(m, MenuPage::Picture);
                mode = has(m, MenuItem::DlssFocusMode);
                presets = has(m, MenuItem::DlssFocusPreset) && has(m, MenuItem::DlssEyePreset);
                pick(m, MenuItem::DlssFocusPreset);
                dlaaNote = noted(m, L"A preset applies a moment after you pick it");
                stutterNote = noted(m, L"restarts DLSS for a moment");
            };
            bool fMode, fPresets, fDlaa, fStutter, rMode, rPresets, rDlaa, rStutter, aMode, aPresets, aDlaa, aStutter;
            dlssPage(four, fMode, fPresets, fDlaa, fStutter);
            dlssPage(ace, rMode, rPresets, rDlaa, rStutter);
            dlssPage(accDlss, aMode, aPresets, aDlaa, aStutter);
            const wchar_t* kNext = L"Periphery resolution applies at the next launch in this game";
            SettingsMenu fourLow = four, aceLow = ace;
            fourLow.values.periphery = aceLow.values.periphery = 30;
            go(fourLow, MenuPage::Picture);
            go(aceLow, MenuPage::Picture);
            const std::wstring fourValue = line_of(fourLow, MenuItem::Periphery).value,
                               aceValue = line_of(aceLow, MenuItem::Periphery).value;
            const bool fourNotes = noted(fourLow, kNext) && !noted(fourLow, L"applies now up to its launch value");
            const bool aceNotes = !noted(aceLow, kNext) && noted(aceLow, L"applies now up to its launch value");
            std::printf(
                "settings menu gate four views: mode row %d presets %d DLAA note %d stutter note %d; periphery 30%% "
                "shows '%ls', next-launch note %d -> %s\n",
                fMode, fPresets, fDlaa, fStutter, fourValue.c_str(), fourNotes,
                fMode && fPresets && fDlaa && !fStutter && fourValue == L"30%  (50% now)" && fourNotes ? "PASS"
                                                                                                       : "CHECK");
            std::printf(
                "settings menu gate four views control: the replay route mode row %d stutter note %d, periphery '%ls' "
                "live note %d; ACC mode row %d -> %s\n",
                rMode, rStutter, aceValue.c_str(), aceNotes, aMode,
                rMode && rStutter && !rDlaa && aceValue == L"30%" && aceNotes && aMode && aStutter && !aDlaa
                    ? "FAIL as it must (as before)"
                    : "CHECK");
            check(fMode && fPresets && fDlaa && !fStutter && fourValue == L"30%  (50% now)" && fourNotes,
                  "four views: the Focus views mode row, the presets with their note, the periphery held at its "
                  "launch size with the next-launch note");
            // The Focus views row in each state the core reports: below DLAA running (the drawn and the asked size),
            // held at DLAA with the reason and the size drawn instead ("(DLAA now)" on the row), nothing decided yet.
            // Control: the old rule (the row hidden in four views) fails it.
            struct Want {
                FocusModeOff off;
                int scale;
                const wchar_t* value;
                bool capped;
                const wchar_t* why;  // a note holding this (null: none of the reasons)
                const wchar_t* size;
            };
            const Want wants[] = {
                {FocusModeOff::None, 67, L"Quality (67%)", false, nullptr, L"drawn at 1098x1098, upscaled by DLSS"},
                {FocusModeOff::None, 100, L"DLAA", false, nullptr, L"drawn at the size asked, 1640x1640"},
                {FocusModeOff::Unknown, 67, L"Quality (67%)", false, nullptr, nullptr},
                {FocusModeOff::ModNotAsked, 67, L"Quality (67%)  (DLAA now)", true, L"hasn't taken this mode",
                 L"Drawn at DLAA for now: 1640x1640 each"},
                {FocusModeOff::Refused, 50, L"Performance (50%)  (DLAA now)", true, L"until you pick another mode",
                 L"Drawn at DLAA for now: 1640x1640 each"},
                {FocusModeOff::KeyOff, 67, L"Quality (67%)  (DLAA now)", true, L"ace_multiview_focus_upscale=0",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::TexturesOff, 67, L"Quality (67%)  (DLAA now)", true, L"ace_multiview_focus_textures=0",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::TexturesRefused, 58, L"Balanced (58%)  (DLAA now)", true, L"refused or not made",
                 L"Drawn at DLAA for now"},
                // (the game's MSAA: the row shows it, fixed, and the note says why; no "Drawn at DLAA")
                {FocusModeOff::Msaa, 67, L"MSAA (the game's)", false, L"DLSS modes don't apply", nullptr},
                {FocusModeOff::NoFocusAa, 67, L"Quality (67%)  (DLAA now)", true, L"is FSR, or off",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::Settling, 67, L"Quality (67%)  (DLAA now)", true, L"Starting the lower mode",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::Backoff, 50, L"Performance (50%)  (DLAA now)", true, L"waiting before the lower mode",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::Capped, 58, L"Balanced (58%)  (DLAA now)", true, L"to spare NVIDIA's driver",
                 L"Drawn at DLAA for now"},
                {FocusModeOff::TooSmall, 50, L"Performance (50%)  (DLAA now)", true, L"too small to draw smaller",
                 L"Drawn at DLAA for now"},
                // (the mod's budget on its DLSS creations: the mode before still runs, DLAA asked too)
                {FocusModeOff::Waiting, 50, L"Performance (50%)  (waits)", true, L"your mode follows within a minute",
                 L"The mode before still runs: each focus view drawn at 1640x1640, output 1640x1640"},
                {FocusModeOff::Waiting, 100, L"DLAA  (waits)", true, L"your mode follows at the next launch",
                 L"The mode before still runs"},
                {FocusModeOff::Waiting, 58, L"Balanced (58%)  (waits)", true,
                 L"your focus size follows within a minute", L"The focus size before still runs"},
            };
            int rowsWrong = 0;
            for (const Want& want : wants) {
                SettingsMenu m = four;
                m.values.dlss.focusScale = want.scale;
                m.focusMode.off = want.off;
                m.focusMode.waitWhy = want.off == FocusModeOff::Waiting ? (want.scale == 100  ? 2
                                                                           : want.scale == 58 ? 5
                                                                                              : 1)
                                                                        : 0;
                if (want.off != FocusModeOff::Unknown) {
                    const bool below = want.off == FocusModeOff::None && want.scale < 100;
                    m.focusMode.outW = m.focusMode.outH = 1640;
                    m.focusMode.drawnW = m.focusMode.drawnH = below ? 1098 : 1640;
                }
                go(m, MenuPage::Picture);
                pick(m, MenuItem::DlssFocusMode);
                const MenuLine row = line_of(m, MenuItem::DlssFocusMode);
                const bool ok = row.value == want.value && row.capped == want.capped &&
                                (!want.why || noted(m, want.why)) && (!want.size || noted(m, want.size)) &&
                                noted(m, L"A preset applies a moment after you pick it") &&
                                (want.why || !noted(m, L"Drawn at DLAA for now"));
                rowsWrong += ok ? 0 : 1;
                std::printf("     focus views row: off %d at %d%%: '%ls' capped %d notes:", static_cast<int>(want.off),
                            want.scale, row.value.c_str(), row.capped ? 1 : 0);
                for (const std::wstring& n : menu_notes(m)) std::printf(" [%ls]", n.c_str());
                std::printf("%s\n", ok ? "" : "  <- CHECK");
            }
            std::printf("settings menu gate four views focus mode rows: %zu states, %d wrong -> %s\n", std::size(wants),
                        rowsWrong, rowsWrong == 0 ? "PASS" : "CHECK");
            std::printf(
                "settings menu gate four views focus mode rows control: the old rule (the row hidden in four views) "
                "row shown=%d -> %s\n",
                fMode ? 1 : 0, !fMode ? "CHECK (the row hidden)" : "FAIL as it must");
            check(rowsWrong == 0, "four views: the Focus views row and its note in each state the core reports");
            // The game's anti-aliasing and the core's cap (2026-12-22): under MSAA (the core's rooms or the mod's word)
            // the row reads "MSAA (the game's)", dim, and the keys don't change it; capped, Focus density shows what is
            // drawn and the note says capped and why, never "at the size asked"; under the game's FSR the held note
            // says what is drawn. Control: the same states not said (a mod without gameAa, a core cap not seen) give
            // today's words.
            {
                const auto state = [&](MenuFocusMode::GameAa aa, FocusModeOff off, int scale, bool capped) {
                    SettingsMenu m = four;
                    m.values.dlss.focusScale = scale;
                    m.values.density = 100;  // (fits the launch: the menu's own fit says nothing)
                    m.focusMode.off = off;
                    m.focusMode.gameAa = aa;
                    m.focusMode.outW = m.focusMode.outH = m.focusMode.drawnW = m.focusMode.drawnH = 2064;
                    m.focusMode.capped = capped;
                    m.focusMode.capMsaa = capped && aa == MenuFocusMode::GameAa::Msaa;  // (the off switch's cap)
                    m.focusMode.askedW = m.focusMode.askedH = capped ? 2400 : 0;
                    m.focusMode.densitySent = 100;  // (the value the core was given: the menu's)
                    return m;
                };
                using A = MenuFocusMode::GameAa;
                const auto keyed = [&](SettingsMenu m) {
                    go(m, MenuPage::Picture);
                    pick(m, MenuItem::DlssFocusMode);
                    const int before = m.values.dlss.focusScale;
                    menu_key(m, MenuKey::Right);
                    return m.values.dlss.focusScale != before;
                };
                SettingsMenu msaa = state(A::Msaa, FocusModeOff::None, 100, true);
                go(msaa, MenuPage::Picture);
                pick(msaa, MenuItem::DlssFocusMode);
                const MenuLine msaaRow = line_of(msaa, MenuItem::DlssFocusMode);
                const bool msaaNotes =
                    noted(msaa,
                          L"The game's anti-aliasing is MSAA: the focus views use it too, and DLSS modes don't "
                          L"apply. Lower Focus density to draw fewer pixels.") &&
                    noted(msaa,
                          L"MSAA: the focus views can't be larger than the eye's own size yet. Drawn at "
                          L"2064x2064.") &&
                    !noted(msaa, L"the size asked");
                {  // MSAA with multisampled focus textures: a cap that stands for memory isn't said to be MSAA's
                    SettingsMenu memCap = state(A::Msaa, FocusModeOff::None, 100, true);
                    memCap.focusMode.capMsaa = false;
                    go(memCap, MenuPage::Picture);
                    pick(memCap, MenuItem::DlssFocusMode);
                    const bool general =
                        noted(memCap, L"can't be larger than the eye's own size now (the log says why)");
                    const bool msaaYet = noted(memCap, L"can't be larger than the eye's own size yet");
                    SettingsMenu noCap = state(A::Msaa, FocusModeOff::None, 100, false);
                    go(noCap, MenuPage::Picture);
                    pick(noCap, MenuItem::DlssFocusMode);
                    const bool noCapQuiet = !noted(noCap, L"can't be larger than the eye's own size");
                    const bool ok = general && !msaaYet && noCapQuiet;
                    std::printf(
                        "settings_menu gate msaa cap note: a memory cap under MSAA says the general note=%d, MSAA's "
                        "'yet'=%d; no cap: quiet=%d -> %s\n",
                        general ? 1 : 0, msaaYet ? 1 : 0, noCapQuiet ? 1 : 0, ok ? "PASS" : "CHECK");
                    check(ok, "settings menu: under MSAA the cap note only when a cap stands, MSAA's only for its own");
                    std::printf(
                        "settings_menu gate msaa cap note control: the off switch's cap says MSAA's 'yet'=%d -> %s\n",
                        noted(msaa, L"can't be larger than the eye's own size yet") ? 1 : 0,
                        noted(msaa, L"can't be larger than the eye's own size yet") ? "FAIL as it must" : "CHECK");
                }
                const bool msaaKey = keyed(msaa);
                pick(msaa, MenuItem::Density);
                const std::wstring msaaDensity = line_of(msaa, MenuItem::Density).value;
                SettingsMenu pending = msaa;  // (a live density change not given to the core yet: no figure)
                pending.values.density = 90;
                const std::wstring pendingDensity = line_of(pending, MenuItem::Density).value;
                SettingsMenu dlaaCap = state(A::Dlss, FocusModeOff::None, 100, true);
                go(dlaaCap, MenuPage::Picture);
                pick(dlaaCap, MenuItem::DlssFocusMode);
                const bool capNote = noted(dlaaCap,
                                           L"can't be larger than the eye's own size now (the log says why). "
                                           L"Drawn at 2064x2064.") &&
                                     !noted(dlaaCap, L"the size asked");
                SettingsMenu fsrPlain = state(A::Fsr, FocusModeOff::NoFocusAa, 67, false);
                go(fsrPlain, MenuPage::Picture);
                pick(fsrPlain, MenuItem::DlssFocusMode);
                const bool fsrNote = noted(fsrPlain,
                                           L"The game's anti-aliasing is FSR: focus modes need its DLSS "
                                           L"(DLAA) for now, and the focus views are drawn without "
                                           L"anti-aliasing.") &&
                                     !noted(fsrPlain, L"Drawn at DLAA for now");
                SettingsMenu fsrOther = state(A::Fsr, FocusModeOff::Backoff, 67, false);
                go(fsrOther, MenuPage::Picture);
                pick(fsrOther, MenuItem::DlssFocusMode);
                const bool fsrOtherNote = noted(fsrOther, L"waiting before the lower mode") &&
                                          noted(fsrOther, L"focus modes need its DLSS (DLAA) for now.") &&
                                          !noted(fsrOther, L"drawn without anti-aliasing") &&
                                          !noted(fsrOther, L"Drawn at DLAA for now");
                const bool ok = msaaRow.value == L"MSAA (the game's)" && msaaRow.disabled && !msaaRow.capped &&
                                msaaNotes && !msaaKey && msaaDensity == L"100%  (86% now)" &&
                                pendingDensity == L"90%" && capNote && fsrNote && fsrOtherNote;
                std::printf(
                    "settings menu gate four views game aa: MSAA row '%ls' dim=%d key changed=%d notes=%d density "
                    "'%ls' (a change not given yet '%ls'); DLAA capped note=%d; FSR plain note=%d, FSR held note=%d "
                    "-> %s\n",
                    msaaRow.value.c_str(), msaaRow.disabled ? 1 : 0, msaaKey ? 1 : 0, msaaNotes ? 1 : 0,
                    msaaDensity.c_str(), pendingDensity.c_str(), capNote ? 1 : 0, fsrNote ? 1 : 0, fsrOtherNote ? 1 : 0,
                    ok ? "PASS" : "CHECK");
                // Nothing said (gameAa 0 from an older mod, and no MSAA rooms or cap seen by the core: with MSAA rooms
                // the core's own word gives the MSAA row to any mod): today's row, key, notes and density.
                SettingsMenu old = state(A::Unknown, FocusModeOff::None, 100, false);
                go(old, MenuPage::Picture);
                pick(old, MenuItem::DlssFocusMode);
                const MenuLine oldRow = line_of(old, MenuItem::DlssFocusMode);
                const bool oldNote = noted(old, L"DLAA: each focus view drawn at the size asked, 2064x2064");
                const bool oldKey = keyed(old);
                pick(old, MenuItem::Density);
                const std::wstring oldDensity = line_of(old, MenuItem::Density).value;
                SettingsMenu oldFsr = state(A::Unknown, FocusModeOff::NoFocusAa, 67, false);
                go(oldFsr, MenuPage::Picture);
                pick(oldFsr, MenuItem::DlssFocusMode);
                const bool oldFsrNote = noted(oldFsr, L"Drawn at DLAA for now: 2064x2064 each");
                const bool asBefore = oldRow.value == L"DLAA" && !oldRow.disabled && oldNote && oldKey &&
                                      oldDensity == L"100%" && oldFsrNote;
                std::printf(
                    "settings menu gate four views game aa older mod: not said: row '%ls' key changed=%d size-asked "
                    "note=%d density '%ls' DLAA-for-now note=%d -> %s\n",
                    oldRow.value.c_str(), oldKey ? 1 : 0, oldNote ? 1 : 0, oldDensity.c_str(), oldFsrNote ? 1 : 0,
                    asBefore ? "PASS" : "CHECK (today's words changed)");
                // Control: the rule before (the size note from the output size, whatever the core drew) in the MSAA
                // capped state: it says "the size asked" for 2064x2064 while 2400x2400 was asked.
                const MenuFocusMode& cm = msaa.focusMode;
                const std::wstring oldRule = L"DLAA: each focus view drawn at the size asked, " +
                                             std::to_wstring(cm.outW) + L"x" + std::to_wstring(cm.outH);
                const bool oldTrue = cm.outW == cm.askedW && cm.outH == cm.askedH;
                std::printf(
                    "settings menu gate four views game aa control: the rule before says '%ls' (asked %dx%d, "
                    "drawn %dx%d): true=%d -> %s\n",
                    oldRule.c_str(), cm.askedW, cm.askedH, cm.drawnW, cm.drawnH, oldTrue ? 1 : 0,
                    !oldTrue ? "FAIL as it must" : "CHECK");
                check(ok && asBefore && !oldTrue,
                      "four views: the game's MSAA and FSR and the core's cap said truly; not said: as "
                      "before");
                // The game's FSR handed to the core's focus AA (2026-12-22): at Native AA the modes run and every word
                // says FSR / Native AA, never DLAA; below Native AA the note asks for Native AA. Control: the same
                // states said as plain FSR (a mod without the handover) give the DLAA words.
                const auto row_of = [&](SettingsMenu m) {
                    go(m, MenuPage::Picture);
                    pick(m, MenuItem::DlssFocusMode);
                    return line_of(m, MenuItem::DlssFocusMode).value;
                };
                const auto notes_of = [&](SettingsMenu& m) {
                    go(m, MenuPage::Picture);
                    pick(m, MenuItem::DlssFocusMode);
                };
                SettingsMenu fsrRuns = state(A::FsrNative, FocusModeOff::None, 67, false);
                fsrRuns.focusMode.drawnW = fsrRuns.focusMode.drawnH = 1383;
                notes_of(fsrRuns);
                const bool runsNote =
                    noted(fsrRuns, L"Each focus view drawn at 1383x1383, upscaled by FSR to the size asked, 2064x2064");
                const bool runsKey = keyed(fsrRuns);
                SettingsMenu fsrNative = state(A::FsrNative, FocusModeOff::None, 100, false);
                const std::wstring nativeRow = row_of(fsrNative);
                notes_of(fsrNative);
                const bool nativeNote =
                    noted(fsrNative, L"Native AA by FSR: each focus view drawn at the size asked, 2064x2064");
                SettingsMenu fsrHeld = state(A::FsrNative, FocusModeOff::Settling, 67, false);
                const std::wstring heldRow = row_of(fsrHeld);
                notes_of(fsrHeld);
                const bool heldNote = noted(fsrHeld, L"FSR must run on both focus views first") &&
                                      noted(fsrHeld, L"Drawn at Native AA for now: 2064x2064 each") &&
                                      !noted(fsrHeld, L"Drawn at DLAA") && !noted(fsrHeld, L"DLSS must run");
                SettingsMenu fsrBelow = state(A::FsrBelow, FocusModeOff::NoFocusAa, 67, false);
                const std::wstring belowRow = row_of(fsrBelow);
                notes_of(fsrBelow);
                const bool belowNote = noted(fsrBelow, L"the game's FSR isn't at Native AA. Set it to Native AA") &&
                                       !noted(fsrBelow, L"Drawn at DLAA");
                SettingsMenu fsrRefused = state(A::FsrNative, FocusModeOff::Refused, 67, false);
                notes_of(fsrRefused);
                const bool refusedNote =
                    noted(fsrRefused, L"its upscaler couldn't be made") && !noted(fsrRefused, L"NVIDIA DLSS refused");
                const bool fsrOk = refusedNote && runsNote && runsKey && nativeRow == L"Native AA" && nativeNote &&
                                   heldRow == L"Quality (67%)  (Native AA now)" && heldNote &&
                                   belowRow == L"Quality (67%)  (off now)" && belowNote;
                std::printf(
                    "settings menu gate four views game fsr handed: runs note=%d key=%d; Native AA row '%ls' note=%d; "
                    "held row '%ls' note=%d; below row '%ls' note=%d; refused note=%d -> %s\n",
                    runsNote ? 1 : 0, runsKey ? 1 : 0, nativeRow.c_str(), nativeNote ? 1 : 0, heldRow.c_str(),
                    heldNote ? 1 : 0, belowRow.c_str(), belowNote ? 1 : 0, refusedNote ? 1 : 0,
                    fsrOk ? "PASS" : "CHECK");
                check(fsrOk, "four views: the game's FSR handed over said as FSR and Native AA, never DLAA");
                SettingsMenu plainHeld = state(A::Fsr, FocusModeOff::Settling, 67, false);
                const std::wstring plainRow = row_of(plainHeld);
                std::printf("settings menu gate four views game fsr handed control: plain FSR's held row '%ls' -> %s\n",
                            plainRow.c_str(),
                            plainRow.find(L"(DLAA now)") != std::wstring::npos ? "FAIL as it must" : "CHECK");
                check(plainRow.find(L"(DLAA now)") != std::wstring::npos,
                      "four views control: without the handover the held row says DLAA now");
                // The 100% step: "Native AA" under the game's FSR (Native AA or below it), "DLAA" under its DLSS and
                // when not said (an older mod); the other steps keep their names.
                const std::wstring belowFull = row_of(state(A::FsrBelow, FocusModeOff::NoFocusAa, 100, false));
                const std::wstring dlssFull = row_of(state(A::Dlss, FocusModeOff::None, 100, false));
                const std::wstring unsaidFull = row_of(state(A::Unknown, FocusModeOff::None, 100, false));
                const std::wstring nativeLow = row_of(state(A::FsrNative, FocusModeOff::None, 50, false));
                const bool fullOk = belowFull == L"Native AA" && dlssFull == L"DLAA" && unsaidFull == L"DLAA" &&
                                    nativeLow == L"Performance (50%)";
                std::printf(
                    "settings menu gate four views focus 100%% step (pins the row's existing words, no control): FSR "
                    "below '%ls', DLSS '%ls', not said '%ls', FSR at 50%% '%ls' -> %s\n",
                    belowFull.c_str(), dlssFull.c_str(), unsaidFull.c_str(), nativeLow.c_str(),
                    fullOk ? "PASS" : "CHECK");
                check(fullOk, "four views: the 100% step says Native AA under the game's FSR, DLAA under its DLSS");
                // Focus density above the launch's (the MSAA drive: 200% asked, launched at less): multisampled focus
                // textures drawing 100% of asked show no "(N% now)"; capped in slice 1 (2064 of 2400 drawn) the true
                // share, 172%. Control: the launch layout's fit (the rule before, here a path without the core's
                // multi-view) shows a "now" figure for the same 200%.
                const auto density_of = [&](SettingsMenu m) {
                    go(m, MenuPage::Picture);
                    return line_of(m, MenuItem::Density).value;
                };
                SettingsMenu texFull = state(A::Msaa, FocusModeOff::None, 100, false);
                texFull.values.density = 200, texFull.focusMode.densitySent = 200;
                SettingsMenu sliceCap = state(A::Msaa, FocusModeOff::None, 100, true);
                sliceCap.values.density = 200, sliceCap.focusMode.densitySent = 200;
                SettingsMenu launchRule = texFull;
                launchRule.launch.apiMultiView = false;
                const std::wstring texDensity = density_of(texFull), capDensity = density_of(sliceCap),
                                   ruleDensity = density_of(launchRule);
                const bool densityOk = texDensity == L"200%" && capDensity == L"200%  (172% now)";
                std::printf(
                    "settings menu gate four views density now: MSAA focus textures at 100%% of asked '%ls', capped in "
                    "slice 1 '%ls' -> %s\n",
                    texDensity.c_str(), capDensity.c_str(), densityOk ? "PASS" : "CHECK");
                const bool ruleNow = ruleDensity.find(L"now)") != std::wstring::npos;
                std::printf("settings menu gate four views density now control: the launch fit says '%ls' -> %s\n",
                            ruleDensity.c_str(), ruleNow ? "FAIL as it must" : "CHECK");
                check(densityOk && ruleNow,
                      "four views: Focus density says '(N% now)' only when the core draws the focus smaller");
                // The Periphery line beside it (live eyes, the periphery at its launch size): the focus views take no
                // room from it on four views, so no "(N% now)" and no "lower Focus density to make room" note; the
                // stats under the core's cap count what is drawn (centre PPD and pixels at 172%, not 200%). Control:
                // the rule before (views4_fit with the launch-clamped focus, as 033fa039 ran it) caps the periphery by
                // room, and its stats took the asked 200%.
                const auto live_eyes = [](SettingsMenu m) {
                    m.launch.peripheryNextStart = false, m.launch.peripheryDown = true;
                    m.peripheryHold = PeripheryHold::None;
                    m.values.periphery = static_cast<int>(m.launch.outer);
                    m.launch.nativePpd = 20, m.launch.nativeWidth = m.launch.nativeHeight = 2000;
                    return m;
                };
                SettingsMenu perTex = live_eyes(texFull), perCap = live_eyes(sliceCap);
                go(perTex, MenuPage::Picture);
                pick(perTex, MenuItem::Periphery);
                const std::wstring perLine = line_of(perTex, MenuItem::Periphery).value;
                const bool roomNote = noted(perTex, L"to make room");
                const MenuStats texStats = menu_stats(perTex), capStats = menu_stats(perCap);
                const bool perOk = perLine == std::to_wstring(perTex.values.periphery) + L"%" && !roomNote &&
                                   texStats.centerPpd == 40 && capStats.centerPpd == 34 &&
                                   capStats.renderedPixels < texStats.renderedPixels;
                std::printf(
                    "settings menu gate four views periphery beside it: periphery '%ls', make-room note=%d; centre PPD "
                    "%d at 100%% of asked, %d capped in slice 1; rendered %.2f MP vs %.2f MP -> %s\n",
                    perLine.c_str(), roomNote ? 1 : 0, texStats.centerPpd, capStats.centerPpd,
                    texStats.renderedPixels / 1e6, capStats.renderedPixels / 1e6, perOk ? "PASS" : "CHECK");
                const MenuLaunch& pl = perTex.launch;
                const MenuValues& pv = perTex.values;
                const Views4Fit before =
                    views4_fit(views4_layout(pl.outer / 100, pl.focusWidth / 100, pl.focusHeight / 100,
                                             pl.cropWidth / 100, pl.cropHeight / 100),
                               pv.periphery / 100.0, pv.density * pv.width / 1e4, pv.density * pv.height / 1e4,
                               pv.crop_width() / 100, pv.crop_height() / 100);
                const int beforePpd = static_cast<int>(std::lround(pl.nativePpd * pv.density / 100));
                const bool beforeWrong = before.outerCapped && before.outerByRoom && beforePpd != capStats.centerPpd;
                std::printf(
                    "settings menu gate four views periphery beside it control: the rule before caps the periphery at "
                    "%.0f%% by room=%d, centre PPD %d under the core's cap -> %s\n",
                    before.outer * 100, before.outerByRoom ? 1 : 0, beforePpd,
                    beforeWrong ? "FAIL as it must" : "CHECK");
                check(perOk && beforeWrong,
                      "four views: the periphery keeps its room beside a large focus; stats count what is drawn");
            }
            // The cap's rule (engine/multiview/focus_cap.h): published and logged at each change, the headset notice
            // the first MSAA cap of a session only; a cap while focus textures are being made ("passing") counts only
            // once it stood 5 s. Control: the rule before (every cap published at once, a notice at each MSAA change)
            // on the same frames.
            {
                using simqvfr::mv12::focus_cap_step;
                struct Frame {
                    uint64_t ms;
                    bool capped, passing;
                    uint32_t asked, drawn;
                    bool msaa;
                };
                const Frame frames[] = {
                    {0, false, false, 1600, 1600, false},     // (at the size asked)
                    {100, true, false, 2400, 2064, true},     // (MSAA caps: published, logged, the notice)
                    {200, true, false, 2400, 2064, true},     // (the same: nothing)
                    {300, false, false, 2000, 2000, false},   // (density lowered: off)
                    {400, true, false, 2600, 2064, true},     // (MSAA again: logged, no second notice)
                    {500, false, false, 2000, 2000, false},   // (off)
                    {1000, true, true, 2400, 2064, false},    // (a live size change: its textures being made)
                    {1600, false, false, 2400, 2400, false},  // (made 0.6 s later: never a cap)
                    {2000, true, true, 2600, 2064, false},    // (textures that don't come: passing ...)
                    {6900, true, true, 2600, 2064, false},    // (... 4.9 s: not yet)
                    {7000, true, true, 2600, 2064, false},    // (... 5 s: it stands, published and logged)
                };
                simqvfr::mv12::FocusCapState cs;
                int notices = 0, changes = 0, published = 0, oldNotices = 0, oldPublished = 0, oldChanges = 0;
                bool okEach = true, oldCapped = false;
                const bool wantChanged[] = {false, true, false, true, true, true, false, false, false, false, true};
                for (size_t i = 0; i < std::size(frames); ++i) {
                    const Frame& f = frames[i];
                    const auto st =
                        focus_cap_step(cs, f.capped, f.passing, f.asked, f.asked, f.drawn, f.drawn, f.msaa, f.ms);
                    notices += st.notice, changes += st.changed, published += st.capped;
                    okEach = okEach && st.changed == wantChanged[i];
                    const bool oldNow = f.capped;  // (the rule before)
                    oldChanges += oldNow != oldCapped, oldPublished += oldNow, oldNotices += oldNow && f.msaa;
                    oldCapped = oldNow;
                }
                const bool ok = okEach && notices == 1 && changes == 5 && published == 4;
                std::printf("settings menu gate focus cap: changes=%d notices=%d frames published capped=%d -> %s\n",
                            changes, notices, published, ok ? "PASS" : "CHECK");
                std::printf(
                    "settings menu gate focus cap control: the rule before on the same frames: changes=%d notices=%d "
                    "published capped=%d (the textures' moment among them) -> %s\n",
                    oldChanges, oldNotices, oldPublished,
                    oldNotices > 1 && oldPublished > published ? "FAIL as it must" : "CHECK");
                check(ok && oldNotices > 1 && oldPublished > published,
                      "focus cap: a moment's cap never published, one MSAA notice a session");
            }
            // A focus size that waits: "(waits)" on Focus width, height and density with the reason on that page; the
            // size and mode together (+8): one line for both, on both pages. Control: the mode alone waits (1): the
            // size rows unmarked.
            {
                const auto sized = [&](int why, MenuPage page, MenuItem item) {
                    SettingsMenu m = four;
                    m.values.dlss.focusScale = 100;
                    m.focusMode.off = FocusModeOff::Waiting;
                    m.focusMode.waitWhy = why;
                    m.focusMode.outW = m.focusMode.outH = m.focusMode.drawnW = m.focusMode.drawnH = 1640;
                    go(m, page);
                    pick(m, item);
                    return std::make_pair(line_of(m, item), m);
                };
                const auto [width, mw] = sized(5, MenuPage::Foveation, MenuItem::Width);
                const auto [height, mh] = sized(5, MenuPage::Foveation, MenuItem::Height);
                const auto [density, md] = sized(5, MenuPage::Picture, MenuItem::Density);
                const auto [both, mb] = sized(13, MenuPage::Foveation, MenuItem::Width);
                const auto [bothDlss, mbd] = sized(13, MenuPage::Picture, MenuItem::DlssFocusMode);
                const auto [alone, ma] = sized(1, MenuPage::Foveation, MenuItem::Width);
                const bool ok = width.value.find(L"%  (waits)") != std::wstring::npos && width.capped &&
                                height.capped && height.value.find(L"(waits)") != std::wstring::npos &&
                                density.value.find(L"(waits)") != std::wstring::npos &&
                                noted(mw, L"your focus size follows within a minute") &&
                                noted(md, L"your focus size follows within a minute") &&
                                noted(mb, L"your focus size and Focus views mode follow together within a minute") &&
                                noted(mbd, L"your focus size and Focus views mode follow together within a minute") &&
                                !noted(mb, L"your focus size follows within a minute");
                std::printf(
                    "settings menu gate four views focus size waits: width '%ls', height '%ls', density '%ls'; the "
                    "reason on the Foveation page=%d, on the Resolution card=%d; both together, one line=%d (DLSS "
                    "page=%d) -> %s\n",
                    width.value.c_str(), height.value.c_str(), density.value.c_str(),
                    noted(mw, L"your focus size follows within a minute") ? 1 : 0,
                    noted(md, L"your focus size follows within a minute") ? 1 : 0,
                    noted(mb, L"follow together within a minute") ? 1 : 0,
                    noted(mbd, L"follow together within a minute") ? 1 : 0, ok ? "PASS" : "CHECK");
                std::printf(
                    "settings menu gate four views focus size waits control: the mode alone waits: width '%ls' -> %s\n",
                    alone.value.c_str(),
                    alone.value.find(L"(waits)") == std::wstring::npos ? "FAIL as it must" : "CHECK");
                check(
                    ok && alone.value.find(L"(waits)") == std::wstring::npos,
                    "four views: a focus size that waits is said on its own rows and page, both together in one line");
            }
            // Four views with the core's live eyes (launch.peripheryDown): the Periphery row live from the launch size
            // (50%) down, saying the launch size and that above it needs a relaunch; held, the row stays with
            // "(launch size now)" and the reason from the core's state. Control: the old text (no live eyes).
            {
                struct Hold {
                    PeripheryHold hold;
                    int periphery;
                    const wchar_t* value;
                    bool capped;
                    const wchar_t* note;
                };
                const Hold holds[] = {
                    {PeripheryHold::None, 30, L"30%", false,
                     L"Periphery applies now up to its launch size (50%); above "
                     L"it needs a relaunch"},
                    {PeripheryHold::None, 50, L"50%", false, L"above it needs a relaunch"},
                    {PeripheryHold::None, 70, L"70%  (50% now)", true, L"relaunch to use it"},
                    {PeripheryHold::ModPasses, 70, L"70%  (50% now)", true, L"relaunch to use it"},
                    {PeripheryHold::ModPasses, 50, L"50%", false, L"above it needs a relaunch"},
                    {PeripheryHold::Starting, 30, L"30%  (launch size now)", true, L"being made"},
                    {PeripheryHold::ModPasses, 30, L"30%  (launch size now)", true,
                     L"Periphery stays at its launch size (50%) now: the game's own passes don't draw smaller yet"},
                    {PeripheryHold::ModMsaa, 30, L"30%  (launch size now)", true, L"MSAA works at the launch size"},
                    {PeripheryHold::ModFsr, 30, L"30%  (launch size now)", true, L"FSR works at the launch size"},
                    {PeripheryHold::Framegen, 30, L"30%  (launch size now)", true, L"frame generation works"},
                    {PeripheryHold::Mod, 30, L"30%  (launch size now)", true, L"the game's mod keeps it there"},
                    {PeripheryHold::FocusTexturesOff, 30, L"30%  (launch size now)", true, L"focus textures are off"},
                    {PeripheryHold::Pass, 30, L"30%  (launch size now)", true, L"change it again to retry"},
                    {PeripheryHold::PassStill, 30, L"30%  (launch size now)", true,
                     L"held until the game's graphics settings change"},
                    {PeripheryHold::ConstRoom, 30, L"30%  (launch size now)", true, L"constants ran out of room"},
                    {PeripheryHold::NoSet, 30, L"30%  (launch size now)", true, L"couldn't be made"},
                    {PeripheryHold::ModDlssMode, 30, L"30%  (launch size now)", true, L"DLSS isn't at DLAA"},
                    {PeripheryHold::ModNoDlss, 30, L"30%  (launch size now)", true, L"DLSS hasn't run yet"},
                };
                int wrong = 0;
                for (const Hold& h : holds) {
                    SettingsMenu m = four;
                    m.launch.peripheryNextStart = false;
                    m.launch.peripheryDown = true;
                    m.peripheryHold = h.hold;
                    m.values.periphery = h.periphery;
                    go(m, MenuPage::Picture);
                    const MenuLine row = line_of(m, MenuItem::Periphery);
                    const bool ok =
                        row.value == h.value && row.capped == h.capped && noted(m, h.note) && !noted(m, kNext);
                    wrong += ok ? 0 : 1;
                    std::printf("     periphery row: hold %d at %d%%: '%ls' capped %d notes:", static_cast<int>(h.hold),
                                h.periphery, row.value.c_str(), row.capped ? 1 : 0);
                    for (const std::wstring& n : menu_notes(m)) std::printf(" [%ls]", n.c_str());
                    std::printf("%s\n", ok ? "" : "  <- CHECK");
                }
                std::printf("settings menu gate four views live periphery rows: %zu states, %d wrong -> %s\n",
                            std::size(holds), wrong, wrong == 0 ? "PASS" : "CHECK");
                {  // A pass that holds still promises no retry. Control: the Pass text (the one before) does.
                    SettingsMenu m = four;
                    m.launch.peripheryNextStart = false;
                    m.launch.peripheryDown = true;
                    m.values.periphery = 30;
                    m.peripheryHold = PeripheryHold::PassStill;
                    go(m, MenuPage::Picture);
                    const bool stillOk = !noted(m, L"retry") && noted(m, L"graphics settings");
                    m.peripheryHold = PeripheryHold::Pass;
                    go(m, MenuPage::Picture);
                    const bool oldPromise = noted(m, L"retry");
                    std::printf(
                        "settings menu gate four views pass hold still: no retry promised=%d -> %s; control: the "
                        "retried hold's text promises a retry=%d -> %s\n",
                        stillOk ? 1 : 0, stillOk ? "PASS" : "CHECK", oldPromise ? 1 : 0,
                        oldPromise ? "FAIL as it must" : "CHECK");
                    check(stillOk && oldPromise,
                          "four views with live eyes: a pass that holds still says so, no retry promised");
                }
                SettingsMenu old = four;  // (no live eyes: the next launch, as before)
                old.peripheryHold = PeripheryHold::ModPasses;
                old.values.periphery = 30;
                go(old, MenuPage::Picture);
                const std::wstring oldValue = line_of(old, MenuItem::Periphery).value;
                const bool oldText = oldValue == L"30%  (50% now)" && noted(old, kNext) &&
                                     !noted(old, L"needs a relaunch") && !noted(old, L"stays at its launch size");
                std::printf(
                    "settings menu gate four views live periphery rows control: the old text '%ls', next-launch note "
                    "%d -> %s\n",
                    oldValue.c_str(), noted(old, kNext) ? 1 : 0,
                    oldText ? "FAIL as it must (no live periphery said)" : "CHECK");
                check(wrong == 0 && oldText,
                      "four views with live eyes: the Periphery row live down from the launch size, held with the "
                      "reason; without them the next-launch text as before");
            }
            check(rMode && rStutter && !rDlaa && aceValue == L"30%" && aceNotes && aMode && aStutter && !aDlaa,
                  "the replay route and ACC: the mode row, the stutter note and the live periphery as before");
        }
        {
            // A game whose focus sizes are live but whose periphery waits for its next start (Assetto Corsa:
            // GameAdapter::qvfr_periphery_next_start): the Resolution section says so; without the flag (every other
            // game, an older mod) no such note, as before; without live resolution the old note, not this one.
            SettingsMenu g = c;
            const auto noted = [](const SettingsMenu& m, const wchar_t* text) {
                bool found = false;
                for (const std::wstring& n : menu_notes(m))
                    found |= n.find(text) != std::wstring::npos;
                return found;
            };
            const wchar_t* kNote = L"Periphery resolution applies at the next launch in this game; focus density and "
                                   L"size apply now";
            check(!noted(g, kNote) && !noted(g, L"next launch"), "live resolution: no next-launch note (as before)");
            g.launch.peripheryNextStart = true;
            check(noted(g, kNote) && !noted(g, L"Resolution changes apply at the next launch"),
                  "the periphery at the next start: its note on the Resolution section");
            g.launch.liveResolution = false;
            check(!noted(g, kNote) && noted(g, L"Resolution changes apply at the next launch in this game"),
                  "no live resolution: the old note, not the periphery's");
            // 2026-12-17 (Assetto Corsa 0.9.25): the periphery at the next start: any value other than the launch's
            // (50%) says what is drawn now, smaller too; the launch's itself says nothing more. Control: a game whose
            // periphery is live only says it above the launch size (as before).
            g.launch.liveResolution = true;
            const auto value = [](SettingsMenu m, int periphery) {
                m.values.periphery = periphery;
                return go(m, MenuPage::Picture) ? line_of(m, MenuItem::Periphery).value : std::wstring(L"?");
            };
            const std::wstring smaller = value(g, 30), larger = value(g, 70), same = value(g, 50);
            SettingsMenu live = g;
            live.launch.peripheryNextStart = false;
            const std::wstring liveSmaller = value(live, 30), liveLarger = value(live, 70);
            std::printf("    next start: %ls | %ls | %ls; live: %ls | %ls\n", smaller.c_str(), larger.c_str(),
                        same.c_str(), liveSmaller.c_str(), liveLarger.c_str());
            SettingsMenu low = g;
            low.values.periphery = 30;
            check(smaller == L"30%  (50% now)" && larger.find(L"(50% now)") != std::wstring::npos && same == L"50%" &&
                      noted(low, kNote) && !noted(low, L"does not fit this launch") && menu_fit(low).periphery == 50,
                  "the periphery at the next start: 30% shows (50% now), 70% too, 50% plain; its note, no fit note");
            check(liveSmaller == L"30%" && liveLarger.find(L"(50% now)") != std::wstring::npos,
                  "control: a game with a live periphery: 30% plain, 70% capped (as before)");
        }
        {
            // Assetto Corsa (2026-12-09), its menu from its GameFeatures as the layer takes them (menu_features.h), its
            // mod answering qvfr_live_resolution 1 and qvfr_periphery_next_start 1: Sharpening after Focus density, the
            // Color page, the View page with the helmet and (mod 0.9.2) the crop, held to the next start, no eye off or
            // showcase, and the periphery's note.
            SettingsMenu g = c;
            layer::menu_game_features(g.launch, ac::kGame.features, true);
            const games::GameFeatures& f = ac::kGame.features;
            check(f.sharpening && f.helmet && f.liveResolution && f.peripheryNextStart && f.multiViewSwitch && f.fovCrop &&
                      !f.multiView && !f.nativeQuadViews && !f.eyeOff && !f.focusMask && !f.showcase && !f.gpuRegulator &&
                      !f.objectDetail && !f.sideLoadedDlss && !f.layerMultiView && !f.carLighting && !f.focusCorridor &&
                      !f.peripheryTextureMatch,
                  "Assetto Corsa's features: sharpening, the helmet, the FOV crop, live resolution with the periphery at "
                  "the next start, the multi-view Rendering card; nothing else");
            check(has(g, MenuItem::Sharpening) && at(g, MenuItem::Sharpening) == at(g, MenuItem::Density) + 1 &&
                      has_page(g, MenuPage::Color) && has_page(g, MenuPage::View),
                  "Assetto Corsa: Sharpening after Focus density, a Color page and a View page");
            bool noted = false;
            for (const std::wstring& n : menu_notes(g))
                noted |= n.find(L"Periphery resolution applies at the next launch in this game; focus density and size "
                                L"apply now") != std::wstring::npos;
            check(noted, "Assetto Corsa: the Resolution section's note (the periphery at the next race, the focus now)");
            SettingsMenu v = g;
            check(go(v, MenuPage::View) && has(v, MenuItem::Helmet) && has(v, MenuItem::Crop) && !has(g, MenuItem::EyeOff),
                  "Assetto Corsa: the View page holds the helmet and the crop; no eye off");
            {  // (mod 0.9.3) the crop shown now as a mask, rendered at the next race: the View page says so, in place of
               // the live crop's notes
                const auto notes_of = [](const SettingsMenu& m, bool& shown, bool& looser, bool& next, bool& live) {
                    shown = looser = next = live = false;
                    for (const std::wstring& n : menu_notes(m)) {
                        shown |= n == L"Shown now; the game renders the smaller view from the next race";
                        looser |= n == L"Less crop than at this race's start applies at the next race";
                        next |= n.find(L"The crop applies at the next launch in this game") != std::wstring::npos;
                        live |= n.find(L"Less crop than at launch") != std::wstring::npos;
                    }
                };
                bool shown, looser, next, live;
                notes_of(v, shown, looser, next, live);
                check(g.launch.cropNextStart && shown && !looser && !next && !live,
                      "Assetto Corsa: the View page says the crop shows now and renders at the next race");
                SettingsMenu w = v;  // a race started with 10% top and outer; asked: 20% top, 5% outer
                w.launch.cropWidth = 50;  // (the live crop's kept-share note never shows here)
                w.launch.cropLaunchTop = 10;
                w.launch.cropLaunchOuter = 10;
                w.values.crop = true;
                w.values.cropTop = 20;
                w.values.cropOuter = 5;
                notes_of(w, shown, looser, next, live);
                check(shown && looser && !next && !live, "a side looser than the race's start: it waits, said");
                w.values.cropOuter = 10;
                notes_of(w, shown, looser, next, live);
                check(shown && !looser, "every side as tight or tighter: shown now, nothing waits");
                w.values.crop = false;  // the crop off: every launch side is looser
                notes_of(w, shown, looser, next, live);
                check(shown && looser, "the crop turned off mid-race: it waits for the next race");
                w.values.helmet.on = true;  // nothing masked live with the helmet on: the whole crop at the next race
                notes_of(w, shown, looser, next, live);
                check(!shown && !looser && next, "the helmet on: the crop applies at the next launch");
                SettingsMenu other = c;  // every other game: no such flag, no such note
                layer::menu_game_features(other.launch, lmu::kGame.features, false);
                check(!other.launch.cropNextStart, "another game with the crop (LMU): the crop live, as before");
            }
            SettingsMenu h = g;
            check(go(h, MenuPage::Headset) && !has(h, MenuItem::ShowcaseStock), "Assetto Corsa: no showcase on the Headset page");
            // An older mod (no qvfr_periphery_next_start, 0): live as the other games, no periphery note.
            SettingsMenu o = c;
            layer::menu_game_features(o.launch, ac::kGame.features, false);
            bool oldNote = false;
            for (const std::wstring& n : menu_notes(o))
                oldNote |= n.find(L"next launch") != std::wstring::npos;
            check(!o.launch.peripheryNextStart && !oldNote, "a mod that doesn't say: no periphery note");
        }
        {
            // X-Plane 12, its pages from its GameFeatures as the layer sets them (xr_layer.cpp): no FOV crop or helmet,
            // so no View page.
            SettingsMenu g = c;
            const games::GameFeatures& f = xplane::kGame.features;
            g.launch.cropPage = f.fovCrop;
            g.launch.helmetPage = f.helmet;
            check(!f.fovCrop && !f.helmet &&
                      menu_pages(g) == std::vector<MenuPage>{MenuPage::Picture, MenuPage::Foveation, MenuPage::Headset,
                                                             MenuPage::Game},
                  "X-Plane 12: Picture, Foveation, Headset and Game (no View page)");
        }
        {
            // Object detail: only a game whose GameFeatures has it (X-Plane), as the layer sets launch.objectDetail.
            const auto has_detail = [](const SettingsMenu& s) {
                const std::vector<MenuItem> items = menu_page_items(s);
                return std::find(items.begin(), items.end(), MenuItem::ObjectDetail) != items.end();
            };
            check(xplane::kGame.features.objectDetail && !ace::kGame.features.objectDetail &&
                      !acc::kGame.features.objectDetail,
                  "games: only X-Plane has Object detail");
            SettingsMenu other = c;
            check(!other.launch.objectDetail && !has_detail(other), "Object detail: off by default, so no other game shows it");
            for (const games::GameInfo* game : {&ace::kGame, &acc::kGame}) {
                SettingsMenu g = c;
                g.launch.objectDetail = game->features.objectDetail;
                check(!has_detail(g), "Object detail: not on ACE's or ACC's settings page");
            }
            SettingsMenu x = c;
            x.launch.objectDetail = xplane::kGame.features.objectDetail;
            const std::vector<MenuItem> items = menu_page_items(x);
            const auto density = std::find(items.begin(), items.end(), MenuItem::Density);
            check(density != items.end() && density + 1 != items.end() && density[1] == MenuItem::ObjectDetail &&
                      items.size() == menu_page_items(other).size() + 1,
                  "X-Plane: Object detail on the settings page, right after Focus density");
            x.selected = static_cast<int>(density - items.begin()) + 1;
            check(menu_lines(x)[x.selected].label == L"Object detail" && menu_lines(x)[x.selected].value == L"100%",
                  "Object detail's line: 100% by default");
            check(!menu_key(x, MenuKey::Right) && x.values.objectDetail == 100, "Object detail: Right at 100% stays there");
            check(menu_key(x, MenuKey::Left) && x.values.objectDetail == 90, "Object detail: Left steps 10%");
            for (int i = 0; i < 12; ++i)
                menu_key(x, MenuKey::Left);
            check(x.values.objectDetail == 0, "Object detail: down to 0%, no lower");
        }
        {
            // Sharpening: a game whose GameFeatures has it (all four), after Focus density (and Object detail).
            const auto find = [](const SettingsMenu& s, MenuItem item) {
                const std::vector<MenuItem> items = menu_page_items(s);
                return std::find(items.begin(), items.end(), item) - items.begin();
            };
            const auto shown = [&](const SettingsMenu& s) {
                return find(s, MenuItem::Sharpening) < static_cast<std::ptrdiff_t>(menu_page_items(s).size());
            };
            check(lmu::kGame.features.sharpening && ace::kGame.features.sharpening && acc::kGame.features.sharpening &&
                      xplane::kGame.features.sharpening,
                  "games: all four have Sharpening");
            SettingsMenu other = c;
            check(!other.launch.sharpening && !shown(other), "Sharpening: off by default, so a game without it doesn't show it");
            SettingsMenu l = c;
            l.launch.sharpening = lmu::kGame.features.sharpening;
            check(shown(l) && find(l, MenuItem::Sharpening) == find(l, MenuItem::Density) + 1 &&
                      menu_page_items(l).size() == menu_page_items(other).size() + 1,
                  "LMU: Sharpening on the settings page, right after Focus density");
            SettingsMenu both = l;
            both.launch.objectDetail = true;
            check(find(both, MenuItem::Sharpening) == find(both, MenuItem::ObjectDetail) + 1,
                  "Sharpening: after Object detail when a game has both");
            l.selected = static_cast<int>(find(l, MenuItem::Sharpening));
            check(menu_lines(l)[l.selected].label == L"Sharpening" && menu_lines(l)[l.selected].value == L"Off",
                  "Sharpening's line: Off by default");
            check(!menu_key(l, MenuKey::Left) && l.values.sharpen == 0, "Sharpening: Left at Off stays there");
            check(menu_key(l, MenuKey::Right) && l.values.sharpen == 5 && menu_lines(l)[l.selected].value == L"5%",
                  "Sharpening: Right steps 5%, shown in percent");
            for (int i = 0; i < 30; ++i)
                menu_key(l, MenuKey::Right);
            check(l.values.sharpen == 100, "Sharpening: up to 100%, no higher");
            {  // Periphery texture match: only a game with it (ACE), after Sharpening, 100% down to Off in tens
                SettingsMenu m = l;
                check(find(m, MenuItem::TextureMatch) == static_cast<std::ptrdiff_t>(menu_page_items(m).size()), "Periphery texture match: not without the game's feature");
                m.launch.textureMatch = true;
                check(find(m, MenuItem::TextureMatch) == find(m, MenuItem::Sharpening) + 1, "Periphery texture match: after Sharpening");
                m.selected = static_cast<int>(find(m, MenuItem::TextureMatch));
                check(menu_lines(m)[m.selected].label == L"Periphery texture match" && menu_lines(m)[m.selected].value == L"100%",
                      "Periphery texture match's line: 100% by default");
                check(!menu_key(m, MenuKey::Right) && menu_key(m, MenuKey::Left) && m.values.textureMatch == 90,
                      "Periphery texture match: no higher than 100%, Left steps 10%");
                for (int i = 0; i < 12; ++i)
                    menu_key(m, MenuKey::Left);
                check(m.values.textureMatch == 0 && menu_lines(m)[m.selected].value == L"Off", "Periphery texture match: down to Off");
            }
        }
        {
            // focus_layer=2's test line: only with launch.focusQuads, right after Gaze dead-zone, in steps of metres.
            SettingsMenu q = c;
            go(q, MenuPage::Foveation);
            const std::vector<MenuItem> plain = menu_page_items(q);
            check(std::find(plain.begin(), plain.end(), MenuItem::FocusQuadDistance) == plain.end(),
                  "Focus quad distance: not shown without focus_layer=2");
            q.launch.focusQuads = true;
            const std::vector<MenuItem> items = menu_page_items(q);
            const auto dz = std::find(items.begin(), items.end(), MenuItem::GazeDeadzone);
            check(dz != items.end() && dz + 1 != items.end() && dz[1] == MenuItem::FocusQuadDistance,
                  "Focus quad distance: right after Gaze dead-zone with focus_layer=2");
            q.selected = static_cast<int>(dz - items.begin()) + 1;
            check(menu_lines(q)[q.selected].label == L"Focus quad distance" && menu_lines(q)[q.selected].value == L"100 m",
                  "Focus quad distance's line: 100 m by default");
            check(menu_key(q, MenuKey::Left) && menu_lines(q)[q.selected].value == L"50 m",
                  "Focus quad distance: Left steps down to 50 m");
            for (int i = 0; i < 20; ++i)
                menu_key(q, MenuKey::Left);
            check(menu_lines(q)[q.selected].value == L"1 m" && !menu_key(q, MenuKey::Left),
                  "Focus quad distance: down to 1 m, and no further");
        }
        {
            // The runtime composing the views (Pimax, Varjo): the settings page says the focus area shows inside the
            // runtime's focus region, unless the optimizer has something to say there.
            SettingsMenu n = c;
            go(n, MenuPage::Foveation);
            check(menu_subtitle(n).empty(), "runtime composition off: no note");
            check(has(n, MenuItem::FocusOffset) && has(n, MenuItem::FocusOffsetX),
                  "runtime composition off: the focus area's offsets are offered");
            n.launch.runtimeComposes = true;
            check(!has(n, MenuItem::FocusOffset) && !has(n, MenuItem::FocusOffsetX) && has(n, MenuItem::Feather) &&
                      has(n, MenuItem::Outline),
                  "runtime composing: no offsets (the runtime places the focus area), the feather and outline stay");
            check(menu_subtitle(n).find(L"inside its own focus region") != std::wstring::npos,
                  "runtime composing: Foveation notes the focus area shows inside the runtime's focus region");
            n.optimizeDetail = L"Measuring… keep driving";
            go(n, MenuPage::Picture);
            check(menu_subtitle(n) == L"Measuring… keep driving", "the optimizer's line: on the Resolution card");
        }
        check(menu_pages(c).size() == 5 && menu_page_items(c).front() == MenuItem::Page && menu_page_name(c) == L"Picture" &&
                  true,
              "five pages; the page switch first, on Picture");
        check(!menu_key(c, MenuKey::Right) && c.page == 1 && menu_page_name(c) == L"Foveation" && c.selected == 0 &&
                  (menu_key(c, MenuKey::Left), c.page == 0),
              "the switch turns to Foveation and back");
        go(c, MenuPage::Picture);
        c.launch.dlssHeld = true;
        check(!menu_notes(c).empty() && menu_notes(c).front().find(L"DLSS") == 0,
              "with DLSS holding the views, Picture says resolution waits for the next launch");
        const std::vector<uint32_t> page = draw_menu_panel(menu_title(c), menu_resolution(c), menu_stats(c),
                                                           menu_lines(c), menu_notes(c), L"hint", L"credit");
        check(page.size() == static_cast<size_t>(kPanelWidth) * kPanelHeight, "the panel draws its lines and a subtitle");

        // The pages either way round from the page switch: Left from Picture wraps to Game, then Headset, View, Foveation.
        go(c, MenuPage::Picture);
        menu_key(c, MenuKey::Left);
        check(c.page == 4 && menu_page_name(c) == L"Perf. Enhancers", "Left from the first page wraps to Game");
        menu_key(c, MenuKey::Left);
        check(c.page == 3 && menu_page_name(c) == L"Headset", "then Headset");
        menu_key(c, MenuKey::Left);
        check(c.page == 2 && menu_page_name(c) == L"View", "then View");
        menu_key(c, MenuKey::Left);
        check(c.page == 1 && menu_page_name(c) == L"Foveation", "then Foveation");
        go(c, MenuPage::Picture);
        go(c, MenuPage::Game);
        menu_key(c, MenuKey::Right);
        check(c.page == 0 && menu_page_name(c) == L"Picture", "Right from Game wraps to Picture");
    }

    // The View & helmet card (QVFR): the crop off shows only its switch; on, four sides, each on its own, written to
    // [crop]; the outer views shrink with it in the fit and the pixels saved. Then the helmet under it.
    {
        SettingsMenu v;
        v.launch = {50, 39, 39, 2000, 2000};
        v.values.width = v.values.height = 39;  // the launch's box
        go(v, MenuPage::View);
        check(menu_page_name(v) == L"View" &&
                  menu_page_items(v) == std::vector<MenuItem>{MenuItem::Page, MenuItem::HeadView, MenuItem::Crop, MenuItem::Helmet} &&
                  menu_resolution(v).shown && line_of(v, MenuItem::HeadView).label == L"View & helmet" &&
                  line_of(v, MenuItem::Helmet).label == L"Show a helmet",
              "View & helmet: the crop's and the helmet's switches (and the resolution: the crop changes it)");
        const int savedBefore = menu_stats(v).savedPercent;
        pick(v, MenuItem::Crop);
        check(menu_key(v, MenuKey::Right) && v.values.crop && menu_page_items(v).size() == 8, "the crop turns on: four sides");
        pick(v, MenuItem::CropTop);
        for (int i = 0; i < 50; ++i)
            menu_key(v, MenuKey::Right);
        pick(v, MenuItem::CropOuter);
        for (int i = 0; i < 10; ++i)
            menu_key(v, MenuKey::Right);
        check(v.values.cropTop == 40 && v.values.cropBottom == 0 && v.values.cropOuter == 10 && v.values.cropInner == 0,
              "the crop: the top stops at 40%; the other sides stay as they were");
        check(menu_stats(v).savedPercent > savedBefore && line_of(v, MenuItem::CropTop).value == L"40%" &&
                  menu_resolution(v).current == L"3360x780 (2.6 MP)",
              "the crop: fewer pixels; 900x600 outer views beside the 780x780 focus views");
        check(menu_notes(v).empty(), "the crop: no note when it only takes more off than at launch");
        v.launch.dlssHeld = true;
        check(menu_notes(v).front().find(L"DLSS is on") == 0, "the crop with DLSS: the savings wait for the next launch");
        const auto cropIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_crop.ini").wstring();
        DeleteFileW(cropIni.c_str());
        write_menu_values(cropIni.c_str(), v.values);
        const MenuValues back = read_menu_values(cropIni.c_str());
        DeleteFileW(cropIni.c_str());
        check(back.crop && back.cropTop == 40 && back.cropOuter == 10 && back.cropBottom == 0, "the crop: [crop] round-trips");
        // The helmet: on, its rim, corners and lighting stepped, written to [helmet].
        v.launch.dlssHeld = false;
        pick(v, MenuItem::Helmet);
        check(menu_key(v, MenuKey::Right) && v.values.helmet.on && has(v, MenuItem::HelmetRim) && has(v, MenuItem::HelmetCorners) &&
                  has(v, MenuItem::HelmetLight) && has(v, MenuItem::HelmetDebug) && line_of(v, MenuItem::Helmet).value == L"On" &&
                  menu_notes(v).empty() && line_of(v, MenuItem::HelmetRim).label == L"Rim" &&
                  line_of(v, MenuItem::HelmetLight).label == L"Lighting",
              "the helmet turns on: rim, corners, lighting and the light diagnostic, by the launcher's names");
        pick(v, MenuItem::HelmetRim);
        for (int i = 0; i < 30; ++i)
            menu_key(v, MenuKey::Right);
        pick(v, MenuItem::HelmetLight);
        menu_key(v, MenuKey::Left);
        pick(v, MenuItem::HelmetDebug);  // the light diagnostic
        menu_key(v, MenuKey::Right);
        write_menu_values(cropIni.c_str(), v.values);
        const HelmetSettings helmetBack = read_helmet_settings(cropIni.c_str());
        DeleteFileW(cropIni.c_str());
        check(helmetBack.on && helmetBack.rim == kHelmetRimMax && helmetBack.light == 60 && helmetBack.corners == 40 &&
                  helmetBack.debugLight,
              "Helmet: the rim stops at its maximum, lighting steps by 10, the light diagnostic; [helmet] round-trips");
        // With the helmet's own images: visor, size, height and depth instead of rim and corners.
        v.launch.helmetPieces = true;
        const int h = at(v, MenuItem::Helmet);
        check(at(v, MenuItem::Visor) == h + 1 && at(v, MenuItem::HelmetSize) == h + 2 && at(v, MenuItem::HelmetHeight) == h + 3 &&
                  at(v, MenuItem::HelmetDepth) == h + 4 && at(v, MenuItem::HelmetDetail) == h + 5 && !has(v, MenuItem::HelmetRim),
              "Helmet with images: visor, size, height, depth and detail rows");
        pick(v, MenuItem::HelmetDetail);
        const bool performance = line_of(v, MenuItem::HelmetDetail).value == L"Performance";
        check(performance && menu_key(v, MenuKey::Right) && v.values.helmet.detail &&
                  line_of(v, MenuItem::HelmetDetail).value == L"Detail" && line_of(v, MenuItem::HelmetDetail).label == L"Detail",
              "Helmet detail: Performance (2048) by default, Detail (4096) at a step");
        v.values.helmet.detail = false;
        pick(v, MenuItem::Visor);
        menu_key(v, MenuKey::Right);
        menu_key(v, MenuKey::Right);
        menu_key(v, MenuKey::Right);  // stops at open
        pick(v, MenuItem::HelmetHeight);
        menu_key(v, MenuKey::Left);
        check(v.values.helmet.visor == VisorPosition::Open && line_of(v, MenuItem::Visor).value == L"Open" &&
                  v.values.helmet.height == -1 && line_of(v, MenuItem::HelmetHeight).value == L"1° down",
              "Visor steps to Open and stops; height in degrees");
        // Depth: far, then 3 cm, 1 cm a step up close and 5 cm from 20 cm; back down to far.
        pick(v, MenuItem::HelmetDepth);
        const bool startsFar = line_of(v, MenuItem::HelmetDepth).value == L"Far";
        menu_key(v, MenuKey::Right);
        const bool nearest = v.values.helmet.depth == kHelmetDepthMin && line_of(v, MenuItem::HelmetDepth).value == L"3 cm";
        for (int i = 0; i < 17; ++i)
            menu_key(v, MenuKey::Right);
        const bool twenty = v.values.helmet.depth == 20;
        menu_key(v, MenuKey::Right);
        const bool coarse = v.values.helmet.depth == 25;
        for (int i = 0; i < 60; ++i)
            menu_key(v, MenuKey::Left);
        check(startsFar && nearest && twenty && coarse && v.values.helmet.depth == 0,
              "Helmet depth: Far, then 3 cm, 1 cm steps to 20 cm, then 5 cm; down again to Far");
        v.launch.helmetPieces = false;
        pick(v, MenuItem::Crop);
        v.launch.cropHeight = 50;  // launched with more off: less now is softer until the next launch
        check(!menu_notes(v).empty() && menu_notes(v).back().find(L"Less crop") == 0, "the crop: less than at launch is noted");
    }

    // The focus shape (both methods), on the Foveation card as in the launcher: Rectangle by default with its Corner
    // radius; Custom shape, three lines in the radius's place for any number of points (Adjust point, Up/Down,
    // Left/Right), a percent of the box a step, written to [quad] and read back.
    {
        SettingsMenu f;
        go(f, MenuPage::Foveation);
        pick(f, MenuItem::Shape);
        check(line_of(f, MenuItem::Shape).value == L"Rectangle" && has(f, MenuItem::Corners) && !has(f, MenuItem::ShapePoint) &&
                  !menu_notes(f).empty() && menu_notes(f).front().rfind(L"Custom shape", 0) == 0,
              "Shape: Rectangle with its corner radius, and on the line a note on what Custom shape does");
        check(menu_key(f, MenuKey::Right) && f.values.shape.custom && !has(f, MenuItem::Corners) &&
                  at(f, MenuItem::ShapePoint) == at(f, MenuItem::Shape) + 1 &&
                  at(f, MenuItem::ShapePointY) == at(f, MenuItem::Shape) + 2 &&
                  at(f, MenuItem::ShapePointX) == at(f, MenuItem::Shape) + 3 &&
                  line_of(f, MenuItem::Shape).value == L"Custom shape" &&
                  line_of(f, MenuItem::ShapePoint).label == L"Adjust point" &&
                  line_of(f, MenuItem::ShapePoint).value == L"Whole shape" &&
                  line_of(f, MenuItem::ShapePointY).value == L"0" && line_of(f, MenuItem::ShapePointX).value == L"0",
              "Custom shape: Adjust point (Whole shape first, its middle at the box's), its Up/Down and Left/Right under it");
        // Point 2 (the top right): 6 down and 25 in; Left wraps the picker to the last point.
        pick(f, MenuItem::ShapePoint);
        check(!menu_key(f, MenuKey::Right) && f.shapePoint == 0 && line_of(f, MenuItem::ShapePoint).value == L"Point 1 of 4" &&
                  line_of(f, MenuItem::ShapePointY).value == L"50" && line_of(f, MenuItem::ShapePointX).value == L"-50",
              "Adjust point: Right from Whole shape picks point 1 (the box's top left), no value changed");
        check(!menu_key(f, MenuKey::Right) && f.shapePoint == 1 && line_of(f, MenuItem::ShapePoint).value == L"Point 2 of 4",
              "Adjust point: Right picks the next point");
        pick(f, MenuItem::ShapePointY);
        for (int i = 0; i < 6; ++i)
            menu_key(f, MenuKey::Left);
        pick(f, MenuItem::ShapePointX);
        for (int i = 0; i < 25; ++i)
            menu_key(f, MenuKey::Left);
        check(f.values.shape.points[1] == FocusPoint{25, 44} && line_of(f, MenuItem::ShapePointY).value == L"44" &&
                  line_of(f, MenuItem::ShapePointX).value == L"25" && f.values.shape.points[0] == FocusPoint{-50, 50},
              "Up/Down, Left/Right: the picked point moves a percent a step; the others stay");
        pick(f, MenuItem::ShapePointY);
        f.values.shape.points[1].y = kFocusPointReach;
        check(!menu_key(f, MenuKey::Right) && f.values.shape.points[1].y == kFocusPointReach, "Up/Down: held at the box's edge");
        pick(f, MenuItem::ShapePoint);
        f.shapePoint = 0;
        check(!menu_key(f, MenuKey::Left) && f.shapePoint == kFocusWholeShape && !menu_key(f, MenuKey::Left) &&
                  f.shapePoint == 3,
              "Adjust point: Left from the first point to Whole shape, then wraps to the last");
        const auto shapeIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_shape.ini").wstring();
        DeleteFileW(shapeIni.c_str());
        write_menu_values(shapeIni.c_str(), f.values);
        const FocusShape back = read_focus_shape(shapeIni.c_str());
        wchar_t text[64] = {};
        GetPrivateProfileStringW(L"quad", L"shape_points", L"", text, 64, shapeIni.c_str());
        WritePrivateProfileStringW(L"quad", L"shape_points", L"-80,0 0,90 30,-10", shapeIni.c_str());
        const FocusShape clamped = read_focus_shape(shapeIni.c_str());
        DeleteFileW(shapeIni.c_str());
        check(back == f.values.shape && std::wstring(text) == L"-50,50 25,50 50,-50 -50,-50" && clamped.count == 3 &&
                  clamped.points[0] == FocusPoint{-50, 0} && clamped.points[1] == FocusPoint{0, 50},
              "Focus shape: [quad] focus_shape and shape_points round-trip; out of range clamps to the box");
        // The words the layer keeps: a box sends none, as does the outline that is the box itself.
        FocusShape box = f.values.shape;
        box.custom = false;
        FocusShape corners;
        corners.custom = true;
        check(focus_shape_words(f.values.shape).any() && !focus_shape_words(box).any() && !focus_shape_words(corners).any(),
              "Focus shape: the compositor gets the outline; a box (or the box's own corners) sends none");
        f.values.shape.custom = false;
        pick(f, MenuItem::Shape);
        check(menu_key(f, MenuKey::Left) && f.values.shape.custom && f.values.shape.points[1] == FocusPoint{25, 50},
              "Focus shape: back to Custom shape keeps the points set before");
    }
    // Whole shape: Up/Down and Left/Right move every point together, as far as the box allows, the shape kept.
    {
        SettingsMenu w;
        w.values.shape = focus_shape_of({{-30, 40}, {30, 40}, {40, -20}, {-40, -20}});  // a windscreen, 80 x 60
        go(w, MenuPage::Foveation);
        check(line_of(w, MenuItem::ShapePoint).value == L"Whole shape" && line_of(w, MenuItem::ShapePointY).value == L"10" &&
                  line_of(w, MenuItem::ShapePointX).value == L"0",
              "Whole shape: its middle 10 up of the box's");
        pick(w, MenuItem::ShapePointY);
        for (int i = 0; i < 20; ++i)
            menu_key(w, MenuKey::Left);
        pick(w, MenuItem::ShapePointX);
        for (int i = 0; i < 6; ++i)
            menu_key(w, MenuKey::Right);
        check(w.values.shape.points[0] == FocusPoint{-24, 20} && w.values.shape.points[2] == FocusPoint{46, -40} &&
                  line_of(w, MenuItem::ShapePointY).value == L"-10" && line_of(w, MenuItem::ShapePointX).value == L"6",
              "Whole shape: 20 down and 6 right, every point with it");
        for (int i = 0; i < 10; ++i)
            menu_key(w, MenuKey::Right);
        check(!menu_key(w, MenuKey::Right) && w.values.shape.points[2] == FocusPoint{50, -40} &&
                  w.values.shape.points[3] == FocusPoint{-30, -40},
              "Whole shape: stops at the box's edge without squashing the shape");
        FocusShape s = focus_shape_of({{-10, 10}, {10, 10}, {0, -10}});
        check(focus_shape_move_to(s, 30, -35) && focus_shape_centre(s) == FocusPoint{30, -35} &&
                  s.points[2] == FocusPoint{30, -45},
              "focus_shape_move_to: the middle where asked");
    }
    // Adding and removing points (the launcher's preview): between the neighbours of the nearest edge, at most ten, at
    // least three.
    {
        FocusShape s = focus_shape_of({{-50, 50}, {50, 50}, {50, -50}, {-50, -50}});
        check(focus_shape_add_point(s, {0, 52}) == 1 && s.count == 5 && s.points[1] == FocusPoint{0, 50} &&
                  s.points[2] == FocusPoint{50, 50},
              "a point added on the top edge goes between the top corners (clamped into the box)");
        check(focus_shape_add_point(s, {-48, 0}) == 5 && s.points[5] == FocusPoint{-48, 0}, "one by the left edge: last");
        while (s.count < kFocusPointsMax)
            focus_shape_add_point(s, {10, -10});
        check(focus_shape_add_point(s, {0, 0}) == -1 && s.count == kFocusPointsMax, "no more than ten points");
        check(focus_shape_remove_point(s, 1) && s.count == kFocusPointsMax - 1 && s.points[1] == FocusPoint{50, 50},
              "a point removed: the next takes its place");
        FocusShape three = focus_shape_of({{0, 50}, {50, -50}, {-50, -50}});
        check(!focus_shape_remove_point(three, 0) && three.count == 3, "never fewer than three");
        check(focus_point_near(three, 48, -47, 6) == 1 && focus_point_near(three, 0, 0, 6) == -1, "the point near a click");
    }
    // The horizontal offset: on the Foveation page under the vertical one, its label by the mode, right and left.
    {
        SettingsMenu h;
        go(h, MenuPage::Foveation);
        check(at(h, MenuItem::FocusOffsetX) == at(h, MenuItem::FocusOffset) + 1 &&
                  line_of(h, MenuItem::FocusOffsetX).label == L"Horizontal gaze offset" &&
                  line_of(h, MenuItem::FocusOffsetX).value == L"0°",
              "Horizontal gaze offset: under Gaze offset, 0 to start");
        pick(h, MenuItem::FocusOffsetX);
        menu_key(h, MenuKey::Right);
        menu_key(h, MenuKey::Right);
        check(h.values.offset.gazeX == 2 && h.values.offset.fixedX == 0 &&
                  line_of(h, MenuItem::FocusOffsetX).value == L"2° right",
              "Horizontal gaze offset: Right moves it right, the fixed one stays");
        h.values.eyeTracking = false;
        menu_key(h, MenuKey::Left);
        check(h.values.offset.fixedX == -1 && line_of(h, MenuItem::FocusOffsetX).label == L"Horizontal position" &&
                  line_of(h, MenuItem::FocusOffsetX).value == L"1° left",
              "Horizontal position: the fixed box's own, left");
        const auto offsetIni = (std::filesystem::temp_directory_path() / L"simqvfr_menu_offset_x.ini").wstring();
        DeleteFileW(offsetIni.c_str());
        write_menu_values(offsetIni.c_str(), h.values);
        const FocusOffset read = read_focus_offset(offsetIni.c_str());
        DeleteFileW(offsetIni.c_str());
        check(read.fixedX == -1 && read.gazeX == 2, "Horizontal offsets: written to [quad] and read back");
    }
    {  // The Profile line (profile/profiles.h): first on the Picture page, stepping through and asking the layer.
        SettingsMenu p;
        p.launch = {50, 39, 39};
        check(menu_page_items(p)[1] != MenuItem::Profile, "Profile: no line without profiles");
        p.profiles = {L"Performance", L"Balanced", L"Quality", L"Night"};
        p.selected = 1;
        check(menu_page_items(p)[1] == MenuItem::Profile && menu_lines(p)[1].label == L"Profile" &&
                  menu_lines(p)[1].value == L"Your own" && menu_page_items(p)[2] == MenuItem::HeadResolution,
              "Profile: Picture's first line, before the Resolution card; none in use shows as your own");
        const MenuValues before = p.values;
        check(!menu_key(p, MenuKey::Right) && p.profile == 0 && p.profileRequest == 0 && p.values.periphery == before.periphery &&
                  menu_lines(p)[1].value == L"Performance",
              "Profile: Right from none takes the first, asks the layer to use it, changes no value itself");
        p.profileRequest = -1;
        check(!menu_key(p, MenuKey::Left) && p.profile == 3 && p.profileRequest == 3, "Profile: Left wraps to the last");
        check(!menu_key(p, MenuKey::Right) && p.profile == 0, "Profile: Right wraps to the first");
        p.profileChanged = true;
        check(menu_lines(p)[1].value == L"Performance (changed)", "Profile: changed since it was used");
        SettingsMenu none = p;
        none.profile = -1;
        check(!menu_key(none, MenuKey::Left) && none.profile == 3, "Profile: Left from none takes the last");
    }
    {  // The longest page scrolls: the page switch pinned, the list from menu_first_visible, three notes, the footer and
       // the hint, none over another.
        SettingsMenu full;
        full.launch = {50, 39, 39, 4000, 3400};
        full.launch.sharpening = true;
        full.profiles = {L"Performance", L"Balanced", L"Quality"};
        full.values.shape.custom = true;  // Custom shape: three lines in the radius's place
        go(full, MenuPage::Foveation);
        const std::vector<std::wstring> notes = {L"note one", L"note two", L"note three"};
        const std::wstring footer = L"Overlay Ctrl+Alt+P  ·  Visor Ctrl+Alt+V";
        const int height = menu_list_height(true, notes.size(), true);
        std::vector<MenuLine> lines = menu_lines(full);
        int listed = 0;
        for (size_t i = 1; i < lines.size(); ++i)
            listed += lines[i].header ? kMenuHeaderHeight : kMenuLineHeight;
        check(listed > height && menu_first_visible(lines, 1, height) == 1, "a page longer than the panel starts at its top");
        full.selected = static_cast<int>(lines.size()) - 1;  // Show focus outline, the last
        lines = menu_lines(full);
        const int first = menu_first_visible(lines, 1, height);
        int shownHeight = 0;
        for (size_t i = static_cast<size_t>(first); i < lines.size(); ++i)
            shownHeight += lines[i].header ? kMenuHeaderHeight : kMenuLineHeight;
        check(first > 1 && shownHeight <= height && menu_first_visible(lines, first, height) == first,
              "selecting the last line scrolls just far enough to show it, and stays");
        full.selected = at(full, MenuItem::EyeTracking);
        lines = menu_lines(full);
        check(menu_first_visible(lines, first, height) == at(full, MenuItem::HeadFoveation),
              "back up to Foveated mode: its heading shows with it");
        const std::vector<uint32_t> page = draw_menu_panel(menu_title(full), menu_resolution(full), menu_stats(full),
                                                           menu_lines(full), notes, L"hint", L"", footer, L"", false,
                                                           menu_tabs(full), full.page, menu_first_visible(menu_lines(full), 1, height));
        // Rows with text: any pixel brighter than the background. The notes end above the footer's band, which has text.
        const auto row_has_text = [&page](int y) {
            for (int x = 36; x < kPanelWidth - 36; ++x)
                if ((page[static_cast<size_t>(y) * kPanelWidth + x] & 0xff) > 0x60)
                    return true;
            return false;
        };
        int lastNoteRow = 0;
        for (int y = 0; y < kPanelHeight - 100; ++y)
            if (row_has_text(y))
                lastNoteRow = y;
        bool footerText = false;
        for (int y = kPanelHeight - 96; y < kPanelHeight - 56; ++y)
            footerText |= row_has_text(y);
        check(lastNoteRow < kPanelHeight - 100 && footerText, "the panel: the list and three notes end above the footer, which shows");
        // SIMQVFR_MENU_SAVE=<path>.bmp: this page saved there, and LMU's Picture page (DLSS, DLSS-NR, Vision) beside it
        // as <path>-picture.bmp, to look at.
        const auto save = [](const std::wstring& path, const std::vector<uint32_t>& pixels) {
            if (FILE* f = _wfopen(path.c_str(), L"wb")) {
                const int w = kPanelWidth, h = kPanelHeight;
                BITMAPFILEHEADER file{0x4D42, static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + w * h * 4), 0, 0,
                                      sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
                BITMAPINFOHEADER info{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
                fwrite(&file, sizeof(file), 1, f);
                fwrite(&info, sizeof(info), 1, f);
                for (const uint32_t p : pixels) {
                    const uint8_t bgra[4] = {static_cast<uint8_t>(p >> 16), static_cast<uint8_t>(p >> 8), static_cast<uint8_t>(p), 255};
                    fwrite(bgra, 4, 1, f);
                }
                fclose(f);
            }
        };
        if (wchar_t path[MAX_PATH] = {}; GetEnvironmentVariableW(L"SIMQVFR_MENU_SAVE", path, MAX_PATH)) {
            save(path, page);
            SettingsMenu lmu;
            lmu.launch = {40, 40, 40, 5190, 4168, 36.95};
            lmu.launch.sharpening = lmu.launch.ownDlss = lmu.launch.ownNr = lmu.launch.eyeOff = true;
            lmu.profiles = {L"Performance", L"Balanced", L"Quality"};
            lmu.values.dlss.on = true;
            pick(lmu, MenuItem::DlssFocusMode);
            const std::vector<MenuLine> lmuLines = menu_lines(lmu);
            const MenuResolution lmuRes = menu_resolution(lmu);
            const std::vector<std::wstring> lmuNotes = menu_notes(lmu);
            const int lmuFirst = menu_first_visible(lmuLines, 1, menu_list_height(lmuRes.shown, lmuNotes.size(), true));
            std::wstring other = path;
            other.insert(other.size() - 4, L"-picture");
            save(other, draw_menu_panel(menu_title(lmu), lmuRes, menu_stats(lmu), lmuLines, lmuNotes, L"hint", menu_subtitle(lmu),
                                        footer, L"GPU 9.8 ms · CPU 7.1 ms · 1.3 ms left · 0% missed", false,
                                        menu_tabs(lmu), lmu.page, lmuFirst));
        }
    }
    {  // The hotkeys footer ([menu] hotkey_footer): on by default, on the Headset menu card, read and written.
        SettingsMenu f;
        f.launch = {50, 39, 39};
        go(f, MenuPage::Headset);
        pick(f, MenuItem::HotkeyFooter);
        check(menu_page(f) == MenuPage::Headset && f.values.hotkeyFooter &&
                  line_of(f, MenuItem::HotkeyFooter).label == L"Show the hotkeys under the menu" &&
                  line_of(f, MenuItem::HotkeyFooter).value == L"On" && at(f, MenuItem::HotkeyFooter) < at(f, MenuItem::HeadOverlay),
              "Show the hotkeys under the menu: on by default, the Headset menu card's last line");
        check(menu_key(f, MenuKey::Right) && !f.values.hotkeyFooter && line_of(f, MenuItem::HotkeyFooter).value == L"Off",
              "the hotkeys footer: Right or Left turns it off and on");
        const std::wstring ini = temp_path(L"simqvfr-menu-footer.ini");
        DeleteFileW(ini.c_str());
        check(read_menu_values(ini.c_str()).hotkeyFooter && write_menu_values(ini.c_str(), f.values) &&
                  !read_menu_values(ini.c_str()).hotkeyFooter,
              "the hotkeys footer: unset is on; written and read back");
        DeleteFileW(ini.c_str());
    }
    {  // The main thread's core ([cpu] isolate_main_thread): every game, the Game page's CPU card, off by default.
        SettingsMenu f;
        f.launch = {50, 39, 39};
        check(menu_pages(f).back() == MenuPage::Game && go(f, MenuPage::Game) && menu_page_name(f) == L"Perf. Enhancers" &&
                  menu_page_items(f) == std::vector<MenuItem>{MenuItem::Page, MenuItem::HeadCpu, MenuItem::CpuIsolateMain,
                                                         MenuItem::Turbo} &&
                  line_of(f, MenuItem::HeadCpu).label == L"CPU",
              "Game: the last page, its CPU card");
        pick(f, MenuItem::CpuIsolateMain);
        check(!f.values.cpuIsolateMain && line_of(f, MenuItem::CpuIsolateMain).label == L"Give the main thread a core of its own" &&
                  line_of(f, MenuItem::CpuIsolateMain).value == L"Off",
              "the main thread's core: the launcher's name, off by default");
        check(menu_key(f, MenuKey::Right) && f.values.cpuIsolateMain && line_of(f, MenuItem::CpuIsolateMain).value == L"On",
              "a step gives it its own core");
        const std::wstring ini = temp_path(L"simqvfr-menu-cpu.ini");
        DeleteFileW(ini.c_str());
        check(!read_menu_values(ini.c_str()).cpuIsolateMain && write_menu_values(ini.c_str(), f.values) &&
                  read_menu_values(ini.c_str()).cpuIsolateMain,
              "the main thread's core: unset is off; written and read back");
        DeleteFileW(ini.c_str());
        SettingsMenu headset;
        go(headset, MenuPage::Headset);
        check(!has(headset, MenuItem::CpuIsolateMain), "not on the Headset page");
        // Turbo mode ([cpu] turbo, layer/turbo.h): beside it, off by default, live.
        pick(f, MenuItem::Turbo);
        check(!f.values.turbo && line_of(f, MenuItem::Turbo).label == L"Turbo mode" &&
                  line_of(f, MenuItem::Turbo).value == L"Off",
              "turbo: the launcher's name, off by default");
        check(menu_key(f, MenuKey::Right) && f.values.turbo && line_of(f, MenuItem::Turbo).value == L"On",
              "a step turns turbo on");
        DeleteFileW(ini.c_str());
        check(!read_menu_values(ini.c_str()).turbo && write_menu_values(ini.c_str(), f.values) &&
                  read_menu_values(ini.c_str()).turbo,
              "turbo: unset is off; written and read back");
        DeleteFileW(ini.c_str());
    }
    {  // Sim-QVFR's frame generation on the Game page (LMU, ACE: a launch with it on): Mode Off, Fixed 2x, Automatic.
        SettingsMenu f;
        f.launch = {50, 39, 39};
        f.launch.ownFg = true;
        f.values.fgOn = true;
        f.values.fgAutomatic = false;
        go(f, MenuPage::Game);
        check(has(f, MenuItem::HeadOwnFg) && has(f, MenuItem::OwnFgAutomatic) && !has(f, MenuItem::OwnFgBelow),
              "frame generation: its section, Fixed 2x without Automatic's sliders");
        pick(f, MenuItem::OwnFgAutomatic);
        check(line_of(f, MenuItem::OwnFgAutomatic).value == L"Fixed 2x", "Mode: Fixed 2x");
        check(menu_key(f, MenuKey::Right) && f.values.fgOn && f.values.fgAutomatic &&
                  line_of(f, MenuItem::OwnFgAutomatic).value == L"Automatic" && has(f, MenuItem::OwnFgBelow) &&
                  has(f, MenuItem::OwnFgHeadroom),
              "Right: Automatic, its two sliders under it");
        check(!menu_key(f, MenuKey::Right) && f.values.fgAutomatic, "Automatic is the last: Right holds");
        check(menu_key(f, MenuKey::Left) && f.values.fgOn && !f.values.fgAutomatic, "Left: Fixed 2x again");
        check(menu_key(f, MenuKey::Left) && !f.values.fgOn && line_of(f, MenuItem::OwnFgAutomatic).value == L"Off" &&
                  !has(f, MenuItem::OwnFgBelow),
              "Left again: Off (live), no sliders");
        check(!menu_key(f, MenuKey::Left) && !f.values.fgOn, "Off is the first: Left holds");
        const std::wstring ini = temp_path(L"simqvfr-menu-fg.ini");
        DeleteFileW(ini.c_str());
        check(write_menu_values(ini.c_str(), f.values) &&
                  GetPrivateProfileIntW(L"experiment", L"framegen", 7, ini.c_str()) == 0 && !read_menu_values(ini.c_str()).fgOn,
              "Off writes [experiment] framegen=0");
        check(menu_key(f, MenuKey::Right) && write_menu_values(ini.c_str(), f.values) &&
                  GetPrivateProfileIntW(L"experiment", L"framegen", 7, ini.c_str()) == 1 && read_menu_values(ini.c_str()).fgOn &&
                  !read_menu_values(ini.c_str()).fgAutomatic,
              "Fixed 2x writes framegen=1, framegen_automatic=0");
        DeleteFileW(ini.c_str());
        SettingsMenu without;
        go(without, MenuPage::Game);
        check(!has(without, MenuItem::OwnFgAutomatic), "no section in a launch without it");
        // Live Frame pacing (Lowest Latency <-> Picture Perfect): shown only when ownFgInterp is true and FG is on.
        f.launch.ownFgInterp = false;
        f.values.fgOn = true;
        check(!has(f, MenuItem::OwnFgPacing), "Frame pacing hidden when backend does not support interpolation");
        f.launch.ownFgInterp = true;
        check(has(f, MenuItem::OwnFgPacing) && line_of(f, MenuItem::OwnFgPacing).value == L"Lowest Latency",
              "Frame pacing defaults to Lowest Latency when supported");
        pick(f, MenuItem::OwnFgPacing);
        check(menu_key(f, MenuKey::Right) && f.values.fgInterpolate &&
                  line_of(f, MenuItem::OwnFgPacing).value == L"Picture Perfect",
              "Right toggles Frame pacing to Picture Perfect");
        const std::wstring pacingIni = temp_path(L"simqvfr-menu-fg-pacing.ini");
        DeleteFileW(pacingIni.c_str());
        check(write_menu_values(pacingIni.c_str(), f.values) && read_menu_values(pacingIni.c_str()).fgInterpolate,
              "Picture Perfect writes framegen_mode=interpolate");
        check(menu_key(f, MenuKey::Left) && !f.values.fgInterpolate &&
                  line_of(f, MenuItem::OwnFgPacing).value == L"Lowest Latency" &&
                  write_menu_values(pacingIni.c_str(), f.values) && !read_menu_values(pacingIni.c_str()).fgInterpolate,
              "Left toggles back to Lowest Latency and writes framegen_mode=extrapolate");
        WritePrivateProfileStringW(L"experiment", L"framegen_mode", L"copy", pacingIni.c_str());
        MenuValues copyVals = read_menu_values(pacingIni.c_str());
        check(copyVals.fgCopy && !copyVals.fgInterpolate && write_menu_values(pacingIni.c_str(), copyVals) &&
                  read_menu_values(pacingIni.c_str()).fgCopy,
              "manual framegen_mode=copy preserved across menu writes");
        DeleteFileW(pacingIni.c_str());
    }

    // Only what changed is written (ini_put.h): WritePrivateProfileString rewrites the whole ini for every key, even
    // one that already holds the value, and a step changes one key of the ~50 the menu writes.
    {
        const std::wstring ini = temp_path(L"simqvfr-menu-only-changes.ini");
        const auto bytes = [&ini] {
            std::string text;
            if (FILE* f = _wfopen(ini.c_str(), L"rb")) {
                char buffer[4096];
                for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), f)) > 0;)
                    text.append(buffer, n);
                std::fclose(f);
            }
            return text;
        };
        const auto put_text = [&ini](const std::string& text) {
            if (FILE* f = _wfopen(ini.c_str(), L"wb")) {
                std::fwrite(text.data(), 1, text.size(), f);
                std::fclose(f);
            }
        };
        // Spaces round the value: a rewrite by Windows would make the line "focus_percent=31".
        const std::string original = "; notes\r\n[experiment]\r\nfocus_percent = 31\r\n";
        put_text(original);
        check(ini_put(ini.c_str(), L"experiment", L"focus_percent", 31) && bytes() == original,
              "ini_put: the value already there: the file is left as it is");
        check(ini_put(ini.c_str(), L"experiment", L"focus_percent", 32) &&
                  GetPrivateProfileIntW(L"experiment", L"focus_percent", 0, ini.c_str()) == 32,
              "ini_put: a different value is written");
        check(ini_put(ini.c_str(), L"quad", L"feather_percent", 0) &&
                  GetPrivateProfileIntW(L"quad", L"feather_percent", 7, ini.c_str()) == 0,
              "ini_put: a missing key is written");
        const std::wstring longValue(200, L'x');
        check(ini_put(ini.c_str(), L"x", L"long", longValue.c_str()) && ini_put(ini.c_str(), L"x", L"long", longValue.c_str()),
              "ini_put: a value longer than its read buffer is written each time");

        // A step's write: every value again, one of them changed. Only that key's line changes. A fresh file: a
        // rewrite keeps a key's own spacing ("focus_percent =32" above).
        DeleteFileW(ini.c_str());
        MenuValues v = read_menu_values(ini.c_str());
        write_menu_values(ini.c_str(), v);
        const std::string before = bytes();
        check(write_menu_values(ini.c_str(), v) && bytes() == before, "menu step: the same values again leave the ini as it is");
        v.width = 33;
        write_menu_values(ini.c_str(), v);
        std::string expected = before;
        const size_t at = expected.find("focus_percent=35");
        if (at != std::string::npos)
            expected.replace(at, 16, "focus_percent=33");
        check(at != std::string::npos && bytes() == expected, "menu step: only the changed key's line is rewritten");
        DeleteFileW(ini.c_str());

        // On the documented ini (34 KB): 20 steps took ~7 s when every key was rewritten (0.37 s a step).
        const std::wstring documented = temp_path(L"simqvfr-menu-documented.ini");
        const bool copied = CopyFileW(L"" SIM_QVFR_DOCUMENTED_INI, documented.c_str(), FALSE) != 0;
        MenuValues d = read_menu_values(documented.c_str());
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; ++i) {
            d.width = 50 + i;
            write_menu_values(documented.c_str(), d);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::printf("     20 menu steps on the documented ini: %.0f ms (%.1f ms a step)\n", ms, ms / 20);
        check(copied && read_menu_values(documented.c_str()).width == 69 && ms < 3000,
              "menu step: on the documented ini, 20 steps well under the 7 s a full rewrite took");
        DeleteFileW(documented.c_str());
    }

    // Sim-QVFR's own DLSS (engine/dlss_settings.h): its card on the View page only where the launch can run it, its
    // choices stepped, and [dlss] in the ini, read from an older file's [experiment] lmu_dlss_* keys while [dlss] lacks
    // its own.
    {
        SettingsMenu dm;
        dm.launch = {50, 39, 39};
        const auto has_dlss = [](SettingsMenu s) { return go(s, MenuPage::Picture) && has(s, MenuItem::DlssOn); };
        check(!has_dlss(dm), "DLSS card: none without a launch that can run it");
        dm.launch.ownDlss = true;
        check(has_dlss(dm), "DLSS card: shown for the launch, on the Picture page");
        go(dm, MenuPage::Picture);
        check(at(dm, MenuItem::HeadDlss) == at(dm, MenuItem::Optimize) + 1 && at(dm, MenuItem::DlssOn) == at(dm, MenuItem::HeadDlss) + 1 &&
                  menu_page_items(dm).back() == MenuItem::DlssOn && line_of(dm, MenuItem::DlssOn).label == L"Use DLSS" &&
                  line_of(dm, MenuItem::HeadDlss).label == L"DLSS",
              "DLSS card: off, only its switch (the launcher's Use DLSS), after the Resolution card");
        pick(dm, MenuItem::DlssOn);
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.on && has(dm, MenuItem::DlssFocusMode) &&
                  has(dm, MenuItem::DlssFocusPreset) && has(dm, MenuItem::DlssEyePreset) && has(dm, MenuItem::DlssSharpening) &&
                  line_of(dm, MenuItem::DlssOn).value == L"On",
              "DLSS card: on, then the focus views' mode and preset, the eyes' preset and texture sharpening");
        check(menu_subtitle(dm).find(L"NVIDIA DLSS") == 0, "DLSS card: what runs it, under the title");
        pick(dm, MenuItem::DlssFocusMode);  // Focus views: DLAA, then smaller renders; the ends hold
        check(!menu_key(dm, MenuKey::Left) && dm.values.dlss.focusScale == 100 && line_of(dm, MenuItem::DlssFocusMode).value == L"DLAA",
              "DLSS card: Left from DLAA stays at DLAA");
        for (int i = 0; i < 4; ++i)
            menu_key(dm, MenuKey::Right);
        check(dm.values.dlss.focusScale == 50 && line_of(dm, MenuItem::DlssFocusMode).value == L"Performance (50%)" &&
                  !menu_key(dm, MenuKey::Right),
              "DLSS card: Right steps to Performance (50%), the last");
        pick(dm, MenuItem::DlssFocusPreset);
        check(line_of(dm, MenuItem::DlssFocusPreset).value == L"Default (M)",
              "DLSS card: the focus preset's default named as NGX's for Performance");
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.focusPreset == 11 && line_of(dm, MenuItem::DlssFocusPreset).value == L"K",
              "DLSS card: the focus preset steps to K");
        pick(dm, MenuItem::DlssEyePreset);
        check(dm.values.dlss.eyePreset == 11 && menu_key(dm, MenuKey::Right) && dm.values.dlss.eyePreset == 6 &&
                  line_of(dm, MenuItem::DlssEyePreset).value == L"F (cheaper)",
              "DLSS card: the eyes' preset K by default, F a step on");
        pick(dm, MenuItem::DlssSharpening);  // texture sharpening: off by default, then the focus views, then the eyes too
        check(dm.values.dlss.textureSharpening == 0 && line_of(dm, MenuItem::DlssSharpening).value == L"Off" &&
                  !menu_key(dm, MenuKey::Left),
              "DLSS card: texture sharpening off by default, Left from Off stays there");
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.textureSharpening == 1 &&
                  line_of(dm, MenuItem::DlssSharpening).value == L"Focus only" && menu_key(dm, MenuKey::Right) &&
                  dm.values.dlss.textureSharpening == 2 && line_of(dm, MenuItem::DlssSharpening).value == L"Focus and periphery" &&
                  !menu_key(dm, MenuKey::Right),
              "DLSS card: texture sharpening steps to Focus only, then Focus and periphery, the last");
        pick(dm, MenuItem::DlssLightGlow);  // the lights' glow: off by default, then low, then high
        check(at(dm, MenuItem::DlssLightGlow) == at(dm, MenuItem::DlssSharpening) + 1 && dm.values.dlss.lightGlow == 0 &&
                  line_of(dm, MenuItem::DlssLightGlow).label == L"Light glow" &&
                  line_of(dm, MenuItem::DlssLightGlow).value == L"Off" && !menu_key(dm, MenuKey::Left),
              "DLSS card: Light glow after texture sharpening, off by default, Left from Off stays there");
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.lightGlow == 50 &&
                  line_of(dm, MenuItem::DlssLightGlow).value == L"Low" && menu_key(dm, MenuKey::Right) &&
                  dm.values.dlss.lightGlow == 100 && line_of(dm, MenuItem::DlssLightGlow).value == L"High",
              "DLSS card: Light glow steps to Low (50), then High (100)");
        check(menu_key(dm, MenuKey::Right) && dm.values.dlss.lightGlow == 200 &&
                  line_of(dm, MenuItem::DlssLightGlow).value == L"Bright lights (experimental)" &&
                  !menu_key(dm, MenuKey::Right) && menu_key(dm, MenuKey::Left) && dm.values.dlss.lightGlow == 100,
              "DLSS card: Light glow's last step Bright lights (200), no wrap; Left back to High");
        dm.values.dlss.lightGlow = 0;
        const auto has_note = [&](const wchar_t* start) {
            for (const std::wstring& n : menu_notes(dm))
                if (n.rfind(start, 0) == 0)
                    return true;
            return false;
        };
        check(has_note(L"Texture sharpening was off at launch"),
              "DLSS card: texture sharpening turned on with it off at launch: the note says the next launch");
        dm.launch.sharpeningReady = true;
        check(!has_note(L"Texture sharpening was off at launch"), "DLSS card: on at launch: no such note (its settings live)");
        {  // AMD FSR, an experiment (MenuLaunch::fsr): the Upscaler row after the switch; NGX's presets go under FSR
            SettingsMenu fm = dm;
            fm.launch.fsr = true;
            check(at(fm, MenuItem::DlssUpscaler) == at(fm, MenuItem::DlssOn) + 1 &&
                      line_of(fm, MenuItem::DlssUpscaler).value == L"NVIDIA DLSS",
                  "DLSS card with FSR allowed: the Upscaler row, NVIDIA DLSS by default");
            pick(fm, MenuItem::DlssUpscaler);
            fm.values.dlss.focusScale = 100;
            menu_key(fm, MenuKey::Right);
            check(fm.values.dlss.upscaler == 1 && line_of(fm, MenuItem::DlssUpscaler).value == L"AMD FSR" &&
                      has(fm, MenuItem::DlssFocusMode) && has(fm, MenuItem::DlssSharpening) && has(fm, MenuItem::DlssLightGlow) &&
                      !has(fm, MenuItem::DlssFocusPreset) &&
                      !has(fm, MenuItem::DlssEyePreset) && line_of(fm, MenuItem::DlssFocusMode).value == L"Native AA" &&
                      line_of(fm, MenuItem::HeadDlss).label == L"FSR",
                  "Right takes AMD FSR: the focus views (DLAA named Native AA) and texture sharpening; the card is FSR's");
            {  // Light glow under FSR: Off and Bright lights only (Low and High lower DLSS's exposure)
                SettingsMenu gm = fm;
                pick(gm, MenuItem::DlssLightGlow);
                gm.values.dlss.lightGlow = 0;
                check(line_of(gm, MenuItem::DlssLightGlow).value == L"Off" && menu_key(gm, MenuKey::Right) &&
                          gm.values.dlss.lightGlow == 200 &&
                          line_of(gm, MenuItem::DlssLightGlow).value == L"Bright lights (experimental)" &&
                          !menu_key(gm, MenuKey::Right) && menu_key(gm, MenuKey::Left) && gm.values.dlss.lightGlow == 0,
                      "FSR: Light glow steps Off, Bright lights (200), the last; Left back to Off");
                gm.values.dlss.lightGlow = 100;
                check(line_of(gm, MenuItem::DlssLightGlow).value == L"Off" && menu_key(gm, MenuKey::Right) &&
                          gm.values.dlss.lightGlow == 200,
                      "FSR: High (DLSS's) reads Off under FSR; Right takes Bright lights");
            }
            check(menu_key(fm, MenuKey::Left) && fm.values.dlss.upscaler == 0 && has(fm, MenuItem::DlssFocusPreset),
                  "back to NVIDIA DLSS, its presets again");
            check(!has(dm, MenuItem::DlssUpscaler), "DLSS card without the experiment: no Upscaler row");
        }
        {  // A PC without an NVIDIA RTX card: AMD FSR runs the views; the card is FSR's, no presets, no Upscaler row
            SettingsMenu am = dm;
            am.launch.fsrPc = true;
            am.launch.fsr = true;  // the RTX test's key changes nothing here
            am.values.dlss.focusScale = 100;
            check(line_of(am, MenuItem::HeadDlss).label == L"FSR" && !has(am, MenuItem::DlssUpscaler) && !has(am, MenuItem::DlssFocusPreset) &&
                      at(am, MenuItem::DlssFsrVersion) == at(am, MenuItem::DlssOn) + 1 &&
                      at(am, MenuItem::DlssFocusMode) == at(am, MenuItem::DlssFsrVersion) + 1 &&
                      line_of(am, MenuItem::DlssOn).label == L"Use FSR" && line_of(am, MenuItem::DlssFocusMode).value == L"Native AA",
                  "FSR without an RTX card: the card FSR's, its switch Use FSR, its version, Native AA, no presets or Upscaler row");
            // FSR's version ([dlss] fsr_version, live): FSR 4 (the default: the newest the GPU has), FSR 3.1
            check(line_of(am, MenuItem::DlssFsrVersion).label == L"FSR version" &&
                      line_of(am, MenuItem::DlssFsrVersion).value == L"FSR 4",
                  "FSR version row: FSR 4 by default");
            pick(am, MenuItem::DlssFsrVersion);
            check(menu_key(am, MenuKey::Right) && am.values.dlss.fsrVersion == 3 &&
                      line_of(am, MenuItem::DlssFsrVersion).value == L"FSR 3.1",
                  "FSR version: Right takes FSR 3.1 ([dlss] fsr_version 3)");
            check(menu_key(am, MenuKey::Left) && am.values.dlss.fsrVersion == 0 &&
                      line_of(am, MenuItem::DlssFsrVersion).value == L"FSR 4",
                  "FSR version: Left back to FSR 4");
        }
        {  // ATS, ETS2 on an RTX PC (DLSS in the game's chain; MenuLaunch::fsr set for them by layer/menu.cpp): DLSS or
           // FSR live, the chain's own rows under each
            SettingsMenu sm = dm;
            sm.launch.dlssInGameChain = true;
            sm.launch.fsr = true;
            sm.values.dlss.upscaler = 0;
            sm.values.dlss.focusScale = 67;
            check(at(sm, MenuItem::DlssUpscaler) == at(sm, MenuItem::DlssOn) + 1 && has(sm, MenuItem::DlssFocusPreset) &&
                      has(sm, MenuItem::DlssEyePreset) && !has(sm, MenuItem::DlssSharpening) &&
                      !has(sm, MenuItem::DlssLightGlow),
                  "SCS games on RTX: the Upscaler row, DLSS's presets, no texture sharpening or light glow");
            pick(sm, MenuItem::DlssUpscaler);
            menu_key(sm, MenuKey::Right);
            const auto notes_have = [&](const wchar_t* start) {
                for (const std::wstring& n : menu_notes(sm))
                    if (n.rfind(start, 0) == 0)
                        return true;
                return false;
            };
            check(sm.values.dlss.upscaler == 1 && line_of(sm, MenuItem::HeadDlss).label == L"FSR" &&
                      line_of(sm, MenuItem::DlssOn).label == L"Use FSR",
                  "SCS games: Right takes AMD FSR live: the card FSR's");
            check(has(sm, MenuItem::DlssUpscaler) && at(sm, MenuItem::DlssFsrVersion) == at(sm, MenuItem::DlssUpscaler) + 1 &&
                      at(sm, MenuItem::DlssFocusMode) == at(sm, MenuItem::DlssFsrVersion) + 1 &&
                      !has(sm, MenuItem::DlssFocusPreset) && !has(sm, MenuItem::DlssEyePreset) &&
                      !has(sm, MenuItem::DlssSharpening) && !has(sm, MenuItem::DlssLightGlow),
                  "SCS games under FSR: the Upscaler row, FSR's version, then its focus modes only");
            check(line_of(sm, MenuItem::DlssFocusMode).value == L"Quality (67%)", "SCS games under FSR: 67% reads Quality");
            check(notes_have(L"Focus view drawn smaller and upscaled by FSR") &&
                      !notes_have(L"Focus view drawn smaller and upscaled by DLSS"),
                  "SCS games under FSR: the upscale note names FSR");
            sm.values.dlss.focusScale = 100;
            check(line_of(sm, MenuItem::DlssFocusMode).value == L"Native AA" &&
                      !notes_have(L"Focus view drawn smaller"),
                  "SCS games under FSR at 100%: Native AA, no upscale note");
        }

        const std::wstring ini = temp_path(L"simqvfr-menu-dlss.ini");
        DeleteFileW(ini.c_str());
        DlssSettings fresh = read_dlss_settings(ini.c_str());
        check(!fresh.on && fresh.folder.empty() && fresh.focusScale == 100 && fresh.focusPreset == 0 && fresh.eyePreset == 11 &&
                  fresh.textureSharpening == 0 && fresh.carVectors && fresh.lightGlow == 0,
              "[dlss]: an empty file reads off, DLAA, NGX's default, K, no texture sharpening, the other cars' motion on, "
              "no light glow");
        // An older file: [experiment] lmu_dlss=2, its folder, 50%, preset 0, the eyes on F.
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss", L"2", ini.c_str());
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss_folder", L"K:\\Games\\X", ini.c_str());
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss_focus_scale", L"50", ini.c_str());
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss_preset", L"0", ini.c_str());
        WritePrivateProfileStringW(L"experiment", L"lmu_dlss_eye_preset", L"F", ini.c_str());
        const DlssSettings old = read_dlss_settings(ini.c_str());
        check(old.on && old.folder == L"K:\\Games\\X" && old.focusScale == 50 && old.focusPreset == 0 && old.eyePreset == 6,
              "[dlss]: an older file's [experiment] lmu_dlss_* keys read in its place");
        DlssSettings mine = old;
        mine.on = false;
        mine.focusScale = 67;
        mine.focusPreset = 13;
        mine.eyePreset = 11;
        mine.textureSharpening = 2;
        mine.carVectors = false;
        mine.lightGlow = 50;
        check(fresh.upscaler == 0 && old.upscaler == 0, "[dlss]: upscaler NVIDIA DLSS unless the file says fsr");
        mine.upscaler = 1;
        check(fresh.fsrVersion == 0, "[dlss]: fsr_version the newest (FSR 4 where the GPU has it) unless the file says 3.1");
        mine.fsrVersion = 3;
        check(write_dlss_settings(ini.c_str(), mine) && read_dlss_settings(ini.c_str()) == mine,
              "[dlss]: written and read back (the other cars' motion off, AMD FSR, FSR 3.1 too), ahead of the older keys");
        {
            wchar_t version[16] = {};
            GetPrivateProfileStringW(L"dlss", L"fsr_version", L"", version, 16, ini.c_str());
            check(std::wstring(version) == L"3.1", "[dlss]: fsr_version written as 3.1");
        }
        wchar_t text0[16] = {};
        GetPrivateProfileStringW(L"dlss", L"upscaler", L"", text0, 16, ini.c_str());
        check(std::wstring(text0) == L"fsr", "[dlss]: the upscaler written by name");
        wchar_t text[16] = {};
        GetPrivateProfileStringW(L"dlss", L"focus_preset", L"", text, 16, ini.c_str());
        const std::wstring focusText = text;
        GetPrivateProfileStringW(L"dlss", L"eye_preset", L"", text, 16, ini.c_str());
        check(focusText == L"M" && std::wstring(text) == L"K", "[dlss]: presets written as their letters");
        WritePrivateProfileStringW(L"dlss", L"focus_scale", L"60", ini.c_str());
        WritePrivateProfileStringW(L"dlss", L"focus_preset", L"J", ini.c_str());
        WritePrivateProfileStringW(L"dlss", L"texture_sharpening", L"7", ini.c_str());
        WritePrivateProfileStringW(L"dlss", L"light_glow", L"80", ini.c_str());
        const DlssSettings odd = read_dlss_settings(ini.c_str());
        check(odd.lightGlow == 100, "[dlss]: a light glow between the steps snaps to the nearest (80: High)");
        {  // light_glow: the old values as before, Bright lights (200), each written back (a file of its own)
            const std::wstring glowIni = temp_path(L"simqvfr-menu-glow.ini");
            for (const auto& [text, value] : {std::pair{L"0", 0}, std::pair{L"50", 50}, std::pair{L"100", 100},
                                             std::pair{L"200", 200}, std::pair{L"190", 200}}) {
                DeleteFileW(glowIni.c_str());
                WritePrivateProfileStringW(L"dlss", L"light_glow", text, glowIni.c_str());
                const DlssSettings g = read_dlss_settings(glowIni.c_str());
                check(g.lightGlow == value && write_dlss_settings(glowIni.c_str(), g) &&
                          read_dlss_settings(glowIni.c_str()).lightGlow == value,
                      "[dlss]: light_glow 0 / 50 / 100 read as before, 200 Bright lights (190 snaps to it), written back");
            }
            DeleteFileW(glowIni.c_str());
        }

        check(odd.focusScale == 58 && odd.focusPreset == 0 && odd.textureSharpening == 2,
              "[dlss]: a scale between modes snaps to the nearest; a preset not offered reads as NGX's default; a "
              "sharpening past the last reads as the last");
        check(read_menu_values(ini.c_str()).dlss == odd, "[dlss]: the menu's values read it");
        DeleteFileW(ini.c_str());
    }

    // DLSS-NR on those views (engine/nr_settings.h): its card only where the launch can run it (the player's
    // nvngx_dlssnr.dll there), its switches and sliders stepped within their ranges, [dlss_nr] read with the menu's values.
    {
        SettingsMenu nm;
        nm.launch = {50, 39, 39};
        nm.launch.ownDlss = true;
        const auto has_page = [](const SettingsMenu& s) {
            const std::vector<MenuPage> pages = menu_pages(s);
            return std::find(pages.begin(), pages.end(), MenuPage::Nr) != pages.end();
        };
        const auto has_nr = [](SettingsMenu s) { return go(s, MenuPage::Nr) && has(s, MenuItem::NrOn); };
        check(!has_page(nm) && !has_nr(nm), "DLSS-NR page: none for a game that can't run it");
        nm.launch.nrPage = true;
        check(has_page(nm) && menu_pages(nm)[1] == MenuPage::Nr && !has_nr(nm),
              "DLSS-NR page: after Picture for a game that can run it; no switch without the player's DLL at launch");
        {
            SettingsMenu need = nm;
            go(need, MenuPage::Nr);
            bool says = false;
            for (const std::wstring& n : menu_notes(need))
                says |= n.rfind(L"Needs your own nvngx_dlssnr.dll", 0) == 0;
            check(says && menu_tabs(need)[1] == L"DLSS-NR", "DLSS-NR page without the DLL: it says what it needs");
        }
        nm.launch.ownNr = true;
        check(has_nr(nm), "DLSS-NR page: its switch for the launch");
        {
            SettingsMenu pic = nm;
            go(pic, MenuPage::Picture);
            check(!has(pic, MenuItem::NrOn) && !has(pic, MenuItem::HeadNr), "DLSS-NR: no longer on the Picture page");
        }
        go(nm, MenuPage::Nr);
        check(menu_page_items(nm).back() == MenuItem::NrOn && line_of(nm, MenuItem::NrOn).label == L"Use DLSS-NR" &&
                  line_of(nm, MenuItem::HeadNr).label == L"DLSS-NR",
              "DLSS-NR page: off, only its switch (the launcher's Use DLSS-NR)");
        pick(nm, MenuItem::NrOn);
        check(menu_key(nm, MenuKey::Right) && nm.values.nr.on && has(nm, MenuItem::NrIntensity) && has(nm, MenuItem::NrPeriphery) &&
                  !has(nm, MenuItem::NrPeripheryScale) && line_of(nm, MenuItem::NrOn).value == L"On",
              "DLSS-NR card: on, then the model's settings, the order, the focus working size, the edge blend, the periphery");
        check(menu_subtitle(nm).find(L"neural rendering") != std::wstring::npos, "DLSS-NR card: what it is, under the title");
        pick(nm, MenuItem::NrIntensity);
        check(!menu_key(nm, MenuKey::Right) && nm.values.nr.intensity == 100 && menu_key(nm, MenuKey::Left) &&
                  nm.values.nr.intensity == 95 && line_of(nm, MenuItem::NrIntensity).value == L"95%",
              "DLSS-NR card: intensity stops at 100%, steps down by 5");
        pick(nm, MenuItem::NrStyle);
        check(line_of(nm, MenuItem::NrStyle).value == L"Standard" && menu_key(nm, MenuKey::Right) && menu_key(nm, MenuKey::Right) &&
                  line_of(nm, MenuItem::NrStyle).value == L"Cinematic" && !menu_key(nm, MenuKey::Right),
              "DLSS-NR card: style steps Standard, Natural, Cinematic, the last");
        pick(nm, MenuItem::NrPreset);
        check(line_of(nm, MenuItem::NrPreset).value == L"Default" && menu_key(nm, MenuKey::Right) && nm.values.nr.preset == 1 &&
                  line_of(nm, MenuItem::NrPreset).value == L"A (original)",
              "DLSS-NR card: preset steps from the runtime's default to A");
        pick(nm, MenuItem::NrLocalTone);
        for (int i = 0; i < 12; ++i)
            menu_key(nm, MenuKey::Right);
        check(nm.values.nr.localTone == 200 && line_of(nm, MenuItem::NrLocalTone).value == L"200%",
              "DLSS-NR card: local tone stops at 200%");
        pick(nm, MenuItem::NrOrder);
        check(line_of(nm, MenuItem::NrOrder).value == L"After DLSS" && menu_key(nm, MenuKey::Right) && nm.values.nr.beforeDlss &&
                  line_of(nm, MenuItem::NrOrder).value == L"Before DLSS",
              "DLSS-NR card: it runs after DLSS by default, before it a step on");
        pick(nm, MenuItem::NrFocusScale);
        for (int i = 0; i < 20; ++i)
            menu_key(nm, MenuKey::Left);
        check(nm.values.nr.focusScale == kNrScaleMin, "DLSS-NR card: the focus working size stops at its minimum");
        pick(nm, MenuItem::NrLimit);
        check(line_of(nm, MenuItem::NrLimit).value == L"1.0 MP a view" && menu_key(nm, MenuKey::Right) &&
                  nm.values.nr.workingLimit == 11 && line_of(nm, MenuItem::NrLimit).value == L"1.1 MP a view",
              "DLSS-NR card: the working size limit is 1.0 megapixel a view by default, a tenth a step");
        pick(nm, MenuItem::NrPeriphery);
        check(!nm.values.nr.periphery && menu_key(nm, MenuKey::Right) && nm.values.nr.periphery &&
                  menu_page_items(nm).back() == MenuItem::NrPeripheryCoverage,
              "DLSS-NR card: the periphery off by default; on, its working size and coverage follow");
        pick(nm, MenuItem::NrPeripheryCoverage);
        check(line_of(nm, MenuItem::NrPeripheryCoverage).value == L"100%" && menu_key(nm, MenuKey::Left) &&
                  nm.values.nr.peripheryCoverage == 90,
              "DLSS-NR card: the periphery covered steps down from all of it");
        const auto has_note = [&](const wchar_t* start) {
            for (const std::wstring& n : menu_notes(nm))
                if (n.rfind(start, 0) == 0)
                    return true;
            return false;
        };
        check(has_note(L"Runs with DLSS on"), "DLSS-NR card: with DLSS off the note says it runs with DLSS on");
        nm.values.dlss.on = true;
        check(!has_note(L"Runs with DLSS on"), "DLSS-NR card: with DLSS on, no such note");

        const std::wstring ini = temp_path(L"simqvfr-menu-nr.ini");
        DeleteFileW(ini.c_str());
        check(write_nr_settings(ini.c_str(), nm.values.nr) && read_menu_values(ini.c_str()).nr == nm.values.nr,
              "[dlss_nr]: the menu's values read what the page wrote");
        DeleteFileW(ini.c_str());
    }
    {  // Road focus ([quad] focus_corridor): the Foveation page's switch for a game with it, fixed foveation only
        SettingsMenu r;
        r.launch = {50, 39, 39};
        r.values.eyeTracking = false;
        go(r, MenuPage::Foveation);
        check(!has(r, MenuItem::FocusCorridor), "road focus: not on the Foveation page of a game without it");
        r.launch.focusCorridor = true;
        check(has(r, MenuItem::FocusCorridor) && line_of(r, MenuItem::FocusCorridor).value == L"Off" &&
                  !has(r, MenuItem::FocusCorridorPreset) && !MenuValues{}.focusCorridor,
              "road focus: off by default (the player opts in), its lines hidden");
        r.values.focusCorridor = true;
        check(has(r, MenuItem::FocusCorridor) && at(r, MenuItem::FocusCorridor) + 1 == at(r, MenuItem::FocusCorridorPreset) &&
                  at(r, MenuItem::FocusCorridorPreset) + 1 == at(r, MenuItem::FocusCorridorWidth) &&
                  line_of(r, MenuItem::FocusCorridorPreset).value == L"Preset A" &&
                  at(r, MenuItem::FocusCorridorWidth) + 1 == at(r, MenuItem::FocusCorridorHeight) &&
                  at(r, MenuItem::FocusCorridorHeight) + 1 == at(r, MenuItem::FocusCorridorSpread) &&
                  at(r, MenuItem::FocusCorridorSpread) + 1 == at(r, MenuItem::FocusCorridorBlend) &&
                  line_of(r, MenuItem::FocusCorridorSpread).label == L"Road widening" &&
                  line_of(r, MenuItem::FocusCorridorSpread).value == L"15°" &&
                  at(r, MenuItem::FocusCorridorBlend) + 1 == at(r, MenuItem::FocusCorridorShow) &&
                  at(r, MenuItem::FocusCorridorShow) + 1 == at(r, MenuItem::Outline) &&
                  line_of(r, MenuItem::FocusCorridorBlend).value == L"1.0 m" &&
                  line_of(r, MenuItem::FocusCorridorShow).value == L"Off" &&
                  line_of(r, MenuItem::FocusCorridorHeight).label == L"Road height" &&
                  line_of(r, MenuItem::FocusCorridorHeight).value == L"3.5 m" &&
                  line_of(r, MenuItem::FocusCorridor).label == L"Road focus" &&
                  line_of(r, MenuItem::FocusCorridor).value == L"On" &&
                  line_of(r, MenuItem::FocusCorridorWidth).label == L"Road width" &&
                  line_of(r, MenuItem::FocusCorridorWidth).value == L"10 m",
              "road focus on: its preset (A), width (10 m) and height (3.5 m) under it, before the outline");
        r.launch.ownDlss = true;
        r.values.dlss.on = true;
        check(at(r, MenuItem::FocusCorridorShow) + 1 == at(r, MenuItem::Outline),
              "road focus: no DLSS band line, with Sim-QVFR's DLSS on too");
        pick(r, MenuItem::FocusCorridorBlend);
        check(menu_key(r, MenuKey::Left) && r.values.focusCorridorBlend == 9 &&
                  line_of(r, MenuItem::FocusCorridorBlend).value == L"0.9 m",
              "road edge blend: a tenth of a metre a step");
        pick(r, MenuItem::FocusCorridorSpread);
        for (int i = 0; i < 40; ++i)
            menu_key(r, MenuKey::Right);
        check(r.values.focusCorridorSpread == 25 && !menu_key(r, MenuKey::Right) &&
                  line_of(r, MenuItem::FocusCorridorSpread).value == L"25°",
              "road widening: up to 25 degrees, a degree a step");
        for (int i = 0; i < 40; ++i)
            menu_key(r, MenuKey::Left);
        check(r.values.focusCorridorSpread == 10, "road widening: down to 10 (below it corners fall out)");
        r.values.focusCorridorSpread = 12;
        pick(r, MenuItem::FocusCorridorShow);
        check(menu_key(r, MenuKey::Right) && r.values.focusCorridorShow, "show road focus area: switches on");
        r.values.focusCorridorBlend = kFocusCorridorBlend.def;
        r.values.focusCorridorShow = false;
        r.values.eyeTracking = true;
        check(!has(r, MenuItem::FocusCorridor) && !has(r, MenuItem::FocusCorridorWidth),
              "road focus: hidden while the focus follows the eyes");
        r.values.eyeTracking = false;
        pick(r, MenuItem::FocusCorridorWidth);
        for (int i = 0; i < 20; ++i)
            menu_key(r, MenuKey::Right);
        check(r.values.focusCorridorWidth == 20 && !menu_key(r, MenuKey::Right), "road width: up to 20 m, a metre a step");
        for (int i = 0; i < 20; ++i)
            menu_key(r, MenuKey::Left);
        check(r.values.focusCorridorWidth == 5, "road width: down to 5 m");
        pick(r, MenuItem::FocusCorridorHeight);
        menu_key(r, MenuKey::Right);
        check(r.values.focusCorridorHeight == 40 && line_of(r, MenuItem::FocusCorridorHeight).value == L"4.0 m",
              "road height: half a metre a step");
        for (int i = 0; i < 20; ++i)
            menu_key(r, MenuKey::Left);
        check(r.values.focusCorridorHeight == 20, "road height: down to 2 m");
        pick(r, MenuItem::FocusCorridor);
        check(menu_key(r, MenuKey::Right) && !r.values.focusCorridor && !has(r, MenuItem::FocusCorridorWidth) &&
                  !has(r, MenuItem::FocusCorridorHeight) && !has(r, MenuItem::FocusCorridorPreset),
              "road focus: off, its preset, width and height hidden");
        {  // On: the cockpit's shape and size, the player's kept; off: theirs back.
            const FocusShape own = focus_shape_of({{-50, 40}, {50, 40}, {40, -50}, {-40, -50}});
            r.values.shape = own;
            r.values.width = 44;
            r.values.height = 38;
            pick(r, MenuItem::FocusCorridor);
            menu_key(r, MenuKey::Right);
            check(r.values.focusCorridor && r.values.shape == road_focus_cockpit_shape() &&
                      r.values.width == kRoadFocusCockpitWidth && r.values.height == kRoadFocusCockpitHeight &&
                      r.values.roadSaved.have && r.values.roadSaved.shape == own && r.values.roadSaved.width == 44,
                  "road focus on: the cockpit shape at its size, the player's own kept");
            const std::wstring savedIni = temp_path(L"simqvfr-menu-road-saved.ini");
            DeleteFileW(savedIni.c_str());
            write_menu_values(savedIni.c_str(), r.values, false, false, false, false, false, true);
            check(read_menu_values(savedIni.c_str()).roadSaved == r.values.roadSaved,
                  "road focus: the player's own shape and size kept in the ini");
            DeleteFileW(savedIni.c_str());
            pick(r, MenuItem::FocusCorridor);
            menu_key(r, MenuKey::Right);
            check(!r.values.focusCorridor && r.values.shape == own && r.values.width == 44 && r.values.height == 38 &&
                      !r.values.roadSaved.have,
                  "road focus off: the player's own shape and size back");
            {  // Preset B: picked while on, set at once (smaller, 8 degrees down); off, the player's own place back
                r.values.offset.fixed = 3;
                pick(r, MenuItem::FocusCorridor);
                menu_key(r, MenuKey::Right);  // on, preset A
                pick(r, MenuItem::FocusCorridorPreset);
                check(menu_key(r, MenuKey::Right) && r.values.focusCorridorPreset == 1 && r.values.width == 46 &&
                          r.values.height == 43 && r.values.offset.fixed == -8 &&
                          line_of(r, MenuItem::FocusCorridorPreset).value == L"Preset B",
                      "road focus preset B: picked while on, its size and place set at once");
                check(!menu_key(r, MenuKey::Right), "road focus preset: B the last");
                pick(r, MenuItem::FocusCorridor);
                menu_key(r, MenuKey::Right);  // off
                check(r.values.shape == own && r.values.width == 44 && r.values.height == 38 && r.values.offset.fixed == 3,
                      "road focus off after preset B: the player's own shape, size and place back");
                r.values.focusCorridorPreset = 0;
                r.values.offset.fixed = 0;
            }
            r.launch.runtimeFocusWidth = 46;  // native quad views: the runtime's focus region
            r.launch.runtimeFocusHeight = 52;
            pick(r, MenuItem::FocusCorridor);
            menu_key(r, MenuKey::Right);
            check(r.values.width == 46 && r.values.height == 52 && r.values.shape == road_focus_cockpit_shape(),
                  "road focus on under native quad views: the cockpit shape no larger than the runtime's focus region");
            pick(r, MenuItem::FocusCorridor);
            menu_key(r, MenuKey::Right);
        }
        {  // a preset set before the runtime's focus region was known, capped once it is (road_focus_capped)
            FocusShape shape;
            int width = kFocusPercent.def, height = kFocusHeightPercent.def;
            FocusOffset offset;
            road_focus_apply(0, shape, width, height, offset);  // no region known: preset A at its own size
            check(width == kRoadFocusCockpitWidth && height == kRoadFocusCockpitHeight,
                  "road focus cap: preset A uncapped with no region known");
            check(!road_focus_capped(0, shape, width, height, 0, 0) && width == kRoadFocusCockpitWidth,
                  "road focus cap: nothing while the region is unknown");
            check(road_focus_capped(0, shape, width, height, 46, 52) && width == 46 && height == 52,
                  "road focus cap: preset A capped to the runtime's region");
            check(!road_focus_capped(0, shape, width, height, 46, 52), "road focus cap: once (already inside)");
            int own = 72, ownH = 60;  // the player's own size on the preset's shape: theirs
            check(!road_focus_capped(0, shape, own, ownH, 46, 52) && own == 72,
                  "road focus cap: a size the player changed is left alone");
            FocusShape rect;  // the player's own shape at preset A's size: theirs too
            int rw = kRoadFocusCockpitWidth, rh = kRoadFocusCockpitHeight;
            check(!road_focus_capped(0, rect, rw, rh, 46, 52), "road focus cap: another shape is left alone");
            road_focus_apply(1, shape, width, height, offset);  // preset B (46 x 43) fits a 46 x 52 region
            check(!road_focus_capped(1, shape, width, height, 46, 52) && width == 46 && height == 43,
                  "road focus cap: preset B already inside the region");
            // Through an ini, as the layer reads it: the preset's shape reads back equal.
            const std::wstring capIni = temp_path(L"simqvfr-menu-corridor-cap.ini");
            DeleteFileW(capIni.c_str());
            MenuValues capValues;
            road_focus_apply(0, capValues.shape, capValues.width, capValues.height, capValues.offset);
            capValues.focusCorridor = true;
            write_menu_values(capIni.c_str(), capValues, false, false, false, false, false, true);
            int iw = ini_int(capIni.c_str(), kFocusPercent), ih = ini_int(capIni.c_str(), kFocusHeightPercent, iw);
            check(road_focus_capped(ini_int(capIni.c_str(), kFocusCorridorPreset), read_focus_shape(capIni.c_str()), iw,
                                    ih, 46, 52) &&
                      iw == 46 && ih == 52,
                  "road focus cap: the preset read back from an ini is capped");
            DeleteFileW(capIni.c_str());
        }
        const std::wstring ini = temp_path(L"simqvfr-menu-corridor.ini");
        DeleteFileW(ini.c_str());
        write_menu_values(ini.c_str(), r.values, false, false, false, false, false, false);
        check(GetPrivateProfileIntW(L"quad", L"focus_corridor", -1, ini.c_str()) == -1,
              "road focus: not written for a game without it");
        write_menu_values(ini.c_str(), r.values, false, false, false, false, false, true);
        const MenuValues back = read_menu_values(ini.c_str());
        check(!back.focusCorridor && back.focusCorridorWidth == 5 && back.focusCorridorHeight == 20 &&
                  back.focusCorridorSpread == 12 &&
                  GetPrivateProfileIntW(L"quad", L"focus_corridor", -1, ini.c_str()) == 0,
              "road focus: written for a game with it, and read back");
        DeleteFileW(ini.c_str());
    }

    return test_result();
}
