// settings_menu_test: the focus shape (custom points, whole shape, adding and removing), the horizontal offset
// and road focus.
#include "common.h"

using namespace simqvfr;

namespace settings_menu_test_impl {

void focus_shape_checks() {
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
}

void whole_shape_checks() {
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
}

void shape_points_checks() {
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
}

void horizontal_offset_checks() {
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
}

void road_focus_checks() {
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
}

// This file's failed checks (test_util.h counts them per source file), added up by main.
int focus_shape_failures() { return failures; }

}  // namespace settings_menu_test_impl
