#include "mod_loader.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

#include "../json.h"
#include "../log.h"
#include "../module_path.h"
#include "../version_compare.h"
#include "launcher_version.h"

namespace simqvfr::mod_api {

std::wstring mods_folder() {
    const std::filesystem::path core = module_folder(reinterpret_cast<const void*>(&mods_folder));
    const bool inLayer = _wcsicmp(core.filename().c_str(), L"layer") == 0;
    return ((inLayer ? core.parent_path() : core) / L"mods").wstring();
}

std::wstring mod_dll_path(const wchar_t* folder, const wchar_t* dll) {
    return (std::filesystem::path(mods_folder()) / folder / dll).wstring();
}

namespace {

std::string narrow(const std::wstring& w) {
    std::string out;
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    out.resize(n > 0 ? static_cast<size_t>(n) : 0);
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

}  // namespace

std::unique_ptr<PluginAdapter> load_mod_dll(const std::wstring& path, const games::GameInfo* game, std::string& why,
                                           const std::string& modId, bool firstParty) {
    if (!std::filesystem::path(path).is_absolute()) {
        why = "not a full path: " + narrow(path);
        return nullptr;
    }
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        why = "no mod at " + narrow(path);
        return nullptr;
    }
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
        why = "the mod won't load (error " + std::to_string(GetLastError()) + "): " + narrow(path);
        return nullptr;
    }
    const auto entry = reinterpret_cast<SqvfrModEntry>(GetProcAddress(module, SQVFR_MOD_ENTRY_NAME));
    if (!entry) {
        why = std::string("the mod has no ") + SQVFR_MOD_ENTRY_NAME + " export: " + narrow(path);
        return nullptr;
    }
    return PluginAdapter::load(game, entry, why, modId, firstParty);
}

namespace {

// What the trust check is given for the mod at `path` (load_checked_mod, recheck_online): everything but the other
// files in its folder, which load_checked_mod holds open itself.
TrustInput gather_trust_input(const std::wstring& path, const std::wstring& id, const std::wstring& ini,
                              const games::GameInfo* game, bool firstPartyPath, bool onlineLaunch) {
    static const bool coreOfficial = module_officially_signed(reinterpret_cast<const void*>(&mods_folder));
    TrustInput in;
    in.mod = read_mod_facts(path);
    in.approval = read_mod_approval(ini, id);
    in.coreOfficial = coreOfficial;
    // A first-party id with a file the package didn't ship (a zip that claims "scs") is judged as third-party.
    // (or one of its own updates, recorded by the launcher's mod updater on an unsigned build: record_first_party_update)
    in.firstPartyPath = firstPartyPath && (shipped_by_package(path, in.mod.sha256) ||
                                           recorded_first_party_update(ini, id, in.mod.sha256));
    in.onlineLaunch = onlineLaunch;
    in.firstPartyId = first_party_mod(id);
    in.modAddedGame = game && games::mod_game(game) != nullptr;
    // Its tier, from the mod.json beside it: one that patches game code never runs while an anti-cheat runs (and,
    // online, one whose mod.json can't be read doesn't either).
    const ManifestFlags manifest = read_manifest_flags(std::filesystem::path(path).parent_path().wstring());
    in.patchesGameCode = manifest.patchesGameCode;
    in.manifestUnreadable = !manifest.readable;
    // (never a file of the package's own mods folder, whatever folder the user named)
    in.developerFolder = in_developer_folder(path, developer_folder(ini)) && !in_developer_folder(path, mods_folder());
    if (in.developerFolder)
        in.firstPartyPath = false;  // a developer's build is theirs, whatever id it gives itself
    return in;
}

}  // namespace

TrustVerdict recheck_online(const std::wstring& path, const std::wstring& id, const std::wstring& ini,
                            const games::GameInfo* game, bool firstPartyPath) {
    TrustInput in = gather_trust_input(path, id, ini, game, firstPartyPath, true);
    in.foreignCompanion =
        narrow(foreign_companion_dll(path, in.mod.signatureTrusted ? in.mod.thumbprint : std::wstring()));
    return decide_mod_trust(in);
}

std::unique_ptr<PluginAdapter> load_checked_mod(const std::wstring& path, const std::wstring& id, const std::wstring& ini,
                                                const games::GameInfo* game, bool firstPartyPath, bool onlineLaunch,
                                                TrustVerdict& verdict, std::string& why, const std::wstring& core) {
    verdict = {};
    if (!std::filesystem::path(path).is_absolute()) {
        why = "not a full path: " + narrow(path);
        verdict.why = why;
        return nullptr;
    }
    // Held open, others only reading, from the check until LoadLibraryExW has mapped it: the file checked is the file
    // loaded (no write, rename or delete in between).
    HANDLE hold = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (hold == INVALID_HANDLE_VALUE) {
        why = (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? "no mod at "
                                                                                                 : "the mod can't be opened: ") +
              narrow(path);
        verdict.why = why;
        return nullptr;
    }
    // A mod made for a newer Sim-QVFR may call host services this core doesn't have: never loaded.
    const std::string tooOld = mod_needs_newer_core(std::filesystem::path(path).parent_path().wstring(), core);
    if (!tooOld.empty()) {
        CloseHandle(hold);
        why = tooOld;
        verdict.why = why;
        return nullptr;
    }
    TrustInput in = gather_trust_input(path, id, ini, game, firstPartyPath, onlineLaunch);
    // Online: every other DLL in its folder is held open (others only reading) until the mod is mapped, and must be
    // signed by the mod's own certificate (Windows loads a mod's imports from its folder).
    std::vector<HANDLE> companions;
    if (onlineLaunch) {
        bool listed = false;
        for (const std::wstring& file : companion_files(path, listed)) {
            HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                in.foreignCompanion = narrow(std::filesystem::path(file).filename().wstring()) + " (can't be opened)";
            else
                companions.push_back(h);
        }
        if (!listed)
            in.foreignCompanion = "(the folder can't be listed)";
        if (in.foreignCompanion.empty())
            in.foreignCompanion =
                narrow(foreign_companion_dll(path, in.mod.signatureTrusted ? in.mod.thumbprint : std::wstring()));
        logf("mod %ls: an online launch: the file %s, signer %ls (%ls)%s", id.c_str(), in.mod.sha256.c_str(),
             in.mod.signer.empty() ? L"none" : in.mod.signer.c_str(),
             in.mod.thumbprint.empty() ? L"unsigned" : in.mod.thumbprint.c_str(),
             in.manifestUnreadable ? ", its mod.json unreadable" : "");
    }
    verdict = decide_mod_trust(in);
    std::unique_ptr<PluginAdapter> mod;
    if (verdict.trust == ModTrust::Refused)
        why = verdict.why;
    else
        mod = load_mod_dll(path, game, why, narrow(id),
                           verdict.trust == ModTrust::Official || verdict.trust == ModTrust::FirstPartyUnsignedBuild);
    CloseHandle(hold);
    for (HANDLE h : companions)
        CloseHandle(h);
    if (mod) {  // its own settings, for the headset menu
        LoadedModSettings settings = read_loaded_mod_settings(id, std::filesystem::path(path).parent_path().wstring());
        if (!settings.error.empty())
            logf("mod %ls: settings.json not used (%ls): no headset menu page", id.c_str(), settings.error.c_str());
        else if (!settings.settings.empty())
            logf("mod %ls: %zu settings in settings.json, its own page in the headset menu (%ls)", id.c_str(),
                 settings.settings.size(), settings.name.c_str());
        note_loaded_mod(std::move(settings));
    }
    return mod;
}

namespace {

// A small text file (at most 256 KB, as the launcher reads them), or false.
bool read_small(const std::filesystem::path& path, std::string& text) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || std::filesystem::file_size(path, ec) > 256 * 1024)
        return false;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream s;
    s << in.rdbuf();
    text = s.str();
    return true;
}

std::wstring utf8_wide(const std::string& s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::mutex loadedMutex;
std::vector<LoadedModSettings> loaded;

}  // namespace

std::wstring core_version() {
    const std::string v = SIM_QVFR_VERSION;
    return std::wstring(v.begin(), v.end());
}

std::string mod_needs_newer_core(const std::wstring& modFolder, const std::wstring& core) {
    std::string text;
    json::Value root;
    if (modFolder.empty() || !read_small(std::filesystem::path(modFolder) / L"mod.json", text) || !json::parse(text, root) ||
        root.type != json::Value::Type::Object)
        return {};
    // One of Sim-QVFR's own mods older than this core runs (version_compare.h first_party_mod_floor): refused too.
    const std::string id = root.string_at("id"), version = root.string_at("version");
    if (id.size() <= 40 && version.size() <= 40 && mod_older_than_floor(utf8_wide(id), utf8_wide(version)))
        return "this Sim-QVFR (" + narrow(core) + ") needs the " + id + " mod " + narrow(first_party_mod_floor(utf8_wide(id))) +
               " or newer, this is " + version + ": update the mod (Settings > Mods)";
    const std::string floor = root.string_at("minSimQvfr");
    if (floor.size() > 40 || !core_older_than(utf8_wide(floor), core))
        return {};
    return "it needs Sim-QVFR " + floor + " or newer (its mod.json minSimQvfr), this is " + narrow(core) +
           ": update Sim-QVFR first";
}

LoadedModSettings read_loaded_mod_settings(const std::wstring& id, const std::wstring& folder) {
    LoadedModSettings m;
    m.id = id;
    m.name = id;
    std::string text;
    json::Value root;
    if (read_small(std::filesystem::path(folder) / L"mod.json", text) && json::parse(text, root) &&
        root.type == json::Value::Type::Object) {
        std::wstring name = utf8_wide(root.string_at("name"));
        name.erase(std::remove_if(name.begin(), name.end(), [](wchar_t c) { return c < 0x20; }), name.end());
        if (name.size() > 60)
            name.resize(60);
        if (!name.empty())
            m.name = name;
    }
    text.clear();
    if (read_small(std::filesystem::path(folder) / L"settings.json", text) &&
        !parse_mod_settings(text, m.settings, m.error))
        m.settings.clear();
    return m;
}

void note_loaded_mod(LoadedModSettings mod) {
    std::lock_guard guard(loadedMutex);
    for (LoadedModSettings& m : loaded)
        if (m.id == mod.id) {
            m = std::move(mod);
            return;
        }
    loaded.push_back(std::move(mod));
}

std::vector<LoadedModSettings> loaded_mod_settings() {
    std::lock_guard guard(loadedMutex);
    return loaded;
}

}  // namespace simqvfr::mod_api
