// A game that reaches OpenXR through OpenVR, and so through OpenComposite: the openvr_api.dll in its folder. ACC's is
// only checked (preflight.cpp, the guide). A game a mod adds with an "openvr" block in its mod.json
// ({ "dll": "x64\\openvr_api.dll", "provide": "opencomposite" | "<a file in the mod's folder>" }) is checked too: with
// "opencomposite" the player downloads it and puts it in place (the guide: Sim-QVFR ships and copies none); with the
// mod's own file, the launch check's Fix puts it in place, SteamVR's file kept beside it (<dll>.sim-qvfr-backup, as the
// game settings files' backups are named) and put back when the mod is removed. A file that is neither SteamVR's,
// OpenComposite's nor the mod's own (another mod's proxy, say) is named in the check and never overwritten. A file the
// mod accepts in place of its own ("accept": [{ "contains": "<text>" }]: a standalone release's proxy of the same mod,
// say) counts as ready, and the Fix and the mod's removal leave it as it is.
#pragma once

#include <string>
#include <vector>

namespace simqvfr::launcher {

inline constexpr wchar_t kOpenVrBackupSuffix[] = L".sim-qvfr-backup";

// What is at a game's openvr_api.dll: nothing, SteamVR's (it names Valve, or is a known build of Valve's that doesn't:
// known_valve_openvr), OpenComposite's (it names itself), the mod's own (`expected` byte for byte), one the mod accepts
// (it has one of the mod's `accept` texts), or something else.
enum class OpenVrDll { Missing, Valve, OpenComposite, Expected, Accepted, Other };

// Whether a file of `size` bytes and SHA-256 `sha256` (lowercase hex) is one of SteamVR's own openvr_api.dll builds
// that name no Valve (no version resource): OpenVR 0.9.12, which Automobilista 2 ships.
bool known_valve_openvr(unsigned long long size, const std::string& sha256);

// `expected`: the mod's own file to compare with (its full path); empty: OpenComposite is what is wanted. `accept`: the
// mod.json's "accept" texts (ASCII; found in the file as ASCII or UTF-16), checked before OpenComposite's name, since a
// proxy that loads OpenComposite may name it.
OpenVrDll classify_openvr_dll(const std::wstring& path, const std::wstring& expected = {},
                              const std::vector<std::string>& accept = {});
// Whether `found` is what the game should have: the mod's own file when it provides one, else OpenComposite; a file
// the mod accepts either way.
inline bool openvr_dll_ready(OpenVrDll found, bool modProvides) {
    if (found == OpenVrDll::Accepted)
        return true;
    return modProvides ? found == OpenVrDll::Expected : found == OpenVrDll::OpenComposite;
}

// The mod's own file `source` (byte for byte `expected`) copied over `path`: SteamVR's file there first kept as
// <path>.sim-qvfr-backup (a backup already there is the original, and stays); written beside, then moved over it.
// Refused when the file there is Other (someone else's) or Accepted (the mod's `accept`), or `source` isn't `expected`
// (nothing else is ever copied in). Empty when done, else why.
std::wstring install_openvr_dll(const std::wstring& path, const std::wstring& source, const std::wstring& expected,
                                const std::vector<std::string>& accept = {});

// The mod's removal: <path>.sim-qvfr-backup moved back over `path` when the file there now is ours (`expected`,
// OpenComposite's, or none). `restored` says whether it was. Empty when done, when there is no backup, or when the file
// there is one the mod accepts (left, with the backup beside it: nothing to do), else why it was left (Other there now:
// someone else's file, left with the backup beside it).
std::wstring restore_openvr_dll(const std::wstring& path, const std::wstring& expected, bool& restored,
                                const std::vector<std::string>& accept = {});

}  // namespace simqvfr::launcher
