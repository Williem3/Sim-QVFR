// Settings from an older Sim-QVFR in the window (settings_upgrade.h): what came along, once; on a first start with fresh
// settings, the way to bring them; and Settings > Import from Sim-QVFR 1.2 (a folder chosen, asked first, imported).
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>

#include "../game_picker.h"
#include "../launcher.h"
#include "../session_history.h"
#include "../settings.h"
#include "../settings_upgrade.h"
#include "../../games/game.h"
#include "../../ini.h"
#include "window_state.h"

namespace simqvfr::launcher::ui::win {

namespace {

namespace fs = std::filesystem;

constexpr wchar_t kImportAskedKey[] = L"import_asked";

// "Le Mans Ultimate, Assetto Corsa Competizione": the games' names (an id the launcher doesn't know: the id).
std::wstring game_names(const std::vector<std::wstring>& ids) {
    std::wstring out;
    for (const std::wstring& id : ids) {
        std::string narrow;
        for (const wchar_t c : id)
            narrow += c > 0 && c < 0x80 ? static_cast<char>(c) : '?';
        const games::GameInfo* g = games::game_by_id(narrow.c_str());
        out += (out.empty() ? L"" : L", ") + std::wstring(g ? g->name : id.c_str());
    }
    return out;
}

// The notice's text: each line what came along, what changed and what stayed.
std::wstring note_text(const SettingsUpgrade& u) {
    std::wstring text = tr(L"Your settings from the earlier Sim-QVFR are kept.");
    if (!u.games.empty())
        text += L"\n\n" + trf(L"Each game’s own settings: {games}.", {{L"games", game_names(u.games)}});
    if (u.profiles > 0)
        text += L"\n" + trf(L"Saved profiles: {count}.", {{L"count", std::to_wstring(u.profiles)}});
    if (!u.updated.empty()) {
        text += L"\n\n" + std::wstring(tr(L"Updated to this release’s value, since you had never changed it:"));
        for (const SettingsUpgrade::Value& v : u.updated)
            text += L"\n• " + trf(L"{setting}: {before} → {now}", {{L"setting", tr(v.label.c_str())}, {L"before", v.was}, {L"now", v.now}});
    }
    if (!u.kept.empty()) {
        text += L"\n\n" + std::wstring(tr(L"Kept as you set it:"));
        for (const SettingsUpgrade::Value& v : u.kept)
            text += L"\n• " + trf(L"{setting}: yours {value} (this release ships {now})",
                                  {{L"setting", tr(v.label.c_str())}, {L"value", v.was}, {L"now", v.now}});
    }
    if (!u.played.empty() && app.pickerOpen)
        text += L"\n\n" + std::wstring(tr(L"Choose games has the games you used ticked; nothing installs until you say so."));
    if (!u.backup.empty())
        text += L"\n\n" + trf(L"The settings as they were are backed up in {folder}.", {{L"folder", u.backup}});
    return text;
}

// Shows the notice of what moved (`then` once it's closed): false if there is none.
bool show_note(std::function<void()> then) {
    const SettingsUpgrade u = pending_upgrade_note(app.ini);
    if (!u.ran)
        return false;
    Sheet s;
    s.title = tr(L"Your settings came along");
    s.text = note_text(u);
    s.width = 520;
    s.buttons = {tr(L"Open the backup folder"), tr(L"OK")};
    s.cancel = 1;
    s.done = [backup = u.backup, then](int button, const std::wstring&) {
        clear_upgrade_note(app.ini);  // shown: not again
        if (button == 0 && !backup.empty())
            ShellExecuteW(app.hwnd, L"explore", backup.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (then)
            then();
    };
    open_sheet(std::move(s));
    return true;
}

// A first start with fresh settings: nothing came along from an older Sim-QVFR and no game was picked yet (an install,
// or a new folder). Asked once ([launcher] import_asked).
bool fresh_first_start() {
    if (!app.iniFound || settings_version(app.ini) < kSettingsVersion || !upgrade_played_games(app.ini).empty() ||
        ini_has(app.ini.c_str(), L"launcher", kImportAskedKey) || ini_has(app.ini.c_str(), L"launcher", L"game") ||
        !app.sessions.empty())
        return false;
    return picker_start(app.ini, launcher_mods_folder()) == PickerStart::Show;
}

std::wstring choose_folder() {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
        return {};
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    const std::wstring title = tr(L"Choose the folder of your earlier Sim-QVFR (with sim-qvfr.ini in it)");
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
    return picked;
}

// The window from the settings just imported: the game they hold, its settings, profiles and session history.
void reload_after_import() {
    reset_new_switches(app.ini);  // (an imported ini has no marker: Assetto Corsa's switches reset now)
    choose_launcher_game();
    app.s = load_settings(app.ini);
    app.iniText = ini_text();
    app.undoRestore.reset();  // it held the settings before the import
    settings_reloaded();
    refresh_profiles();
    app.sessions = load_sessions(sessions_folder(app.ini));
    apply_theme();
    refresh_checks();
    if (app.pickerOpen && !app.gamesInstalling)
        app.gameRows.clear();  // the first start's picker: its rows again, the games the import brings ticked
    refresh_game_rows();
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void import_from(const std::wstring& folder) {
    SettingsUpgrade u;
    std::wstring error;
    if (!import_settings(app.ini, folder, u, error)) {
        notify(tr(L"The settings weren’t imported"), error);
        return;
    }
    reload_after_import();
    show_note(nullptr);
}

}  // namespace

bool show_settings_upgrade_note(std::function<void()> then) {
    if (show_note(then))
        return true;
    if (!fresh_first_start())
        return false;
    Sheet s;
    s.title = tr(L"Used Sim-QVFR 1.2 before?");
    s.text = tr(L"Bring its settings, saved profiles and each game’s own settings over from its folder. That folder stays "
                L"as it is. You can also do this later: Settings, Import from Sim-QVFR 1.2.");
    s.buttons = {tr(L"Not now"), tr(L"Import…")};
    s.cancel = 0;
    s.done = [then](int button, const std::wstring&) {
        // Answered: not asked again. Written here, not when shown, so a launcher closed before an answer asks again.
        WritePrivateProfileStringW(L"launcher", kImportAskedKey, L"1", app.ini.c_str());
        if (button == 1)
            start_import_settings();
        else if (then)
            then();
    };
    open_sheet(std::move(s));
    return true;
}

void start_import_settings() {
    if (!app.iniFound) {
        notify(tr(L"No settings file"), tr(L"sim-qvfr.ini not found next to the launcher."));
        return;
    }
    if (game_running()) {
        notify(tr(L"Close the game first"), tr(L"The game reads these settings while it runs."));
        return;
    }
    const std::wstring folder = choose_folder();
    if (folder.empty())
        return;
    if (!settings_folder(folder)) {
        notify(tr(L"That folder has no Sim-QVFR settings"),
               trf(L"{folder} has no sim-qvfr.ini. Choose the folder your earlier Sim-QVFR’s launcher is in.", {{L"folder", folder}}));
        return;
    }
    Sheet s;
    s.title = tr(L"Replace these settings with the earlier ones?");
    s.text = trf(L"Sim-QVFR’s settings, saved profiles and each game’s own settings here are replaced by those in {folder}, "
                 L"and its session history comes along. Mods added here, and their settings, stay. What is here now is "
                 L"backed up first, in the backup folder beside the launcher. Settings that changed in this release are "
                 L"brought up only where they were never changed, and you’ll see what moved.",
                 {{L"folder", folder}});
    s.width = 520;
    s.buttons = {tr(L"Cancel"), tr(L"Import")};
    s.cancel = 0;
    s.done = [folder](int button, const std::wstring&) {
        if (button == 1)
            import_from(folder);
    };
    open_sheet(std::move(s));
}

}  // namespace simqvfr::launcher::ui::win
