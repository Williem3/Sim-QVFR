#include "settings_upgrade.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

#include <windows.h>

#include "../games/game.h"
#include "../i18n.h"
#include "../ini.h"
#include "../profile/profiles.h"
#include "session_history.h"

namespace simqvfr::launcher {

namespace {

namespace fs = std::filesystem;

constexpr wchar_t kLauncher[] = L"launcher";
constexpr wchar_t kVersionKey[] = L"settings_version";
constexpr wchar_t kNoteKey[] = L"settings_upgrade_note";
constexpr wchar_t kPlayedKey[] = L"settings_upgrade_games";
constexpr wchar_t kNoteFile[] = L"what-moved.ini";
constexpr wchar_t kNoteText[] = L"what-moved.txt";

// A game Sim-QVFR knows by this id ("lmu"), in its own spelling; "" for none.
std::wstring known_game(const std::wstring& id) {
    std::string narrow;
    for (const wchar_t c : id)
        narrow += c > 0 && c < 0x80 ? static_cast<char>(c) : '?';
    const games::GameInfo* g = narrow.empty() ? nullptr : games::game_by_id(narrow.c_str());
    return g ? games::wide_id(*g) : std::wstring();
}

void add_once(std::vector<std::wstring>& list, const std::wstring& id) {
    if (!id.empty() && std::none_of(list.begin(), list.end(), [&](const std::wstring& x) { return _wcsicmp(x.c_str(), id.c_str()) == 0; }))
        list.push_back(id);
}

std::wstring join(const std::vector<std::wstring>& list, const wchar_t* separator = L",") {
    std::wstring out;
    for (const std::wstring& s : list)
        out += (out.empty() ? L"" : separator) + s;
    return out;
}

std::vector<std::wstring> split(const std::wstring& text) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t comma = text.find(L',', start);
        const std::wstring part = text.substr(start, comma == std::wstring::npos ? std::wstring::npos : comma - start);
        if (!part.empty())
            out.push_back(part);
        if (comma == std::wstring::npos)
            break;
        start = comma + 1;
    }
    return out;
}

// `base`, or base-<date>-<time> when that is taken: a backup never lands over an earlier one.
fs::path unique_folder(const fs::path& base) {
    std::error_code ec;
    if (!fs::exists(base, ec))
        return base;
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    wchar_t stamp[32] = {};
    wcsftime(stamp, 32, L"-%Y%m%d-%H%M%S", &local);
    fs::path p = base;
    p += stamp;
    for (int n = 2; fs::exists(p, ec) && n < 100; ++n) {
        p = base;
        p += std::wstring(stamp) + L"-" + std::to_wstring(n);
    }
    return p;
}

bool copy_one(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    if (!CopyFileW(from.c_str(), to.c_str(), FALSE))
        return false;
    SetFileAttributesW(to.c_str(), FILE_ATTRIBUTE_NORMAL);  // a read-only ini would copy as read-only
    return true;
}

bool is_ini(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec) && !fs::is_symlink(p, ec) && _wcsicmp(p.extension().c_str(), L".ini") == 0;
}

// The .ini files right in `folder` (no subfolder).
std::vector<fs::path> ini_files(const fs::path& folder) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (is_ini(it->path()))
            out.push_back(it->path());
    return out;
}

// Each game's copy in `folder`'s games\: the older games\<id>.ini and this launcher's games\<id>\sim-qvfr-<id>.ini (a
// game's logs\ beside it are not settings).
std::vector<fs::path> game_copies(const fs::path& folder) {
    std::vector<fs::path> out = ini_files(folder / L"games");
    std::error_code ec;
    for (fs::directory_iterator it(folder / L"games", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        if (!it->is_directory(e) || it->is_symlink(e))
            continue;
        const fs::path copy = it->path() / (L"sim-qvfr-" + it->path().filename().wstring() + L".ini");
        if (is_ini(copy))
            out.push_back(copy);
    }
    return out;
}

// sim-qvfr.ini, every game's copy and the saved profiles of `from` into `to` at the same places (and sessions\ with
// `sessions`). False if the ini itself couldn't be copied.
bool copy_settings_files(const fs::path& from, const fs::path& to, bool sessions) {
    if (!copy_one(from / L"sim-qvfr.ini", to / L"sim-qvfr.ini"))
        return false;
    for (const fs::path& p : game_copies(from))
        copy_one(p, to / fs::relative(p, from));
    for (const fs::path& p : ini_files(from / L"profiles"))
        copy_one(p, to / L"profiles" / p.filename());
    if (sessions)
        for (const fs::path& p : ini_files(from / L"sessions"))
            copy_one(p, to / L"sessions" / p.filename());
    return true;
}

// The section names in `ini`.
std::vector<std::wstring> section_names(const std::wstring& ini) {
    std::vector<wchar_t> buffer(64 * 1024);
    const DWORD n = GetPrivateProfileSectionNamesW(buffer.data(), static_cast<DWORD>(buffer.size()), ini.c_str());
    std::vector<std::wstring> out;
    for (const wchar_t* p = buffer.data(); p < buffer.data() + n && *p; p += wcslen(p) + 1)
        out.emplace_back(p);
    return out;
}

// A section's lines as GetPrivateProfileSection gives them (NUL-separated, double-NUL-ended), for WritePrivateProfileSection.
std::vector<wchar_t> section_block(const std::wstring& ini, const std::wstring& section) {
    std::vector<wchar_t> buffer(64 * 1024);
    const DWORD n = GetPrivateProfileSectionW(section.c_str(), buffer.data(), static_cast<DWORD>(buffer.size()), ini.c_str());
    buffer.resize(static_cast<size_t>(n) + 2, L'\0');
    return buffer;
}

bool mods_section(const std::wstring& name) { return _wcsicmp(name.c_str(), L"mods") == 0 || _wcsnicmp(name.c_str(), L"mod_", 4) == 0; }

std::wstring label_of(const std::wstring& section, const std::wstring& key) {
    for (const ShippedChange& c : shipped_changes())
        if (section == c.section && key == c.key)
            return c.label;
    return key;
}

// The steps after the backup: each game's copy moved, the shipped tuning brought up (with `upgrade`: an ini from
// before 2.0), the games played and the profiles counted, the version written.
void upgrade_steps(const std::wstring& ini, bool upgrade, SettingsUpgrade& u) {
    const fs::path folder = fs::path(ini).parent_path();
    // The games whose older copy has no copy here yet: they move now.
    std::vector<std::wstring> moving;
    for (const fs::path& p : ini_files(folder / L"games")) {
        const std::wstring id = known_game(p.stem().wstring());
        if (!id.empty() && GetFileAttributesW(game_settings_file(ini, id).c_str()) == INVALID_FILE_ATTRIBUTES)
            moving.push_back(id);
    }
    migrate_game_settings(ini);
    // The game the ini holds (none named: ACE, as the launcher reads it) came along in the ini itself.
    add_once(u.games, known_game(launcher_game_id(ini.c_str())));
    for (const std::wstring& id : moving)
        if (GetFileAttributesW(game_settings_file(ini, id).c_str()) != INVALID_FILE_ATTRIBUTES)
            add_once(u.games, id);

    if (upgrade) {
        // The ini and every game's copy (a copy made from the ini holds what it held).
        std::vector<std::wstring> files = {ini};
        for (const fs::path& p : game_copies(folder))
            if (p.parent_path() != folder / L"games")  // this launcher's copies, not the older ones (kept as they were)
                files.push_back(p.wstring());
        for (const ShippedChange& c : shipped_changes()) {
            bool updated = false, kept = false;
            for (const std::wstring& file : files) {
                const std::wstring value = ini_get(file.c_str(), c.section, c.key, kIniAbsent);
                if (value == kIniAbsent || value == c.now)
                    continue;
                if (value == c.before) {
                    ini_put(file.c_str(), c.section, c.key, c.now);
                    if (!updated)
                        u.updated.push_back({c.section, c.key, c.label, c.before, c.now});
                    updated = true;
                } else if (!kept) {
                    u.kept.push_back({c.section, c.key, c.label, value, c.now});
                    kept = true;
                }
            }
        }
    }

    // The games it was used with: the one selected and those its session history names.
    add_once(u.played, known_game(launcher_game_id(ini.c_str())));
    for (const SessionRecord& r : load_sessions(sessions_folder(ini)))
        add_once(u.played, known_game(r.game));
    u.profiles = static_cast<int>(ini_files(folder / L"profiles").size());

    ini_put(ini.c_str(), kLauncher, kPlayedKey, join(u.played).c_str());
    ini_put(ini.c_str(), kLauncher, kVersionKey, kSettingsVersion);
    u.ran = true;
}

void write_utf8(const fs::path& file, const std::wstring& text) {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8 = "\xEF\xBB\xBF";
    if (bytes > 0) {
        const size_t at = utf8.size();
        utf8.resize(at + static_cast<size_t>(bytes));
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), utf8.data() + at, bytes, nullptr, nullptr);
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"wb") == 0 && f) {
        fwrite(utf8.data(), 1, utf8.size(), f);
        fclose(f);
    }
}

// What moved, beside the backup (what-moved.ini for the notice, what-moved.txt to read), and the ini told to show it.
void write_note(const std::wstring& ini, const SettingsUpgrade& u) {
    if (u.backup.empty())
        return;
    const fs::path folder = u.backup;
    std::error_code ec;
    fs::create_directories(folder, ec);
    const std::wstring note = (folder / kNoteFile).wstring();
    DeleteFileW(note.c_str());
    const auto put = [&](const wchar_t* section, const std::wstring& key, const std::wstring& value) {
        WritePrivateProfileStringW(section, key.c_str(), value.c_str(), note.c_str());
    };
    put(L"moved", L"games", join(u.games));
    put(L"moved", L"played", join(u.played));
    put(L"moved", L"profiles", std::to_wstring(u.profiles));
    for (size_t i = 0; i < u.updated.size(); ++i)
        put(L"updated", std::to_wstring(i), u.updated[i].section + L"|" + u.updated[i].key + L"|" + u.updated[i].was + L"|" + u.updated[i].now);
    for (size_t i = 0; i < u.kept.size(); ++i)
        put(L"kept", std::to_wstring(i), u.kept[i].section + L"|" + u.kept[i].key + L"|" + u.kept[i].was + L"|" + u.kept[i].now);
    write_utf8(folder / kNoteText, join(upgrade_lines(u), L"\r\n") + L"\r\n");
    ini_put(ini.c_str(), kLauncher, kNoteKey, u.backup.c_str());
}

std::vector<SettingsUpgrade::Value> read_values(const std::wstring& note, const wchar_t* section) {
    std::vector<SettingsUpgrade::Value> out;
    for (int i = 0; i < 64; ++i) {
        const std::wstring line = ini_get(note.c_str(), section, std::to_wstring(i).c_str(), kIniAbsent);
        if (line == kIniAbsent)
            break;
        std::vector<std::wstring> parts;
        size_t start = 0;
        for (size_t bar; (bar = line.find(L'|', start)) != std::wstring::npos; start = bar + 1)
            parts.push_back(line.substr(start, bar - start));
        parts.push_back(line.substr(start));
        if (parts.size() == 4)
            out.push_back({parts[0], parts[1], label_of(parts[0], parts[1]), parts[2], parts[3]});
    }
    return out;
}

}  // namespace

const std::vector<ShippedChange>& shipped_changes() {
    // LMU's light glow (src/games/lmu/adapter.cpp): 1.2.x shipped x0.01 at Low and x0.003 at High, the night exposure
    // that left a trail behind other cars' tail lights; 2.0 ships x0.05 and x0.01 (manifest/sim-qvfr.ini).
    static const std::vector<ShippedChange> changes = {
        {L"experiment", L"lmu_dlss_glow_low_x10000", L"100", L"500", I18N(L"Le Mans Ultimate: light glow at Low (night exposure)")},
        {L"experiment", L"lmu_dlss_glow_high_x10000", L"30", L"100", I18N(L"Le Mans Ultimate: light glow at High (night exposure)")},
    };
    return changes;
}

int settings_version(const std::wstring& ini) {
    return static_cast<int>(GetPrivateProfileIntW(kLauncher, kVersionKey, 0, ini.c_str()));
}

SettingsUpgrade upgrade_settings(const std::wstring& ini, bool backup) {
    SettingsUpgrade u;
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES || settings_version(ini) >= kSettingsVersion)
        return u;
    const fs::path folder = fs::path(ini).parent_path();
    if (backup) {
        const fs::path to = unique_folder(folder / L"backup" / L"settings-before-2.0");
        if (!copy_settings_files(folder, to, false)) {
            u.error = L"the backup of sim-qvfr.ini into " + to.wstring() + L" failed: nothing was changed";
            return u;
        }
        u.backup = to.wstring();
    }
    upgrade_steps(ini, true, u);
    write_note(ini, u);
    return u;
}

std::vector<std::wstring> upgrade_lines(const SettingsUpgrade& u) {
    std::vector<std::wstring> out;
    if (!u.error.empty())
        out.push_back(L"settings upgrade: " + u.error);
    if (!u.ran)
        return out;
    out.push_back(L"settings upgrade: settings from an older Sim-QVFR brought up to settings_version " +
                  std::to_wstring(kSettingsVersion) + (u.backup.empty() ? L"" : L"; backup: " + u.backup));
    if (!u.games.empty())
        out.push_back(L"settings upgrade: each game's own settings came along: " + join(u.games, L", "));
    out.push_back(L"settings upgrade: saved profiles kept: " + std::to_wstring(u.profiles));
    for (const SettingsUpgrade::Value& v : u.updated)
        out.push_back(L"settings upgrade: updated [" + v.section + L"] " + v.key + L" " + v.was + L" -> " + v.now +
                      L" (the older release's shipped value, never changed)");
    for (const SettingsUpgrade::Value& v : u.kept)
        out.push_back(L"settings upgrade: kept [" + v.section + L"] " + v.key + L"=" + v.was + L" (changed by someone; this release ships " +
                      v.now + L")");
    if (!u.played.empty())
        out.push_back(L"settings upgrade: used with: " + join(u.played, L", "));
    return out;
}

bool settings_folder(const std::wstring& folder) {
    std::error_code ec;
    return !folder.empty() && fs::is_regular_file(fs::path(folder) / L"sim-qvfr.ini", ec);
}

bool import_settings(const std::wstring& ini, const std::wstring& from, SettingsUpgrade& out, std::wstring& error) {
    out = {};
    const fs::path folder = fs::path(ini).parent_path(), source = from;
    if (!settings_folder(from)) {
        error = L"no sim-qvfr.ini in " + from;
        return false;
    }
    std::error_code ec;
    if (fs::equivalent(folder, source, ec)) {
        error = L"that is this Sim-QVFR's own folder";
        return false;
    }
    // Ours first, in full (sessions too: the import brings its own).
    const fs::path backup = unique_folder(folder / L"backup" / L"settings-before-import");
    if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES && !copy_settings_files(folder, backup, true)) {
        error = L"the backup of this Sim-QVFR's settings into " + backup.wstring() + L" failed: nothing was imported";
        return false;
    }
    // Our mods' sections stay ours: what was picked and approved here, and their settings.
    std::vector<std::pair<std::wstring, std::vector<wchar_t>>> keep;
    if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES)
        for (const std::wstring& name : section_names(ini))
            if (mods_section(name))
                keep.emplace_back(name, section_block(ini, name));
    if (!copy_one(source / L"sim-qvfr.ini", ini)) {
        error = L"sim-qvfr.ini couldn't be copied from " + from;
        return false;
    }
    for (const std::wstring& name : section_names(ini))
        if (mods_section(name))
            WritePrivateProfileStringW(name.c_str(), nullptr, nullptr, ini.c_str());  // theirs name mods that aren't here
    for (const auto& [name, block] : keep)
        WritePrivateProfileSectionW(name.c_str(), block.data(), ini.c_str());
    // The other folder's version of the settings note isn't ours.
    WritePrivateProfileStringW(kLauncher, kNoteKey, nullptr, ini.c_str());

    // Each game's copy: an older games\<id>.ini to where this launcher keeps it (and kept as the older copy), a newer
    // games\<id>\sim-qvfr-<id>.ini over it (the newer of the two when a folder has both).
    std::vector<fs::path> copies = game_copies(source);
    std::stable_sort(copies.begin(), copies.end(), [&](const fs::path& a, const fs::path& b) {
        return (a.parent_path() == source / L"games") > (b.parent_path() == source / L"games");  // older ones first
    });
    for (const fs::path& p : copies) {
        const bool older = p.parent_path() == source / L"games";
        const std::wstring id = known_game(older ? p.stem().wstring() : p.parent_path().filename().wstring());
        if (id.empty())
            continue;
        if (older)
            copy_one(p, legacy_game_settings_file(ini, id));
        if (copy_one(p, game_settings_file(ini, id)))
            add_once(out.games, id);
    }
    for (const fs::path& p : ini_files(source / L"profiles"))
        copy_one(p, folder / L"profiles" / p.filename());
    for (const fs::path& p : ini_files(source / L"sessions"))
        copy_one(p, folder / L"sessions" / p.filename());

    out.backup = backup.wstring();
    upgrade_steps(ini, settings_version(ini) < kSettingsVersion, out);
    write_note(ini, out);
    return true;
}

SettingsUpgrade pending_upgrade_note(const std::wstring& ini) {
    SettingsUpgrade u;
    const std::wstring folder = ini_get(ini.c_str(), kLauncher, kNoteKey);
    if (folder.empty())
        return u;
    const std::wstring note = (fs::path(folder) / kNoteFile).wstring();
    if (GetFileAttributesW(note.c_str()) == INVALID_FILE_ATTRIBUTES)
        return u;
    u.ran = true;
    u.backup = folder;
    u.games = split(ini_get(note.c_str(), L"moved", L"games"));
    u.played = split(ini_get(note.c_str(), L"moved", L"played"));
    u.profiles = static_cast<int>(GetPrivateProfileIntW(L"moved", L"profiles", 0, note.c_str()));
    u.updated = read_values(note, L"updated");
    u.kept = read_values(note, L"kept");
    return u;
}

void clear_upgrade_note(const std::wstring& ini) { WritePrivateProfileStringW(kLauncher, kNoteKey, nullptr, ini.c_str()); }

std::vector<std::wstring> upgrade_played_games(const std::wstring& ini) {
    return split(ini_get(ini.c_str(), kLauncher, kPlayedKey));
}

}  // namespace simqvfr::launcher
