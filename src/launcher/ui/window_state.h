// The launcher window's shared state (launcher_window.cpp's modules): the panes, the controls' ids, the hit
// rectangles, popups and sheets, the App struct with everything the window keeps between paints, and the
// functions one module calls in another. Every colour, size and type style comes from theme_tokens.h.
#pragma once

#include <functional>
#include <map>
#include <set>
#include <optional>
#include <string>
#include <vector>

#include <windows.h>

#include "../install.h"
#include "../launch_plan.h"
#include "../launch_watch.h"
#include "../lmu_game_settings.h"
#include "../mod_catalog.h"
#include "../game_picker.h"
#include "../mod_update.h"
#include "../layer_order.h"
#include "../preflight.h"
#include "../report.h"
#include "../session_history.h"
#include "../settings.h"
#include "../update_check.h"
#include "../../engine/fsr_probe.h"
#include "../../games/game.h"
#include "../../input/hotkeys.h"
#include "../../input/pad_input.h"
#include "../../lang.h"
#include "canvas.h"
#include "theme_tokens.h"

namespace simqvfr::launcher::ui::win {

namespace t = tokens;
// The launcher's text in the chosen language (lang.h): tr(L"English"), trf(L"… {name} …", {{L"name", value}}), and
// a counted text trn(n, L"{count} game", L"{count} games", {{L"count", …}}) (each language's plural forms).
using lang::tr;
using lang::trf;
using lang::trn;

// The pages, one per tab: the Overview hub (overview.cpp) and the Picture, Headset and Game tabs' cards (picture.cpp,
// headset.cpp, pane_games.cpp game_page). Manage profiles and About are panels (panels.cpp).
// LmuGame: Le Mans Ultimate's own graphics settings (pane_lmu_game.cpp), a second page of the Game tab, LMU only.
// Developer: the Developer tab's ([launcher] developer=1; developer.cpp).
// ModTab3..5: a mod's own game's third to fifth tabs (its layout.json; its first two take Picture's and Headset's places).
enum class Pane { Overview, Picture, Headset, Game, LmuGame, Developer, ModTab3, ModTab4, ModTab5 };

inline constexpr int kPanes = 9;

// The top bar's tabs (docs/ui/OVERHAUL_PLAN.md). Until each tab has its cards, the old panes are its pages, picked in a
// strip under the top bar (shell.cpp kTabPages).
// The Developer tab, last, shows only with [launcher] developer=1 (tab_count).
// A mod's own game shows its layout's tabs in Picture's, Headset's and ModTab3..5's places (only those it has).
enum class Tab { Overview, Picture, Headset, ModTab3, ModTab4, ModTab5, Game, Developer };

inline constexpr int kTabs = 8;

enum Ctl {
    // kPage: a page (option: its Pane) in the strip under the top bar; kGameTab: a game on the rail (option: its index in
    // games::all_games).
    kNone, kPage, kGameTab, kMode, kOuter, kInner, kObjectDetail, kWidth, kHeight, kCorner, kFocusOffset, kGazeDeadzone, kOutline, kColor, kFeather, kMenuYaw,
    kMenuPitch, kMenuWidth, kMenuPanel, kSupport, kDiscord, kRestore, kLaunch,
    // The focus area's shape ([quad] focus_shape, Foveation pane): box or custom, then the point to adjust (a pop-up,
    // app.shapePoint) and its place, starting the shape again, removing the point; kShapeCanvas the preview's focus
    // area with a custom shape (option: kShapeCanvasEye x the eye drawn + the point, kShapeCanvasBox for the area
    // itself: a click there adds a point). kFocusOffsetX: the focus's horizontal place ([quad] fixed_offset_x,
    // gaze_offset_x), as kFocusOffset its vertical.
    kShape, kShapePointPick, kShapePointY, kShapePointX, kShapeReset, kShapeRemove, kShapeCanvas, kFocusOffsetX,
    // Sim-QVFR's own DLSS ([dlss], DLSS pane; a game with GameFeatures::sideLoadedDlss): on, another nvngx_dlss.dll's
    // folder (Choose…, Use included), the focus views' mode and preset, the eyes' preset, texture sharpening, the other
    // cars' motion, the lights' glow.
    kDlssOn, kDlssFolder, kDlssIncluded, kDlssFocusMode, kDlssFocusPreset, kDlssEyePreset, kDlssSharpening,
    kDlssCarVectors, kDlssCarMotion, kDlssGlow,
    // The upscaler, DLSS or AMD FSR ([dlss] upscaler): a game that offers both on an RTX PC (ATS, ETS2).
    kDlssUpscaler,
    // AMD FSR's version, FSR 4 or FSR 3.1 ([dlss] fsr_version, live): the FSR rows (LMU's FSR card, ATS and ETS2).
    kDlssFsrVersion,
    // The periphery upscaled too ([dlss] periphery, next launch): Assetto Corsa's DLSS and FSR rows.
    kDlssPeriphery,
    // DLSS-NR on those views ([dlss_nr], DLSS pane): on, the player's nvngx_dlssnr.dll (Choose…), the model's settings,
    // where it runs relative to DLSS, the working sizes, the edge blend, the periphery and how much of it.
    kNrOn, kNrFolder, kNrIntensity, kNrStyle, kNrPreset, kNrLocalTone, kNrLocalStructure, kNrAutoMask, kNrOrder,
    kNrFocusScale, kNrEdgeBlend, kNrPeriphery, kNrPeripheryScale, kNrPeripheryCoverage, kNrLimit,
    // The performance overlay ([osd], Headset menu pane).
    kOsdOn, kOsdYaw, kOsdPitch, kOsdSize, kOsdPanel,
    // Its style ([osd] style) and look to show ([osd] look_to_show, look_to_show_dim); the clock's own ([clock]).
    kOsdCompact, kLookToShow, kLookDim, kClockLook, kClockLookDim,
    // The regulator's gauges beside the overlay ([osd] regulator_gauges; a game with a GPU regulator).
    kRegGauges,
    // The clock ([clock], Headset pane).
    kClockOn, kClockYaw, kClockPitch, kClockSize, kClockPanel, kClock24,
    // Sharpening ([quad] sharpen_percent, Resolution pane).
    kSharpen,
    // Periphery texture match ([quad] periphery_texture_match, Resolution pane; ACE).
    kTextureMatch,
    // Lower periphery texture detail ([quad] periphery_detail_lower, periphery_detail_mips; Resolution pane, ACE).
    kDetailLower, kDetailMips,
    // The GPU regulator ([regulator], Foveation card; a game with GameFeatures::gpuRegulator): the two switches (Focus
    // density, Periphery), the GPU time over which it lowers them and under which it raises them, the frames before a 1% step down and before a 1% step up.
    kRegFocus, kRegPeriphery, kRegRequireGpuBusy, kRegDecrease, kRegIncrease, kRegLowerFrames, kRegRaiseFrames,
    // Colour correction ([quad] color_correction and its values, the Picture tab's Color card).
    kGradeOn, kGradeExposure, kGradeBrightness, kGradeContrast, kGradeSaturation,
    // Night car lighting ([quad] car_light and its values, the Picture tab's Night cars card; LMU).
    kNightOn, kNightQuality, kNightFill, kNightOcclusion, kNightHighlights, kNightGloss, kNightSmooth, kNightShadows,
    kNightDetail, kNightReflections, kNightHeadlights, kNightGround, kNightVision,
    // One eye off ([quad] eye_off, Headset tab's Vision card; a game with GameFeatures::eyeOff).
    kEyeOff,
    // The FOV crop ([crop], Resolution pane).
    kCropOn, kCropTop, kCropBottom, kCropOuter, kCropInner,
    // Road focus ([quad] focus_corridor, focus_corridor_width; the Foveation card, a game with it, fixed foveation).
    kCorridorOn, kCorridorWidth, kCorridorHeight, kCorridorPreset, kCorridorBlend, kCorridorShow, kCorridorSpread,
    // The helmet overlay ([helmet], Resolution pane).
    kHelmetOn, kHelmetRim, kHelmetCorners, kHelmetLight, kVisor, kHelmetSize, kHelmetHeight, kHelmetDepth, kHelmetDetail,
    // The OpenXR layers pane (layer_order.h): the profile, the list (keyboard), each row's switch and moves.
    kLayerProfile, kLayerList, kLayerOn, kLayerUp, kLayerDown, kLayerApply, kLayerRevert, kLayerReset,
    // The Report an issue pane (its kind, the description box, the button, the zip it made to drag into the
    // issue, exporting the logs alone) and the Diagnostics pane (the CPU capture switch, copying the summary, the
    // logs folder, Detailed logs, clearing the captures).
    kDiagKind, kDiagDescription, kDiagReport, kDiagZip, kDiagExport, kDiagCapture, kDiagFrameCapture, kDiagBaseline, kDiagCopy, kDiagLogs,
    kDiagDebugLogs, kDiagClearCaptures,
    // Launch checks (preflight.h): a check's fix button (its index in app.checks), the action bar's badge.
    kCheckFix, kChecksBadge,
    // The Hotkeys pane: an action's key and wheel button (option: its HotkeyAction), the reset button.
    kHotkeyKey, kHotkeyPad, kHotkeysReset,
    // The Profiles pane (profile/profiles.h): a profile's Use, Share and Delete, and the one in use's Update and Revert
    // once the settings differ from it (option: its index in app.profileNames), saving the settings as one, adding a
    // shared one from the clipboard.
    kProfileUse, kProfileShare, kProfileDelete, kProfileUpdate, kProfileRevert, kProfileSave, kProfilePaste,
    // The Headset menu pane: the hotkeys footer ([menu] hotkey_footer).
    kHotkeyFooter,
    // The Game tab's CPU card: the game's main thread on a core of its own ([cpu] isolate_main_thread).
    kCpuIsolateMain,
    // The same card's Turbo mode ([cpu] turbo, layer/turbo.h).
    kTurbo,
    // The Picture tab's Frame generation card (GameFeatures::frameGen; layer/framegen.h): on, Lowest Latency vs Picture
    // Perfect (extrapolate vs interpolate), Automatic or Fixed 2x, Automatic's kick-in and headroom ([experiment]
    // framegen, framegen_mode, framegen_automatic, framegen_auto_below_percent, framegen_auto_headroom_percent).
    kOwnFg, kOwnFgMode, kOwnFgAuto, kOwnFgBelow, kOwnFgHeadroom,
    // The About pane's update check (update_check.h): the start-up switch, Check now, Download, and the action bar's badge.
    kUpdateCheck, kUpdateNow, kUpdateDownload, kUpdateBadge, kUpdateInstall,
    // The About pane's language ([launcher] language; lang.h): a pop-up of Windows' language, English and lang\*.ini.
    kLanguage,
    // The About pane's Go back: the version the last install replaced put back (install.h's restore_backup).
    kUpdateRollback,
    // The About pane's Skip this version and Don't skip ([launcher] update_skip).
    kUpdateSkip, kUpdateUnskip,
    // The Games pane: a game's tab on or off (option: its index in games::all_games), the game whose colour is edited
    // (option the same), the colour wheel, its brightness, and the game's own colour back.
    kGameShown, kColorGame, kColorWheel, kColorValue, kColorReset, kAntiCheat,
    // A setting's ⓘ: its help shows while the pointer is over it (option: its index in kHelp).
    kHelpIcon,
    // The action bar: the launched game's status (launch_watch.h; it opens Diagnostics or Report an issue) and
    // Restore Defaults' Undo.
    kLaunchBadge, kUndoBadge,
    // An open sheet (open_sheet): its buttons (option: the button's index) and its name field.
    kSheetButton, kSheetField,
    // The theme button: following Windows, light or dark ([launcher] ui_theme).
    kThemeToggle,
    // The top bar: a tab (option: its Tab), Find a setting, the profile menu; the rail's version (it opens About).
    kTopTab, kTabMenu, kSearch, kProfileMenu, kVersion,
    // Find a setting's results (option: the result's index) and its field.
    kSearchResult, kSearchField,
    // A card's ⋯ menu (option: the card's index this frame), a card's More (option: its index in app.moreKeys), and the
    // helmet's images folder.
    kCardMenu, kMore, kHelmetFolder,
    // Get help's Report an issue… (its panel), an open panel's close button, a colour preset on the Games card (option:
    // its index in kColorPresets) and Custom… (the colour panel).
    kReportOpen, kPanelClose, kColorPreset, kColorCustom,
    // The Overview: the profile's segments (option: a preset's index, or Custom), a summary card (option: its index in
    // app.overviewTargets) and the Ko-fi tile.
    kOverviewProfile, kOverviewCard, kKofiTile,
    // The Preview card's eye: left, both, right (option: its index; app.previewEye).
    kPreviewEye,
    // A launch check's way out (option: its index in app.checks): turn off the feature it is about.
    kCheckOff,
    // Text a screen reader reads (reader_text): never a click target or a Tab stop.
    kText,
    // The undo bar's Undo (the last change).
    kUndoChange,
    // The In-game settings page (pane_lmu_game.cpp): its files read again, their folder opened, the originals put back,
    // the game's VR FOV scale set to 100%; then one control per LMU setting (kLmuSetting + its index in
    // lmu_settings::defs(), up to kLmuSettingEnd).
    kLmuReload, kLmuOpenFolder, kLmuRestore, kLmuFovReset,
    kLmuSetting, kLmuSettingEnd = kLmuSetting + 64,
    // The Developer tab (developer.cpp): the showcase's Stock/QVFR in the running game and its A/B table, then one
    // switch per dev_switches.h entry (kDevSwitch0 + its index).
    kDevStock, kDevAbTable, kDevSwitch0, kDevSwitchLast = kDevSwitch0 + 31,
    // The Mods card (pane_mods/): a mod's Approve / Take back approval and its Allow online (kModApprove0 /
    // kModOnline0 + the mod's index in app.mods), and a mod's setting (kModSetting0 + the mod's index * kModSettingsMax + the
    // setting's; option: a choice's item), then the list read again.
    kModApprove0, kModApproveLast = kModApprove0 + 7, kModOnline0, kModOnlineLast = kModOnline0 + 7,
    kModSetting0, kModSettingLast = kModSetting0 + kModsMax * kModSettingsMax - 1, kModsReload,
    // The Settings panel (the rail's Settings button, kSettings): its segmented tabs, the mods folder opened, a mod's
    // Remove (kModRemove0 + its index).
    kSettings, kSettingsTab, kModsOpenFolder, kModRemove0, kModRemoveLast = kModRemove0 + 7,
    // The Settings panel's System tray switches ([launcher] close_to_tray, tray_on_game_start; tray.cpp).
    kCloseToTray, kTrayOnGameStart, kFocusLayerToggle, kAceFourViews,
    // Settings > Streaming (pane_streaming.cpp): its Open… in the Settings panel, then the panel's controls ([mirror]:
    // enabled, window, spout, eye, fov, feed_width, unorm_srgb).
    kStreamingOpen, kStreamOn, kStreamWindow, kStreamSpout, kStreamEye, kStreamFov, kStreamFeed, kStreamColor,
    // Sim-QVFR's own mods' updates (mod_update.h): check them all, a mod's Install and Go back (+ its index).
    kModsCheck, kModsAdd, kGoStable, kImportSettings, kModSource0, kModSourceLast = kModSource0 + 7, kModInstall0, kModInstallLast = kModInstall0 + 7, kModRestore0, kModRestoreLast = kModRestore0 + 7,
    // A mod's Details… (its window over the Settings panel: pane_mods/details.cpp open_mod_details).
    kModDetails0, kModDetailsLast = kModDetails0 + 7,
    // The Details window's own: close (and Done), Technical details, Copy the hash, Show in Explorer, View source,
    // Remove mod…, Approve…, Open on the Game tab.
    kModDetailClose, kModDetailTech, kModDetailCopy, kModDetailFolder, kModDetailSource, kModDetailRemove, kModDetailApprove,
    kModDetailSettings,
    // The game picker (game_picker_ui.cpp, a nightly's first start): a mod's tick and its Retry (+ its row), Select found
    // games, Skip for now, Install, Retry reading the index. Settings > Mods' More games from Sim-QVFR: a mod's Install
    // and Go back (+ its row).
    kPickerTick0, kPickerTickLast = kPickerTick0 + 15, kPickerRetry0, kPickerRetryLast = kPickerRetry0 + 15,
    kPickerSelectFound, kPickerSkip, kPickerInstall, kPickerRetryIndex,
    kMoreInstall0, kMoreInstallLast = kMoreInstall0 + 15, kMoreRestore0, kMoreRestoreLast = kMoreRestore0 + 15,
    // A scrollbar (controls.cpp scroll_marks; option: its ScrollTarget): its thumb dragged, its track clicked a page on.
    // The pointer's only: the wheel and the keyboard scroll as ever, and a screen reader isn't shown it.
    kScrollbar,
    // The Game tab's card of a game another program starts (Assetto Corsa; pane_games.cpp external_start_card): an action
    // (option: ImplicitAction).
    kImplicitAction
};

// What a scrollbar scrolls: the page, the open panel, a mod's Details over the Settings panel.
enum ScrollTarget { kScrollPage, kScrollPanel, kScrollDetails, kScrollTargets };

// A panel (panels.cpp): a modal card over the dimmed window for what doesn't fit a card.
enum class PanelKind { None, Report, Color, Profiles, About, Settings, Streaming };

// A stop in the keyboard's Tab order: a control, and which one of several (a card's menu), or -1.
struct FocusStop {
    Ctl id;
    int option = -1;
    bool operator==(const FocusStop&) const = default;
};

// The theme the window uses: Windows' app theme, or one chosen with the theme button ([launcher] ui_theme).
enum class ThemeChoice { System, Light, Dark };

inline constexpr wchar_t kLayerProfileNames[2][40] = {I18N(L"Launches from here"), I18N(L"Every app")};

inline constexpr wchar_t kSupportUrl[] = L"https://ko-fi.com/williem3";
// The community's Discord server (the rail's Discord button, above Ko-fi).
inline constexpr wchar_t kDiscordUrl[] = L"https://discord.gg/FXsXbJvskk";

// The OpenXR layers card's More (its list, for troubleshooting): Launch checks' Open OpenXR layers opens it.
inline constexpr wchar_t kLayersMore[] = I18N(L"the add-ons and their order");

// The exe's hash, done on a worker: its message carries a new std::string (the hex digest).
inline constexpr UINT kHashedMessage = WM_APP + 1;

// The update check, done on a worker: its message carries a new UpdateResult.
inline constexpr UINT kUpdateMessage = WM_APP + 2;

// A screen reader's action, posted to the window (accessibility.cpp): a control pressed (wParam its Ctl, lParam its
// option), as a click would; a slider set (wParam its Ctl, lParam the value), as the arrow keys would.
inline constexpr UINT kAccessActivateMessage = WM_APP + 5, kAccessValueMessage = WM_APP + 6;

// A screen reader chose an item of the open pop-up menu (wParam its index).
inline constexpr UINT kAccessMenuMessage = WM_APP + 7;

// AMD's FSR provider query, done on a worker (engine/fsr_probe.h): its message carries a new fsr::Offer.
inline constexpr UINT kFsrProbedMessage = WM_APP + 8;

// Dev: a development build (no version to compare): the newest release is shown, not offered as an update.
// Skipped: a newer release the user chose to skip ([launcher] update_skip): shown in About, no badge.
enum class Update { Off, Checking, UpToDate, Available, Skipped, Dev, Failed };

struct UpdateResult {
    bool ok = false;
    Release release;
    std::wstring error;
};

// An install (install.h), done on a worker: its progress and its outcome, each message a new InstallProgress or
// InstallResult.
inline constexpr UINT kInstallProgressMessage = WM_APP + 3, kInstallDoneMessage = WM_APP + 4;

// Going back to the version an install replaced (install.h's restore_backup), done on a worker: its progress as
// kInstallProgressMessage, its outcome a new InstallResult.
inline constexpr UINT kRestoreDoneMessage = WM_APP + 9;

// The mods' update check and a mod's install or Go back (mod_update.h), done on a worker: each message a new
// ModWork (pane_mods/actions.cpp mods_work_done).
inline constexpr UINT kModWorkMessage = WM_APP + 10;

// Going back to stable (a nightly's Settings panel): the newest stable release looked up on a worker, its message a new
// UpdateResult.
inline constexpr UINT kStableFoundMessage = WM_APP + 11;

// The mods index read, and the game picker's or More games' installs (game_picker_ui.cpp), done on a worker: each
// message a new GamesWork.
inline constexpr UINT kGamesWorkMessage = WM_APP + 12;

// The system tray (tray.cpp): the launcher's icon there while it runs; a click on it, its menu, its notice.
inline constexpr UINT kTrayMessage = WM_APP + 13;
// The icon added (WM_CREATE, and again when Explorer restarts: its "TaskbarCreated" message) and taken out (WM_DESTROY).
void tray_add();
void tray_remove();
// The tray icon's own messages (kTrayMessage, TaskbarCreated, a second launch's restore): true when it was one.
bool tray_message(UINT message, WPARAM wParam, LPARAM lParam);
// The window hidden to the tray ([launcher] close_to_tray, tray_on_game_start), the first time with a notice that the
// launcher still runs there ([launcher] tray_hint_shown). False, nothing done, while the tray has no icon of ours
// (Explorer not running): the window stays.
bool hide_to_tray();
// The window back from the tray; `activate`: brought to the front (a click), else shown behind (the game crashed).
void restore_from_tray(bool activate = true);
// A launch of `game` got going (start_launch): counted in [launcher] launch_counts, the tray menu's Run order.
void count_launch(const games::GameInfo& game);
// The launcher closed for good (the tray menu's Quit): the same WM_CLOSE path as before, past close_to_tray.
void quit_launcher();
// Before the window is made (run_window): a launcher already running hidden in the tray is shown instead; true then,
// and this one exits. A visible one is left as it is (an update's restart starts the new launcher before the old closes).
bool show_hidden_launcher();
struct GamesWork;
void games_work_done(GamesWork* work);
struct ModWork;
void mods_work_done(ModWork* work);
// A mod's zip to add (Settings > Mods: Add a mod…, or dropped on the window): unpacked and checked on a worker, then
// the user asked.
void start_mod_add(const std::wstring& zip);
// Settings > Mods' update check for every mod (Sim-QVFR's own and community mods that name their releases), on a
// worker: Check for updates, and the launcher's own at start-up (start_startup_update_checks).
void start_mods_check();
// Every mod with a newer release installed, one after the other (the start-up window's Update all), then `then` (its
// Sim-QVFR update). A failure stops there with its error in Settings, and `then` doesn't run.
void start_mods_update_all(std::function<void()> then);
bool mods_queue_next();

// The Hotkeys pane catching a wheel or controller button: polled this often.
inline constexpr UINT_PTR kCaptureTimer = 2;

inline constexpr UINT kCaptureMs = 30;

// The hotkeys' names, in HotkeyAction's order.
inline constexpr const wchar_t* kHotkeyLabels[kHotkeyActions] = {
    I18N(L"Open or close"), I18N(L"Up"),          I18N(L"Down"),        I18N(L"Left"),         I18N(L"Right"),
    I18N(L"Overlay"),       I18N(L"Helmet visor"), I18N(L"CPU capture"), I18N(L"Frame capture"), I18N(L"QVFR on or off, to compare"),
    I18N(L"Clock")};

struct Hit {
    Ctl id;
    Rect r;
    int option = -1;  // a page, a segment, a popup item
    std::wstring tip;  // shown under it while the pointer is over it (help_tip), if any
    // For screen readers (accessibility.cpp): its own name (a button's label, a segment's item; empty: the row's label),
    // and its state as drawn (a switch: 0 off, 1 on; a segment, tab or game: 1 the chosen one; -1 none).
    std::wstring name;
    int state = -1;  // kText: its heading level (1-3), -1 none
    std::wstring desc;  // a switch's line under its label
};

// A label as last drawn (form.cpp section, controls.cpp checkbox): its text, its section's title and its row. Find a
// setting indexes them and highlights the one it jumps to.
struct DrawnLabel {
    std::wstring label, section;
    Rect r;
    std::wstring hiddenBy;  // hidden while this switch is off (r is the switch's row)
    std::wstring more;      // hidden in this More while it is closed (app.moreOpen's key)
};

// A setting Find a setting can jump to: its label, its section's title, its page, what hides it, and the panel it is in
// (Manage profiles, About), if any.
struct SearchEntry {
    std::wstring label, section;
    Pane pane;
    std::wstring hiddenBy, more;
    PanelKind panel = PanelKind::None;
    int settingsTab = -1;  // Settings' segmented tab (0..3), when panel == PanelKind::Settings
};

// app.tip for a hit's own tip text (Hit::tip) rather than an entry of kHelp.
inline constexpr int kTipText = 100000;

enum class Status { Idle, Starting, Error };

// After a change while ACE runs: its live keys went to the running game (Applied), and resolution
// or method differ from what it runs with (NextLaunch).
enum class Live { Off, Applied, NextLaunch };

// A popup row's kind: an item to choose, a separator line, or a note (text that isn't a choice).
enum class PopupRow : uint8_t { Item, Separator, Note };

struct Popup {
    bool open = false;
    Ctl owner = kNone;
    Rect anchor;
    std::vector<std::wstring> items;
    std::vector<PopupRow> kinds;  // per item; empty: all are items
    std::vector<int> actions;     // per item, what it does (the profile menu's: pointer.cpp profile_menu_action)
    std::vector<uint32_t> swatches;  // per item, a colour dot before its name (kNoSwatch: none); empty: none
    Ctl opener = kNone;              // the control drawn open while it shows (kNone: the owner)
    int selected = 0, hover = -1;
};

// A sheet (open_sheet): a question or notice over the dimmed window, in the window's theme, in place of a Windows
// message box. While one shows, only it takes the mouse and the keys: Tab and the arrows move between its buttons,
// Return and Space press the focused one, Escape presses `cancel`.
struct Sheet {
    bool open = false;
    std::wstring title, text;
    std::vector<std::wstring> buttons;  // left to right; the last is the main one (the accent, or red when `danger`)
    int focus = -1;   // the button with the focus when it opens; -1: the main one (the name field, with one)
    int cancel = 0;   // the button Escape presses
    bool danger = false;
    float width = 460;   // a longer read (a mod's Details) is wider
    float scroll = 0, scrollMax = 0;  // its text scrolls (the wheel) when the sheet would be taller than the window
    bool field = false;  // a name field above the buttons (Return in it presses the main button)
    std::wstring fieldLabel, fieldText;
    std::function<void(int button, const std::wstring& text)> done;  // the button pressed, and the field's text
};

void open_sheet(Sheet sheet);

// A notice with OK; `then` once it's closed.
void notify(const std::wstring& title, const std::wstring& text, std::function<void()> then = nullptr);

inline constexpr wchar_t kModeNames[2][16] = {I18N(L"Eye tracked"), I18N(L"Fixed")};

inline constexpr wchar_t kColorNames[3][8] = {I18N(L"Teal"), I18N(L"Magenta"), I18N(L"Green")};

inline constexpr wchar_t kShapeNames[2][16] = {I18N(L"Rectangle"), I18N(L"Custom shape")};
// kShapeCanvas's option: eye * kShapeCanvasEye + the point, or + kShapeCanvasBox for the focus area itself.
inline constexpr int kShapeCanvasEye = 16, kShapeCanvasBox = 15;

inline constexpr float kMinWidth = 880, kMinHeight = 600, kDefaultWidth = 1280, kDefaultHeight = 838;  // a 1280 x 800 page

// Find a setting's highlight on the row it jumped to, and the timer that clears it.
inline constexpr UINT_PTR kHighlightTimer = 3;

inline constexpr UINT kHighlightMs = 1600;

// The undo bar after a change: its timer, and how long it shows.
inline constexpr UINT_PTR kUndoTimer = 5;

inline constexpr unsigned long long kUndoMs = 8000;

// A disclosure's reveal (card.h Body::reveal): its timer, and how long it takes.
inline constexpr UINT_PTR kRevealTimer = 4;

inline constexpr unsigned long long kRevealMs = 160;

inline constexpr float kTitlebar = t::kTitlebarHeight;  // the kit's window includes its title bar; ours is native

// The placement preview's reference view (degrees) and the panel's distance (the layer's kMenuDistance).
inline constexpr float kRefFovX = 100, kRefFovY = 80, kMenuDistance = 0.8f;

// The in-headset panel's image (the layer's kPanelWidth x kPanelHeight) and colours (menu_panel.cpp).
inline constexpr float kMenuAspect = 972.0f / 1024;

inline constexpr uint32_t kMenuBackground = 0x16181c, kMenuHighlight = 0x0a6e78, kMenuLabel = 0xe8eaed, kMenuDim = 0x9aa0a6;

// The performance overlay's card (quad/osd_panel.cpp's colours).
inline constexpr uint32_t kOsdCard = 0x1c1c1e, kOsdTrack = 0x2c2c2e, kOsdGreen = 0x30d158, kOsdYellow = 0xffd60a;

struct App {
    HWND hwnd = nullptr;
    // The system tray (tray.cpp): our icon is there; the window is closing for good (Quit, not to the tray); it was hidden
    // because Launch started the game (shown again if the game crashes).
    bool trayIcon = false, quitting = false, hiddenForGame = false;
    Canvas canvas;
    bool dark = false;
    ThemeChoice themeChoice = ThemeChoice::System;  // [launcher] ui_theme (read_theme_choice)
    t::Colors theme = t::kLight;  // the theme's colours (apply_theme)
    const t::Colors* c = &theme;
    // The pointer (DIPs; off the window: -1) and the control under it in the last frame's hits (hover states).
    float mouseX = -1, mouseY = -1;
    Ctl hover = kNone;
    int hoverOption = -1;
    Settings s;
    RuntimeInfo runtime;
    std::wstring ini;
    bool iniFound = false;
    std::string iniText;  // the ini's bytes when last read or saved here (follow_ini)
    Pane pane = Pane::Overview;
    Pane tabPage[kTabs] = {Pane::Overview, Pane::Picture, Pane::Headset, Pane::ModTab3,  // each tab's page
                           Pane::ModTab4,  Pane::ModTab5, Pane::Game,    Pane::Developer};
    // The Developer tab's Stock/QVFR: the running game's [quad] stock as last read (devStockAt, GetTickCount64) or set.
    bool devStock = false;
    uint64_t devStockAt = 0;
    // The control with the keyboard focus (Tab, or the last one clicked) and, for one of many (a profile's Delete, a
    // check's fix), which (its hit's option; -1 from Tab).
    Ctl focus = kNone;
    int focusOption = -1;
    bool keyboard = false;  // focus rings show after keyboard use only (:focus-visible)
    Ctl pressed = kNone, dragging = kNone;
    Rect dragTrack;
    Range dragRange{0, 100};
    Rect placeFrame;                   // the placement preview's reference view, as last drawn
    float grabYaw = 0, grabPitch = 0;  // dragging the panel: its centre less the pointer, degrees
    // The custom focus shape's point picked (its sliders, the one dragged), and each previewed eye's focus box as last
    // drawn (the left, the right) that its points are dragged in.
    int shapePoint = kFocusWholeShape;  // kFocusWholeShape: the whole shape (its points moved together)
    Rect shapeBox[2];
    int shapeDragEye = 0;
    FocusPoint shapeGrab;    // Shift+drag: where the whole shape was held, as a point
    int shapeCentre[2] = {};  // the whole shape's middle as its Up/Down, Left/Right sliders show it (x, y)
    Popup popup;
    Status status = Status::Idle;
    Live live = Live::Off;
    std::wstring error;
    float scroll = 0, scrollMax = 0;
    Rect scrollArea;
    // The hits the page's content pushed this frame ([begin, end) in hits): a screen reader reads them as the page's,
    // wherever the scroll put them (under the top bar too), and only they take a row's label from the page's labels.
    size_t pageHitsBegin = 0, pageHitsEnd = 0;
    // Report an issue: the kind (kIssueKinds) and the description, a native multi-line edit over the canvas
    // at reportEditRect (empty when this frame drew none), with its font and background brush.
    int reportKind = 0;
    // The launcher's language ([launcher] language: auto, en or a lang\ file's code), the files found when the
    // launcher started (read_language) and the code in use ("" for English).
    std::wstring languageChoice = L"auto";
    std::vector<lang::Info> languages;
    std::wstring languageInUse;
    HWND reportEdit = nullptr;
    Rect reportEditRect;
    HFONT reportFont = nullptr;
    UINT reportFontDpi = 0;
    HBRUSH reportBrush = nullptr;
    uint32_t reportBrushRgb = 0;
    std::wstring reportZip;  // the last report's zip (full path): the pane shows it to drag into the issue
    std::wstring exportZip;  // the last Export logs zip (full path), named under its button
    std::vector<Hit> hits;
    // The OpenXR layers pane: 0 with the launcher (layerPlan, from the ini), 1 Windows' list (layersDraft,
    // edited until applied over layersWindows). layerRow: the keyboard's row.
    int layerProfile = 0, layerRow = 0;
    LayerPlan layerPlan;
    std::vector<SystemLayer> layersWindows, layersDraft;
    bool layersLockMoved = false;  // Windows has the Sim-QVFR layer below another one: applying moves it first
    std::wstring layerMessage;
    int layerTone = 0;
    // Launch checks (preflight.h), refreshed every few seconds. The game exe is hashed once per file (its size
    // and write time): hashedExe/hashedStamp name the file exeSha is for, or the one being hashed.
    std::vector<Check> checks;
    std::wstring hashedExe;
    uint64_t hashedStamp = 0;
    std::string exeSha;
    bool hashing = false;
    // Which AMD FSR this PC gets (a PC without an NVIDIA RTX card: the FSR card), asked once on a worker at start.
    fsr::Offer fsrOffer;
    bool fsrProbing = false;
    // The Hotkeys pane: the action catching a press (-1: none), from the keyboard or (capturePad) a wheel or
    // controller, whose controls already held when it started don't count (captureHeld).
    int captureAction = -1;
    bool capturePad = false;
    PadInput pads;
    bool padsOpen = false;
    std::vector<PadHeld> captureHeld;
    // The Profiles pane: the presets and saved profiles, the one in use and whether the ini still matches it
    // (refresh_profiles: when the pane shows, after its actions and when the ini changes), and its last message.
    std::vector<std::wstring> profileNames;
    std::wstring profileCurrent;
    bool profileMatches = false;
    std::wstring profileMessage;
    // The update check: where it stands, the newest release found and why a check failed.
    Update update = Update::Off;
    Release release;
    std::wstring updateError;
    // The start-up checks (start_startup_update_checks): still to tell about what they find (when [launcher] update_check
    // asks for it), once both are done.
    bool startupUpdatesPending = false;
    // An install of `release`: running (its step and share), or how the last one failed.
    bool installing = false;
    InstallProgress installProgress;
    std::wstring installError;
    // Go back: the backup the last install left (refresh_backup), going back to it (its progress in installProgress,
    // `installing` set too, so neither starts while the other runs), or how the last try failed.
    std::optional<Backup> backup;
    bool restoring = false;
    std::wstring restoreError;
    // The help under the pointer (kHelp's index, -1: none) and the ⓘ it belongs to, as last drawn.
    int tip = -1;
    Rect tipAnchor;
    // The Games pane's colour: the game edited (index in games::all_games; -1: the selected game), the wheel as last
    // drawn, and the colour as hue (degrees), saturation and brightness (percent), kept apart from its RGB so a dark
    // colour keeps its hue; colorLoaded is the game they were read for.
    int colorGame = -1, colorLoaded = -2;
    Rect colorWheel;
    float colorHue = 0, colorSat = 1;
    int colorValue = 100;
    // The game launched from here, followed until the next launch (launch_watch.h): the action bar's status.
    LaunchWatch watch;
    bool watchRecorded = false;  // the watched launch's streak and attribution kept (record_launch)
    // Restore Defaults: the settings before it, for Undo (the action bar, Ctrl+Z) until the next change.
    std::optional<Settings> undoRestore;
    // The last few sessions (session_history.h), newest first, each with the settings it ran with: Diagnostics compares
    // the last session with the one before it.
    std::vector<SessionRecord> sessions;
    // Which games are installed, by id (refresh_installed): the others get no tab unless the Games pane gives them one.
    std::map<std::wstring, bool> installed;
    // The open sheet, its name field (a native edit over the canvas at sheetEditRect, like the report's), and whether
    // the next paint gives that field the keyboard.
    Sheet sheet;
    HWND sheetEdit = nullptr;
    Rect sheetEditRect;
    bool sheetFocusField = false;
    bool drawingSheet = false;  // paint is drawing the sheet: its controls show hover
    // The Settings panel and a mod's Details are being drawn: their buttons and links show a clear hover (controls.h
    // StrongHover), not the launcher's usual slight one.
    bool strongHover = false;
    // The labels drawn this frame (Find a setting), and the section being drawn (form.cpp).
    std::vector<DrawnLabel> drawnLabels;
    std::wstring drawingSection;
    // Find a setting (search.cpp): open, its field (a native edit over the canvas), the pages' labels as last indexed,
    // the matches for the field's text and the one Return picks.
    bool searchOpen = false, searchIndexed = false, searchFocusField = false;
    HWND searchEdit = nullptr;
    Rect searchEditRect, searchAnchor;
    std::vector<SearchEntry> searchIndex;
    std::vector<int> searchResults;
    int searchSelected = 0;
    // The row it jumped to: highlighted until highlightUntil (GetTickCount64), scrolled into view once.
    DrawnLabel highlight;
    unsigned long long highlightUntil = 0;
    bool highlightScroll = false;
    // A hit's own tip (Hit::tip) under the pointer: its text (app.tip is then kTipText).
    std::wstring tipText;
    // The cards drawn this frame (card.cpp): their titles and what each one's Reset this card does.
    std::vector<std::wstring> cardTitles;
    std::vector<std::function<void(Settings&)>> cardResets;
    // The cards' Mores: those open (by key: card title / its label), and this frame's keys (kMore's options).
    std::set<std::wstring> moreOpen;
    std::vector<std::wstring> moreKeys;
    // The card grid's columns (card.cpp card_grid): each card's (by title) while the page, the game and the column count
    // (cardGridKey) stay the same, so a card growing or appearing moves only the cards under it in its column.
    std::wstring cardGridKey;
    std::map<std::wstring, int> cardColumns;
    // Disclosures: when each parent (by Ctl) turned on, while its rows slide open, and its state as last drawn.
    std::map<int, unsigned long long> revealStart;
    std::map<int, bool> revealLast;
    // The open panel (panels.cpp), its parent when opened from Settings (Streaming, Custom colour), its content's
    // scroll and the content's rect as last drawn.
    PanelKind panel = PanelKind::None;
    PanelKind panelParent = PanelKind::None;
    float panelParentScroll = 0;
    Ctl panelParentFocus = kNone;
    int panelParentFocusOption = -1;  // which game's colour button, for one
    int settingsTab = 0;  // 0 Mods, 1 Games in the rail, 2 General & tray, 3 Backup & release
    bool searchIndexing = false;  // true during offscreen Ctrl+K indexing (no disk scans or HTTP fetches)
    float panelScroll = 0, panelScrollMax = 0;
    Rect panelBody;
    // The Overview's summary cards as last drawn: the card each one opens (kOverviewCard's options).
    std::vector<SearchEntry> overviewTargets;
    // The Preview card shows the left eye (0), both (1) or the right eye (2): a view, not a setting.
    int previewEye = 0;
    // Undo for the last change (changed()): the settings as last saved, those before the last change and what it changed
    // ("Feather 20% → 30%"), the bar showing it until undoUntil; undoing: the change being saved is the undo itself.
    Settings lastSaved;
    std::optional<Settings> undoChange;
    std::wstring undoText;
    unsigned long long undoUntil = 0;
    bool undoing = false;
    // The In-game settings page: LMU's files as last read (lmu_game_refresh), and what the last change said (an error:
    // tone 2).
    lmu_settings::Snapshot lmuGame;
    // The Mods card: the installed mods (mod_catalog.h) and what the core will decide for each, as last read
    // (mods_refresh); whether the layer DLL is officially signed.
    std::vector<ModEntry> mods;
    std::vector<ModStatus> modStatus;
    // A mod slider's position (steps from its min), by kModSetting0's offset (mod * kModSettingsMax + setting), as the
    // Mods card last drew it; -1: not a slider shown. slider_value points here; changed() writes a moved one (mods_sliders_flush).
    std::vector<int> modSliders = std::vector<int>(kModsMax * kModSettingsMax, -1);
    std::vector<int> modSlidersWritten = std::vector<int>(kModsMax * kModSettingsMax, -1);
    bool modsRead = false;
    std::wstring modsDeveloperFolder;  // developer mode's folder as last read (mod_trust.h developer_folder); empty: off
    bool coreOfficial = false;
    // Their updates: the newest release of each of Sim-QVFR's own mods, and of each community mod that names its own
    // releases (by id), as last checked; a check or an
    // install running; what the last one said (tone 2: an error).
    std::map<std::wstring, ModRelease> modReleases;
    std::map<std::wstring, std::wstring> modUpdateErrors;  // a community mod's releases that couldn't be read, and why
    // Sim-QVFR's own mods with a newer release (the mods index) this Sim-QVFR is too old for: what to say, by id.
    std::map<std::wstring, std::wstring> modNeedsNewerCore;
    // Sim-QVFR's own mods not installed, from the mods index (game_picker_ui.cpp): the first start's picker (open over
    // everything while `pickerOpen`) and Settings > Mods' More games. Each row's install state: 0 none, 1 waiting,
    // 2 installing, 3 done, 4 failed (its error).
    struct GameRow {
        PickerEntry entry;
        int state = 0;
        std::wstring error;
    };
    std::vector<GameRow> gameRows;
    int gamesIndex = 0;          // 0 not read, 1 reading, 2 read, 3 couldn't be read (gamesIndexError)
    std::wstring gamesIndexError;
    bool gamesNotPublished = false;  // the index read failed with GitHub's 404: nothing published yet
    ModsIndex gamesIndexData;  // as last read
    bool pickerOpen = false, gamesInstalling = false;
    InstallProgress gamesProgress;
    float pickerScroll = 0, pickerScrollMax = 0;
    // Where the Settings-type panel and a mod's Details were last drawn: a click outside one closes it.
    Rect panelCard, modDetailCard;
    bool modsChecked = false, modsBusy = false;
    // Update all (start_mods_update_all): the mods still to install (by id), how many were, a community mod's "approve it
    // again" to say at the end, and what runs after the last.
    std::vector<std::wstring> modsQueue;
    bool modsQueueRunning = false;
    int modsQueueCount = 0;
    std::wstring modsQueueNote;
    std::function<void()> modsQueueDone;
    int modDetail = -1;           // the mod whose Details are open over the Settings panel (pane_mods/); -1 none
    bool modDetailTech = false;   // its Technical details shown
    float modDetailScroll = 0, modDetailScrollMax = 0;
    // The scrollbars as last drawn (scroll_marks), by ScrollTarget: the view, the thumb's top and height, the length it
    // travels; and the one being dragged (-1 none), where the pointer holds its thumb.
    struct ScrollBar {
        Rect view;
        float thumbY = 0, thumbH = 0, top = 0, travel = 0;
    } scrollBars[kScrollTargets];
    int scrollDrag = -1;
    float scrollGrab = 0;
    // An open panel's (or a mod's Details') controls as drawn, before its clip dropped those scrolled out of sight: its
    // Tab order reaches them all (focus_order), scrolling the one it reaches into view.
    std::vector<Hit> panelStops;
    size_t panelStopsBegin = 0, panelStopsEnd = 0;  // its scrolled content's in it (the rest: its header and footer)
    std::wstring modsMessage;
    int modsTone = 3;
    bool lmuGameRead = false;
    std::wstring lmuGameMessage;
    int lmuGameTone = 3;
};

// The window (window_state.cpp).
extern App app;

// The timer follow_ini runs on (app_actions.cpp).
inline constexpr UINT_PTR kFollowTimer = 1;

// A setting's help (help.cpp): what it does and what it costs, by its label.
struct Help {
    const wchar_t* label;
    const wchar_t* text;
};

// A pop-up menu item's height (chrome.cpp's popup_menu_rect).
inline constexpr float kMenuItemH = 32;
// A pop-up row without a colour dot (Popup::swatches).
inline constexpr uint32_t kNoSwatch = 0xffffffffu;

// window_state.cpp
std::wstring game_name();
std::wstring short_name();
bool game_has(bool games::GameFeatures::*feature);
std::wstring not_yet();
// picture.cpp: Sim-QVFR's own DLSS can be used with these settings (a game with it, QVFR, an RTX card, multi-view
// rendering); otherwise `why` says what's missing.
bool own_dlss_available(std::wstring* why = nullptr);
// picture.cpp: this PC upscales with AMD FSR instead (no NVIDIA RTX card: AMD, Intel, older NVIDIA): the FSR card in
// DLSS's place, the same [dlss] settings.
bool fsr_pc();
// picture.cpp: AMD FSR runs the game's views: fsr_pc(), or a game that offers FSR beside DLSS (ATS, ETS2:
// games::dlss_in_game_chain) with [dlss] upscaler on FSR. FSR's names for the modes then.
bool fsr_chosen();
// picture.cpp: the game's own upscaler, DLSS or FSR, can be used with these settings (a game with it, QVFR).
bool own_upscaler_available(std::wstring* why = nullptr);
// "DLSS" or "FSR", as this PC gets it.
const wchar_t* upscaler_name();
// app_actions.cpp: AMD's FSR provider query started on a worker (once).
void start_fsr_probe();
// picture.cpp: the game draws its focus views by multi-view rendering (GameFeatures::multiView or layerMultiView: LMU,
// ATS, ETS2), and how on this PC: NVIDIA's multi-view rendering on an RTX 20 series or newer, Sim-QVFR's own
// (instancing) elsewhere. `full`: with why, for the Rendering card.
bool multi_view_game();
std::wstring multi_view_way(bool full = false);
Color col(uint32_t rgb, float alpha = 1);
bool layers_dirty();

// app_actions.cpp
COLORREF colorref(uint32_t rgb);
t::Accent builtin_accent(const games::GameInfo& game);
t::Accent game_accent(const games::GameInfo& game);
ThemeChoice read_theme_choice();
// [launcher] language read and its lang\ file made current (at start-up), and the About pane's pop-up: its items
// (Windows' language, English, each file in its own name) and the choice saved and applied at once.
void read_language();
int language_items(std::vector<std::wstring>& items);
void choose_language(int option);
void cycle_theme();
void apply_theme();
bool eye_warning();
void push_live();
std::string ini_text();
void changed(bool save = true);
void refresh_profiles();
void reload_runtime();
void follow_ini();
void refresh_checks();
int* slider_value(Ctl id);
Range slider_range(Ctl id);
std::vector<FocusStop> focus_order();
void launch();

// update_install.cpp
void start_update_check();
void update_done(UpdateResult* r);
void ask_update_check();
// The launcher's start-up: Sim-QVFR's and every mod's update check, always and silently (nothing installs by itself), so
// About and Settings show Install right away. [launcher] update_check only decides whether a window also tells about
// what was found (startup_updates_poll, from the 500 ms timer, once both checks are done and nothing else is open).
void start_startup_update_checks();
void startup_updates_poll();
bool installable();
bool game_running();
// Install: asked first in a sheet, or (`ask` false: the start-up window's Update, already the user's answer) straight away.
void start_install(bool ask = true);
void install_done(InstallResult* r);
void refresh_backup();
void skip_release(bool skip);
void start_restore();
// A nightly's Go back to stable: the newest stable release looked up, asked first, then installed over the nightly
// (install.h dropOld: the nightly's own mods into the backup; each game's settings carried, settings_per_game).
void start_go_previous();
void go_previous_found(UpdateResult* r);
// Settings from an older Sim-QVFR (settings_upgrade_ui.cpp): the notice of what came along, once, or on a first start
// with fresh settings the offer to import them; false when neither shows (`then` once the notice is closed).
bool show_settings_upgrade_note(std::function<void()> then);
// Settings > Import from Sim-QVFR 1.2: a folder chosen, asked first, its settings imported, what moved shown.
void start_import_settings();
void restore_done(InstallResult* r);

// help.cpp
extern const Help kHelp[];
// kHelp by a label as drawn (current language or English): its index (-1 none) and its text in the current language.
int help_index(const std::wstring& label);
// While one is alive, no label finds Sim-QVFR's own help (a mod's settings: a label such as "Focus views" is theirs, and
// they bring their own tooltip).
struct OwnHelpOnly {
    OwnHelpOnly();
    ~OwnHelpOnly();
    OwnHelpOnly(const OwnHelpOnly&) = delete;
    OwnHelpOnly& operator=(const OwnHelpOnly&) = delete;
};
// While one is alive (a mod's row, inside OwnHelpOnly), its label `label` gets an ⓘ showing `tip` (settings.json
// "tooltip"), as Sim-QVFR's own labels show their help; an empty `tip` gives none. Both must outlive it.
struct OwnTip {
    OwnTip(const std::wstring& label, const std::wstring& tip);
    ~OwnTip();
    OwnTip(const OwnTip&) = delete;
    OwnTip& operator=(const OwnTip&) = delete;
};
const wchar_t* help_for(const std::wstring& label);
// shell.cpp: `text` cut to `w` in `style` with an ellipsis when it doesn't fit.
std::wstring fit(const std::wstring& text, const t::TypeStyle& style, float w);
// `text` in lines of at most `w` in `style`: broken at spaces or after a hyphen, or inside a word longer than a line (and
// in CJK, which has none). One line when it fits.
// A line broken at a separator (" · ") doesn't show it: the next line never starts with a lone "·".
std::vector<std::wstring> break_lines(const std::wstring& text, const t::TypeStyle& style, float w);
// A summary of parts joined by " · " ("Eye tracked · Periphery 40% · Focus 129%") in lines of at most `w` (joined by
// "\n"), broken between its parts rather than inside one: a part that fits on a line by itself stays whole, a longer one
// breaks between its words; where a line breaks, its separator isn't drawn; the parts joined with one spacing (" · ").
// Without a separator, `text` as it is. Drawn only: what is read keeps the line as it is.
std::wstring part_lines(const std::wstring& text, const t::TypeStyle& style, float w);
// `style`, or a size smaller when one of `text`'s words (a long German compound) is wider than `w` in it: a label shrinks
// a step before a word of it is split.
t::TypeStyle fit_words(const std::wstring& text, const t::TypeStyle& style, float w);
void help_icon(const std::wstring& label, float x, float y);
void help_tip();

// sheet.cpp
void close_sheet(int button);
void sheet_key(WPARAM key);
void sheet_card();
void place_sheet_edit();
void create_sheet_edit();

// pane_layers.cpp
void refresh_layers(bool keepDraft = true);
int layer_rows();
std::wstring friendly_layer(const std::string& name, const std::wstring& manifest = {});
// pane_diagnostics.cpp: what limited a session's frame (SessionInfo::limited, the layer's words) in plain words.
std::wstring limited_text(const std::wstring& reason);
// overview.cpp: a session's time ("2026-11-12 14:35") as the launcher shows it ("12 Nov, 14:35").
std::wstring short_time(const std::wstring& time);
// overview.cpp: a session's time, stint and length ("14 Dec, 16:21, stint 2, 9 min"; `last`: "… (last)").
std::wstring session_when(const SessionRecord& r, bool last);
void edit_launcher_layers(const std::function<void(LauncherLayers&)>& change);
void toggle_layer(int i);
void move_layer(int i, int step);
void apply_layers();

// pane_diagnostics.cpp
std::wstring logs_folder();
bool copy_text(const std::wstring& text);
void copy_summary();
std::wstring clipboard_text();
bool report_edit_fits();
// The diagnostics' captures and image dumps (log_retention.h diagnostics_paths) to the Recycle Bin; Windows asks first where a drive
// has none.
void clear_captures();

// pane_report.cpp
void export_logs();
void report_issue();
void show_report_zip();
void drag_report_zip(int px, int py);
float report_pane(float x, float y, float w, bool draw);
void place_report_edit();
void create_report_edit();

// pane_profiles.cpp: Manage profiles (a panel), and using, saving and pasting profiles.
float profiles_pane(float x, float y, float w, bool draw);
void use_profile(const std::wstring& name);
void save_current_profile();
void paste_profile();

// pane_hotkeys.cpp
void open_pads();
std::wstring pads_found();
void end_capture();
void start_capture(int action, bool pad);
bool capture_key(WPARAM vk);
void capture_poll();

// pane_checks.cpp
void fix_check(const Check& c);
// A guide link (preflight.h's kAcGuideUrl, ...): the package's own copy beside the launcher when it has one
// (local_guide; its default viewer, else Notepad), else the link in the browser.
void open_guide(const std::wstring& url);
// A check about a feature that can be turned off (Foveated DLSS, DLSS): what it turns off ("Foveated DLSS"), or empty.
std::wstring check_feature(const Check& c);
void turn_off_for(const Check& c);

// pane_games.cpp
void refresh_installed();
// The Render path card shows for the selected game (Assetto Corsa EVO's Four views or classic replay).
bool render_path_shown();
bool installed(const games::GameInfo& game);
bool game_shown(const games::GameInfo& game);
// Whether `game` can have a tab at all: a nightly's own game only while its mod is installed (pane_games.cpp).
bool game_available(const games::GameInfo& game);
// The selected game moved to the first one shown, when it isn't (its mod removed); after the mods list is read again.
void keep_selected_game_shown();
// Sim-QVFR's own mods installed, by id (pane_mods/actions.cpp, from the mods list).
std::set<std::wstring> installed_own_mods();
int shown_game_count();
const games::GameInfo& color_game();
void load_color_edit();
void apply_color_edit();
void set_color_from(float x, float y);
int color_game_index();
// Whether the selected game can be raced online with Sim-QVFR (the Online racing card's, the Overview's); `tone`: badge's.
std::wstring online_status(int& tone);
void use_color_preset(int preset);
// A game's colour button on the Games card: its drop-down (own colour, the presets, Custom…), and an item chosen there.
void open_color_menu(int game);
void choose_color_menu(int option);
// The colour panel's content (Custom… on the Games card), and the Game tab's cards.
float color_panel(float x, float y, float w, bool draw);
float game_page(float x, float y, float w, bool draw);

// pane_mods/: the Mods card on the Game tab; the mods read again; a control of its own used (true: handled).
void mods_refresh();
// The mods' status.json read again where it changed (the window's 500 ms timer): repaints when a line did.
void mods_status_poll();
// The Game tab's card of a game a mod adds: its icon, "Mod by <author>, v<version>", its source link (pane_mods/).
// False (no card) for one of Sim-QVFR's own games.
struct Card;
bool mod_game_card(Card& card);
// The shown game's mod as Report an issue sees it (pane_mods/): whose it is (`community`: not Sim-QVFR's), where its
// reports go (mod.json "issues"). False when it isn't a game a mod adds, or the mod names no repository.
bool shown_game_issue_target(ModIssueTarget& target, bool& community);
// A game a mod adds whose mod the core takes (its offline verdict isn't refused): it gets a tab by default.
bool mod_game_approved(const games::GameInfo& game);
// A game a mod adds whose mod is still in the mods list (mod_catalog.h mod_listed): false once the mod is removed.
bool mod_game_listed(const games::GameInfo& game);
// A mod covering the shown game says "experimental": true in its mod.json (pane_mods/game_cards.cpp).
bool shown_game_experimental();
// The external-start card's buttons (kImplicitAction; card.h ImplicitAction), pane_games.cpp.
void implicit_action(int action);
// A game with a tab unless hidden: installed, or mod_game_approved (pane_games.cpp).
bool shown_by_default(const games::GameInfo& game);
// The installed mods as the crash attribution knows them (crash_blame.h): read first if they weren't.
std::vector<BlameMod> blame_mods();
// app_actions.cpp: a finished launch's crash streak and attribution kept, once it settled (safe_mode.h, crash_blame.h);
// the sheet for a crash or fault in a mod (the launch badge's LaunchLink::Mod): whose it was, where to report it, and
// one launch without it once safe mode is offered.
void record_launch(bool exited = false);  // exited: the game exited, even before it settled
void open_mod_crash_sheet();
bool mods_press(Ctl id, int option);
// A mod's slider (kModSetting0..kModSettingLast): its position and range, or null when that setting isn't a slider.
int* mod_slider_value(Ctl id);
Range mod_slider_range(Ctl id);
// A mod's choice of more than four options (a pop-up button): its labels and the one chosen now; -1 when `id` isn't
// one (pointer.cpp's choice_items asks it first; choose() then hands the pick to mods_press).
int mod_choice_items(Ctl id, std::vector<std::wstring>& items);
// The mod sliders moved since they were last written, into [mod_<id>] (changed() calls it).
void mods_sliders_flush();
float settings_pane(float x, float y, float w, bool draw);  // the Settings panel (pane_settings.cpp)
int settings_tab_items(std::vector<std::wstring>& items);
void settings_tab_bar(const Rect& r);
void draw_mod_tile(const ModEntry& m, const Rect& r);
float settings_mods_tab(float x, float y, float w, bool draw);

// pane_streaming.cpp: Settings > Streaming (a panel): the clean mirror for OBS ([mirror], quad/mirror_settings.h).
float streaming_pane(float x, float y, float w, bool draw);
// Its pop-up's items (the Spout feed's size) and the one chosen; its choices applied.
int streaming_choice_items(Ctl id, std::vector<std::wstring>& items);
void streaming_choose(Ctl id, int option);
// Settings' Streaming row: on or off, and its outputs.
std::wstring streaming_summary();

// pane_lmu_game.cpp: Le Mans Ultimate's own graphics settings (lmu_game_settings.h). The page; its files read again (the
// page opened, the window back in front); whether a control is one of its own, a choice's items and the one chosen, a
// choice made, a control used.
float lmu_game_page(float x, float y, float w, bool draw);
bool lmu_game_shown();
// A game with Sim-QVFR's own frame generation shown (GameFeatures::frameGen: LMU, ACE, Assetto Corsa; the Picture tab's
// card, pane_games.cpp own_fg_card).
bool own_fg_game_shown();
void lmu_game_refresh();
bool lmu_game_ctl(Ctl id);
bool lmu_game_choice(Ctl id);
int lmu_game_items(Ctl id, std::vector<std::wstring>& items);
void lmu_game_choose(Ctl id, int option);
void lmu_game_activate(Ctl id, int option);

// panels.cpp: a panel over the window (Report an issue, a game's colour, Manage profiles, About); Escape or its ✕ closes
// it. Its title and content are Find a setting's too.
std::wstring panel_title(PanelKind kind);
float panel_content(PanelKind kind, float x, float y, float w, bool draw);
void open_panel(PanelKind kind);
void close_panel();
void panel_overlay();
void mod_details_overlay();
// The hits pushed since `from` cut to `clip` (a scrolled list's visible part), those wholly outside it dropped, so a
// row scrolled under a header or footer never takes a click meant for what is drawn there (pointer.cpp).
void clip_hits_since(size_t from, const Rect& clip);
// The nightly's first-start game picker (game_picker_ui.cpp): shown when [mods] picked isn't set and no first-party mod
// is installed; over everything, only it answers while open.
void start_game_picker_if_needed();
void game_picker_overlay();
bool game_picker_press(Ctl id, int option);
void close_game_picker(bool skipped);
// The picker opened again on request (Launch with no game yet): the same window, picked already set.
void open_game_picker();
// Settings > Mods' "More games from Sim-QVFR": the mods index read once a session (or again on Check for updates), the
// group drawn into the Settings panel.
void read_games_index();
// The rows again from the index last read (a mod installed, removed or gone back), without reading it again.
void refresh_game_rows();
class Body;
void more_games_group(Body& b);
// The package's mods folder (pane_mods/actions.cpp).
std::wstring launcher_mods_folder();  // a mod's Details over the Settings panel (pane_mods/details.cpp)
void close_mod_details();

// accessibility.cpp: UI Automation (screen readers): the window's provider (WM_GETOBJECT), the focus and state events
// after each paint, and letting go of it when the window closes.
bool accessibility_object(HWND hwnd, WPARAM wParam, LPARAM lParam, LRESULT& result);  // false: not UIA's request
void accessibility_after_paint();
void accessibility_close();

// overview.cpp: the Overview tab, and its profile segments (the presets, then Custom) and the one chosen.
float overview_page(float x, float y, float w, bool draw);
int overview_profile(std::vector<std::wstring>& items);
void choose_overview_profile(int option);

// picture.cpp: the Picture tab's cards.
float picture_page(float x, float y, float w, bool draw);

// pane_foveation.cpp: the foveation preview, its legend and its readouts (the Preview card's).
float preview(float x, float y, float w, bool draw);
float preview_legend(float x, float y, float w, bool draw);
float readout(float x, float y, float w, const std::wstring& name, const std::wstring& value, bool draw,
              const std::wstring& of = L"");
float eyebrow(float x, float y, float w, const std::wstring& text, bool draw);
float readouts_card(float x, float y, float w, bool draw);


// pane_menu.cpp
float placement_preview(float x, float y, float w, bool draw);
float placement_caption(float x, float y, float w, bool draw);
float placement_readouts(float x, float y, float w, bool draw);

// headset.cpp: the Headset tab's cards.
float headset_page(float x, float y, float w, bool draw);

// developer.cpp: the Developer tab's cards; its switches pressed.
float developer_page(float x, float y, float w, bool draw);
bool developer_press(Ctl id);


// pane_about.cpp: the About panel's content.
float about_pane(float x, float y, float w, bool draw);

// chrome.cpp
bool pane_shown(int pane);
int shown_pane(int pane, int step, int from);
const wchar_t* pane_label(int pane);
float pane_content(float x, float y, float w, bool draw);
Rect popup_menu_rect();
float popup_row_height(size_t i);
void edit_font();
void paint();

// shell.cpp: the tabs and their pages, the rail, the top bar and the page strip.
// The tabs shown: the Developer tab only with [launcher] developer=1 (the last of kTabs).
int tab_count();
// The shown game's layout from its mod (layout.json, pane_mods/), if it has one: `custom`; then the page in tab
// `tab`'s place (Picture: its first, Headset: its second, ModTab3..5: the rest), or null when that tab isn't shown.
// Not custom: null.
const ModPage* layout_page(Tab tab, bool& custom);
// Whether tab `tab` shows for the shown game (a mod's layout may have fewer tabs than Picture and Headset).
bool tab_shown(Tab tab);
Tab tab_of(Pane pane);
const wchar_t* tab_label(Tab tab);
uint32_t section_color(Tab tab);
void section_shape(Tab tab, float cx, float cy, float size);
std::vector<Pane> tab_pages(Tab tab);
void show_tab(Tab tab);
void show_page(Pane pane);
float rail_width();
std::wstring rail_abbreviation(const games::GameInfo& game);
void rail(float H);
void topbar(float W);
float page_strip(float x, float W);
void undo_bar(float W, float H);

// search.cpp: Find a setting.
void open_search();
void close_search();
void search_changed();
void search_card();
void search_index_pages(float x, float w);
void place_search_edit();
void create_search_edit();
void jump_to(const SearchEntry& entry);
void draw_highlight();

// pointer.cpp
const Hit* hit_at(float x, float y);
void set_slider_from_x(float x);
std::pair<int*, int*> placement_of(Ctl id);
void set_panel_from(float x, float y);
// The custom focus shape in the preview (kShapeCanvas): pressed at (x, y) (on a point: it is picked to drag; on the
// area: a point is added there, then dragged), dragged to (x, y), and a point's right click (removed).
void shape_press(int option, float x, float y);
void set_shape_point_from(float x, float y);
void shape_remove(int option);
// A slider of the whole shape (kShapePointY, kShapePointX with Whole shape picked) was set: its points follow.
void shape_slider_set(Ctl id);
void open_popup(Ctl owner);
// The top bar's tabs as one select (kTabMenu: they don't fit at their full names): its list of every tab shown.
void open_tab_menu();
// The profile menu, under `from`: the top bar's button, or the Overview's Custom segment (kOverviewProfile).
void open_profile_menu(Ctl from = kProfileMenu);
void open_card_menu(int card);
// A choice's items and the one chosen (a pop-up's, a segmented control's), and choosing one.
int choice_items(Ctl owner, std::vector<std::wstring>& items);
void choose_option(Ctl owner, int option);
// The choices shown as segmented controls (their arrows step through them).
bool segmented_ctl(Ctl id);
void select_game(int option);
int game_index();
void close_popup(bool accept);
int popup_item_at(float x, float y);
void choose_dlss_dll();
void use_included_dlss();
void choose_nr_dll();
// picture.cpp: DLSS-NR can be turned on with these settings (Sim-QVFR's own DLSS available and on, and the player's
// nvngx_dlssnr.dll chosen and there).
bool own_nr_available(std::wstring* why = nullptr);
void choose_game_folder();
void undo_restore();
// The last change undone (the undo bar's Undo, Ctrl+Z, the profile menu), and the settings now on disk taken as saved.
void undo_change();
void settings_reloaded();

// input.cpp
void activate(Ctl id, int option);
void set_slider(Ctl id, int value);
float dip(LPARAM lp, bool y);
void on_key(WPARAM key);

}  // namespace simqvfr::launcher::ui::win
