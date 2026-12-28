// The launcher window's settings (the kit's LauncherSettings), read from and written to
// sim-qvfr.ini: only the keys the layer reads, everything else in the file is left as it is.
//
// Quad View Foveated Rendering (mode=views4): one ACE frame renders the outer views at `outer` of the
// headset's recommended size and the focus views at `inner` density over the foveated size, each
// independent.
#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "dev_switches.h"
#include "../engine/dlss_settings.h"
#include "../engine/nr_settings.h"
#include "../games/game.h"
#include "../input/hotkeys.h"
#include "../profile/profiles.h"
#include "../quad/color_grade.h"
#include "../quad/car_lighting.h"
#include "../quad/road_focus_shape.h"
#include "../quad/focus_offset.h"
#include "../quad/focus_shape.h"
#include "../quad/gaze_deadzone.h"
#include "../quad/helmet.h"
#include "../quad/mirror_settings.h"
#include "../quad/osd.h"
#include "../quad/qvfr_settings.h"
#include "../quad/regulator_settings.h"

namespace simqvfr::launcher {

enum class OutlineColor { Teal, Magenta, Green };

struct Settings {
    bool eyeTracking = true;  // [quad] gaze: Eye tracked, or Fixed (centre)
    int outer = kPeripheryScale.def;  // periphery_scale (QVFR; eye_scale too, its fallback): percent of recommended
    int inner = kFocusDensity.def;    // focus_density (QVFR): focus pixel density, percent of recommended
    int objectDetail = kObjectDetail.def;  // object_detail (QVFR, X-Plane): object and tree LOD, percent of the focus views' (live)
    // [quad] sharpen_percent (QVFR, a game with GameFeatures::sharpening: all four): CAS sharpening of the focus views as
    // they are composed (CAS's own sharpness), 0 off (the default) to 100 the strongest (live).
    int sharpen = kSharpenPercent.def;
    // [quad] periphery_texture_match (QVFR, a game with GameFeatures::peripheryTextureMatch: ACE): the periphery's
    // textures as sharp as the focus views', percent of the way; 0 off (live).
    int textureMatch = kPeripheryTextureMatch.def;
    // [quad] periphery_detail_lower and periphery_detail_mips (a game with GameFeatures::peripheryTextureDetail: ACE's
    // multi-view path): the eyes' textures this many hundredths of a mip level coarser; off by default (live).
    bool detailLower = kPeripheryDetailLower.def != 0;
    int detailMips = kPeripheryDetailMips.def;
    // [quad] color_correction and its values (QVFR, a game with GameFeatures::sharpening; quad/color_grade.h): the
    // headset image's exposure, brightness, contrast and saturation, off (the default) or on (live).
    ColorGrade grade;
    // [quad] car_light and its values (QVFR, a game with GameFeatures::carLighting: LMU; quad/car_lighting.h): the cars
    // relit at night. The switch takes effect at the next launch, its values and effects while the game runs.
    CarLighting carLight;
    // [quad] eye_off (a game with GameFeatures::eyeOff: LMU; quad/eye_off.h): 0 both eyes on (the default), 1 the left
    // eye off, 2 the right. The headset shows that eye black and the game renders little of it (live).
    int eyeOff = 0;
    // [experiment] native_quad_views (QVFR, a game with GameFeatures::nativeQuadViews: LMU): on a Pimax or Varjo runtime,
    // the runtime composes the four views (layer/native_quad.cpp). 1 auto (the default), 0 off, 2 asked for even with
    // another OpenXR layer between (the runtime's offer unknown). No control (it was the Rendering
    // card's Let the runtime compose): a 0 that card saved reads as auto once ([launcher] native_quad_reset), and a value
    // set by hand after that is kept as it is. Next launch.
    int nativeQuad = 1;
    int width = kFocusPercent.def;          // focus_percent: foveated width, percent of the outer view
    int height = kFocusHeightPercent.def;   // focus_height_percent: foveated height
    bool outline = false;     // [quad] debug_border
    OutlineColor color = OutlineColor::Green;  // [quad] debug_border_color
    int feather = kFeatherPercent.def;      // [quad] feather_percent: blend band, percent of the focus region
    int corner = 0;           // [quad] corner_radius_percent: corner radius, percent of half the shorter side
    FocusShape shape;         // [quad] focus_shape, shape_points: the box (rounded by corner), or a free-form outline
    // [quad] focus_mask and [experiment] focus_mask_margin (quad/focus_mask.h; a game with GameFeatures::focusMask):
    // the focus views skip their pixels outside the shape; the readouts leave them out. Read only (the ini's own).
    bool focusMask = kFocusMask.def != 0;
    int focusMaskMargin = kFocusMaskMargin.def;
    // [quad] focus_corridor (a game with GameFeatures::focusCorridor: LMU): road focus, with fixed foveation. Live.
    bool corridor = kFocusCorridor.def != 0;
    // The player's own focus shape and size while Road focus's cockpit shape is set ([quad] road_focus_saved...).
    RoadFocusSaved roadSaved;
    int corridorWidth = kFocusCorridorWidth.def;  // [quad] focus_corridor_width, metres either side of the road
    int corridorHeight = kFocusCorridorHeight.def;  // [quad] focus_corridor_height, tenths of a metre above it
    int corridorPreset = kFocusCorridorPreset.def;  // [quad] focus_corridor_preset: the cockpit preset, 0 A, 1 B
    int corridorSpread = kFocusCorridorSpread.def;  // [quad] focus_corridor_spread: its widening, degrees either side
    int corridorBlend = kFocusCorridorBlend.def;    // [quad] focus_corridor_blend: its edges' blend, tenths of a metre
    bool corridorShow = kFocusCorridorShow.def != 0;  // [quad] focus_corridor_show: its coverage tinted in the headset
    FocusOffset offset;       // [quad] fixed/gaze_offset_y, _x: the focus region's offset, degrees up and right
    int gazeDeadzone = kGazeDeadzoneDefault;  // [quad] gaze_deadzone: tenths of a degree the gaze moves before the region follows
    // The in-headset settings menu's place (the layer's MenuPlacement, src/quad/settings_menu.h): degrees
    // right and up of straight ahead, and the panel's width in degrees.
    int menuYaw = -22;        // [menu] yaw
    int menuPitch = -23;      // [menu] pitch
    int menuWidth = 20;       // [menu] width
    bool hotkeyFooter = true; // [menu] hotkey_footer: the in-game hotkeys under the headset menu
    // [cpu] isolate_main_thread (probe/cpu_isolation.h): the game's main thread gets a core to itself (live).
    bool cpuIsolateMain = kCpuIsolateMain.def != 0;
    // [cpu] turbo (layer/turbo.h): the game's xrWaitFrame returns at once, the runtime's wait beside its CPU work (live).
    bool turbo = kTurbo.def != 0;
    bool focusLayer = kFocusLayer.def != 0;  // [quad] focus_layer_on (Game tab, Composer card; per game)
    // [experiment] ace_multiview (Assetto Corsa EVO's Game tab, Render path card; next launch): its four views drawn in
    // the game's own pass (true, the default) or by the classic replay (false: written as 0). One value for every game.
    bool aceFourViews = true;
    // Sim-QVFR's frame generation (a game with GameFeatures::frameGen, layer/framegen.h): on (at launch), Picture
    // Perfect (interpolate) vs Lowest Latency (extrapolate, at launch), Automatic (else Fixed 2x), Automatic's kick-in
    // (percent of the refresh) and headroom (percent); the last three live.
    bool ownFg = kFramegenOn.def != 0;
    bool ownFgInterpolate = false;
    bool ownFgAuto = kFramegenAutomatic.def != 0;
    int ownFgBelow = kFramegenAutoBelow.def, ownFgHeadroom = kFramegenAutoHeadroom.def;
    OsdPlacement osd;         // [osd]: the performance overlay, its corner and size (live)
    ClockPlacement clock;     // [clock]: the clock's card, on or off, its place and size (live)
    // [regulator] (a game with GameFeatures::gpuRegulator: rFactor 2): Periphery and/or Focus density go down 1% at a time
    // while the GPU time per frame runs over a limit, and back up (never above the set values) while it runs under one (live).
    GpuRegulatorSettings regulator;
    // [crop] (QVFR): shares of each eye's field of view ACE does not render, each side on its own (the
    // layer's fov_crop.h): outer is the temple side, inner the nose side. Applies at the next launch.
    bool crop = false;        // [crop] enabled
    int cropTop = 0, cropBottom = 0, cropOuter = 0, cropInner = 0;  // [crop] top, bottom, outer, inner: percent
    HelmetSettings helmet;    // [helmet] (QVFR): the helmet overlay round the view (live)
    // [mirror] (quad/mirror_settings.h; Settings > Streaming): the clean streaming mirror, its window and its Spout2
    // feed. Every game's (not in a game's copy or a profile), live.
    MirrorSettings mirror;
    // The outer views' kept share of the eye's width and height (1 without a crop).
    double crop_width() const;
    double crop_height() const;
    // Sim-QVFR's own DLSS ([dlss], engine/dlss_settings.h; a game with GameFeatures::sideLoadedDlss: LMU); its keys but
    // the DLL's folder apply live. The folder is every game's (not in a game's copy or a profile).
    DlssSettings dlss;
    // DLSS-NR on those views ([dlss_nr], engine/nr_settings.h); its keys but the DLL's folder apply live. The folder is
    // every game's, as [dlss]'s.
    NrSettings nr;
    bool cpuProfile = false;  // [experiment] cpu_profile: the CPU capture hotkey records one (Diagnostics pane)
    // [experiment] d3d11_capture_hotkey: the frame capture hotkey saves the next frame's swapchain images (Diagnostics
    // pane; games composed by the D3D11 compositor).
    bool frameCapture = false;
    Hotkeys hotkeys = default_hotkeys();  // [hotkeys] (input/hotkeys.h; the Hotkeys pane): live
    // [launcher] baseline_next: the next launch runs without QVFR (ACE's own two views, measured), once.
    bool baselineNext = false;
    // [launcher] debug_logs: launches left with detailed (debug) logs (Diagnostics pane, Detailed logs); each launch
    // takes one, so a tester asked for detailed logs is back to normal ones without remembering to switch them off.
    int debugLogs = 0;
    // [launcher] anticheat (Games pane, a game with GameInfo::antiCheatStart: LMU): start the game through its
    // anti-cheat's bootstrapper and run Sim-QVFR there too, at the user's risk. Next launch.
    bool antiCheat = false;
    // [launcher] update_check: a window tells about updates found when the launcher starts (About pane). The check itself
    // runs at every start either way (start_startup_update_checks), and About and Settings show what it found. Off until
    // the user says otherwise: the first start asks once, and [launcher] update_asked keeps the answer from being asked
    // again.
    bool updateCheck = false;
    bool updateAsked = false;
    // [launcher] update_skip: a release the user chose to skip (About's Skip this version, or going back from it): the
    // update check doesn't offer it (no badge); a newer one is offered again. Empty: none skipped.
    std::wstring updateSkip;
    // The system tray (ui/tray.cpp; Settings panel, System tray): [launcher] close_to_tray, closing or minimizing the
    // window hides it to the tray (the tray icon's Quit closes the launcher); [launcher] tray_on_game_start, the window
    // hides to the tray once Launch started the game; [launcher] tray_hint_shown, the one-time notice that the launcher
    // still runs there was shown.
    bool closeToTray = true;
    bool trayOnGameStart = true;
    bool trayHintShown = false;
    // The game tabs (Games pane; game_tabs.h), every game's, not per-game settings. An installed game has a tab unless
    // [launcher] hidden_games lists it; one that isn't installed has none unless [launcher] shown_games lists it (the
    // user gave it one). [launcher] color_<id>: a game's own colour (RRGGBB) in place of its built-in accent.
    std::wstring hiddenGames, shownGames;
    std::map<std::wstring, uint32_t> gameColors;  // game id -> 0xRRGGBB; a game without one keeps its own
    // [launcher] developer: the Developer tab shown (read only: the user sets it in the ini). Its switches' values
    // (dev_switches.h), at the next launch, every game's (not in a game's copy or a profile).
    bool developer = false;
    DevValues dev{};
};

struct Range {
    int min, max;
};
// The shared table's (quad/qvfr_settings.h), as the sliders' ranges.
constexpr Range range_of(const IniInt& k) { return {k.min, k.max}; }
inline constexpr Range kOuterRange = range_of(kPeripheryScale), kInnerRange = range_of(kFocusDensity),
    kSizeRange = range_of(kFocusPercent), kFeatherRange = range_of(kFeatherPercent), kCornerRange = range_of(kCornerRadiusPercent),
    kCropRange = range_of(kCropTop), kObjectDetailRange = range_of(kObjectDetail), kSharpenRange = range_of(kSharpenPercent),
    kTextureMatchRange = range_of(kPeripheryTextureMatch), kDetailMipsRange = range_of(kPeripheryDetailMips),
    kColorExposureRange = range_of(kColorExposure), kColorBrightnessRange = range_of(kColorBrightness),
    kColorContrastRange = range_of(kColorContrast), kColorSaturationRange = range_of(kColorSaturation),
    kCarFillRange = range_of(kCarLightFill), kCarOcclusionRange = range_of(kCarLightOcclusion),
    kCarHighlightsRange = range_of(kCarLightHighlights), kCarGlossRange = range_of(kCarLightGloss),
    kCarSmoothRange = range_of(kCarLightSmooth), kCorridorWidthRange = range_of(kFocusCorridorWidth),
    kCorridorHeightRange = range_of(kFocusCorridorHeight), kCorridorBlendRange = range_of(kFocusCorridorBlend),
    kCorridorSpreadRange = range_of(kFocusCorridorSpread),
    kFocusOffsetRange{-kFocusOffsetMax, kFocusOffsetMax}, kGazeDeadzoneRange{0, kGazeDeadzoneMax},
    kFocusPointRange{-kFocusPointReach, kFocusPointReach};
// Dragging Inner resolution moves it in steps of this many percent, as the headset menu's Focus density does: its
// 350 values span fewer pixels than that, so a plain drag skipped round values such as 100% (99, then 101).
inline constexpr int kInnerDragStep = kFocusDensity.step;
// Detailed logs ([launcher] debug_logs): the launches they last once switched on.
inline constexpr int kDebugLogLaunches = 3;
// The GPU regulator's sliders (quad/regulator_settings.h): the limits in tenths of a ms, the frames before a step down and before a step up. Dragging a limit
// moves it in steps of this many tenths (0.5 ms); the arrow keys move it by one (0.1 ms).
inline constexpr Range kRegulatorMsRange{kRegulatorMsMin, kRegulatorMsMax},
    kRegulatorLowerFramesRange{kRegulatorLowerFramesMin, kRegulatorLowerFramesMax},
    kRegulatorRaiseFramesRange{kRegulatorRaiseFramesMin, kRegulatorRaiseFramesMax};
inline constexpr int kRegulatorMsDragStep = 5;
// Dragging Frames before raising (50-300) moves it in steps of this many frames; the arrow keys move it by one.
inline constexpr int kRegulatorRaiseFramesDragStep = 10;
// A slider's value at `share` (0..1) of its travel: on a grid of `step` from range.min, never past range.max.
int slider_value_at(Range range, double share, int step = 1);
// The layer's kMenuYawMax, kMenuPitchMax, kMenuWidthMin and kMenuWidthMax.
inline constexpr Range kMenuYawRange{-35, 35}, kMenuPitchRange{-30, 30}, kMenuWidthRange{20, 60};

Settings load_settings(const std::wstring& ini);
// Restore Defaults: the defaults for the game's settings, keeping what is the launcher's or the user's own beyond
// them: the hotkeys, the update check, the game tabs and their colours.
Settings restored_defaults(const Settings& current);
// Writes the settings' keys (and the mode's fixed keys). False if the file cannot be written.
bool save_settings(const std::wstring& ini, const Settings& settings);
// The keys a running game reloads (the layer's live_reload): the foveated size, feather, corners,
// outline, eye tracking, the headset menu's place, the hotkeys and, for QVFR, the resolution (up to its launch size)
// and the FOV crop.
bool save_live_settings(const std::wstring& ini, const Settings& settings);
// A profile of `settings` (profile/profiles.h): the keys save_settings writes for the picture, without the
// panels' places ([menu], [osd]), the hotkeys, the launcher's own keys and the CPU capture switch.
Profile settings_profile(const Settings& settings, const std::wstring& name);
// Whether an ini key is one a profile (and a game's own settings) holds: not [menu], [osd], [hotkeys], [launcher],
// [profiles] or the CPU and frame capture switches.
bool per_game_key(const std::wstring& section, const std::wstring& key);

// Per-game settings (profile/profiles.h game_settings_file): each game remembers its own resolution, focus area,
// object detail, crop, helmet and profile in use, so a value set for one never changes another.
// The ini's per-game keys and its [profiles] current, as `gameId`'s copy (written afresh).
bool store_game_settings(const std::wstring& ini, const std::wstring& gameId);
// `gameId`'s copy into the ini: its per-game keys and [profiles] current only. False, the ini unchanged, without one.
bool restore_game_settings(const std::wstring& ini, const std::wstring& gameId);
// Every game without a copy gets one of the ini's settings: after an update, each game starts from the settings the
// user had, and only changes made for a game from then on are its own. Returns how many were made.
int seed_game_settings(const std::wstring& ini);
// Once per game whose DLSS and frame generation switches became its own in a release (Assetto Corsa): both off in its
// copy (made before from another game's settings) and in the ini when it is the game in use; [launcher]
// switches_reset_<id>=1 marks it done, written only once every change was written (else tried again at the next start),
// with switches_reset_<id>_did=<what it turned off> beside it (Assetto Corsa's mod logs it). A new install's ini has the
// marker (manifest/sim-qvfr.ini). Assetto Corsa's mod counts the player's switches only in settings with the marker, and
// every run copy holds the game's own switches: its copy's, or off where its copy has none (the launcher's per-game
// defaults; Content Manager's start: profiles.h own_switches_off_where_missing), never the shown game's.
struct SwitchesReset {
    int games = 0;                    // games marked done now (every change written, or nothing to change)
    std::vector<std::wstring> lines;  // "settings upgrade: ..." lines: one per file changed or failed, one per game
};
SwitchesReset reset_new_switches(const std::wstring& ini);
// Whether a game's reset is still due (a dry run says so).
bool new_switches_due(const std::wstring& ini);
// The lines of this process's resets not yet said (the next launch's launch.txt says them), taken once.
std::vector<std::wstring> take_new_switches_lines();
// Leaving `fromId` for `toId`: the ini stored as `fromId`'s copy, then `toId`'s loaded (a copy of the ini first if
// it has none). False if a step failed.
bool switch_game_settings(const std::wstring& ini, const std::wstring& fromId, const std::wstring& toId);
// A launch of `gameId` that leaves the ini as it is (the launcher's -<game id>): `into` made a copy of the ini holding
// `gameId`'s per-game settings (its copy, or the first one switch_game_settings would make) and [launcher] game=<gameId>.
// Nothing else is written. False if a step failed.
bool launch_game_settings(const std::wstring& ini, const std::wstring& gameId, const std::wstring& into);
// Going back to stable (a stable release reads each game's copy from games\<id>.ini, the nightly from
// games\<id>\sim-qvfr-<id>.ini): every game's nightly copy written over its older one, each older one moved into
// `backupFolder`\games\ first. Returns how many were carried.
int carry_game_settings_to_legacy(const std::wstring& ini, const std::wstring& backupFolder);
// A profile as text to share: only its keys that differ from the defaults' profile.
std::string share_profile(const Profile& profile);
// A shared profile back: the defaults' profile with the text's keys over it, only keys a profile has (and the
// method only as views4), so a shared text can't set anything else. False if it isn't one.
bool shared_profile(const std::string& text, Profile& profile);

// The ini a running ACE reads (runtime.ini's live_ini, while its live_pid is still ACE), or empty.
std::wstring running_live_ini(const std::wstring& runtimeInfo);

// What the running game launched with (runtime.ini, written by the layer at launch): its view sizes, percent of the
// native eye (the outer and focus views).
struct LaunchSizes {
    bool known = false;
    int outer = 0, focusWidth = 0, focusHeight = 0;
    std::wstring crop;  // the FOV crop launched with, "top,bottom,outer,inner" percent (crop_key)
    // The periphery changes while the game runs (launch_periphery_live 1; a layer from before it: true). False: ACE's Four
    // views, its eyes at the launch size until the next launch (0), or live eyes held at the launch size now (2:
    // `peripheryHeld`, the headset menu says why; lower values apply once nothing holds it).
    bool peripheryLive = true;
    bool peripheryHeld = false;
};
// A crop as the layer reports it at launch: "top,bottom,outer,inner" percent, all 0 without one.
std::wstring crop_key(const Settings& settings);
LaunchSizes load_launch_sizes(const std::wstring& runtimeInfo);
// Whether `settings` applies live in full to a game launched with `launch`: no view larger than at launch (live
// sizes can only shrink; the FOV crop shapes the outer views). `peripheryLive` false (GameFeatures::peripheryNextStart:
// Assetto Corsa): the outer views keep their launch size, so any change to them waits for the game's next start.
bool fits_launch(const Settings& settings, const LaunchSizes& launch, bool peripheryLive = true);

// A size in pixels.
struct Size {
    int width = 0, height = 0;
};

// The last session's measurements (runtime.ini's session_* keys, the layer's write_session_summary, updated
// every ~10 s while ACE runs): for the Diagnostics pane and a summary users can paste. -1: not measured. They cover
// the session's latest stint (quad/session_stint.h): the driving since the last settings change, the headset menu's
// windows left out.
struct SessionInfo {
    std::wstring time, mode, limited, layersBelow, log, cpuProfile;
    int stint = 0;        // the stint's number in the session (1 the first; 0 a layer from before stints)
    double seconds = -1;  // how long it ran, without the menu's windows
    double fps = -1, frameP50 = -1, frameP90 = -1, latePercent = -1, refreshHz = -1;
    double halfRatePercent = -1;  // the session's frames the runtime ran the game at half rate (or slower)
    double cpuMs = -1, gpuMs = -1, gpuBusy = -1, cores = -1, gazeMs = -1, layerMs = -1;
    std::vector<std::pair<std::wstring, double>> threads;  // name, share of one core (percent), busiest first
    double budgetMs = -1;  // the game's frame budget the layer judged the session by (-1: an older layer)
    double gpuNeedMs = -1;  // what the GPU had to do inside one budget (the layer's GPU-late rule; -1: not known)
    int gpuLate = -1;  // 1 for GPU over budget, 0 otherwise, -1 for records without a reason
    bool known() const { return fps > 0; }
};

// What the layer reported from the last session (runtime.ini): the headset's recommended per-eye
// size and runtime maximum (0 = not known yet), and whether eye tracking delivered samples.
enum class EyeTracker { Unknown, Detected, Missing };
struct RuntimeInfo {
    int width = 0, height = 0, maxWidth = 0, maxHeight = 0;
    double centerPpd = 0;  // pixels per degree at the view's centre at 100% density (the layer's native_center_ppd)
    EyeTracker eyeTracker = EyeTracker::Unknown;
    // Whether the last launch's session got input focus from the runtime (FOCUSED): 1 yes, 0 VISIBLE only, -1 not known.
    // OpenXR actions, the eye gaze among them, are inactive without it (SteamVR with the Steam Frame, issue 37).
    int sessionFocus = -1;
    // Quad views at the last launch: the runtime offered them ("offered", "none", "unknown": a layer between; empty: no
    // launch yet), and whether the session ran as a quad view one (the runtime composing).
    std::wstring quadViews;
    bool quadViewsUsed = false;
    // The runtime's own focus views (quad_runtime_focus) when it composed them: percent of the eye's view across and
    // up/down (0: not known). Sim-QVFR's focus area shows only inside them.
    int quadFocusWidth = 0, quadFocusHeight = 0;
    // VRAM at the last QVFR launch (the layer's vram census): this process's use and Windows' budget for it,
    // MB; the part of it in render targets that follow ACE's target, and that target's size (0: none yet).
    double vramUsedMb = 0, vramBudgetMb = 0, vramScaledMb = 0;
    Size vramTarget;
    SessionInfo session;
    bool known() const { return width > 0 && height > 0; }
};

// Sim-QVFR's own DLSS: the nvngx_dlss.dll the layer gives NGX first: [dlss] folder's (the player's choice), or without
// one the DLL Sim-QVFR includes beside its layer (in `layerFolder`). NGX takes the included one when the chosen one isn't
// there (ngx_dlss.h). Empty if neither folder is known; whether the file is there is the caller's to check.
std::wstring dlss_dll_path(const std::wstring& folder, const std::wstring& layerFolder);
RuntimeInfo load_runtime_info(const std::wstring& path);

// The kit's readouts for a recommended per-eye size: view sizes in px, ACE's double-wide target and
// the pixels rendered per headset frame against the runtime's own.
struct Readouts {
    Size runtime;              // the runtime's recommended eye, before the layer changes it
    Size outer, focus, target;
    double pixels = 0;         // per headset frame
    double runtimePixels = 0;  // both eyes at the runtime's recommended size, as ACE renders without the layer
    double saved = 0;          // 1 - pixels / runtimePixels; negative when the layer renders more
    double focusDensity = 0;   // focus pixel density against recommended (horizontal)
    double focusMasked = 0;    // the share of the focus views' pixels the focus mask skips (left out of `pixels`)
    double centerPpd = 0;      // the focus area's pixels per degree at its centre (0: not known yet)
    bool overRuntimeLimit = false;  // the offered eye is wider or taller than the runtime's maximum
};
// The chosen game (games::launcher_game) says whether it masks its focus views (GameFeatures::focusMask), how the layer
// offers it its views (GameInfo::qvfrImage: which image the runtime's maximum size limits) and whether it has multi-view
// rendering; the second form says them outright (tests).
Readouts readouts(const Settings& settings, const RuntimeInfo& runtime);
Readouts readouts(const Settings& settings, const RuntimeInfo& runtime, bool gameMasksFocus,
                  games::QvfrImage image = games::QvfrImage::DoubleWide, bool multiView = false);

// VRAM at `settings` (QVFR), from the last launch's measurement: ACE's render targets that follow its
// target scale with the target's area, the rest of its use stays. `mb` 0: not known (no QVFR launch yet).
// Measured on whatever track and cars that launch loaded, so a heavier one adds to it.
struct VramEstimate {
    double mb = 0, budgetMb = 0;
};
VramEstimate vram_estimate(const Settings& settings, const Readouts& readouts, const RuntimeInfo& runtime);

// The last session as plain text, one item a line, for pasting into a message (the Diagnostics pane's Copy).
std::wstring session_summary_text(const RuntimeInfo& runtime);

const wchar_t* color_name(OutlineColor color);

}  // namespace simqvfr::launcher
