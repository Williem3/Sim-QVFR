// The in-headset settings menu: its keys and controllers, profiles, rendering and frame layer.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <dxgi1_4.h>

#include "probe/frame_parts.h"
#include "dev_build.h"
#include "engine/d3d12_multiview.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "engine/dlss_settings.h"
#include "engine/fsr_upscale.h"
#include "engine/ngx_dlss.h"
#include "engine/nvapi_gpus.h"
#include "engine/nr_settings.h"
#include "engine/upscale_service.h"
#include "games/adapter.h"
#include "games/game.h"
#include "ini_put.h"
#include "input/hotkeys.h"
#include "lang.h"
#include "log.h"
#include "mod_api/mod_loader.h"
#include "profile/profiles.h"
#include "quad/focus_turn.h"
#include "quad/menu_panel.h"
#include "quad/osd.h"
#include "quad/output_density.h"
#include "quad/session_graphics.h"
#include "quad/settings_menu.h"
#include "xr.h"
#include "layer/config.h"
#include "layer/framegen_paced/hooks.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/layer.h"
#include "layer/menu_features.h"
#include "probe/hang_watch.h"

namespace simqvfr::layer {

namespace {

constexpr MenuKey kMenuKeyOf[] = {MenuKey::Up, MenuKey::Down, MenuKey::Left, MenuKey::Right};

// ACE's Four views: the Focus views mode as the core runs it (mv12::focus_upscale_state), for the mode the player
// asked (percent). The mod's render scale is the core's `asked`: one that isn't the player's hasn't been taken yet (its
// slider settle time, or a mod without it).
// ACE's Four views with live eyes: why the periphery keeps its launch size now, from the core's hold (mv12::LiveHold)
// and, when the mod holds it, the mod's reason (FocusDlssState::liveHold, SQVFR_LIVE_HOLD_*; 0: none given).
PeripheryHold menu_periphery_hold(const FocusDlssState& d) {
    const mv12::LiveEyesState st = mv12::live_eyes_state();
    if (!st.seen) return PeripheryHold::Starting;
    using H = mv12::LiveHold;
    switch (static_cast<H>(st.hold)) {
        case H::kNone:
        case H::kKeyOff:
        case H::kNotOpted:
            return PeripheryHold::None;
        case H::kNoEyeSize:
        case H::kWaitSet:
            return PeripheryHold::Starting;
        case H::kFramegen:
            return PeripheryHold::Framegen;
        case H::kNoSlots:
            return PeripheryHold::FocusTexturesOff;
        case H::kMod:
            return d.liveHold == 1   ? PeripheryHold::ModPasses
                   : d.liveHold == 2 ? PeripheryHold::ModMsaa
                   : d.liveHold == 3 ? PeripheryHold::ModFsr
                   : d.liveHold == 4 ? PeripheryHold::Framegen
                   : d.liveHold == 5 ? PeripheryHold::ModDlssMode
                   : d.liveHold == 6 ? PeripheryHold::ModNoDlss
                                     : PeripheryHold::Mod;
        case H::kPass:  // (a pass with no rule holds still: no retry promised for it)
            return st.still ? PeripheryHold::PassStill : PeripheryHold::Pass;
        case H::kConstRoom:
            return PeripheryHold::ConstRoom;
        case H::kNoSet:
            return PeripheryHold::NoSet;
        case H::kMsaaOff:  // (the core's MSAA off switch: the game's MSAA words)
            return PeripheryHold::ModMsaa;
    }
    return PeripheryHold::Mod;
}

MenuFocusMode menu_focus_mode(int askedPercent, const FocusDlssState& d) {
    const mv12::UpscaleState u = mv12::focus_upscale_state();
    MenuFocusMode m;
    if (!u.seen) return m;
    m.drawnW = static_cast<int>(u.drawnW), m.drawnH = static_cast<int>(u.drawnH);
    m.outW = static_cast<int>(u.outW), m.outH = static_cast<int>(u.outH);
    m.capped = u.capped && u.askedW > 0 && u.askedH > 0;
    m.capMsaa = m.capped && u.msaa;
    m.askedW = static_cast<int>(u.askedW), m.askedH = static_cast<int>(u.askedH);
    using A = MenuFocusMode::GameAa;
    m.gameAa = u.msaa || d.gameAa == SQVFR_GAME_AA_MSAA ? A::Msaa
               : d.gameAa == SQVFR_GAME_AA_FSR          ? A::Fsr
               : d.gameAa == SQVFR_GAME_AA_FSR_NATIVE   ? A::FsrNative
               : d.gameAa == SQVFR_GAME_AA_FSR_BELOW    ? A::FsrBelow
               : d.gameAa == SQVFR_GAME_AA_DLSS         ? A::Dlss
                                                        : A::Unknown;
    {  // (the menu's words follow it: one line when it changes)
        static A said = A::Unknown;
        if (m.gameAa != said) {
            said = m.gameAa;
            static const char* const kAa[] = {"not said (the menu's words as before)",
                                              "DLSS",
                                              "MSAA (the Focus views row shows it, fixed)",
                                              "FSR (the held note says focus modes need its DLSS)",
                                              "FSR at Native AA, handed to the core's focus AA (the notes say FSR)",
                                              "FSR below Native AA (the note asks for Native AA)"};
            logf(
                "settings menu: focus views: the game's anti-aliasing reads as %s (the core's multisampled rooms %d, "
                "the mod's word %d)",
                kAa[static_cast<int>(said)], u.msaa ? 1 : 0, d.gameAa);
        }
    }
    const double asked = askedPercent / 100.0;
    using O = mv12::UpscaleOff;
    // The mode asked waits for the mod's budget on its DLSS creations (SqvfrFocusDlssState::focusWaitScale; 0 from a mod
    // without it): the mode before still runs, the one asked follows once there is room.
    if (d.focusWaitScale > 0 && std::fabs(d.focusWaitScale - asked) < 0.006) {
        m.off = FocusModeOff::Waiting;
        m.waitWhy = d.focusWaitWhy;
        return m;
    }
    // The mod couldn't make this mode's upscaler (SqvfrFocusDlssState::focusRefusedScale; 0 from a mod without it):
    // DLAA until another mode is asked, no timed retry.
    if (asked < 1.0 && d.focusRefusedScale > 0 && std::fabs(d.focusRefusedScale - asked) < 0.006) {
        m.off = FocusModeOff::Refused;
        return m;
    }
    if (asked < 1.0 && std::fabs(u.asked - asked) > 0.006) {
        m.off = FocusModeOff::ModNotAsked;
        return m;
    }
    switch (u.off) {
        case O::kNone:
            m.off = FocusModeOff::None;
            break;
        case O::kKeyOff:
            m.off = FocusModeOff::KeyOff;
            break;
        case O::kTexturesOff:
            m.off = FocusModeOff::TexturesOff;
            break;
        case O::kMsaa:
            m.off = FocusModeOff::Msaa;
            break;
        case O::kTexturesRefused:
        case O::kTexturesFailed:
            m.off = FocusModeOff::TexturesRefused;
            break;
        case O::kNoFocusAa:
            m.off = FocusModeOff::NoFocusAa;
            break;
        case O::kBackoff:
            m.off = FocusModeOff::Backoff;
            break;
        case O::kCapped:
            m.off = FocusModeOff::Capped;
            break;
        case O::kTooSmall:
            m.off = FocusModeOff::TooSmall;
            break;
        case O::kDlaaAsked:
            m.off = asked < 1.0 ? FocusModeOff::ModNotAsked : FocusModeOff::None;
            break;
        default:
            m.off = FocusModeOff::Settling;
            break;  // (no device yet, textures being made, the gate settling)
    }
    return m;
}

}  // namespace

int64_t qpc_ms(int64_t ms) {
    static const int64_t frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    return frequency * ms / 1000;
}

bool game_focused() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

namespace {

double native_center_ppd();  // below

// What the running game launched with, as the menu's pages, notes and pixel counts take it (MenuLaunch): the views'
// launch sizes, the native eye, the crop, what the game has, the output cap. No file access: the A/B table's pixel
// rows (ab_pixels) take it on the frame thread too.
MenuLaunch menu_launch_sizes() {
    MenuLaunch m;
    const Views4Layout& l = experiment.views4Layout;
    {
        std::lock_guard guard(quad.mutex);  // the native eye, for the notes' pixel sizes
        m = {l.outer * 100, l.focus * 100, l.focusHeight * 100, static_cast<int>(quad.nativeW),
             static_cast<int>(quad.nativeH)};
    }
    m.cropWidth = l.cropWidth * 100;  // the launch crop
    m.cropHeight = l.cropHeight * 100;
    {  // ... side by side (the View page's note for a game whose crop waits for its next start)
        const FovCrop c = experiment.crop();
        m.cropLaunchTop = static_cast<int>(std::lround(c.top * 100));
        m.cropLaunchBottom = static_cast<int>(std::lround(c.bottom * 100));
        m.cropLaunchOuter = static_cast<int>(std::lround(c.outer * 100));
        m.cropLaunchInner = static_cast<int>(std::lround(c.inner * 100));
    }
    const games::GameFeatures features = game_features();  // what the game has: the rest is left out
    // The pages and rows its features give (menu_features.h), then this run's own below.
    menu_game_features(m, features, game && game->qvfr_periphery_next_start());
    m.textureMatch = features.peripheryTextureMatch && experiment.replayCompose;  // ACE's API path
    // Only where it applies: the multi-view service running with the mod's opt-in (AC Evo's Four views path).
    m.textureDetail = menu_texture_detail(features, mv12::running() && mv12::periphery_mip_counts().on);
    if (const char* why = m.showcase ? stock_refusal() : nullptr)
        m.stockBlocked.assign(why, why + std::strlen(why));
    m.carLighting = features.carLighting && experiment.views4;  // night cars: QVFR's multi-view path
    m.carLightReady = m.carLighting && experiment.carLightAtLaunch;
    m.carLightFlowOff = m.carLighting && experiment.carLightFlowOff;  // greyed: the optical flow took the cars' motion
    m.focusCorridor = features.focusCorridor && experiment.views4;  // road focus: QVFR's (LMU)
    m.focusQuads = experiment.focusLayer == 2 && !nativeQuad.active;  // its test: the quads' distance
    // Focus layer edge: a development build's test row (dev_build.h), as the Ctrl+Alt+A hotkey
    m.focusLayer = simqvfr::kDevBuild && experiment.focusLayer != 0 && !nativeQuad.active;
    m.runtimeComposes = nativeQuad.active;  // Pimax / Varjo: the box inside their focus region
    m.runtimeFocusWidth = nativeQuad.active ? static_cast<int>(nativeQuad.regionShareX * 100) : 0;
    m.runtimeFocusHeight = nativeQuad.active ? static_cast<int>(nativeQuad.regionShareY * 100) : 0;
    if (experiment.replayCompose && simqvfr::mv12::running()) {  // ACE's Four views: the focus sizes live
        m.liveResolution = m.peripheryNextStart = true;          // (the periphery at its launch size: next launch)
        m.apiMultiView = true;
        if (mv12::live_eyes_state().offered)  // ... unless the core's live eyes are offered: from the launch size down
            m.peripheryNextStart = false, m.peripheryDown = true;
    } else if (experiment.replayCompose) {
        m.liveResolution = m.peripheryNextStart = false;  // periphery and density: the next launch
    }
    if (game->shows_overlay()) {  // QVFR at the D3D11 level (ATS): the settings page, its sizes live
        m.liveResolution = true;
        m.cropPage = false;  // no view crop, helmet, focus shape or optimizer on this path
        m.helmetPage = false;
        m.shapePage = false;
        m.optimize = false;
        m.cornerFit = true;  // the sizes in effect by the SCS corner's rule (quad/corner_fit.h)
    }
    m.adapterQvfr = game && game->adapter_qvfr();  // RF2: its adapter makes QVFR, the menu steers it
    if (m.adapterQvfr) {  // no view crop, helmet, focus shape or optimizer on this path
        m.cropPage = false;
        m.helmetPage = false;
        m.shapePage = false;
        m.optimize = false;
    }
    {
        std::lock_guard guard(quad.mutex);
        m.helmetPieces = quad.helmetPiecesLoaded;
        // The output's largest size (quad/output_density.h): the D3D12 chain is made once at launch.
        double cap = 0;
        if (experiment.composing() && !nativeQuad.active && experiment.focusLayer == 0) {
            cap = output_density_cap(quad.nativeW, quad.nativeH, quad.maxW, quad.maxH,
                                     experiment.outputDensityMax.load(std::memory_order_relaxed));
            if (experiment.fixedOutput) cap = 1;  // wmr fixed output: the native eye (views4_output_chain)
            if (!experiment.views4ComposeD3D11 && quad.outChain)
                cap = std::min(cap, quad.outDensity.chainScale);
        }
        m.outputCap = cap * 100;
    }
    m.nativePpd = native_center_ppd();  // takes quad.mutex itself
    return m;
}

void menu_place(const MenuPlacement& placement) {
    const MenuPose pose = menu_pose(placement, static_cast<float>(kPanelHeight) / kPanelWidth);
    menu.layer.pose.position = {pose.position[0], pose.position[1], pose.position[2]};
    menu.layer.pose.orientation = {pose.orientation[0], pose.orientation[1], pose.orientation[2], pose.orientation[3]};
    menu.layer.size = {pose.width, pose.height};
}

}  // namespace

// The launcher changed the ini: an open menu shows the new values.
// A snapshot read before the latest step was written would put the menu back a step (and the next step's
// write would carry the old value: two quick steps lost the second), so the menu waits for a newer one.
void menu_values_changed(const IniSnapshot& s) {
    if (!menu.visible || s.writesBefore < menu.lastWrite)
        return;
    menu.model.values = s.menu;
    for (MenuMod& m : menu.model.mods)  // the launcher's Mod settings card changed one
        for (const auto& [id, values] : s.mods)
            if (id == m.id)
                m.values = values;
    menu.dirty = true;
}

void road_focus_region_known(int regionWidth, int regionHeight) {
    if (!game_features().focusCorridor || !experiment.views4 || regionWidth <= 0 || regionHeight <= 0)
        return;
    // The launcher's ini, where the next launch reads them (menu.settingsIni is only filled when the menu first
    // opens, on the render thread: read the environment here).
    std::wstring settings;
    {
        wchar_t path[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_SETTINGS", path, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
            settings = path;
    }
    ini_write_later([ini = live.ini, settings = std::move(settings), regionWidth, regionHeight] {
        const auto cap = [regionWidth, regionHeight](const std::wstring& path) {
            const wchar_t* f = path.c_str();
            if (path.empty() || !ini_flag(f, kFocusCorridor) || ini_flag(f, kGaze))  // Road focus: fixed foveation
                return;
            int width = ini_int(f, kFocusPercent), height = ini_int(f, kFocusHeightPercent, width);
            const int wasWidth = width, wasHeight = height;
            if (!road_focus_capped(ini_int(f, kFocusCorridorPreset), read_focus_shape(f), width, height, regionWidth,
                                   regionHeight))
                return;
            ini_put(f, kFocusPercent.section, kFocusPercent.key, width);
            ini_put(f, kFocusHeightPercent.section, kFocusHeightPercent.key, height);
            logf("road focus: its preset (%d%% x %d%%, set before the runtime's focus region was known) capped to the "
                 "region: %d%% x %d%% (%ls)",
                 wasWidth, wasHeight, width, height, f);
        };
        cap(ini);
        if (!settings.empty())
            cap(game_settings_ini(settings));
    });
}

// Moved from the launcher (its Headset menu pane): the panel goes there and shows, so you can see it.
void menu_placement_changed(const MenuPlacement& placement) {
    if (placement == live.menuPlacement)
        return;
    live.menuPlacement = placement;
    menu_place(placement);
    logf("settings menu: moved to %d deg right, %d deg up, %d deg wide", placement.yaw, placement.pitch, placement.width);
    if (experiment.views4 || experiment.replayCompose || game->shows_overlay())
        menu_open(qpc_now());
}

namespace {

// Profiles (profile/profiles.h) in the launcher's folder (SIM_QVFR_SETTINGS), else next to the ini the layer reads.
std::wstring menu_profiles_ini() { return menu.settingsIni.empty() ? live.ini : menu.settingsIni; }

}  // namespace

// Where this game's per-game keys go in the launcher's folder (profile/profiles.h game_settings_target): the
// launcher's ini while it shows this game, else this game's own copy, so a change made in the headset never lands in
// the settings of the game the launcher shows. Reads the launcher's ini: on the ini worker.
std::wstring game_settings_ini(const std::wstring& settings) {
    const games::GameInfo* g = games::current_game();
    if (settings.empty() || !g)
        return settings;
    return game_settings_target(settings, games::wide_id(*g));
}

namespace {

void menu_profiles_read() {
    const std::wstring ini = menu_profiles_ini();
    menu.model.profiles = profile_names(profiles_folder(ini));
    // The profile in use from the ini this game runs with: the launcher's may be showing another game's.
    const std::wstring current = current_profile((live.ini.empty() ? ini : live.ini).c_str());
    menu.model.profile = -1;
    for (size_t i = 0; i < menu.model.profiles.size(); ++i)
        if (_wcsicmp(menu.model.profiles[i].c_str(), current.c_str()) == 0)
            menu.model.profile = static_cast<int>(i);
    Profile p;
    menu.model.profileChanged = menu.model.profile >= 0 && load_profile(profiles_folder(ini), current, p, menu.model.values.eyeTracking) &&
                                !profile_matches(live.ini.c_str(), p);
}

// The profile the Profile line stepped to: its keys written to the ini the layer reloads and the launcher's, as
// the menu's own steps are; the menu shows its values once the live reload has them.
void menu_profile_use() {
    const int request = std::exchange(menu.model.profileRequest, -1);
    if (request < 0 || request >= static_cast<int>(menu.model.profiles.size()))
        return;
    const std::wstring ini = menu_profiles_ini();
    Profile p;
    if (!load_profile(profiles_folder(ini), menu.model.profiles[request], p, menu.model.values.eyeTracking)) {
        logf("settings menu: profile %ls not found", menu.model.profiles[request].c_str());
        return;
    }
    if (optimize.optimizer.running()) {
        optimize.optimizer.cancel();
        log_line("optimize: stopped (a profile was used)");
    }
    menu.lastWrite = ini_write_later([live = live.ini, settings = menu.settingsIni, p] {
        apply_profile(live.c_str(), p);
        set_current_profile(live.c_str(), p.name);
        if (!settings.empty()) {
            const std::wstring target = game_settings_ini(settings);
            apply_profile(target.c_str(), p);
            set_current_profile(target.c_str(), p.name);
        }
    });
    logf("settings menu: profile %ls (%zu keys)", p.name.c_str(), p.keys.size());
}

}  // namespace

void menu_open(int64_t now) {
    if (menu.settingsIni.empty()) {  // the launcher's own ini, where the next launch reads them
        wchar_t path[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_SETTINGS", path, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
            menu.settingsIni = path;
    }
    if (!menu.visible) {
        bool stepPending;  // reopened before its last step reached the ini: keep the values it shows
        {
            std::lock_guard guard(iniWorker.mutex);
            stepPending = iniWorker.writesDone < menu.lastWrite;
        }
        if (!stepPending)
            menu.model.values = read_menu_values(live.ini.c_str());
        // The mods the game runs with that have settings of their own (settings.json, read when each loaded): a page
        // each, their values as [mod_<id>] of the ini holds them.
        if (menu.model.mods.empty())
            for (const mod_api::LoadedModSettings& m : mod_api::loaded_mod_settings())
                if (!m.settings.empty())
                    menu.model.mods.push_back({m.id, m.name, m.settings, {}});
        if (!stepPending)
            for (MenuMod& m : menu.model.mods)
                m.values = mod_api::mod_values(live.ini, m.id, m.settings);
        menu.model.launch = menu_launch_sizes();
        menu.model.launch.apiPath = experiment.replayCompose;
        menu.model.launch.apiDlss = experiment.replayCompose && experiment.replayDlss != 0;
        menu.model.launch.apiFocusScale = experiment.replayDlssFocusScale;
        if (experiment.views4 && game->qvfr_focus_dlss()) {  // ACC's API path: its DLSS on the eyes, ours on the focus
            menu.model.launch.apiDlss = true;
            menu.model.launch.apiFocusScale = menu.model.values.dlss.focusScale;
        }
        menu.model.dlssState.clear();
        menu.model.focusMode = {};
        menu.model.peripheryHold = PeripheryHold::None;
        menu.model.colorState = v4d3d11.gradeState.load(std::memory_order_relaxed);  // the Color page's note
        if (experiment.replayCompose) {  // what DLSS runs, read each time the menu is drawn
            FocusDlssState d;
            if (FocusImages* images = focus_images())
                images->dlss_state(d);
            // The Focus views mode as the core runs it now (the row and its note).
            if (menu.model.launch.apiMultiView) {
                menu.model.focusMode = menu_focus_mode(menu.model.values.dlss.focusScale, d);
                menu.model.focusMode.densitySent = live_density_sent();
            }
            if (menu.model.launch.peripheryDown)  // why the periphery keeps its launch size now (its row and note)
                menu.model.peripheryHold = menu_periphery_hold(d);
            // The panel's note (settings_menu.cpp menu_notes), in the player's language; never logged.
            const auto letter = [](int preset) {
                return preset > 0 && preset <= 26 ? std::wstring(1, static_cast<wchar_t>(L'A' + preset - 1))
                                                  : std::wstring(lang::tr(L"default"));
            };
            static const wchar_t* const kModes[] = {I18N(L"Performance"), I18N(L"Balanced"), I18N(L"Quality"),
                                                    I18N(L"Ultra Performance"), I18N(L"Ultra Quality"), L"DLAA"};
            const std::wstring mode = d.gameQuality >= 0 && d.gameQuality <= 5 ? lang::tr(kModes[d.gameQuality]) : L"?";
            if (!experiment.replayDlss) {
                menu.model.dlssState = lang::tr(L"DLSS: off for the focus views (replay_dlss=0)");
            } else if (!d.seen) {
                menu.model.dlssState = lang::tr(L"DLSS: off in the game: periphery and focus without DLSS");
            } else {
                const bool dlaa = d.width == d.outWidth && d.height == d.outHeight;
                const MenuFocusMode& fm = menu.model.focusMode;
                const bool held = menu.model.launch.apiMultiView && fm.off != FocusModeOff::None;
                // (waiting: the mode before still runs, the nearest mode to what is drawn)
                int inUse = 100;
                if (fm.off == FocusModeOff::Waiting && fm.outW > 0 && fm.drawnW > 0)
                    for (const int p : {67, 58, 50})
                        if (std::abs(fm.drawnW * 100 / fm.outW - p) < std::abs(fm.drawnW * 100 / fm.outW - inUse))
                            inUse = p;
                const std::wstring focusMode =
                    lang::tr(dlss_choice_name(kDlssFocusModes, held ? inUse : experiment.replayDlssFocusScale));
                if (!dlaa)  // the game renders its eyes smaller in its other modes, and the focus views with them
                    menu.model.dlssState = lang::trf(
                        L"Set the game's DLSS to DLAA (now {mode}): the focus mode is picked here", {{L"mode", mode}});
                else if (d.focusRunning)
                    menu.model.dlssState = lang::trf(L"DLSS: periphery DLAA preset {eye}, focus {mode} preset {preset}",
                                                     {{L"eye", letter(d.eyePreset)}, {L"mode", focusMode},
                                                      {L"preset", letter(d.focusPreset)}});
                else
                    menu.model.dlssState = lang::trf(L"DLSS: periphery DLAA preset {eye}, focus not running",
                                                     {{L"eye", letter(d.eyePreset)}});
            }
        }
        const games::GameFeatures features = game_features();
        // Sim-QVFR's own DLSS (a game with it, in QVFR on the multi-view path, a build with the NGX SDK; the SCS games
        // in the D3D11 layer), or the upscaler service's for a game a mod brings: layer/menu_features.h.
        {
            MenuDlssInputs dl;
            dl.views4Room = experiment.views4 && experiment.views4Layout.secondViewRoom;
            dl.ngxBuilt = ngx::built_in();
            dl.fsrBuilt = fsr::built_in();
            dl.servicePage = simqvfr::upscale::page_offered();
            dl.lmuFsr = !live.ini.empty() && GetPrivateProfileIntW(L"experiment", L"lmu_fsr", 0, live.ini.c_str()) != 0;
            dl.rtx = nvapi::two_views_gpu() != nullptr;
            dl.sharpeningAtLaunch = experiment.textureSharpeningAtLaunch;
            menu_dlss_flags(menu.model.launch, features, dl);
        }
        // Sim-QVFR's own frame generation (layer/framegen.h; GameFeatures::frameGen: LMU, ACE, Assetto Corsa): its section
        // on the Perf. Enhancers page while a launch with it on runs, and the refresh to show the kick-in as fps.
        const bool paced12 = framegen_paced_d3d12::has_session();  // (Picture Perfect with its generated pictures)
        const bool paced = framegen_paced::has_session() || paced12;  // (experiment.framegen is off for its session)
        menu.model.launch.ownFg =
            (experiment.framegen || paced) && game && game->info() && game->info()->features.frameGen;
        // (the paced engine has a Picture Perfect of its own: framegen_paced/engine.h)
        menu.model.launch.ownFgInterp =
            menu.model.launch.ownFg && ((paced && !paced12) || (paced12 && framegen_paced_d3d12::moves_pictures()) ||
                                        (!paced && framegen_supports_interpolate()));
        menu.model.launch.refreshHz = paced12 ? framegen_paced_d3d12::refresh_hz()
                                      : paced ? framegen_paced::refresh_hz()
                                              : framegen_refresh_hz();
        {  // why it waits (the SCS games: the game's TAA missing), in the player's language
            const wchar_t* waiting = menu.model.launch.ownDlss ? game->qvfr_dlss_waiting() : nullptr;
            menu.model.dlssWaiting = waiting ? lang::tr(waiting) : std::wstring();
        }
        // DLSS-NR on those views: with the player's nvngx_dlssnr.dll where [dlss_nr] folder says (Sim-QVFR has none).
        {  // (sharpeningReady, fsr, fsrPc and nrPage: menu_dlss_flags above)
            const std::wstring folder = read_nr_settings(live.ini.c_str()).folder;
            menu.model.launch.ownNr = menu.model.launch.nrPage && !folder.empty() &&
                                      GetFileAttributesW((folder + L"\\nvngx_dlssnr.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
        }
        if (!optimize.optimizer.running()) {  // a finished run's detail is not kept over a reopen
            optimize.shown = false;
            optimize.note.clear();
        }
        if (!stepPending)  // the profiles, and the one in use unless a step of the menu's is on its way
            menu_profiles_read();
        menu.visible = menu.dirty = true;
        log_line("settings menu: open");
    }
    menu.hideAt = now + qpc_ms(menu_hide_ms());
}

void menu_press(MenuKey key, int64_t now) {
    if (!menu.visible) {  // the first press only opens it
        menu_open(now);
        return;
    }
    menu.hideAt = now + qpc_ms(menu_hide_ms());
    menu.dirty = true;
    if (!menu_key(menu.model, key)) {
        menu_profile_use();
        return;
    }
    const int mod = std::exchange(menu.model.modChanged, -1);
    if (mod < 0) {
        menu.model.profileChanged = menu.model.profile >= 0;
        if (optimize.optimizer.running()) {  // a value changed by hand: the optimizer's measurements no longer hold
            optimize.optimizer.cancel();
            log_line("optimize: stopped (a setting was changed)");
        }
    }
    {  // what was set, to check against what applies ("live:"); English in any language
        const std::vector<MenuLine> lines = menu_lines(menu.model, false);
        const int i = menu.model.selected;
        if (i >= 0 && i < static_cast<int>(lines.size())) {
            // With its section (the launcher's card): a page has several "Horizontal" and "Size" lines.
            std::wstring section;
            for (int k = i; k >= 0 && section.empty(); --k)
                if (lines[k].header)
                    section = L" / " + lines[k].label;
            logf("settings menu: %ls%ls: %ls -> %ls", menu_page_name(menu.model, false).c_str(), section.c_str(),
                 lines[i].label.c_str(), lines[i].value.c_str());
        }
    }
    if (mod >= 0 && mod < static_cast<int>(menu.model.mods.size())) {
        // A mod's own setting: [mod_<id>] of the ini the mod reads (this launch's copy, mod_api mods_ini) and of the
        // launcher's (SIM_QVFR_SETTINGS: every game's, as its Mod settings card writes it, never a game's own copy),
        // in the card's format, only the values that differ. The mod takes it when it next reads its settings.
        const MenuMod& m = menu.model.mods[static_cast<size_t>(mod)];
        menu.lastWrite = ini_write_later([ini = live.ini, settings = menu.settingsIni, id = m.id, entries = m.settings,
                                          values = m.values] {
            if (!ini.empty())
                mod_api::write_mod_values(ini, id, entries, values);
            if (!settings.empty() && settings != ini)
                mod_api::write_mod_values(settings, id, entries, values);
        });
        return;
    }
    // Written on the ini worker (off the render thread), to the ini the layer reloads and the launcher's
    // (the next launch starts from them); the live reload follows within a frame or two. Steps quicker than the
    // worker are written as one (IniWrite::MenuStep).
    menu.lastWrite = ini_write_later([ini = live.ini, settings = menu.settingsIni, values = menu.model.values,
                     detail = menu.model.launch.objectDetail,
                     quads = menu.model.launch.focusQuads, sharpening = menu.model.launch.sharpening,
                     eyeOff = menu.model.launch.eyeOff, carLighting = menu.model.launch.carLighting,
                     corridor = menu.model.launch.focusCorridor, match = menu.model.launch.textureMatch,
                     showcase = menu.model.launch.showcase, layer = menu.model.launch.focusLayer,
                     detailLower = menu.model.launch.textureDetail,
                     ownDlss = menu.model.launch.ownDlss || menu.model.launch.apiDlss, ownNr = menu.model.launch.ownNr] {
        write_menu_values(ini.c_str(), values, detail, quads, sharpening, eyeOff, carLighting, corridor, match, showcase,
                          layer);
        if (detailLower)
            write_texture_detail(ini.c_str(), values);
        if (ownDlss)
            write_dlss_settings(ini.c_str(), values.dlss);
        if (ownNr)
            write_nr_settings(ini.c_str(), values.nr);
        if (!settings.empty()) {
            const std::wstring target = game_settings_ini(settings);
            write_menu_values(target.c_str(), values, detail, quads, sharpening, eyeOff, carLighting, corridor, match, false,
                              layer);
            if (detailLower)
                write_texture_detail(target.c_str(), values);
            if (ownDlss)
                write_dlss_settings(target.c_str(), values.dlss);
            if (ownNr)
                write_nr_settings(target.c_str(), values.nr);
            if (target != settings) {  // the panels' places and the overlay are every game's: the launcher's ini
                write_osd_placement(settings.c_str(), values.overlay);
                write_clock_placement(settings.c_str(), values.clock);
                ini_put(settings.c_str(), L"menu", L"yaw", values.placement.yaw);
                ini_put(settings.c_str(), L"menu", L"pitch", values.placement.pitch);
                ini_put(settings.c_str(), L"menu", L"width", values.placement.width);
                ini_put(settings.c_str(), L"menu", L"hotkey_footer", values.hotkeyFooter ? 1 : 0);
            }
        }
    }, IniWrite::MenuStep);
}

namespace {

// Held keys and stick directions repeat after kRepeatDelayMs, every kRepeatMs.
bool repeat(int& held, int64_t& nextAt, int direction, int64_t now) {
    if (direction < 0) {
        held = -1;
        return false;
    }
    if (held != direction) {
        held = direction;
        nextAt = now + qpc_ms(kRepeatDelayMs);
        return true;
    }
    if (now < nextAt)
        return false;
    nextAt = now + qpc_ms(kRepeatMs);
    return true;
}

// The menu's hotkeys: the open/close one, and the four directions. A key's first press opens the menu; a wheel's
// directions act only while it shows (the game may use the same switch).
void menu_keyboard(int64_t now) {
    pad_watch_ensure();
    const bool toggle = hotkey_held(HotkeyAction::MenuToggle);
    if (toggle && !menu.hotkeyTogglePrevious) {
        if (menu.visible) {
            menu.visible = false;
            log_line("settings menu: closed");
        } else {
            menu_open(now);
        }
    }
    menu.hotkeyTogglePrevious = toggle;
    int down = -1;
    for (int i = 0; i < 4 && down < 0; ++i) {
        const HotkeyAction a = static_cast<HotkeyAction>(static_cast<int>(HotkeyAction::MenuUp) + i);
        if (key_held(hotkeys[static_cast<int>(a)].key) || (menu.visible && pad_held(a)))
            down = i;
    }
    if (repeat(menu.heldKey, menu.keyRepeat, down, now))
        menu_press(kMenuKeyOf[down], now);
}

void menu_controllers(XrSession session, int64_t now) {
    bool toggle = false;
    XrVector2f stick{};
    {
        std::unique_lock guard(gaze.mutex, std::defer_lock);
        {
            FramePartTimer part(FramePart::gazeLock);
            guard.lock();
        }
        if (!gaze.attached || !gaze.menuToggle)
            return;
        // The game syncs no actions (ACE, LMU) or stopped: the layer's set needs syncing for its states to change. The
        // gaze thread does that 250 times a second while it runs: its last sync is fresh enough for a menu button.
        // Otherwise the menu syncs it itself, at most every kMenuSyncMs (a press or a push lasts far longer), not every
        // frame.
        constexpr int64_t kMenuSyncMs = 25;
        const int64_t fresh = qpc_ms(kMenuSyncMs);
        const bool threadSynced = gaze.threadSyncQpc && now - gaze.threadSyncQpc < fresh;
        if (layer_syncs_actions(now) && !threadSynced && (!gaze.menuSyncQpc || now - gaze.menuSyncQpc >= fresh)) {
            FramePartTimer part(FramePart::actionSync);
            sync_actions(session);
            gaze.menuSyncQpc = now;
        }
        FramePartTimer readPart(FramePart::actionRead);
        XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
        get.action = gaze.menuToggle;
        XrActionStateBoolean pressed{XR_TYPE_ACTION_STATE_BOOLEAN};
        if (XR_SUCCEEDED(next.GetActionStateBoolean(session, &get, &pressed)) && pressed.isActive)
            toggle = pressed.currentState;
        get.action = gaze.menuNavigate;
        XrActionStateVector2f axes{XR_TYPE_ACTION_STATE_VECTOR2F};
        if (XR_SUCCEEDED(next.GetActionStateVector2f(session, &get, &axes)) && axes.isActive)
            stick = axes.currentState;
        if (!menu.profileLogged && (toggle || stick.x != 0 || stick.y != 0)) {
            menu.profileLogged = true;
            XrPath hand = XR_NULL_PATH;
            XrInteractionProfileState state{XR_TYPE_INTERACTION_PROFILE_STATE};
            const bool known = XR_SUCCEEDED(next.StringToPath(gaze.instance, "/user/hand/right", &hand)) &&
                               XR_SUCCEEDED(next.GetCurrentInteractionProfile(session, hand, &state));
            logf("settings menu: controller input from %s",
                 known ? path_name(gaze.instance, state.interactionProfile).c_str() : "?");
        }
    }
    if (toggle && !menu.togglePrevious) {
        if (menu.visible) {
            menu.visible = false;
            log_line("settings menu: closed");
        } else {
            menu_open(now);
        }
    }
    menu.togglePrevious = toggle;
    // A clear push in one direction; back below kRelease ends it.
    constexpr float kPush = 0.6f, kRelease = 0.3f;
    int dir = menu.stickDir;
    const float ax = std::fabs(stick.x), ay = std::fabs(stick.y);
    if (std::max(ax, ay) < kRelease)
        dir = -1;
    else if (ay >= kPush && ay > ax)
        dir = stick.y > 0 ? 0 : 1;
    else if (ax >= kPush && ax > ay)
        dir = stick.x < 0 ? 2 : 3;
    if (menu.visible && repeat(menu.stickDir, menu.stickRepeat, dir, now))
        menu_press(kMenuKeyOf[dir], now);
    else if (!menu.visible)
        menu.stickDir = dir;  // a push held while opening does not step
}

bool menu_resources(XrSession session) {
    if (!game->has_qvfr() && !game->shows_overlay())  // log only: nothing of ours in the headset
        return false;
    if (menu.chain)
        return true;
    if (menu.failed)
        return false;
    const SessionGraphics graphics = session_graphics_now();
    if (!graphics.valid())
        return false;  // no D3D11 or D3D12 session (yet)
    XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    spaceInfo.poseInReferenceSpace.orientation.w = 1;
    XrSwapchainCreateInfo chainInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    chainInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    chainInfo.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    chainInfo.sampleCount = 1;
    chainInfo.width = kPanelWidth;
    chainInfo.height = kPanelHeight;
    chainInfo.faceCount = 1;
    chainInfo.arraySize = 1;
    chainInfo.mipCount = 1;
    XrResult r = next.CreateReferenceSpace(session, &spaceInfo, &menu.view);
    if (XR_SUCCEEDED(r))
        r = next.CreateSwapchain(session, &chainInfo, &menu.chain);
    if (XR_SUCCEEDED(r))
        r = swapchain_textures(graphics, next.EnumerateSwapchainImages, menu.chain, menu.images);
    if (XR_SUCCEEDED(r) && !menu.images.empty())
        menu.upload = make_panel_upload(graphics);
    if (XR_FAILED(r) || menu.images.empty() || !menu.upload) {
        logf("settings menu: panel setup failed (%d, %s); the menu still changes settings", r, graphics.name());
        menu.failed = true;
        return false;
    }
    XrCompositionLayerQuad& l = menu.layer;
    l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;  // premultiplied pixels (panel_rgba)
    l.space = menu.view;
    l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    l.subImage.swapchain = menu.chain;
    l.subImage.imageRect = {{0, 0}, {kPanelWidth, kPanelHeight}};
    const MenuPlacement& placement = live.menuPlacement;
    menu_place(placement);
    logf("settings menu: panel ready, %d deg right, %d deg up, %d deg wide", placement.yaw, placement.pitch, placement.width);
    return true;
}

// Pixels per degree at the centre of the view at the runtime's recommended size (100% density), over
// the FOV ACE renders with: views4 reads it back from ACE's projection (the focus density is against
// it). 0 until known.
double native_center_ppd() {
    float tan[4] = {};
    Views4Frame frame{};
    if (experiment.views4 && game->qvfr_latest_frame(frame))
        std::memcpy(tan, frame.outerTan[0], sizeof(tan));
    std::lock_guard guard(quad.mutex);
    if (!(tan[1] > tan[0])) {
        if (experiment.views4 && quad.v4FovValid)
            fov_tangents(quad.v4Fov[0], tan);
    }
    // The native size spans the uncropped FOV (the crop keeps the density).
    const double width = (static_cast<double>(tan[1]) - tan[0]) / experiment.crop().kept_width();
    return quad.nativeW && width > 0.02 ? quad.nativeW / width * 3.14159265358979 / 180 : 0;
}

void menu_render() {
    const std::wstring title = menu_title(menu.model);
    const std::wstring hint = menu_hint();
    if (menu.model.launch.nativePpd <= 0)  // known once ACE has rendered a frame
        menu.model.launch.nativePpd = native_center_ppd();
    menu.model.launch.dlssHeld = experiment.views4 && game->qvfr_dlss_held();
    {  // the helmet's images load when it is first turned on: its page follows (visor, size, height)
        std::lock_guard guard(quad.mutex);
        menu.model.launch.helmetPieces = quad.helmetPiecesLoaded;
    }
    menu_frame_line();
    const MenuResolution resolution = menu_resolution(menu.model);
    const std::vector<MenuLine> lines = menu_lines(menu.model);
    const std::vector<std::wstring> notes = menu_notes(menu.model);
    const std::wstring footer = menu.model.values.hotkeyFooter
                                    ? hotkey_footer(menu.model.values.helmet.on && experiment.composing())
                                    : L"";
    // The list scrolls under the page switch to keep the selected line in view (menu_panel.h).
    menu.model.scroll = menu_first_visible(
        lines, menu.model.scroll,
        menu_list_height(resolution.shown, notes.size() + (resolution.capped ? 1 : 0), !footer.empty()));
    const std::vector<uint32_t> pixels =
        draw_menu_panel(title, resolution, menu_stats(menu.model), lines, notes, hint, menu_subtitle(menu.model), footer,
                        menu.model.frameLine, menu.model.frameBad, menu_tabs(menu.model), menu.model.page,
                        menu.model.scroll);
    uint32_t index = 0;
    hang_watch_stage("menu panel: xrAcquireSwapchainImage");
    // A timed-out wait leaves the image acquired, not waited for: not released, waited on again at the next draw.
    if (acquire_wait(menu.chain, menu.pending, kImageWaitNs, 1, index, "menu panel: xrWaitSwapchainImage") != XR_SUCCESS) {
        hang_watch_stage("menu panel: done");
        return;
    }
    bool ok = index < menu.images.size() && menu.upload;
    hang_watch_stage("menu panel: the upload");
    ok = ok && menu.upload->upload(menu.images[index], pixels);
    hang_watch_stage("menu panel: xrReleaseSwapchainImage");
    next.ReleaseSwapchainImage(menu.chain, nullptr);
    hang_watch_stage("menu panel: done");
    if (ok) {
        menu.uploaded = true;
        menu.dirty = false;
    }
}

}  // namespace

// This frame's layers with the performance overlay and the menu panel on top while they are shown;
// `info` itself otherwise.
const XrFrameEndInfo* menu_frame(XrSession session, const XrFrameEndInfo* info, XrFrameEndInfo& storage,
                                 std::vector<const XrCompositionLayerBaseHeader*>& layers) {
    // The performance overlay also while measuring without QVFR (baseline=1), to compare the two; the settings
    // menu only with a method of the layer's (its settings would change nothing in mode=off).
    const bool method = experiment.views4 || experiment.replayCompose || game->shows_overlay();
    notice_qvfr_off_poll();  // a game's "Sim-QVFR is off" (games/qvfr_off.h), from whichever thread reported it
    notice_glow_study_poll();  // the glow study's step (a test build's [experiment] lmu_glow_trail_cycle)
    notice_framegen_sweep_poll();  // frame generation's sweep step (a test build's [experiment] framegen_sweep)
    notice_game_poll();  // a game's own short notice (games/game_notice.h)
    notice_game_test_poll();  // a game's test label (ACC's render-thread A/B, [experiment] acc_rt_ab)
    notice_car_light_flow_poll();  // Game Lighting Enhancement off for the optical flow, once at launch
    if (live.ini.empty() || (!method && !experiment.measure && !notice_pending()))
        return info;
    // For the launcher's Center PPD: once, when ACE has rendered.
    static bool ppdReported = false;
    if (method && !ppdReported && endFrames % 90 == 0) {
        if (const double ppd = native_center_ppd(); ppd > 0) {
            wchar_t text[32];
            swprintf_s(text, L"%.2f", ppd);
            runtime_info(L"native_center_ppd", text);
            logf("settings menu: %.2f px per degree at the centre at 100%% density", ppd);
            ppdReported = true;
        }
    }
    const int64_t now = qpc_now();
    if (method) {
        {
            FramePartTimer part(FramePart::keyboard);
            menu_keyboard(now);
        }
        {
            FramePartTimer part(FramePart::controllers);
            menu_controllers(session, now);
        }
        FramePartTimer part(FramePart::optimizer);
        optimize_tick(now);
    }
    if (menu.visible && now >= menu.hideAt) {
        menu.visible = false;
        log_line("settings menu: hidden");
    }
    bool showMenu = menu.visible && menu_resources(session);
    // A new language (the ini worker's follow_language, e.g. chosen in the launcher while the menu is open): redrawn in it.
    static uint32_t languageDrawn = lang::generation();
    if (const uint32_t g = lang::generation(); g != languageDrawn) {
        languageDrawn = g;
        menu.dirty = true;
    }
    if (showMenu && menu.dirty)
        menu_render();
    showMenu = showMenu && menu.uploaded;
    const XrCompositionLayerBaseHeader *card, *clock;
    {
        FramePartTimer part(FramePart::overlay);
        card = osd_frame(session, now);
        clock = clock_frame(session);
    }
    if (!showMenu && !card && !clock)
        return info;
    layers.assign(info->layers, info->layers + info->layerCount);
    if (clock)
        layers.push_back(clock);
    if (card)
        layers.push_back(card);
    if (showMenu)  // the menu over the card
        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&menu.layer));
    storage = *info;
    storage.layerCount = static_cast<uint32_t>(layers.size());
    storage.layers = layers.data();
    return &storage;
}

void menu_shutdown() {
    menu.upload.reset();
    if (menu.chain)
        next.DestroySwapchain(menu.chain);
    if (menu.view)
        next.DestroySpace(menu.view);
    menu.chain = XR_NULL_HANDLE;
    menu.view = XR_NULL_HANDLE;
    menu.images.clear();
    menu.pending = {};
    menu.visible = menu.uploaded = menu.failed = false;
    menu.dirty = true;
}

AbPixels ab_pixels(const MenuValues& values) {
    SettingsMenu m;
    m.launch = menu_launch_sizes();
    m.values = values;
    m.focusMode = menu.model.focusMode;  // (ACE's Four views: the core's cap, for the density it was given)
    const MenuStats s = menu_stats(m);
    AbPixels p;
    p.stockPixels = s.nativePixels;  // Stock: both eyes at the native size
    p.qvfrPixels = s.renderedPixels;
    p.stockPpd = m.launch.nativePpd;
    p.focusPpd = s.centerPpd;
    p.peripheryPpd = s.peripheryPpd;
    return p;
}

}  // namespace simqvfr::layer
