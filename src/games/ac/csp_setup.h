// Custom Shaders Patch (CSP) in an Assetto Corsa folder: installed, and its single-pass stereo (one pass draws both eyes),
// which the AC mod can't work with. Header-only, read by the mod (mod_release_logic.h: its refusal before start) and by
// the launcher (the Game tab's Assetto Corsa card says the same before a race). Reads files only.
#pragma once

#include <cstdlib>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX  // (std::min / std::max in the headers that include this)
#endif
#include <windows.h>
#include <shlobj.h>

namespace acmod {

// A vr_tweaks.ini value as GetPrivateProfileString gives it ("1 ; Active ..."): its leading integer, -1 when unset/none.
inline int csp_flag(const std::string& value) {
    size_t i = 0;
    while (i < value.size() && (value[i] == ' ' || value[i] == '\t'))
        ++i;
    if (i >= value.size() || value[i] < '0' || value[i] > '9')
        return -1;
    return std::atoi(value.c_str() + i);
}

// CSP's effective switch: the player's file (Documents\Assetto Corsa\cfg\extension) over CSP's defaults
// (<game>\extension\config), else CSP's own default.
inline bool csp_effective(int user, int defaults, bool cspDefault) {
    if (user >= 0)
        return user != 0;
    if (defaults >= 0)
        return defaults != 0;
    return cspDefault;
}

struct CspSetup {
    bool installed = false;     // dwrite.dll and the extension folder in the game's folder
    int basicUser = -1, basicDefaults = -1;  // [BASIC] ENABLED (VR tweaks on at all; CSP's default 1)
    int spsUser = -1, spsDefaults = -1;      // [SINGLE_PASS_STEREO] ENABLED (CSP's default 0)
    std::string version;        // data_manifest.ini [VERSION] SHADERS_PATCH ("0.2.11"; empty: not found)
    int spsRealUser = -1, spsRealDefaults = -1;  // [SINGLE_PASS_STEREO_REAL] ENABLED (the newer CSP's; its default 1)
};

// A newer CSP (0.3.0 previews) keeps the switch in [SINGLE_PASS_STEREO_REAL] ENABLED: its defaults declare it, its
// [SINGLE_PASS_STEREO] holds variable rate shading only, and its [BASIC] ENABLED does nothing (CSP's own comment).
inline bool csp_sps_real(const CspSetup& c) {
    return c.spsRealDefaults >= 0;
}

// CSP's own defaults declare the switch: [SINGLE_PASS_STEREO_REAL] ENABLED (newer) or [SINGLE_PASS_STEREO] ENABLED
// (0.2.11). When neither is, a player's ENABLED=1 in Documents is a leftover this CSP doesn't read (issues 119, 127,
// 133: off in Content Manager, 1 in the old file).
inline bool csp_sps_readable(const CspSetup& c) {
    return csp_sps_real(c) || c.spsDefaults >= 0;
}

inline bool csp_single_pass(const CspSetup& c) {
    if (!c.installed) return false;
    if (csp_sps_real(c)) return csp_effective(c.spsRealUser, c.spsRealDefaults, true);
    return c.spsDefaults >= 0 && csp_effective(c.basicUser, c.basicDefaults, true) &&
           csp_effective(c.spsUser, c.spsDefaults, false);
}

// The vr_tweaks.ini key that decides single-pass stereo on this CSP (the refusal and the log name it).
inline const char* csp_sps_key(const CspSetup& c) {
    return csp_sps_real(c) ? "[SINGLE_PASS_STEREO_REAL] ENABLED" : "[SINGLE_PASS_STEREO] ENABLED";
}

// One vr_tweaks.ini flag (-1: no file, unset).
inline int csp_ini_flag(const std::wstring& file, const wchar_t* section, const wchar_t* key) {
    if (file.empty() || GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES)
        return -1;
    wchar_t v[64] = {};
    GetPrivateProfileStringW(section, key, L"", v, 64, file.c_str());
    std::string s;
    for (const wchar_t* c = v; *c; ++c)
        s += *c < 0x80 ? static_cast<char>(*c) : '?';
    return csp_flag(s);
}

// CSP in the game's folder `game` (dwrite.dll and its extension folder) and its VR tweaks: its defaults
// (<game>\extension\config\vr_tweaks.ini) and the player's in `userFile` (empty: none).
inline CspSetup read_csp_setup_at(const std::wstring& game, const std::wstring& userFile) {
    CspSetup c;
    const DWORD dll = GetFileAttributesW((game + L"\\dwrite.dll").c_str());
    const DWORD ext = GetFileAttributesW((game + L"\\extension").c_str());
    c.installed = dll != INVALID_FILE_ATTRIBUTES && !(dll & FILE_ATTRIBUTE_DIRECTORY) && ext != INVALID_FILE_ATTRIBUTES &&
                  (ext & FILE_ATTRIBUTE_DIRECTORY);
    const std::wstring defaults = game + L"\\extension\\config\\vr_tweaks.ini";
    c.basicDefaults = csp_ini_flag(defaults, L"BASIC", L"ENABLED");
    c.spsDefaults = csp_ini_flag(defaults, L"SINGLE_PASS_STEREO", L"ENABLED");
    c.basicUser = csp_ini_flag(userFile, L"BASIC", L"ENABLED");
    c.spsUser = csp_ini_flag(userFile, L"SINGLE_PASS_STEREO", L"ENABLED");
    c.spsRealDefaults = csp_ini_flag(defaults, L"SINGLE_PASS_STEREO_REAL", L"ENABLED");
    c.spsRealUser = csp_ini_flag(userFile, L"SINGLE_PASS_STEREO_REAL", L"ENABLED");
    wchar_t v[64] = {};
    GetPrivateProfileStringW(L"VERSION", L"SHADERS_PATCH", L"", v, 64,
                             (game + L"\\extension\\config\\data_manifest.ini").c_str());
    for (const wchar_t* ch = v; *ch; ++ch)
        c.version += *ch < 0x80 ? static_cast<char>(*ch) : '?';
    return c;
}

// The same with the player's file in Documents (Documents\Assetto Corsa\cfg\extension\vr_tweaks.ini, named in
// `userFile`).
inline CspSetup read_csp_setup(const std::wstring& game, std::wstring& userFile) {
    PWSTR docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs)
        userFile = std::wstring(docs) + L"\\Assetto Corsa\\cfg\\extension\\vr_tweaks.ini";
    CoTaskMemFree(docs);
    return read_csp_setup_at(game, userFile);
}

}  // namespace acmod
