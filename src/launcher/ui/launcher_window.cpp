// The launcher window, built natively from the QVFR launcher kit (docs/qvfr-launcher-kit): a tab per game
// across the top, a sidebar of panes in groups, cards of the kit's controls, a live preview, and an action bar
// with the status, Restore Defaults and Launch. This file has the window procedure and run_window; the state
// is in window_state.h, the panes in pane_*.cpp, the window around them in chrome.cpp, input in pointer.cpp
// and input.cpp. Settings save as they change (settings.h); Launch runs launch_game (main.cpp).
//
// Immediate mode: each paint lays out and draws the current pane and records hit rectangles; input
// acts on the last frame's rectangles and the settings, then repaints.
#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>

#include "../launcher.h"
#include "../settings.h"
#include "../settings_upgrade.h"
#include "../session_history.h"
#include "../install.h"
#include "../../games/game.h"
#include "launcher_version.h"
#include "window_state.h"
#include "card.h"

namespace simqvfr::launcher::ui::win {

namespace {

// The pointer's shape at (x, y): a hand over what a click acts on, left-right arrows over a slider and while one is
// dragged, an I-beam over a drawn text field, the arrow elsewhere (text, tips, what a sheet or the search covers).
HCURSOR pointer_cursor(float x, float y) {
    static const HCURSOR arrow = LoadCursorW(nullptr, IDC_ARROW), hand = LoadCursorW(nullptr, IDC_HAND),
                         sizeWe = LoadCursorW(nullptr, IDC_SIZEWE), ibeam = LoadCursorW(nullptr, IDC_IBEAM);
    if (app.dragging != kNone)
        return slider_value(app.dragging) ? sizeWe : hand;
    if (app.scrollDrag >= 0)
        return arrow;
    if (app.pressed != kNone)
        return hand;
    if (app.popup.open)
        return popup_item_at(x, y) >= 0 ? hand : arrow;
    const Hit* h = hit_at(x, y);
    if (!h || h->id == kNone || h->id == kHelpIcon || h->id == kScrollbar)
        return arrow;
    if (app.sheet.open)  // only its buttons and its field take the pointer
        return h->id == kSheetButton ? hand : h->id == kSheetField ? ibeam : arrow;
    if (app.searchOpen)  // only a result does
        return h->id == kSearchResult ? hand : arrow;
    if (h->id == kSearchField)
        return arrow;
    if (h->id == kDiagDescription)
        return ibeam;
    return slider_value(h->id) ? sizeWe : hand;
}

// The pointer's shape where it is now, if it is over the window's own client area (not a child's field, not another
// window): after a paint, the shape follows what moved under a still pointer (a scroll, a pane opened).
void refresh_cursor(HWND hwnd) {
    POINT screen{};
    if (app.mouseX < 0 || GetCapture() || !GetCursorPos(&screen) || WindowFromPoint(screen) != hwnd)
        return;
    POINT p = screen;
    ScreenToClient(hwnd, &p);
    RECT client{};
    GetClientRect(hwnd, &client);
    if (!PtInRect(&client, p))
        return;
    const float scale = app.canvas.dpi_scale();
    SetCursor(pointer_cursor(static_cast<float>(p.x) / scale, static_cast<float>(p.y) / scale));
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (app.hwnd == hwnd && tray_message(message, wParam, lParam))  // the tray icon's (tray.cpp), and Explorer's restart
        return 0;
    switch (message) {
    case WM_CREATE:
        app.hwnd = hwnd;
        apply_theme();
        if (!app.canvas.initialize(hwnd))
            return -1;
        tray_add();  // the icon in the system tray while the launcher runs (tray.cpp)
        app.iniText = ini_text();
        SetTimer(hwnd, kFollowTimer, 500, nullptr);
        create_report_edit();
        create_sheet_edit();
        create_search_edit();
        DragAcceptFiles(hwnd, TRUE);  // a mod's zip dropped on the window adds it (Settings > Mods)
        refresh_installed();
        if (!game_shown(games::launcher_game())) {  // e.g. ACE, the first default, where only another game is installed
            std::size_t count = 0;
            const games::GameInfo* const* all = games::all_games(count);
            for (std::size_t i = 0; i < count; ++i)
                if (game_shown(*all[i])) {
                    select_game(static_cast<int>(i));
                    break;
                }
        }
        refresh_checks();
        if (app.iniFound)
            refresh_profiles();
        // The window opens on Overview (docs/ui/OVERHAUL_PLAN.md §6.4); the top bar's status names what the launch checks
        // found (often a new day: a game update, Steam closed) and opens them. A tuning session keeps its page.
        show_tab(Tab::Overview);
        if (fsr_pc())  // which AMD FSR this PC gets, for the FSR card
            start_fsr_probe();
        start_game_picker_if_needed();  // a nightly's first start: which games (game_picker_ui.cpp)
        start_startup_update_checks();  // always, silently; [launcher] update_check only adds the window
        // What came along from an older Sim-QVFR, once (over the game picker), or on an installed copy's first start the
        // way to bring it (Import from Sim-QVFR 1.2); then the first start's update question.
        if (!show_settings_upgrade_note([] {
                if (app.iniFound && !app.s.updateCheck && !app.s.updateAsked && !app.pickerOpen)
                    ask_update_check();
            })) {
            if (app.iniFound && !app.s.updateCheck && !app.s.updateAsked && !app.pickerOpen)
                ask_update_check();  // the first start, once (after the game picker, when it shows: close_game_picker)
        }
        return 0;
    case kUpdateMessage:
        update_done(reinterpret_cast<UpdateResult*>(lParam));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case kInstallProgressMessage: {
        const std::unique_ptr<InstallProgress> p(reinterpret_cast<InstallProgress*>(lParam));
        app.installProgress = *p;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case kInstallDoneMessage:
        install_done(reinterpret_cast<InstallResult*>(lParam));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_DROPFILES: {
        const HDROP drop = reinterpret_cast<HDROP>(wParam);
        wchar_t path[MAX_PATH] = {};
        const bool one = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0) >= 1 && DragQueryFileW(drop, 0, path, MAX_PATH) > 0;
        DragFinish(drop);
        if (one)
            start_mod_add(path);
        return 0;
    }
    case kModWorkMessage:
        mods_work_done(reinterpret_cast<ModWork*>(lParam));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case kGamesWorkMessage:
        games_work_done(reinterpret_cast<GamesWork*>(lParam));
        return 0;
    case kStableFoundMessage:
        go_previous_found(reinterpret_cast<UpdateResult*>(lParam));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case kRestoreDoneMessage:
        restore_done(reinterpret_cast<InstallResult*>(lParam));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case kFsrProbedMessage: {
        const std::unique_ptr<fsr::Offer> offer(reinterpret_cast<fsr::Offer*>(lParam));
        app.fsrOffer = *offer;
        app.fsrOffer.checked = app.fsrOffer.checked || !app.fsrOffer.why.empty();  // asked: not again
        app.fsrProbing = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case kHashedMessage: {
        const std::unique_ptr<std::string> sha(reinterpret_cast<std::string*>(lParam));
        app.exeSha = *sha;
        app.hashing = false;
        refresh_checks();  // also hashes again if the exe changed meanwhile
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_COMMAND:  // Find a setting's field changed: its matches follow
        if (reinterpret_cast<HWND>(lParam) == app.searchEdit && app.searchEdit && HIWORD(wParam) == EN_CHANGE) {
            search_changed();
            return 0;
        }
        break;
    case WM_CTLCOLOREDIT:  // the description box in the theme's field colours
        if (reinterpret_cast<HWND>(lParam) == app.reportEdit || reinterpret_cast<HWND>(lParam) == app.sheetEdit ||
            reinterpret_cast<HWND>(lParam) == app.searchEdit) {
            if (!app.reportBrush || app.reportBrushRgb != app.c->field_bg) {
                if (app.reportBrush)
                    DeleteObject(app.reportBrush);
                app.reportBrush = CreateSolidBrush(colorref(app.c->field_bg));
                app.reportBrushRgb = app.c->field_bg;
            }
            const HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, colorref(app.c->label));
            SetBkColor(dc, colorref(app.c->field_bg));
            return reinterpret_cast<LRESULT>(app.reportBrush);
        }
        break;
    case WM_TIMER:
        if (wParam == kCaptureTimer)
            capture_poll();
        if (wParam == kRevealTimer) {  // a disclosure sliding open
            if (!revealing())
                KillTimer(hwnd, kRevealTimer);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (wParam == kUndoTimer) {  // the undo bar goes (Ctrl+Z and the profile menu still undo)
            KillTimer(hwnd, kUndoTimer);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == kHighlightTimer) {  // Find a setting's highlight ends
            KillTimer(hwnd, kHighlightTimer);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (wParam == kFollowTimer) {
            follow_ini();
            startup_updates_poll();  // the start-up checks' window, once they're done (update_install.cpp)
            mods_status_poll();  // the Mod settings card's live status lines
            if (app.watch.poll()) {  // the launched game's status changed: the checks follow it (running, starting)
                refresh_checks();
                // Hidden to the tray when it started (tray_on_game_start): a crash shows the window again, behind,
                // with what happened; a clean exit leaves it in the tray.
                if (app.hiddenForGame && app.watch.outcome().state == LaunchState::Crashed)
                    restore_from_tray(false);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            record_launch();  // once it settled: the safe-mode streak and whose a crash was
            // Launch checks: Steam, ACE, the layers and the game folder change outside the launcher.
            static int ticks = 0;
            if (++ticks % 4 == 0) {
                refresh_checks();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            // A running session: the layer rewrites runtime.ini every ~10 s. Diagnostics and Report an issue follow it,
            // and the session history keeps its numbers whichever pane shows.
            static FILETIME seen{};
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (GetFileAttributesExW(runtime_info_path().c_str(), GetFileExInfoStandard, &a) &&
                CompareFileTime(&a.ftLastWriteTime, &seen) != 0) {
                seen = a.ftLastWriteTime;
                reload_runtime();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        paint();
        EndPaint(hwnd, &ps);
        refresh_cursor(hwnd);  // this frame's hit rectangles under a pointer that may not have moved
        return 0;
    }
    case WM_SETCURSOR:  // the client area's own; a child's field and the frame's borders keep theirs
        if (reinterpret_cast<HWND>(wParam) == hwnd && LOWORD(lParam) == HTCLIENT) {
            POINT p{};
            GetCursorPos(&p);
            ScreenToClient(hwnd, &p);
            const float scale = app.canvas.dpi_scale();
            SetCursor(pointer_cursor(static_cast<float>(p.x) / scale, static_cast<float>(p.y) / scale));
            return TRUE;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        // Minimized with Close to tray on ([launcher] close_to_tray): to the tray instead (the taskbar button goes).
        if (wParam == SIZE_MINIMIZED && app.s.closeToTray && hide_to_tray())
            return 0;
        app.canvas.resize();
        app.scroll = std::min(app.scroll, app.scrollMax);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_DPICHANGED: {
        app.canvas.set_dpi(HIWORD(wParam));
        const RECT* r = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        const UINT dpi = GetDpiForWindow(hwnd);
        RECT r{0, 0, MulDiv(static_cast<int>(kMinWidth), dpi, 96), MulDiv(static_cast<int>(kMinHeight - kTitlebar), dpi, 96)};
        AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
        reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize = {r.right - r.left, r.bottom - r.top};
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lParam && wcscmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
            apply_theme();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wParam) != WA_INACTIVE) {  // a session may have reported the headset meanwhile
            reload_runtime();
            refresh_installed();  // a game installed or removed meanwhile
            if (app.pane == Pane::Game)  // a layer may have been installed or switched meanwhile
                refresh_layers();
            if (app.pane == Pane::LmuGame)  // LMU writes its settings when it closes
                lmu_game_refresh();
            refresh_checks();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;
    case WM_RBUTTONDOWN: {  // a custom shape's point removed (right click on it in the preview)
        app.keyboard = false;  // pointer use: no focus rings (:focus-visible)
        if (app.popup.open || app.sheet.open || app.dragging != kNone)
            return 0;
        const Hit* h = hit_at(dip(lParam, false), dip(lParam, true));
        if (h && h->id == kShapeCanvas)
            shape_remove(h->option);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        const float x = dip(lParam, false), y = dip(lParam, true);
        app.keyboard = false;
        if (GetFocus() != hwnd)  // a click outside the description box leaves it
            SetFocus(hwnd);
        if (app.popup.open) {
            app.popup.hover = popup_item_at(x, y);
            close_popup(app.popup.hover >= 0);
            return 0;
        }
        const Hit* h = hit_at(x, y);
        if (app.searchOpen && !app.sheet.open) {  // a result, the field, or anywhere else: closed
            if (h && (h->id == kSearchResult || h->id == kSearchField))
                activate(h->id, h->option);
            else
                close_search();
            return 0;
        }
        if (app.sheet.open) {  // only its buttons (pressed until the button is let go) and its field
            if (h && h->id == kSheetButton) {
                app.pressed = kSheetButton;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (h && h->id == kSheetField) {
                SetFocus(app.sheetEdit);
            }
            return 0;
        }
        // A click outside a mod's Details closes it (the panel stays); outside a panel closes the panel. Never the game
        // picker (an answer is asked for), nor while an install runs.
        if (!app.pickerOpen && !app.installing && !app.gamesInstalling) {
            if (app.panel != PanelKind::None && app.modDetail >= 0 && !app.modDetailCard.contains(x, y)) {
                close_mod_details();
                return 0;
            }
            // (not Report an issue: what's typed there would go)
            if (app.panel != PanelKind::None && app.panel != PanelKind::Report && app.modDetail < 0 &&
                !app.panelCard.contains(x, y)) {
                close_panel();
                return 0;
            }
        }
        if (!h || h->id == kNone)  // nothing there, or something with a tip only
            return 0;
        if (h->id == kScrollbar) {  // its thumb held (dragged until let go), or its track: a page toward the pointer
            const ScrollTarget target = static_cast<ScrollTarget>(std::clamp(h->option, 0, kScrollTargets - 1));
            const auto& bar = app.scrollBars[target];
            float max = 0;
            float* scroll = scroll_of(target, max);
            if (y >= bar.thumbY && y <= bar.thumbY + bar.thumbH) {
                app.scrollDrag = target;
                app.scrollGrab = y - bar.thumbY;
                SetCapture(hwnd);
            } else {
                *scroll = std::clamp(*scroll + (y < bar.thumbY ? -1.0f : 1.0f) * bar.view.h * 0.9f, 0.0f, max);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        app.focus = h->id;  // as Windows does: Return now presses it, if it's a button
        app.focusOption = h->option;
        if (slider_value(h->id)) {
            app.dragging = h->id;
            app.dragTrack = h->r;
            app.dragRange = slider_range(h->id);
            SetCapture(hwnd);
            set_slider_from_x(x);
        } else if (h->id == kColorWheel) {
            app.dragging = kColorWheel;
            SetCapture(hwnd);
            set_color_from(x, y);
        } else if (h->id == kShapeCanvas) {  // a custom shape's point picked, or one added where the area was pressed
            app.dragging = kShapeCanvas;
            SetCapture(hwnd);
            shape_press(h->option, x, y);
            if (app.dragging == kNone)
                ReleaseCapture();
        } else if (h->id == kMenuPanel || h->id == kOsdPanel || h->id == kClockPanel) {
            app.dragging = h->id;
            const float k = app.placeFrame.w / kRefFovX;
            const auto [yawOf, pitchOf] = placement_of(h->id);
            // Held on the panel: that point stays under the pointer; on empty space, the centre jumps there.
            app.grabYaw = h->option == 1 ? *yawOf - ((x - app.placeFrame.x) / k - kRefFovX / 2) : 0;
            app.grabPitch = h->option == 1 ? *pitchOf - (kRefFovY / 2 - (y - app.placeFrame.y) / k) : 0;
            SetCapture(hwnd);
            set_panel_from(x, y);
        } else if (h->id == kDiagZip) {
            drag_report_zip(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        } else if (h->id == kRestore || h->id == kLaunch || h->id == kSupport || h->id == kDiscord || h->id == kLayerApply ||
                   h->id == kLayerRevert || h->id == kLayerReset || h->id == kReportOpen || h->id == kColorCustom) {
            app.pressed = h->id;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            activate(h->id, h->option);
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        const float x = dip(lParam, false), y = dip(lParam, true);
        app.mouseX = x;
        app.mouseY = y;
        if (GetCapture() == hwnd)  // captured (a drag, a held button): no WM_SETCURSOR comes, so the shape is set here
            SetCursor(pointer_cursor(x, y));
        if (app.scrollDrag >= 0) {  // a scrollbar's thumb: where the pointer holds it, the content follows
            const auto& bar = app.scrollBars[app.scrollDrag];
            float max = 0;
            float* scroll = scroll_of(static_cast<ScrollTarget>(app.scrollDrag), max);
            if (bar.travel > 0)
                *scroll = std::clamp((y - app.scrollGrab - bar.top) / bar.travel, 0.0f, 1.0f) * max;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (app.dragging == kMenuPanel || app.dragging == kOsdPanel || app.dragging == kClockPanel)
            set_panel_from(x, y);
        else if (app.dragging == kColorWheel)
            set_color_from(x, y);
        else if (app.dragging == kShapeCanvas)
            set_shape_point_from(x, y);
        else if (app.dragging != kNone)
            set_slider_from_x(x);
        else if (app.popup.open) {
            const int hover = popup_item_at(x, y);
            if (hover != app.popup.hover) {
                app.popup.hover = hover;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else {
            const Hit* h = hit_at(x, y);
            const int tip = !h ? -1 : h->id == kHelpIcon ? h->option : !h->tip.empty() ? kTipText : -1;
            const Ctl hover = h ? h->id : kNone;
            const int hoverOption = h ? h->option : -1;
            const bool newText = tip == kTipText && h->tip != app.tipText;
            if (tip == kTipText) {  // a hit's own tip: its text, under it
                app.tipText = h->tip;
                app.tipAnchor = h->r;
            }
            if (tip != app.tip || newText || hover != app.hover || hoverOption != app.hoverOption) {  // hover states follow
                app.tip = tip;
                app.hover = hover;
                app.hoverOption = hoverOption;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (hover != kNone) {  // a WM_MOUSELEAVE when the pointer leaves the window, to clear them
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&track);
            }
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        app.mouseX = app.mouseY = -1;
        if (app.tip >= 0 || app.hover != kNone) {
            app.tip = -1;
            app.hover = kNone;
            app.hoverOption = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_CAPTURECHANGED:  // a drag that lost the mouse (no button-up): end it, or follow_ini stays off
        if (app.scrollDrag >= 0) {
            app.scrollDrag = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (app.dragging != kNone) {
            app.dragging = kNone;
            changed();
        }
        return 0;
    case WM_LBUTTONUP: {
        if (app.scrollDrag >= 0) {  // a scrollbar let go: nothing to save
            app.scrollDrag = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        ReleaseCapture();
        if (app.dragging != kNone) {
            app.dragging = kNone;
            changed();  // save once the knob is let go
        }
        if (app.pressed != kNone) {
            const Ctl pressed = app.pressed;
            app.pressed = kNone;
            const Hit* h = hit_at(dip(lParam, false), dip(lParam, true));
            if (h && h->id == pressed)
                activate(pressed, h->option);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (app.sheet.open) {
            if (app.sheet.scrollMax > 0) {
                app.sheet.scroll = std::clamp(app.sheet.scroll - GET_WHEEL_DELTA_WPARAM(wParam) / 120.0f * 40, 0.0f,
                                              app.sheet.scrollMax);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        app.tip = -1;  // its ⓘ moves away
        if (app.pickerOpen) {  // the game picker over everything scrolls its list
            if (app.pickerScrollMax > 0) {
                app.pickerScroll = std::clamp(app.pickerScroll - GET_WHEEL_DELTA_WPARAM(wParam) / 120.0f * 40, 0.0f,
                                              app.pickerScrollMax);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (app.panel != PanelKind::None && app.modDetail >= 0) {  // a mod's Details over the panel scrolls
            if (app.modDetailScrollMax > 0) {
                app.modDetailScroll = std::clamp(app.modDetailScroll - GET_WHEEL_DELTA_WPARAM(wParam) / 120.0f * 40, 0.0f,
                                                 app.modDetailScrollMax);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (app.panel != PanelKind::None) {  // an open panel's content scrolls, not the page under it
            if (app.panelScrollMax > 0) {
                app.panelScroll = std::clamp(app.panelScroll - GET_WHEEL_DELTA_WPARAM(wParam) / 120.0f * 40, 0.0f,
                                             app.panelScrollMax);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (app.scrollMax > 0) {
            app.scroll = std::clamp(app.scroll - GET_WHEEL_DELTA_WPARAM(wParam) / 120.0f * 40, 0.0f, app.scrollMax);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:  // Alt held: the Hotkeys pane catches Alt combinations
        if (capture_key(wParam))
            return 0;
        if (message == WM_SYSKEYDOWN)
            break;
        on_key(wParam);
        return 0;
    case WM_SYSCHAR:
    case WM_SYSKEYUP:
        if (app.captureAction >= 0)
            return 0;  // no beep, and no system menu when Alt is let go, while catching a key
        break;
    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS;
    case WM_GETOBJECT: {  // a screen reader asks for the window's elements
        LRESULT result = 0;
        if (accessibility_object(hwnd, wParam, lParam, result))
            return result;
        break;
    }
    case kAccessActivateMessage:  // a screen reader pressed, toggled or chose a control
        activate(static_cast<Ctl>(wParam), static_cast<int>(lParam));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case kAccessValueMessage:  // a screen reader set a slider
        set_slider(static_cast<Ctl>(wParam), static_cast<int>(lParam));
        return 0;
    case kAccessMenuMessage:  // a screen reader chose an item of the open pop-up menu
        if (app.popup.open && static_cast<size_t>(wParam) < app.popup.items.size()) {
            app.popup.hover = static_cast<int>(wParam);
            close_popup(true);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_CLOSE:  // the X, Alt+F4, the title bar's menu: to the tray with Close to tray on; Quit (tray.cpp) closes
        if (app.s.closeToTray && !app.quitting && hide_to_tray())
            return 0;
        break;  // DefWindowProc: DestroyWindow, as before
    case WM_ENDSESSION:  // Windows signing out or shutting down: no icon left behind
        if (wParam)
            tray_remove();
        return 0;
    case WM_DESTROY:
        tray_remove();  // no ghost icon in the tray
        accessibility_close();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

}  // namespace

}  // namespace simqvfr::launcher::ui::win

namespace simqvfr::launcher {

int run_window(HINSTANCE instance, int show) {
    using namespace ui::win;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (show_hidden_launcher())  // one already running hidden in the tray (tray.cpp) shows instead; nothing else here
        return 0;
    OleInitialize(nullptr);  // dragging the report's zip out (SHDoDragDrop)
    app.ini = settings_path();
    app.iniFound = GetFileAttributesW(app.ini.c_str()) != INVALID_FILE_ATTRIBUTES;
    app.themeChoice = read_theme_choice();  // before the window's first apply_theme
    read_language();  // before anything is drawn or measured
    clean_update_folder(std::filesystem::path(app.ini).parent_path().wstring());  // what an install left but its backup
    refresh_backup();                                                               // About's Go back
    {  // updated or gone back in an installed copy: Settings > Apps shows the version now in place
        const std::string built = SIM_QVFR_VERSION;
        const std::wstring folder = std::filesystem::path(app.ini).parent_path().wstring();
        if (packaged_install(folder))
            sync_apps_version(folder, std::wstring(built.begin(), built.end()));
    }
    if (app.iniFound) {
        // Settings from an older Sim-QVFR (settings_upgrade.h): backed up, each game's moved, Sim-QVFR's own changed
        // tuning brought up where never changed; what moved is shown once the window is up (show_settings_upgrade_note).
        upgrade_settings(app.ini);
        // Per-game settings: a game without its own copy yet (the first start after the update, or a new game)
        // starts from the settings in use, so updating changes nothing until a game's settings are changed.
        seed_game_settings(app.ini);
        // Assetto Corsa's DLSS and frame generation off once (never another game's); its lines go into the next
        // launch's launch.txt (take_new_switches_lines).
        reset_new_switches(app.ini);
        app.s = load_settings(app.ini);
        app.lastSaved = app.s;
        app.sessions = load_sessions(sessions_folder(app.ini));
    }
    reload_runtime();
    app.focus = kLaunch;  // Return launches

    WNDCLASSEXW cls{sizeof(cls)};
    cls.lpfnWndProc = window_proc;
    cls.hInstance = instance;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.lpszClassName = L"QvfrLauncher";
    // The app icon (launcher.rc): the large one for Alt+Tab and the taskbar, the small one for the title bar.
    cls.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    cls.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                                GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    RegisterClassExW(&cls);
    // The kit's 960 x 600 window includes its 38px title bar; the native caption replaces it.
    const UINT dpi = GetDpiForSystem();
    RECT r{0, 0, MulDiv(static_cast<int>(kDefaultWidth), dpi, 96), MulDiv(static_cast<int>(kDefaultHeight - kTitlebar), dpi, 96)};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    HWND hwnd = CreateWindowExW(0, cls.lpszClassName, L"Sim-QVFR Launcher", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                                r.right - r.left, r.bottom - r.top, nullptr, nullptr, instance, nullptr);
    if (!hwnd)
        return 1;
    ShowWindow(hwnd, show);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

}  // namespace simqvfr::launcher
