#include "settings.h"

#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <string>
#include <vector>

#include <windows.h>

#include "../games/game.h"
#include "../ini.h"

// Per-game copies of the settings: store, restore, seed and switch (settings.h "Per-game settings").
namespace simqvfr::launcher {

namespace {

// The key's value, kIniAbsent when it isn't there.
std::wstring ini_value(const std::wstring& ini, const std::wstring& section, const std::wstring& key) {
    return ini_get(ini.c_str(), section.c_str(), key.c_str(), kIniAbsent);
}

// A game's copy written in one go (each WritePrivateProfileString rewrites the whole file): its keys by section, in
// the ANSI code page as WritePrivateProfileString writes a new file, through a temporary file so a copy is never half
// written.
bool write_game_copy(const std::wstring& file, const std::vector<ProfileKey>& keys) {
    std::vector<std::wstring> sections;
    for (const ProfileKey& k : keys)
        if (std::find(sections.begin(), sections.end(), k.section) == sections.end())
            sections.push_back(k.section);
    std::wstring text;
    for (const std::wstring& section : sections) {
        text += L"[" + section + L"]\r\n";
        for (const ProfileKey& k : keys)
            if (k.section == section)
                text += k.key + L"=" + k.value + L"\r\n";
    }
    const int bytes = WideCharToMultiByte(CP_ACP, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string ansi(static_cast<std::size_t>(std::max(bytes, 0)), '\0');
    if (bytes > 0)
        WideCharToMultiByte(CP_ACP, 0, text.c_str(), static_cast<int>(text.size()), ansi.data(), bytes, nullptr, nullptr);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(file).parent_path(), ec);
    const std::wstring temp = file + L".new";
    HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const bool ok = WriteFile(h, ansi.data(), static_cast<DWORD>(ansi.size()), &written, nullptr) && written == ansi.size();
    CloseHandle(h);
    if (!ok || !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp.c_str());
        return false;
    }
    return true;
}

// The ini's per-game keys (as a profile of its settings) and its [profiles] current, for a game's copy.
std::vector<ProfileKey> game_copy_keys(const std::wstring& ini) {
    std::vector<ProfileKey> keys = settings_profile(load_settings(ini), L"game").keys;
    const std::wstring current = ini_value(ini, L"profiles", L"current");
    if (current != kIniAbsent)
        keys.push_back({L"profiles", L"current", current});
    return keys;
}

}  // namespace

// A game's first copy: the settings in use, with the sizes the game starts a fresh install with (GameInfo::defaults).
std::vector<ProfileKey> first_game_copy(std::vector<ProfileKey> keys, const std::wstring& gameId) {
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (_wcsicmp(games::wide_id(*all[i]).c_str(), gameId.c_str()) != 0)
            continue;
        const games::GameInfo::Defaults& d = all[i]->defaults;
        const std::pair<const wchar_t*, int> sizes[] = {{L"periphery_scale", d.periphery}, {L"focus_density", d.density},
                                                        {L"focus_percent", d.focusWidth}, {L"focus_height_percent", d.focusHeight}};
        for (const auto& [key, value] : sizes) {
            if (value <= 0)
                continue;
            const std::wstring text = std::to_wstring(value);
            bool found = false;
            for (ProfileKey& k : keys)
                if (_wcsicmp(k.section.c_str(), L"experiment") == 0 && _wcsicmp(k.key.c_str(), key) == 0) {
                    k.value = text;
                    found = true;
                }
            if (!found)
                keys.push_back({L"experiment", key, text});
        }
        // A game whose mod runs it through the upscaler service starts with it off (DlssSettings' default), whatever
        // another game left in use: the player turns it on for this game. Its first copy only; later ones keep theirs.
        if (all[i]->features.upscalerService) {
            bool found = false;
            for (ProfileKey& k : keys)
                if (_wcsicmp(k.section.c_str(), L"dlss") == 0 && _wcsicmp(k.key.c_str(), L"on") == 0) {
                    k.value = L"0";
                    found = true;
                }
            if (!found) keys.push_back({L"dlss", L"on", L"0"});
        }
        // A game whose switches became its own (Assetto Corsa: profiles.h own_switches_game) starts with frame
        // generation off as well. LMU's and ACE's first copies keep the settings in use, as before.
        if (own_switches_game(gameId)) {
            bool found = false;
            for (ProfileKey& k : keys)
                if (_wcsicmp(k.section.c_str(), L"experiment") == 0 && _wcsicmp(k.key.c_str(), L"framegen") == 0) {
                    k.value = L"0";
                    found = true;
                }
            if (!found) keys.push_back({L"experiment", L"framegen", L"0"});
        }
    }
    return keys;
}

namespace {

// The resets' lines this process hasn't said yet (run() says them in launch.txt), each once (the window's and run()'s
// tries at the same start say a failure once).
std::vector<std::wstring>& new_switches_lines() {
    static std::vector<std::wstring> lines;
    return lines;
}

}  // namespace

bool new_switches_due(const std::wstring& ini) {
    const std::vector<OwnSwitchesGame>& all = own_switches_games();
    return std::any_of(all.begin(), all.end(),
                       [&](const OwnSwitchesGame& n) { return ini_value(ini, L"launcher", n.marker) != L"1"; });
}

// A game whose DLSS and frame generation switches became its own in a release (Assetto Corsa's in its mod 0.9.22): its
// copy was made from another game's settings before (seed_game_settings), so either switch may hold that game's choice.
// Both are put off in its copy once, and in the ini when it is the game in use; [launcher] <marker> says it was done,
// so the player's own choice after it is kept, and <marker>_did what it turned off (the mod says it in its log).
SwitchesReset reset_new_switches(const std::wstring& ini) {
    SwitchesReset out;
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) return out;
    for (const OwnSwitchesGame& n : own_switches_games()) {
        if (ini_value(ini, L"launcher", n.marker) == L"1") continue;
        std::string id;
        for (const wchar_t* c = n.game; *c; ++c) id += static_cast<char>(*c);
        const games::GameInfo* game = games::game_by_id(id.c_str());
        const std::wstring name = game ? std::wstring(game->name) : std::wstring(n.game),
                           head = L"settings upgrade: " + name +
                                  L"'s DLSS and frame generation, once (another game's "
                                  L"choice its settings may hold from before they were its own): ";
        // Its copy, and the ini while it is the game in use (another game's switches in the ini are that game's).
        struct File {
            std::wstring path, label, shortName;
        };
        std::vector<File> files;
        const std::wstring copy = game_settings_file(ini, n.game);
        const bool hasCopy = GetFileAttributesW(copy.c_str()) != INVALID_FILE_ATTRIBUTES,
                   inUse = _wcsicmp(launcher_game_id(ini.c_str()).c_str(), n.game) == 0;
        if (hasCopy) files.push_back({copy, L"its copy " + std::filesystem::path(copy).filename().wstring(), L"copy"});
        if (inUse) files.push_back({ini, L"sim-qvfr.ini (" + name + L" the game in use)", L"ini"});
        bool ok = true;
        int changed = 0;
        std::wstring did;  // (plain ASCII: "copy: dlss on 1, framegen 1; ini: none")
        for (const File& f : files) {
            std::wstring what, short_;
            bool fileOk = true;
            for (const auto& sw : kOwnSwitches) {
                const std::wstring was = ini_value(f.path, sw[0], sw[1]);
                if (was == kIniAbsent || _wtoi(was.c_str()) == 0) continue;  // (absent: off by default)
                const bool written = WritePrivateProfileStringW(sw[0], sw[1], L"0", f.path.c_str()) != 0 &&
                                     ini_value(f.path, sw[0], sw[1]) == L"0";
                fileOk &= written;
                what += (what.empty() ? L"" : L", ") + std::wstring(L"[") + sw[0] + L"] " + sw[1] + L" " + was +
                        (written ? L" -> 0" : L" -> 0 FAILED");
                short_ += (short_.empty() ? L"" : L", ") +
                          std::wstring(sw[0] == std::wstring(L"dlss") ? L"dlss on " : L"framegen ") +
                          std::to_wstring(_wtoi(was.c_str()));
            }
            did += (did.empty() ? L"" : L"; ") + f.shortName + L": " + (short_.empty() ? L"none" : short_);
            if (what.empty()) continue;
            ++changed;
            ok &= fileOk;
            out.lines.push_back(head + f.label + L": " + what +
                                (fileOk ? L""
                                        : L" (the file read-only or locked: not marked done, tried again at the "
                                          L"next start)"));
        }
        if (!hasCopy) did += (did.empty() ? L"" : L"; ") + std::wstring(L"copy: none yet");
        if (!inUse) did += L"; ini: another game's, left alone";
        if (!changed) did = L"nothing on";
        if (ok && WritePrivateProfileStringW(L"launcher", n.marker, L"1", ini.c_str()) != 0) {
            ++out.games;
            WritePrivateProfileStringW(L"launcher", (std::wstring(n.marker) + L"_did").c_str(), did.c_str(),
                                       ini.c_str());
            out.lines.push_back(head +
                                (changed ? L"done" : L"nothing on to turn off (its copy and the ini as they were)") +
                                L"; [launcher] " + n.marker + L"=1 written (" + n.marker + L"_did=" + did +
                                L"): the player's own choice from now on kept");
        } else if (ok) {
            out.lines.push_back(head + L"[launcher] " + n.marker +
                                L"=1 couldn't be written (sim-qvfr.ini read-only or locked): tried again at the next "
                                L"start; " +
                                name + L"'s mod leaves both off until then");
        }
    }
    std::vector<std::wstring>& pending = new_switches_lines();
    for (const std::wstring& line : out.lines)
        if (std::find(pending.begin(), pending.end(), line) == pending.end()) pending.push_back(line);
    return out;
}

std::vector<std::wstring> take_new_switches_lines() {
    std::vector<std::wstring> lines;
    lines.swap(new_switches_lines());
    return lines;
}

bool store_game_settings(const std::wstring& ini, const std::wstring& gameId) {
    if (gameId.empty() || is_preset_name(gameId) || GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;
    return write_game_copy(game_settings_file(ini, gameId), game_copy_keys(ini));
}

namespace {

// A game's per-game `keys` (and its [profiles] current) into `into`: only the keys whose value differs are written (each
// write rewrites the whole ini, and between two games usually only a few differ).
bool apply_game_keys(const std::wstring& into, const std::vector<ProfileKey>& keys) {
    bool ok = true;
    for (const ProfileKey& k : keys)
        if ((per_game_key(k.section, k.key) || (k.section == L"profiles" && k.key == L"current")) &&
            ini_value(into, k.section, k.key) != k.value)
            ok &= WritePrivateProfileStringW(k.section.c_str(), k.key.c_str(), k.value.c_str(), into.c_str()) != 0;
    // A per-game key the copy doesn't hold (a setting newer than the copy, such as [quad] sharpen_percent): its default,
    // not the value the last game left in the ini, which would otherwise carry over into this game.
    static const std::vector<ProfileKey> defaults = settings_profile(Settings{}, L"defaults").keys;
    for (const ProfileKey& d : defaults) {
        const bool held = std::any_of(keys.begin(), keys.end(), [&](const ProfileKey& k) {
            return _wcsicmp(k.section.c_str(), d.section.c_str()) == 0 && _wcsicmp(k.key.c_str(), d.key.c_str()) == 0;
        });
        if (!held && per_game_key(d.section, d.key) && ini_value(into, d.section, d.key) != d.value)
            ok &= WritePrivateProfileStringW(d.section.c_str(), d.key.c_str(), d.value.c_str(), into.c_str()) != 0;
    }
    return ok;
}

}  // namespace

bool restore_game_settings(const std::wstring& ini, const std::wstring& gameId) {
    Profile stored;
    if (gameId.empty() || is_preset_name(gameId) || !load_profile_file(game_settings_file(ini, gameId), gameId, stored))
        return false;
    return apply_game_keys(ini, stored.keys);
}

bool launch_game_settings(const std::wstring& ini, const std::wstring& gameId, const std::wstring& into) {
    if (gameId.empty() || is_preset_name(gameId) || !CopyFileW(ini.c_str(), into.c_str(), FALSE))
        return false;
    if (_wcsicmp(launcher_game_id(ini.c_str()).c_str(), gameId.c_str()) == 0)  // the ini holds this game's settings
        return true;
    // Its copy, or (none yet) the settings in use with the sizes it starts with, as switch_game_settings would make it;
    // nothing is written beside the ini.
    Profile stored;
    const std::vector<ProfileKey> keys = load_profile_file(game_settings_file(ini, gameId), gameId, stored)
                                             ? stored.keys
                                             : first_game_copy(game_copy_keys(ini), gameId);
    bool ok = apply_game_keys(into, keys);
    ok &= WritePrivateProfileStringW(L"launcher", L"game", gameId.c_str(), into.c_str()) != 0;
    return ok;
}

int seed_game_settings(const std::wstring& ini) {
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES)
        return 0;
    // An older launcher's copies (games\<id>.ini) first, so a game that had one keeps its own settings.
    migrate_game_settings(ini);
    std::size_t count = 0;
    const games::GameInfo* const* all = games::all_games(count);
    int made = 0;
    std::vector<ProfileKey> keys;  // the settings in use, read once for every game that needs them
    for (std::size_t i = 0; i < count; ++i) {
        const std::wstring file = game_settings_file(ini, games::wide_id(*all[i]));
        if (GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES)
            continue;
        if (keys.empty())
            keys = game_copy_keys(ini);
        made += write_game_copy(file, first_game_copy(keys, games::wide_id(*all[i]))) ? 1 : 0;
    }
    return made;
}

int carry_game_settings_to_legacy(const std::wstring& ini, const std::wstring& backupFolder) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path games = game_settings_folder(ini);
    int carried = 0;
    for (fs::directory_iterator it(games, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        if (!it->is_directory(e) || it->is_symlink(e))
            continue;
        const std::wstring id = it->path().filename().wstring();
        const std::wstring copy = game_settings_file(ini, id), legacy = legacy_game_settings_file(ini, id);
        if (!fs::is_regular_file(copy, e))
            continue;
        if (fs::exists(legacy, e) && !backupFolder.empty()) {
            const fs::path kept = fs::path(backupFolder) / L"games" / fs::path(legacy).filename();
            fs::create_directories(kept.parent_path(), e);
            MoveFileExW(legacy.c_str(), kept.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        if (CopyFileW(copy.c_str(), legacy.c_str(), FALSE))
            ++carried;
    }
    return carried;
}

bool switch_game_settings(const std::wstring& ini, const std::wstring& fromId, const std::wstring& toId) {
    bool ok = store_game_settings(ini, fromId);
    if (GetFileAttributesW(game_settings_file(ini, toId).c_str()) == INVALID_FILE_ATTRIBUTES)  // none yet: it starts from
        ok &= !toId.empty() && !is_preset_name(toId) &&                                         // the settings in use and
              write_game_copy(game_settings_file(ini, toId), first_game_copy(game_copy_keys(ini), toId));  // its own sizes
    ok &= restore_game_settings(ini, toId);
    return ok;
}

}  // namespace simqvfr::launcher
