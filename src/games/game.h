// Who a game is: what the launcher and the layer need to find, start and recognise it (src/games/README.md).
// Plain data with no Windows, OpenXR or D3D dependency, so the launcher and the layer share it. Each game
// defines its own in src/games/<id>/game.h; games.cpp lists them.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace simqvfr::games {

// What Sim-QVFR does in a game so far, beyond QVFR itself (four views, composed, following the gaze, the
// headset menu and overlay). The launcher greys the rest out, the headset menu leaves it out, and the layer keeps it
// off whatever the ini says.
struct GameFeatures {
    bool helmet;          // the helmet overlay ([helmet])
    bool liveResolution;  // resolution changes while the game runs (otherwise: at the next launch)
    bool fovCrop;         // the field of view crop ([crop])
    bool objectDetail;    // the object and tree detail slider ([experiment] object_detail), live
    // NVIDIA multi-view rendering ([experiment] multi_view, multi_view.h): each eye's pass draws its focus view too.
    bool multiView = false;
    // Runtime-composed quad views ([experiment] native_quad_views, layer/native_quad.cpp): on a Pimax or Varjo runtime,
    // the runtime composes the four views (a D3D11 game with separate views: LMU).
    bool nativeQuadViews = false;
    // Sharpening ([quad] sharpen_percent, live): AMD's CAS as the compositor resamples the views (compose_shader.h), and on
    // the periphery's copy when the runtime composes (focus_layer, native quad views). Every game's compositor has it.
    bool sharpening = false;
    // Sim-QVFR's own DLSS for a game that ships none, "side-loaded" ([dlss], engine/dlss_settings.h, live): NGX called
    // at the API level on the game's views (engine/dlss_views.h); needs the multi-view path (LMU).
    bool sideLoadedDlss = false;
    // QVFR through the D3D11 layer alone, the focus view drawn in each eye's pass (SCS Software's games:
    // scssoftware/corner.h): by NVIDIA's multi-view rendering on an RTX 20 series or newer, by Sim-QVFR's own (instancing)
    // elsewhere. It starts with the first frame that draws the world per eye: the menus and the garage show as without
    // Sim-QVFR. The launcher says so (its Rendering card, the overview, the launch log); not multiView's layout.
    bool layerMultiView = false;
    // One eye off ([quad] eye_off, live; quad/eye_off.h): an accessibility option for a player who sees with one eye.
    // The layer shows black in that eye for any game; a game with this also stops rendering most of it (LMU: no focus
    // view, its scene cut to a few pixels, no DLSS on it). Offered in the launcher and the headset menu only with this.
    bool eyeOff = false;
    // The focus mask ([quad] focus_mask, live; quad/focus_mask.h): the focus views skip rendering their pixels outside the
    // focus shape (pulled-in corners, rounding), so the launcher's and the headset menu's pixel counts leave them out.
    bool focusMask = false;
    // Night car lighting ([quad] car_light, quad/car_lighting.h; LMU's games/lmu/car_light.h): the cars relit after the
    // game's scene (lacquer highlights from the floodlights, ambient occlusion, the game's flat light scaled), switched on
    // at launch, its values live. Offered in the headset menu only with this.
    bool carLighting = false;
    // Road focus ([quad] focus_corridor and focus_corridor_width, live; GameAdapter::qvfr_set_focus_corridor): the focus
    // views render only a corridor along the road ahead and the player's car, with fixed foveation. Offered in the
    // launcher and the headset menu only with this (and fixed foveation).
    bool focusCorridor = false;
    // Periphery texture match ([quad] periphery_texture_match, live; ACE's replay_probe_set_eye_texture_match): the
    // periphery's textures sampled as sharp as the focus views', so see-through surfaces look the same in both.
    bool peripheryTextureMatch = false;
    // The showcase ([quad] stock, live; quad/showcase.h): the game switches between Stock and QVFR at a frame boundary,
    // for recording both in one session, and the overlay's A/B table compares them.
    bool showcase = false;
    // The GPU regulator ([regulator], quad/regulator_settings.h, live): the adapter makes QVFR (adapter_qvfr) and times its eye
    // passes, so it can take Periphery and Focus density down while frames run over a GPU time limit (rFactor 2).
    bool gpuRegulator = false;
    // Multi-view rendering in the game's own passes, always on (no player switch, the user's call MVR on an
    // RTX 20 series or newer, SMVR elsewhere): the launcher's Rendering card says how, the overlay's badge shows what each
    // frame drew (ACC's API path). Not multiView (the layer's layout: LMU).
    bool multiViewSwitch = false;
    // Quad views offered to the game ([experiment] quad_views_offer, at launch; layer/offered_quad.cpp): a game that renders
    // quad views itself when the runtime offers XR_VARJO_quad_views (ACE since 0.10) gets them on any runtime: the launcher
    // lists the extension in the launch's layer manifest, the layer runs the game's quad view session over a stereo one.
    bool quadViewsOffer = false;
    // With liveResolution: the focus views' sizes are live, the periphery's resolution applies at the game's next start
    // (a game that makes its eye images once per start: Assetto Corsa, a new acs.exe per race; its mod answers
    // qvfr_periphery_next_start 1). The launcher then says so for the periphery, as the headset menu's note does,
    // instead of "live up to the launch's". Appended 2026-12-09: false for every other game.
    // With fovCrop too, the FOV crop waits for the next start as well (the game takes its projection once, at its start):
    // the layer holds the launch's crop (layer/live_ini.cpp crop_held), the headset menu's View page and the launcher
    // say so.
    bool peripheryNextStart = false;
    // The game's mod runs its views through Sim-QVFR's upscaler service (mod.json "features": {"upscaler": true};
    // engine/upscale_service.h): the launcher shows the DLSS (or FSR) card with the controls the service honours (on,
    // the upscaler, the focus views' mode, the presets, the FSR version, texture sharpening); the headset menu's page
    // follows from the mod's own start (upscale::page_offered). Appended 2026-12-16: false for every other game.
    bool upscalerService = false;
    // Sim-QVFR's own frame generation ([experiment] framegen at launch, layer/framegen.h) offered for the game: the
    // launcher's Picture card and the headset menu's section (LMU, ACE, Assetto Corsa). Before 2026-12-17 the launcher
    // and the menu named LMU and ACE by id; this flag replaces those checks.
    bool frameGen = false;
    // With upscalerService: the game's mod applies no mip bias (the service hands one back; Assetto Corsa's hooks no
    // sampler state), so the DLSS / FSR card and the headset's DLSS page leave Texture sharpening out. Appended
    // 2026-12-17: false for every other game (a mod's game keeps the row: its mod may apply the bias).
    bool noTextureSharpening = false;
    // Lower periphery texture detail ([quad] periphery_detail_lower and periphery_detail_mips, live; the core's D3D12
    // multi-view service, d3d12_multiview.h Options::peripheryMip): the eyes sample their textures coarser mips, the
    // focus views the game's. Offered in the launcher and the headset menu only with this. Appended 2026-12-18.
    bool peripheryTextureDetail = false;
};

// Sim-QVFR's own DLSS inside the game's anti-aliasing chain (the SCS games: sideLoadedDlss with layerMultiView;
// scssoftware/corner.h CornerDlss): it needs the game's TAA on (the launcher sets it in the game's config before
// launch), and has no texture sharpening, light glow, other cars' motion or DLSS-NR (the launcher's card and the
// headset menu leave them out).
inline bool dlss_in_game_chain(const GameFeatures& f) { return f.sideLoadedDlss && f.layerMultiView; }

// How the layer offers the game its QVFR views (GameAdapter::qvfr_eye_columns, qvfr_one_view_size, qvfr_separate_views,
// layer/session.cpp), so the launcher checks the same image against the runtime's maximum size.
enum class QvfrImage {
    DoubleWide,     // ACE: one double-wide image, each eye an outer and a focus view side by side (half the maximum width)
    EyeColumns,     // ACC: double-wide, each eye a column of its outer view over its focus view
    OneViewSize,    // X-Plane: double-wide, each eye a column of two views at one size
    SeparateViews,  // LMU: each view an image of its own (the whole maximum width); with multi-view the focus view beside
                    // its eye (Views4Layout::beside_scale)
};

struct GameInfo {
    const char* id;              // "ace": its folder in src/games, and [launcher] game in the ini
    const wchar_t* name;         // "Assetto Corsa EVO", in the launcher and the headset notices
    const wchar_t* shortName;    // "ACE", in short messages
    const wchar_t* exeName;      // "AssettoCorsaEVO.exe": the process the layer recognises
    const wchar_t* steamFolder;  // its folder in steamapps\common
    const wchar_t* exeFolder;    // exeName's folder under steamFolder ("": steamFolder itself)
    const wchar_t* steamAppId;   // SteamAppId / SteamGameId for a launch from outside Steam
    const wchar_t* launchArgs;   // the command line that starts it in VR ("-vr")
    // A game that reaches OpenXR through OpenComposite: its openvr_api.dll under steamFolder, which the launcher checks
    // is OpenComposite's (docs/acc-opencomposite.md); null for a game with OpenXR of its own.
    const wchar_t* openComposite;
    GameFeatures features;
    const char* const* builds;   // the exe SHA-256s (lowercase hex) the game's addresses were taken from
    std::size_t buildCount;
    // The launcher has the Vulkan loader load the layer at the game's first vkCreateInstance (vk_early_layer.cpp): for
    // a game that creates its shaders before it starts OpenXR, so the layer's shader edits reach them (X-Plane). The
    // layer then sets the game up on load (GameAdapter::early_start), not at xrCreateInstance.
    bool earlyLoad = false;
    // The game's own crash reports, under %LOCALAPPDATA%: Unreal's crash reporter writes a folder per crash (the
    // minidump, CrashContext.runtime-xml, the game's log), which Report an issue zips when it falls in a session
    // (src/launcher/report.h). Null: none known.
    const wchar_t* crashReports = nullptr;
    // The game's anti-cheat processes (null-terminated; null: none): while one runs, or started the game, the layer only
    // logs (anticheat_running), unless the user chose to run Sim-QVFR with the anti-cheat (antiCheatStart).
    const wchar_t* const* antiCheat = nullptr;
    // The anti-cheat's bootstrapper next to the exe, which starts the game protected (null: none). With [launcher]
    // anticheat=1 the launcher starts the game through it and the layer runs as in any launch: Sim-QVFR patches game
    // code and the anti-cheat sees that as it is, so the user takes the risk of being kicked or banned.
    const wchar_t* antiCheatStart = nullptr;
    // The sizes a fresh install starts this game with, in percent (0: the launcher's own defaults): the periphery's
    // density, the focus views' density, the focus box's width and height. The launcher writes them into the game's
    // first copy of the settings (settings.cpp); a copy that exists is left alone.
    struct Defaults {
        int periphery = 0, density = 0, focusWidth = 0, focusHeight = 0;
    } defaults = {};
    // QVFR runs on builds other than `builds` too (a game update, a beta branch), from what OpenXR and Direct3D show.
    // The launcher then warns instead of saying Sim-QVFR stays off.
    bool anyBuild = false;
    QvfrImage qvfrImage = QvfrImage::DoubleWide;
    // The launcher leaves the game's stdout and stderr alone (no openxr-loader.log in the run folder, no XR_LOADER_DEBUG):
    // a game whose own output there grows by tens of MB a launch (rF2). [launcher] capture_game_output=1 captures anyway.
    bool quietGameOutput = false;
    // With anyBuild: whether QVFR runs on another build is decided at its start by the game's fingerprints (ACE:
    // games/ace/fingerprint.h), not known before the launch: the launcher's note says so.
    bool fingerprinted = false;
    // The file the launcher starts, in exeFolder, when it isn't exeName (null: exeName itself): a game whose Steam entry
    // starts a small program that then starts the process the layer recognises (a mod's mod.json "launchExe": AMS2.exe
    // starting AMS2AVX.exe). The launcher then follows exeName's process, as through an anti-cheat's bootstrapper.
    const wchar_t* launchExe = nullptr;
    // The launcher never starts it; another program does (Content Manager starts a new acs.exe per session), and the
    // layer's implicit registration loads it there (launcher/implicit_layer.h). The layer then sets itself up from its
    // own folder (layer/implicit_start.h); every other process without the launcher's variables leaves it inert.
    bool externalStart = false;
};

// The game's id as the ini and the launcher's maps hold it (ids are ASCII: widened char by char).
inline std::wstring wide_id(const GameInfo& game) {
    return std::wstring(game.id, game.id + std::char_traits<char>::length(game.id));
}

// Run with anti-cheat for `game` (the launcher's Online racing card), per game: [launcher] anticheat_<id>. Without that
// key, one of Sim-QVFR's own games takes the old shared [launcher] anticheat (so a choice made before it was per game
// carries over); a game a community mod adds never does: it needs its own anticheat_<id>=1.
bool anticheat_chosen(const wchar_t* ini, const GameInfo& game);
// The key anticheat_chosen reads for `game`: "anticheat_<id>".
std::wstring anticheat_key(const GameInfo& game);

// The environment variable the launcher sets for the game's process: SIM_QVFR_LAUNCH "direct:<the launcher's process
// id>" when it started the game's exe itself (no anti-cheat), "anticheat" when it started it through the anti-cheat's
// bootstrapper. The core takes "direct" only from the process that started it (its parent), so a process the game
// starts in turn (through its bootstrapper, say) doesn't inherit the mark.
inline constexpr wchar_t kLaunchVariable[] = L"SIM_QVFR_LAUNCH";
inline std::wstring launch_mark_value(bool viaAntiCheat, unsigned long launcherPid) {
    return viaAntiCheat ? std::wstring(L"anticheat") : L"direct:" + std::to_wstring(launcherPid);
}
// Whether `mark` (kLaunchVariable's value) says the launcher started this process directly: "direct:<pid>" with
// <pid> one of this process's nearest ancestors (`ancestors`, nearest first, 0: unknown; a game exe that starts its
// real process through a small stub of its own has the launcher as grandparent). A protected restart through the
// anti-cheat's bootstrapper isn't taken for direct: its parent is the bootstrapper, which anticheat_scan sees.
inline bool direct_launch_mark(const std::wstring& mark, const unsigned long (&ancestors)[3]) {
    const std::wstring prefix = L"direct:";
    if (mark.size() <= prefix.size() || mark.compare(0, prefix.size(), prefix) != 0)
        return false;
    const std::wstring digits = mark.substr(prefix.size());
    if (digits.size() > 10 || digits.find_first_not_of(L"0123456789") != std::wstring::npos)
        return false;
    const unsigned long long pid = std::stoull(digits);
    for (unsigned long a : ancestors)
        if (a != 0 && a == pid)
            return true;
    return false;
}

// What a launch's anti-cheat decides (adapters.cpp adapter_for). `running`: one of the game's own anti-cheat processes
// runs (its GameInfo::antiCheat, or a well-known anti-cheat that started this process: anticheat_scan); `chosen`: Run
// with anti-cheat (anticheat_chosen); `start`: the game has an anti-cheat bootstrapper (GameInfo::antiCheatStart);
// `modGame`: a game a community mod adds; `directLaunch`: the launcher started this process itself
// (direct_launch_mark); `elsewhere`: a well-known anti-cheat runs on the PC, not this game's, or the process list
// couldn't be read. `guarded`: Sim-QVFR only logs (nothing of ours in the game): only the game's own anti-cheat does
// that. `online`: the game's mod is judged as in an anti-cheat-protected launch (mod_trust.h: only a signed mod the
// player allowed online, that patches no game code). For a mod's game it fails closed: online unless the launcher
// started it directly and no anti-cheat is seen at all. Sim-QVFR's own games: as before (online exactly when their
// anti-cheat runs; `directLaunch` and `elsewhere` aren't theirs).
struct AntiCheatGate {
    bool guarded = false;
    bool online = false;
};
inline AntiCheatGate anticheat_gate(bool running, bool chosen, bool start, bool modGame, bool directLaunch = false,
                                    bool elsewhere = false) {
    AntiCheatGate g;
    g.guarded = running && !(chosen && start);
    g.online = running || (modGame && (elsewhere || (chosen && start) || !directLaunch));
    return g;
}

// A process name of a well-known anti-cheat (EasyAntiCheat, BattlEye, ...), checked for every game a mod adds besides
// its mod.json's own list, so a mod that leaves its game's anti-cheat out is still judged online.
bool known_anticheat(const wchar_t* processName);

// The games Sim-QVFR supports, in the launcher's order: its own, then the games community mods add (below).
const GameInfo* const* all_games(std::size_t& count);

// A game a mod adds (a "games" entry of its mod.json with an "exe": docs/architecture/mod-manager-plan.md "New games
// from mods"): found in the mods folder beside this module (mods\<id>\mod.json; the module's folder's parent when it is
// "layer") the first time the games are listed, and again by rescan_mod_games. A mod can't take a game Sim-QVFR has
// (its id or its exe), nor another mod's. Its GameInfo lives for the process: a removed mod's game stays listed until
// the launcher restarts. The core loads that mod's DLL for it (games/adapters.cpp), through the trust check.
struct ModGame {
    std::wstring modId, dll;  // its mods\<modId>\<dll>
    std::wstring folder;      // that mod's folder, in full (the package's mods\, or developer mode's developer folder)
    const GameInfo* game = nullptr;
    // Its look in the launcher (mod.json's game entry): "accent" "#rrggbb" (its tab's colour until the player picks
    // one), "icon" a PNG in the mod's folder (its Game tab's card; full path, empty: none).
    bool hasAccent = false;
    uint32_t accent = 0;  // 0xRRGGBB
    std::wstring icon;
    // A game that reaches OpenXR through OpenVR (mod.json's "openvr": { "dll", "provide" }; launcher/openvr_dll.h): its
    // openvr_api.dll under the game's folder (also GameInfo::openComposite, so the launch treats it as ACC's), and what
    // goes there: OpenComposite (`openvrProvide` empty) or the mod's own file (its full path). Empty dll: none.
    std::wstring openvrDll, openvrProvide;
    // "accept": [{ "contains": "<text>" }]: files the mod accepts there in place of its own (a text each has, ASCII,
    // 8 to 64 characters; up to 4): the launch check counts them as ready; the Fix and the mod's removal leave them.
    std::vector<std::string> openvrAccept;
};
// The mod that adds `game`; null for one of Sim-QVFR's own.
const ModGame* mod_game(const GameInfo* game);
// Looks in the mods folder again (the launcher, once a mod is added); how many games were added.
int rescan_mod_games();
// Reads one mod.json's new games (for tests: `modsFolder` instead of the one beside the module); how many were added.
int add_mod_games_from(const std::wstring& modsFolder);
// The game with this id ("ace", "acc"; any case); null for none.
const GameInfo* game_by_id(const char* id);
// The game the launcher starts: the one chosen (set_launcher_game, from [launcher] game), ACE until then.
const GameInfo& launcher_game();
void set_launcher_game(const GameInfo& game);
// The game whose exe is `fileName` (no folder; any case); null for none.
const GameInfo* game_for_exe(const wchar_t* fileName);
// The game whose exe is the current process's; null for none. Without the launcher's variables (SIM_QVFR_INI at the
// first call) only a built-in externalStart game counts, and only once the implicit start set it up
// (mark_implicit_start): any other process the implicit registration loads the layer into is no game, with no mods
// folder read.
const GameInfo* current_game();
// The built-in game (kGames only, never a mod's) the launcher never starts, whose exe is `fileName`; null for none.
const GameInfo* external_start_game(const wchar_t* fileName);
// current_game's decision for the exe `fileName`: with the launcher's variables any game (game_for_exe), without them
// only external_start_game.
const GameInfo* gate_game(const wchar_t* fileName, bool launcherVariables);
// SIM_QVFR_INI is set in this process's environment (the launcher's launch, or the implicit start's).
bool launcher_variables_set();
// The implicit start (layer/implicit_start.h) set this process up: current_game names its externalStart game.
void mark_implicit_start();
// `sha256` (lowercase hex) is one of the game's builds.
bool supported_build(const GameInfo& game, const std::string& sha256);
// One of the game's anti-cheat processes (GameInfo::antiCheat) is running or started this process; its name in `found`.
// Sim-QVFR's own games (unchanged). For a game a mod adds, use anticheat_scan.
bool anticheat_running(const GameInfo& game, std::wstring& found);

// The processes on the PC, for a game a mod adds: `own`, one of its mod.json's anti-cheat names runs, or a well-known
// anti-cheat (known_anticheat) started this process; `elsewhere`, a well-known anti-cheat runs but not as this game's
// (another game's, an always-on service); `unreadable`, the process list couldn't be read; `parent`, this process's
// parent (0: unknown); `found`, what matched, for the log.
struct AntiCheatScan {
    bool own = false;
    bool elsewhere = false;
    bool unreadable = false;
    unsigned long parent = 0;
    unsigned long ancestors[3] = {};  // parent, grandparent, great-grandparent (0: unknown)
    std::wstring found;
};
AntiCheatScan anticheat_scan(const GameInfo& game);

}  // namespace simqvfr::games
