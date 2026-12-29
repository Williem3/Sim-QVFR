// Launch checks: what would stop Sim-QVFR working at the next launch, found before it, each with
// what to do about it (the launcher's Launch checks pane and its action bar badge). The checks are
// pure (preflight_checks); the scans that gather their input are the small Windows functions below
// and launcher_preflight (main.cpp).
//
// - The game build: Sim-QVFR patches the game builds its addresses were taken from (games/<id>/game.h).
//   After a game update the layer refuses to patch and ACE runs unchanged; the launcher says so first.
// - Steam running and ACE closed (the launch refuses otherwise).
// - The launcher running as administrator: the game inherits it, and the OpenXR loader in an elevated game
//   ignores the launch's layer folder (XR_API_LAYER_PATH). The launch registers its layers in HKLM for the game
//   (explicit_layers.h), so it's a note; with that off (elevated_registration=0) the game starts on the desktop.
// - Cheeky Foveated DLSS's loader (dxgi.dll, version.dll) left in the game folder (Sim-QVFR no longer runs Cheeky):
//   ACE fails to start with it.
// - Sim-QVFR's Turbo mode and OpenXR Toolkit's both on (two turbos stacked): Toolkit's off; Sim-QVFR's with
//   VectorXR's layer in the launch: a note that it stays off.
// - Eye tracked foveation without eye tracking at the last launch.
// - A game that reaches OpenXR through OpenComposite (ACC): OpenComposite's openvr_api.dll in its folder. A game a mod
//   adds through OpenVR (its mod.json "openvr"): that, or the mod's own file, which the check's Fix puts in place.
// - A game the launcher starts through another program (GameInfo::launchExe): that program beside the exe.
#pragma once

#include <string>
#include <vector>

#include "../games/game.h"
#include "launch_plan.h"
#include "openvr_dll.h"
#include "settings.h"

namespace simqvfr::launcher {

inline constexpr char kToolkitLayer[] = "XR_APILAYER_MBUCCHIA_toolkit";
inline constexpr wchar_t kReleasesUrl[] = L"https://github.com/Williem3/Sim-QVFR/releases";

// Pending: still being found out (the exe's hash). Ok and Pending never hold a launch back.
enum class CheckTone { Ok, Warn, Bad, Pending };
// What a check's button does (the window carries it out).
// ChooseGameFolder: a folder picker for the game's folder, saved as [launcher] game_dir_<id> (game_folder_exe).
// InstallOpenVr: OpenComposite (or the mod's own file) into a mod's game's openvr_api.dll (fix_openvr_dll, openvr_dll.h).
enum class CheckFix { None, OpenReleases, StartSteam, ShowFile, OpenLayers, TurboOff, OpenDlss, OpenFoveation, OpenGuide, ChooseGameFolder,
                      InstallOpenVr };
inline constexpr wchar_t kOpenCompositeGuideUrl[] =
    L"https://github.com/Williem3/Sim-QVFR/blob/main/docs/acc-opencomposite.md";
// Assetto Corsa's guide (a game another program starts): its OpenComposite steps (system\x64) and its setup.
inline constexpr wchar_t kAcGuideUrl[] = L"https://github.com/Williem3/Sim-QVFR/blob/main/docs/guides/assetto-corsa.md";
inline constexpr wchar_t kAcOpenCompositeGuideUrl[] =
    L"https://github.com/Williem3/Sim-QVFR/blob/main/docs/guides/assetto-corsa.md#1-opencomposite-for-assetto-corsa";
// The guides above as a package ships them (package.ps1 copies docs\guides\*.md beside the launcher): a link into this
// repository's docs on GitHub's main branch is read from the launcher's folder when the file is there (a test build's
// guide isn't on main yet), else from GitHub. `url`'s file under `launcherFolder` (the anchor dropped), a plain file
// only; empty: not there, or not a link into the repository's docs.
std::wstring local_guide(const std::wstring& launcherFolder, const std::wstring& url);

struct Check {
    std::string id;  // stable: the tests' and the log's name for it
    CheckTone tone = CheckTone::Ok;
    std::wstring title, detail;
    CheckFix fix = CheckFix::None;
    std::wstring fixLabel, fixTarget;  // the button's label; ShowFile's file
    bool confirm = false;  // Launch asks before starting the game (it would crash, or run without Sim-QVFR)
};

enum class BuildState { Unknown, Hashing, Supported, Unsupported };
// The game's openvr_api.dll (GameInfo::openComposite): OpenComposite's, Valve's, missing, or not looked at.
enum class OpenComposite { Unknown, Installed, Valve, Missing };
enum class LaunchMode { Off, Qvfr };

struct PreflightInput {
    std::wstring gameExe;  // empty: not found
    // GameInfo::launchExe (the program the launcher starts in the exe's place) found beside gameExe; false: it isn't
    // there, and the launch would refuse.
    bool launchExeFound = true;
    BuildState build = BuildState::Unknown;
    LaunchMode mode = LaunchMode::Qvfr;
    bool steamRunning = true, gameRunning = false;
    bool gameHasLayer = false;  // the running game loaded Sim-QVFR (runtime.ini's live_pid is that process)
    bool gameStarting = false;  // the running game is the one the window just launched, Sim-QVFR not loaded in it yet
    std::vector<std::wstring> cheekyLoaders;  // Cheeky's loader DLLs in the game folder
    LayerPlan layers;      // the launch's layers (plan_layers)
    int toolkitTurbo = -1; // OpenXR Toolkit's Turbo mode for ACE: 1 on, 0 off, -1 not set (or no Toolkit)
    // ACE 0.10's VR video settings (Saved Games\ACE\vr.videosettings, games/ace/vr_settings.h): Single pass stereo and
    // quad views, 1 on, 0 off, -1 unknown (another game, no file yet, a format not read).
    int aceSinglePassStereo = -1, aceQuadViews = -1;
    bool turbo = false;    // Sim-QVFR's own Turbo mode ([cpu] turbo, layer/turbo.h)
    bool eyeTracked = true;
    EyeTracker eyeTracker = EyeTracker::Unknown;
    int sessionFocus = -1;  // RuntimeInfo::sessionFocus
    OpenComposite openComposite = OpenComposite::Unknown;  // only for a game that needs it
    // A game a mod adds with an "openvr" block (games::ModGame::openvrDll; openvr_dll.h), in place of openComposite's
    // check: its openvr_api.dll (`path`, as `found`), whether the mod provides its own file (else OpenComposite), and
    // what the Fix would copy in (`source`: the mod's own file, when it provides one and its folder has it; empty: none;
    // OpenComposite is never copied: the check links the guide).
    struct OpenVr {
        bool on = false;
        OpenVrDll found = OpenVrDll::Missing;
        std::wstring path, source;
        bool modProvides = false;
    } openvr;
    // Sim-QVFR's own DLSS ([dlss] on, a game with GameFeatures::sideLoadedDlss, QVFR): whether multi-view rendering,
    // which it needs, is on, and its nvngx_dlss.dll (dlss_dll_path): the one Sim-QVFR includes (ownDlssIncluded) or the
    // one the player chose; found, its version.
    bool ownDlss = false, ownDlssIncluded = true, ownDlssFound = false;
    std::wstring ownDlssPath, ownDlssVersion;
    // ACE's four views ([experiment] ace_multiview on, a QVFR launch): the shader compiler as the core will find it
    // (dxc::find_folder: the first of its places with a good dxcompiler.dll, else Sim-QVFR's own), its dxcompiler.dll
    // and the dxil.dll beside it, each its dxc::FileState as an int (4: there and an x64 DLL); -1: not looked at.
    std::wstring dxcompilerPath, dxilPath;
    int dxcompilerState = -1, dxilState = -1;
    // The game's own Sim-QVFR mod (mods\<id>\mod.json) when it is older than this Sim-QVFR runs
    // (version_compare.h first_party_mod_floor): its name, its version and the oldest one this Sim-QVFR runs. Empty: fine.
    std::wstring modTooOldName, modTooOldVersion, modFloor;
    bool elevated = false;  // the launcher runs as administrator (above medium integrity): the game would too
    bool elevatedRegistration = true;  // then the launch's layers are registered in HKLM for it (explicit_layers.h)
    std::wstring parent;    // the program that started the launcher ("explorer.exe"); empty: unknown
};

// The lowest DLSS (nvngx_dlss.dll) major version Sim-QVFR's own DLSS is made for: the 310 series, DLSS 4.
inline constexpr int kDlssMinMajor = 310;
// A file version's major number ("310.9.1.0" -> 310), -1 for none.
int version_major(const std::wstring& version);

std::vector<Check> preflight_checks(const PreflightInput& in);

// The worst tone among `checks` (Pending counts as Ok), and the first check with it.
CheckTone worst_tone(const std::vector<Check>& checks);
const Check* first_with(const std::vector<Check>& checks, CheckTone tone);

// The build an exe hash is: Hashing while `sha` is empty and `hashing`, Unknown if it is empty otherwise.
BuildState build_state(const std::string& sha, bool hashing);

// This process runs above medium integrity (as administrator): the OpenXR loader's own test, which then ignores
// XR_API_LAYER_PATH in the game it starts, so the launch's layers aren't found and the game starts flat.
bool launcher_elevated();
// The exe name of the process that started this one, empty if it has exited or can't be found.
std::wstring parent_process_name();

// The game's folder (the one Steam's Browse local files opens, holding GameInfo::exeFolder\exeName) from a folder
// the user picked: that folder; the folder the exe sits in, taken up to the game's; or Steam's steamapps\common (or its
// library) with the game's folder inside. Empty if none of them holds the game's exe.
std::wstring game_folder_from(const std::wstring& picked, const games::GameInfo& game);

// The file version `path` carries ("310.9.1.0"), empty without one.
std::wstring file_version(const std::wstring& path);
// Whose openvr_api.dll `path` is: Valve's has its version information, OpenComposite's names itself.
OpenComposite open_composite(const std::wstring& path);
// dxgi.dll and version.dll in `gameFolder` that are Cheeky Foveated DLSS's loader (they name Cheeky).
std::vector<std::wstring> cheeky_loaders(const std::wstring& gameFolder);
// OpenXR Toolkit's per-app settings (HKCU\SOFTWARE\OpenXR_Toolkit\<app>) for the app whose "module" is
// `exe`: its "turbo" value, or -1. TurboOff writes 0 there; false if it cannot.
int toolkit_turbo(const std::wstring& exe);
bool toolkit_turbo_off(const std::wstring& exe);

}  // namespace simqvfr::launcher
