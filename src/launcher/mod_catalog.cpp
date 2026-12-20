#include "mod_catalog.h"

#include "update_check.h"

#include <cstdio>
#include <cmath>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#include <windows.h>

#include "../json.h"
#include "../text.h"
#include "../games/game.h"
#include "core_cards.h"

namespace simqvfr::launcher {

namespace fs = std::filesystem;

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring ascii_wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// A shown text: at most `max` characters, no control characters.
std::wstring shown(const std::string& s, size_t max) {
    std::wstring w = widen(s);
    w.erase(std::remove_if(w.begin(), w.end(), [](wchar_t c) { return c < 0x20; }), w.end());
    if (w.size() > max)
        w.resize(max);
    return w;
}

bool read_file(const fs::path& path, std::string& text) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || fs::file_size(path, ec) > 256 * 1024)
        return false;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream s;
    s << in.rdbuf();
    text = s.str();
    return true;
}

}  // namespace

bool valid_source_link(const std::string& url) { return mod_api::valid_source_link(url); }

bool parse_mod_manifest(const std::string& text, ModEntry& mod, std::wstring& error) {
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Type::Object) {
        error = L"mod.json isn't valid JSON";
        return false;
    }
    const std::string id = root.string_at("id");
    if (!valid_mod_name(id, true)) {
        error = L"mod.json's id isn't a name a mod can have (a-z, 0-9, _ and -, up to 32)";
        return false;
    }
    if (!mod.id.empty() && _wcsicmp(mod.id.c_str(), ascii_wide(id).c_str()) != 0) {
        error = L"mod.json's id isn't its folder's name";
        return false;
    }
    mod.id = ascii_wide(id);
    const std::string dll = root.string_at("dll");
    const bool plainName = !dll.empty() && dll.size() <= 64 && dll.find_first_of("\\/:") == std::string::npos &&
                           dll.find("..") == std::string::npos && dll.size() > 4 &&
                           _stricmp(dll.c_str() + dll.size() - 4, ".dll") == 0;
    if (!plainName) {
        error = L"mod.json's dll isn't a file name ending .dll";
        return false;
    }
    mod.dll = widen(dll);
    mod.name = shown(root.string_at("name"), 60);
    if (mod.name.empty())
        mod.name = mod.id;
    mod.author = shown(root.string_at("author"), 60);
    mod.version = shown(root.string_at("version"), 24);
    // Every community mod is open source: its code public, linked here (and, later, its updates checked there).
    const std::string source = root.string_at("source");
    mod.source = valid_source_link(source) ? ascii_wide(source) : std::wstring();
    mod.license = shown(root.string_at("license"), 40);
    mod.sdk = shown(root.string_at("sdk"), 32);
    // Where its issues go (a bad block: left out, the source's repository and a plain issue then).
    mod.issuesRepo = github_repo_of(mod.source);
    mod.issuesTemplate.clear();
    mod.issuesFields.clear();
    mod.issuesBlock = false;
    if (const json::Value* issues = root.find("issues"); issues && issues->type == json::Value::Type::Object) {
        mod.issuesBlock = true;
        if (const std::wstring repo = updates_repo(issues->string_at("repo")); !repo.empty())
            mod.issuesRepo = repo;
        const std::string form = issues->string_at("template");
        const bool plain = form.size() > 4 && form.size() <= 64 && form.find_first_of("/\\:?&#%") == std::string::npos &&
                           form.find("..") == std::string::npos &&
                           (form.ends_with(".yml") || form.ends_with(".yaml") || form.ends_with(".md"));
        if (plain)
            mod.issuesTemplate = form;
        if (const json::Value* fields = issues->find("fields"); fields && fields->type == json::Value::Type::Object)
            for (const auto& [ours, theirs] : fields->members)
                if (theirs.type == json::Value::Type::String && valid_mod_name(ours, false) && !theirs.text.empty() &&
                    theirs.text.size() <= 64 &&
                    theirs.text.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
                        std::string::npos && mod.issuesFields.size() < 16)
                    mod.issuesFields[ours] = theirs.text;
    }
    mod.minSimQvfr = shown(root.string_at("minSimQvfr"), 32);
    if (!mod.minSimQvfr.empty() && !known_version(mod.minSimQvfr)) {
        error = L"mod.json's minSimQvfr isn't a version (\"1.2.4\", \"1.2.4-nightly.20261126\")";
        return false;
    }
    const json::Value* patches = root.find("patchesGameCode");
    mod.patchesGameCode = patches && patches->type == json::Value::Type::Bool && patches->boolean;
    if (patches && patches->type != json::Value::Type::Bool) {
        error = L"mod.json's patchesGameCode isn't true or false";
        return false;
    }
    // A marker only, never a reason to refuse the manifest.
    const json::Value* experimental = root.find("experimental");
    mod.experimental = experimental && experimental->type == json::Value::Type::Bool && experimental->boolean;
    mod.abi = 0;
    if (const json::Value* abi = root.find("abi"); abi && abi->type == json::Value::Type::Number &&
                                                   abi->text.size() <= 4 && abi->text.find_first_not_of("0123456789") == std::string::npos)
        mod.abi = std::atoi(abi->text.c_str());
    if (!mod_api::first_party_mod(mod.id) && (mod.source.empty() || mod.license.empty())) {
        error = mod.source.empty() ? L"mod.json has no \"source\" link (https) to the mod's source code: Sim-QVFR mods must be open source"
                                   : L"mod.json has no \"license\" for its source code";
        return false;
    }
    // Its own releases (a community mod): a bad block is left out, said in the Updates row, and the mod still loads.
    mod.updatesRepo.clear();
    mod.updatesAsset.clear();
    mod.updatesProblem.clear();
    mod.updatesPrerelease = false;
    if (const json::Value* updates = root.find("updates"); updates && !mod_api::first_party_mod(mod.id)) {
        if (updates->type != json::Value::Type::Object) {
            mod.updatesProblem = L"its mod.json's \"updates\" isn't an object";
        } else {
            const std::wstring repo = updates_repo(updates->string_at("repo"));
            const std::string asset = updates->string_at("asset");
            if (repo.empty())
                mod.updatesProblem = L"its mod.json's updates.repo isn't a GitHub repository (\"owner/name\")";
            else if (!valid_updates_asset(asset))
                mod.updatesProblem = L"its mod.json's updates.asset isn't a zip's name with one * for the version";
            else {
                mod.updatesRepo = repo;
                mod.updatesAsset = ascii_wide(asset);
                const json::Value* pre = updates->find("prerelease");
                mod.updatesPrerelease = pre && pre->boolean;
            }
        }
    }
    // A standalone mod's own ini to import the player's values from (a bad block: left out, said in Technical details).
    mod.importPath.clear();
    mod.importProblem.clear();
    mod.importMap.clear();
    if (const json::Value* import = root.find("importIni")) {
        const std::wstring path = import->type == json::Value::Type::Object ? shown(import->string_at("path"), 160)
                                                                             : std::wstring();
        const json::Value* map = import->type == json::Value::Type::Object ? import->find("map") : nullptr;
        const bool relative = !path.empty() && path.find(L':') == std::wstring::npos && path.find(L"..") == std::wstring::npos &&
                              path[0] != L'\\' && path[0] != L'/';
        if (!relative) {
            mod.importProblem = L"its mod.json's importIni.path isn't a file under the game's folder";
        } else if (!map || map->type != json::Value::Type::Object || map->members.empty() ||
                   map->members.size() > kModImportMax) {
            mod.importProblem = L"its mod.json's importIni.map isn't 1 to " + std::to_wstring(kModImportMax) +
                                L" \"<section>.<key>\": \"<setting>\" pairs";
        } else {
            for (const auto& [from, to] : map->members) {
                const size_t dot = from.rfind('.');
                if (to.type != json::Value::Type::String || !valid_mod_name(to.text, false) || dot == std::string::npos ||
                    dot == 0 || dot + 1 == from.size() || from.size() > 128 ||
                    std::any_of(from.begin(), from.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == '[' || c == ']' || c == '='; })) {
                    mod.importProblem = L"its mod.json's importIni.map has an entry that isn't \"<section>.<key>\": \"<setting>\"";
                    mod.importMap.clear();
                    break;
                }
                mod.importMap.emplace_back(from, to.text);
            }
            if (!mod.importMap.empty())
                mod.importPath = path;
        }
    }
    mod.games.clear();
    if (const json::Value* games = root.find("games"); games && games->type == json::Value::Type::Array)
        for (const json::Value& g : games->items)
            if (g.type == json::Value::Type::Object && valid_mod_name(g.string_at("id"), true))
                mod.games.push_back(ascii_wide(g.string_at("id")));
    return true;
}

std::wstring updates_repo(const std::string& textIn) {
    std::string text = textIn;
    const std::string prefix = "https://github.com/";
    if (text.size() > prefix.size() && _strnicmp(text.c_str(), prefix.c_str(), prefix.size()) == 0)
        text = text.substr(prefix.size());
    while (!text.empty() && text.back() == '/')
        text.pop_back();
    const size_t slash = text.find('/');
    if (slash == std::string::npos || slash == 0 || slash > 39 || text.size() - slash - 1 == 0 ||
        text.size() - slash - 1 > 100 || text.find('/', slash + 1) != std::string::npos || text.find("..") != std::string::npos)
        return {};
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                        (i > slash && (c == '.' || c == '_')) || i == slash;
        if (!ok)
            return {};
    }
    return ascii_wide(text);
}

bool valid_updates_asset(const std::string& p) {
    if (p.size() < 6 || p.size() > 100 || std::count(p.begin(), p.end(), '*') != 1 ||
        _stricmp(p.c_str() + p.size() - 4, ".zip") != 0 || p.find("..") != std::string::npos)
        return false;
    for (char c : p)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '.' || c == '*'))
            return false;
    return true;
}

bool parse_mod_layout(const std::string& text, const std::vector<ModSetting>& settings, std::vector<ModPage>& pages,
                      std::vector<std::wstring>& notes, std::wstring& error) {
    pages.clear();
    notes.clear();
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Type::Object) {
        error = L"layout.json isn't valid JSON";
        return false;
    }
    const json::Value* list = root.find("pages");
    if (!list || list->type != json::Value::Type::Array || list->items.empty() ||
        list->items.size() > static_cast<size_t>(kModPagesMax)) {
        error = L"layout.json needs \"pages\": 1 to " + std::to_wstring(kModPagesMax) + L" tabs";
        return false;
    }
    for (const json::Value& p : list->items) {
        ModPage page;
        page.id = p.type == json::Value::Type::Object ? p.string_at("id") : std::string();
        if (!valid_mod_name(page.id, false)) {
            error = L"a tab of layout.json has no id (a-z, 0-9 and _, up to 32)";
            pages.clear();
            return false;
        }
        for (const ModPage& other : pages)
            if (other.id == page.id) {
                error = L"two tabs of layout.json have the id " + ascii_wide(page.id);
                pages.clear();
                return false;
            }
        page.label = shown(p.string_at("label"), kModPageLabel);
        if (page.label.empty()) {
            error = L"the tab " + ascii_wide(page.id) + L" has no label";
            pages.clear();
            return false;
        }
        // Its mark: a shape and a colour of the launcher's (default: one of each, by its place).
        static const char* const kIcons[] = {"square", "circle", "diamond", "ring"};
        static const char* const kColors[] = {"blue", "red", "green", "orange", "yellow"};
        static const int kDefaultIcon[] = {0, 1, 2, 3, 2}, kDefaultColor[] = {0, 1, 2, 3, 4};
        const size_t place = std::min(pages.size(), std::size(kDefaultIcon) - 1);
        page.icon = kDefaultIcon[place];
        page.color = kDefaultColor[place];
        const std::string icon = p.string_at("icon"), color = p.string_at("color");
        for (int k = 0; k < static_cast<int>(std::size(kIcons)); ++k)
            if (icon == kIcons[k])
                page.icon = k;
        for (int k = 0; k < static_cast<int>(std::size(kColors)); ++k)
            if (color == kColors[k])
                page.color = k;
        if (!icon.empty() && std::none_of(std::begin(kIcons), std::end(kIcons), [&](const char* k) { return icon == k; }))
            notes.push_back(L"the tab " + ascii_wide(page.id) + L"'s icon isn't square, circle, diamond or ring: its default");
        if (!color.empty() && std::none_of(std::begin(kColors), std::end(kColors), [&](const char* k) { return color == k; }))
            notes.push_back(L"the tab " + ascii_wide(page.id) + L"'s color isn't blue, red, green, orange or yellow: its default");
        const json::Value* cards = p.find("cards");
        if (!cards || cards->type != json::Value::Type::Array) {
            error = L"the tab " + ascii_wide(page.id) + L" has no \"cards\" list";
            pages.clear();
            return false;
        }
        for (const json::Value& c : cards->items) {
            if (page.cards.size() >= static_cast<size_t>(kModPageCards)) {
                notes.push_back(L"the tab " + ascii_wide(page.id) + L" has more than " + std::to_wstring(kModPageCards) +
                                L" cards: the rest are left out");
                break;
            }
            ModCardRef ref;
            const std::string core = c.type == json::Value::Type::Object ? c.string_at("core") : std::string();
            const std::string mod = c.type == json::Value::Type::Object ? c.string_at("mod") : std::string();
            if (core.empty() == mod.empty()) {
                notes.push_back(L"a card of the tab " + ascii_wide(page.id) + L" names neither one \"core\" nor one \"mod\" card: left out");
                continue;
            }
            ref.core = !core.empty();
            ref.id = ref.core ? core : mod;
            const std::wstring name = (ref.core ? L"core:" : L"mod:") + widen(ref.id);
            if (ref.core && !known_core_card(ref.id.c_str())) {
                notes.push_back(L"no card " + name + L" (unknown id): left out");
                continue;
            }
            bool gameTab = false;
            for (const CoreCardId& k : kCoreCards)
                gameTab |= ref.core && k.page == 2 && ref.id == k.id;
            if (gameTab) {
                notes.push_back(name + L" is on the Game tab, which stays Sim-QVFR's own: left out");
                continue;
            }
            if (!ref.core && std::none_of(settings.begin(), settings.end(), [&](const ModSetting& s) {
                    return s.kind == ModSetting::Kind::Section && s.sectionId == ref.id;
                })) {
                notes.push_back(L"no section with the id " + widen(ref.id) + L" in settings.json: " + name + L" left out");
                continue;
            }
            bool twice = false;
            for (const ModPage& other : pages)
                twice |= std::find(other.cards.begin(), other.cards.end(), ref) != other.cards.end();
            twice |= std::find(page.cards.begin(), page.cards.end(), ref) != page.cards.end();
            if (twice) {
                notes.push_back(name + L" is placed twice: the second left out");
                continue;
            }
            page.cards.push_back(ref);
        }
        pages.push_back(std::move(page));
    }
    return true;
}

std::vector<ModPage> default_layout() {
    std::vector<ModPage> pages(2);
    pages[0] = {"picture", L"Picture", 0, 0, {}};
    pages[1] = {"headset", L"Headset", 1, 1, {}};
    for (const CoreCardId& c : kCoreCards)
        if (c.page < 2)
            pages[static_cast<size_t>(c.page)].cards.push_back({true, c.id});
    return pages;
}

std::wstring github_repo_of(const std::wstring& link) {
    const std::wstring prefix = L"https://github.com/";
    if (link.size() <= prefix.size() || _wcsnicmp(link.c_str(), prefix.c_str(), prefix.size()) != 0)
        return {};
    const std::wstring rest = link.substr(prefix.size());
    const size_t a = rest.find(L'/');
    if (a == std::wstring::npos || a == 0)
        return {};
    const size_t b = rest.find(L'/', a + 1);
    std::string repo;
    for (wchar_t c : rest.substr(0, b == std::wstring::npos ? std::wstring::npos : b))
        repo += c < 0x80 ? static_cast<char>(c) : '?';
    return updates_repo(repo);  // the same rules as an "updates" repository
}

bool mod_listed(const std::vector<ModEntry>& mods, const std::wstring& id, const std::wstring& folder) {
    for (const ModEntry& m : mods)
        if (_wcsicmp(m.id.c_str(), id.c_str()) == 0 && _wcsicmp(m.folder.c_str(), folder.c_str()) == 0)
            return true;
    // scan_mods stops at kModsMax, the games and the core don't: a mod past it is there while its mod.json is.
    std::error_code ec;
    return mods.size() >= static_cast<size_t>(kModsMax) && fs::is_regular_file(fs::path(folder) / L"mod.json", ec);
}

std::vector<ModEntry> scan_mods(const std::wstring& modsFolder) {
    std::vector<ModEntry> mods;
    std::error_code ec;
    if (modsFolder.empty() || !fs::is_directory(fs::symlink_status(modsFolder, ec)))
        return mods;
    for (fs::directory_iterator it(modsFolder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        if (!it->is_directory(e) || it->is_symlink(e) ||
            (GetFileAttributesW(it->path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
            continue;
        const fs::path manifest = it->path() / L"mod.json";
        std::string text;
        if (!read_file(manifest, text))
            continue;
        ModEntry mod;
        mod.folder = it->path().wstring();
        mod.id = it->path().filename().wstring();
        if (!parse_mod_manifest(text, mod, mod.error)) {
            if (mod.name.empty())
                mod.name = mod.id;
        } else {
            mod.dllPath = (it->path() / mod.dll).wstring();
            if (read_file(it->path() / L"settings.json", text))
                parse_mod_settings(text, mod.settings, mod.settingsError);
            refresh_mod_status(mod);
            if (read_file(it->path() / L"layout.json", text) &&
                !parse_mod_layout(text, mod.settings, mod.pages, mod.layoutNotes, mod.layoutError))
                mod.pages.clear();
        }
        mods.push_back(std::move(mod));
    }
    std::sort(mods.begin(), mods.end(), [](const ModEntry& a, const ModEntry& b) { return a.id < b.id; });
    if (mods.size() > static_cast<size_t>(kModsMax))
        mods.resize(static_cast<size_t>(kModsMax));
    return mods;
}

ModStatus mod_status(const ModEntry& mod, const std::wstring& ini, bool coreOfficial) {
    ModStatus st;
    if (!mod.error.empty() || mod.dllPath.empty())
        return st;
    st.facts = mod_api::read_mod_facts(mod.dllPath);
    st.approval = mod_api::read_mod_approval(ini, mod.id);
    mod_api::TrustInput in;
    in.mod = st.facts;
    in.approval = st.approval;
    in.coreOfficial = coreOfficial;
    in.firstPartyPath = !mod.developer && mod_api::first_party_mod(mod.id) &&
                        (mod_api::shipped_by_package(mod.dllPath, st.facts.sha256) ||
                         mod_api::recorded_first_party_update(ini, mod.id, st.facts.sha256));
    in.developerFolder = mod.developer;
    in.patchesGameCode = mod.patchesGameCode;
    in.firstPartyId = mod_api::first_party_mod(mod.id);
    in.modAddedGame = std::any_of(mod.games.begin(), mod.games.end(), [](const std::wstring& g) {
        const games::GameInfo* info = games::game_by_id(simqvfr::narrow(g).c_str());
        return info && games::mod_game(info) != nullptr;
    });
    st.offline = mod_api::decide_mod_trust(in);
    // Online as the core judges it (mod_loader.cpp): its mod.json readable, no code in its folder by anyone else.
    in.onlineLaunch = true;
    const std::wstring folder = std::filesystem::path(mod.dllPath).parent_path().wstring();
    in.manifestUnreadable = !mod_api::read_manifest_flags(folder).readable;
    // The other code in its folder, signatures checked: not for a developer-folder mod (never online anyway; its build
    // folder may hold many files, and this runs on the UI thread at every refresh).
    if (!mod.developer)
        in.foreignCompanion = simqvfr::narrow(mod_api::foreign_companion_dll(
            mod.dllPath, st.facts.signatureTrusted ? st.facts.thumbprint : std::wstring()));
    st.online = mod_api::decide_mod_trust(in);
    // Third-party: neither official nor this build's own (the approval is what decides).
    mod_api::TrustInput bare = in;
    bare.approval = {};
    bare.onlineLaunch = false;
    const mod_api::ModTrust without = mod_api::decide_mod_trust(bare).trust;
    st.approvable = !st.facts.sha256.empty() && without == mod_api::ModTrust::Refused;
    return st;
}

bool ModEntry::wants_status() const {
    return std::any_of(settings.begin(), settings.end(),
                       [](const ModSetting& s) { return s.kind == ModSetting::Kind::Text && s.status; });
}

bool parse_mod_status(const std::string& text, std::map<std::string, std::wstring>& lines) {
    lines.clear();
    json::Value root;
    if (text.size() > kModStatusBytes || !json::parse(text, root) || root.type != json::Value::Type::Object)
        return false;
    const json::Value* status = root.find("status");
    if (!status || status->type != json::Value::Type::Object)
        return false;
    for (const auto& [key, value] : status->members)
        if (valid_mod_name(key, false) && value.type == json::Value::Type::String && lines.size() < 64)
            lines[key] = shown(value.text, kModStatusLine);
    return true;
}

bool refresh_mod_status(ModEntry& mod) {
    if (mod.folder.empty() || !mod.wants_status())
        return false;
    const fs::path path = fs::path(mod.folder) / L"status.json";
    WIN32_FILE_ATTRIBUTE_DATA a{};
    uint64_t stamp = 0;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) && !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        stamp = (static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
    if (stamp == mod.statusStamp)
        return false;
    mod.statusStamp = stamp;
    std::map<std::string, std::wstring> lines;
    std::string text;
    if (stamp != 0 && read_file(path, text) && text.size() <= kModStatusBytes)
        parse_mod_status(text, lines);
    if (lines == mod.status)
        return false;
    mod.status = std::move(lines);
    return true;
}

std::wstring mod_image_path(const std::wstring& folder, const std::wstring& file) {
    if (folder.empty() || file.size() <= 4 || file.size() > 64 || file.find_first_of(L"\\/:") != std::wstring::npos ||
        file.find(L"..") != std::wstring::npos || _wcsicmp(file.c_str() + file.size() - 4, L".png") != 0)
        return {};
    const fs::path path = fs::path(folder) / file;
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(path, ec)) || fs::file_size(path, ec) > kModImageBytes || ec)
        return {};
    return path.wstring();
}

// ---- Settings import (mod.json "importIni") ----

namespace {

std::wstring import_key(const ModEntry& mod) { return mod.id + L"_imported"; }

const ModSetting* setting_by_key(const ModEntry& mod, const std::string& key) {
    for (const ModSetting& s : mod.settings)
        if (s.key == key)
            return &s;
    return nullptr;
}

// An ini value as GetPrivateProfileString reads it; false when the key isn't there.
bool ini_value(const std::wstring& file, const std::wstring& section, const std::wstring& key, std::wstring& value) {
    wchar_t buffer[512] = {};
    const wchar_t* missing = L"\x1f<none>\x1f";
    GetPrivateProfileStringW(section.c_str(), key.c_str(), missing, buffer, static_cast<DWORD>(std::size(buffer)), file.c_str());
    if (std::wcscmp(buffer, missing) == 0)
        return false;
    value = buffer;
    return true;
}

std::wstring trimmed(std::wstring s) {
    const auto blank = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'"'; };
    while (!s.empty() && blank(s.back()))
        s.pop_back();
    size_t a = 0;
    while (a < s.size() && blank(s[a]))
        ++a;
    return s.substr(a);
}

}  // namespace

bool mod_import_due(const std::wstring& ini, const ModEntry& mod) {
    if (mod.importPath.empty() || mod.importMap.empty())
        return false;
    if (GetPrivateProfileIntW(L"mods", import_key(mod).c_str(), 0, ini.c_str()) != 1)
        return true;
    const std::wstring section = L"mod_" + mod.id;
    std::wstring value;
    for (const auto& [from, key] : mod.importMap)
        if (ini_value(ini, section, ascii_wide(key), value))
            return false;  // the player's values are there: imported, or set since
    return true;
}

bool mod_import_value(const ModSetting& s, const std::wstring& textIn, std::string& value) {
    const std::wstring text = trimmed(textIn);
    if (text.empty())
        return false;
    switch (s.kind) {
    case ModSetting::Kind::Toggle:
        for (const wchar_t* on : {L"1", L"true", L"on", L"yes"})
            if (_wcsicmp(text.c_str(), on) == 0) {
                value = "1";
                return true;
            }
        for (const wchar_t* off : {L"0", L"false", L"off", L"no"})
            if (_wcsicmp(text.c_str(), off) == 0) {
                value = "0";
                return true;
            }
        return false;
    case ModSetting::Kind::Choice:
        for (const ModOption& o : s.options)
            if (_wcsicmp(text.c_str(), ascii_wide(o.value).c_str()) == 0 || _wcsicmp(text.c_str(), o.label.c_str()) == 0) {
                value = o.value;
                return true;
            }
        return false;
    case ModSetting::Kind::Slider:
    case ModSetting::Kind::Number: {
        wchar_t* end = nullptr;
        const double v = std::wcstod(text.c_str(), &end);
        if (end == text.c_str() || *end != L'\0' || !std::isfinite(v) || v < s.min - 1e-9 || v > s.max + 1e-9)
            return false;
        value = mod_number_text(v, s);  // on its step, as the card writes it
        return true;
    }
    default: return false;
    }
}

std::vector<std::wstring> import_mod_ini(const std::wstring& ini, const ModEntry& mod, const std::wstring& gameFolder) {
    std::vector<std::wstring> lines;
    if (!mod_import_due(ini, mod) || gameFolder.empty())
        return lines;
    const std::wstring file = (fs::path(gameFolder) / mod.importPath).wstring();
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
        lines.push_back(L"import: " + mod.id + L": " + file + L" not found, nothing imported");
        return lines;
    }
    int imported = 0;
    for (const auto& [from, key] : mod.importMap) {
        const size_t dot = from.rfind('.');
        const std::wstring section = widen(from.substr(0, dot)), name = widen(from.substr(dot + 1));
        const std::wstring where = widen(from) + L" -> " + ascii_wide(key);
        const ModSetting* s = setting_by_key(mod, key);
        std::wstring text;
        std::string value;
        if (!s || !s->has_value())
            lines.push_back(L"import: " + mod.id + L": " + where + L" skipped (no toggle, choice, slider or number " +
                            ascii_wide(key) + L" in settings.json)");
        else if (!ini_value(file, section, name, text))
            lines.push_back(L"import: " + mod.id + L": " + where + L" skipped (not in the file)");
        else if (!mod_import_value(*s, text, value))
            lines.push_back(L"import: " + mod.id + L": " + where + L" skipped (\"" + text + L"\" isn't a value it takes)");
        else if (!write_mod_setting(ini, mod.id, *s, value))
            lines.push_back(L"import: " + mod.id + L": " + where + L" not written to sim-qvfr.ini");
        else
            ++imported;
    }
    WritePrivateProfileStringW(L"mods", import_key(mod).c_str(), L"1", ini.c_str());
    lines.insert(lines.begin(), L"import: " + mod.id + L": " + std::to_wstring(imported) + L" of " +
                                    std::to_wstring(mod.importMap.size()) + L" settings from " + file +
                                    L" (that file left as it is)");
    return lines;
}

}  // namespace simqvfr::launcher
