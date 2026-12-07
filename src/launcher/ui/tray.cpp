// The system tray: the launcher's icon there while it runs (tooltip "Sim-QVFR"). Closing or minimizing the window
// hides it there ([launcher] close_to_tray), and so does Launch once the game started ([launcher] tray_on_game_start).
// A click (or double click, or Enter on it) brings the window back; its right-click menu has Open Sim-QVFR, Run <game>
// for up to five of the games with a tab (an installed mod's), the most launched first ([launcher] launch_counts), and
// Quit.
// The first time the window hides, a notice says the launcher still runs there ([launcher] tray_hint_shown).
//
// The icon goes back when Explorer restarts (its "TaskbarCreated" message) and is taken out when the window closes, so
// no icon is left behind. A second launch while the window is hidden shows it (show_hidden_launcher), when both are the
// same launcher exe: one from another folder (another install, a test package) is left alone and this one starts.
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>

#include "../game_tabs.h"
#include "../settings.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

namespace {

constexpr UINT kTrayId = 1;
constexpr UINT kMenuOpen = 1, kMenuQuit = 2;
constexpr UINT kMenuRunFirst = 100;  // Run <game>: kMenuRunFirst + its index in games::all_games
constexpr size_t kMenuRunMost = 5;

// The full path of process `pid`'s exe, or empty when it can't be read.
std::wstring process_exe(DWORD pid) {
    std::wstring path;
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buffer[MAX_PATH * 2] = {};
        DWORD size = static_cast<DWORD>(std::size(buffer));
        if (QueryFullProcessImageNameW(p, 0, buffer, &size))
            path.assign(buffer, size);
        CloseHandle(p);
    }
    return path;
}

// start_launch got the game going (count_launch): Run from the tray leaves the window where it was then.
bool launchedNow = false;

std::wstring launch_counts() {
    wchar_t text[1024] = {};
    if (app.iniFound)
        GetPrivateProfileStringW(L"launcher", L"launch_counts", L"", text, 1024, app.ini.c_str());
    return text;
}

// Run <game>'s games: the ones with a tab (game_shown: an installed mod's), the most launched first, at most five, as
// their index in games::all_games.
std::vector<size_t> run_games() {
    size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    std::vector<std::wstring> ids;
    for (size_t i = 0; i < count; ++i)
        if (game_shown(*all[i]))
            ids.push_back(games::wide_id(*all[i]));
    std::vector<size_t> out;
    for (const std::wstring& id : most_launched(launch_counts(), ids, kMenuRunMost))
        for (size_t i = 0; i < count; ++i)
            if (games::wide_id(*all[i]) == id)
                out.push_back(i);
    return out;
}

// Run <game>: that game selected, then Launch as its button does. From the tray the window stays hidden when the game
// starts (and comes back if it crashes, as with tray_on_game_start); anything Launch needs to ask or say (its checks, a
// game already running, an error) shows the window.
void run_from_tray(size_t index) {
    size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    if (index >= count)
        return;
    const bool hidden = !IsWindowVisible(app.hwnd);
    if (all[index] != &games::launcher_game())
        select_game(static_cast<int>(index));
    launchedNow = false;
    launch();
    if (hidden && launchedNow)
        app.hiddenForGame = true;
    else if (hidden)
        restore_from_tray();
}

// Explorer's "the taskbar is back" (after it restarted), to every top-level window.
UINT taskbar_created() {
    static const UINT message = RegisterWindowMessageW(L"TaskbarCreated");
    return message;
}

// A second launch's "show yourself" to a launcher hidden in the tray.
UINT restore_request() {
    static const UINT message = RegisterWindowMessageW(L"SimQvfrLauncherRestore");
    return message;
}

NOTIFYICONDATAW tray_data() {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = app.hwnd;
    nid.uID = kTrayId;
    return nid;
}

// The app icon (launcher.rc, resource 1) at the tray's small-icon size for the window's DPI.
HICON tray_icon() {
    static HICON icon = nullptr;
    if (!icon) {
        const UINT dpi = app.hwnd ? GetDpiForWindow(app.hwnd) : 96;
        icon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                             GetSystemMetricsForDpi(SM_CXSMICON, dpi), GetSystemMetricsForDpi(SM_CYSMICON, dpi),
                                             LR_DEFAULTCOLOR));
    }
    return icon;
}

// The first time the window hides: a notice that the launcher still runs in the tray, once ([launcher] tray_hint_shown).
void show_tray_hint() {
    if (app.s.trayHintShown)
        return;
    app.s.trayHintShown = app.lastSaved.trayHintShown = true;
    if (app.iniFound) {  // written on its own: not a change of the settings (no Undo for it)
        WritePrivateProfileStringW(L"launcher", L"tray_hint_shown", L"1", app.ini.c_str());
        app.iniText = ini_text();  // follow_ini: not a change made outside the launcher
    }
    NOTIFYICONDATAW nid = tray_data();
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
    wcsncpy_s(nid.szInfoTitle, L"Sim-QVFR", _TRUNCATE);
    wcsncpy_s(nid.szInfo, tr(L"Sim-QVFR is still running in the system tray"), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// The icon's right-click menu at (x, y), screen pixels.
void tray_menu(int x, int y) {
    const HMENU menu = CreatePopupMenu();
    if (!menu)
        return;
    AppendMenuW(menu, MF_STRING, kMenuOpen, tr(L"Open Sim-QVFR"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    const std::vector<size_t> run = run_games();
    if (!run.empty()) {
        size_t count = 0;
        const games::GameInfo* const* all = games::all_games(count);
        // A game running already: Launch would only say so (Launch checks), so its entries are greyed out.
        const UINT state = game_running() ? MF_GRAYED : 0u;
        for (const size_t i : run) {
            const std::wstring label = trf(L"Run {game}", {{L"game", all[i]->shortName}});
            AppendMenuW(menu, MF_STRING | state, kMenuRunFirst + static_cast<UINT>(i), label.c_str());
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING, kMenuQuit, tr(L"Quit"));
    SetMenuDefaultItem(menu, kMenuOpen, FALSE);
    // The menu's owner in front, or a click elsewhere doesn't close it (Shell_NotifyIcon's documented pattern), and the
    // message after it lets the menu go away cleanly.
    SetForegroundWindow(app.hwnd);
    const UINT align = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    const UINT chosen = static_cast<UINT>(
        TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | align, x, y, app.hwnd, nullptr));
    PostMessageW(app.hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (chosen == kMenuOpen)
        restore_from_tray();
    else if (chosen == kMenuQuit)
        quit_launcher();
    else if (chosen >= kMenuRunFirst)
        run_from_tray(chosen - kMenuRunFirst);
}

}  // namespace

void tray_add() {
    if (!app.hwnd)
        return;
    // As administrator (UAC off, Run as administrator), Explorer's message and a second launch's come from a lower
    // integrity level: let them in.
    ChangeWindowMessageFilterEx(app.hwnd, taskbar_created(), MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(app.hwnd, restore_request(), MSGFLT_ALLOW, nullptr);
    NOTIFYICONDATAW nid = tray_data();
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    nid.uCallbackMessage = kTrayMessage;
    nid.hIcon = tray_icon();
    wcsncpy_s(nid.szTip, L"Sim-QVFR", _TRUNCATE);
    app.trayIcon = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (app.trayIcon) {
        nid.uVersion = NOTIFYICON_VERSION_4;  // the events below: NIN_SELECT, WM_CONTEXTMENU with the click's place
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
}

void tray_remove() {
    if (!app.trayIcon)
        return;
    NOTIFYICONDATAW nid = tray_data();
    Shell_NotifyIconW(NIM_DELETE, &nid);
    app.trayIcon = false;
}

bool tray_message(UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == taskbar_created() && taskbar_created() != 0) {  // Explorer restarted: our icon is gone, add it again
        app.trayIcon = false;
        tray_add();
        if (!app.trayIcon && !IsWindowVisible(app.hwnd))  // never left hidden with no way back
            restore_from_tray(false);
        return true;
    }
    if (message == restore_request() && restore_request() != 0) {  // a second launch
        restore_from_tray();
        return true;
    }
    if (message != kTrayMessage)
        return false;
    switch (LOWORD(lParam)) {  // NOTIFYICON_VERSION_4: the event; wParam the click's place, for the menu
    case NIN_SELECT:           // a click
    case NIN_KEYSELECT:        // Enter or Space on it
    case WM_LBUTTONDBLCLK:
    case NIN_BALLOONUSERCLICK:  // the notice clicked
        restore_from_tray();
        break;
    case WM_CONTEXTMENU:
        tray_menu(GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam));
        break;
    default: break;
    }
    return true;
}

bool hide_to_tray() {
    if (!app.trayIcon)
        return false;
    if (IsWindowVisible(app.hwnd))
        ShowWindow(app.hwnd, SW_HIDE);
    show_tray_hint();
    return true;
}

void restore_from_tray(bool activate) {
    app.hiddenForGame = false;
    if (!activate) {
        ShowWindow(app.hwnd, IsIconic(app.hwnd) ? SW_SHOWNOACTIVATE : SW_SHOWNA);
        FLASHWINFO flash{sizeof(flash), app.hwnd, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
        FlashWindowEx(&flash);
        return;
    }
    ShowWindow(app.hwnd, IsIconic(app.hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(app.hwnd);
}

void quit_launcher() {
    app.quitting = true;
    SendMessageW(app.hwnd, WM_CLOSE, 0, 0);  // the window's close, as the X button's was (DestroyWindow, WM_DESTROY)
}

void count_launch(const games::GameInfo& game) {
    launchedNow = true;
    if (!app.iniFound)
        return;
    // Written on its own: not a change of the settings (no Undo for it), as tray_hint_shown.
    const std::wstring counts = with_launch_counted(launch_counts(), games::wide_id(game));
    WritePrivateProfileStringW(L"launcher", L"launch_counts", counts.c_str(), app.ini.c_str());
    app.iniText = ini_text();  // follow_ini: not a change made outside the launcher
}

bool show_hidden_launcher() {
    for (HWND w = FindWindowExW(nullptr, nullptr, L"QvfrLauncher", nullptr); w;
         w = FindWindowExW(nullptr, w, L"QvfrLauncher", nullptr)) {
        if (IsWindowVisible(w))
            continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == GetCurrentProcessId())
            continue;
        // Only this same exe: a launcher hidden from another folder (an older install, a test package) would show its own
        // window and this launch (a new install's first start) would end without ever opening.
        wchar_t mine[MAX_PATH * 2] = {};
        const DWORD mineSize = GetModuleFileNameW(nullptr, mine, static_cast<DWORD>(std::size(mine)));
        const std::wstring theirs = process_exe(pid);
        if (mineSize == 0 || theirs.empty() ||
            CompareStringOrdinal(theirs.c_str(), -1, mine, static_cast<int>(mineSize), TRUE) != CSTR_EQUAL)
            continue;
        AllowSetForegroundWindow(pid);  // it may come to the front: this launch is the user's
        if (PostMessageW(w, restore_request(), 0, 0))
            return true;
    }
    return false;
}

}  // namespace simqvfr::launcher::ui::win
