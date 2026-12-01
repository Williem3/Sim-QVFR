// A game that reaches OpenXR through OpenVR, and so through OpenComposite: the openvr_api.dll in its folder. ACC's is
// only checked (preflight.cpp, the guide); a game a mod adds with an "openvr" block in its mod.json
// ({ "dll": "x64\\openvr_api.dll", "provide": "opencomposite" | "<a file in the mod's folder>" }) also gets it put in
// place from the launch checks: SteamVR's file kept beside it (<dll>.sim-qvfr-backup, as the game settings files'
// backups are named), OpenComposite (one the player already has for another game: Sim-QVFR ships none) or the mod's own
// file copied in, and SteamVR's put back when the mod is removed. A file that is neither SteamVR's, OpenComposite's nor
// the mod's own (another mod's proxy, say) is named in the check and never overwritten.
#pragma once

#include <string>
#include <vector>

namespace simqvfr::launcher {

inline constexpr wchar_t kOpenVrBackupSuffix[] = L".sim-qvfr-backup";

// What is at a game's openvr_api.dll: nothing, SteamVR's (it names Valve), OpenComposite's (it names itself), the mod's
// own (`expected` byte for byte), or something else.
enum class OpenVrDll { Missing, Valve, OpenComposite, Expected, Other };

// `expected`: the mod's own file to compare with (its full path); empty: OpenComposite is what is wanted.
OpenVrDll classify_openvr_dll(const std::wstring& path, const std::wstring& expected = {});
// Whether `found` is what the game should have: the mod's own file when it provides one, else OpenComposite.
inline bool openvr_dll_ready(OpenVrDll found, bool modProvides) {
    return modProvides ? found == OpenVrDll::Expected : found == OpenVrDll::OpenComposite;
}

// The first of `candidates` (openvr_api.dll paths of other games) that is OpenComposite's; empty: none.
std::wstring find_open_composite(const std::vector<std::wstring>& candidates);

// `source` copied over `path`: SteamVR's file there first kept as <path>.sim-qvfr-backup (a backup already there is
// the original, and stays); written beside, then moved over it. Refused when the file there is Other (someone else's)
// or `source` isn't OpenComposite's or `expected`. Empty when done, else why.
std::wstring install_openvr_dll(const std::wstring& path, const std::wstring& source, const std::wstring& expected = {});

// The mod's removal: <path>.sim-qvfr-backup moved back over `path` when the file there now is ours (OpenComposite's,
// `expected`, or none). `restored` says whether it was. Empty when done or when there is no backup (nothing to do), else
// why it was left (Other there now: someone else's file, left with the backup beside it).
std::wstring restore_openvr_dll(const std::wstring& path, const std::wstring& expected, bool& restored);

}  // namespace simqvfr::launcher
