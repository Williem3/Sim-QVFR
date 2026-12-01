// Who a game is: what the launcher and the layer need to find, start and recognise it (src/games/README.md).
// Plain data with no Windows, OpenXR or D3D dependency, so the launcher and the layer share it. Each game
// defines its own in src/games/<id>/game.h; games.cpp lists them.
#pragma once

#include <cstddef>
#include <string>

namespace simqvfr::games {

// What Sim-QVFR does in a game so far, beyond QVFR itself (four views, composed, following the gaze, the
// headset menu and overlay). The launcher greys the rest out, the headset menu leaves it out, and the layer keeps it
// off whatever the ini says.
struct GameFeatures {
    bool foveatedDlss;    // Cheeky Foveated DLSS ([cheeky]) and its frame generation
    bool helmet;          // the helmet overlay ([helmet])
    bool liveResolution;  // resolution changes while the game runs (otherwise: at the next launch)
    bool fovCrop;         // the field of view crop ([crop])
    bool frameGeneration; // Cheeky's frame generation ([cheeky] fg), within Foveated DLSS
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
    // Leaf edges ([quad] leaf_edges_trees, leaf_edges_fences, live; GameAdapter::qvfr_set_leaf_edges): the focus views'
    // alpha-tested edges (leaves, wires) cut at the periphery's coarser texture level, trees and fences apart (ACC).
    bool leafEdges = false;
    // Multi-view rendering in the game's own passes, always on (no player switch, the user's call 2026-11-26: MVR on an
    // RTX 20 series or newer, SMVR elsewhere): the launcher's Rendering card says how, the overlay's badge shows what each
    // frame drew (ACC's API path). Not multiView (the layer's layout: LMU).
    bool multiViewSwitch = false;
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
    // The game's DLSS (nvngx_dlss.dll) under steamFolder, whose version the launcher checks with Foveated DLSS on:
    // Cheeky's own DLSS passes need the 310 series (DLSS 4: its presets E, K, L and M). Null: not checked.
    const wchar_t* dlssDll;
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

// The environment variable the launcher sets for the game's process: SIM_QVFR_LAUNCH "direct" when it started the
// game's exe itself (no anti-cheat), "anticheat" when it started it through the anti-cheat's bootstrapper.
inline constexpr wchar_t kLaunchVariable[] = L"SIM_QVFR_LAUNCH";

// What a launch's anti-cheat decides (adapters.cpp adapter_for). `running`: one of the game's anti-cheat processes runs
// (anticheat_running); `chosen`: Run with anti-cheat (anticheat_chosen); `start`: the game has an anti-cheat
// bootstrapper (GameInfo::antiCheatStart); `modGame`: a game a community mod adds; `declares`: its mod.json names
// anti-cheat processes (GameInfo::antiCheat); `directLaunch`: the launcher marked this launch as its own direct start of
// the exe (kLaunchVariable "direct"). `guarded`: Sim-QVFR only logs (nothing of ours in the game). `online`: the game's
// mod is judged as in an anti-cheat-protected launch (mod_trust.h: only a signed mod the player allowed online, that
// patches no game code). For a mod's game it fails closed: online when the anti-cheat runs, when started through its
// bootstrapper, and, for a game that declares an anti-cheat, whenever the launcher didn't mark a direct start (started
// from Steam, the variable lost). Sim-QVFR's own games: as before (online exactly when the anti-cheat runs).
struct AntiCheatGate {
    bool guarded = false;
    bool online = false;
};
inline AntiCheatGate anticheat_gate(bool running, bool chosen, bool start, bool modGame, bool declares = false,
                                    bool directLaunch = false) {
    AntiCheatGate g;
    g.guarded = running && !(chosen && start);
    g.online = running || (modGame && ((chosen && start) || (declares && !directLaunch)));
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
// The game whose exe is the current process's; null for none.
const GameInfo* current_game();
// `sha256` (lowercase hex) is one of the game's builds.
bool supported_build(const GameInfo& game, const std::string& sha256);
// One of the game's anti-cheat processes (GameInfo::antiCheat) is running or started this process; its name in `found`.
// For a game a mod adds, a well-known anti-cheat (known_anticheat) counts too, and a process list that can't be read
// counts as running (fails closed). Sim-QVFR's own games: their own list only, as before.
bool anticheat_running(const GameInfo& game, std::wstring& found);

}  // namespace simqvfr::games
