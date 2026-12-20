// Mods in the launcher: the Settings panel's list (Built in, Third-party: a row per mod, its status in pills), a mod's
// Details over it (what loads and why, approval, Allow online, games, updates, Technical details), and the Game tab's
// card with the settings each mod's settings.json declares. The core's trust check decides what loads
// (mod_api/mod_trust.h). The launcher only reads the mods' files and hashes their DLLs; it never loads one.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <wrl/client.h>
#include <wincodec.h>

#include "../launcher.h"
#include "../mod_catalog.h"
#include "../core_cards.h"
#include "../mod_update.h"
#include "../report.h"
#include "../settings.h"
#include "../update_check.h"
#include "launcher_version.h"
#include "../../games/game.h"
#include "../../mod_api/mod_trust.h"
#include "window_state.h"
#include "card.h"
#include "controls.h"

namespace simqvfr::launcher::ui::win {

namespace fs = std::filesystem;
using mod_api::ModTrust;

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

namespace {

// The package's mods folder, as the core finds it (mod_api/mod_loader.h mods_folder): beside the layer folder, or in
// the development build's folder.
std::wstring mods_folder_path() {
    const fs::path layer = layer_folder();
    const bool inLayer = _wcsicmp(layer.filename().c_str(), L"layer") == 0;
    return ((inLayer ? layer.parent_path() : layer) / L"mods").wstring();
}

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

std::wstring short_hash(const std::string& sha) { return std::wstring(sha.begin(), sha.begin() + std::min<size_t>(12, sha.size())); }

std::wstring widen_reason(const std::string& why) { return std::wstring(why.begin(), why.end()); }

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

namespace {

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

}  // namespace

namespace {

// ---- The Settings panel's mods list and a mod's Details (drawn to Willie's mockups) ---------------------------------

constexpr const char* kIconCube = "M8 1.75l5.5 3.1v6.3L8 14.25l-5.5-3.1v-6.3zM2.5 4.85L8 8l5.5-3.15M8 8v6.25";
constexpr const char* kIconChevronRight = "M6 3.5L10.5 8 6 12.5";
constexpr const char* kIconChevronDown = "M3.5 6L8 10.5 12.5 6";
constexpr const char* kIconFolder = "M1.75 4.25v8h12.5v-6.5H7.5L6 4.25z";
constexpr const char* kIconUpload = "M8 11V2.75M4.75 6L8 2.75 11.25 6M2.75 10.5v2.75h10.5V10.5";
constexpr const char* kIconCheck = "M3.5 8.25l3 3 6-6.5";
constexpr const char* kIconWarn = "M8 2l6.5 11.5h-13zM8 6.5v3";
constexpr const char* kIconBlock = "M3.6 3.6l8.8 8.8";
constexpr const char* kIconClose = "M4 4L12 12M12 4L4 12";

// A game's full name from its id (a built-in game or one a mod adds), else the id.
std::wstring mod_game_name(const std::wstring& id) {
    std::string narrow;
    for (wchar_t c : id)
        narrow += c < 0x80 ? static_cast<char>(c) : '?';
    if (const games::GameInfo* g = games::game_by_id(narrow.c_str()))
        return g->name;
    return id;
}

std::wstring games_line(const ModEntry& m) {
    std::wstring line;
    for (const std::wstring& g : m.games)
        line += (line.empty() ? L"" : L", ") + mod_game_name(g);
    return line;
}

// A pill: its text in a tone's colour on that tone's tint. Tones: 0 green, 1 amber, 2 red, 3 grey, 4 muted text with a
// green icon (Official: a fact, not an alarm); `bare`: no fill (the green "Approved"). Returns its width; draws only
// with `draw`.
float pill(float x, float y, int tone, const std::wstring& text, const char* icon, bool bare, bool draw) {
    const float iconW = icon ? 16.0f : 0.0f;
    const float padX = bare ? 4.0f : 10.0f;
    const float w = std::ceil(app.canvas.measure(text, t::kBadge)) + 2 * padX + iconW + 2;
    if (draw) {
        const uint32_t bg[] = {app.c->success_bg, app.c->warning_bg, app.c->danger_bg, app.c->segment_track, 0};
        const uint32_t fg[] = {app.c->success, app.c->warning, app.c->danger, app.c->label_secondary,
                               app.c->text_muted};
        if (!bare && tone != 4)  // as every chip: its tint, the control radius, no edge
            app.canvas.fill({x, y, w, 22}, col(bg[tone]), t::kRadiusControl);
        if (icon)
            app.canvas.path(icon, {x + padX, y + 5, 12, 12}, 16, col(tone == 4 ? app.c->success : fg[tone]), 1.6f);
        app.canvas.text(text, t::kBadge, {x + padX + iconW, y, w - 2 * padX - iconW, 22}, col(fg[tone]), Align::Center);
    }
    return w;
}

void icon_tile(const Rect& r) {
    app.canvas.fill(r, col(app.c->control_bg), t::kRadiusControl);
    app.canvas.stroke(r, col(app.c->control_border), 1, t::kRadiusControl);
    const float s = std::round(r.w * 0.5f);
    app.canvas.path(kIconCube, {r.x + (r.w - s) / 2, r.y + (r.h - s) / 2, s, s}, 16, col(app.c->accent), 1.4f);
}

// Text cut from its start ("…\mods\hello") to fit `w`.
std::wstring fit_left(const std::wstring& text, const t::TypeStyle& style, float w) {
    if (app.canvas.measure(text, style) <= w)
        return text;
    std::wstring s = text;
    while (s.size() > 1 && app.canvas.measure(L"…" + s, style) > w)
        s.erase(0, 1);
    return L"…" + s;
}

// "owner/repo › path" for a GitHub link (its tree or blob and branch left out), else the link without https://.
std::wstring source_shown(const std::wstring& link) {
    std::wstring rest = link.rfind(L"https://", 0) == 0 ? link.substr(8) : link;
    const std::wstring gh = L"github.com/";
    if (rest.rfind(gh, 0) != 0)
        return rest;
    rest = rest.substr(gh.size());
    std::vector<std::wstring> parts;
    for (size_t at = 0; at <= rest.size();) {
        const size_t slash = rest.find(L'/', at);
        const std::wstring part = rest.substr(at, slash == std::wstring::npos ? std::wstring::npos : slash - at);
        if (!part.empty())
            parts.push_back(part);
        if (slash == std::wstring::npos)
            break;
        at = slash + 1;
    }
    if (parts.size() < 2)
        return rest;
    std::wstring shown = parts[0] + L"/" + parts[1];
    size_t from = 2;
    if (parts.size() > 3 && (parts[2] == L"tree" || parts[2] == L"blob")) {
        from = 4;  // and the branch; one named feature/…, bugfix/…, deprecate/… or release/… takes two parts
        static const wchar_t* kPrefixes[] = {L"feature", L"bugfix", L"deprecate", L"release", L"hotfix"};
        for (const wchar_t* p : kPrefixes)
            if (parts[3] == p && parts.size() > 4)
                from = 5;
    }
    std::wstring path;
    for (size_t k = from; k < parts.size(); ++k)
        path += (path.empty() ? L"" : L"/") + parts[k];
    return path.empty() ? shown : shown + L" › " + path;
}

// The pills a mod's row shows: what loads, in short.
struct PillSpec {
    int tone;
    std::wstring text;
    const char* icon;
    bool bare;
};

std::vector<PillSpec> row_pills(size_t i) {
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    std::vector<PillSpec> p;
    if (!m.error.empty()) {
        p.push_back({2, tr(L"Won’t load"), nullptr, false});
        return p;
    }
    if (m.patchesGameCode)  // whatever else it is: said first
        p.push_back({1, tr(L"Patches game code"), kIconWarn, false});
    if (m.experimental)  // a caution in words, no fill: the fill is kept for what patches the game
        p.push_back({1, tr(L"Experimental"), nullptr, true});
    if (m.developer) {
        p.push_back({1, tr(L"Developer folder, offline only"), nullptr, false});
        return p;
    }
    if (update_available(i))
        p.push_back({1, tr(L"Update available"), nullptr, false});
    switch (st.offline.trust) {
    case ModTrust::Official: p.push_back({4, tr(L"Official"), kIconCheck, true}); break;
    case ModTrust::FirstPartyUnsignedBuild:
        p.push_back({3, channel_named(SIM_QVFR_CHANNEL) == Channel::Nightly ? tr(L"Nightly, unsigned") : tr(L"Unsigned build"),
                     nullptr, false});
        break;
    case ModTrust::Community:
        p.push_back({0, tr(L"Approved"), kIconCheck, true});
        if (!st.facts.signatureTrusted)
            p.push_back({1, tr(L"Unsigned, offline only"), nullptr, true});
        else
            p.push_back(st.approval.online ? PillSpec{1, tr(L"Online allowed"), nullptr, false}
                                           : PillSpec{3, tr(L"Signed, offline"), nullptr, false});
        break;
    case ModTrust::Refused:
        if (st.approvable)
            p.push_back(st.approval.sha256.empty() ? PillSpec{1, tr(L"Needs approval"), nullptr, false}
                                                   : PillSpec{2, tr(L"File changed"), nullptr, false});
        else
            p.push_back({2, tr(L"Won’t load"), nullptr, false});
        break;
    }
    return p;
}

constexpr float kModRowH = 56;

// One group of the list ("Sim-QVFR's own", "Third-party"): its heading and caption, then its rows in a rounded card; each row
// opens the mod's Details.
void mod_group(Body& b, const std::wstring& title, const std::wstring& caption, const std::vector<size_t>& rows) {
    if (rows.empty())
        return;
    b.custom(t::kHeadline.lineHeight, [&](const Rect& r) {  // a section's heading, as every panel's (headline)
        app.canvas.text(title, t::kHeadline, {r.x, r.y, r.w, r.h}, col(app.c->label));
        const float tw = std::ceil(app.canvas.measure(title, t::kHeadline));
        app.canvas.text(caption, t::kSubheadline, {r.x + tw + 10, r.y, r.w - tw - 10, r.h}, col(app.c->label_muted));
        reader_text(r, title + L". " + caption, 3);
    });
    b.custom(kModRowH * static_cast<float>(rows.size()), [&](const Rect& box) {
        app.canvas.fill(box, col(app.c->group_bg), t::kRadiusGroup);
        app.canvas.stroke(box, col(app.c->card_border), 1, t::kRadiusGroup);
        for (size_t k = 0; k < rows.size(); ++k) {
            const size_t i = rows[k];
            const ModEntry& m = app.mods[i];
            const Rect row{box.x, box.y + kModRowH * static_cast<float>(k), box.w, kModRowH};
            if (pointer_in(row))
                app.canvas.fill(row.inset(1, 1), col(app.c->control_hover, 0.6f), t::kRadiusGroup - 1);
            if (k > 0)
                app.canvas.line(row.x + 12, row.y + 0.5f, row.right() - 12, row.y + 0.5f, col(app.c->separator), 1);
            // No icon: a mod's row has none of its own to show, and the same default on every row says nothing.
            // Pills and the chevron, trailing.
            const std::vector<PillSpec> pills = row_pills(i);
            float px = row.right() - 14 - 12;
            app.canvas.path(kIconChevronRight, {px, row.y + (kModRowH - 12) / 2, 12, 12}, 16, col(app.c->label_muted), 1.6f);
            px -= 10;
            std::wstring spoken;
            for (auto it = pills.rbegin(); it != pills.rend(); ++it) {
                const float w = pill(0, 0, it->tone, it->text, it->icon, it->bare, false);
                px -= w;
                pill(px, row.y + (kModRowH - 22) / 2, it->tone, it->text, it->icon, it->bare, true);
                px -= 6;
                spoken = it->text + (spoken.empty() ? L"" : L", " + spoken);
            }
            const float tx = row.x + 16, tw = std::max(40.0f, px - tx - 8);
            const std::wstring name = m.name.empty() ? m.id : m.name;
            app.canvas.text(fit(name, t::kBodyStrong, tw), t::kBodyStrong, {tx, row.y + 9, tw, 20}, col(app.c->label));
            std::wstring sub = m.error.empty() ? games_line(m) : m.error;
            if (m.error.empty() && !mod_api::first_party_mod(m.id) && !m.version.empty())
                sub += (sub.empty() ? L"" : L", ") + trf(L"v{version}", {{L"version", m.version}});
            app.canvas.text(fit(sub, t::kSubheadline, tw), t::kSubheadline, {tx, row.y + 29, tw, 17}, col(app.c->label_secondary));
            reader_text(row, name + L". " + sub + L". " + spoken);
            app.hits.push_back({static_cast<Ctl>(kModDetails0 + static_cast<int>(i)), row, -1, {}, name});
            if (focused(static_cast<Ctl>(kModDetails0 + static_cast<int>(i))))
                focus_ring(row.inset(1, 1), t::kRadiusGroup - 1);
        }
    });
}

// ---- Details ----

// The banner's tone, title and text: what the core will do with the mod, for players.
struct Banner {
    int tone;  // 0 green, 1 amber, 2 red, 3 grey
    std::wstring title, text;
};

Banner banner_of(const ModEntry& m, const ModStatus& st) {
    if (!m.error.empty())
        return {2, tr(L"Won’t load"), m.error};
    if (m.developer && st.offline.trust == ModTrust::Community)
        return {1, tr(L"Developer mode: your own build"),
                tr(L"Loads from your developer folder without approval, so each rebuild runs at the next launch. Offline "
                   L"only: it never runs while a game’s anti-cheat is active. Still a third-party mod in logs and "
                   L"reports.")};
    switch (st.offline.trust) {
    case ModTrust::Official: return {0, tr(L"Sim-QVFR’s own mod, signed by Williem3"), tr(L"It runs in every launch.")};
    case ModTrust::FirstPartyUnsignedBuild:
        return {3, tr(L"Sim-QVFR’s own mod, unsigned test build"),
                tr(L"This build isn’t signed, so the mod stays off while a game’s anti-cheat is active.")};
    case ModTrust::Community:
        if (!st.facts.signatureTrusted)
            return {1, tr(L"Third-party mod, not signed"),
                    tr(L"Not made by Sim-QVFR. You approved it, so it runs offline, but it never runs while a game’s "
                       L"anti-cheat is active.")};
        return {st.approval.online ? 1 : 3, trf(L"Third-party mod, signed by {signer}", {{L"signer", st.facts.signer}}),
                st.approval.online
                    ? tr(L"Not made by Sim-QVFR. You approved it and allowed it online: it also runs while a game’s "
                         L"anti-cheat is active, which may kick or ban you for it.")
                    : tr(L"Not made by Sim-QVFR. You approved it, so it runs offline. You can allow it online below.")};
    case ModTrust::Refused: break;
    }
    if (st.approvable && !st.approval.sha256.empty())
        return {2, tr(L"Not loading: the file changed"),
                tr(L"This mod’s file is different from the one you approved. Review the source, then approve it again to "
                   L"turn it back on.")};
    if (st.approvable)
        return {1, tr(L"Not approved yet"),
                tr(L"Not made by Sim-QVFR. It runs inside the game with the game’s access: approve it only if you trust "
                   L"who made it.")};
    return {2, tr(L"Won’t load"), widen_reason(st.offline.why)};
}

constexpr float kLabelCol = 110;

// A label/value row inside a details card: the label muted on the left, `value` paints the rest and returns its height.
float detail_row(float x, float y, float w, bool draw, bool first, const std::wstring& label,
                 const std::function<float(float vx, float vy, float vw, bool draw)>& value) {
    const float pad = 12;
    const float vh = value(x + pad + kLabelCol, y + pad, w - 2 * pad - kLabelCol, false);
    const float h = std::max(20.0f, vh) + 2 * pad;
    if (draw) {
        if (!first)
            app.canvas.line(x + pad, y + 0.5f, x + w - pad, y + 0.5f, col(app.c->separator), 1);
        app.canvas.text(label, t::kCallout, {x + pad, y + pad, kLabelCol - 8, 20}, col(app.c->label_muted));
        reader_text({x + pad, y + pad, kLabelCol - 8, 20}, label);
        value(x + pad + kLabelCol, y + pad, w - 2 * pad - kLabelCol, true);
    }
    return h;
}

// A small button inside a value (Copy, Show in Explorer): trailing at `right`, the kit's one small size (28 high).
constexpr float kSmallControlH = 28;

float small_button(Ctl id, float right, float y, const std::wstring& label, bool draw) {
    const float w = std::ceil(app.canvas.measure(label, t::kSubheadline)) + 20;
    if (draw) {
        const Rect r{right - w, y - 4, w, kSmallControlH};
        const bool over = pointer_in(r);
        Color bg = col(over ? app.c->control_hover : app.c->control_bg), fg = col(app.c->label);
        if (!(over && strong_hover(r, t::kRadiusControl, false, bg, fg))) {
            app.canvas.fill(r, bg, t::kRadiusControl);
            app.canvas.stroke(r, col(app.c->control_border), 1, t::kRadiusControl);
        }
        app.canvas.text(label, t::kSubheadline, r, fg, Align::Center);
        app.hits.push_back({id, r, -1, {}, label});
        if (focused(id))
            focus_ring(r, t::kRadiusControl);
    }
    return w;
}

// A link (accent text) with a hit.
float link_text(Ctl id, float x, float y, float w, const std::wstring& text, bool draw) {
    const std::wstring shown = fit(text, t::kCallout, w);
    const float tw = std::min(w, std::ceil(app.canvas.measure(shown, t::kCallout)));
    if (draw) {
        const Rect r{x, y, tw, 20};
        const bool over = pointer_in(r);
        app.canvas.text(shown, t::kCallout, r, link_colour(over));
        if (over)
            app.canvas.line(x, y + 17.5f, x + tw, y + 17.5f, link_colour(over), 1);
        app.hits.push_back({id, r, -1, {}, text});
        if (focused(id))
            focus_ring(r.inset(-2, -1), t::kRadiusControl);
    }
    return 20;
}

// The details' scrolled part: banner, the main card, Technical details. Height; draws with `draw`.
float details_content(size_t i, float x, float y, float w, bool draw) {
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    const bool own = mod_api::first_party_mod(m.id);
    Canvas& cv = app.canvas;
    float h = 0;
    // The banner.
    {
        const Banner bn = banner_of(m, st);
        const uint32_t bg[] = {app.c->success_bg, app.c->warning_bg, app.c->danger_bg, app.c->segment_track};
        const uint32_t fg[] = {app.c->success, app.c->warning, app.c->danger, app.c->label};
        const float tw = w - 24 - 22;
        const float th = bn.text.empty() ? 0 : cv.measure_height(bn.text, t::kCallout, tw);
        const float bh = 12 + 20 + (th > 0 ? 2 + th : 0) + 12;
        if (draw) {
            const Rect r{x, y + h, w, bh};
            cv.fill(r, col(bg[bn.tone]), t::kRadiusGroup);
            cv.stroke(r, col(fg[bn.tone], 0.35f), 1, t::kRadiusGroup);
            const char* icon = bn.tone == 0 ? kIconCheck : bn.tone == 2 ? nullptr : bn.tone == 1 ? kIconWarn : nullptr;
            const Rect ir{r.x + 12, r.y + 14, 16, 16};
            if (icon)
                cv.path(icon, ir, 16, col(fg[bn.tone]), 1.6f);
            else {
                cv.circle(ir.x + 8, ir.y + 8, 6.5f, col(fg[bn.tone]), false, 1.5f);
                if (bn.tone == 2)
                    cv.path(kIconBlock, ir, 16, col(fg[bn.tone]), 1.5f);
            }
            cv.text(bn.title, t::kBodyStrong, {r.x + 36, r.y + 12, tw, 20}, col(fg[bn.tone]));
            if (th > 0)
                cv.text(bn.text, t::kCallout, {r.x + 36, r.y + 34, tw, th + 2}, col(app.c->label), Align::Leading, false, true);
            reader_text(r, bn.title + L". " + bn.text);
        }
        h += bh + 12;
    }
    // The main card: Games, Approval, Online, Updates, Settings.
    {
        using Value = std::function<float(float, float, float, bool)>;
        std::vector<std::pair<std::wstring, Value>> rows;
        if (!m.games.empty())
            rows.push_back({tr(L"Games"), [&m](float vx, float vy, float vw, bool d) {
                                float cx = 0, cy = 0;
                                for (const std::wstring& g : m.games) {
                                    const std::wstring name = mod_game_name(g);
                                    const float pw = std::ceil(app.canvas.measure(name, t::kBadge)) + 16;
                                    if (cx > 0 && cx + pw > vw) {
                                        cx = 0;
                                        cy += 26;
                                    }
                                    if (d) {
                                        const Rect r{vx + cx, vy + cy - 1, pw, 22};
                                        app.canvas.fill(r, col(app.c->control_bg), t::kRadiusControl);  // a chip: no edge
                                        app.canvas.text(name, t::kBadge, r, col(app.c->label), Align::Center);
                                    }
                                    cx += pw + 6;
                                }
                                return cy + 20;
                            }});
        if (m.error.empty() && m.patchesGameCode)
            rows.push_back({tr(L"Game code"), [](float vx, float vy, float vw, bool d) {
                                const std::wstring text =
                                    tr(L"It changes the game’s own code, beyond what Sim-QVFR’s services do. It never runs "
                                       L"while a game’s anti-cheat is active (it can’t be allowed online), and is never "
                                       L"listed as verified.");
                                const float th = app.canvas.measure_height(text, t::kCallout, vw);
                                if (d) {
                                    const float pw = pill(vx, vy - 1, 1, tr(L"Patches game code"), kIconWarn, false, true);
                                    reader_text({vx, vy - 1, std::min(pw, vw), 22}, tr(L"Patches game code"));
                                    app.canvas.text(text, t::kCallout, {vx, vy + 28, vw, th + 2}, col(app.c->label_secondary),
                                                    Align::Leading, false, true);
                                }
                                return 28 + th;
                            }});
        if (m.error.empty() && st.approvable) {
            rows.push_back({tr(L"Approval"), [&st](float vx, float vy, float vw, bool d) {
                                const bool approved = st.offline.trust == ModTrust::Community;
                                const bool changed = !approved && !st.approval.sha256.empty();
                                const std::wstring head = approved ? tr(L"Approved for this exact file")
                                                          : changed ? tr(L"Needs approval again")
                                                                    : tr(L"Not approved");
                                const std::wstring sub =
                                    approved ? tr(L"If the file changes, it stops loading until you approve it again.")
                                    : changed ? trf(L"Approved {old}…, now {now}…", {{L"old", short_hash(st.approval.sha256)},
                                                                                     {L"now", short_hash(st.facts.sha256)}})
                                              : tr(L"It won’t run until you approve it.");
                                const t::TypeStyle& subStyle = changed ? t::kMono : t::kCallout;
                                const float sh = app.canvas.measure_height(sub, subStyle, vw);
                                if (d) {
                                    const int tone = approved ? 0 : 1;
                                    const Color c = col(tone == 0 ? app.c->success : app.c->warning);
                                    app.canvas.path(approved ? kIconCheck : kIconWarn, {vx, vy + 2, 16, 16}, 16, c, 1.6f);
                                    app.canvas.text(head, t::kBodyMedium, {vx + 22, vy, vw - 22, 20}, c);
                                    app.canvas.text(sub, subStyle, {vx, vy + 24, vw, sh + 2}, col(app.c->label_secondary),
                                                    Align::Leading, false, true);
                                }
                                return 24 + sh;
                            }});
            const int n = static_cast<int>(i);
            if (!(st.offline.trust == ModTrust::Community && !st.facts.signatureTrusted))  // else the banner says it
            rows.push_back({tr(L"Online"), [&st, &m, n](float vx, float vy, float vw, bool d) {
                                const bool approved = st.offline.trust == ModTrust::Community;
                                if (!st.facts.signatureTrusted || !approved || m.patchesGameCode) {
                                    const std::wstring text =
                                        m.patchesGameCode ? tr(L"Never runs while a game’s anti-cheat is active: it patches game code")
                                        : !st.facts.signatureTrusted ? tr(L"Never runs while a game’s anti-cheat is active")
                                                                     : tr(L"Approve it first.");
                                    const float th = app.canvas.measure_height(text, t::kBodyMedium, vw);
                                    if (d)
                                        app.canvas.text(text, t::kBodyMedium, {vx, vy, vw, th + 2}, col(app.c->label),
                                                        Align::Leading, false, true);
                                    return th;
                                }
                                const std::wstring text = st.approval.online
                                                              ? tr(L"Allowed while a game’s anti-cheat is active. It may kick or ban you.")
                                                              : tr(L"Off while a game’s anti-cheat is active.");
                                const float tw = vw - kSwitchW - 12;
                                const float th = app.canvas.measure_height(text, t::kCallout, tw);
                                if (d) {
                                    app.canvas.text(text, t::kCallout, {vx, vy, tw, th + 2}, col(app.c->label), Align::Leading,
                                                    false, true);
                                    const Rect s{vx + vw - kSwitchW, vy - 2, kSwitchW, kSwitchH};
                                    switch_track(s, st.approval.online, false, pointer_in(s) ? 1 : 0);
                                    const Ctl id = static_cast<Ctl>(kModOnline0 + n);
                                    app.hits.push_back({id, s, -1, {}, tr(L"Allow online"), st.approval.online ? 1 : 0});
                                    if (focused(id))
                                        focus_ring(s, t::kRadiusSwitch);
                                }
                                return std::max(th, kSwitchH - 4);
                            }});
        }
        if (m.error.empty() && (own || !m.updatesRepo.empty() || !m.updatesProblem.empty())) {
            const int n = static_cast<int>(i);
            rows.push_back({tr(L"Updates"), [&m, n, own](float vx, float vy, float vw, bool d) {
                                const auto it = app.modReleases.find(m.id);
                                const auto failed = app.modUpdateErrors.find(m.id);
                                const auto tooOld = app.modNeedsNewerCore.find(m.id);
                                const bool newer = update_available(static_cast<size_t>(n));
                                std::wstring folder, backupVersion;
                                const bool backup = find_mod_backup(mods_folder_path(), m.id, folder, backupVersion);
                                const std::wstring from = own ? std::wstring() : L" " + trf(L"(from {repo})", {{L"repo", m.updatesRepo}});
                                const std::wstring text =
                                    !m.updatesProblem.empty()             ? trf(L"None offered: {why}.", {{L"why", m.updatesProblem}})
                                    : newer                               ? trf(L"Version {version} is available.", {{L"version", it->second.version}}) + from
                                    : tooOld != app.modNeedsNewerCore.end() ? tooOld->second
                                    : !app.modsChecked                    ? tr(L"Not checked yet.")  // nothing here to click
                                    : failed != app.modUpdateErrors.end() ? trf(L"Couldn’t check: {why}.", {{L"why", failed->second}})
                                    : it != app.modReleases.end()         ? tr(L"Up to date.") + from
                                                                          : tr(L"None released yet.") + from;
                                if (d) {
                                    app.canvas.text(text, t::kCallout, {vx, vy, vw, 20}, col(app.c->label));
                                    float right = vx + vw;
                                    if (newer)
                                        right -= small_button(static_cast<Ctl>(kModInstall0 + n), right, vy, tr(L"Install"), true) + 6;
                                    if (backup)
                                        small_button(static_cast<Ctl>(kModRestore0 + n), right, vy,
                                                     trf(L"Go back to {version}", {{L"version", backupVersion}}), true);
                                }
                                return 20.0f;
                            }});
        }
        if (!m.settings.empty())
            rows.push_back({tr(L"Settings"), [](float vx, float vy, float vw, bool d) {
                                return link_text(kModDetailSettings, vx, vy, vw, tr(L"Open on the Game tab ›"), d);
                            }});
        if (!rows.empty()) {
            float ch = 0;
            for (size_t k = 0; k < rows.size(); ++k)
                ch += detail_row(x, 0, w, false, k == 0, rows[k].first, rows[k].second);
            if (draw) {
                const Rect r{x, y + h, w, ch};
                cv.fill(r, col(app.c->group_bg), t::kRadiusGroup);
                cv.stroke(r, col(app.c->card_border), 1, t::kRadiusGroup);
                float ry = y + h;
                for (size_t k = 0; k < rows.size(); ++k)
                    ry += detail_row(x, ry, w, true, k == 0, rows[k].first, rows[k].second);
            }
            h += ch + 12;
        }
    }
    // Technical details: open or closed.
    {
        const std::wstring head = tr(L"Technical details");
        if (draw) {  // the shared expander's look (Body::more): its label and the chevron after it in the link blue
            constexpr float kChevronW = 10, kChevronGap = 6, kInset = 8;
            const float tw = std::ceil(cv.measure(head, kButtonLabel));
            const Rect hit{x, y + h, tw + kChevronGap + kChevronW, 24};
            const Rect fill{hit.x - kInset, hit.y, hit.w + 2 * kInset, hit.h};
            if (pointer_in(hit))
                cv.fill(fill, col(app.c->control_hover), t::kRadiusControl);
            cv.text(head, kButtonLabel, {hit.x, hit.y, tw + 2, hit.h}, col(app.c->blue_text));
            cv.path(app.modDetailTech ? "M1.5 7.5L5 4l3.5 3.5" : "M1.5 4.5L5 8l3.5-3.5",
                    {hit.x + tw + kChevronGap, hit.y + (hit.h - 12) / 2, kChevronW, 12}, 10, col(app.c->blue_text), 1.5f);
            app.hits.push_back({kModDetailTech, hit, -1, {}, head, app.modDetailTech ? 1 : 0});
            if (focused(kModDetailTech))
                focus_ring(hit.inset(-2, 0), t::kRadiusControl);
        }
        h += 24 + 8;
    }
    if (app.modDetailTech) {
        using Value = std::function<float(float, float, float, bool)>;
        std::vector<std::pair<std::wstring, Value>> rows;
        std::wstring built;
        if (!m.sdk.empty())
            built = trf(L"SDK {version}", {{L"version", m.sdk}});
        if (m.abi > 0)
            built += (built.empty() ? L"" : L", ") + trf(L"ABI {abi}", {{L"abi", std::to_wstring(m.abi)}});
        if (!built.empty())
            rows.push_back({tr(L"Built with"), [built](float vx, float vy, float vw, bool d) {
                                if (d)
                                    app.canvas.text(fit(built, t::kMono, vw), t::kMono, {vx, vy, vw, 20}, col(app.c->label));
                                return 20.0f;
                            }});
        // Its layout.json: what was left out of it, or why it isn't used (the game then has the default tabs).
        if (!m.layoutError.empty() || !m.layoutNotes.empty()) {
            std::wstring text = m.layoutError.empty() ? L"" : m.layoutError + L" (the default tabs are used).";
            for (const std::wstring& n : m.layoutNotes)
                text += (text.empty() ? L"" : L"\n") + n;
            rows.push_back({tr(L"Layout"), [text](float vx, float vy, float vw, bool d) {
                                const float th = app.canvas.measure_height(text, t::kCallout, vw);
                                if (d)
                                    app.canvas.text(text, t::kCallout, {vx, vy, vw, th + 2}, col(app.c->warning),
                                                    Align::Leading, false, true);
                                return std::max(20.0f, th);
                            }});
        }
        // Its importIni (a standalone mod's own ini, read once): which file, or why the block was left out.
        if (!m.importPath.empty() || !m.importProblem.empty()) {
            const std::wstring text = m.importProblem.empty()
                                          ? trf(L"{file} in the game’s folder, once", {{L"file", m.importPath}})
                                          : m.importProblem + L".";
            const bool problem = !m.importProblem.empty();
            rows.push_back({tr(L"Settings import"), [text, problem](float vx, float vy, float vw, bool d) {
                                const float th = app.canvas.measure_height(text, t::kCallout, vw);
                                if (d)
                                    app.canvas.text(text, t::kCallout, {vx, vy, vw, th + 2},
                                                    col(problem ? app.c->warning : app.c->label), Align::Leading, false, true);
                                return std::max(20.0f, th);
                            }});
        }
        if (!st.facts.sha256.empty())
            rows.push_back({tr(L"File hash"), [&st](float vx, float vy, float vw, bool d) {
                                if (d) {
                                    const float bw = small_button(kModDetailCopy, vx + vw, vy, tr(L"Copy"), true);
                                    app.canvas.text(fit(short_hash(st.facts.sha256) + L"…", t::kMono, vw - bw - 8), t::kMono,
                                                    {vx, vy, vw - bw - 8, 20}, col(app.c->label));
                                }
                                return 20.0f;
                            }});
        rows.push_back({tr(L"Signature"), [&st](float vx, float vy, float vw, bool d) {
                            if (d)
                                app.canvas.text(fit(signed_line(st), t::kCallout, vw), t::kCallout, {vx, vy, vw, 20},
                                                col(app.c->label));
                            return 20.0f;
                        }});
        if (!m.source.empty())
            rows.push_back({tr(L"Source"), [&m](float vx, float vy, float vw, bool d) {
                                link_text(kModDetailSource, vx, vy, vw, source_shown(m.source), d);
                                if (!m.license.empty() && d)
                                    app.canvas.text(fit(m.license, t::kSubheadline, vw), t::kSubheadline, {vx, vy + 20, vw, 17},
                                                    col(app.c->label_secondary));
                                return m.license.empty() ? 20.0f : 37.0f;
                            }});
        rows.push_back({tr(L"Folder"), [&m](float vx, float vy, float vw, bool d) {
                            if (d) {
                                const float bw = small_button(kModDetailFolder, vx + vw, vy, tr(L"Show in Explorer"), true);
                                app.canvas.text(fit_left(m.folder, t::kMono, vw - bw - 8), t::kMono, {vx, vy, vw - bw - 8, 20},
                                                col(app.c->label));
                            }
                            return 20.0f;
                        }});
        float ch = 0;
        for (size_t k = 0; k < rows.size(); ++k)
            ch += detail_row(x, 0, w, false, k == 0, rows[k].first, rows[k].second);
        if (draw) {
            const Rect r{x, y + h, w, ch};
            cv.fill(r, col(app.c->group_bg), t::kRadiusGroup);
            cv.stroke(r, col(app.c->card_border), 1, t::kRadiusGroup);
            float ry = y + h;
            for (size_t k = 0; k < rows.size(); ++k)
                ry += detail_row(x, ry, w, true, k == 0, rows[k].first, rows[k].second);
        }
        h += ch;
    }
    return h;
}

}  // namespace

// A mod's Details, over the Settings panel (app.modDetail): its header, the scrolled content, and the footer's buttons.
// Only it answers while open.
void mod_details_overlay() {
    if (app.panel != PanelKind::Settings || app.modDetail < 0)
        return;
    const StrongHover clearHover;  // its buttons and links show a clear hover
    const size_t i = static_cast<size_t>(app.modDetail);
    if (i >= app.mods.size() || i >= app.modStatus.size()) {
        app.modDetail = -1;
        return;
    }
    const ModEntry& m = app.mods[i];
    const ModStatus& st = app.modStatus[i];
    Canvas& cv = app.canvas;
    const float W = cv.width(), H = cv.height();
    cv.fill({0, 0, W, H}, {0, app.dark ? 0.45f : 0.25f});
    app.hits.clear();
    app.drawnLabels.clear();  // modal, as a panel: the Settings rows under it name none of its controls
    const float w = std::min(520.0f, W - 32), pad = 20, inner = w - 2 * pad;
    const float headerH = 72, footerH = 64;
    const float contentH = details_content(i, 0, 0, inner, false);
    const float h = std::min(headerH + contentH + 16 + footerH, H - 32);
    const Rect card{std::round((W - w) / 2), std::round(std::max(16.0f, (H - h) / 2)), w, h};
    cv.fill(card, col(app.c->bg), t::kRadiusGroup);  // a sheet: the group radius, as the panel under it
    cv.stroke(card, col(app.c->field_border), 1, t::kRadiusGroup);
    // Header: the tile, the name, who made it; the close button.
    icon_tile({card.x + pad, card.y + 18, 36, 36});
    const std::wstring name = m.name.empty() ? m.id : m.name;
    cv.text(fit(name, t::kTitle3, inner - 90), t::kTitle3, {card.x + pad + 48, card.y + 17, inner - 90, 20}, col(app.c->label));
    reader_text({card.x + pad + 48, card.y + 17, inner - 90, 20}, name, 1);
    std::wstring sub = trf(L"by {author}", {{L"author", m.author.empty() ? std::wstring(tr(L"an unknown author")) : m.author}});
    if (!m.version.empty())
        sub += L", " + trf(L"v{version}", {{L"version", m.version}});
    cv.text(fit(sub, t::kSubheadline, inner - 90), t::kSubheadline, {card.x + pad + 48, card.y + 39, inner - 90, 17},
            col(app.c->label_secondary));
    const Rect close{card.right() - pad - 24, card.y + 18, 24, 24};
    if (pointer_in(close))
        cv.fill(close, col(app.c->control_hover), t::kRadiusControl);
    cv.path(kIconClose, {close.x + 5, close.y + 5, 14, 14}, 16, col(app.c->label_secondary), 1.6f);
    app.hits.push_back({kModDetailClose, close, -1, tr(L"Close (Esc)"), tr(L"Close")});
    if (focused(kModDetailClose) && app.focusOption != 1)  // option 1: its Done, a stop of its own
        focus_ring(close, t::kRadiusControl);
    // The content, scrolled.
    const Rect body{card.x + pad, card.y + headerH, inner, h - headerH - footerH - 8};
    app.modDetailScrollMax = std::max(0.0f, contentH - body.h);
    app.modDetailScroll = std::clamp(app.modDetailScroll, 0.0f, app.modDetailScrollMax);
    app.modDetailCard = card;
    cv.push_clip(body);
    const size_t firstHit = app.hits.size();
    details_content(i, body.x, body.y - app.modDetailScroll, body.w, true);
    std::vector<Hit> stops(app.hits.begin(), app.hits.end());  // its Tab order: all of it (input.cpp), the footer's below
    app.panelStopsBegin = firstHit;
    app.panelStopsEnd = stops.size();
    clip_hits_since(firstHit, body);
    cv.pop_clip();
    scroll_marks(body, app.modDetailScroll, app.modDetailScrollMax, app.c->bg, card.right() - pad / 2 - 1.5f, kScrollDetails);
    // Footer: Remove mod… leading; View source and the main button trailing.
    const float fy = card.bottom() - footerH;
    cv.line(card.x, fy + 0.5f, card.right(), fy + 0.5f, col(app.c->separator), 1);
    const float by = fy + (footerH - t::kControlHeight) / 2;
    {  // Sim-QVFR's own too: into mods\.backup (remove_mod)
        const std::wstring label = tr(L"Remove mod…");
        button(kModDetailRemove, {card.x + pad - 8, by, button_width(label), t::kControlHeight}, label, Btn::Danger);
    }
    const bool approveFirst = m.error.empty() && st.approvable && st.offline.trust != ModTrust::Community;
    const std::wstring main = approveFirst ? (st.approval.sha256.empty() ? tr(L"Approve…") : tr(L"Approve again…")) : tr(L"Done");
    float bx = card.right() - pad - button_width(main);
    button(approveFirst ? kModDetailApprove : kModDetailClose, {bx, by, button_width(main), t::kControlHeight}, main, Btn::Primary,
           nullptr, approveFirst ? -1 : 1);  // Done: the close's option 1, a Tab stop of its own after the ✕
    if (!m.source.empty()) {
        const std::wstring label = tr(L"View source");
        const float bw = button_width(label);
        bx -= bw + 8;
        const Rect r{bx, by, bw, t::kControlHeight};
        button(kModDetailSource, r, label, Btn::Secondary);  // edged (controls.cpp)
    }
    for (size_t k = 0; k < app.hits.size(); ++k)  // the footer's buttons, drawn after the content's clip
        if (app.hits[k].id == kModDetailRemove || app.hits[k].id == kModDetailApprove || app.hits[k].id == kModDetailSource ||
            (app.hits[k].id == kModDetailClose && app.hits[k].r.y >= fy))
            stops.push_back(app.hits[k]);
    app.panelStops = std::move(stops);
}

void open_mod_details(size_t i) {
    app.modDetail = static_cast<int>(i);
    app.modDetailScroll = 0;
    const ModStatus& st = app.modStatus[i];
    // Open when there is nothing to act on; closed while the mod needs the user (its banner and buttons come first).
    app.modDetailTech = st.offline.trust != ModTrust::Refused;
    app.focus = kModDetailClose;
    app.focusOption = -1;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

void close_mod_details() {
    if (app.modDetail < 0)
        return;
    const int i = app.modDetail;
    app.modDetail = -1;
    app.focus = static_cast<Ctl>(kModDetails0 + i);
    app.focusOption = -1;
    InvalidateRect(app.hwnd, nullptr, FALSE);
}

namespace {

// The details' own buttons (mods_press).
bool details_press(Ctl id) {
    if (app.modDetail < 0 || static_cast<size_t>(app.modDetail) >= app.mods.size())
        return false;
    const size_t i = static_cast<size_t>(app.modDetail);
    const ModEntry& m = app.mods[i];
    switch (id) {
    case kModDetailClose: close_mod_details(); return true;
    case kModDetailTech:
        app.modDetailTech = !app.modDetailTech;
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return true;
    case kModDetailCopy:
        if (i < app.modStatus.size()) {
            const std::string& sha = app.modStatus[i].facts.sha256;
            copy_text(std::wstring(sha.begin(), sha.end()));
        }
        return true;
    case kModDetailFolder: ShellExecuteW(app.hwnd, L"explore", m.folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return true;
    case kModDetailSource: mods_press(static_cast<Ctl>(kModSource0 + static_cast<int>(i)), -1); return true;
    case kModDetailRemove:
        close_mod_details();  // the list changes under it
        remove_mod(i);
        return true;
    case kModDetailApprove: approve(i); return true;
    case kModDetailSettings: {
        // The Game tab of a game it covers.
        // The Game tab, of a game it covers when the shown one isn't.
        const std::wstring shown = games::wide_id(games::launcher_game());
        const bool covers = std::any_of(m.games.begin(), m.games.end(),
                                        [&](const std::wstring& g) { return _wcsicmp(g.c_str(), shown.c_str()) == 0; });
        int index = -1;
        if (!covers && !m.games.empty()) {
            std::size_t count = 0;
            const games::GameInfo* const* all = games::all_games(count);
            for (std::size_t k = 0; k < count; ++k)
                if (_wcsicmp(games::wide_id(*all[k]).c_str(), m.games.front().c_str()) == 0)
                    index = static_cast<int>(k);
        }
        app.modDetail = -1;
        close_panel();
        if (index >= 0)
            select_game(index);
        activate(kPage, static_cast<int>(Pane::Game));
        return true;
    }
    default: return false;
    }
}

}  // namespace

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

namespace {

// A running game reads its mods' settings from its launch's copy of the ini (runtime.ini's live_ini), not the
// launcher's: mod `id`'s values (as the launcher's ini now holds them) copied there, so a change on the card reaches the
// drive, as the headset menu's does (it writes both). Only the values that differ; nothing while no game runs.
void push_mod_live(const std::wstring& id) {
    const std::wstring running = running_live_ini(runtime_info_path());
    if (running.empty() || _wcsicmp(running.c_str(), app.ini.c_str()) == 0)
        return;
    for (const ModEntry& m : app.mods)
        if (m.id == id && !m.settings.empty())
            mod_api::write_mod_values(running, m.id, m.settings, mod_values(app.ini, m.id, m.settings));
}

// A PNG of a mod's folder (its game's icon, a settings image) decoded once (WIC) into premultiplied BGRA for
// Canvas::image; empty when it can't be (or is larger than kModImageSide).
struct Icon {
    std::vector<uint32_t> pixels;
    int w = 0, h = 0;
};
const Icon& mod_icon(const std::wstring& path) {
    static std::map<std::wstring, Icon> cache;
    const auto it = cache.find(path);
    if (it != cache.end())
        return it->second;
    Icon& icon = cache[path];
    static const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);  // the window's thread, once
    (void)com;
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                                  &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > kModImageSide ||
        h > kModImageSide || FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom)))
        return icon;
    std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size() * 4),
                                     reinterpret_cast<BYTE*>(pixels.data()))))
        return icon;
    icon.pixels = std::move(pixels);
    icon.w = static_cast<int>(w);
    icon.h = static_cast<int>(h);
    return icon;
}

Ctl setting_ctl(size_t mod, size_t k) {
    return static_cast<Ctl>(kModSetting0 + static_cast<int>(mod) * kModSettingsMax + static_cast<int>(k));
}

// The hits a control just pushed (`id`'s) show its tooltip.
void tip_hits(Ctl id, const std::wstring& tip) {
    if (tip.empty())
        return;
    for (Hit& h : app.hits)
        if (h.id == id && h.tip.empty())
            h.tip = tip;
}

// A setting greyed out by its enable_if: its label and its value dimmed, and what it waits for.
void disabled_row(Body& b, const ModSetting& s, const std::wstring& value, const std::wstring& why) {
    const std::wstring desc = why.empty() ? s.help : (s.help.empty() ? why : s.help + L" " + why);
    const float vw = std::ceil(app.canvas.measure(value, t::kValue)) + 2;
    b.trailing(
        s.label, desc, vw, 20,
        [value](const Rect& r) { app.canvas.text(value, t::kValue, r, col(app.c->label_muted), Align::Trailing); },
        s.label + L": " + value + L". " + desc);
}

// One card's worth of a mod's settings: the entries of section `section` (its index; -1: those before the first section),
// each shown and usable as its show_if and enable_if say. A section closed at first ("collapsed") keeps them behind More.
void settings_rows(Body& b, size_t i, int section);

void settings_rows_of(Body& b, size_t i, int section) {
    const ModEntry& m = app.mods[i];
    const ModValues values = mod_values(app.ini, m.id, m.settings);
    const bool running = game_running();
    const OwnHelpOnly ownHelp;  // no Sim-QVFR help icon on a label of theirs
    for (size_t k = 0; k < m.settings.size() && k < static_cast<size_t>(kModSettingsMax); ++k) {
        const ModSetting& s = m.settings[k];
        if (s.kind == ModSetting::Kind::Section || s.section != section || !mod_setting_shown(m.settings, k, values))
            continue;
        const Ctl id = setting_ctl(i, k);
        const OwnTip ownTip(s.label, s.tooltip);  // its tooltip as the ⓘ after its label
        const bool enabled = mod_setting_enabled(m.settings, k, values);
        const std::wstring why = enabled ? std::wstring()
                                         : trf(L"Available when {condition}.",
                                               {{L"condition", mod_condition_text(s.enableIf.any() || s.section < 0
                                                                                      ? s.enableIf
                                                                                      : m.settings[static_cast<size_t>(s.section)].enableIf,
                                                                                  m.settings)}});
        const std::string value = s.has_value() ? values.at(s.key) : std::string();
        switch (s.kind) {
        case ModSetting::Kind::Section: break;
        case ModSetting::Kind::Toggle:
            b.toggle(id, s.label, value == "1", enabled ? s.help : (s.help.empty() ? why : s.help + L" " + why), !enabled,
                     Applies::NextLaunch);
            break;
        case ModSetting::Kind::Choice:
        case ModSetting::Kind::Preset: {
            int selected = 0;
            std::vector<std::wstring> items;
            for (const ModOption& o : s.options)
                items.push_back(o.label);
            if (s.kind == ModSetting::Kind::Preset) {
                // Its options, then Custom: chosen when the values match none of them (as Overview's profiles).
                const int chosen = mod_preset_selected(s, values);
                items.push_back(tr(L"Custom"));
                selected = chosen >= 0 ? chosen : static_cast<int>(s.options.size());
            } else {
                for (size_t o = 0; o < s.options.size(); ++o)
                    if (s.options[o].value == value)
                        selected = static_cast<int>(o);
            }
            if (!enabled) {
                disabled_row(b, s, items[static_cast<size_t>(selected)], why);
                break;
            }
            // Up to four fit a segmented control; a choice of 5 to 8 is a pop-up button (mod_choice_items lists them).
            if (s.kind == ModSetting::Kind::Choice && items.size() > 4)
                b.popup(id, s.label, items[static_cast<size_t>(selected)], items);
            else
                b.segments(id, s.label, items, selected);
            if (!s.help.empty())
                b.note(s.help);
            break;
        }
        case ModSetting::Kind::Slider: {
            const size_t n = i * kModSettingsMax + k;
            double v = 0;
            mod_slider_value(value, s, v);
            const int pos = std::clamp(static_cast<int>(std::llround((v - s.min) / s.step)), 0, s.steps());
            if (!enabled) {
                disabled_row(b, s, widen(value) + s.unit, why);
                break;
            }
            // Being dragged: the drag's position stands (it is written as it moves).
            if (n < app.modSliders.size() && !(app.dragging == id && app.modSliders[n] >= 0)) {
                app.modSliders[n] = pos;
                app.modSlidersWritten[n] = pos;
            }
            const int shownPos = n < app.modSliders.size() ? app.modSliders[n] : pos;
            SliderSpec spec{id, s.label, shownPos, L""};
            spec.text = widen(mod_number_text(s.min + shownPos * s.step, s)) + s.unit;
            b.slider(spec);
            if (!s.help.empty())
                b.note(s.help);
            break;
        }
        case ModSetting::Kind::Number:
            // Its value on a button: a click opens a field to type the exact number in.
            if (!enabled) {
                disabled_row(b, s, widen(value) + s.unit, why);
                break;
            }
            b.action(s.label, s.help, id, widen(value) + s.unit);
            break;
        case ModSetting::Kind::Text:
            if (s.status) {
                // The mod's live line (status.json), read again while the launcher runs; from the last run when the
                // game isn't running.
                const auto it = m.status.find(s.key);
                std::wstring line = it != m.status.end() && !it->second.empty() ? it->second : std::wstring();
                if (line.empty())
                    line = running ? tr(L"Waiting for the mod…") : tr(L"Shows while the game runs");
                else if (!running)
                    line += L" " + std::wstring(tr(L"(last run)"));
                b.row(s.label, s.text.empty() ? s.help : s.text, line);
            } else if (!s.label.empty()) {
                b.row(s.label, s.text, L"");
            } else {
                b.note(s.text);
            }
            break;
        case ModSetting::Kind::Image: {
            const std::wstring path = mod_image_path(m.folder, s.image);
            const Icon* ic = path.empty() ? nullptr : &mod_icon(path);
            if (!ic || ic->w <= 0) {
                b.note(trf(L"{file} can’t be shown (a PNG of up to 512 KB and 1024 × 1024 in the mod’s folder).",
                           {{L"file", s.image}}));
                break;
            }
            // At its own size or smaller: the card's width, kModImageShownH high.
            const float scale = std::min({1.0f, b.width() / static_cast<float>(ic->w), kModImageShownH / static_cast<float>(ic->h)});
            const float w = std::floor(ic->w * scale), h = std::floor(ic->h * scale);
            const std::wstring spoken = s.help.empty() ? s.label : s.label + L". " + s.help;
            b.custom(h, [ic, w, h, spoken](const Rect& r) {
                app.canvas.image({r.x, r.y, w, h}, ic->pixels, ic->w, ic->h, std::hash<const void*>{}(ic));
                reader_text({r.x, r.y, w, h}, spoken);
            });
            if (!s.help.empty())
                b.note(s.help);
            break;
        }
        }
        if (b.drawing())
            tip_hits(id, s.tooltip);
    }
}

void settings_rows(Body& b, size_t i, int section) {
    const ModEntry& m = app.mods[i];
    if (section >= 0 && static_cast<size_t>(section) < m.settings.size()) {
        const ModSetting& head = m.settings[static_cast<size_t>(section)];
        if (!head.help.empty())
            b.note(head.help);
        if (head.collapsed) {
            std::vector<std::wstring> labels;
            for (const ModSetting& s : m.settings)
                if (s.section == section && s.kind != ModSetting::Kind::Section)
                    labels.push_back(s.label);
            b.more(head.label, labels, [i, section](Body& inner) { settings_rows_of(inner, i, section); });
            return;
        }
    }
    settings_rows_of(b, i, section);
}

// The number of mod `i`'s entry `k`: a field for the exact value (the main button writes it, on its step and range).
void edit_number(size_t i, size_t k) {
    const ModEntry& m = app.mods[i];
    const ModSetting& s = m.settings[k];
    Sheet sh;
    sh.title = s.label;
    char step[32];
    std::snprintf(step, sizeof step, "%g", s.step);
    sh.text = (s.help.empty() ? L"" : s.help + L"\n\n") +
              trf(L"From {min} to {max}, in steps of {step}.",
                  {{L"min", widen(mod_number_text(s.min, s)) + s.unit},
                   {L"max", widen(mod_number_text(s.max, s)) + s.unit},
                   {L"step", widen(step) + s.unit}});
    sh.field = true;
    sh.fieldLabel = s.label;
    sh.fieldText = widen(mod_setting_value(app.ini, m.id, s));
    sh.buttons = {tr(L"Cancel"), tr(L"Set")};
    const std::wstring id = m.id;
    const std::string key = s.key;
    sh.done = [id, key](int button, const std::wstring& text) {
        if (button != 1)
            return;
        for (const ModEntry& mod : app.mods) {
            if (mod.id != id)
                continue;
            for (const ModSetting& setting : mod.settings) {
                if (setting.key != key || setting.kind != ModSetting::Kind::Number)
                    continue;
                std::string narrow;
                for (wchar_t c : text)
                    if (c != L' ')
                        narrow += c == L',' ? '.' : c < 0x80 ? static_cast<char>(c) : '?';
                if (!write_mod_setting(app.ini, id, setting, narrow))
                    notify(tr(L"Not set"), trf(L"“{text}” isn’t a number.", {{L"text", text}}));
                else
                    push_mod_live(id);
                InvalidateRect(app.hwnd, nullptr, FALSE);
                return;
            }
        }
    };
    open_sheet(std::move(sh));
}

// The slider a mod setting control is, or null.
const ModSetting* slider_of(Ctl id, size_t& mod, size_t& n) {
    if (id < kModSetting0 || id > kModSettingLast)
        return nullptr;
    n = static_cast<size_t>(id - kModSetting0);
    mod = n / kModSettingsMax;
    const size_t k = n % kModSettingsMax;
    if (mod >= app.mods.size() || k >= app.mods[mod].settings.size() || n >= app.modSliders.size())
        return nullptr;
    const ModSetting& s = app.mods[mod].settings[k];
    return s.kind == ModSetting::Kind::Slider ? &s : nullptr;
}

}  // namespace

int* mod_slider_value(Ctl id) {
    size_t mod = 0, n = 0;
    const ModSetting* s = slider_of(id, mod, n);
    if (!s)
        return nullptr;
    if (app.modSliders[n] < 0) {  // not drawn yet: from the ini
        double v = 0;
        mod_slider_value(mod_setting_value(app.ini, app.mods[mod].id, *s), *s, v);
        app.modSliders[n] = app.modSlidersWritten[n] =
            std::clamp(static_cast<int>(std::llround((v - s->min) / s->step)), 0, s->steps());
    }
    return &app.modSliders[n];
}

Range mod_slider_range(Ctl id) {
    size_t mod = 0, n = 0;
    const ModSetting* s = slider_of(id, mod, n);
    return {0, s ? s->steps() : 0};
}

int mod_choice_items(Ctl id, std::vector<std::wstring>& items) {
    if (id < kModSetting0 || id > kModSettingLast)
        return -1;
    const size_t n = static_cast<size_t>(id - kModSetting0), mod = n / kModSettingsMax, k = n % kModSettingsMax;
    if (mod >= app.mods.size() || k >= app.mods[mod].settings.size())
        return -1;
    const ModSetting& s = app.mods[mod].settings[k];
    if (s.kind != ModSetting::Kind::Choice)
        return -1;
    const std::string value = mod_setting_value(app.ini, app.mods[mod].id, s);
    int selected = 0;
    items.clear();
    for (size_t o = 0; o < s.options.size(); ++o) {
        items.push_back(s.options[o].label);
        if (s.options[o].value == value)
            selected = static_cast<int>(o);
    }
    return selected;
}

void mods_sliders_flush() {
    for (size_t mod = 0; mod < app.mods.size(); ++mod)
        for (size_t k = 0; k < app.mods[mod].settings.size() && k < static_cast<size_t>(kModSettingsMax); ++k) {
            const ModSetting& s = app.mods[mod].settings[k];
            const size_t n = mod * kModSettingsMax + k;
            if (s.kind != ModSetting::Kind::Slider || n >= app.modSliders.size() || app.modSliders[n] < 0 ||
                app.modSliders[n] == app.modSlidersWritten[n])
                continue;
            const int pos = std::clamp(app.modSliders[n], 0, s.steps());
            if (write_mod_setting(app.ini, app.mods[mod].id, s, mod_number_text(s.min + pos * s.step, s))) {
                app.modSlidersWritten[n] = pos;
                push_mod_live(app.mods[mod].id);
            }
        }
}

bool mods_press(Ctl id, int option) {
    if (details_press(id))
        return true;
    if (id == kModsReload) {
        mods_refresh();
        return true;
    }
    if (id == kGoStable) {
        start_go_previous();
        return true;
    }
    if (id == kImportSettings) {
        start_import_settings();
        return true;
    }
    if (id == kModsOpenFolder) {
        const std::wstring folder = mods_folder_path();
        std::error_code ec;
        fs::create_directories(folder, ec);
        ShellExecuteW(app.hwnd, L"explore", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return true;
    }
    if (id == kModsAdd) {
        wchar_t path[MAX_PATH] = {};
        OPENFILENAMEW ofn{sizeof(ofn)};
        ofn.hwndOwner = app.hwnd;
        ofn.lpstrFilter = L"Sim-QVFR mod (*.zip)\0*.zip\0";
        ofn.lpstrFile = path;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrTitle = tr(L"Choose a mod’s zip");
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn))
            start_mod_add(path);
        return true;
    }
    if (id == kModsCheck) {
        start_mods_check();
        read_games_index();  // More games from Sim-QVFR too
        return true;
    }
    if (id >= kModInstall0 && id <= kModInstallLast) {
        const size_t i = static_cast<size_t>(id - kModInstall0);
        if (i < app.mods.size())
            start_mod_install(i, false);
        return true;
    }
    if (id >= kModRestore0 && id <= kModRestoreLast) {
        const size_t i = static_cast<size_t>(id - kModRestore0);
        if (i < app.mods.size())
            start_mod_install(i, true);
        return true;
    }
    if (id >= kModSource0 && id <= kModSourceLast) {
        const size_t i = static_cast<size_t>(id - kModSource0);
        std::string link;
        if (i < app.mods.size())
            for (wchar_t c : app.mods[i].source)
                link += c < 0x80 ? static_cast<char>(c) : ' ';
        if (!link.empty() && valid_source_link(link))
            ShellExecuteW(app.hwnd, L"open", app.mods[i].source.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return true;
    }
    if (id >= kModDetails0 && id <= kModDetailsLast) {
        const size_t i = static_cast<size_t>(id - kModDetails0);
        if (i < app.mods.size() && i < app.modStatus.size())
            open_mod_details(i);
        return true;
    }
    if (id >= kModRemove0 && id <= kModRemoveLast) {
        const size_t i = static_cast<size_t>(id - kModRemove0);
        if (i < app.mods.size())
            remove_mod(i);
        return true;
    }
    if (id >= kModApprove0 && id <= kModApproveLast) {
        const size_t i = static_cast<size_t>(id - kModApprove0);
        if (i < app.mods.size() && i < app.modStatus.size())
            approve(i);
        return true;
    }
    if (id >= kModOnline0 && id <= kModOnlineLast) {
        const size_t i = static_cast<size_t>(id - kModOnline0);
        if (i < app.mods.size() && i < app.modStatus.size())
            allow_online(i);
        return true;
    }
    if (id >= kModSetting0 && id <= kModSettingLast) {
        const int n = id - kModSetting0;
        const size_t i = static_cast<size_t>(n / kModSettingsMax), k = static_cast<size_t>(n % kModSettingsMax);
        if (i >= app.mods.size() || k >= app.mods[i].settings.size())
            return true;
        const ModEntry& m = app.mods[i];
        const ModSetting& s = m.settings[k];
        if (s.kind == ModSetting::Kind::Section)  // a card's title: nothing to press
            return true;
        // Hidden or greyed out by its conditions: nothing to do.
        const ModValues values = mod_values(app.ini, m.id, m.settings);
        if (!mod_setting_shown(m.settings, k, values) || !mod_setting_enabled(m.settings, k, values))
            return true;
        std::string value;
        switch (s.kind) {
        case ModSetting::Kind::Slider: return true;  // dragged or keyed: slider_value and changed() write it
        case ModSetting::Kind::Number: edit_number(i, k); return true;
        case ModSetting::Kind::Preset:
            if (option >= 0 && option < static_cast<int>(s.options.size()))  // Custom (after them) sets nothing
                if (apply_mod_preset(app.ini, m.id, m.settings, s, static_cast<size_t>(option)))
                    push_mod_live(m.id);
            InvalidateRect(app.hwnd, nullptr, FALSE);
            return true;
        case ModSetting::Kind::Toggle: value = values.at(s.key) == "1" ? "0" : "1"; break;
        case ModSetting::Kind::Choice:
            if (option < 0 && s.options.size() > 4) {  // its pop-up button: the list opens (choose() picks one)
                open_popup(id);
                return true;
            }
            if (option < 0 || option >= static_cast<int>(s.options.size()))
                return true;
            value = s.options[static_cast<size_t>(option)].value;
            break;
        default: return true;
        }
        if (write_mod_setting(app.ini, m.id, s, value))
            push_mod_live(m.id);
        InvalidateRect(app.hwnd, nullptr, FALSE);
        return true;
    }
    return false;
}

// The Settings panel (the rail's Settings button): the app's own settings, not a game's. Its Mods section lists every
// installed mod, whichever games it covers.
float settings_pane(float x, float y, float w, bool draw) {
    ensure_read();
    Body b(x, y, w, draw);
    // Header: "Mods" and what approval means; Rescan, Open the folder, Check for updates, Add mod… trailing.
    const std::wstring title = tr(L"Mods");
    const std::wstring intro = tr(L"Mods from anyone other than Sim-QVFR stay off until you approve them.");
    const std::vector<Body::ButtonSpec> tools = {{kModsReload, tr(L"Rescan"), Btn::Secondary, kIconReset},
                                                 {kModsOpenFolder, tr(L"Open the folder"), Btn::Secondary, kIconFolder},
                                                 {kModsCheck, tr(L"Check for updates"), Btn::Secondary},
                                                 {kModsAdd, tr(L"Add mod…"), Btn::Primary, kIconPlus}};
    float toolsW = 0;
    for (const Body::ButtonSpec& s : tools)
        toolsW += button_width(s.label) + (s.icon ? 24.0f : 0.0f) + (toolsW > 0 ? 6.0f : 0.0f);
    const float titleW = std::ceil(app.canvas.measure(title, t::kHeadline));
    const bool oneLine = w - toolsW >= titleW + 16;  // the buttons on the title's line, else on their own under it
    // Under the title, the buttons in rows that stop at the panel's edge (a longer language): a button that doesn't fit
    // starts the next row, each row after the first aligned right.
    std::vector<Rect> places;
    {
        float bx = oneLine ? w - toolsW : 0, by = oneLine ? 0 : t::kControlHeight + 8;
        size_t rowStart = 0;
        const auto align_right = [&](size_t from) {
            if (from == 0 || from >= places.size())
                return;
            const float shift = w - places.back().right();
            for (size_t k = from; k < places.size(); ++k)
                places[k].x += shift;
        };
        for (const Body::ButtonSpec& s : tools) {
            const float bw = button_width(s.label) + (s.icon ? 24.0f : 0.0f);
            if (!oneLine && bx > 0 && bx + bw > w) {
                align_right(rowStart);
                rowStart = places.size();
                bx = 0;
                by += t::kControlHeight + 6;
            }
            places.push_back({bx, by, bw, t::kControlHeight});
            bx += bw + 6;
        }
        align_right(rowStart);
    }
    const float introH = app.canvas.measure_height(intro, t::kCallout, w);
    const float lineH = t::kControlHeight;
    const float buttonsB = places.empty() ? lineH : places.back().bottom();
    const float headH = std::max(lineH, buttonsB) + 2 + introH;
    b.custom(headH, [&](const Rect& r) {
        app.canvas.text(title, t::kHeadline, {r.x, r.y, w, lineH}, col(app.c->label));
        reader_text({r.x, r.y, titleW, lineH}, title, 2);
        for (size_t k = 0; k < tools.size(); ++k) {
            const Body::ButtonSpec& s = tools[k];
            const Rect br{r.x + places[k].x, r.y + places[k].y, places[k].w, places[k].h};
            button(s.id, br, s.label, s.style, s.icon);  // a secondary one edged (controls.cpp)
        }
        const float iy = r.y + std::max(lineH, buttonsB) + 2;
        app.canvas.text(intro, t::kCallout, {r.x, iy, w, introH + 2}, col(app.c->label_secondary), Align::Leading, false, true);
        reader_text({r.x, iy, w, introH}, intro);
    });
    if (app.modsBusy)
        b.note(tr(L"Working…"));
    else if (!app.modsMessage.empty()) {
        // Wrapped, in its tone's colour: a refusal says why in full.
        const uint32_t tones[] = {app.c->success, app.c->warning, app.c->danger, app.c->label_secondary};
        const uint32_t tone = tones[std::clamp(app.modsTone, 0, 3)];
        const std::wstring message = app.modsMessage;
        const float mh = app.canvas.measure_height(message, t::kCallout, w);
        b.custom(mh, [message, mh, tone](const Rect& r) {
            app.canvas.text(message, t::kCallout, {r.x, r.y, r.w, mh + 2}, col(tone), Align::Leading, false, true);
            reader_text(r, message);
        });
    }
    // Built in (Sim-QVFR's own), then third-party.
    std::vector<size_t> own, others, developer;
    for (size_t i = 0; i < app.mods.size() && i < app.modStatus.size(); ++i)
        (app.mods[i].developer                 ? developer
         : mod_api::first_party_mod(app.mods[i].id) ? own
                                                    : others)
            .push_back(i);
    std::wstring ownCaption;
    if (!own.empty()) {
        const ModEntry& first = app.mods[own.front()];
        if (!first.version.empty())
            ownCaption = trf(L"v{version}", {{L"version", first.version}});
        if (!first.sdk.empty())
            ownCaption += (ownCaption.empty() ? L"" : L", ") + trf(L"SDK {version}", {{L"version", first.sdk}});
    }
    mod_group(b, tr(L"Sim-QVFR’s own"), ownCaption, own);
    mod_group(b, tr(L"Third-party"), tr(L"Not made by Sim-QVFR"), others);
    more_games_group(b);  // Sim-QVFR's own mods not installed (game_picker_ui.cpp)
    if (!app.modsDeveloperFolder.empty()) {  // developer mode on: always said, even with no mod in the folder yet
        const std::wstring label = trf(L"Developer mode is on: mods in {folder} load without approval, offline only.",
                                       {{L"folder", app.modsDeveloperFolder}});
        const uint32_t tone = app.c->warning;
        const float lh = app.canvas.measure_height(label, t::kCallout, w);
        b.custom(lh, [label, lh, tone](const Rect& r) {
            app.canvas.text(label, t::kCallout, {r.x, r.y, r.w, lh + 2}, col(tone), Align::Leading, false, true);
            reader_text(r, label);
        });
        mod_group(b, tr(L"Developer folder"), tr(L"Your own builds"), developer);
    }
    // The games in the rail and their colours (Games in the rail, once on the Game tab). Each section as the mods' are:
    // its heading, its rows in a card.
    b.boxed(tr(L"Games in the rail"), [](Body& in) { games_card().body(in); });
    // The launcher's language (lang.h; [launcher] language): Windows' language, English, or a lang\ file; it applies at
    // once. Here with the app's other settings (it was in About).
    b.boxed(tr(L"Language"), [](Body& in) {
        std::vector<std::wstring> names;
        const int selected = language_items(names);
        const std::wstring value = names[static_cast<size_t>(std::clamp(selected, 0, static_cast<int>(names.size()) - 1))];
        // As wide as the language shown (at least 160): its description gets the rest (its menu shows every name whole).
        in.popup_help(kLanguage, tr(L"Launcher language"), value, names,
                      tr(L"The launcher’s and the headset menu’s text; it changes in a running game too. Translations are "
                         L"files in the lang folder; a line not translated yet shows in English."),
                      popup_width(&value, 1, 160));
    });
    // The clean mirror for OBS, recording and streaming: its own panel (pane_streaming.cpp).
    b.boxed(tr(L"Streaming"), [](Body& in) {
        in.action(tr(L"Streaming mirror"), streaming_summary(), kStreamingOpen, tr(L"Open…"));
    });
    // The launcher's window and the system tray (tray.cpp).
    b.boxed(tr(L"System tray"), [](Body& in) {
        in.toggle(kCloseToTray, tr(L"Close to tray"), app.s.closeToTray,
                  tr(L"Closing or minimizing the window keeps the launcher running in the tray."));
        in.toggle(kTrayOnGameStart, tr(L"Hide to tray when a game starts"), app.s.trayOnGameStart,
                  tr(L"The window goes to the tray once Launch has started the game."));
    });
    // Focus as its own layer moved to each game's Game tab, the Composer card (pane_games.cpp): a per-game choice.
    // Settings from an older Sim-QVFR in another folder (an install beside a portable 1.2; settings_upgrade_ui.cpp).
    b.boxed(tr(L"Earlier settings"), [](Body& in) {
        in.action(tr(L"Import from Sim-QVFR 1.2"),
                  tr(L"Brings the settings, saved profiles and each game’s own settings over from an earlier Sim-QVFR’s "
                     L"folder. What is here now is backed up first."),
                  kImportSettings, tr(L"Import…"));
    });
    // The way back to the release before this one (update_install.cpp start_go_previous).
    b.boxed(tr(L"Previous release"), [](Body& in) {
        in.action(tr(L"Go back to the previous release"),
                  app.installing ? app.installProgress.step
                                 : tr(L"Installs the Sim-QVFR release before this one over it, from GitHub. About’s Go "
                                      L"back undoes it."),
                  kGoStable, tr(L"Go back…"));
    });
    // The drop zone: a zip dropped anywhere on the window adds it; a click chooses one. Room under it to the end.
    b.custom(56 + t::kSpace4, [](const Rect& whole) {
        const Rect r{whole.x, whole.y, whole.w, 56};
        const bool over = pointer_in(r);
        if (over)
            app.canvas.fill(r, col(app.c->control_hover, 0.5f), t::kRadiusControl);
        // One dashed rounded outline, closed at its corners.
        app.canvas.stroke_dashed(r, col(over ? app.c->accent : app.c->control_border), 1, t::kRadiusControl, 4, 4);
        const std::wstring text = tr(L"Drop a mod’s .zip anywhere in this window to add it");
        const float tw = std::ceil(app.canvas.measure(text, t::kCallout));
        const float x0 = r.x + (r.w - tw - 22) / 2;
        app.canvas.path(kIconUpload, {x0, r.y + (r.h - 14) / 2, 14, 14}, 16, col(app.c->label_secondary), 1.5f);
        app.canvas.text(text, t::kCallout, {x0 + 22, r.y, tw + 2, r.h}, col(app.c->label_secondary));
        app.hits.push_back({kModsAdd, r, -1, {}, text});
    });
    return b.height();
}


bool mod_game_listed(const games::GameInfo& game) {
    const games::ModGame* mg = games::mod_game(&game);
    if (!mg)
        return false;
    ensure_read();
    return mod_listed(app.mods, mg->modId, mg->folder);
}

bool mod_game_approved(const games::GameInfo& game) {
    const games::ModGame* mg = games::mod_game(&game);
    if (!mg)
        return false;
    ensure_read();
    for (size_t i = 0; i < app.mods.size() && i < app.modStatus.size(); ++i)
        if (_wcsicmp(app.mods[i].id.c_str(), mg->modId.c_str()) == 0 &&
            _wcsicmp(app.mods[i].folder.c_str(), mg->folder.c_str()) == 0)
            return app.mods[i].error.empty() && app.modStatus[i].offline.trust != mod_api::ModTrust::Refused;
    return false;
}

bool shown_game_experimental() {
    ensure_read();
    const std::wstring game = games::wide_id(games::launcher_game());
    for (const ModEntry& m : app.mods)
        if (m.error.empty() && m.experimental &&
            std::any_of(m.games.begin(), m.games.end(), [&](const std::wstring& g) { return _wcsicmp(g.c_str(), game.c_str()) == 0; }))
            return true;
    return false;
}

bool mod_game_card(Card& card) {
    const games::GameInfo& game = games::launcher_game();
    const games::ModGame* mg = games::mod_game(&game);
    if (!mg)
        return false;
    ensure_read();
    size_t index = app.mods.size();
    for (size_t i = 0; i < app.mods.size(); ++i)
        if (_wcsicmp(app.mods[i].id.c_str(), mg->modId.c_str()) == 0 &&
            _wcsicmp(app.mods[i].folder.c_str(), mg->folder.c_str()) == 0)
            index = i;
    card = Card{Tab::Game, game.name};
    const std::wstring icon = mg->icon;
    card.body = [index, icon, name = std::wstring(game.name)](Body& b) {
        if (index >= app.mods.size()) {
            b.note(tr(L"Its mod isn’t in the mods list any more: Rescan in Settings."));
            return;
        }
        const ModEntry& m = app.mods[index];
        std::wstring by = trf(L"Mod by {author}", {{L"author", m.author.empty() ? std::wstring(tr(L"an unknown author")) : m.author}});
        if (!m.version.empty())
            by += L", v" + m.version;
        const std::wstring what = trf(L"{game} comes to Sim-QVFR through the mod {mod}. Problems with it go to its author.",
                                      {{L"game", name}, {L"mod", m.name}});
        const Icon* ic = icon.empty() ? nullptr : &mod_icon(icon);
        const float iconS = ic && ic->w > 0 ? 56.0f : 0.0f;
        const float textW = b.width() - (iconS > 0 ? iconS + 14 : 0);
        const float whatH = app.canvas.measure_height(what, t::kCallout, textW);
        const float h = std::max(iconS, 22 + 6 + whatH);
        b.custom(h, [ic, iconS, by, what, whatH, textW](const Rect& r) {
            if (iconS > 0)
                app.canvas.image({r.x, r.y, iconS, iconS}, ic->pixels, ic->w, ic->h, std::hash<const void*>{}(ic));
            const float tx = r.x + (iconS > 0 ? iconS + 14 : 0);
            app.canvas.text(by, t::kBodyStrong, {tx, r.y, textW, 22}, col(app.c->label));
            app.canvas.text(what, t::kCallout, {tx, r.y + 28, textW, whatH + 2}, col(app.c->label_secondary), Align::Leading,
                            false, true);
            reader_text(r, by + L". " + what);
        });
        const ModStatus* st = index < app.modStatus.size() ? &app.modStatus[index] : nullptr;
        if (st && st->offline.trust == mod_api::ModTrust::Refused)
            b.note(tr(L"It doesn’t run until you approve it in Settings > Mods."));
        if (m.patchesGameCode)
            b.chip(1, tr(L"Patches game code: offline only, never while an anti-cheat runs"));
        if (m.experimental)
            b.chip(1, tr(L"Experimental"));
        if (!m.source.empty())
            b.action(tr(L"Source code"), m.source + (m.license.empty() ? L"" : L" (" + m.license + L")"),
                     static_cast<Ctl>(kModSource0 + static_cast<int>(index)), tr(L"View source"));
    };
    return true;
}

namespace {

// The mod (its index in app.mods) that adds the shown game, or app.mods.size().
size_t shown_game_mod() {
    const games::ModGame* mg = games::mod_game(&games::launcher_game());
    if (!mg)
        return app.mods.size();
    ensure_read();
    for (size_t i = 0; i < app.mods.size(); ++i)
        if (_wcsicmp(app.mods[i].id.c_str(), mg->modId.c_str()) == 0 && _wcsicmp(app.mods[i].folder.c_str(), mg->folder.c_str()) == 0)
            return i;
    return app.mods.size();
}

// A mod's section (`section`; -1: its entries before the first) as a card of its own; `from`: headed "From <mod>" (a
// game the mod doesn't add).
Card section_card(size_t i, int section, Tab tab, bool from) {
    const ModEntry& m = app.mods[i];
    // Its title: the section's label, its first line whose it is; the entries before any section: "From <mod>".
    const std::wstring from_ = trf(L"From {mod}", {{L"mod", m.name}});
    const std::wstring title = section >= 0 ? m.settings[static_cast<size_t>(section)].label : from_;
    Card c{tab, title, Applies::NextLaunch};
    const bool line = from && section >= 0;
    c.body = [i, section, line, from_](Body& b) {
        if (line)
            b.chip(3, from_);
        if (i < app.mods.size())
            settings_rows(b, i, section);
    };
    return c;
}

// The sections of every mod covering the shown game whose "tab" is `tab` (their entries before the first section: the
// Game tab), each a card "From <mod>"; `skip`: the mod whose layout already places its own sections.
void mod_section_cards(Tab tab, size_t skip, std::vector<Card>& out) {
    ensure_read();
    const int want = tab == Tab::Picture ? 0 : tab == Tab::Headset ? 1 : 2;  // ModSetting::tab
    const std::wstring game = games::wide_id(games::launcher_game());
    for (size_t i = 0; i < app.mods.size(); ++i) {
        const ModEntry& m = app.mods[i];
        if (i == skip || (m.settings.empty() && m.settingsError.empty()) ||
            std::none_of(m.games.begin(), m.games.end(),
                         [&](const std::wstring& g) { return _wcsicmp(g.c_str(), game.c_str()) == 0; }))
            continue;
        if (!m.settingsError.empty()) {  // its settings.json can't be used: said where its settings would be
            if (tab == Tab::Game) {
                Card c{Tab::Game, trf(L"From {mod}", {{L"mod", m.name}})};
                const std::wstring why = m.settingsError;
                c.body = [why](Body& b) { b.note(why); };
                out.push_back(std::move(c));
            }
            continue;
        }
        const bool loose = std::any_of(m.settings.begin(), m.settings.end(), [](const ModSetting& s) {
            return s.section < 0 && s.kind != ModSetting::Kind::Section;
        });
        if (loose && tab == Tab::Game)
            out.push_back(section_card(i, -1, tab, true));
        for (size_t k = 0; k < m.settings.size(); ++k)
            if (m.settings[k].kind == ModSetting::Kind::Section && m.settings[k].tab == want)
                out.push_back(section_card(i, static_cast<int>(k), tab, true));
    }
}

}  // namespace

const ModPage* layout_page(Tab tab, bool& custom) {
    custom = false;
    const size_t i = shown_game_mod();
    if (i >= app.mods.size() || app.mods[i].pages.empty() || !app.mods[i].error.empty())
        return nullptr;
    custom = true;
    const size_t slot = tab == Tab::Picture   ? 0
                        : tab == Tab::Headset ? 1
                        : tab == Tab::ModTab3 ? 2
                        : tab == Tab::ModTab4 ? 3
                        : tab == Tab::ModTab5 ? 4
                                              : 99;
    return slot < app.mods[i].pages.size() ? &app.mods[i].pages[slot] : nullptr;
}

bool shown_game_issue_target(ModIssueTarget& t, bool& community) {
    community = false;
    const size_t i = shown_game_mod();
    if (i >= app.mods.size())
        return false;
    const ModEntry& m = app.mods[i];
    community = !mod_api::first_party_mod(m.id);
    t.repo = m.issuesRepo;
    t.form = m.issuesTemplate;
    t.fields = m.issuesFields;
    t.modId = m.id;
    t.modName = m.name;
    t.modVersion = m.version;
    t.game = games::launcher_game().name;
    t.source = m.source;
    return !t.repo.empty();
}

std::vector<Card> tab_cards(Tab tab) {
    std::vector<Card> cards;
    const size_t owner = shown_game_mod();
    bool custom = false;
    const ModPage* page = layout_page(tab, custom);
    // The Game tab: Sim-QVFR's own on every game, a game a mod adds led by its mod's card.
    if (tab == Tab::Game) {
        if (Card own; external_start_card(own))  // a game another program starts: how it starts, first
            cards.push_back(std::move(own));
        if (Card own; mod_game_card(own))
            cards.push_back(std::move(own));
        for (const CoreCardId& c : kCoreCards)
            if (c.page == 2 && std::string_view(c.id) == "openxr_layers")
                mod_section_cards(tab, custom ? owner : app.mods.size(), cards);  // the mods' cards before the layers
            else if (Card card; c.page == 2 && game_core_card(c.id, card))
                cards.push_back(std::move(card));
        if (Card card; game_core_card("openxr_layers", card))
            cards.push_back(std::move(card));
        return cards;
    }
    const auto core = [&](const std::string& id, Card& out) {
        return picture_core_card(id, out) || headset_core_card(id, out);
    };
    if (!custom) {  // today's tabs
        if (tab != Tab::Picture && tab != Tab::Headset)
            return cards;
        const int want = tab == Tab::Picture ? 0 : 1;
        for (const CoreCardId& c : kCoreCards)
            if (Card card; c.page == want && core(c.id, card))
                cards.push_back(std::move(card));
        mod_section_cards(tab, app.mods.size(), cards);
        return cards;
    }
    if (!page)
        return cards;
    // A mod's own tab: a community mod's card first on its first, then its layout's cards in order. Every card on it
    // carries this tab's mark (its shape and colour), whichever tab a core card comes from, so the mark keeps meaning
    // the tab it is on.
    if (tab == Tab::Picture && owner < app.mods.size() && !mod_api::first_party_mod(app.mods[owner].id))
        if (Card own; mod_game_card(own)) {
            own.section = tab;
            cards.push_back(std::move(own));
        }
    for (const ModCardRef& ref : page->cards) {
        if (ref.core) {
            if (Card card; core(ref.id, card)) {
                card.section = tab;
                cards.push_back(std::move(card));
            }
            continue;
        }
        const ModEntry& m = app.mods[owner];
        for (size_t k = 0; k < m.settings.size(); ++k)
            if (m.settings[k].kind == ModSetting::Kind::Section && m.settings[k].sectionId == ref.id)
                cards.push_back(section_card(owner, static_cast<int>(k), tab, false));
    }
    mod_section_cards(tab, owner, cards);  // other mods' sections for this tab
    return cards;
}

}  // namespace simqvfr::launcher::ui::win
