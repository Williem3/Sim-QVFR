// A game's openvr_api.dll put through OpenComposite, and back (openvr_dll.h).
#include "openvr_dll.h"

#include <filesystem>
#include <string_view>

#include <windows.h>

#include "../sha256_file.h"
#include "launch_plan.h"

namespace simqvfr::launcher {

namespace {

namespace fs = std::filesystem;

// SteamVR's own openvr_api.dll builds whose bytes name no Valve (no version resource), by size and SHA-256.
struct KnownValve {
    unsigned long long size;
    const char* sha256;
};
constexpr KnownValve kValveUnnamed[] = {
    {243200, "51fd601ca62cb40b55d73ec9436fc9bcf36d5c48f1d4fb65581b45a8c2ac6614"},  // OpenVR 0.9.12 (Automobilista 2's)
};

bool unnamed_valve_size(unsigned long long size) {
    for (const KnownValve& k : kValveUnnamed)
        if (k.size == size)
            return true;
    return false;
}

// `text` in the file as ASCII, or as UTF-16 (a version resource's strings: CompanyName "Valve Corporation").
bool names(const std::string& bytes, std::string_view text) {
    if (bytes.find(text) != std::string::npos)
        return true;
    std::string wide;
    for (char c : text) {
        wide += c;
        wide += '\0';
    }
    return bytes.find(wide) != std::string::npos;
}

bool same_bytes(const std::string& a, const std::wstring& otherPath) {
    std::string b;
    return !otherPath.empty() && read_file(otherPath, b, 0) && a == b;
}

std::wstring backup_of(const std::wstring& path) { return path + kOpenVrBackupSuffix; }

bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

}  // namespace

bool known_valve_openvr(unsigned long long size, const std::string& sha256) {
    for (const KnownValve& k : kValveUnnamed)
        if (k.size == size && sha256 == k.sha256)
            return true;
    return false;
}

OpenVrDll classify_openvr_dll(const std::wstring& path, const std::wstring& expected,
                              const std::vector<std::string>& accept) {
    std::string bytes;
    if (path.empty() || !read_file(path, bytes, 0))  // a DLL: no text-file cap
        return OpenVrDll::Missing;
    if (same_bytes(bytes, expected))
        return OpenVrDll::Expected;
    for (const std::string& text : accept)
        if (!text.empty() && names(bytes, text))
            return OpenVrDll::Accepted;
    if (names(bytes, "OpenComposite"))
        return OpenVrDll::OpenComposite;
    if (names(bytes, "Valve"))
        return OpenVrDll::Valve;
    if (unnamed_valve_size(bytes.size()) && known_valve_openvr(bytes.size(), sha256_file(path.c_str())))
        return OpenVrDll::Valve;
    return OpenVrDll::Other;
}

std::wstring install_openvr_dll(const std::wstring& path, const std::wstring& source, const std::wstring& expected,
                                const std::vector<std::string>& accept) {
    if (path.empty() || source.empty() || expected.empty())
        return L"no file of the mod's to put in place";
    if (classify_openvr_dll(source, expected) != OpenVrDll::Expected)
        return source + L" isn't the mod's own openvr_api.dll";
    const OpenVrDll there = classify_openvr_dll(path, expected, accept);
    if (there == OpenVrDll::Other)
        return path + L" is neither SteamVR's, OpenComposite's nor the mod's: it is left as it is";
    if (there == OpenVrDll::Accepted)
        return path + L" is a file the mod accepts in place of its own: it is left as it is";
    if (there == OpenVrDll::Expected)
        return {};  // already in place
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    // SteamVR's own, kept once: a backup already there is the original (a second install over OpenComposite keeps it).
    if (there == OpenVrDll::Valve && !exists(backup_of(path)) && !CopyFileW(path.c_str(), backup_of(path).c_str(), TRUE))
        return L"SteamVR's " + path + L" couldn't be kept as " + backup_of(path) + L" (error " +
               std::to_wstring(GetLastError()) + L"): nothing was changed";
    // Written beside, then moved over it: never a half-written DLL where the game loads it.
    const std::wstring staged = path + L".sim-qvfr-new";
    if (!CopyFileW(source.c_str(), staged.c_str(), FALSE))
        return L"couldn't write " + staged + L" (error " + std::to_wstring(GetLastError()) + L")";
    if (!MoveFileExW(staged.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(staged.c_str());
        return L"couldn't replace " + path + L" (error " + std::to_wstring(error) + L"; is the game running?)";
    }
    return {};
}

std::wstring restore_openvr_dll(const std::wstring& path, const std::wstring& expected, bool& restored,
                                const std::vector<std::string>& accept) {
    restored = false;
    if (path.empty() || !exists(backup_of(path)))
        return {};  // nothing of SteamVR's kept: nothing to put back
    const OpenVrDll there = classify_openvr_dll(path, expected, accept);
    if (there == OpenVrDll::Valve)
        return {};  // SteamVR's is there again already (Steam verified the game's files)
    if (there == OpenVrDll::Accepted)
        return {};  // put there after the mod's own (a standalone release's proxy, say): it stays, the backup beside it
    if (there == OpenVrDll::Other)
        return path + L" was changed since (it isn't OpenComposite's or the mod's): it is left, SteamVR's beside it as " +
               backup_of(path);
    if (!MoveFileExW(backup_of(path).c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return L"couldn't put SteamVR's " + path + L" back (error " + std::to_wstring(GetLastError()) +
               L"; is the game running?)";
    restored = true;
    return {};
}

}  // namespace simqvfr::launcher
