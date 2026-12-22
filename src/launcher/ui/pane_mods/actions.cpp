// Mods in the launcher (src/launcher/ui/pane_mods/): what is done to mods: the update check, install or go back,
// Update all, add from a zip, remove, approve, Allow online, and the mods list read again.
#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <shellapi.h>

#include "../../launcher.h"
#include "../../mod_catalog.h"
#include "../../mod_update.h"
#include "../../report.h"
#include "../../settings.h"
#include "../../update_check.h"
#include "launcher_version.h"
#include "../../../games/game.h"
#include "../../../mod_api/mod_trust.h"
#include "../window_state.h"
#include "internal.h"

namespace simqvfr::launcher::ui::win {

// A worker's outcome (kModWorkMessage): the update check's releases, or an install's or Go back's result.
struct ModWork {
    enum class Kind { Check, Install, Restore, Stage } kind = Kind::Check;
    std::wstring id, error;
    std::string body;  // Check: Sim-QVFR's releases JSON (only when the mods index couldn't be read)
    bool haveIndex = false;  // Check: the mods index read (mod_update.h parse_mods_index)
    ModsIndex index;
    std::wstring indexError;  // why it couldn't be, for the log's sake only: the releases list stands in
    // Check: each community mod's own releases (mod.json "updates"), by mod id: its JSON, or why it couldn't be read.
    std::map<std::wstring, std::string> community;
    std::map<std::wstring, std::wstring> communityErrors;
    InstallResult result;
    StagedMod staged;  // Stage: the mod unpacked from a zip
};

namespace pane_mods_impl {

// The package's mods folder, as the core finds it (mod_api/mod_loader.h mods_folder): beside the layer folder, or in
// the development build's folder.
std::wstring mods_folder_path() {
    const fs::path layer = layer_folder();
    const bool inLayer = _wcsicmp(layer.filename().c_str(), L"layer") == 0;
    return ((inLayer ? layer.parent_path() : layer) / L"mods").wstring();
}

}  // namespace pane_mods_impl

namespace {

// This launcher's version (launcher_version.h), which a mod's minSimQvfr is compared with.
std::wstring core_version() {
    const std::string v = SIM_QVFR_VERSION;
    return std::wstring(v.begin(), v.end());
}

}  // namespace

std::wstring launcher_mods_folder() { return mods_folder_path(); }

std::set<std::wstring> installed_own_mods() {
    if (!app.modsRead)
        mods_refresh();
    std::set<std::wstring> out;
    for (const ModEntry& m : app.mods)
        if (mod_api::first_party_mod(m.id) && m.error.empty() && !m.developer)
            out.insert(m.id);
    return out;
}

namespace {

void write_mod_approval_now(const std::wstring& id, const mod_api::ModApproval& approval) {
    if (!mod_api::write_mod_approval(app.ini, id, approval))
        notify(tr(L"Not saved"), tr(L"The approval couldn’t be written to sim-qvfr.ini."));
    mods_refresh();
}

}  // namespace

void start_mods_check() {
    if (app.modsBusy)
        return;
    if (!app.modsRead)
        mods_refresh();  // the start-up check runs before Settings has read them
    app.modsBusy = true;
    app.modsMessage.clear();
    // The community mods that name their own releases (mod.json "updates"): their repositories, read on the worker too.
    std::vector<std::pair<std::wstring, std::wstring>> repos;
    for (const ModEntry& m : app.mods)
        if (!m.updatesRepo.empty() && m.error.empty() && !mod_api::first_party_mod(m.id))
            repos.emplace_back(m.id, m.updatesRepo);
    std::thread([hwnd = app.hwnd, repos, local = developer_releases_folder(app.ini)] {
        auto* w = new ModWork;
        w->kind = ModWork::Kind::Check;
        // Sim-QVFR's own mods: the mods index first (the newest release this Sim-QVFR can run); missing or unreadable,
        // the releases list as before.
        std::string index;
        w->haveIndex = fetch_mods_index(index, w->indexError) && parse_mods_index(index, w->index, w->indexError);
        if (!w->haveIndex)
            fetch_releases(w->body, w->error, kModReleasesApiPath);
        for (const auto& [id, repo] : repos) {
            std::string body;
            std::wstring error;
            if (fetch_community_releases(repo, local, body, error))
                w->community[id] = std::move(body);
            else
                w->communityErrors[id] = error;
        }
        if (!PostMessageW(hwnd, kModWorkMessage, 0, reinterpret_cast<LPARAM>(w)))
            delete w;
    }).detach();
}

namespace pane_mods_impl {

// Installs the newest release of mod `i` (as last checked), or (`back`) goes back to the version it replaced.
void start_mod_install(size_t i, bool back) {
    if (app.modsBusy)
        return;
    if (game_running()) {
        app.modsMessage = tr(L"Close the game first: the mod’s DLL is in use.");
        app.modsTone = 1;
        return;
    }
    const ModEntry& m = app.mods[i];
    const auto it = app.modReleases.find(m.id);
    if (!back && it == app.modReleases.end())
        return;
    app.modsBusy = true;
    app.modsMessage.clear();
    const ModRelease release = back ? ModRelease{} : it->second;
    const bool community = !mod_api::first_party_mod(m.id);
    std::thread([hwnd = app.hwnd, folder = mods_folder_path(), id = m.id, version = m.version, release, back, ini = app.ini,
                 community, repo = m.updatesRepo, local = developer_releases_folder(app.ini)] {
        auto* w = new ModWork;
        w->kind = back ? ModWork::Kind::Restore : ModWork::Kind::Install;
        w->id = id;
        w->result = back        ? restore_mod_backup(folder, id, version)
                    : community ? install_community_release(folder, id, repo, release, local, version,
                                                            [](const InstallProgress&) {}, core_version())
                                : install_mod_release(folder, id, release, version, [](const InstallProgress&) {},
                                                      true, core_version());  // only a mod Sim-QVFR signed
        // Sim-QVFR's own mod from its own release: first-party on an unsigned build too (no approval asked). A
        // community mod's never: whether it runs is its approval's (mod_trust.h kSignedUpdatesKeepApproval).
        if (w->result.ok && !community)
            record_mod_update(ini, folder, id);
        if (!PostMessageW(hwnd, kModWorkMessage, 0, reinterpret_cast<LPARAM>(w)))
            delete w;
    }).detach();
}

}  // namespace pane_mods_impl

namespace {

// A mod unpacked from a zip (start_mod_add): what it is, and whether to add it. Nothing is approved by adding it.
void confirm_add(const StagedMod& staged) {
    if (!staged.error.empty()) {
        app.modsMessage = trf(L"Not added: {why}", {{L"why", staged.error}});
        app.modsTone = 2;
        return;
    }
    Sheet s;
    s.title = trf(L"Add {mod}?", {{L"mod", staged.name}});
    std::wstring text = trf(L"By {author}{version}.", {{L"author", staged.author.empty() ? std::wstring(tr(L"an unknown author")) : staged.author},
                                                       {L"version", staged.version.empty() ? std::wstring() : L", version " + staged.version}});
    if (!staged.source.empty())
        text += L" " + trf(L"Source code: {link} ({license}).", {{L"link", staged.source}, {L"license", staged.license}});
    if (staged.replaces)
        text += L" " + std::wstring(tr(L"It replaces the one installed, which is kept so you can go back."));
    if (!mod_api::first_party_mod(staged.id))
        text += L"\n\n" + std::wstring(tr(L"It wasn’t made by Sim-QVFR: it won’t run until you approve it in Settings > Mods."));
    if (staged.patchesGameCode)
        text += L"\n\n" + std::wstring(tr(L"It patches the game’s code. It never runs while a game’s anti-cheat is active."));
    s.text = text;
    s.buttons = {tr(L"Cancel"), tr(L"Add")};
    s.focus = 1;
    s.done = [staged](int button, const std::wstring&) {
        if (button != 1)
            return;
        if (game_running()) {
            app.modsMessage = tr(L"Close the game first: a mod can’t change while it runs.");
            app.modsTone = 1;
            return;
        }
        std::wstring oldVersion;
        for (const ModEntry& m : app.mods)
            if (_wcsicmp(m.id.c_str(), staged.id.c_str()) == 0)
                oldVersion = m.version;
        const InstallResult r = add_staged_mod(mods_folder_path(), staged, oldVersion);
        app.modsMessage = r.ok ? trf(L"{mod} added.", {{L"mod", staged.name}}) : r.error;
        app.modsTone = r.ok ? 0 : 2;
        mods_refresh();
        // A game it adds joins the rail now (games/game.h mod games).
        if (r.ok && games::rescan_mod_games() > 0)
            refresh_installed();
    };
    open_sheet(std::move(s));
}

}  // namespace

namespace pane_mods_impl {

void ensure_read() {
    if (!app.modsRead)
        mods_refresh();
}

std::wstring signed_line(const ModStatus& st) {
    if (st.facts.sha256.empty())
        return tr(L"Its DLL can’t be read.");
    if (!st.facts.signatureTrusted)
        return tr(L"Not signed.");
    return trf(L"Signed by {signer}.", {{L"signer", st.facts.signer}});
}

// A newer release of one of Sim-QVFR's own mods, or of a community mod from its own repository, as last checked.
bool update_available(size_t i) {
    const ModEntry& m = app.mods[i];
    if (!m.error.empty() || (!mod_api::first_party_mod(m.id) && m.updatesRepo.empty()))
        return false;
    const auto it = app.modReleases.find(m.id);
    return it != app.modReleases.end() && compare_mod_versions(m.version, it->second.version) < 0;
}

// The mod's folder to the Recycle Bin, after asking (Windows asks too on a drive without one).
void remove_mod(size_t i) {
    const ModEntry& m = app.mods[i];
    if (m.developer) {  // the developer's own build folder: theirs to change, never the Recycle Bin's
        notify(tr(L"Not removed"), tr(L"This mod is in your developer folder: remove it there, or turn developer mode off."));
        return;
    }
    if (mod_api::first_party_mod(m.id)) {  // Sim-QVFR's own: into mods\.backup, so More games can bring it back
        if (game_running()) {
            notify(tr(L"Not removed"), tr(L"Close the game first: the mod’s DLL is in use."));
            return;
        }
        Sheet s;
        s.title = trf(L"Remove {mod}?", {{L"mod", m.name}});
        s.text = tr(L"Its games leave the rail, and its files go to the mods folder’s backup: More games from Sim-QVFR "
                    L"can bring it back, or install it again. Your settings for its games stay.");
        s.buttons = {tr(L"Cancel"), tr(L"Remove")};
        s.focus = 0;
        s.danger = true;
        s.done = [id = m.id, version = m.version](int button, const std::wstring&) {
            if (button != 1)
                return;
            const InstallResult r = remove_first_party_mod(mods_folder_path(), id, version);
            app.modsMessage = r.ok ? tr(L"Removed: its games left the rail. More games from Sim-QVFR can bring it back.") : r.error;
            app.modsTone = r.ok ? 0 : 2;
            mods_refresh();
            refresh_game_rows();  // More games lists it again
        };
        open_sheet(std::move(s));
        return;
    }
    Sheet s;
    s.title = trf(L"Remove {mod}?", {{L"mod", m.name}});
    s.text = trf(L"Its folder ({folder}) goes to the Recycle Bin, so you can get it back from there. Its settings and "
                 L"approval stay in sim-qvfr.ini.",
                 {{L"folder", m.folder}});
    s.buttons = {tr(L"Cancel"), tr(L"Remove")};
    s.focus = 0;
    s.danger = true;
    const std::wstring folder = m.folder;
    s.done = [folder](int button, const std::wstring&) {
        if (button != 1)
            return;
        // SteamVR's openvr_api.dll back in the games it adds through OpenVR (mod.json "openvr"), while the mod's own
        // file is still there to compare with. One that can't be put back (the game running) keeps the mod.
        if (const std::wstring why = restore_mod_openvr(folder); !why.empty()) {
            notify(tr(L"SteamVR’s openvr_api.dll isn’t back"), why);
            if (game_running())
                return;
        }
        std::wstring list = folder;  // double-null terminated
        list += L'\0';
        list += L'\0';
        SHFILEOPSTRUCTW op{};
        op.hwnd = app.hwnd;
        op.wFunc = FO_DELETE;
        op.pFrom = list.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING | FOF_SILENT;
        if (SHFileOperationW(&op) != 0 || op.fAnyOperationsAborted)
            notify(tr(L"Not removed"), tr(L"The mod’s folder couldn’t be moved to the Recycle Bin (is the game running?)."));
        mods_refresh();
    };
    open_sheet(std::move(s));
}

void approve(size_t i) {
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    if (st.offline.trust == ModTrust::Community) {  // take it back: at once
        write_mod_approval_now(m.id, {});
        return;
    }
    Sheet s;
    s.title = trf(L"Approve {mod}?", {{L"mod", m.name}});
    s.text = trf(L"{mod} wasn’t made by Sim-QVFR. {signed} It runs inside the game with the same access as the game "
                 L"itself.\n\nApprove it only if you trust who made it. Sim-QVFR and its developer aren’t responsible "
                 L"for what it does. You approve this exact file: an update to it needs your approval again, unless its "
                 L"author signs the update with the same certificate.",
                 {{L"mod", m.name}, {L"signed", signed_line(st)}});
    s.buttons = {tr(L"Cancel"), tr(L"Approve")};
    // A mod that patches game code: said first, and approving it confirms that.
    if (m.patchesGameCode) {
        s.text = trf(L"{mod} patches the game’s code: it changes the game itself, not only what the game asks of "
                     L"Windows and the GPU. A game update can break it, and it can crash the game or change how it "
                     L"plays. It never runs while a game’s anti-cheat is active, and can’t be allowed online.",
                     {{L"mod", m.name}}) +
                 L"\n\n" + s.text;
        s.buttons = {tr(L"Cancel"), tr(L"I understand, approve")};
    }
    s.focus = 0;
    s.danger = true;
    const std::wstring id = m.id;
    const std::string sha = st.facts.sha256;
    // Its author's certificate, when Windows trusts the signature: an update they sign keeps this approval
    // (mod_trust.h kSignedUpdatesKeepApproval).
    const std::wstring signer = st.facts.signatureTrusted ? st.facts.thumbprint : std::wstring();
    s.done = [id, sha, signer](int button, const std::wstring&) {
        if (button != 1)
            return;
        mod_api::ModApproval a;
        a.sha256 = sha;
        a.signer = signer;
        write_mod_approval_now(id, a);
    };
    open_sheet(std::move(s));
}

void allow_online(size_t i) {
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    if (st.offline.trust != ModTrust::Community)
        return;
    if (m.patchesGameCode) {
        notify(tr(L"Offline only"), trf(L"{mod} patches the game’s code, so it never runs while a game’s anti-cheat runs.",
                                        {{L"mod", m.name}}));
        return;
    }
    if (!st.facts.signatureTrusted) {
        notify(tr(L"Offline only"), trf(L"{mod} isn’t signed by its author, so it can’t run while a game’s anti-cheat runs. "
                                        L"Its author can sign it to make that possible.",
                                        {{L"mod", m.name}}));
        return;
    }
    mod_api::ModApproval a = st.approval;
    if (a.online) {  // off: at once
        a.online = false;
        write_mod_approval_now(m.id, a);
        return;
    }
    Sheet s;
    s.title = trf(L"Let {mod} run online?", {{L"mod", m.name}});
    s.text = trf(L"{mod} will also run while a game’s anti-cheat runs. The anti-cheat sees its author’s signature "
                 L"({signer}), not Sim-QVFR’s, and may kick you or ban your account for it.\n\nSim-QVFR and its "
                 L"developer aren’t responsible for any kick or ban. By turning this on, you accept that risk.",
                 {{L"mod", m.name}, {L"signer", st.facts.signer}});
    s.buttons = {tr(L"Cancel"), tr(L"I accept the risk")};
    s.focus = 0;
    s.danger = true;
    const std::wstring id = m.id;
    s.done = [id, a](int button, const std::wstring&) mutable {
        if (button != 1)
            return;
        a.online = true;
        write_mod_approval_now(id, a);
    };
    open_sheet(std::move(s));
}

}  // namespace pane_mods_impl

void mods_work_done(ModWork* raw) {
    const std::unique_ptr<ModWork> w(raw);
    app.modsBusy = false;
    if (w->kind == ModWork::Kind::Stage) {
        confirm_add(w->staged);
        return;
    }
    if (w->kind == ModWork::Kind::Check) {
        // Sim-QVFR's own releases unread (offline, GitHub down): the community mods' own may still have come.
        if (!w->error.empty() && w->community.empty()) {
            app.modsMessage = w->error;
            app.modsTone = 2;
            return;
        }
        app.modReleases.clear();
        app.modNeedsNewerCore.clear();
        const bool prereleases = true;  // Sim-QVFR's mod releases are GitHub pre-releases (docs/RELEASING.md)
        int available = 0;
        app.modUpdateErrors = w->communityErrors;
        for (const ModEntry& m : app.mods) {
            ModRelease r;
            const bool own = mod_api::first_party_mod(m.id);
            const auto c = w->community.find(m.id);
            bool found = false;
            if (own && w->haveIndex) {
                const ModIndexPick pick = pick_mod_release(w->index, m.id, core_version());
                found = pick.found;
                r = pick.release;
                if (pick.blocked && compare_mod_versions(m.version, pick.blockedVersion) < 0)
                    app.modNeedsNewerCore[m.id] =
                        needs_newer_core_notice(m.name.empty() ? m.id : m.name, pick.blockedVersion, pick.blockedNeeds);
            } else {
                found = own ? newest_mod_release(w->body, m.id, prereleases, r)
                            : c != w->community.end() &&
                                  newest_community_release(c->second, m.updatesRepo, m.updatesAsset, m.updatesPrerelease, r);
            }
            if (!found)
                continue;
            if (compare_mod_versions(m.version, r.version) < 0)
                ++available;
            app.modReleases[m.id] = r;
        }
        app.modsChecked = true;
        app.modsMessage = available ? trn(available, L"{count} update available", L"{count} updates available",
                                          {{L"count", std::to_wstring(available)}})
                                    : std::wstring(tr(L"Your mods are up to date"));
        app.modsTone = available ? 1 : 0;
        if (!w->error.empty()) {  // only the community mods were checked
            app.modsMessage += L" (" + std::wstring(tr(L"Sim-QVFR’s own mods couldn’t be checked")) + L": " + w->error + L")";
            app.modsTone = 2;
        }
        return;
    }
    if (w->result.ok) {
        app.modsMessage = w->kind == ModWork::Kind::Install ? tr(L"Installed. It’s used from the next launch.")
                                                             : tr(L"Went back. It’s used from the next launch.");
        app.modsTone = 0;
    } else {
        app.modsMessage = w->result.error;
        app.modsTone = 2;
    }
    mods_refresh();
    if (w->result.ok)
        refresh_game_rows();  // More games: a mod gone back to may be listed again, or no longer
    // A community mod's new file: still approved (its author signed it as the approved one), or to approve again.
    if (w->result.ok && !mod_api::first_party_mod(w->id))
        for (size_t k = 0; k < app.mods.size() && k < app.modStatus.size(); ++k)
            if (app.mods[k].id == w->id && app.modStatus[k].approvable &&
                app.modStatus[k].offline.trust != ModTrust::Community) {
                app.modsMessage = tr(L"Installed. It changed, so it won’t run until you approve it again.");
                app.modsTone = 1;
            }
    // Update all (start_mods_update_all): the next mod, or what comes after the last. A failure stops it there, its
    // error left showing, and what comes after (Sim-QVFR's own update) doesn't run.
    if (w->kind == ModWork::Kind::Install && app.modsQueueRunning) {
        if (!w->result.ok) {
            app.modsQueueRunning = false;
            app.modsQueue.clear();
            app.modsQueueDone = nullptr;
            return;
        }
        if (app.modsTone == 1)  // a community mod to approve again: said again at the end
            app.modsQueueNote = app.modsMessage;
        ++app.modsQueueCount;
        if (mods_queue_next())
            return;
        app.modsMessage = !app.modsQueueNote.empty()
                              ? app.modsQueueNote
                              : trn(app.modsQueueCount, L"{count} mod updated. It’s used from the next launch.",
                                    L"{count} mods updated. They’re used from the next launch.",
                                    {{L"count", std::to_wstring(app.modsQueueCount)}});
        app.modsTone = app.modsQueueNote.empty() ? 0 : 1;
        app.modsQueueRunning = false;
        const std::function<void()> then = std::move(app.modsQueueDone);
        app.modsQueueDone = nullptr;
        if (then)
            then();
    }
}

// Update all's next mod, by id (the list is read again after each install): false when none is left.
bool mods_queue_next() {
    while (!app.modsQueue.empty()) {
        const std::wstring id = app.modsQueue.front();
        app.modsQueue.erase(app.modsQueue.begin());
        for (size_t i = 0; i < app.mods.size(); ++i)
            if (app.mods[i].id == id && update_available(i)) {
                start_mod_install(i, false);
                if (app.modsBusy)
                    return true;
            }
    }
    return false;
}

void start_mods_update_all(std::function<void()> then) {
    if (app.modsBusy)
        return;
    if (game_running()) {
        notify(trf(L"Close {game} first", {{L"game", game_name()}}), tr(L"Close the game first: the mod’s DLL is in use."));
        return;
    }
    app.modsQueue.clear();
    app.modsQueueNote.clear();
    app.modsQueueCount = 0;
    for (size_t i = 0; i < app.mods.size(); ++i)
        if (update_available(i))
            app.modsQueue.push_back(app.mods[i].id);
    app.modsQueueDone = std::move(then);
    app.modsQueueRunning = true;
    if (!mods_queue_next()) {  // no mod to update: straight on
        app.modsQueueRunning = false;
        const std::function<void()> next = std::move(app.modsQueueDone);
        app.modsQueueDone = nullptr;
        if (next)
            next();
    }
}

void start_mod_add(const std::wstring& zip) {
    app.settingsTab = 0;  // Mods tab shows staging and result status
    if (app.panel != PanelKind::Settings)
        open_panel(PanelKind::Settings);
    if (app.modsBusy)
        return;
    if (!app.modsRead)
        mods_refresh();  // the start-up check runs before Settings has read them
    app.modsBusy = true;
    app.modsMessage.clear();
    std::thread([hwnd = app.hwnd, folder = mods_folder_path(), zip] {
        auto* w = new ModWork;
        w->kind = ModWork::Kind::Stage;
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        w->staged = stage_mod_zip(folder, zip, core_version());
        if (!PostMessageW(hwnd, kModWorkMessage, 0, reinterpret_cast<LPARAM>(w)))
            delete w;
    }).detach();
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

std::vector<BlameMod> blame_mods() {
    if (!app.modsRead)
        mods_refresh();
    std::vector<BlameMod> out;
    for (size_t i = 0; i < app.mods.size(); ++i) {
        const ModEntry& m = app.mods[i];
        BlameMod b;
        b.id = m.id;
        b.name = m.name;
        b.version = m.version;
        b.author = m.author;
        b.source = m.source;
        b.folder = m.folder;
        b.developer = m.developer;
        b.patchesGameCode = m.patchesGameCode;
        // the core's own decision: a mod it takes for third-party is a community mod (its author's)
        b.thirdParty = m.developer || (i < app.modStatus.size() && app.modStatus[i].offline.trust == ModTrust::Community);
        out.push_back(std::move(b));
    }
    return out;
}

void mods_refresh() {
    app.modsRead = true;
    const mod_api::ModFacts core = mod_api::read_mod_facts((fs::path(layer_folder()) / L"sim-qvfr.dll").wstring());
    app.coreOfficial = core.signatureTrusted && mod_api::official_thumbprint(core.thumbprint);
    app.mods = scan_mods(mods_folder_path());
    // Developer mode: the mods in the developer's own folder, listed after the package's.
    app.modsDeveloperFolder = mod_api::developer_folder(app.ini);
    if (!app.modsDeveloperFolder.empty() && !mod_api::in_developer_folder(app.modsDeveloperFolder, mods_folder_path()) &&
        _wcsicmp(fs::path(app.modsDeveloperFolder).wstring().c_str(), fs::path(mods_folder_path()).wstring().c_str()) != 0) {
        const size_t installed = app.mods.size();
        for (ModEntry& m : scan_mods(app.modsDeveloperFolder)) {
            m.developer = true;
            for (size_t k = 0; k < installed; ++k)
                if (_wcsicmp(app.mods[k].id.c_str(), m.id.c_str()) == 0 && m.error.empty())
                    m.error = tr(L"A mod with this id is installed too: remove one of them.");
            app.mods.push_back(std::move(m));
        }
    } else {
        app.modsDeveloperFolder.clear();  // never the package's own mods folder
    }
    app.modStatus.clear();
    for (const ModEntry& m : app.mods)
        app.modStatus.push_back(mod_status(m, app.ini, app.coreOfficial));
    keep_selected_game_shown();  // a nightly's rail follows the installed mods: the selected one's mod may have gone
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void mods_status_poll() {
    bool changed = false;
    for (ModEntry& m : app.mods)
        changed |= refresh_mod_status(m);
    if (changed)
        InvalidateRect(app.hwnd, nullptr, FALSE);
}

}  // namespace simqvfr::launcher::ui::win
