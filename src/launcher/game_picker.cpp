#include "game_picker.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>

#include <windows.h>

#include "../mod_api/mod_trust.h"

namespace simqvfr::launcher {

namespace {

namespace fs = std::filesystem;

constexpr wchar_t kSection[] = L"mods";
constexpr wchar_t kPickedKey[] = L"picked";

}  // namespace

std::vector<std::wstring> first_party_mod_games(const std::wstring& modId) {
    if (_wcsicmp(modId.c_str(), L"scs") == 0)
        return {L"ats", L"ets2"};
    return {modId};
}

bool game_has_installed_mod(const std::wstring& gameId, const std::set<std::wstring>& installed) {
    for (const std::wstring& id : installed)
        for (const std::wstring& g : first_party_mod_games(id))
            if (_wcsicmp(g.c_str(), gameId.c_str()) == 0)
                return true;
    return false;
}

std::set<std::wstring> installed_first_party_mods(const std::wstring& modsFolder) {
    std::set<std::wstring> out;
    std::error_code ec;
    for (fs::directory_iterator it(modsFolder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        const std::wstring name = it->path().filename().wstring();
        if (it->is_directory(e) && !name.empty() && name[0] != L'.' && mod_api::first_party_mod(name) &&
            fs::is_regular_file(it->path() / L"mod.json", e))
            out.insert(name);
    }
    return out;
}

PickerStart picker_start(const std::wstring& ini, const std::wstring& modsFolder) {
    wchar_t value[16] = {};
    GetPrivateProfileStringW(kSection, kPickedKey, L"", value, 16, ini.c_str());
    if (value[0])
        return PickerStart::No;
    return installed_first_party_mods(modsFolder).empty() ? PickerStart::Show : PickerStart::Silent;
}

bool mark_picked(const std::wstring& ini) { return WritePrivateProfileStringW(kSection, kPickedKey, L"1", ini.c_str()) != 0; }

std::vector<PickerEntry> picker_entries(const ModsIndex& index, const std::set<std::wstring>& installed,
                                        const std::wstring& core, const std::function<bool(const std::wstring&)>& found,
                                        const std::wstring& iniFolder, const std::vector<std::wstring>& played) {
    std::vector<PickerEntry> out;
    std::error_code ec;
    for (const ModIndexEntry& m : index.mods) {
        if (!mod_api::first_party_mod(m.id) || installed.count(m.id))
            continue;
        PickerEntry e;
        e.id = m.id;
        e.title = m.name.empty() ? m.id : m.name;
        e.description = m.description;
        e.games = first_party_mod_games(m.id);
        for (const std::wstring& g : e.games) {
            e.found = e.found || (found && found(g));
            if (!played.empty())
                e.used = e.used || std::any_of(played.begin(), played.end(),
                                               [&](const std::wstring& p) { return _wcsicmp(p.c_str(), g.c_str()) == 0; });
            else
                e.used = e.used || (!iniFolder.empty() && fs::is_regular_file(fs::path(iniFolder) / L"games" / (g + L".ini"), ec));
        }
        const ModIndexPick pick = pick_mod_release(index, m.id, core);
        if (pick.found) {
            e.release = pick.release;
            e.version = pick.release.version;
            e.size = pick.release.zipSize;
        } else if (pick.blocked) {
            e.version = pick.blockedVersion;
            e.needsNewer = needs_newer_core_notice(e.title, pick.blockedVersion, pick.blockedNeeds);
        }
        out.push_back(std::move(e));
    }
    return out;
}

int select_used(std::vector<PickerEntry>& entries) {
    int n = 0;
    for (PickerEntry& e : entries)
        if (e.used && e.needsNewer.empty() && !e.release.tag.empty()) {
            e.ticked = true;
            ++n;
        }
    return n;
}

int select_found(std::vector<PickerEntry>& entries) {
    int n = 0;
    for (PickerEntry& e : entries)
        if (e.found && e.needsNewer.empty() && !e.release.tag.empty()) {
            e.ticked = true;
            ++n;
        }
    return n;
}

std::wstring download_size(unsigned long long bytes) {
    wchar_t text[32] = {};
    if (bytes >= 1024ull * 1024)
        swprintf(text, 32, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    else
        swprintf(text, 32, L"%llu KB", (bytes + 1023) / 1024);
    return text;
}

}  // namespace simqvfr::launcher
