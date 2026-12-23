// settings_menu_test: selection and steps, the launch-size note and fit, the ini round trip, the lines, the
// Headset page's cards and the panel image and place.
#include "common.h"

using namespace simqvfr;

namespace settings_menu_test_impl {

void pages_and_steps_checks(SettingsMenu& m) {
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
}

void launch_size_checks(SettingsMenu& run) {
    // Launch-size note: periphery or focus pixels above the launch.
    SettingsMenu over;
    over.launch = {50, 39, 39};
    check(!menu_over_launch(over), "the default values fit a launch at the defaults");
    over.values.density = 120;
    check(menu_over_launch(over), "more density than the launch is flagged");

    // The 14:19 run: launched at periphery 10%, density 120% over 30% x 25% (focus views 36% x 30% of
    // a 5190x4168 eye); then periphery 30% and density 100% over 43% x 42%.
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
}

void ini_lines_and_panel_checks(SettingsMenu& run) {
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
}

void panel_place_checks() {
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
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int menu_basics_failures() { return failures; }

}  // namespace settings_menu_test_impl
