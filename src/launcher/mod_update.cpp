#include "mod_update.h"

#include <algorithm>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <vector>

#include <windows.h>
#include <winhttp.h>

#include "../json.h"
#include "../lang.h"
#include "../mod_api/mod_trust.h"
#include "../sha256_file.h"
#include "../text.h"
#include "../version_compare.h"
#include "mod_catalog.h"
#include "update_check.h"

namespace simqvfr::launcher {

namespace {

namespace fs = std::filesystem;
using lang::tr;
using lang::trf;

constexpr unsigned long long kMaxModDownload = 64ull << 20;

std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w)
        s += c < 0x80 ? static_cast<char>(c) : '?';
    return s;
}

std::wstring ascii_wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

std::string lower(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// A version fit for a folder's name: letters, digits, dots and dashes.
std::wstring version_part(const std::wstring& version) {
    std::wstring out;
    for (wchar_t c : version)
        if (std::iswalnum(c) || c == L'.' || c == L'-')
            out += c;
    return out.empty() ? L"previous" : out.substr(0, 40);
}

bool read_text(const fs::path& path, std::string& text) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream s;
    s << in.rdbuf();
    text = s.str();
    return true;
}

// mods\.backup\<id>-<version> folders of mod `id`, newest first.
std::vector<fs::path> backups_of(const fs::path& mods, const std::wstring& id) {
    std::vector<std::pair<fs::file_time_type, fs::path>> found;
    std::error_code ec;
    const std::wstring prefix = id + L"-";
    for (fs::directory_iterator it(mods / L".backup", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        const std::wstring name = it->path().filename().wstring();
        if (it->is_directory(e) && !it->is_symlink(e) && name.size() > prefix.size() && name.rfind(prefix, 0) == 0)
            found.emplace_back(it->last_write_time(e), it->path());
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<fs::path> out;
    for (auto& f : found)
        out.push_back(f.second);
    return out;
}

// Moves `from` to `to` (same volume: a rename).
bool move(const fs::path& from, const fs::path& to) { return MoveFileExW(from.c_str(), to.c_str(), 0) != 0; }

// mod.json's "keepFiles" (kKeepFilesMax plain names or * patterns) and its "dll", of the mod in `folder`.
void keep_rules(const fs::path& folder, std::vector<std::wstring>& patterns, std::vector<std::wstring>& own) {
    std::string text;
    json::Value root;
    if (!read_text(folder / L"mod.json", text) || !json::parse(text, root) || root.type != json::Value::Type::Object)
        return;
    if (const std::string dll = root.string_at("dll"); !dll.empty())
        own.push_back(simqvfr::widen(dll));
    const json::Value* list = root.find("keepFiles");
    if (!list || list->type != json::Value::Type::Array)
        return;
    size_t n = 0;
    for (const json::Value& v : list->items)
        if (v.type == json::Value::Type::String && n++ < kKeepFilesMax && valid_keep_pattern(simqvfr::widen(v.text)))
            patterns.push_back(simqvfr::widen(v.text));
}

// The files players added to the mod in place that its mod.json (or the incoming one's) keeps ("keepFiles"), copied
// into `incoming` where it has none of that name: a plain file of the folder itself, never the mod's own package files.
// How many were.
int carry_kept_files(const fs::path& from, const fs::path& incoming) {
    std::vector<std::wstring> patterns, own = {L"mod.json", L"SHA256.txt", L"settings.json", L"layout.json"};
    keep_rules(from, patterns, own);
    keep_rules(incoming, patterns, own);
    if (patterns.empty())
        return 0;
    int kept = 0;
    std::error_code ec;
    for (fs::directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        if (!it->is_regular_file(e) || it->is_symlink(e))
            continue;
        const std::wstring name = it->path().filename().wstring();
        if (std::any_of(own.begin(), own.end(), [&](const std::wstring& o) { return _wcsicmp(o.c_str(), name.c_str()) == 0; }) ||
            std::none_of(patterns.begin(), patterns.end(), [&](const std::wstring& p) { return keep_file_match(p, name); }) ||
            fs::exists(incoming / name, e))
            continue;
        if (fs::copy_file(it->path(), incoming / name, fs::copy_options::none, e))
            ++kept;
    }
    return kept;
}

// The mod in place swapped for `incoming`: the mod in place into mods\.backup\<id>-<version> (older backups of it
// removed: one is kept), `incoming` into its place; on a failure the old one goes back. The files the mod's "keepFiles"
// names (a player's nvngx_dlssnr.dll) are copied into `incoming` first (InstallResult::kept), the backup left whole.
InstallResult swap_in(const fs::path& mods, const std::wstring& id, const fs::path& incoming, const std::wstring& version) {
    InstallResult r;
    const fs::path target = mods / id, backups = mods / L".backup";
    std::error_code ec;
    if (fs::is_directory(target, ec))
        r.kept = carry_kept_files(target, incoming);
    fs::create_directories(backups, ec);
    fs::path backup = backups / (id + L"-" + version_part(version));
    for (int n = 2; fs::exists(backup, ec) && n < 100; ++n)
        backup = backups / (id + L"-" + version_part(version) + L"-" + std::to_wstring(n));
    const bool had = fs::exists(target, ec);
    if (had && !move(target, backup)) {
        r.error = tr(L"the mod’s folder couldn’t be moved aside (is a game running?)");
        return r;
    }
    if (!move(incoming, target)) {
        if (had)
            move(backup, target);
        r.error = tr(L"the new mod couldn’t be put in place; the old one is back");
        return r;
    }
    // One backup kept: the one just made. Older ones of this mod go (they're Sim-QVFR's own copies of its own mod).
    for (const fs::path& old : backups_of(mods, id))
        if (old != backup)
            fs::remove_all(old, ec);
    r.ok = true;
    r.backup = had ? backup.wstring() : std::wstring();
    return r;
}

}  // namespace

bool newest_mod_release(const std::string& text, const std::wstring& id, bool prereleases, ModRelease& release) {
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Type::Array || id.empty())
        return false;
    const std::string tagPrefix = "mod-" + narrow(id) + "-v", assetPrefix = "sqvfr-mod-" + narrow(id) + "-";
    bool found = false;
    for (const json::Value& r : root.items) {
        if (r.type != json::Value::Type::Object)
            continue;
        const json::Value* draft = r.find("draft");
        const json::Value* pre = r.find("prerelease");
        if ((draft && draft->boolean) || (!prereleases && pre && pre->boolean))
            continue;
        const std::string tag = r.string_at("tag_name");
        if (tag.rfind(tagPrefix, 0) != 0 || tag.size() == tagPrefix.size())
            continue;
        const std::string version = tag.substr(tagPrefix.size());
        if (!known_version(ascii_wide(version)))
            continue;
        const std::string zipName = assetPrefix + version + ".zip";
        const json::Value* assets = r.find("assets");
        if (!assets || assets->type != json::Value::Type::Array)
            continue;
        for (const json::Value& a : assets->items) {
            const std::string digest = a.string_at("digest"), url = a.string_at("browser_download_url");
            const json::Value* size = a.find("size");
            if (a.string_at("name") != zipName || digest.rfind("sha256:", 0) != 0 || digest.size() != 7 + 64 || !size ||
                size->type != json::Value::Type::Number || !trusted_download(url))
                continue;
            if (found && compare_versions(ascii_wide(version), release.version) <= 0)
                break;
            release.tag = ascii_wide(tag);
            release.version = ascii_wide(version);
            release.zipUrl = url;
            release.zipSha256 = lower(digest.substr(7));
            release.zipSize = std::strtoull(size->text.c_str(), nullptr, 10);
            found = true;
            break;
        }
    }
    return found;
}

std::wstring needs_newer_core(const std::wstring& minSimQvfr, const std::wstring& core) {
    if (!core_older_than(minSimQvfr, core))  // version_compare.h, the core's own check at load too
        return {};
    return trf(L"it needs Sim-QVFR {version} or newer: update Sim-QVFR first", {{L"version", minSimQvfr}});
}

namespace {

// One release of the index, checked: a first-party mod's own tag, asset and download.
bool read_index_release(const json::Value& v, const std::string& id, ModIndexRelease& r, std::string& why) {
    if (v.type != json::Value::Type::Object) {
        why = "a release isn't an object";
        return false;
    }
    const std::string version = v.string_at("version"), tag = v.string_at("tag"), asset = v.string_at("asset"),
                      url = v.string_at("url"), sha = lower(v.string_at("sha256")), floor = v.string_at("minSimQvfr");
    const json::Value* size = v.find("size");
    if (version.empty() || version.size() > 40 || !known_version(ascii_wide(version))) {
        why = "a release has no version";
        return false;
    }
    if (tag != "mod-" + id + "-v" + version || asset != "sqvfr-mod-" + id + "-" + version + ".zip") {
        why = "release " + version + " of " + id + " isn't tagged and named as Sim-QVFR's own";
        return false;
    }
    if (url != std::string(kReleaseDownloadPrefix) + tag + "/" + asset || !trusted_download(url)) {
        why = "release " + version + " of " + id + " isn't downloaded from Sim-QVFR's releases";
        return false;
    }
    if (sha.size() != 64 || sha.find_first_not_of("0123456789abcdef") != std::string::npos) {
        why = "release " + version + " of " + id + " has no SHA-256";
        return false;
    }
    const unsigned long long bytes =
        size && size->type == json::Value::Type::Number ? std::strtoull(size->text.c_str(), nullptr, 10) : 0;
    if (bytes == 0 || bytes > kMaxModDownload) {
        why = "release " + version + " of " + id + " has no size";
        return false;
    }
    if (!floor.empty() && (floor.size() > 40 || !known_version(ascii_wide(floor)))) {
        why = "release " + version + " of " + id + " has a minSimQvfr that isn't a version";
        return false;
    }
    r.version = ascii_wide(version);
    r.tag = ascii_wide(tag);
    r.asset = ascii_wide(asset);
    r.minSimQvfr = ascii_wide(floor);
    r.url = url;
    r.sha256 = sha;
    r.size = bytes;
    return true;
}

std::wstring index_text(const json::Value& v, const char* key, size_t max) {
    std::wstring out;
    for (const char c : v.string_at(key))  // shown in the launcher: printable ASCII only, short
        if (c >= 0x20 && c < 0x7f && out.size() < max)
            out += static_cast<wchar_t>(c);
    return out;
}

}  // namespace

bool parse_mods_index(const std::string& text, ModsIndex& index, std::wstring& error) {
    index = {};
    std::string why;
    json::Value root;
    if (text.size() > kModsIndexMaxBytes)
        why = "it is larger than " + std::to_string(kModsIndexMaxBytes / 1024) + " KB";
    else if (!json::parse(text, root) || root.type != json::Value::Type::Object)
        why = "it isn't JSON";
    else if (const json::Value* schema = root.find("schema"); !schema || schema->type != json::Value::Type::Number ||
                                                              schema->text != "1")
        why = "its schema isn't 1";
    else if (const json::Value* mods = root.find("mods"); !mods || mods->type != json::Value::Type::Array)
        why = "it has no mods list";
    else {
        index.updated = index_text(root, "updated", 40);
        for (const json::Value& m : mods->items) {
            ModIndexEntry e;
            const std::string id = m.type == json::Value::Type::Object ? m.string_at("id") : std::string();
            if (id.empty() || id.size() > 40 || id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos) {
                why = "a mod has no id";
                break;
            }
            e.id = ascii_wide(id);
            e.name = index_text(m, "name", 80);
            e.game = index_text(m, "game", 40);
            e.description = index_text(m, "description", 300);
            const json::Value* latest = m.find("latest");
            if (!latest || !read_index_release(*latest, id, e.latest, why))
                break;
            if (const json::Value* history = m.find("history")) {
                if (history->type != json::Value::Type::Array || history->items.size() > kModsIndexHistory) {
                    why = "mod " + id + "'s history isn't a list of at most " + std::to_string(kModsIndexHistory);
                    break;
                }
                for (const json::Value& h : history->items) {
                    ModIndexRelease r;
                    if (!read_index_release(h, id, r, why))
                        break;
                    e.history.push_back(std::move(r));
                }
                if (!why.empty())
                    break;
            }
            index.mods.push_back(std::move(e));
        }
    }
    if (!why.empty()) {
        error = trf(L"the mods index doesn’t read: {why}", {{L"why", ascii_wide(why)}});
        index = {};
        return false;
    }
    return true;
}

ModIndexPick pick_mod_release(const ModsIndex& index, const std::wstring& id, const std::wstring& core) {
    ModIndexPick pick;
    for (const ModIndexEntry& e : index.mods) {
        if (e.id != id)
            continue;
        std::vector<const ModIndexRelease*> all{&e.latest};
        for (const ModIndexRelease& h : e.history)
            all.push_back(&h);
        std::stable_sort(all.begin(), all.end(), [](const ModIndexRelease* a, const ModIndexRelease* b) {
            return compare_versions(a->version, b->version) > 0;
        });
        for (const ModIndexRelease* r : all) {
            if (core_older_than(r->minSimQvfr, core)) {
                if (!pick.blocked && !pick.found) {  // the newest this Sim-QVFR can't run, ahead of what it can
                    pick.blocked = true;
                    pick.blockedVersion = r->version;
                    pick.blockedNeeds = r->minSimQvfr;
                }
                continue;
            }
            pick.found = true;
            pick.release.tag = r->tag;
            pick.release.version = r->version;
            pick.release.zipUrl = r->url;
            pick.release.zipSha256 = r->sha256;
            pick.release.zipSize = r->size;
            pick.release.fromIndex = true;
            break;
        }
        break;
    }
    return pick;
}

namespace {

std::wstring testReleases;  // set_test_releases (a test build only)

}  // namespace

#if defined(SIM_QVFR_TEST_BUILD)
std::wstring test_releases_folder(const std::wstring& launcherFolder) {
    std::string text;
    if (!read_text(fs::path(launcherFolder) / L"test-releases.txt", text))
        return {};
    std::string line = text.substr(0, text.find_first_of("\r\n"));
    if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF)  // a UTF-8 BOM
        line = line.substr(3);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t'))
        line.pop_back();
    const int n = MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
    std::wstring folder(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), folder.data(), n);
    std::error_code ec;
    return !folder.empty() && fs::is_directory(folder, ec) ? folder : std::wstring();
}
void set_test_releases(const std::wstring& folder) { testReleases = folder; }
#endif
bool test_releases_on() { return !testReleases.empty(); }

std::wstring mod_release_api_path(const std::wstring& tag) { return L"/repos/Williem3/Sim-QVFR/releases/tags/" + tag; }

std::wstring check_against_github(const std::string& text, const ModRelease& release) {
    json::Value r;
    if (!json::parse(text, r) || r.type != json::Value::Type::Object)
        return tr(L"GitHub’s release couldn’t be read");
    const json::Value* draft = r.find("draft");
    if ((draft && draft->boolean) || ascii_wide(r.string_at("tag_name")) != release.tag)
        return tr(L"GitHub has no such release");
    const std::string asset = release.zipUrl.substr(release.zipUrl.find_last_of('/') + 1);
    const json::Value* assets = r.find("assets");
    if (assets && assets->type == json::Value::Type::Array)
        for (const json::Value& a : assets->items) {
            if (a.string_at("name") != asset)
                continue;
            const std::string digest = a.string_at("digest");
            const json::Value* size = a.find("size");
            if (a.string_at("browser_download_url") != release.zipUrl || digest.rfind("sha256:", 0) != 0 ||
                lower(digest.substr(7)) != release.zipSha256 || !size || size->type != json::Value::Type::Number ||
                std::strtoull(size->text.c_str(), nullptr, 10) != release.zipSize)
                return tr(L"GitHub’s release doesn’t match the mods index (its SHA-256 or size differs)");
            return {};
        }
    return tr(L"GitHub’s release has no such download");
}

std::wstring needs_newer_core_notice(const std::wstring& name, const std::wstring& version, const std::wstring& needs) {
    return trf(L"{mod} {version} needs Sim-QVFR {needs}. Update Sim-QVFR first.",
               {{L"mod", name}, {L"version", version}, {L"needs", needs}});
}

bool fetch_mods_index(std::string& body, std::wstring& error, bool* notPublished) {
    body.clear();
    if (notPublished)
        *notPublished = false;
    if (test_releases_on()) {  // a test build's stand-in (set_test_releases)
        std::error_code ec;
        const fs::path file = fs::path(testReleases) / L"sqvfr-mods-index.json";
        if (fs::file_size(file, ec) > kModsIndexMaxBytes || ec || !read_text(file, body)) {
            error = trf(L"the test stand-in has no mods index ({file})", {{L"file", file.wstring()}});
            body.clear();
            return false;
        }
        return true;
    }
    const std::wstring url = ascii_wide(kModsIndexUrl);
    URL_COMPONENTS parts{sizeof(parts)};
    wchar_t host[256] = {}, path[1024] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    if (!trusted_download(kModsIndexUrl) || !WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
        error = tr(L"the mods index’s address isn’t one to trust");
        return false;
    }
    HINTERNET session = WinHttpOpen(L"sim-qvfr-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connect = session ? WinHttpConnect(session, host, parts.nPort, 0) : nullptr;
    // GitHub answers with a redirect to its download host; WinHTTP follows it (HTTPS to HTTPS only).
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                : nullptr;
    bool ok = false;
    if (request) {
        WinHttpSetTimeouts(request, 5000, 5000, 5000, 10000);
        DWORD status = 0, statusSize = sizeof(status);
        if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr) &&
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &status, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
            ok = status == 200;
            for (DWORD available = 0; ok && WinHttpQueryDataAvailable(request, &available) && available > 0;) {
                std::string chunk(available, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(request, chunk.data(), available, &read))
                    break;
                body.append(chunk.data(), read);
                if (body.size() > kModsIndexMaxBytes) {
                    ok = false;
                    error = tr(L"the mods index is larger than it may be");
                }
            }
            if (status != 200)
                error = trf(L"GitHub answered {status}", {{L"status", std::to_wstring(status)}});
            if (status == 404 && notPublished)
                *notPublished = true;
        } else {
            error = tr(L"GitHub could not be reached");
        }
    } else {
        error = tr(L"GitHub could not be reached");
    }
    for (HINTERNET h : {request, connect, session})
        if (h)
            WinHttpCloseHandle(h);
    if (!ok)
        body.clear();
    return ok;
}

int compare_mod_versions(const std::wstring& installed, const std::wstring& release) {
    const bool a = known_version(installed), b = known_version(release);
    if (!a || !b)
        return a == b ? 0 : (a ? 1 : -1);
    return compare_versions(installed, release);
}

bool valid_keep_pattern(const std::wstring& p) {
    return !p.empty() && p.size() <= 60 && p.find_first_of(L"\\/:?\"<>|") == std::wstring::npos && p.find(L"..") == std::wstring::npos &&
           p.find_first_not_of(L"*") != std::wstring::npos;
}

bool keep_file_match(const std::wstring& pattern, const std::wstring& name) {
    // Greedy with one backtrack point (the last *): enough for * alone.
    size_t p = 0, n = 0, star = std::wstring::npos, mark = 0;
    while (n < name.size()) {
        if (p < pattern.size() && pattern[p] == L'*') {
            star = p++;
            mark = n;
        } else if (p < pattern.size() && std::towlower(pattern[p]) == std::towlower(name[n])) {
            ++p;
            ++n;
        } else if (star != std::wstring::npos) {
            p = star + 1;
            n = ++mark;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == L'*')
        ++p;
    return p == pattern.size();
}

bool find_mod_backup(const std::wstring& modsFolder, const std::wstring& id, std::wstring& folder, std::wstring& version) {
    const std::vector<fs::path> list = backups_of(modsFolder, id);
    if (list.empty())
        return false;
    folder = list.front().wstring();
    std::string text;
    ModEntry m;
    m.id = id;
    std::wstring error;
    version = read_text(list.front() / L"mod.json", text) && parse_mod_manifest(text, m, error) ? m.version : std::wstring();
    if (version.empty())
        version = list.front().filename().wstring().substr(id.size() + 1);
    return true;
}

std::wstring check_staged_mod(const std::wstring& stagedText, const std::wstring& id) {
    const fs::path staged = stagedText;
    std::string text;
    if (!read_text(staged / L"SHA256.txt", text))
        return tr(L"the mod’s zip has no SHA256.txt");
    const std::map<std::wstring, std::string> list = parse_sha256_list(text);
    if (list.empty())
        return tr(L"the mod’s SHA256.txt lists nothing");
    for (const auto& [path, hash] : list) {
        if (path.find(L"..") != std::wstring::npos || fs::path(path).is_absolute())
            return tr(L"the mod’s SHA256.txt names a file outside it");
        if (lower(sha256_file((staged / path).c_str())) != lower(hash))
            return trf(L"{file} isn’t as its SHA256.txt says", {{L"file", path}});
    }
    std::error_code ec;
    for (fs::recursive_directory_iterator it(staged, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        if (!it->is_regular_file(e))
            continue;
        std::wstring rel = fs::relative(it->path(), staged, e).wstring();
        std::replace(rel.begin(), rel.end(), L'/', L'\\');
        if (_wcsicmp(rel.c_str(), L"SHA256.txt") != 0 && list.find(rel) == list.end())
            return trf(L"{file} isn’t in the mod’s SHA256.txt", {{L"file", rel}});
    }
    if (list.find(L"mod.json") == list.end() || !read_text(staged / L"mod.json", text))
        return tr(L"the mod’s zip has no mod.json");
    ModEntry m;
    m.id = id;
    std::wstring error;
    if (!parse_mod_manifest(text, m, error))
        return trf(L"its mod.json: {why}", {{L"why", error}});
    if (list.find(m.dll) == list.end())
        return tr(L"the mod’s zip has no DLL its mod.json names");
    return {};
}

int record_mod_update(const std::wstring& ini, const std::wstring& modsFolder, const std::wstring& id) {
    if (!mod_api::first_party_mod(id))
        return 0;
    const fs::path folder = fs::path(modsFolder) / id;
    std::string text;
    if (!read_text(folder / L"SHA256.txt", text))
        return 0;
    int recorded = 0;
    for (const auto& [path, hash] : parse_sha256_list(text)) {
        if (path.find(L'\\') != std::wstring::npos || path.find(L'/') != std::wstring::npos ||
            _wcsicmp(fs::path(path).extension().c_str(), L".dll") != 0)
            continue;  // the mod's own DLLs, at its folder's root
        const std::string now = lower(sha256_file((folder / path).c_str()));
        if (now == hash && mod_api::record_first_party_update(ini, id, now))
            ++recorded;
    }
    return recorded;
}

InstallResult install_mod_release(const std::wstring& modsFolder, const std::wstring& id, const ModRelease& release,
                                  const std::wstring& oldVersion, const std::function<void(const InstallProgress&)>& progress,
                                  bool requireSigned, const std::wstring& core) {
    InstallResult r;
    const fs::path mods = modsFolder, work = mods / L".update", zip = work / (id + L".zip"), staged = work / (id + L"-staged");
    if (!trusted_download(release.zipUrl) || release.zipSha256.size() != 64 || release.zipSize == 0 ||
        release.zipSize > kMaxModDownload) {
        r.error = tr(L"the mod’s download isn’t one to trust");
        return r;
    }
    // A test build's stand-in (set_test_releases): the zip from its folder, no GitHub, no signature rule.
    const bool stand_in = test_releases_on() && release.fromIndex;
    if (stand_in)
        requireSigned = false;
    // Found through the mods index: GitHub's own release must give the same SHA-256 and size (the zip is then checked
    // against that one SHA-256 below), so the index alone never vouches for a download.
    if (release.fromIndex && !stand_in) {
        progress({tr(L"Checking with GitHub"), 0});
        std::string body;
        std::wstring why;
        if (!fetch_releases(body, why, mod_release_api_path(release.tag).c_str())) {
            r.error = trf(L"GitHub couldn’t confirm the mod’s download: {why}", {{L"why", why}});
            return r;
        }
        why = check_against_github(body, release);
        if (!why.empty()) {
            r.error = trf(L"GitHub couldn’t confirm the mod’s download: {why}", {{L"why", why}});
            return r;
        }
    }
    std::error_code ec;
    fs::remove_all(staged, ec);
    fs::create_directories(staged, ec);
    progress({tr(L"Downloading"), 0});
    if (stand_in) {
        const std::string asset = release.zipUrl.substr(release.zipUrl.find_last_of('/') + 1);
        const fs::path from = fs::path(testReleases) / release.tag / ascii_wide(asset);
        fs::create_directories(work, ec);
        if (!CopyFileW(from.c_str(), zip.c_str(), FALSE)) {
            r.error = trf(L"the test stand-in has no {file}", {{L"file", from.wstring()}});
            return r;
        }
    } else if (!download_asset(release.zipUrl, zip.wstring(), release.zipSize, progress, r.error)) {
        return r;
    }
    progress({tr(L"Checking the download"), 1});
    if (lower(sha256_file(zip.c_str())) != release.zipSha256) {
        r.error = tr(L"the download doesn’t match the release (its SHA-256 differs)");
        return r;
    }
    progress({tr(L"Unpacking"), 0});
    if (!unpack_zip(zip.wstring(), staged.wstring(), r.error))
        return r;
    r.error = check_staged_mod(staged.wstring(), id);
    if (!r.error.empty())
        return r;
    {  // the release's own floor (its mod.json): never a mod this Sim-QVFR is too old for
        std::string text;
        ModEntry m;
        m.id = id;
        std::wstring error;
        if (read_text(staged / L"mod.json", text) && parse_mod_manifest(text, m, error))
            r.error = needs_newer_core(m.minSimQvfr, core);
        if (!r.error.empty())
            return r;
    }
    if (requireSigned) {  // a nightly launcher: only a mod Sim-QVFR signed
        std::vector<std::wstring> dlls;
        std::error_code e;
        for (fs::directory_iterator it(staged, e), end; !e && it != end; it.increment(e))
            if (_wcsicmp(it->path().extension().c_str(), L".dll") == 0)
                dlls.push_back(it->path().filename().wstring());
        const std::wstring bad = unofficial_binary(staged.wstring(), dlls);
        if (dlls.empty() || !bad.empty()) {
            r.error = trf(L"{file} in the mod’s release isn’t signed by Sim-QVFR: this launcher installs only signed releases",
                          {{L"file", bad.empty() ? std::wstring(L"its DLL") : bad}});
            return r;
        }
    }
    progress({tr(L"Installing"), 1});
    r = swap_in(mods, id, staged, oldVersion);
    fs::remove(zip, ec);
    return r;
}

StagedMod stage_mod_zip(const std::wstring& modsFolder, const std::wstring& zipText, const std::wstring& core) {
    StagedMod s;
    const fs::path mods = modsFolder, zip = zipText, work = mods / L".update" / L"add";
    std::error_code ec;
    if (_wcsicmp(zip.extension().c_str(), L".zip") != 0 || !fs::is_regular_file(zip, ec)) {
        s.error = tr(L"that isn’t a .zip file");
        return s;
    }
    if (fs::file_size(zip, ec) > kMaxModDownload) {
        s.error = tr(L"the zip is larger than a mod can be (64 MB)");
        return s;
    }
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);
    if (!unpack_zip(zip.wstring(), work.wstring(), s.error))
        return s;
    // The mod's folder: the zip's root when it has mod.json, else its only folder that does.
    fs::path root = work;
    if (!fs::is_regular_file(work / L"mod.json", ec)) {
        std::vector<fs::path> folders;
        for (fs::directory_iterator it(work, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e;
            if (it->is_directory(e) && fs::is_regular_file(it->path() / L"mod.json", e))
                folders.push_back(it->path());
        }
        if (folders.size() != 1) {
            s.error = folders.empty() ? tr(L"the zip has no mod.json: it isn’t a Sim-QVFR mod")
                                      : tr(L"the zip holds more than one mod: add them one at a time");
            return s;
        }
        root = folders.front();
    }
    std::string text;
    ModEntry m;
    std::wstring error;
    if (!read_text(root / L"mod.json", text) || !parse_mod_manifest(text, m, error)) {
        s.error = trf(L"its mod.json: {why}", {{L"why", error}});
        return s;
    }
    if (!fs::is_regular_file(root / m.dll, ec)) {
        s.error = trf(L"the zip has no {dll}, which its mod.json names", {{L"dll", m.dll}});
        return s;
    }
    s.error = needs_newer_core(m.minSimQvfr, core);
    if (!s.error.empty())
        return s;
    // A zip that claims the id of a mod Sim-QVFR ships would replace it, and be taken for it: only the maintainer's
    // signed DLL may (mod_api/mod_trust.h). A community mod picks its own id.
    if (mod_api::first_party_mod(m.id)) {
        const mod_api::ModFacts f = mod_api::read_mod_facts((root / m.dll).wstring());
        if (!f.signatureTrusted || !mod_api::official_thumbprint(f.thumbprint)) {
            s.error = trf(L"it uses the id “{id}” of a mod Sim-QVFR ships, and isn’t signed by Sim-QVFR",
                          {{L"id", m.id}});
            return s;
        }
    }
    if (fs::is_regular_file(root / L"SHA256.txt", ec)) {
        s.error = check_staged_mod(root.wstring(), m.id);
        if (!s.error.empty())
            return s;
        s.hashList = true;
    }
    s.folder = root.wstring();
    s.id = m.id;
    s.name = m.name;
    s.author = m.author;
    s.version = m.version;
    s.source = m.source;
    s.license = m.license;
    s.minSimQvfr = m.minSimQvfr;
    s.patchesGameCode = m.patchesGameCode;
    s.replaces = fs::exists(mods / m.id, ec);
    return s;
}

InstallResult add_staged_mod(const std::wstring& modsFolder, const StagedMod& staged, const std::wstring& oldVersion) {
    InstallResult r;
    if (!staged.error.empty() || staged.folder.empty() || staged.id.empty()) {
        r.error = staged.error.empty() ? tr(L"there is no mod to add") : staged.error;
        return r;
    }
    // Out of .update\add first (its own folder, so the swap moves one folder).
    const fs::path mods = modsFolder, incoming = mods / L".update" / (staged.id + L"-add");
    std::error_code ec;
    fs::remove_all(incoming, ec);
    if (!move(staged.folder, incoming)) {
        r.error = tr(L"the unpacked mod couldn’t be moved into the mods folder");
        return r;
    }
    r = swap_in(mods, staged.id, incoming, oldVersion);
    fs::remove_all(mods / L".update" / L"add", ec);
    return r;
}

// ---- A community mod's own releases ----

namespace {

// `pattern` ("demo-beta-*.zip") names `name`: the part for its "*", or empty.
std::string pattern_version(const std::string& pattern, const std::string& name) {
    const size_t star = pattern.find('*');
    if (star == std::string::npos || name.size() <= pattern.size() - 1)
        return {};
    const std::string head = pattern.substr(0, star), tail = pattern.substr(star + 1);
    if (_strnicmp(name.c_str(), head.c_str(), head.size()) != 0 ||
        _stricmp(name.c_str() + name.size() - tail.size(), tail.c_str()) != 0)
        return {};
    return name.substr(head.size(), name.size() - head.size() - tail.size());
}

std::string download_prefix(const std::wstring& repo) { return "https://github.com/" + narrow(repo) + "/releases/download/"; }

// A download of `repo`'s in developer mode's local copy: <folder>\<owner>\<name>\<tag>\<file>.
fs::path local_asset(const std::string& url, const std::wstring& repo, const std::wstring& folder) {
    std::string rest = url.substr(download_prefix(repo).size());
    std::replace(rest.begin(), rest.end(), '/', '\\');
    std::wstring r = repo;
    std::replace(r.begin(), r.end(), L'/', L'\\');
    return fs::path(folder) / r / ascii_wide(rest);
}

}  // namespace

std::wstring community_releases_path(const std::wstring& repo) { return L"/repos/" + repo + L"/releases?per_page=30"; }

bool community_download(const std::string& url, const std::wstring& repo) {
    const std::string prefix = download_prefix(repo);
    if (repo.empty() || url.size() <= prefix.size() || url.size() >= 1024 || url.find("..") != std::string::npos ||
        _strnicmp(url.c_str(), prefix.c_str(), prefix.size()) != 0)
        return false;
    for (char c : url.substr(prefix.size()))
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '.' || c == '/' || c == '+'))
            return false;
    return std::count(url.begin() + static_cast<std::ptrdiff_t>(prefix.size()), url.end(), '/') == 1;  // <tag>/<file>
}

bool newest_community_release(const std::string& text, const std::wstring& repo, const std::wstring& patternW,
                              bool prereleases, ModRelease& release) {
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Type::Array || repo.empty())
        return false;
    const std::string pattern = narrow(patternW);
    if (!valid_updates_asset(pattern))
        return false;
    bool found = false;
    for (const json::Value& r : root.items) {
        if (r.type != json::Value::Type::Object)
            continue;
        const json::Value* draft = r.find("draft");
        const json::Value* pre = r.find("prerelease");
        if ((draft && draft->boolean) || (!prereleases && pre && pre->boolean))
            continue;
        const json::Value* assets = r.find("assets");
        if (!assets || assets->type != json::Value::Type::Array)
            continue;
        for (const json::Value& a : assets->items) {
            const std::string name = a.string_at("name"), url = a.string_at("browser_download_url");
            const std::string version = pattern_version(pattern, name);
            const json::Value* size = a.find("size");
            if (version.empty() || !known_version(ascii_wide(version)) || !size ||
                size->type != json::Value::Type::Number || !community_download(url, repo))
                continue;
            if (found && compare_versions(ascii_wide(version), release.version) <= 0)
                continue;
            const std::string digest = a.string_at("digest");
            release.tag = ascii_wide(r.string_at("tag_name"));
            release.version = ascii_wide(version);
            release.zipUrl = url;
            release.zipSha256 = digest.rfind("sha256:", 0) == 0 && digest.size() == 7 + 64 ? lower(digest.substr(7)) : "";
            release.zipSize = std::strtoull(size->text.c_str(), nullptr, 10);
            found = true;
        }
    }
    return found;
}

std::wstring developer_releases_folder(const std::wstring& ini) {
    if (!mod_api::developer_mode_built() || ini.empty() ||
        GetPrivateProfileIntW(L"mods", L"developer_mode", 0, ini.c_str()) != 1)
        return {};
    wchar_t folder[MAX_PATH] = {};
    GetPrivateProfileStringW(L"mods", L"developer_releases", L"", folder, MAX_PATH, ini.c_str());
    std::error_code ec;
    const fs::path p = folder;
    return p.is_absolute() && fs::is_directory(p, ec) ? p.wstring() : std::wstring();
}

bool fetch_community_releases(const std::wstring& repo, const std::wstring& localFolder, std::string& body,
                              std::wstring& error) {
    if (repo.empty()) {
        error = tr(L"the mod names no repository for its updates");
        return false;
    }
    if (!localFolder.empty()) {
        std::wstring r = repo;
        std::replace(r.begin(), r.end(), L'/', L'\\');
        if (read_text(fs::path(localFolder) / r / L"releases.json", body))
            return true;
        error = trf(L"developer mode: no releases.json for {repo} in {folder}", {{L"repo", repo}, {L"folder", localFolder}});
        return false;
    }
    const std::wstring path = community_releases_path(repo);
    return fetch_releases(body, error, path.c_str());
}

InstallResult install_community_release(const std::wstring& modsFolder, const std::wstring& id, const std::wstring& repo,
                                        const ModRelease& release, const std::wstring& localFolder,
                                        const std::wstring& oldVersion,
                                        const std::function<void(const InstallProgress&)>& progress,
                                        const std::wstring& core) {
    InstallResult r;
    if (mod_api::first_party_mod(id) || !community_download(release.zipUrl, repo) || release.zipSize == 0 ||
        release.zipSize > kMaxModDownload || (!release.zipSha256.empty() && release.zipSha256.size() != 64)) {
        r.error = tr(L"the mod’s download isn’t one to trust");
        return r;
    }
    const fs::path mods = modsFolder, work = mods / L".update", zip = work / (id + L"-release.zip");
    std::error_code ec;
    fs::create_directories(work, ec);
    progress({tr(L"Downloading"), 0});
    if (!localFolder.empty()) {
        const fs::path from = local_asset(release.zipUrl, repo, localFolder);
        if (!fs::copy_file(from, zip, fs::copy_options::overwrite_existing, ec)) {
            r.error = trf(L"developer mode: {file} couldn’t be read", {{L"file", from.wstring()}});
            return r;
        }
        if (fs::file_size(zip, ec) != release.zipSize) {
            r.error = tr(L"the download isn’t the size its release says");
            return r;
        }
    } else if (!download_asset(release.zipUrl, zip.wstring(), release.zipSize, progress, r.error)) {
        return r;
    }
    progress({tr(L"Checking the download"), 1});
    if (!release.zipSha256.empty() && lower(sha256_file(zip.c_str())) != release.zipSha256) {
        r.error = tr(L"the download doesn’t match the release (its SHA-256 differs)");
        return r;
    }
    progress({tr(L"Unpacking"), 0});
    const StagedMod staged = stage_mod_zip(modsFolder, zip.wstring(), core);
    fs::remove(zip, ec);
    if (!staged.error.empty()) {
        r.error = staged.error;
        return r;
    }
    if (_wcsicmp(staged.id.c_str(), id.c_str()) != 0) {
        r.error = trf(L"the release is the mod “{other}”, not this one", {{L"other", staged.id}});
        return r;
    }
    if (release.zipSha256.empty() && !staged.hashList) {
        r.error = tr(L"the release gives no SHA-256 for its zip and the zip has no SHA256.txt: nothing vouches for it");
        return r;
    }
    progress({tr(L"Installing"), 1});
    return add_staged_mod(modsFolder, staged, oldVersion);
}

InstallResult remove_first_party_mod(const std::wstring& modsFolder, const std::wstring& id, const std::wstring& version) {
    InstallResult r;
    const fs::path mods = modsFolder, target = mods / id, backups = mods / L".backup";
    std::error_code ec;
    if (!mod_api::first_party_mod(id) || !fs::is_directory(target, ec)) {
        r.error = tr(L"that isn’t one of Sim-QVFR’s own mods in the mods folder");
        return r;
    }
    fs::create_directories(backups, ec);
    fs::path backup = backups / (id + L"-" + version_part(version));
    for (int n = 2; fs::exists(backup, ec) && n < 100; ++n)
        backup = backups / (id + L"-" + version_part(version) + L"-" + std::to_wstring(n));
    if (!move(target, backup)) {
        r.error = tr(L"the mod’s folder couldn’t be moved aside (is a game running?)");
        return r;
    }
    for (const fs::path& old : backups_of(mods, id))  // one backup kept: this one
        if (old != backup)
            fs::remove_all(old, ec);
    fs::last_write_time(backup, fs::file_time_type::clock::now(), ec);  // the newest, for Go back
    r.ok = true;
    r.backup = backup.wstring();
    return r;
}

InstallResult restore_mod_backup(const std::wstring& modsFolder, const std::wstring& id, const std::wstring& currentVersion) {
    InstallResult r;
    std::wstring folder, version;
    if (!find_mod_backup(modsFolder, id, folder, version)) {
        r.error = tr(L"there is no earlier version of this mod to go back to");
        return r;
    }
    // The backup out of .backup first (so the swap's own backup can't be confused with it), then swapped in.
    const fs::path mods = modsFolder, incoming = mods / L".update" / (id + L"-restore");
    std::error_code ec;
    fs::create_directories(mods / L".update", ec);
    fs::remove_all(incoming, ec);
    if (!move(folder, incoming)) {
        r.error = tr(L"the earlier version couldn’t be moved (is a game running?)");
        return r;
    }
    r = swap_in(mods, id, incoming, currentVersion);
    if (!r.ok)
        move(incoming, folder);
    return r;
}

}  // namespace simqvfr::launcher
