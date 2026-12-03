// The pointer: what's under it, dragging sliders and the menu panel, popups, the game tabs, and the folder
// and runtime pickers.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>

#include "../launcher.h"
#include "../launch_plan.h"
#include "../preflight.h"
#include "../report.h"
#include "../settings.h"
#include "../../games/game.h"
#include "window_state.h"
#include "card.h"

#pragma comment(lib, "comdlg32.lib")

namespace simqvfr::launcher::ui::win {

// ---- Input -------------------------------------------------------------------------------------

void clip_hits_since(size_t from, const Rect& clip) {
    std::vector<Hit> kept(app.hits.begin(), app.hits.begin() + static_cast<std::ptrdiff_t>(std::min(from, app.hits.size())));
    for (size_t i = from; i < app.hits.size(); ++i) {
        Hit h = app.hits[i];
        const float x0 = std::max(h.r.x, clip.x), y0 = std::max(h.r.y, clip.y);
        const float x1 = std::min(h.r.right(), clip.right()), y1 = std::min(h.r.bottom(), clip.bottom());
        if (x1 <= x0 || y1 <= y0)
            continue;  // wholly outside what shows
        h.r = {x0, y0, x1 - x0, y1 - y0};
        kept.push_back(std::move(h));
    }
    app.hits = std::move(kept);
}

const Hit* hit_at(float x, float y) {
    for (auto it = app.hits.rbegin(); it != app.hits.rend(); ++it)
        if (it->id != kText && it->r.contains(x, y))
            return &*it;
    return nullptr;
}

void set_slider_from_x(float x) {
    int* v = slider_value(app.dragging);
    if (!v)
        return;
    const float travel = app.dragTrack.w - 18;
    const float f = std::clamp((x - app.dragTrack.x - 9) / travel, 0.0f, 1.0f);
    const int before = *v;
    // Inner resolution in its steps (100% reachable); the arrow keys still move every slider by 1.
    const int step = app.dragging == kInner ? kInnerDragStep
                     : app.dragging == kRegDecrease || app.dragging == kRegIncrease ? kRegulatorMsDragStep
                     : app.dragging == kRegRaiseFrames                              ? kRegulatorRaiseFramesDragStep
                                                                                      : 1;
    *v = slider_value_at(app.dragRange, f, step);
    if (app.dragging == kColorValue)
        apply_color_edit();  // the brightness: the edited game's colour follows
    shape_slider_set(app.dragging);
    changed(false);
    if (*v != before && app.iniFound)
        push_live();  // the running game follows the knob; the settings save once it is let go
}

// The place a preview drag or the arrows change: the settings menu's, the performance overlay's or the clock's.
std::pair<int*, int*> placement_of(Ctl id) {
    return id == kOsdPanel     ? std::pair{&app.s.osd.yaw, &app.s.osd.pitch}
           : id == kClockPanel ? std::pair{&app.s.clock.yaw, &app.s.clock.pitch}
                               : std::pair{&app.s.menuYaw, &app.s.menuPitch};
}

// The custom focus shape in the preview: where (x, y) lies in eye `eye`'s drawn focus box, as a point (percent of the
// box from its centre, x right, y up; past the box held at its edge).
FocusPoint shape_point_at(int eye, float x, float y) {
    const Rect& box = app.shapeBox[std::clamp(eye, 0, 1)];
    if (box.w <= 0 || box.h <= 0)
        return {};
    return clamp_focus_point({static_cast<int>(std::lround(((x - box.x) / box.w - 0.5f) * 100)),
                              static_cast<int>(std::lround((0.5f - (y - box.y) / box.h) * 100))});
}

void shape_slider_set(Ctl id) {
    if ((id != kShapePointY && id != kShapePointX) || app.shapePoint != kFocusWholeShape)
        return;
    const FocusPoint c = focus_shape_centre(app.s.shape);
    focus_shape_move_to(app.s.shape, id == kShapePointX ? app.shapeCentre[0] : c.x,
                        id == kShapePointY ? app.shapeCentre[1] : c.y);
}

void shape_press(int option, float x, float y) {
    const int eye = option / kShapeCanvasEye, point = option % kShapeCanvasEye;
    app.shapeDragEye = eye;
    if (GetKeyState(VK_SHIFT) < 0) {  // Shift+drag anywhere on the area: the whole shape, held where it was pressed
        app.shapePoint = kFocusWholeShape;
        app.shapeGrab = shape_point_at(eye, x, y);
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return;
    }
    if (point == kShapeCanvasBox) {  // on the area: a point there, between the neighbours of the edge it's nearest
        const int added = focus_shape_add_point(app.s.shape, shape_point_at(eye, x, y));
        if (added < 0) {
            app.dragging = kNone;  // the outline is full
            return;
        }
        app.shapePoint = added;
        changed(false);
        if (app.iniFound)
            push_live();
    } else {
        app.shapePoint = std::clamp(point, 0, std::clamp(app.s.shape.count, 1, kFocusPointsMax) - 1);
        InvalidateRect(app.hwnd, nullptr, FALSE);
    }
}

void set_shape_point_from(float x, float y) {
    FocusShape& s = app.s.shape;
    if (app.shapePoint == kFocusWholeShape) {  // the whole shape follows the pointer from where it was held
        const FocusPoint p = shape_point_at(app.shapeDragEye, x, y);
        const FocusPoint before = focus_shape_centre(s);
        focus_shape_move(s, p.x - app.shapeGrab.x, p.y - app.shapeGrab.y);
        const FocusPoint after = focus_shape_centre(s);
        app.shapeGrab = {app.shapeGrab.x + after.x - before.x, app.shapeGrab.y + after.y - before.y};
        if (!(after == before)) {
            changed(false);
            if (app.iniFound)
                push_live();
        }
        return;
    }
    app.shapePoint = std::clamp(app.shapePoint, 0, std::clamp(s.count, 1, kFocusPointsMax) - 1);
    const FocusPoint p = shape_point_at(app.shapeDragEye, x, y);
    if (p == s.points[app.shapePoint])
        return;
    s.points[app.shapePoint] = p;
    changed(false);
    if (app.iniFound)
        push_live();  // the running game's shape follows the point; the settings save once it is let go
}

void shape_remove(int option) {
    const int point = option % kShapeCanvasEye;
    if (point == kShapeCanvasBox || !focus_shape_remove_point(app.s.shape, point))
        return;
    app.shapePoint = std::clamp(point - 1, 0, app.s.shape.count - 1);
    changed();
}

// Dragging a panel in the placement preview: its centre follows the pointer (less where it was held).
void set_panel_from(float x, float y) {
    const float k = app.placeFrame.w / kRefFovX;
    if (k <= 0)
        return;
    const auto [yawOf, pitchOf] = placement_of(app.dragging);
    const int yaw = std::clamp(static_cast<int>(std::lround((x - app.placeFrame.x) / k - kRefFovX / 2 + app.grabYaw)),
                               kMenuYawRange.min, kMenuYawRange.max);
    const int pitch = std::clamp(static_cast<int>(std::lround(kRefFovY / 2 - (y - app.placeFrame.y) / k + app.grabPitch)),
                                 kMenuPitchRange.min, kMenuPitchRange.max);
    const bool moved = yaw != *yawOf || pitch != *pitchOf;
    *yawOf = yaw;
    *pitchOf = pitch;
    changed(false);
    if (moved && app.iniFound)
        push_live();  // the running game moves it as it is dragged; the settings save once it is let go
}

// A choice's items and the one chosen now: a pop-up's, or a segmented control's (they share them).
int choice_items(Ctl owner, std::vector<std::wstring>& items) {
    int selected = 0;
    items.clear();
    if (lmu_game_ctl(owner))  // one of LMU's own settings
        return lmu_game_items(owner, items);
    if (const int chosen = mod_choice_items(owner, items); chosen >= 0)  // a mod's choice of 5 to 8 options
        return chosen;
    const auto add_all = [&items](const auto& names) {  // a table's names, each in the player's language
        for (const auto& name : names)
            items.push_back(tr(name));
    };
    if (owner == kOverviewProfile)
        return overview_profile(items);
    if (owner == kPreviewEye) {
        items = {tr(L"Left"), tr(L"Both"), tr(L"Right")};
        return std::clamp(app.previewEye, 0, 2);
    }
    if (owner == kCheekyOuterPreset || owner == kCheekyFocusPreset) {  // Cheeky's presets (the outer views have no game default)
        const bool focus = owner == kCheekyFocusPreset;
        const int value = focus ? app.s.cheeky.focusPreset : app.s.cheeky.outerPreset;
        items.clear();
        selected = 0;
        for (const CheekyPreset& p : kCheekyPresets)
            if (focus || p.value != 0) {
                if (p.value == value)
                    selected = static_cast<int>(items.size());
                items.push_back(tr(p.name));
            }
    } else if (owner == kDlssFocusMode || owner == kDlssFocusPreset || owner == kDlssEyePreset ||
               owner == kDlssSharpening || owner == kDlssGlow || owner == kDlssCarMotion ||
               owner == kDlssUpscaler || owner == kDlssFsrVersion) {  // DLSS in LMU, DLSS or FSR in ATS and ETS2
        const auto fill = [&items, &selected](const auto& list, int value) {
            items.clear();
            for (const DlssChoice& c : list)
                items.push_back(tr(c.name));
            selected = dlss_choice_index(list, value, true);
        };
        if (owner == kDlssUpscaler)
            fill(kUpscalers, app.s.dlss.upscaler);
        else if (owner == kDlssFsrVersion)
            fill(kFsrVersions, app.s.dlss.fsrVersion);
        else if (owner == kDlssFocusMode && fsr_chosen())  // AMD FSR's names: native AA for DLAA
            fill(kFsrFocusModes, app.s.dlss.focusScale);
        else if (owner == kDlssFocusMode)
            fill(kDlssFocusModes, app.s.dlss.focusScale);
        else if (owner == kDlssFocusPreset)
            fill(kDlssFocusPresets, app.s.dlss.focusPreset);
        else if (owner == kDlssEyePreset)
            fill(kDlssEyePresets, app.s.dlss.eyePreset);
        else if (owner == kDlssCarMotion)
            fill(kDlssCarMotionSources, app.s.dlss.carMotion);
        else if (owner == kDlssGlow && fsr_chosen())  // the FSR card: Off and Bright lights
            fill(kFsrLightGlow, app.s.dlss.lightGlow);
        else if (owner == kDlssGlow)
            fill(kDlssLightGlow, app.s.dlss.lightGlow);
        else
            fill(kDlssTextureSharpening, app.s.dlss.textureSharpening);
    } else if (owner == kNrStyle || owner == kNrPreset) {  // DLSS-NR in LMU
        const bool style = owner == kNrStyle;
        items.clear();
        if (style)
            for (const DlssChoice& c : kNrStyles)
                items.push_back(tr(c.name));
        else
            for (const DlssChoice& c : kNrPresets)
                items.push_back(tr(c.name));
        selected = style ? dlss_choice_index(kNrStyles, app.s.nr.style) : dlss_choice_index(kNrPresets, app.s.nr.preset);
    } else if (owner == kNrOrder) {
        items = {tr(L"After DLSS"), tr(L"Before DLSS")};
        selected = app.s.nr.beforeDlss ? 1 : 0;
    } else if (owner == kCheekyNrPreset) {
        add_all(kCheekyNrPresets);
        selected = app.s.cheeky.nrPreset;
    } else if (owner == kFgMultiplier) {
        items.assign(std::begin(kFgMultipliers), std::end(kFgMultipliers));
        selected = std::clamp(app.s.cheeky.fgMultiplier - 2, 0, 2);
    } else if (owner == kFgRelease) {
        add_all(kCheekyFgReleaseNames);
        selected = cheeky_fg_release_index(app.s.cheeky.fgRelease);
    } else if (owner == kFgScale || owner == kFgPeriphery) {
        items.assign(std::begin(kFgQuarters), std::end(kFgQuarters));
        selected = std::clamp((owner == kFgScale ? app.s.cheeky.fgScale : app.s.cheeky.fgPeriphery) / 25 - 1, 0, 3);
    } else if (owner == kVisor) {
        add_all(kVisorPositionNames);
        selected = static_cast<int>(app.s.helmet.visor);
    } else if (owner == kShape) {
        add_all(kShapeNames);
        selected = app.s.shape.custom ? 1 : 0;
    } else if (owner == kShapePointPick) {  // "Whole shape", then "Point 1" .. the shape's last
        items.push_back(tr(L"Whole shape"));
        for (int i = 0; i < std::clamp(app.s.shape.count, 1, kFocusPointsMax); ++i)
            items.push_back(trf(L"Point {n}", {{L"n", std::to_wstring(i + 1)}}));
        selected = std::clamp(app.shapePoint + 1, 0, static_cast<int>(items.size()) - 1);
    } else if (owner == kDiagKind) {
        add_all(kIssueKinds);
        selected = app.reportKind;
    } else if (owner == kLanguage) {
        selected = language_items(items);
    } else if (owner == kHelmetDetail) {
        add_all(kHelmetDetailNames);  // 2048 or 4096 a side: the help says so
        selected = app.s.helmet.detail ? 1 : 0;
    } else if (owner == kEyeOff) {
        items = {tr(L"None"), tr(L"Left"), tr(L"Right")};  // [quad] eye_off's 0, 1, 2
        selected = std::clamp(app.s.eyeOff, 0, 2);
    } else if (owner == kCorridorPreset) {
        items = {tr(L"Preset A"), tr(L"Preset B")};  // [quad] focus_corridor_preset's 0, 1
        selected = kFocusCorridorPreset.clamp(app.s.corridorPreset);
    } else if (owner == kNightQuality) {  // car_lighting.h's presets: the switches they set (Custom: none selected)
        items = {tr(L"Low"), tr(L"Medium"), tr(L"High")};
        selected = car_lighting_preset_of(app.s.carLight);
    } else if (owner == kLayerProfile) {
        add_all(kLayerProfileNames);
        selected = app.layerProfile;
    } else if (owner == kCheekyNrPasses) {
        items = {tr(L"1 pass"), tr(L"2 passes"), tr(L"3 passes")};
        selected = app.s.cheeky.nrPasses - 1;
    } else {
        add_all(kModeNames);
        selected = app.s.eyeTracking ? 0 : 1;
    }
    return selected;
}

// The choices shown as segmented controls (card.cpp); the others open a pop-up menu.
bool segmented_ctl(Ctl id) {
    switch (id) {
    case kMode:
    case kShape:
    case kVisor:
    case kHelmetDetail:
    case kEyeOff:
    case kCorridorPreset:
    case kNightQuality:
    case kDlssFocusPreset:
    case kDlssEyePreset:
    case kDlssCarMotion:
    case kDlssUpscaler:
    case kDlssFsrVersion:
    case kNrOrder:
    case kFgMultiplier:
    case kFgScale:
    case kFgPeriphery:
    case kLayerProfile:
    case kOverviewProfile:
    case kPreviewEye: return true;
    default: return false;
    }
}

void open_popup(Ctl owner) {
    if (owner == kProfileMenu) {
        open_profile_menu();
        return;
    }
    app.popup.kinds.clear();
    app.popup.actions.clear();
    app.popup.swatches.clear();
    app.popup.opener = kNone;
    for (const Hit& h : app.hits)
        if (h.id == owner) {
            app.popup.anchor = h.r;
            break;
        }
    app.popup.owner = owner;
    app.popup.selected = choice_items(owner, app.popup.items);
    app.popup.hover = app.popup.selected;
    app.popup.open = true;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// A card's ⋯ menu (option: the card's index this frame): Reset this card.
void open_card_menu(int card) {
    if (card < 0 || card >= static_cast<int>(app.cardResets.size()))
        return;
    Popup& p = app.popup;
    p = {};
    p.owner = kCardMenu;
    for (const Hit& h : app.hits)
        if (h.id == kCardMenu && h.option == card)
            p.anchor = h.r;
    p.items = {tr(L"Reset this card…")};
    p.actions = {card};
    p.selected = -1;
    p.hover = 0;
    p.open = true;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

namespace {

// The profile menu's actions besides a profile (its index in app.profileNames, 0 and up).
enum ProfileAction { kActUpdate = -1, kActRevert = -2, kActSave = -3, kActPaste = -4, kActManage = -5, kActRestore = -6, kActUndo = -7 };

int profile_index(const std::wstring& name) {
    for (size_t i = 0; i < app.profileNames.size(); ++i)
        if (_wcsicmp(app.profileNames[i].c_str(), name.c_str()) == 0)
            return static_cast<int>(i);
    return -1;
}

}  // namespace

// The top bar's profile menu: what the settings are now, the presets and saved profiles (the one in use checked), the
// one in use's Update and Revert once the settings differ from it, saving and pasting, the Profiles page, and Restore
// Defaults (its Undo stays in the status and Ctrl+Z). Under the control it was opened from: the top bar's button, or
// the Overview's Custom segment (the segments' last).
void open_profile_menu(Ctl from) {
    Popup& p = app.popup;
    p = {};
    p.owner = kProfileMenu;
    p.opener = from;
    for (const Hit& h : app.hits)
        if (h.id == from)
            p.anchor = h.r;
    if (p.anchor.w <= 0 && from != kProfileMenu) {  // not drawn this frame: under the top bar's button
        open_profile_menu(kProfileMenu);
        return;
    }
    const auto add = [&p](PopupRow kind, const std::wstring& text, int action) {
        p.items.push_back(text);
        p.kinds.push_back(kind);
        p.actions.push_back(action);
    };
    const Readouts ro = readouts(app.s, app.runtime);
    add(PopupRow::Note,
        std::wstring(tr(app.s.eyeTracking ? kModeNames[0] : kModeNames[1])) + L"  ·  " +
            trf(L"Periphery {percent}", {{L"percent", std::to_wstring(app.s.outer) + L"%"}}) + L"  ·  " +
            trf(L"Focus density {percent}",
                {{L"percent", std::to_wstring(static_cast<int>(std::lround(ro.focusDensity * 100))) + L"%"}}),
        0);
    add(PopupRow::Separator, L"", 0);
    const int current = profile_index(app.profileCurrent);
    const size_t presets = builtin_profiles(app.s.eyeTracking).size();
    p.selected = -1;
    for (size_t i = 0; i < app.profileNames.size(); ++i) {
        if (i == presets && presets > 0)
            add(PopupRow::Separator, L"", 0);
        const bool inUse = static_cast<int>(i) == current;
        if (inUse)
            p.selected = static_cast<int>(p.items.size());
        const std::wstring changedSince =
            inUse && !app.profileMatches ? L"  ·  " + std::wstring(tr(L"changed since")) : std::wstring();
        add(PopupRow::Item, (i < presets ? std::wstring(tr(app.profileNames[i])) : app.profileNames[i]) + changedSince,
            static_cast<int>(i));
    }
    add(PopupRow::Separator, L"", 0);
    if (current >= 0 && !app.profileMatches) {
        if (static_cast<size_t>(current) >= presets)
            add(PopupRow::Item, trf(L"Update {profile} with these settings", {{L"profile", app.profileCurrent}}),
                kActUpdate);
        add(PopupRow::Item, trf(L"Revert to {profile}", {{L"profile", app.profileCurrent}}), kActRevert);
    }
    add(PopupRow::Item, tr(L"Save current settings…"), kActSave);
    add(PopupRow::Item, tr(L"Paste a shared profile"), kActPaste);
    add(PopupRow::Item, tr(L"Manage profiles…"), kActManage);
    add(PopupRow::Separator, L"", 0);
    if (app.undoChange)
        add(PopupRow::Item, trf(L"Undo {change} (Ctrl+Z)", {{L"change", app.undoText}}), kActUndo);
    add(PopupRow::Item, trf(L"Restore defaults for {game}…", {{L"game", short_name()}}), kActRestore);
    p.hover = p.selected;
    p.open = true;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

namespace {

void profile_menu_action(int option) {
    if (option < 0 || option >= static_cast<int>(app.popup.actions.size()))
        return;
    const int action = app.popup.actions[static_cast<size_t>(option)], current = profile_index(app.profileCurrent);
    switch (action) {
    case kActUpdate: activate(kProfileUpdate, current); break;
    case kActRevert: activate(kProfileRevert, current); break;
    case kActSave: activate(kProfileSave, -1); break;
    case kActPaste: activate(kProfilePaste, -1); break;
    case kActManage: open_panel(PanelKind::Profiles); break;
    case kActRestore: activate(kRestore, -1); break;
    case kActUndo: undo_change(); break;
    default: activate(kProfileUse, action); break;
    }
}

void choose(Ctl owner, int option) {
    if (lmu_game_ctl(owner)) {  // LMU's own file, not Sim-QVFR's settings
        lmu_game_choose(owner, option);
        return;
    }
    if (owner >= kModSetting0 && owner <= kModSettingLast) {  // a mod's choice (its pop-up): as its segment would
        mods_press(owner, option);
        return;
    }
    if (owner == kProfileMenu) {  // actions, not settings: each saves as it would from its own button
        profile_menu_action(option);
        return;
    }
    if (owner == kCardMenu) {
        if (option >= 0 && option < static_cast<int>(app.popup.actions.size()))
            reset_card(app.popup.actions[static_cast<size_t>(option)]);
        return;
    }
    if (owner == kTabMenu) {  // the tabs' select: a tab
        if (option >= 0 && option < static_cast<int>(app.popup.actions.size()))
            show_tab(static_cast<Tab>(app.popup.actions[static_cast<size_t>(option)]));
        return;
    }
    if (owner == kColorGame) {  // a game's colour, as its swatches and Custom… did
        choose_color_menu(option);
        return;
    }
    if (owner == kDiagKind) {  // not a setting
        app.reportKind = option;
        return;
    }
    if (owner == kLanguage) {  // the launcher's, in no profile
        choose_language(option);
        return;
    }
    if (owner == kOverviewProfile) {  // a preset used, or the profile menu
        choose_overview_profile(option);
        return;
    }
    if (owner == kShapePointPick) {  // which point the sliders move, not a setting
        app.shapePoint = std::clamp(option - 1, kFocusWholeShape, std::clamp(app.s.shape.count, 1, kFocusPointsMax) - 1);
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return;
    }
    if (owner == kPreviewEye) {  // a view, not a setting
        app.previewEye = std::clamp(option, 0, 2);
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return;
    }
    if (owner == kMode)
        app.s.eyeTracking = option == 0;
    else if (owner == kCheekyFocusPreset)
        app.s.cheeky.focusPreset = kCheekyPresets[option].value;
    else if (owner == kCheekyOuterPreset)
        app.s.cheeky.outerPreset = kCheekyPresets[option + 1].value;  // the list without the game default
    else if (owner == kDlssFocusMode)
        app.s.dlss.focusScale = kDlssFocusModes[std::clamp(option, 0, static_cast<int>(std::size(kDlssFocusModes)) - 1)].value;
    else if (owner == kDlssFocusPreset)
        app.s.dlss.focusPreset = kDlssFocusPresets[std::clamp(option, 0, static_cast<int>(std::size(kDlssFocusPresets)) - 1)].value;
    else if (owner == kDlssEyePreset)
        app.s.dlss.eyePreset = kDlssEyePresets[std::clamp(option, 0, static_cast<int>(std::size(kDlssEyePresets)) - 1)].value;
    else if (owner == kDlssCarMotion)
        app.s.dlss.carMotion =
            kDlssCarMotionSources[std::clamp(option, 0, static_cast<int>(std::size(kDlssCarMotionSources)) - 1)].value;
    else if (owner == kDlssGlow && fsr_chosen())  // the FSR card: Off and Bright lights
        app.s.dlss.lightGlow = kFsrLightGlow[std::clamp(option, 0, static_cast<int>(std::size(kFsrLightGlow)) - 1)].value;
    else if (owner == kDlssUpscaler)
        app.s.dlss.upscaler = kUpscalers[std::clamp(option, 0, static_cast<int>(std::size(kUpscalers)) - 1)].value;
    else if (owner == kDlssFsrVersion)
        app.s.dlss.fsrVersion = kFsrVersions[std::clamp(option, 0, static_cast<int>(std::size(kFsrVersions)) - 1)].value;
    else if (owner == kDlssGlow)
        app.s.dlss.lightGlow = kDlssLightGlow[std::clamp(option, 0, static_cast<int>(std::size(kDlssLightGlow)) - 1)].value;
    else if (owner == kDlssSharpening)
        app.s.dlss.textureSharpening =
            kDlssTextureSharpening[std::clamp(option, 0, static_cast<int>(std::size(kDlssTextureSharpening)) - 1)].value;
    else if (owner == kNrStyle)
        app.s.nr.style = kNrStyles[std::clamp(option, 0, static_cast<int>(std::size(kNrStyles)) - 1)].value;
    else if (owner == kNrPreset)
        app.s.nr.preset = kNrPresets[std::clamp(option, 0, static_cast<int>(std::size(kNrPresets)) - 1)].value;
    else if (owner == kNrOrder)
        app.s.nr.beforeDlss = option == 1;
    else if (owner == kCheekyNrPreset)
        app.s.cheeky.nrPreset = option;
    else if (owner == kCheekyNrPasses)
        app.s.cheeky.nrPasses = option + 1;
    else if (owner == kFgMultiplier)
        app.s.cheeky.fgMultiplier = option + 2;
    else if (owner == kFgScale)
        app.s.cheeky.fgScale = (option + 1) * 25;
    else if (owner == kFgPeriphery)
        app.s.cheeky.fgPeriphery = (option + 1) * 25;
    else if (owner == kFgRelease)
        app.s.cheeky.fgRelease = kCheekyFgReleasePoints[std::clamp(option, 0, 2)];
    else if (owner == kVisor)
        app.s.helmet.visor = static_cast<VisorPosition>(std::clamp(option, 0, 2));
    else if (owner == kHelmetDetail)
        app.s.helmet.detail = option == 1;
    else if (owner == kEyeOff)
        app.s.eyeOff = std::clamp(option, 0, 2);
    else if (owner == kCorridorPreset) {  // the other preset, set at once while Road focus is on (road_focus_shape.h)
        const int was = app.s.corridorPreset;
        app.s.corridorPreset = kFocusCorridorPreset.clamp(option);
        const RuntimeInfo& rt = app.runtime;
        const bool region = rt.quadViewsUsed && rt.quadFocusWidth > 1 && rt.quadFocusHeight > 1;
        if (app.s.corridor && app.s.corridorPreset != was)
            road_focus_apply(app.s.corridorPreset, app.s.shape, app.s.width, app.s.height, app.s.offset,
                             region ? rt.quadFocusWidth - 1 : 0, region ? rt.quadFocusHeight - 1 : 0);
    }
    else if (owner == kNightQuality)
        car_lighting_preset(app.s.carLight, std::clamp(option, 0, kCarLightPresets - 1));
    else if (owner == kShape)
        app.s.shape.custom = option == 1;
    else if (owner == kLayerProfile) {
        app.layerProfile = std::clamp(option, 0, 1);
        app.layerRow = 0;
        app.layerMessage.clear();
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return;
    }
    changed();
}

}  // namespace

void choose_option(Ctl owner, int option) { choose(owner, option); }

// A game tab: [launcher] game, then everything that follows the game (its checks, its features, its palette).
void select_game(int option) {
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    if (option < 0 || static_cast<std::size_t>(option) >= count || all[option] == &games::launcher_game())
        return;
    if (app.iniFound) {
        // Each game keeps its own settings: this one's go to its copy, the other's come back into the ini.
        switch_game_settings(app.ini, games::wide_id(games::launcher_game()), games::wide_id(*all[option]));
        WritePrivateProfileStringW(L"launcher", L"game", games::wide_id(*all[option]).c_str(), app.ini.c_str());
        choose_launcher_game();
        app.s = load_settings(app.ini);
        app.iniText = ini_text();
        app.undoRestore.reset();  // it held the other game's settings
        settings_reloaded();      // and so would Undo
        refresh_profiles();  // the profile in use is the game's
    } else {
        games::set_launcher_game(*all[option]);  // for this window only: there is no ini to keep it in
    }
    if (!pane_shown(static_cast<int>(app.pane)))  // a page this game hasn't (DLSS): its tab's first
        show_tab(tab_of(app.pane));
    apply_theme();
    refresh_checks();
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

int game_index() {
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    for (std::size_t i = 0; i < count; ++i)
        if (all[i] == &games::launcher_game())
            return static_cast<int>(i);
    return 0;
}

void close_popup(bool accept) {
    const Popup p = app.popup;  // choose may open a sheet, or another menu
    app.popup.open = false;
    if (accept && p.hover >= 0 && (p.kinds.empty() || p.kinds[static_cast<size_t>(p.hover)] == PopupRow::Item))
        choose(p.owner, p.hover);
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// The item at (x, y); -1 for none, a separator or a note.
int popup_item_at(float x, float y) {
    const Popup& p = app.popup;
    const Rect menu = popup_menu_rect();
    float top = menu.y + 6;
    for (size_t i = 0; i < p.items.size(); ++i) {
        const float h = popup_row_height(i);
        if (Rect{menu.x + 6, top, menu.w - 12, h}.contains(x, y))
            return p.kinds.empty() || p.kinds[i] == PopupRow::Item ? static_cast<int>(i) : -1;
        top += h;
    }
    return -1;
}

// Picks Cheeky's runtime DLL (from Cheeky's Standalone ZIP) and saves its path to [cheeky] runtime.
void choose_cheeky_runtime() {
    wchar_t path[MAX_PATH] = {};
    const std::wstring current = cheeky_runtime_path(app.ini, layer_folder());
    wcsncpy_s(path, current.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = app.hwnd;
    // name\0pattern\0 pairs: the names in the player's language, the patterns as they are.
    std::wstring filter = trf(L"Cheeky runtime ({file})", {{L"file", L"CheekyFoveatedDLSSRuntime.dll"}});
    filter += std::wstring(L"\0CheekyFoveatedDLSSRuntime.dll\0", 31) + tr(L"DLL files") + std::wstring(L"\0*.dll\0", 7);
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = path;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = tr(L"Choose Cheeky Foveated DLSS's runtime");
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn) && app.iniFound) {
        save_cheeky_runtime(app.ini, path);
        app.iniText = ini_text();
    }
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// Sim-QVFR's own DLSS: another nvngx_dlss.dll than the one Sim-QVFR includes (a newer one from a game); its folder is
// saved as [dlss] folder (every game's), read by the game at its next launch. Choosing the included one saves none.
void choose_dlss_dll() {
    wchar_t path[MAX_PATH] = {};
    const std::wstring current = dlss_dll_path(app.s.dlss.folder, layer_folder());
    wcsncpy_s(path, current.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = app.hwnd;
    ofn.lpstrFilter = L"NVIDIA DLSS (nvngx_dlss.dll)\0nvngx_dlss.dll\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = tr(L"Choose NVIDIA’s nvngx_dlss.dll (DLSS 310 or newer)");
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        std::wstring folder = path;
        const size_t slash = folder.find_last_of(L"\\/");
        folder = slash == std::wstring::npos ? L"" : folder.substr(0, slash);
        std::error_code ec;
        if (!folder.empty() && std::filesystem::equivalent(folder, layer_folder(), ec))
            folder.clear();
        app.s.dlss.folder = folder;
        changed();
    }
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// DLSS-NR: the player's own nvngx_dlssnr.dll (a game that ships DLSS-NR has one; Sim-QVFR includes none). Its folder is
// saved as [dlss_nr] folder (every game's), read by the game at its next launch.
void choose_nr_dll() {
    wchar_t path[MAX_PATH] = {};
    if (!app.s.nr.folder.empty())
        wcsncpy_s(path, (app.s.nr.folder + L"\\nvngx_dlssnr.dll").c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = app.hwnd;
    ofn.lpstrFilter = L"NVIDIA DLSS-NR (nvngx_dlssnr.dll)\0nvngx_dlssnr.dll\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = tr(L"Choose NVIDIA’s nvngx_dlssnr.dll (from a game that ships DLSS-NR)");
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        std::wstring folder = path;
        const size_t slash = folder.find_last_of(L"\\/");
        app.s.nr.folder = slash == std::wstring::npos ? L"" : folder.substr(0, slash);
        changed();
    }
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// Use included: back to the nvngx_dlss.dll Sim-QVFR includes.
void use_included_dlss() {
    app.s.dlss.folder.clear();
    changed();
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

// Launch checks' Choose folder… (a game Steam doesn't list): the game's folder, saved as [launcher] game_dir_<id>.
void choose_game_folder() {
    const games::GameInfo& game = games::launcher_game();
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
        return;
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    const std::wstring title = trf(L"Choose {game}’s folder", {{L"game", game_name()}});
    dialog->SetTitle(title.c_str());
    std::wstring picked;
    if (SUCCEEDED(dialog->Show(app.hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                picked = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
    if (picked.empty())
        return;
    const std::wstring folder = game_folder_from(picked, game);
    if (folder.empty()) {
        notify(trf(L"That folder doesn’t hold {game}", {{L"game", game_name()}}),
               trf(L"{folder} has no {exe}. Choose the folder Steam’s Browse local files opens for {game}.",
                   {{L"folder", picked}, {L"exe", game.exeName}, {L"game", game_name()}}));
        return;
    }
    if (!app.iniFound || !WritePrivateProfileStringW(L"launcher", (L"game_dir_" + games::wide_id(game)).c_str(), folder.c_str(),
                                                     app.ini.c_str())) {
        notify(tr(L"The folder couldn’t be saved"), tr(L"sim-qvfr.ini wasn’t found next to the launcher."));
        return;
    }
    app.iniText = ini_text();
    refresh_installed();  // found now
    if (app.status == Status::Error)
        app.status = Status::Idle;  // "not found: choose its folder" is answered
}

// The settings just read from disk are what is saved: nothing of them is the last change (a game switched, the headset menu,
// a launch).
void settings_reloaded() {
    app.lastSaved = app.s;
    app.undoChange.reset();
    app.undoText.clear();
    app.undoUntil = 0;
}

// The last change undone: the settings before it, saved and sent as any change; the bar says what was undone.
void undo_change() {
    if (!app.undoChange)
        return;
    app.undoing = true;
    app.s = *app.undoChange;
    apply_theme();  // a game's colour may be what comes back
    changed();
}

// Restore Defaults' Undo: the settings from before it.
void undo_restore() {
    if (!app.undoRestore)
        return;
    app.s = *app.undoRestore;
    changed();  // also ends the Undo
}

}  // namespace simqvfr::launcher::ui::win
