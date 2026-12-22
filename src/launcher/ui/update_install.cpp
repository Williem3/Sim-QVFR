// The update check (update_check.h), installing a release (install.h) and restarting into it.
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include <windows.h>

#include "../launch_plan.h"
#include "../preflight.h"
#include "../install.h"
#include "../update_check.h"
#include "launcher_version.h"
#include "window_state.h"
#include "controls.h"

namespace simqvfr::launcher::ui::win {

// Asks GitHub for the newest release on a worker (update_check.h); the window gets kUpdateMessage.
void start_update_check() {
    if (app.update == Update::Checking)
        return;
    app.update = Update::Checking;
    std::thread([hwnd = app.hwnd] {
        auto* result = new UpdateResult;
        std::string body;
        // The longer list (100, not 10): each mod's release is one of the repository's releases, so ten newer mod
        // releases would hide the newest Sim-QVFR release from the short one.
        if (fetch_releases(body, result->error, kModReleasesApiPath)) {
            result->ok = newest_release(body, result->release, channel_named(SIM_QVFR_CHANNEL));
            if (!result->ok)
                result->error = tr(L"GitHub lists no release");  // About shows it
        }
        if (!PostMessageW(hwnd, kUpdateMessage, 0, reinterpret_cast<LPARAM>(result)))
            delete result;
    }).detach();
}

void update_done(UpdateResult* r) {
    const std::unique_ptr<UpdateResult> result(r);
    if (!result->ok) {
        app.update = Update::Failed;
        app.updateError = result->error;
        return;
    }
    app.release = result->release;
    const std::wstring mine = widen(SIM_QVFR_VERSION);
    app.update = !known_version(mine)                              ? Update::Dev
                 : compare_versions(result->release.tag, mine) <= 0 ? Update::UpToDate
                 : skipped_release(result->release.tag, app.s.updateSkip) ? Update::Skipped
                                                                    : Update::Available;
}

// Skip this version / Don't skip: the newest release found, skipped or offered again.
void skip_release(bool skip) {
    if (app.update != (skip ? Update::Available : Update::Skipped))
        return;
    app.s.updateSkip = skip ? app.release.tag : std::wstring();
    app.update = skip ? Update::Skipped : Update::Available;
    changed();
}

// The first start: whether a window tells about updates when the launcher starts, asked once ([launcher] update_asked
// keeps the answer; About's switch changes it). The check itself runs either way (start_startup_update_checks).
void ask_update_check() {
    Sheet s;
    s.title = tr(L"Tell you about updates?");
    s.text = tr(L"Each time it starts, the launcher asks GitHub for the newest Sim-QVFR and mod releases, and shows "
                L"what it finds in About and Settings. Nothing else is sent, and nothing downloads by itself.\n\n"
                L"It can also tell you in a window when an update is found. You can change this in About.");
    s.buttons = {tr(L"Don’t tell me"), tr(L"Tell me")};
    s.cancel = 0;
    s.done = [](int button, const std::wstring&) {
        app.s.updateAsked = true;
        app.s.updateCheck = button == 1;
        changed();
    };
    open_sheet(std::move(s));
}

void start_startup_update_checks() {
    start_update_check();
    start_mods_check();
    app.startupUpdatesPending = true;
}

void startup_updates_poll() {
    if (!app.startupUpdatesPending)
        return;
    // Both checks still running, or something else in front (the first start's questions, the game picker, a sheet, the
    // window in the tray): ask again on the next tick.
    if (app.update == Update::Checking || app.modsBusy || app.sheet.open || app.pickerOpen || app.installing ||
        !IsWindowVisible(app.hwnd) || IsIconic(app.hwnd))
        return;
    app.startupUpdatesPending = false;
    if (!app.s.updateCheck)  // [launcher] update_check off: About and Settings show what was found, no window
        return;
    // What was found: Sim-QVFR itself (not a skipped version), then each mod with a newer release.
    std::wstring lines;
    const bool core = app.update == Update::Available;
    if (core)
        lines += trf(L"Sim-QVFR {version}", {{L"version", app.release.tag}}) + L"\n";
    int mods = 0;
    for (const ModEntry& m : app.mods) {
        const auto it = app.modReleases.find(m.id);
        if (it == app.modReleases.end() || compare_mod_versions(m.version, it->second.version) >= 0)
            continue;
        lines += (m.name.empty() ? m.id : m.name) + L" " + it->second.version + L"\n";
        ++mods;
    }
    if (!core && mods == 0)
        return;
    // Close; Update Sim-QVFR (with a Sim-QVFR update); Update all (with mod updates: the mods first, then Sim-QVFR,
    // whose install restarts the launcher). Sim-QVFR where this copy can't install it itself (a development build, no
    // checked zip): About, with its Download.
    Sheet s;
    s.title = tr(L"Updates are available");
    s.text = lines + L"\n" + tr(L"Nothing downloads until you choose to update.") +
             (core ? L" " + std::wstring(tr(L"Updating Sim-QVFR restarts the launcher.")) : std::wstring()) + L"\n\n" +
             tr(L"You can turn this window off in About.");
    s.buttons = {tr(L"Close")};
    if (core)
        s.buttons.push_back(tr(L"Update Sim-QVFR"));
    if (mods)
        s.buttons.push_back(tr(L"Update all"));
    s.cancel = 0;
    const auto update_core = [] {
        open_panel(PanelKind::About);  // its progress shows there, or its Download
        if (installable())
            start_install(false);
    };
    s.done = [core, update_core](int button, const std::wstring&) {
        if (button == 0)
            return;
        if (core && button == 1) {
            update_core();
            return;
        }
        app.settingsTab = 0;              // Mods tab shows each mod's update progress
        open_panel(PanelKind::Settings);  // each mod's progress shows there
        start_mods_update_all(core ? std::function<void()>(update_core) : std::function<void()>());
    };
    open_sheet(std::move(s));
}

namespace {

std::wstring launcher_folder() { return std::filesystem::path(app.ini).parent_path().wstring(); }

}  // namespace

// Install is offered for a newer release with a zip GitHub gives a SHA-256 for, in a packaged install.
bool installable() {
    return app.update == Update::Available && !app.release.zipSha256.empty() && trusted_download(app.release.zipUrl) &&
           packaged_install(launcher_folder());
}

bool game_running() {
    for (const Check& c : app.checks)
        if (c.id == "game_running")
            return true;
    return false;
}

namespace {

// The install itself, on a worker (install.h): its progress and outcome come back as messages. `toStable`: going back
// to a release from before the games became mods (this release's own files and Sim-QVFR's own mods into the backup too,
// each game's settings carried to that release's place). Only a release Sim-QVFR signed is installed.
void run_install(bool toStable = false) {
    app.installing = true;
    app.installError.clear();
    app.installProgress = {tr(L"Starting"), 0};  // About shows its step
    std::thread([hwnd = app.hwnd, folder = launcher_folder(), release = app.release, version = widen(SIM_QVFR_VERSION),
                 ini = app.ini, toStable] {
        // Progress as messages, at most one per percent or step.
        std::wstring lastStep;
        int lastPercent = -1;
        auto* result = new InstallResult(install_release(folder, release.zipUrl, release.zipSha256, release.zipSize, version,
                                                         [&](const InstallProgress& p) {
                                                             const int percent = static_cast<int>(p.share * 100);
                                                             if (p.step == lastStep && percent == lastPercent)
                                                                 return;
                                                             lastStep = p.step;
                                                             lastPercent = percent;
                                                             auto* copy = new InstallProgress(p);
                                                             if (!PostMessageW(hwnd, kInstallProgressMessage, 0,
                                                                               reinterpret_cast<LPARAM>(copy)))
                                                                 delete copy;
                                                         },
                                                         toStable, true));
        if (toStable && result->ok)
            carry_game_settings_to_legacy(ini, result->backup);
        if (!PostMessageW(hwnd, kInstallDoneMessage, 0, reinterpret_cast<LPARAM>(result)))
            delete result;
    }).detach();
}

}  // namespace

// Install: asked first, in a sheet.
void start_install(bool ask) {
    if (app.installing || !installable())
        return;
    refresh_checks();
    if (game_running()) {
        notify(trf(L"Close {game} first", {{L"game", game_name()}}),
               tr(L"Sim-QVFR’s layer is in use while the game runs, so it can’t be replaced yet."));
        return;
    }
    if (!ask) {
        run_install();
        return;
    }
    const std::wstring mb = std::to_wstring((app.release.zipSize + (1 << 19)) >> 20);
    Sheet s;
    s.title = trf(L"Install Sim-QVFR {version}?", {{L"version", app.release.tag}});
    s.text = trf(L"The launcher downloads it from GitHub ({size} MB), checks it, replaces its program files and "
                 L"restarts. Your settings, profiles, logs and any file you changed (your own helmet images) stay. The "
                 L"version you have now is kept in the update folder.",
                 {{L"size", mb}});
    s.buttons = {tr(L"Cancel"), tr(L"Install")};
    s.done = [](int button, const std::wstring&) {
        if (button == 1)
            run_install();
    };
    open_sheet(std::move(s));
}

// Go back to the previous release (Settings > Mods): the release before this one looked up on a worker. More of the
// releases list is read than the update check reads: Sim-QVFR's own mods' releases are among them.
void start_go_previous() {
    if (app.installing)
        return;
    if (!packaged_install(launcher_folder())) {
        notify(tr(L"Not an installed package"), tr(L"Going back to the previous release works from an installed Sim-QVFR package."));
        return;
    }
    app.installProgress = {tr(L"Looking for the previous release"), 0};
    std::thread([hwnd = app.hwnd, mine = widen(SIM_QVFR_VERSION)] {
        auto* result = new UpdateResult;
        std::string body;
        if (fetch_releases(body, result->error, kModReleasesApiPath)) {
            result->ok = previous_release(body, result->release, mine);
            if (!result->ok)
                result->error = tr(L"GitHub lists no release before this one");
        }
        if (!PostMessageW(hwnd, kStableFoundMessage, 0, reinterpret_cast<LPARAM>(result)))
            delete result;
    }).detach();
}

void go_previous_found(UpdateResult* r) {
    const std::unique_ptr<UpdateResult> result(r);
    app.installProgress = {};
    if (!result->ok) {
        notify(tr(L"Couldn’t find the previous release"), result->error);
        return;
    }
    const Release previous = result->release;
    if (previous.zipSha256.empty() || !trusted_download(previous.zipUrl)) {
        notify(tr(L"Couldn’t find the previous release"),
               trf(L"{version} has no package with a checksum to install from here. Download it from GitHub instead.",
                   {{L"version", previous.tag}}));
        return;
    }
    refresh_checks();
    if (game_running()) {
        notify(trf(L"Close {game} first", {{L"game", game_name()}}),
               tr(L"Sim-QVFR’s layer is in use while the game runs, so it can’t be replaced yet."));
        return;
    }
    // A release from before the games became mods (1.2.x): its games are built in, so Sim-QVFR's own mods are set
    // aside with this release and each game's settings carried to where it reads them. A later one: an install like
    // any other, the mods left as they are.
    const bool builtIn = before_mods(previous.tag);
    const std::wstring mb = std::to_wstring((previous.zipSize + (1 << 19)) >> 20);
    Sheet s;
    s.width = 520;
    s.title = trf(L"Go back to Sim-QVFR {version}?", {{L"version", previous.tag}});
    s.text = builtIn
                 ? trf(L"The launcher downloads that release from GitHub ({size} MB), checks it, installs it over this "
                       L"one and restarts.\n\nSim-QVFR’s own game mods go into the update folder with this release: "
                       L"{version} has its games built in. Mods you added from others stay in the mods folder, and "
                       L"{version} doesn’t load them.\n\nYour settings, each game’s settings, profiles and logs stay. "
                       L"About’s Go back returns to this release, its game mods as they were.",
                       {{L"size", mb}, {L"version", previous.tag}})
                 : trf(L"The launcher downloads that release from GitHub ({size} MB), checks it, installs it over this "
                       L"one and restarts.\n\nYour game mods stay as they are; one that needs a newer Sim-QVFR says so "
                       L"in Settings > Mods. Your settings, each game’s settings, profiles and logs stay. About’s Go "
                       L"back returns to this release.",
                       {{L"size", mb}});
    s.buttons = {tr(L"Cancel"), tr(L"Go back")};
    s.focus = 0;
    s.done = [previous, builtIn](int button, const std::wstring&) {
        if (button != 1)
            return;
        app.release = previous;  // the install's sheet names it
        run_install(builtIn);
    };
    open_sheet(std::move(s));
}

namespace {

void restart_launcher(const std::wstring& exe);

}  // namespace

// The install's outcome: on success a sheet says so, then the new launcher starts and this one closes.
void install_done(InstallResult* r) {
    const std::unique_ptr<InstallResult> result(r);
    app.installing = false;
    if (!result->ok) {
        app.installError = result->error;
        return;
    }
    const std::wstring path = module_path();  // the new launcher now: the old one moved into the backup
    refresh_backup();
    Sheet s;
    s.title = trf(L"Sim-QVFR {version} is installed", {{L"version", app.release.tag}});
    s.text = trf(L"{installed} files installed, {kept} of yours kept. The version you had is in {folder}.",
                 {{L"installed", std::to_wstring(result->replaced + result->added)},
                  {L"kept", std::to_wstring(result->kept)},
                  {L"folder", result->backup}});
    s.buttons = {tr(L"Restart now")};
    s.done = [exe = path](int, const std::wstring&) { restart_launcher(exe); };
    open_sheet(std::move(s));
}

namespace {

// The new launcher started, this one closed.
void restart_launcher(const std::wstring& exe) {
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + exe + L"\"";
    if (CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, launcher_folder().c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DestroyWindow(app.hwnd);
    } else {
        app.installError = tr(L"installed; start the launcher again to use it");
    }
}

}  // namespace

// Go back is offered for the backup an install left (install.h's find_backup), in a packaged install.
void refresh_backup() {
    Backup backup;
    if (packaged_install(launcher_folder()) && find_backup(launcher_folder(), backup))
        app.backup = backup;
    else
        app.backup.reset();
}

// Go back: asked first, in a sheet; then on a worker, as an install is.
void start_restore() {
    if (app.installing || !app.backup)
        return;
    refresh_checks();
    if (game_running()) {
        notify(trf(L"Close {game} first", {{L"game", game_name()}}),
               tr(L"Sim-QVFR’s layer is in use while the game runs, so it can’t be replaced yet."));
        return;
    }
    // Back to the version the last update replaced, or (after going back) forward to the one it was.
    const bool newer = compare_versions(app.backup->version, widen(SIM_QVFR_VERSION)) > 0;
    Sheet s;
    s.title = newer ? trf(L"Return to Sim-QVFR {version}?", {{L"version", app.backup->version}})
                    : trf(L"Go back to Sim-QVFR {version}?", {{L"version", app.backup->version}});
    const std::wstring mine = widen(SIM_QVFR_VERSION);
    // A launcher before 1.2.2-beta has no Go back and no skipped version: it offers this one again as an update.
    const bool olderLauncher = !newer && compare_versions(app.backup->version, L"1.2.2") < 0;
    s.text = olderLauncher
                 ? trf(L"The launcher puts back the version you had before the last update and restarts. Your settings, "
                       L"profiles, logs and any file you changed stay. {old} has no Go back of its own and offers "
                       L"{version} again as an update: to come back, install it from About.",
                       {{L"old", app.backup->version}, {L"version", mine.substr(0, mine.find(L' '))}})
           : newer ? trf(L"The launcher puts back the version you went back from and restarts. Your settings, profiles, "
                         L"logs and any file you changed stay. The version you have now ({version}) is kept in the "
                         L"update folder, so you can switch back the same way.",
                         {{L"version", mine}})
                   : trf(L"The launcher puts back the version you had before the last update and restarts. Your settings, "
                         L"profiles, logs and any file you changed stay. The version you have now ({version}) is kept in "
                         L"the update folder, so you can switch back the same way. The update check won’t offer it "
                         L"again, only a newer release.",
                         {{L"version", mine}});
    s.buttons = {tr(L"Cancel"), newer ? tr(L"Return") : tr(L"Go back")};
    s.done = [](int button, const std::wstring&) {
        if (button != 1 || !app.backup)
            return;
        app.installing = app.restoring = true;
        app.restoreError.clear();
        app.installProgress = {tr(L"Starting"), 0};  // About shows its step
        std::thread([hwnd = app.hwnd, folder = launcher_folder(), backup = *app.backup, version = widen(SIM_QVFR_VERSION)] {
            std::wstring lastStep;
            int lastPercent = -1;
            auto* result = new InstallResult(restore_backup(folder, backup, version, [&](const InstallProgress& p) {
                const int percent = static_cast<int>(p.share * 100);
                if (p.step == lastStep && percent == lastPercent)
                    return;
                lastStep = p.step;
                lastPercent = percent;
                auto* copy = new InstallProgress(p);
                if (!PostMessageW(hwnd, kInstallProgressMessage, 0, reinterpret_cast<LPARAM>(copy)))
                    delete copy;
            }));
            if (!PostMessageW(hwnd, kRestoreDoneMessage, 0, reinterpret_cast<LPARAM>(result)))
                delete result;
        }).detach();
    };
    open_sheet(std::move(s));
}

// Going back's outcome: on success a sheet says so, then the old launcher starts and this one closes.
void restore_done(InstallResult* r) {
    const std::unique_ptr<InstallResult> result(r);
    app.installing = app.restoring = false;
    const std::wstring version = app.backup ? app.backup->version : std::wstring();
    refresh_backup();
    if (!result->ok) {
        app.restoreError = result->error;
        return;
    }
    // Going back from this version: the update check doesn't offer it again (a newer one it does). Returning to it:
    // offered again.
    const std::wstring mine = widen(SIM_QVFR_VERSION);
    if (compare_versions(version, mine) < 0)
        app.s.updateSkip = mine.substr(0, mine.find(L' '));
    else if (skipped_release(version, app.s.updateSkip))
        app.s.updateSkip.clear();
    changed();
    const std::wstring path = module_path();  // the old launcher now: this one moved into the update folder
    Sheet s;
    s.title = trf(L"Sim-QVFR {version} is back", {{L"version", version}});
    s.text = trf(L"{restored} files put back, {kept} of yours kept. The version you had is in {folder}.",
                 {{L"restored", std::to_wstring(result->replaced)},
                  {L"kept", std::to_wstring(result->kept)},
                  {L"folder", result->backup}});
    s.buttons = {tr(L"Restart now")};
    s.done = [exe = path](int, const std::wstring&) { restart_launcher(exe); };
    open_sheet(std::move(s));
}

}  // namespace simqvfr::launcher::ui::win
