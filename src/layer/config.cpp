// sim-qvfr.ini at the start of a session: the experiment, the live keys, the crop, views4's sizes, runtime.ini.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>

#include "dev_build.h"
#include "engine/dlss_math.h"
#include "probe/cpu_isolation.h"
#include "engine/d3d12_multiview_specks.h"
#include "engine/dlss_settings.h"
#include "engine/d3d12_vectors.h"
#include "engine/flow_cars.h"
#include "engine/periphery_mip.h"
#include "engine/shader_dump.h"
#include "games/game.h"
#include "games/qvfr_off.h"
#include "games/multi_view.h"
#include "ini_put.h"
#include "ini_known_keys.h"
#include "input/hotkeys.h"
#include "log.h"
#include "module_path.h"
#include "quad/focus_offset.h"
#include "quad/focus_room.h"
#include "quad/focus_shape.h"
#include "quad/fov_crop.h"
#include "quad/focus_layer_pick.h"
#include "quad/focus_quad_distance.h"
#include "quad/gaze_deadzone.h"
#include "quad/helmet.h"
#include "quad/qvfr_settings.h"
#include "quad/settings_menu.h"
#include "layer/layer.h"
#include "layer/frame_threads.h"

namespace simqvfr::layer {

namespace {

// [crop] (QVFR): the sides of each eye's FOV ACE does not render (fov_crop.h), each on its own.
FovCrop read_crop(const wchar_t* ini) {
    if (!ini_flag(ini, kCropEnabled))
        return {};
    return fov_crop(ini_int(ini, kCropTop), ini_int(ini, kCropBottom), ini_int(ini, kCropOuter), ini_int(ini, kCropInner));
}

}  // namespace

// What the game has beyond QVFR (games/game.h GameFeatures); anything else stays off whatever the ini says.
games::GameFeatures game_features() {
    const games::GameInfo* g = games::current_game();
    games::GameFeatures f = g ? g->features : games::GameFeatures{};
    f.liveResolution = g && game->qvfr_live_resolution();  // the adapter knows it for this run
    // A fixed render size alone doesn't tell us whether the projection can change at runtime.
    if (f.fovCrop && !f.liveResolution && !f.peripheryNextStart && !nativeQuad.active && game->qvfr_compose_d3d11())
        f.peripheryNextStart = game->qvfr_periphery_next_start();
    return f;
}

const char* stock_refusal() {
    if (experiment.crop().on())
        return "the FOV crop is on: Stock is the whole view (turn the crop off)";
    const Views4Layout& l = experiment.views4Layout;
    if (experiment.replayCompose && (experiment.eyeScale < 0.995 || l.cropWidth < 0.999 || l.cropHeight < 0.999))
        return "ACE launched below the native eye (periphery under 100% or a crop): Stock needs periphery 100% and no "
               "crop at launch, QVFR then lowers the periphery live";
    return nullptr;
}

// Whether the optical flow takes the cars' motion this run (engine/flow_cars.h): decided once, from the ini at launch
// (the tracking is installed then or not at all), so a later change waits for the next launch as the game's side does.
bool flow_takes_cars_this_run(const wchar_t* ini) {
    static const bool taken = simqvfr::dlss_flow_takes_cars(ini);
    return taken;
}

LiveSettings read_live(const wchar_t* ini) {
    LiveSettings l;
    const games::GameFeatures features = game_features();
    if (features.fovCrop)
        l.crop = read_crop(ini);
    l.helmet = read_helmet_settings(ini);
    l.helmet.on = l.helmet.on && features.helmet;
    if (features.objectDetail)
        l.objectDetail = ini_int(ini, kObjectDetail);
    if (features.sharpening)
        l.sharpen = ini_int(ini, kSharpenPercent);
    if (features.peripheryTextureMatch)
        l.textureMatch = ini_int(ini, kPeripheryTextureMatch);
    if (features.peripheryTextureDetail)
        l.peripheryDetail =
            periphery_detail_levels(ini_flag(ini, kPeripheryDetailLower), ini_int(ini, kPeripheryDetailMips));
    if (features.sharpening)  // every game whose compositor runs (as sharpening)
        l.color = read_color_grade(ini);
    if (features.carLighting) {  // night car lighting (the game reads it each frame: quad/car_lighting.h)
        l.carLight = read_car_lighting(ini);
        if (flow_takes_cars_this_run(ini))  // off for the run, the saved switch kept (engine/flow_cars.h)
            l.carLight.on = false;
    }
    l.outputDensityMax = ini_int(ini, kOutputDensityMax);
    l.mvFlagsWidth = GetPrivateProfileIntW(L"experiment", L"ace_multiview_flags_width", 1, ini) != 0;
    l.mvOitComposite = GetPrivateProfileIntW(L"experiment", L"ace_multiview_oit_composite", 1, ini) != 0;
    l.mvFlagsEyesGame = GetPrivateProfileIntW(L"experiment", L"ace_multiview_flags_eyes_game", 1, ini) != 0;
    l.mvLiveSlice1 = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_slice1", 1, ini) != 0;
    l.mvLiveCensus = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_census", 0, ini) != 0;
    l.mvLiveComputePass = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_compute_pass", 1, ini) != 0;
    l.mvLiveHoldsOff = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_holds_off", 0, ini) != 0;
    l.mvResolveCensus = GetPrivateProfileIntW(L"experiment", L"ace_multiview_resolve_census", 0, ini) != 0;
    l.mvMsaaTrace = GetPrivateProfileIntW(L"experiment", L"ace_multiview_msaa_trace", 0, ini) != 0;
    l.mvMsaaVectorsLog = GetPrivateProfileIntW(L"experiment", L"ace_msaa_vectors_log", 0, ini) != 0;
    l.mvObjectMotionLog = GetPrivateProfileIntW(L"experiment", L"ace_object_motion_log", 0, ini) != 0;
    l.mvObjectMotion = std::clamp<int>(GetPrivateProfileIntW(L"experiment", L"ace_object_motion", 0, ini), 0, 2);
    l.mvObjectMotionOwn = GetPrivateProfileIntW(L"experiment", L"ace_object_motion_own", 0, ini) != 0;
    l.mvMsaaDepthFillOwn = GetPrivateProfileIntW(L"experiment", L"ace_msaa_depth_fill_own_list", 0, ini) != 0;
    l.fgMsaaVectors = GetPrivateProfileIntW(L"experiment", L"framegen_msaa_vectors", 0, ini) != 0;
    l.fgMsaaVectorsCockpitCm =
        std::clamp<UINT>(GetPrivateProfileIntW(L"experiment", L"framegen_msaa_vectors_cockpit_cm", 150, ini), 0, 1000);
    l.fgMsaaVectorsLimitPpm = std::clamp<UINT>(
        GetPrivateProfileIntW(L"experiment", L"framegen_msaa_vectors_limit_ppm", 1000, ini), 1, 1000000);
    l.fgMsaaVectorsCutCm =
        std::clamp<UINT>(GetPrivateProfileIntW(L"experiment", L"framegen_msaa_vectors_cut_cm", 300, ini), 1, 100000);
    l.fgMsaaVectorsCutDeg =
        std::clamp<UINT>(GetPrivateProfileIntW(L"experiment", L"framegen_msaa_vectors_cut_deg", 20, ini), 1, 180);
    l.mvLiveSlice1Msaa = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_slice1_msaa", 1, ini) != 0;
    l.mvFocusTexturesMsaa = GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_textures_msaa", 1, ini) != 0;
    l.mvShadowDump = GetPrivateProfileIntW(L"experiment", L"ace_multiview_shadow_dump", 0, ini) != 0;
    {  // (ASCII texts: the pipeline names and hashes)
        const auto text = [&](const wchar_t* key) {
            wchar_t w[1024] = {};
            GetPrivateProfileStringW(L"experiment", key, L"", w, 1024, ini);
            std::string a;
            for (const wchar_t* c = w; *c; ++c) a += *c < 128 ? static_cast<char>(*c) : '?';
            return a;
        };
        l.mvLeaveOut = text(L"ace_multiview_leave_out");
        l.mvLeaveOutFill = text(L"ace_multiview_leave_out_fill");
    }
    l.mvLeaveOutDump = GetPrivateProfileIntW(L"experiment", L"ace_multiview_leave_out_dump", 0, ini) != 0;
    l.mvLiveMaskFix = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_mask_fix", 1, ini) != 0;
    l.mvLiveReadFix = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_read_fix", 1, ini) != 0;
    l.mvLiveMirrorFix = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_mirror_fix", 0, ini) != 0;
    // (the MSAA live specks' keys, read with the live keys and handed to the core here: no settings fields; each
    // change logged by the core: "d3d12 multiview: live specks: ...")
    // (on by default for ACE, as patch ahead: shown by ACE start 13; a key the player set wins)
    {
        const games::GameInfo* specksGame = game ? game->info() : nullptr;
        const bool aceDefault = live_patch_ahead_default(specksGame ? specksGame->id : nullptr);
        const int veil =
            static_cast<int>(GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_veil_fix", -1, ini));
        const int clear =
            static_cast<int>(GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_resolve_clear", -1, ini));
        const char* const from = aceDefault ? "ACE's default" : "the default for other games";
        mv12::set_live_specks(veil >= 0 ? veil != 0 : aceDefault, clear >= 0 ? clear : (aceDefault ? 1 : 0),
                              GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_specks_log", 0, ini) != 0,
                              veil >= 0 ? "set in the ini" : from, clear >= 0 ? "set in the ini" : from);
    }
    l.mvFocusHoldSize = GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_hold_size", 1, ini) != 0;
    // (on by default for ACE only: another mod that asked for live eyes keeps its patches in place, as before)
    const games::GameInfo* playing = game ? game->info() : nullptr;  // (null: not a supported game)
    l.mvLivePatchAhead =
        GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_patch_ahead",
                              live_patch_ahead_default(playing ? playing->id : nullptr) ? 1 : 0, ini) != 0;
    l.mvSkyEyeLog = GetPrivateProfileIntW(L"experiment", L"ace_multiview_sky_eye_log", 0, ini) != 0;
    l.mvSkyEyeFix = GetPrivateProfileIntW(L"experiment", L"ace_multiview_sky_eye_fix", 0, ini) != 0;
    // (on by default for ACE, as patch ahead: ACE starts 13 and 14 matched both eyes' sky with it; a key the player
    // set wins; the game is chosen before load_experiment reads this, so the default is in force at launch too)
    {
        const int own = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"ace_multiview_sky_own_map", -1, ini));
        const bool aceDefault = live_patch_ahead_default(playing ? playing->id : nullptr);
        l.mvSkyOwnMap = own >= 0 ? own != 0 : aceDefault;
        mv12::set_volume_game(playing && playing->id && std::strcmp(playing->id, "ace") == 0);
        mv12::set_sky_own_map_source(own >= 0     ? "set in the ini"
                                     : aceDefault ? "ACE's default"
                                                  : "the default for other games");
    }
    l.mvLiveTileFix = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_tile_fix", 1, ini) != 0;
    l.mvLiveTileWipe = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_tile_wipe", 0, ini) != 0;
    l.mvLiveBlock = GetPrivateProfileIntW(L"experiment", L"ace_multiview_live_block", 16, ini);
    l.mvGhostProbe = GetPrivateProfileIntW(L"experiment", L"ace_multiview_ghost_probe", 0, ini) != 0;
    l.mvGhostBisect = GetPrivateProfileIntW(L"experiment", L"ace_multiview_ghost_bisect", 0, ini) != 0;
    l.mvFlagsWholeClear = GetPrivateProfileIntW(L"experiment", L"ace_multiview_flags_whole_clear", 0, ini) != 0;
    l.mvFlagsTwoVp = GetPrivateProfileIntW(L"experiment", L"ace_multiview_flags_two_viewports", 0, ini) != 0;
    l.mvFocusGroup = GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_group", 1, ini) != 0;
    l.mvFocusUpscale = GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_upscale", 1, ini) != 0;
    l.mvFocusJitter = GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_jitter", 1, ini) != 0;
    l.mvFocusMip = GetPrivateProfileIntW(L"experiment", L"ace_multiview_focus_mip", 1, ini) != 0;
    if (features.eyeOff)
        l.eyeOff = eye_off_from_ini(ini_int(ini, kEyeOff));
    if (features.showcase)
        l.stock = ini_flag(ini, kStock);
    const int isolateExperiment = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"cpu_isolate", 0, ini)), 0, 100000);
    l.cpuIsolate = isolateExperiment ? isolateExperiment : ini_flag(ini, kCpuIsolateMain) ? 1 : 0;
    l.turbo = ini_flag(ini, kTurbo);
    l.fgOn = ini_flag(ini, kFramegenOn);
    l.fgAutomatic = ini_flag(ini, kFramegenAutomatic);
    l.fgAutoBelow = ini_int(ini, kFramegenAutoBelow);
    l.fgAutoHeadroom = ini_int(ini, kFramegenAutoHeadroom);
    l.fgReactiveThreshold = framegen_reactive_threshold_ini(ini);
    l.fgReactiveBits = framegen_reactive_bits_ini(ini);
    l.fgDebugReactive = framegen_debug_reactive_ini(ini);
    l.fgGlassMode = framegen_glass_mode_ini(ini);
    l.fgGlassThreshold = framegen_glass_threshold_ini(ini);
    l.fgHeadRemoval = framegen_head_removal_ini(ini);
    l.fgSoftBlend = framegen_soft_blend_ini(ini);
    l.fgDisocclusionBg = framegen_disocclusion_bg_ini(ini);
    l.fgMode = framegen_mode_ini(ini);
    l.fgPacedThin = GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_thin", 1, ini) != 0;
    l.fgPacedReactive = GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_reactive", 1, ini) != 0;
    l.fgPacedFromBefore = GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_from_before", 1, ini) != 0;
    l.fgPacedDark = GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_dark", 0, ini) != 0;
    l.fgPacedFrameTrace = (int)GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_frame_trace", 0, ini);
    l.fgPacedDump = (uint64_t)std::max(0, (int)GetPrivateProfileIntW(L"experiment", L"framegen_paced_dump", 0, ini));
    l.fgPacedDumpCount =
        std::clamp<uint32_t>(GetPrivateProfileIntW(L"experiment", L"framegen_paced_dump_count", 1, ini), 1, 4);
    l.focusFraction = ini_int(ini, kFocusPercent) / 100.0;
    // Missing (or 0): focus_percent's, as views4_sizes takes 0.
    const int heightPercent = ini_raw(ini, kFocusHeightPercent, 0);
    l.focusFractionY = heightPercent ? kFocusHeightPercent.clamp(heightPercent) / 100.0 : 0.0;
    l.feather = ini_int(ini, kFeatherPercent) / 100.0;
    l.cornerRadius = ini_int(ini, kCornerRadiusPercent) / 100.0;
    l.shape = read_focus_shape(ini);
    if (l.shape.custom)
        l.cornerRadius = 0;
    l.border = ini_flag(ini, kDebugBorder);
    // Linear values; teal is #00A0A0 in sRGB. Green (LiveSettings' own) for anything else.
    const float magentaColor[4] = {1, 0, 1, 1}, tealColor[4] = {0, 0.352f, 0.352f, 1};
    const BorderColor borderColor = read_border_color(ini);
    if (borderColor == BorderColor::Magenta)
        std::memcpy(l.borderColor, magentaColor, sizeof(magentaColor));
    else if (borderColor == BorderColor::Teal)
        std::memcpy(l.borderColor, tealColor, sizeof(tealColor));
    l.gaze = ini_flag(ini, kGaze);
    l.offset = read_focus_offset(ini);
    l.gazeDeadzone = read_gaze_deadzone(ini) / 10.0;
    l.focusQuadDistance = read_focus_quad_distance(ini);
    {
        const UINT alpha = GetPrivateProfileIntW(L"experiment", L"focus_layer_alpha", 99, ini);
        l.focusLayerAlpha = alpha <= 8 ? static_cast<int>(alpha) : -1;
    }
    l.focusMask = ini_flag(ini, kFocusMask);
    l.focusMaskMargin = ini_int(ini, kFocusMaskMargin);
    if (features.focusCorridor) {
        l.focusCorridor = ini_flag(ini, kFocusCorridor);
        l.focusCorridorWidth = ini_int(ini, kFocusCorridorWidth);
        l.focusCorridorHeight = ini_int(ini, kFocusCorridorHeight);
        l.focusCorridorSpread = ini_int(ini, kFocusCorridorSpread);
        l.focusCorridorBlend = ini_int(ini, kFocusCorridorBlend);
        l.focusCorridorShow = ini_flag(ini, kFocusCorridorShow);
    }
    return l;
}

// The keys that apply only at the next launch, as one string (live_reload says when they change).
// views4 resizes its views live (views4_live), up to their launch size.
std::wstring restart_keys(const wchar_t* ini, bool views4) {
    std::wstring out;
    for (const wchar_t* key : {L"mode", L"eye_scale", L"periphery_scale", L"focus_density"}) {
        if (views4 && _wcsicmp(key, L"mode") != 0)
            continue;
        wchar_t value[64] = {};
        GetPrivateProfileStringW(L"experiment", key, L"", value, 64, ini);
        out += std::wstring(key) + L"=" + value + L" ";
    }
    return out;
}

namespace {
std::atomic<int> sweepDensity{0};  // the scripted size sweep's focus density (quad/size_sweep.h); 0: none
}  // namespace

void size_sweep_density(int percent) { sweepDensity.store(percent); }

namespace {
std::atomic<int> densitySent{0};
}
void live_density_sent(int percent) {
    densitySent.store(percent, std::memory_order_relaxed);
}
int live_density_sent() {
    return densitySent.load(std::memory_order_relaxed);
}

Views4Sizes views4_sizes(const wchar_t* ini, double focusFraction, double focusFractionY) {
    const double eyeScale = ini_int(ini, kEyeScale) / 100.0;
    const int peripheryPercent = ini_raw(ini, kPeripheryScale, 0);
    const int swept = sweepDensity.load();
    const int focusDensityPercent = swept ? swept : ini_raw(ini, kFocusDensity, 0);
    Views4Sizes s;
    s.fromEyeScale = !peripheryPercent && !focusDensityPercent;
    s.outer = peripheryPercent ? kPeripheryScale.clamp(peripheryPercent) / 100.0 : eyeScale;
    // The focus views' linear size against the native eye: density times the box's share of the FOV,
    // per axis. Unset, the density is eye_scale / focus_percent (equal quarters for a square box).
    s.density = focusDensityPercent ? kFocusDensity.clamp(focusDensityPercent) / 100.0 : eyeScale / focusFraction;
    // Unset, exactly eye_scale on the width (not density x fraction, whose rounding would leave equal quarters).
    s.focus = focusDensityPercent ? s.density * focusFraction : eyeScale;
    s.focusHeight = focusFractionY > 0 ? s.density * focusFractionY : s.focus;
    return s;
}

// What the launcher shows before the next launch (SIM_QVFR_RUNTIME_INFO, set by the launcher): the
// headset's recommended per-eye size and whether eye tracking delivered samples. An ini file.
void runtime_info(const wchar_t* key, const std::wstring& value) {
    static const std::wstring path = [] {
        wchar_t buffer[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_RUNTIME_INFO", buffer, MAX_PATH);
        return n > 0 && n < MAX_PATH ? std::wstring(buffer) : std::wstring();
    }();
    if (!path.empty())
        ini_put(path.c_str(), L"runtime", key, value.c_str());
}

// The folder this DLL is in.
std::wstring layer_directory() { return module_folder(reinterpret_cast<const void*>(&layer_directory)); }

std::wstring experiment_ini() {
    // A launcher passes its per-launch settings in SIM_QVFR_INI; otherwise the ini next to the DLL.
    std::wstring ini = (std::filesystem::path(layer_directory()) / L"sim-qvfr.ini").wstring();
    wchar_t env[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_INI", env, MAX_PATH);
    if (n > 0 && n < MAX_PATH && std::filesystem::path(env).is_absolute())
        ini = env;
    return ini;
}

bool native_quad_wanted(std::string* why) {
    const std::wstring ini = experiment_ini();
    // Auto (1, the default): wherever the runtime composes quad views; 0: never.
    if (GetPrivateProfileIntW(L"experiment", L"native_quad_views", 1, ini.c_str()) == 0) {
        if (why)
            *why = "off ([experiment] native_quad_views=0)";
        return false;
    }
    if (why)
        *why = "auto";
    return true;
}

void load_experiment() {
    const std::wstring ini = experiment_ini();
    // [experiment] qvfr_off_test (games/qvfr_off.h, development builds): before the game's start asks it.
    games::qvfr_off_test_load(ini.c_str());
    game->configure(ini.c_str());  // the adapter's own launch keys, before any of its flags is read below
    wchar_t mode[32] = {};
    GetPrivateProfileStringW(L"experiment", L"mode", L"off", mode, 32, ini.c_str());
    // [experiment] baseline=1: mode=off whatever `mode` says (the launcher writes its own mode at every launch),
    // with the measurement reports on: ACE's own two views, for comparing what the four views cost.
    const bool baseline = GetPrivateProfileIntW(L"experiment", L"baseline", 0, ini.c_str()) != 0;
    if (baseline) {
        logf("experiment: baseline=1: running as mode=off (ini mode=%ls), measuring", mode);
        wcscpy_s(mode, L"off");
    }
    // Two-Loop (mode=quad, the two_loops experiment) is gone. An ini still set to it runs QVFR (the launcher writes
    // views4 at its next save).
    if (parse_render_mode(mode) == IniRenderMode::Deprecated) {
        logf("experiment: mode=%ls is Two-Loop, which is removed: running as QVFR (views4)", mode);
        wcscpy_s(mode, L"views4");
    }
    // A game known by its identity alone (no QVFR yet, games/adapter.h): log only, whatever the ini says.
    // mode=off, the session and swapchain logging on (probes), and nothing that changes what it renders.
    // A game whose QVFR runs on its own path below the layer (the SCS games' D3D11 corner) is that too, as far as the
    // layer's views4 goes: mode=off here, its QVFR the adapter's.
    const bool logOnly = !game->has_qvfr();
    const bool ownPath = logOnly && !baseline && game->own_qvfr(ini.c_str());
    if (ownPath)
        logf("experiment: %ls runs QVFR on its own path (the layer's views4 off: mode=off underneath, ini mode=%ls)",
             game->info()->name, mode);
    else if (logOnly)
        logf("experiment: %ls has no QVFR yet: log only, running as mode=off (ini mode=%ls)", game->info()->name, mode);
    if (logOnly)
        wcscpy_s(mode, L"off");
    // A game whose adapter makes QVFR at the D3D11 level (RF2, adapter.h adapter_qvfr): mode=off whatever the ini says
    // (views4 would resize the eyes the adapter draws into), the performance overlay and the reports on.
    const bool adapterQvfr = !logOnly && game->adapter_qvfr();
    if (adapterQvfr) {
        logf("experiment: %ls has QVFR at the D3D11 level (its adapter): the layer runs as mode=off (ini mode=%ls)",
             game->info()->name, mode);
        wcscpy_s(mode, L"off");
    }
    // ACE's QVFR: the API path (state.h apiPath), whatever else the ini asks for. It runs as mode=off underneath (ACE
    // renders its own two eyes; nothing of views4's), with the replay keys defaulting on below. Any other game takes the
    // same path when its adapter or mod offers focus images (a community D3D12 mod's SqvfrFocusImages table).
    {
        const bool ace = std::strcmp(game->info()->id, "ace") == 0;
        const bool qvfr = !baseline && !logOnly && parse_render_mode(mode) == IniRenderMode::Qvfr;
        experiment.apiPath = focus_images_path(game->info()->id, qvfr, [] { return game->focus_images() != nullptr; });
        // Whether the game's own path may run on this build (ACE's fingerprints, games/ace/fingerprint.h, through its
        // focus images: built in or its mod), the first ones here: before ACE is given its eyes' sizes and before its
        // single-pass stereo is written. One that fails: mode=off (the game as without Sim-QVFR).
        FocusImages* const images = experiment.apiPath ? game->focus_images() : nullptr;
        if (images) {
            std::string why;
            if (!images->allowed(ini.c_str(), why)) {
                if (ace) {
                    logf("experiment: ACE's QVFR off for this launch (fingerprint %s): running as mode=off (ini mode=%ls)",
                         why.c_str(), mode);
                    experiment.aceFingerprintOff = true;
                    // ACE 0.10's Single pass stereo off: a setting to turn on, not a build to wait for (stereo_flag.cpp's
                    // refusal names it so)
                    const bool setting = why.find("Single pass stereo video setting is off") != std::string::npos;
                    games::qvfr_off(setting ? games::QvfrOffReason::GameSetting : games::QvfrOffReason::GameBuild,
                                    ("ACE fingerprint " + why).c_str());  // the notice
                } else {
                    logf("experiment: %ls's QVFR off for this launch (its mod: %s): running as mode=off (ini mode=%ls)",
                         game->info()->name, why.c_str(), mode);
                    games::qvfr_off(games::QvfrOffReason::GameBuild, ("focus images refused: " + why).c_str());
                }
                experiment.apiPath = false;
                wcscpy_s(mode, L"off");
            }
        }
        experiment.ownQvfr = ownPath || experiment.apiPath;
        experiment.cpuSettings = !baseline && (!logOnly || ownPath);  // a baseline measures the game as it runs without us
        if (experiment.apiPath) {
            if (ace)
                log_line("experiment: ACE's QVFR: the API path (its own two eyes, the focus views replayed at the D3D12 level)");
            else
                logf("experiment: %ls's QVFR: the focus-image path (its own two eyes, the focus views drawn by its mod at "
                     "the D3D12 level)", game->info()->name);
            wcscpy_s(mode, L"off");
        }
    }
    experiment.focusOnly = _wcsicmp(mode, L"focus_only") == 0;
    experiment.views4 = parse_render_mode(mode) == IniRenderMode::Qvfr;
    experiment.qvfrOffAtStart = false;  // (each instance's start decides again)
    wcscpy_s(experiment.mode, mode);
    experiment.views4ShowCopies = GetPrivateProfileIntW(L"experiment", L"views4_show_copies", 0, ini.c_str()) != 0;
    experiment.views4Compose = experiment.views4 && !experiment.views4ShowCopies &&
                               GetPrivateProfileIntW(L"experiment", L"views4_compose", 0, ini.c_str()) != 0;
    if (experiment.views4Compose && !game->qvfr_composable()) {
        experiment.views4ComposeD3D11 = game->qvfr_compose_d3d11();
        if (experiment.views4ComposeD3D11)
            logf("experiment: %ls is composed by the D3D11 compositor",
                 game->info()->name);
        else
            logf("experiment: %ls can't be composed yet: views4_compose=0, the headset shows views 0-1", game->info()->name);
        experiment.views4Compose = false;
    }
    // copy_at_release: the game's released image copied before the runtime gets it back (V4D3D11). Unset: on for
    // Varjo's runtime only, chosen at xrCreateSession (copy_at_release_for_runtime); 1 or 0: forced on or off.
    {
        const UINT copyIni = GetPrivateProfileIntW(L"experiment", L"copy_at_release", 99, ini.c_str());
        experiment.copyAtReleaseAuto = copyIni == 99;
        experiment.copyAtRelease = copyIni == 1;
        if (experiment.views4ComposeD3D11 && !game->qvfr_separate_views() && !experiment.copyAtReleaseAuto)
            logf("experiment: copy_at_release=%d (set in the ini): %s", experiment.copyAtRelease ? 1 : 0,
                 experiment.copyAtRelease ? "the game's image copied as it releases it, composed from the copy"
                                          : "the game's image read at xrEndFrame, after its release (black on Varjo)");
    }
    // focus_layer=1: the focus views as a layer of their own over the periphery, nothing composed at native size
    // (experiment.focusLayer); 2: as two quad layers, one per eye. A D3D11 game composed by the layer: separate views
    // (LMU) or eye columns (ACC: the periphery is its eye view's region of the game's whole image); or ACE's API path
    // (D3D12: replay_compose, checked again below once the path is known).
    // Off by default (the launcher's Game tab, Composer: Focus as its own layer, [quad] focus_layer_on=1, per game,
    // turns it on; 0 composed as before): it had trouble on runtimes other than Pimax's. [experiment] focus_layer=2 (a
    // test) the quads instead. Games that compose in-game themselves (ATS/ETS2, rFactor 2) or another way: not applicable, said once.
    // 2.0.2's key, [quad] focus_layer, is no longer read: its launcher wrote focus_layer=1 into every ini, so the new key
    // turns it off once for everyone (said in the log when the old key is still 1).
    const bool aceFocusLayer = std::strcmp(game->info()->id, "ace") == 0;
    const UINT quadKey = GetPrivateProfileIntW(L"quad", L"focus_layer_on", 0, ini.c_str());
    const UINT testKey = GetPrivateProfileIntW(L"experiment", L"focus_layer", 99, ini.c_str());
    const bool composedHere =
        aceFocusLayer || (experiment.views4ComposeD3D11 && (game->qvfr_separate_views() || game->qvfr_eye_columns()));
    // When turned on (the Composer card): ACE and ACC only, for now: LMU, X-Plane and Assetto Corsa keep the composed
    // picture until their own release (colour correction with focus_layer, frame generation with it); [experiment]
    // focus_layer=1 turns it on there for a test (quad/focus_layer_pick.h, held by ac_release_test).
    const FocusLayerPick pick = focus_layer_pick(quadKey, testKey,
                                                 GetPrivateProfileIntW(L"quad", L"focus_layer", 0, ini.c_str()),
                                                 game->info()->id, composedHere);
    experiment.focusLayer = pick.mode;
    if (pick.oldKeyIgnored)
        log_line("experiment: focus_layer off: [quad] focus_layer=1 (from 2.0.2) is no longer read; off by default now "
                 "(trouble on runtimes other than Pimax's). The Game tab's Composer card turns it on "
                 "per game ([quad] focus_layer_on=1)");
    if (pick.why == FocusLayerPick::Why::NotThisRelease)
        logf("experiment: focus_layer off for %ls in this release (on for ACE and ACC; [experiment] focus_layer=1 "
             "turns it on)",
             game->info()->name);
    if (pick.why == FocusLayerPick::Why::NotApplicable) {
        logf("experiment: focus_layer not applicable: %ls's picture isn't composed by the layer (separate views or eye "
             "columns on D3D11, or ACE's API path)",
             game->info()->name);
    } else if (experiment.focusLayer) {
        logf("experiment: focus_layer=%d: the periphery submitted as the game rendered it, the focus views over it as %s "
             "(feather in alpha); composed as before with the helmet on",
             experiment.focusLayer,
             experiment.focusLayer == 2 ? "a quad layer per eye, 100 m out" : "a second projection layer");
        experiment.focusLayerEdge =
            static_cast<float>(std::min(20u, GetPrivateProfileIntW(L"experiment", L"focus_layer_edge", 3, ini.c_str()))) /
            100.0f;
        experiment.focusLayerWmr = GetPrivateProfileIntW(L"experiment", L"focus_layer_wmr", 0, ini.c_str()) != 0;
        const UINT alphaIni = GetPrivateProfileIntW(L"experiment", L"focus_layer_alpha", 99, ini.c_str());
        experiment.focusLayerAlphaAuto = alphaIni == 99;  // unset: by the runtime at xrCreateSession
        experiment.focusLayerAlpha = static_cast<int>(experiment.focusLayerAlphaAuto ? 8u : std::min(8u, alphaIni));
        const int alphaMode = experiment.focusLayerAlpha.load();
        static const char* const kAlphaModes[9] = {"unpremultiplied (the layer's flag set)",
                                                   "premultiplied in linear light",
                                                   "premultiplied in sRGB-encoded values",
                                                  "DIAGNOSTIC: the box our copy of the periphery, opaque",
                                                  "DIAGNOSTIC: the focus layer invisible (alpha 0)",
                                                  "DIAGNOSTIC: the box our periphery copy at alpha 0.5, premultiplied linear",
                                                  "DIAGNOSTIC: the box our periphery copy at alpha 0.5, premultiplied sRGB-encoded",
                                                  "the focus alone, feather in alpha, premultiplied sRGB-encoded (no periphery copy)",
                                                  "the focus alone, feather in alpha, premultiplied in linear light (no periphery copy)"};
        logf("experiment: focus_layer_edge=%.0f%%: the focus layer's outer edge fades out over the periphery's colour; "
             "focus_layer_alpha=%d%s: alpha %s %s%s",
             experiment.focusLayerEdge * 100, alphaMode,
             experiment.focusLayerAlphaAuto ? " (unset: chosen by the runtime once the session starts)" : "",
             kAlphaModes[alphaMode],
             simqvfr::kDevBuild ? "(Ctrl+Alt+A cycles it)" : "",
             experiment.focusLayerEdge > 0 ? "" : "; edge 0: a hard opaque edge");
    }
    // [experiment] wmr_fixed_output (quad/fixed_output.h): unset auto (on for Windows Mixed Reality only, decided at
    // xrCreateSession), 0 off, 1 on for any runtime (a test).
    {
        const UINT fixedIni = GetPrivateProfileIntW(L"experiment", L"wmr_fixed_output", 99, ini.c_str());
        experiment.wmrFixedOutputSetting = fixedIni == 99 ? kFixedOutputAuto : (fixedIni ? 1 : 0);
        if (fixedIni != 99)
            logf(
                "experiment: wmr_fixed_output=%d: the output at exactly the runtime's recommended eye size from the "
                "first frame %s",
                experiment.wmrFixedOutputSetting,
                experiment.wmrFixedOutputSetting ? "forced on, on any runtime"
                                                 : "forced off, also on Windows Mixed Reality");
    }
    // native_quad_views (auto by default): the runtime composes the four views if it offers quad views
    // (layer/native_quad.cpp). The instance already asked for the extension (native_quad_wanted); here only whether this
    // game can use it (one without the feature: silently not). A quad view session takes the focus views as views 2-3,
    // which focus_layer's own layers then give way to (views4_submit).
    experiment.nativeQuadViews = native_quad_wanted(nullptr) && game->info()->features.nativeQuadViews &&
                                 experiment.views4ComposeD3D11 && game->qvfr_separate_views();
    // A game with separate views (LMU) keeps its mask on the eyes; its adapter leaves it out of the focus views.
    experiment.views4NoMask =
        experiment.views4 &&
        GetPrivateProfileIntW(L"experiment", L"views4_mask",
                              experiment.composing() && !game->qvfr_separate_views() ? 0 : 1, ini.c_str()) == 0;
    experiment.views4TestVisibleMask =
        experiment.views4 && GetPrivateProfileIntW(L"experiment", L"views4_test_visible_mask", 0, ini.c_str()) != 0;
    experiment.views4TestHiddenMask = experiment.views4 ? std::clamp(static_cast<int>(GetPrivateProfileIntW(
                                                              L"experiment", L"views4_test_hidden_mask", 0, ini.c_str())),
                                                          0, 2)
                                                        : 0;
    experiment.views4TestMaskCut = std::clamp(
        static_cast<int>(GetPrivateProfileIntW(L"experiment", L"views4_test_mask_cut", 30, ini.c_str())), 5, 45);
    experiment.views4EyeCamera =
        GetPrivateProfileIntW(L"experiment", L"views4_focus_eye_camera", 0, ini.c_str()) != 0;
    experiment.passCensus = GetPrivateProfileIntW(L"experiment", L"pass_census", 0, ini.c_str()) != 0;
    // The API path's steps: on by default there (each key still overrides), off otherwise.
    const UINT api = experiment.apiPath ? 1u : 0u;
    experiment.replayProbe =
        static_cast<int>(std::min(3u, GetPrivateProfileIntW(L"experiment", L"replay_probe", api * 3, ini.c_str())));
    experiment.replayFocusPercent = std::clamp(GetPrivateProfileIntW(L"experiment", L"replay_focus_percent", 20, ini.c_str()), 5u, 60u);
    experiment.replayFocusScalePercent =
        std::clamp(GetPrivateProfileIntW(L"experiment", L"replay_focus_scale_percent", 200, ini.c_str()), 50u, 1000u);
    {  // the replay's own switches (replay_targets, _tiles, _fog, ...) are read by ACE's mod (games/ace/focus_images.cpp)
        experiment.replayPost = GetPrivateProfileIntW(L"experiment", L"replay_post", api, ini.c_str()) != 0;
        experiment.replayCompose = experiment.replayPost && !experiment.views4 &&
                                   GetPrivateProfileIntW(L"experiment", L"replay_compose", api, ini.c_str()) != 0;
        if (experiment.focusLayer && std::strcmp(game->info()->id, "ace") == 0 && !experiment.replayCompose) {
            log_line("experiment: focus_layer ignored: ACE's API path isn't composing (replay_compose off or views4)");
            experiment.focusLayer = 0;
        }
        experiment.focusLayerTrace = GetPrivateProfileIntW(L"experiment", L"focus_layer_trace", 0, ini.c_str()) != 0;
        experiment.focusLayerTurned = GetPrivateProfileIntW(L"experiment", L"focus_layer_turned", 0, ini.c_str()) != 0;
        // On by default (0 turns it off): Willie's T4 run on a Pimax, ACE's odd 833-row periphery submitted
        // at 832 rows took away the step and wobble at the focus layer's edge.
        experiment.focusLayerEvenRows =
            GetPrivateProfileIntW(L"experiment", L"focus_layer_even_rows", 1, ini.c_str()) != 0;
        if (experiment.focusLayer && experiment.focusLayerTurned)
            log_line("experiment: focus_layer_turned=1: the focus layer as ACC's, a pose turned to the box's centre and a "
                     "symmetric FOV, the focus image resampled into it");
        experiment.focusLayerUpscale = static_cast<int>(
            std::min(400u, GetPrivateProfileIntW(L"experiment", L"focus_layer_periphery_upscale", 0, ini.c_str())));
        if (experiment.focusLayer && experiment.focusLayerUpscale)
            logf("experiment: focus_layer_periphery_upscale=%d: ACE's periphery enlarged %.2fx by our own pass before the "
                 "runtime gets it", experiment.focusLayerUpscale, experiment.focusLayerUpscale / 100.0);
        experiment.replayDlss = GetPrivateProfileIntW(L"experiment", L"replay_dlss", api, ini.c_str());
        experiment.replayEyeCapture = GetPrivateProfileIntW(L"experiment", L"replay_eye_capture", 0, ini.c_str()) != 0;
        experiment.reportImages = GetPrivateProfileIntW(L"experiment", L"report_images", 0, ini.c_str()) != 0;
        {  // the API path's DLSS presets, by letter (F the cheaper older model, K, M ...); empty: ACE's own
            // [dlss] eye_preset (K or F) and focus_preset (empty: ACE's own), the headset menu's two items
            const DlssSettings player = read_dlss_settings(ini.c_str());
            // The periphery (ACE's own eyes): the menu's preset (K or F), from ACE's first DLSS feature. K smeared the
            // right eye only on a feature remade mid-session, which a live change no longer
            // does (focus_ngx.h set_presets).
            experiment.replayDlssEyePreset = player.eyePreset;
            experiment.replayDlssFocusPreset = player.focusPreset;
            experiment.replayDlssFocusScale = player.focusScale;  // the focus views' mode: DLAA 100, 67, 58, 50
            if (experiment.replayDlss && (experiment.replayDlssEyePreset || experiment.replayDlssFocusPreset))
                logf("experiment: API path DLSS presets: the eyes (periphery) %d, the focus views %d (0: ACE's own)",
                     experiment.replayDlssEyePreset, experiment.replayDlssFocusPreset);
        }
    }
    experiment.gpuFrameTiming = GetPrivateProfileIntW(L"experiment", L"gpu_frame_timing", 0, ini.c_str()) != 0;
    experiment.cpuProfile = GetPrivateProfileIntW(L"experiment", L"cpu_profile", 0, ini.c_str()) != 0;
    experiment.cpuProfileSeconds =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"cpu_profile_seconds", 20, ini.c_str())), 1, 300);
    experiment.cpuProfileThreads =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"cpu_profile_threads", 4, ini.c_str())), 1, 16);
    experiment.cpuProfileFrame = GetPrivateProfileIntW(L"experiment", L"cpu_profile_frame", 0, ini.c_str());
    experiment.cpuProfileSlowMs =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"cpu_profile_slow_ms", 0, ini.c_str())), 0, 1000);
    experiment.measure =
        GetPrivateProfileIntW(L"experiment", L"measure", 0, ini.c_str()) != 0 || experiment.cpuProfile || baseline ||
        adapterQvfr || experiment.apiPath;  // (the overlay's GPU and thread figures, as views4 has them)
    experiment.passCensusFrame = std::max(1u, GetPrivateProfileIntW(L"experiment", L"pass_census_frame", 1500, ini.c_str()));
    experiment.views4FocusCull = GetPrivateProfileIntW(L"experiment", L"views4_focus_cull", 0, ini.c_str()) != 0;
    experiment.views4FocusCullMargin =
        std::clamp(GetPrivateProfileIntW(L"experiment", L"views4_focus_cull_margin_percent", 25, ini.c_str()), 0u, 200u) /
        100.0;
    experiment.uavBarriers = GetPrivateProfileIntW(L"experiment", L"pass_census_uav_barriers", 0, ini.c_str()) != 0;
    experiment.views4DlssLive = GetPrivateProfileIntW(L"experiment", L"views4_dlss_live", 1, ini.c_str()) != 0;
    {
        const bool saved = game_features().carLighting && read_car_lighting(ini.c_str()).on;
        experiment.carLightFlowOff = saved && flow_takes_cars_this_run(ini.c_str());
        experiment.carLightAtLaunch = saved && !experiment.carLightFlowOff;
        if (experiment.carLightFlowOff)
            log_line("game lighting enhancement: off for this run, NVIDIA's optical flow takes the cars' motion for DLSS "
                     "([quad] car_light kept as saved)");
    }
    experiment.textureSharpeningAtLaunch = simqvfr::read_dlss_settings(ini.c_str()).textureSharpening != 0;
    {
        wchar_t watch[512] = {};
        GetPrivateProfileStringW(L"experiment", L"pass_census_watch", L"", watch, 512, ini.c_str());
        std::snprintf(experiment.passCensusWatch, sizeof(experiment.passCensusWatch), "%ls", watch);
    }
    experiment.dred = GetPrivateProfileIntW(L"experiment", L"dred", 0, ini.c_str()) != 0;  // diagnosis only: costs GPU time
    experiment.d3d12Debug = GetPrivateProfileIntW(L"experiment", L"d3d12_debug", 0, ini.c_str()) != 0;
    experiment.gpuValidation = GetPrivateProfileIntW(L"experiment", L"d3d12_debug", 0, ini.c_str()) >= 2;
    experiment.pixCaptureFrame = GetPrivateProfileIntW(L"experiment", L"pix_capture_frame", 0, ini.c_str());
    experiment.pixCaptureHotkey = GetPrivateProfileIntW(L"experiment", L"pix_capture_hotkey", 0, ini.c_str()) != 0;
    // A diagnostic hotkey: development builds only (dev_build.h).
    experiment.logCppExceptions =
        simqvfr::kDevBuild && GetPrivateProfileIntW(L"experiment", L"log_cpp_exceptions", 0, ini.c_str()) != 0;
    experiment.replayCensusFrame = GetPrivateProfileIntW(L"experiment", L"replay_census_frame", 0, ini.c_str());
    experiment.replayCensusHotkey =
        simqvfr::kDevBuild && GetPrivateProfileIntW(L"experiment", L"replay_census_hotkey", 0, ini.c_str()) != 0;
    experiment.d3d11CaptureFrame = GetPrivateProfileIntW(L"experiment", L"d3d11_capture_frame", 0, ini.c_str());
    // d3d11_capture_hotkey=1: tracked from the start with a frame never reached; the frame capture hotkey arms the next.
    experiment.d3d11CaptureHotkey = GetPrivateProfileIntW(L"experiment", L"d3d11_capture_hotkey", 0, ini.c_str()) == 1;
    if (experiment.d3d11CaptureHotkey && experiment.d3d11CaptureFrame == 0)
        experiment.d3d11CaptureFrame = 0xFFFFFFFFu;
    const LiveSettings settings = read_live(ini.c_str());
    experiment.focusFraction = settings.focusFraction;
    experiment.focusFractionY = settings.focusFractionY;
    experiment.feather = settings.feather;
    experiment.cornerRadius = settings.cornerRadius;
    experiment.focusShape.store(focus_shape_words(settings.shape));
    // the focus mask at launch (live from then on: live_apply); a game that starts later keeps it until then
    game->qvfr_set_focus_mask(settings.focusMask, focus_area_from(focus_shape_words(settings.shape), settings.cornerRadius),
                              settings.focusMaskMargin);
    {  // (the D3D12 four views' corner mask, [experiment] multiview_focus_mask: the same shape and margin)
        const FocusArea a = focus_area_from(focus_shape_words(settings.shape), settings.cornerRadius);
        mv12::set_focus_corners(settings.focusMask, a.radius, a.points, a.point, settings.focusMaskMargin);
    }
    game->qvfr_set_focus_corridor(settings.focusCorridor && !settings.gaze,  // road focus, likewise (fixed foveation)
                                  settings.focusCorridorWidth, settings.focusCorridorHeight,
                                  settings.focusCorridorSpread, settings.focusCorridorBlend, settings.focusCorridorShow);
    experiment.border = settings.border;
    experiment.borderAtLaunch = settings.border;
    std::memcpy(experiment.borderColor, settings.borderColor, sizeof(experiment.borderColor));
    game->qvfr_set_look(settings.feather, settings.cornerRadius, settings.border, settings.borderColor);
    experiment.gaze = settings.gaze;
    experiment.gazeThread = GetPrivateProfileIntW(L"quad", L"gaze_thread", 1, ini.c_str()) != 0;
    experiment.gazeTrace = GetPrivateProfileIntW(L"experiment", L"gaze_trace", 0, ini.c_str()) != 0;
    experiment.gazeFreezeMs =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"quad", L"gaze_freeze_ms", 150, ini.c_str())), 0, 5000);
    {
        wchar_t text[32] = {};
        GetPrivateProfileStringW(L"quad", L"gaze_freeze_tol_deg", L"0.03", text, 32, ini.c_str());
        experiment.gazeFreezeTolDeg = std::clamp(_wtof(text), 0.0, 2.0);
    }
    {
        wchar_t text[32] = {};
        GetPrivateProfileStringW(L"quad", L"gaze_freeze_follow_deg", L"10", text, 32, ini.c_str());
        experiment.gazeFreezeFollowDeg = std::clamp(_wtof(text), 0.0, 180.0);
    }
    {
        wchar_t text[32] = {};
        GetPrivateProfileStringW(L"quad", L"gaze_deadzone_max_deg", L"5", text, 32, ini.c_str());
        experiment.gazeDeadzoneMaxDeg = std::clamp(_wtof(text), 0.0, 20.0);
    }
    experiment.gazeJumpDeg =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"quad", L"gaze_jump_deg", 15, ini.c_str())), 0, 180);
    experiment.gazeConfirmMs =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"quad", L"gaze_confirm_ms", 100, ini.c_str())), 0, 2000);
    experiment.gazeRecentreMs =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"quad", L"gaze_recentre_ms", 300, ini.c_str())), 0, 5000);
    logf("experiment: gaze filter: a gaze within %.2f deg for %d ms is frozen%s, its spot in the cockpit held, the "
         "reading followed with the head past %.1f deg of head turn; the dead-zone widens with the tracker's scatter up to "
         "%.1f deg; a "
         "step over %.0f deg from the accepted gaze is followed once it holds %d ms with live samples, or moves on as "
         "an eye movement%s; a lost gaze glides back over %d ms",
         experiment.gazeFreezeTolDeg.load(), experiment.gazeFreezeMs.load(), experiment.gazeFreezeMs ? "" : " (off)",
         experiment.gazeFreezeFollowDeg.load(), experiment.gazeDeadzoneMaxDeg.load(), experiment.gazeJumpDeg.load(), experiment.gazeConfirmMs.load(),
         experiment.gazeJumpDeg > 0 ? "" : " (off)", experiment.gazeRecentreMs.load());
    if (experiment.gazeTrace)
        log_line("experiment: gaze trace on ([experiment] gaze_trace=1): every gaze lookup and pick to "
                 "logs/gaze-trace-*.csv, events and summaries here; nothing on screen changes");
    experiment.views4Converge = GetPrivateProfileIntW(L"experiment", L"views4_converge", 1, ini.c_str()) != 0;
    {
        wchar_t text[32] = {};
        GetPrivateProfileStringW(L"quad", L"converge_m", L"0", text, 32, ini.c_str());
        experiment.convergeM = std::clamp(_wtof(text), 0.0, 1000.0);
    }
    if (experiment.views4 || experiment.replayCompose || game->wants_gaze())
        logf("experiment: the focus boxes converge %s%s", experiment.views4Converge ? "at the game's fixation distance" : "",
             experiment.convergeM > 0
                 ? (std::string(experiment.views4Converge ? ", else at " : "at ") + std::to_string(experiment.convergeM) +
                    " m ([quad] converge_m)").c_str()
                 : (experiment.views4Converge ? " where the game gives one, else parallel" : "nowhere: parallel (views4_converge=0)"));
    experiment.gazePollHz =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"quad", L"gaze_poll_hz", 250, ini.c_str())), 30, 1000);
    experiment.fixedOffsetY = settings.offset.fixed;
    experiment.gazeOffsetY = settings.offset.gaze;
    experiment.fixedOffsetX = settings.offset.fixedX;
    experiment.gazeOffsetX = settings.offset.gazeX;
    experiment.gazeDeadzone = settings.gazeDeadzone;
    experiment.focusQuadDistance = settings.focusQuadDistance;
    experiment.sharpen = settings.sharpen;
    experiment.textureMatch = settings.textureMatch;
    mv12::set_periphery_mip(settings.peripheryDetail);  // (stored for the multi-view service; live from here on)
    mv12::set_rain_switches(settings.mvFlagsWidth, settings.mvOitComposite);
    mv12::set_flags_eyes_game(settings.mvFlagsEyesGame);
    mv12::set_live_slice1(settings.mvLiveSlice1);
    mv12::set_live_census(settings.mvLiveCensus);
    mv12::set_live_compute_pass(settings.mvLiveComputePass);
    mv12::set_live_holds_off(settings.mvLiveHoldsOff);
    mv12::set_resolve_census(settings.mvResolveCensus);
    mv12::set_msaa_trace(settings.mvMsaaTrace);
    mv12::set_msaa_vectors_log(settings.mvMsaaVectorsLog);
    mv12::set_object_motion_log(settings.mvObjectMotionLog);
    mv12::set_object_motion_mode(settings.mvObjectMotion, settings.mvObjectMotionOwn);
    mv12::set_msaa_depth_fill_own_list(settings.mvMsaaDepthFillOwn);
    mv12::set_msaa_vectors(settings.fgMsaaVectors, settings.fgMsaaVectorsCockpitCm, settings.fgMsaaVectorsLimitPpm,
                           settings.fgMsaaVectorsCutCm, settings.fgMsaaVectorsCutDeg);
    mv12::set_live_slice1_msaa(settings.mvLiveSlice1Msaa);
    mv12::set_focus_textures_msaa(settings.mvFocusTexturesMsaa);
    mv12::set_shadow_dump(settings.mvShadowDump);
    mv12::set_leave_out(settings.mvLeaveOut.c_str(), settings.mvLeaveOutDump, settings.mvLeaveOutFill.c_str());
    mv12::set_live_mask_fix(settings.mvLiveMaskFix);
    mv12::set_live_read_fix(settings.mvLiveReadFix);
    mv12::set_live_mirror_fix(settings.mvLiveMirrorFix);
    mv12::set_focus_hold_size(settings.mvFocusHoldSize);
    mv12::set_live_patch_ahead(settings.mvLivePatchAhead);
    mv12::set_sky_eye_log(settings.mvSkyEyeLog);  // (at launch only: the shaders are read as they are made)
    mv12::set_sky_eye_fix(settings.mvSkyEyeFix);
    mv12::set_sky_own_map(settings.mvSkyOwnMap);
    mv12::set_live_tile_fix(settings.mvLiveTileFix);
    mv12::set_live_tile_wipe(settings.mvLiveTileWipe);
    mv12::set_live_block(settings.mvLiveBlock);
    mv12::set_flags_fixes(settings.mvFlagsWholeClear, settings.mvFlagsTwoVp);
    mv12::set_focus_group(settings.mvFocusGroup);
    mv12::set_focus_quality_keys(settings.mvFocusUpscale, settings.mvFocusJitter, settings.mvFocusMip);
    mv12::set_ghost_probe(settings.mvGhostProbe);
    mv12::set_ghost_bisect(settings.mvGhostBisect);
    experiment.colorGrade = color_grade_bits(settings.color);
    set_car_lighting(settings.carLight);
    experiment.outputDensityMax = settings.outputDensityMax;
    set_eye_off(settings.eyeOff);
    // Applied on the render thread at its next xrEndFrame; nothing in a baseline or a log-only run.
    experiment.cpuIsolate = experiment.cpuSettings ? settings.cpuIsolate : 0;
    cpu_isolation_mode(experiment.cpuIsolate);
    if (settings.cpuIsolate > 1)
        logf("experiment: cpu_isolate=%d (probe/cpu_isolation.h): an A/B of %d frames a side", settings.cpuIsolate,
             settings.cpuIsolate);
    else if (!experiment.cpuSettings)
        log_line("cpu: the game's CPU scheduling left as it is (a baseline or log-only run)");
    experiment.turbo = settings.turbo;  // armed per frame (layer/session.cpp): logged there when it arms
    // [experiment] framegen=1 (layer/framegen.h): 2x frame generation, phase 1 (pacing). Armed per frame (logged there).
    experiment.framegen = GetPrivateProfileIntW(L"experiment", L"framegen", 0, ini.c_str()) != 0;
    frame_threads_set(GetPrivateProfileIntW(L"experiment", L"frame_threads_log", 0, ini.c_str()) != 0);
    {
        wchar_t fb[32] = {};
        GetPrivateProfileStringW(L"experiment", L"vectors_flow_backend", L"auto", fb, 32, ini.c_str());
        const auto backend = simqvfr::d3d12_vectors::parse_flow_backend(fb);
        simqvfr::d3d12_vectors::configure_flow_backend(backend);
        if (experiment.framegen || backend != simqvfr::d3d12_vectors::FlowBackend::Auto)
            logf("experiment: vectors_flow_backend=%s (D3D12 hybrid optical flow)",
                 simqvfr::d3d12_vectors::flow_backend_name(backend));
    }
    if (experiment.framegen)
        framegen_configure(ini.c_str());
    // focus_layer: frame generation warps the composed output image, which focus_layer doesn't make (its own layers
    // then): composed as before while frame generation is asked for, in every game.
    if (experiment.framegen && experiment.focusLayer) {
        log_line("experiment: focus_layer off for this launch: frame generation warps the composed image");
        experiment.focusLayer = 0;
    }
    if (experiment.framegen)
        logf("experiment: framegen asked for (2x: the game at half the refresh, the slots between filled by the layer%s)",
             experiment.cpuSettings ? "" : "; stays off: a baseline or log-only run");
    logf("experiment: turbo %s ([cpu] turbo)",
         !settings.turbo              ? "off"
         : experiment.cpuSettings     ? "asked for"
                                      : "asked for, stays off (a baseline or log-only run)");
    if (settings.eyeOff != kEyeOffNone)
        logf("experiment: %s ([quad] eye_off: that eye shows black)", eye_off_name(settings.eyeOff));
    live.ini = ini;
    follow_language(ini.c_str());  // before anything shows text (the notice card, the menu)
    live.restartKeys = restart_keys(ini.c_str(), experiment.views4);
    live.menuPlacement = read_menu_placement(ini.c_str());
    hotkeys_changed(read_hotkeys(ini.c_str()));
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(ini.c_str(), GetFileExInfoStandard, &attributes))
        live.written = attributes.ftLastWriteTime;
    experiment.captureEverySeconds = GetPrivateProfileIntW(L"quad", L"capture_every_s", 0, ini.c_str());
    // Diagnostics that write pictures by themselves, time the GPU or change the picture to measure it run only in a
    // Detailed logs launch (the launcher's Diagnostics pane: SIM_QVFR_LOG_LEVEL=debug), whatever the ini says. Captures
    // the player asks for with a hotkey stay.
    if (!log_debug()) {
        const bool any = experiment.captureEverySeconds || experiment.replayEyeCapture || experiment.reportImages ||
                         experiment.pixCaptureFrame || (experiment.d3d11CaptureFrame && !experiment.d3d11CaptureHotkey);
        experiment.captureEverySeconds = 0;
        experiment.replayEyeCapture = false;  // the replay's own diagnostics: ACE's mod applies the same gate
        experiment.reportImages = false;
        experiment.pixCaptureFrame = 0;
        if (!experiment.d3d11CaptureHotkey)
            experiment.d3d11CaptureFrame = 0;
        if (any)
            log_line("experiment: diagnostics set in the ini (automatic captures, GPU step timing, A/B probes) are off: they "
                     "run only in a Detailed logs launch (the launcher's Diagnostics pane)");
    }
    experiment.probes = logOnly || adapterQvfr || GetPrivateProfileIntW(L"experiment", L"probes", 0, ini.c_str()) != 0;
    // (the core's own copy: the multi-view service's pipeline hooks dump through it, before the game makes them)
    shader_dump_start(ini.c_str(), "the core (the multi-view path's pipelines)");
    experiment.hangWatchSeconds = GetPrivateProfileIntW(L"experiment", L"hang_watch_s", game->hang_watch_s(), ini.c_str());
    // At most 100 (the shared table's range). Only the modes that render through it scale what ACE is offered: with
    // mode=off (baseline=1 too) ACE gets the runtime's own size, the resolution the user set before launch (the launcher
    // writes eye_scale for QVFR's fallback, so a baseline run got 30% of it).
    const int eyePercent = ini_int(ini.c_str(), kEyeScale);
    const bool scaledMode = experiment.views4 || experiment.focusOnly;
    experiment.eyeScale = scaledMode ? eyePercent / 100.0 : 1.0;
    // baseline_eye_scale=N (measurement only, baseline=1): the game's own two views at N% of the runtime's eye size,
    // for a baseline the native size can't run (ACE at a Pimax's native size runs out of VRAM).
    const UINT baselinePercent = GetPrivateProfileIntW(L"experiment", L"baseline_eye_scale", 0, ini.c_str());
    if (baseline && baselinePercent) {
        experiment.eyeScale = std::clamp(baselinePercent, 10u, 200u) / 100.0;
        logf("experiment: baseline_eye_scale=%u: the game's own two views at %.0f%% of the runtime's eye size",
             baselinePercent, experiment.eyeScale * 100);
    } else if (!scaledMode && eyePercent != 100)
        logf("experiment: mode=off: the game gets the runtime's own eye size (eye_scale=%d applies to the other modes)",
             eyePercent);
    // views4: periphery and focus resolution each on their own. This sizes ACE's target, the most
    // either can be live.
    const Views4Sizes sizes = views4_sizes(ini.c_str(), experiment.focusFraction, experiment.focusFractionY);
    const FovCrop launchCrop = experiment.views4 || experiment.replayCompose ? settings.crop : FovCrop{};
    // The API path (replay_compose): ACE's own two eyes are the periphery, at [quad] periphery_scale of the native eye
    // (set at launch: ACE sizes its targets once); the focus views take focus_percent and focus_density.
    if (experiment.replayCompose) {
        experiment.eyeScale = sizes.outer;
        live_density_sent(static_cast<int>(std::lround(sizes.density * 100)));
        logf("experiment: API path: ACE's two eyes at the periphery's %.0f%% of the native eye; focus views %.0f%% x %.0f%% "
             "of the native eye (box %.0f%%, density from focus_density)",
             sizes.outer * 100, sizes.focus * 100, sizes.focus * 100, experiment.focusFraction.load() * 100);
    }
    experiment.set_crop(launchCrop);
    experiment.set_crop_shown(launchCrop, false);
    // A game whose crop waits for its next start (GameFeatures fovCrop with peripheryNextStart: Assetto Corsa): [mod_ac]
    // ac_crop_live_probe=1 in a development build releases the hold (live_ini.cpp crop_held), so a run's crop check says
    // whether the game follows a crop changed while it runs. Not for players: a release ignores it.
    if (game_features().fovCrop && game_features().peripheryNextStart &&
        GetPrivateProfileIntW(L"mod_ac", L"ac_crop_live_probe", 0, ini.c_str()) != 0) {
        experiment.cropLiveProbe = kDevBuild;
        log_line(kDevBuild ? "experiment: ac_crop_live_probe=1: the FOV crop live, not held at the launch's (a probe: the "
                             "mod's crop check says whether the game follows it)"
                           : "experiment: ac_crop_live_probe=1 ignored: only a development build honours it");
    }
    helmetSettings =experiment.composing() ? settings.helmet : HelmetSettings{};  // before any session (either compositor)
    experiment.views4Layout = views4_layout(sizes.outer, sizes.focus, sizes.focusHeight, launchCrop.kept_width(),
                                            launchCrop.kept_height());
    experiment.eyeShapeW = experiment.eyeShapeH = 1;
    if (experiment.replayCompose && experiment.apiPath && std::strcmp(game->info()->id, "ace") == 0 &&
        GetPrivateProfileIntW(L"experiment", L"ace_multiview", 1, ini.c_str()) != 0 &&
        GetPrivateProfileIntW(L"experiment", L"ace_focus_room", 1, ini.c_str()) != 0) {
        const double eyeW = experiment.eyeScale * launchCrop.kept_width(),
                     eyeH = experiment.eyeScale * launchCrop.kept_height();
        const EyeShape shape =
            eye_shape_for_focus(eyeW, eyeH, experiment.views4Layout.focus, experiment.views4Layout.focusHeight);
        experiment.eyeShapeW = shape.w;
        experiment.eyeShapeH = shape.h;
        logf(
            "experiment: focus room (ace_focus_room=1): the eyes %.3f x %.3f of the native eye, the focus views %.3f x "
            "%.3f: %s (width x %.3f, height x %.3f, the same number of pixels)%s",
            eyeW, eyeH, experiment.views4Layout.focus, experiment.views4Layout.focusHeight,
            shape.h == 1 ? "they fit as they are" : "the eyes' shape changed to hold them", shape.w, shape.h,
            shape.fits ? "" : "; still too large at this density: a little lower than asked");
    }
    // A game's copies gate (GameAdapter::qvfr_copies_layout): views 2-3 at the outer views' size, so each can be compared
    // with its eye pixel for pixel (the game gives them the eyes' cameras).
    if (experiment.views4 && game->qvfr_copies_layout(ini.c_str())) {
        const Views4Layout& o = experiment.views4Layout;
        experiment.views4Layout =
            views4_layout(sizes.outer, o.outer_width(), o.outer_height(), launchCrop.kept_width(), launchCrop.kept_height());
        logf("experiment: %ls's copies gate: views 2-3 at the outer views' size (%.0f%% x %.0f%% of the native eye)",
             game->info()->name, o.outer_width() * 100, o.outer_height() * 100);
    }
    // A game whose views are separate images (LMU) draws its menus into the whole of each: views4_menu_scale makes the
    // views at least that share of the native eye (100: menus as sharp as without QVFR), the scene rendering inside them
    // at the periphery and focus sizes (live resolution, from the first frame). Default 0 (the views' own size): in LMU
    // native-size targets cost ~3 ms of GPU per frame even with the scene in a corner of them.
    if (experiment.views4 && game->qvfr_separate_views()) {
        const UINT menuPercent = std::min(GetPrivateProfileIntW(L"experiment", L"views4_menu_scale", 0, ini.c_str()), 100u);
        experiment.views4Layout.layerFloor = menuPercent / 100.0;
        logf("experiment: views4_menu_scale=%u: the views are made at least %u%% of the native eye for the game's menus%s",
             menuPercent, menuPercent, menuPercent ? "; the scene renders inside them at the views' sizes" : " (off)");
        // Room for each focus view beside its eye: multi-view rendering (NVIDIA's on an RTX 20 series or newer,
        // instancing on any other GPU: games/multi_view.h).
        std::string why;
        const bool multiView = games::multi_view_on(games::current_game(), ini.c_str(), &why);
        if (multiView)
            logf("multi_view: on, %s: each eye's pass draws its focus view too", why.c_str());
        experiment.views4Layout.secondViewRoom = multiView;
        // lmu_mvr_beside (default 1): the images the outer views' shape, the focus views at their own width and height
        // beside them (Views4Layout::beside_scale); 0: twice each way.
        experiment.views4Layout.secondViewBeside =
            experiment.views4Layout.secondViewRoom &&
            GetPrivateProfileIntW(L"experiment", L"lmu_mvr_beside", 1, ini.c_str()) != 0;
        if (experiment.views4Layout.secondViewRoom)
            logf("multi_view: the views' images %s, room for a focus view beside its eye",
                 experiment.views4Layout.secondViewBeside ? "the outer views' shape" : "twice as large each way");
    }
    // Eye columns (ACC): each instanced pair its own width, unless acc_shared_width=1 (every view the periphery's width,
    // the focus views' horizontal density following it: the layout before ).
    experiment.views4Layout.sharedColumnWidth =
        GetPrivateProfileIntW(L"experiment", L"acc_shared_width", 0, ini.c_str()) != 0;
    if (experiment.views4 && experiment.views4Layout.sharedColumnWidth && game->qvfr_eye_columns())
        logf("experiment: acc_shared_width=1: every view the periphery's width (the focus views' horizontal density "
             "follows the periphery)");
    // For the launcher: what live sizes can reach (percent of the native eye).
    runtime_info(L"launch_mode", mode);
    runtime_info(L"launch_outer", std::to_wstring(std::lround((experiment.views4 ? sizes.outer : experiment.eyeScale) * 100)));
    runtime_info(L"launch_focus_width", std::to_wstring(std::lround(sizes.focus * 100)));
    runtime_info(L"launch_focus_height", std::to_wstring(std::lround(sizes.focusHeight * 100)));
    runtime_info(L"launch_periphery_live", L"1");  // (0 once ACE's Four views run: frame.cpp)
    {
        const FovCrop& c = launchCrop;
        const auto percent = [](double share) { return std::to_wstring(std::lround(share * 100)); };
        runtime_info(L"launch_crop",
                     percent(c.top) + L"," + percent(c.bottom) + L"," + percent(c.outer) + L"," + percent(c.inner));
    }
    logf("experiment: mode=%ls focus_percent=%.0f eye_scale=%d feather_percent=%.0f corner_radius_percent=%.0f "
         "debug_border=%d gaze=%d fixed_offset_y=%d gaze_offset_y=%d fixed_offset_x=%d gaze_offset_x=%d (from %ls)",
         mode, experiment.focusFraction * 100, eyePercent, experiment.feather * 100,
         experiment.cornerRadius * 100,
         experiment.border ? 1 : 0, experiment.gaze ? 1 : 0, settings.offset.fixed, settings.offset.gaze,
         settings.offset.fixedX, settings.offset.gazeX, ini.c_str());
    logf("experiment: focus shape %ls", focus_shape_text(settings.shape).c_str());
    // Every [experiment] key the ini holds that no code reads: a misspelt or renamed key a launch file wrote (acccpu3's
    // gate_first for acc_api_gate_first ran its whole test with 8 gates instead of all of them).
    {
        std::wstring section(32768, L'\0');
        const DWORD n = GetPrivateProfileSectionW(L"experiment", section.data(), static_cast<DWORD>(section.size()), ini.c_str());
        int unknown = 0, keys = 0;
        for (const wchar_t* p = section.c_str(); p < section.c_str() + n && *p; p += wcslen(p) + 1) {
            const wchar_t* eq = wcschr(p, L'=');
            std::string key;
            for (const wchar_t* c = p; *c && c != eq; ++c)
                key += *c >= L'A' && *c <= L'Z' ? static_cast<char>(*c - L'A' + 'a') : *c < 128 ? static_cast<char>(*c) : '?';
            while (!key.empty() && key.back() == ' ')
                key.pop_back();
            if (key.empty() || key[0] == ';' || key[0] == '#')
                continue;
            ++keys;
            if (!ini_key_known(key.c_str())) {
                logf("experiment: unknown key %s ignored (no Sim-QVFR code reads it: misspelt or renamed?)", key.c_str());
                ++unknown;
            }
        }
        logf("experiment: %d [experiment] key(s) set, %d unknown (%d words known)", keys, unknown, ini_known_word_count());
    }
    if (game_features().peripheryTextureMatch)
        logf("experiment: periphery texture match %d%%%s", settings.textureMatch, settings.textureMatch ? "" : " (off)");
    if (game_features().peripheryTextureDetail)
        logf("experiment: lower periphery texture detail %s (%.2f mip levels; the D3D12 multi-view path only)",
             settings.peripheryDetail > 0 ? "on" : "off", settings.peripheryDetail);
    if (game_features().sharpening)
        logf("experiment: sharpening %d%%%s", settings.sharpen, settings.sharpen ? " (CAS on the focus views as they are composed)" : " (off)");
    if (game_features().sharpening)
        logf("experiment: colour correction %s%s", color_grade_log(settings.color).c_str(),
             settings.color.active() && !experiment.views4 ? " (core compositor off: applied by the game's mod if it composes its own focus box, as ATS/ETS2 do)" : "");
    if (experiment.composing())
        logf("experiment: output density up to %d%% of the native eye%s", settings.outputDensityMax,
             settings.outputDensityMax <= 100 ? " (composed at native size, [quad] output_density_max=100)"
                                              : " (the focus density's texels reach the runtime; its largest image caps it)");
    if (experiment.views4)
        logf("experiment: views4 periphery %.0f%% of native, focus density %.0f%% of native, focus box %.0f%% x %.0f%% "
             "(focus views %.0f%% x %.0f%% of the native eye)%s",
             sizes.outer * 100, sizes.density * 100, experiment.focusFraction * 100, experiment.focus_y() * 100,
             sizes.focus * 100, sizes.focusHeight * 100, sizes.fromEyeScale ? " (from eye_scale)" : "");
    if (launchCrop.on())
        logf("experiment: FOV crop top %.0f%%, bottom %.0f%%, outer %.0f%%, inner %.0f%%: outer views %.0f%% x %.0f%% of "
             "the eye (%.0f%% of their pixels)",
             launchCrop.top * 100, launchCrop.bottom * 100, launchCrop.outer * 100, launchCrop.inner * 100,
             launchCrop.kept_width() * 100, launchCrop.kept_height() * 100,
             launchCrop.kept_width() * launchCrop.kept_height() * 100);
}

}  // namespace simqvfr::layer
