// The layer's state: the structs behind its globals (the dispatch table, the experiment, gaze, the quad
// pipeline, the menu, the overlay, ...), the constants more than one file uses, and the globals' extern
// declarations. The globals themselves are in globals.cpp, in one file so they're built and torn down in
// the order they always were.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dxgi1_4.h>

#include "games/adapter.h"
#include "input/hotkeys.h"
#include "layer/cpu_capture_gate.h"
#include "probe/cpu_load.h"
#include "quad/car_lighting.h"
#include "quad/color_grade.h"
#include "quad/compositor.h"
#include "quad/live_tag.h"
#include "quad/d3d11_compositor.h"
#include "quad/fixed_output.h"
#include "quad/focus_offset.h"
#include "quad/regulator_settings.h"
#include "quad/focus_outline.h"
#include "quad/focus_shape.h"
#include "quad/fov_crop.h"
#include "quad/helmet.h"
#include "quad/look_to_show.h"
#include "quad/menu_panel.h"
#include "quad/osd.h"
#include "quad/qvfr_optimizer.h"
#include "quad/scene_window.h"
#include "quad/session_graphics.h"
#include "quad/settings_menu.h"
#include "xr.h"

namespace simqvfr::layer {

inline constexpr char kLayerName[] = "XR_APILAYER_SIM_qvfr";

inline constexpr uint64_t kDetailedFrames = 4;

inline constexpr uint64_t kSampleEveryFrames = 1800;

struct Dispatch {
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_xrEnumerateViewConfigurationViews EnumerateViewConfigurationViews = nullptr;
    PFN_xrCreateSession CreateSession = nullptr;
    PFN_xrDestroySession DestroySession = nullptr;
    PFN_xrBeginSession BeginSession = nullptr;
    PFN_xrEndSession EndSession = nullptr;
    PFN_xrWaitFrame WaitFrame = nullptr;
    PFN_xrBeginFrame BeginFrame = nullptr;
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrLocateViews LocateViews = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage WaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrStringToPath StringToPath = nullptr;
    PFN_xrCreateActionSet CreateActionSet = nullptr;
    PFN_xrDestroyActionSet DestroyActionSet = nullptr;
    PFN_xrCreateAction CreateAction = nullptr;
    PFN_xrSuggestInteractionProfileBindings SuggestInteractionProfileBindings = nullptr;
    PFN_xrAttachSessionActionSets AttachSessionActionSets = nullptr;
    PFN_xrSyncActions SyncActions = nullptr;
    PFN_xrPollEvent PollEvent = nullptr;
    PFN_xrCreateActionSpace CreateActionSpace = nullptr;
    PFN_xrLocateSpace LocateSpace = nullptr;
    PFN_xrCreateReferenceSpace CreateReferenceSpace = nullptr;
    PFN_xrDestroySpace DestroySpace = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrGetActionStateBoolean GetActionStateBoolean = nullptr;
    PFN_xrGetActionStateVector2f GetActionStateVector2f = nullptr;
    PFN_xrGetActionStatePose GetActionStatePose = nullptr;
    PFN_xrGetCurrentInteractionProfile GetCurrentInteractionProfile = nullptr;
    PFN_xrPathToString PathToString = nullptr;
    PFN_xrGetVisibilityMaskKHR GetVisibilityMaskKHR = nullptr;  // optional (XR_KHR_visibility_mask)
};

// Round 5 experiment, read from sim-qvfr.ini next to the DLL (ACE starts through Steam, so
// there is no per-launch environment): [experiment] mode=focus_only narrows every located view to a
// centred focus box. ACE builds its eye cameras and its submitted projection views from these FOVs.
struct Experiment {
    bool focusOnly = false;
    bool views4 = false;          // QVFR: 4 views in one game frame (the game's adapter, games/adapter.h)
    wchar_t mode[32] = L"off";    // [experiment] mode in effect (baseline=1: off), for the game's adapter
    // The layer may change the game's CPU scheduling ([cpu], probe/cpu_isolation.h): not in a baseline or a log-only run.
    bool cpuSettings = false;
    int cpuIsolate = 0;  // core isolation's mode in effect (LiveSettings::cpuIsolate)
    std::atomic<bool> turbo{false};  // [cpu] turbo asked for (layer/turbo.h; armed per frame by turbo_block), live
    // [experiment] framegen=1: 2x frame generation, phase 1 (layer/framegen.h; armed per frame by framegen_block).
    bool framegen = false;
    // VectorXR's layer is loaded (below this one, or above it): its frame generation, turbo's guard (xr_layer.cpp).
    bool vectorXrLoaded = false;
    bool views4ShowCopies = false;         // views4 debug: submit quarters 2-3 (the copies) instead of 0-1
    bool views4Compose = false;            // views4: blend the focus views into the outer views (native-size output)
    bool views4ComposeD3D11 = false;       // views4_compose for a D3D11 game (qvfr_compose_d3d11; V4D3D11 below)
    // [experiment] focus_layer=1 (a D3D11 game the layer composes: LMU's separate views, ACC's eye columns): nothing
    // composed at the output's size. The periphery
    // goes to the runtime as the game rendered it, the focus views as a second projection layer over it (their
    // feather in alpha), so the runtime samples the focus views at their own density (V4D3D11::focusChain).
    // 2: the focus views as two quad layers instead, one per eye (SteamVR misplaced and warped the projection layer).
    int focusLayer = 0;
    // [experiment] focus_layer_wmr=1: focus_layer kept on Windows Mixed Reality (a test). By default (0) it falls back to
    // the composed picture there for the session (focus_layer_for_runtime): WMR shows a projection view smaller than
    // its recommended size black, and focus_layer submits the game's periphery at its own, smaller size.
    bool focusLayerWmr = false;
    // [experiment] wmr_fixed_output (quad/fixed_output.h): unset auto, 0 off, 1 on. fixedOutput: what this session
    // runs, decided at xrCreateSession (auto: on for Windows Mixed Reality only; never with focus_layer): the output
    // chain at exactly the runtime's recommended eye size, every projection view the whole of it, the game's frames on
    // that chain from its first (ACE's API path).
    int wmrFixedOutputSetting = kFixedOutputAuto;
    bool fixedOutput = false;
    // Stereo submissions must retain the runtime's original per-eye FOV.
    bool fixedStereoFov = false;
    // focus_layer (not native quad views): the focus layer's outer edge, as a share of the box (the feather's units),
    // that fades out to nothing over the periphery's own colour ([experiment] focus_layer_edge, percent, default 3;
    // 0: a hard opaque edge, round 2's). Hides a hard line and the runtime's colour fringe at the layer's edge.
    float focusLayerEdge = 0.03f;
    // How the faded edge's alpha goes to the runtime ([experiment] focus_layer_alpha): 0 unpremultiplied (the layer's
    // UNPREMULTIPLIED flag; a runtime ignoring it shows a bright, hazy ring), 1 premultiplied in linear light (a runtime
    // blending sRGB-encoded values shows a pale ring), 2 premultiplied in sRGB-encoded values (exact for a runtime that
    // blends encoded values and ignores the flag). Live: Ctrl+Alt+A cycles it (views4_submit), a log line each time.
    // 7: for Pimax (blends sRGB-encoded values, ignores the unpremultiplied flag), 8: its linear twin, for SteamVR (blends
    // in linear light as OpenXR says). Unset in the ini: chosen by the runtime at xrCreateSession (focusLayerAlphaAuto;
    // focus_layer_alpha_for_runtime). (recon: focus-layer/alpha-per-runtime)
    std::atomic<int> focusLayerAlpha = 8;
    bool focusLayerAlphaAuto = true;
    bool focusLayerTrace = false;
    // [experiment] focus_layer_periphery_upscale, percent (0 off; 100 the same pass at 1x, 250 2.5x): ACE's periphery
    // enlarged by our own pass (Catmull-Rom) before the runtime gets it, with focus_layer on ACE's API path.
    int focusLayerUpscale = 0;
    // [experiment] focus_layer_turned=1: ACE's focus layer submitted as ACC's is, a pose turned to the box's centre with
    // a symmetric FOV around it, the off-axis focus image resampled into that frustum (FocusLayerPS's region path).
    bool focusLayerTurned = false;
    // [experiment] focus_layer_even_rows (default 1): the periphery layer's rect an even number of rows (an odd height
    // loses its bottom row and the down tangent moves up by that row): with ACE's odd 833 rows a Pimax showed a step and
    // a wobble at the focus layer's edge (Willie's T4 run), gone at 832.
    bool focusLayerEvenRows = true;  // [experiment] focus_layer_trace=1: the wobble trace at the 600th frame (views4_submit)
    // focus_layer_alpha as the ini last gave it (-1 unset; live_apply on the ini worker): a live change of the key (the
    // headset menu's Focus layer edge) applies, a Ctrl+Alt+A pick holds until the key itself changes.
    int focusLayerAlphaIni = -1;
    // [experiment] copy_at_release (D3D11 compositor with the game's whole target in its chain: ACC, X-Plane): the
    // game's image copied at its release, read from that copy at xrEndFrame (V4D3D11::Chain::held). Unset
    // (copyAtReleaseAuto): on for Varjo's runtime only (it shares a released image with its compositor; issue 61),
    // chosen at xrCreateSession; other runtimes skip the copy's cost. 1 / 0: forced on / off.
    bool copyAtRelease = false;
    bool copyAtReleaseAuto = true;
    // [experiment] native_quad_views=1: the runtime composes quad views if it can (NativeQuad below); a D3D11 game with
    // separate views (LMU) only for now. Read before the instance exists (native_quad_wanted).
    bool nativeQuadViews = false;
    // focus_layer=2: the quads' distance, metres ([experiment] focus_quad_distance, live; quad/focus_quad_distance.h).
    std::atomic<int> focusQuadDistance = 100;
    bool views4NoMask = false;             // views4: empty hidden-area mesh (default when composing)
    bool views4TestVisibleMask = false;    // views4 test: a full-view visible-area mesh, as VDXR gives (diagnostic)
    // views4 test: a hidden-area mesh of our own (diagnostic): 1 the FOV's corners and a triangle straight ahead; 2 the
    // fixed focus box's top corners cut views4TestMaskCut percent of its width in (a trapezoid's waste, measured).
    int views4TestHiddenMask = 0;
    int views4TestMaskCut = 30;
    bool views4EyeCamera = false;          // views4: focus views render the eyes' own cameras (diagnostic)
    bool passCensus = false;              // log a per-pipeline draw/dispatch census (probe/pass_census.h)
    int replayProbe = 0;                  // replay_probe=1/2: re-emission cost; 3: focus depth replay (games/ace/replay_probe.h)
    UINT replayFocusPercent = 20;          // replay_focus_percent: the focus box, % of each eye's extent (half extent in NDC)
    UINT replayFocusScalePercent = 200;    // replay_focus_scale_percent: focus pixels per eye pixel, in %
    bool replayEyeCapture = false;         // replay_eye_capture=1 (diagnostic): PNGs after each live periphery change
    bool reportImages = false;  // report_images=1 (diagnostic, ACE's API path): small PNGs of composed frames
                                // 600, 1800, 3600 for the report zip (quad/report_images.h)
    int replayDlssEyePreset = 0;           // replay_dlss_eye_preset=F|K|M..: the eyes' (periphery's) NGX preset (empty: ACE's)
    int replayDlssFocusPreset = 0;         // replay_dlss_focus_preset: our focus features' (empty: ACE's)
    int replayDlssFocusScale = 100;        // [dlss] focus_scale: the focus views' DLSS mode on the API path (launch)
    double replayEyeShareX = 0, replayEyeShareY = 0;  // the API path: ACE's eye size as a share of the native eye (launch)
    int replayDlss = 0;                    // replay_dlss=1: our DLSS per focus view (P2a)
    bool replayPost = false;               // replay_post=1: the focus views' tonemap + fxaa + bloom (P1)
    UINT d3d11CaptureFrame = 0;           // D3D11 games: save each swapchain's image from this frame (probe/d3d11_capture.h)
    bool d3d11CaptureHotkey = false;      // D3D11 games: the frame capture hotkey saves the next frame's images
    bool views4FocusCull = false;          // views4: focus views skip draws outside their frustum (views4.h)
    double views4FocusCullMargin = 0.25;   // focus cull: extra extent beyond the feather band (gaze latency)
    bool views4DlssLive = true;            // live resolution below DLSS (views4.h); views4_dlss_live=0 holds the sizes
    bool carLightAtLaunch = false;  // [quad] car_light on at launch (a game with it): its hooks made, its values live
    // [quad] car_light on as saved but off for this run: NVIDIA's optical flow takes the cars' motion for DLSS
    // (engine/flow_cars.h); the headset menu greys the switch and a notice says so once.
    bool carLightFlowOff = false;
    bool textureSharpeningAtLaunch = false;  // [dlss] texture_sharpening on at launch: its hook made (LMU), its settings live
    bool uavBarriers = false;              // diagnostic: UAV barrier after every dispatch (probe/pass_census.h)
    bool gpuFrameTiming = false;           // views4: timestamps time ACE's frame on its queue (probe/gpu_frame_timer.h)
    // CPU sampling profiler (probe/cpu_profile.h): on (Ctrl+Alt+C starts a capture), seconds per capture, the
    // busiest threads it samples (and the render thread), and the frame a capture starts at by itself (0: none).
    bool cpuProfile = false;
    // [experiment] measure=1: the CPU and pacing reports (views4 cpu/pacing/load/threads lines) and the load
    // samplers in any mode, so a mode=off run measures what ACE costs without the four views. Always on in
    // views4; cpu_profile=1 turns it on too (its thread choice needs the load sampler).
    bool measure = false;
    int cpuProfileSeconds = 20, cpuProfileThreads = 4;
    uint64_t cpuProfileFrame = 0;
    int cpuProfileSlowMs = 0;  // cpu_profile_slow_ms: a slow frame is longer than this (0: 1.25x the median)
    UINT passCensusFrame = 1500;           // the census counts xrEndFrames from this one, for 10 frames
    char passCensusWatch[512] = "";        // the census logs stacks of these pipelines' draws and dispatches (comma-separated)
    bool dred = false;                     // D3D12 DRED report on device removal (dred=1; off by default, costs GPU time)
    bool d3d12Debug = false;               // D3D12 debug layer, errors into the log (slow; diagnosis only)
    bool gpuValidation = false;            // d3d12_debug=2: plus GPU-based validation (very slow)
    UINT pixCaptureFrame = 0;              // PIX GPU capture from this xrEndFrame (probe/pix_capture.h), 0 = off
    bool pixCaptureHotkey = false;         // pix_capture_hotkey=1: the frame capture hotkey takes a PIX capture (D3D12)
    bool logCppExceptions = false;         // log_cpp_exceptions=1 (development builds): probe/cpp_exceptions.h
    uint32_t replayCensusFrame = 0;       // replay_census_frame=N (ACE's API path): the draw census once, at frame N
    bool replayCensusHotkey = false;      // replay_census_hotkey=1 (development builds, ACE's API path): the frame capture
                                           // hotkey logs the next frames' draws by pipeline and saves the eye images
    double eyeScale = 1.0;        // round 8: scales the recommended eye size ACE sees (linear)
    Views4Layout views4Layout;    // views4: outer views at periphery_scale, focus views at focus_density x focus_percent
    // views4: [crop], the FOV ACE renders the eyes with (fov_crop.h); live (set_crop). The launch crop sizes
    // ACE's target (views4Layout's cropWidth and cropHeight).
    std::atomic<double> cropTop = 0, cropBottom = 0, cropOuter = 0, cropInner = 0;
    FovCrop crop() const { return {cropTop, cropBottom, cropOuter, cropInner}; }
    void set_crop(const FovCrop& c) {
        cropTop = c.top;
        cropBottom = c.bottom;
        cropOuter = c.outer;
        cropInner = c.inner;
    }
    // A game whose crop is held at the launch's (live_ini.cpp crop_held: Assetto Corsa): the crop shown now, each side
    // the larger of the asked and the launch's (fov_crop.h shown_crop); cropMasked when it masks beyond the launch's
    // (views4_d3d11.cpp submits the composed eyes' shown part; views.cpp keeps the boxes inside it). Never set for any
    // other game.
    std::atomic<double> cropShownTop = 0, cropShownBottom = 0, cropShownOuter = 0, cropShownInner = 0;
    std::atomic<bool> cropMasked = false;
    FovCrop crop_shown() const { return {cropShownTop, cropShownBottom, cropShownOuter, cropShownInner}; }
    void set_crop_shown(const FovCrop& c, bool masked) {
        cropShownTop = c.top;
        cropShownBottom = c.bottom;
        cropShownOuter = c.outer;
        cropShownInner = c.inner;
        cropMasked = masked;
    }
    // [mod_ac] ac_crop_live_probe=1 (development builds; a game whose crop is held): the hold released, the crop live as
    // for any other game, so the mod's crop check says whether the game follows a crop changed while it runs.
    bool cropLiveProbe = false;
    // Atomic: live settings (live_reload), changed between frames while other threads read them.
    std::atomic<double> focusFraction = 0.35;  // of the view's tangent-space width (focus_percent)
    std::atomic<double> focusFractionY = 0;    // of its height (focus_height_percent); 0 = the same as the width
    double focus_y() const {
        const double y = focusFractionY;
        return y > 0 ? y : focusFraction.load();
    }
    // The focus box as a share of the view ACE renders: focus_percent is of the uncropped eye.
    double box_x(double fraction) const { return cropped_share(fraction, crop().kept_width()); }
    double box_y(double fraction) const { return cropped_share(fraction, crop().kept_height()); }
    double box_x() const { return box_x(focusFraction); }
    double box_y() const { return box_y(focus_y()); }
    // QVFR composes the views itself, by either compositor (views4_compose: ACE's D3D12 one; views4ComposeD3D11).
    bool composing() const { return views4Compose || views4ComposeD3D11 || replayCompose; }
    // replay_compose=1 (with replay_probe=3 and replay_post): ACE's two eyes composed with the replay probe's focus
    // images (P3, the API-level path), at native size, through the views4 compositor and output chain.
    bool replayCompose = false;
    // ACE's QVFR is the API path: mode=views4 (what the launcher writes for QVFR) runs ACE's own two eyes
    // with the focus views replayed at the D3D12 level, no game code hooked; the replay_* keys default to that set. Its
    // fingerprints (games/ace/fingerprint.h) decide whether it runs on this build of ACE.
    bool apiPath = false;
    // ACE's QVFR asked for, but one of its fingerprints failed at the start (games/ace/fingerprint_gate.h): mode=off, the
    // headset's notice says why.
    bool aceFingerprintOff = false;
    // views4 asked for, but the game's QVFR start refused it (qvfr_refused_at_start): the game renders as without
    // Sim-QVFR, so it is offered the native eye, not eye_scale's.
    bool qvfrOffAtStart = false;
    // QVFR runs on the game's own path below the layer (ACE's API path, the SCS games' D3D11 corner; GameAdapter::own_qvfr)
    // with the layer at mode=off: the reports say QVFR, and the CPU settings apply.
    bool ownQvfr = false;
    std::atomic<double> feather = 0.10;    // quad: blend band, as a fraction of the focus box
    std::atomic<double> cornerRadius = 0;  // rounded focus box: radius as a share of half its shorter side (0 = square)
    SharedFocusShape focusShape;  // the focus area's free-form outline (focus_shape.h's words; none: the box)
    // [quad] sharpen_percent (a game with GameFeatures::sharpening): CAS on the focus views as they are composed
    // (EyeComposition::sharpness), percent; 0 off.
    std::atomic<int> sharpen = 0;
    // [quad] periphery_texture_match (a game with GameFeatures::peripheryTextureMatch), percent; 0 off.
    std::atomic<int> textureMatch = 0;
    // [quad] color_correction and its values (a game with GameFeatures::sharpening; quad/color_grade.h's bits): the
    // composed image's exposure, brightness, contrast and saturation (EyeComposition::color). Live.
    std::atomic<uint64_t> colorGrade = kColorGradeNone;
    // [quad] output_density_max (quad/output_density.h): the most the composed output grows past the native eye for
    // the focus density, percent; 100 composes at native size (as before). Live.
    std::atomic<int> outputDensityMax = 400;
    // [experiment] ace_focus_room (AC EVO's multi-view; at launch): the eye's shape changed to hold the focus views at
    // the density asked for (quad/focus_room.h); 1 x 1: as offered before.
    double eyeShapeW = 1, eyeShapeH = 1;
    std::atomic<bool> border = false;      // quad: debug outline (borderColor) on the focus box (views4: on the outer views)
    bool borderAtLaunch = false;           // views4 without composition tracks the outline's chains only if on at launch
    float borderColor[4] = {0, 1, 0, 1};   // debug outline colour (linear RGBA): debug_border_color green|magenta|teal
    std::atomic<bool> gaze = true;         // quad: the focus box follows XR_EXT_eye_gaze_interaction
    // [quad] gaze_thread: the gaze is looked up on the layer's own thread, not inside ACE's xrLocateViews
    // (a lookup took ~1.5 ms of ACE's render thread every frame on the Pimax runtime).
    bool gazeThread = true;
    int gazePollHz = 250;
    // [experiment] gaze_trace=1 (diagnostic, gaze_trace.cpp): every gaze lookup and every frame's gaze pick written to
    // logs/gaze-trace-*.csv, the drops, jumps and stale gazes counted in the log; Ctrl+Alt+E marks a moment. Changes
    // nothing on screen (a quad view session also looks the eye gaze extension up, to compare it with the runtime's).
    bool gazeTrace = false;
    // The gaze filter (quad/gaze_filter.h), [quad]: gaze_freeze_ms (a gaze within gaze_freeze_tol_deg of one value this
    // long, while flagged tracked, is frozen; 0: off), its spot in the cockpit held, the reading followed with the head
    // once the head has turned gaze_freeze_follow_deg meanwhile; gaze_jump_deg (a step
    // this far from the accepted gaze is followed once it holds gaze_confirm_ms with live samples, or moves on as an eye
    // movement; 0: off). gaze_recentre_ms: a lost gaze glides back to the fixed box over this long (0: jumps).
    std::atomic<int> gazeFreezeMs = 150;
    std::atomic<double> gazeFreezeTolDeg = 0.03;
    std::atomic<double> gazeFreezeFollowDeg = 10;
    std::atomic<double> gazeJumpDeg = 15;
    std::atomic<int> gazeConfirmMs = 100;
    std::atomic<int> gazeRecentreMs = 300;
    // The focus box's offset, degrees up and right (focus_offset.h): fixed, and added to a tracked gaze.
    std::atomic<int> fixedOffsetY = 0, gazeOffsetY = 0, fixedOffsetX = 0, gazeOffsetX = 0;
    // [quad] gaze_deadzone: the focus box holds still while the gaze stays this many degrees of where it
    // aims, so tracker noise does not turn the focus cameras every frame (MSAA shimmer in the box).
    std::atomic<double> gazeDeadzone = 1.5;
    // [quad] gaze_deadzone_max_deg: the dead-zone widens with the tracker's scatter up to this (quad/gaze_steady.h);
    // at or under gaze_deadzone: fixed, as before.
    std::atomic<double> gazeDeadzoneMaxDeg = 5;
    // The focus boxes converge where the eyes look (quad/focus_converge.h), in every QVFR path: at the game's fixation distance
    // (GameAdapter::qvfr_fixation_m; [experiment] views4_converge, default 1), else at [quad] converge_m metres
    // (0: none, the boxes parallel as before).
    bool views4Converge = true;
    double convergeM = 0;
    UINT captureEverySeconds = 0; // quad debug: saves the views and the output (left eye) as PNGs, 0 = off
    bool probes = true;           // engine probes and D3D12 trace (log-only reverse-engineering aids)
    UINT hangWatchSeconds = 30;   // no frame this long after xrCreateSession: modules and a minidump (probe/hang_watch.h;
                                  // default: the game's hang_watch_s)
};

// The settings a running game takes from its ini without a restart (live_reload): the focus box,
// its blend and outline, gaze and (views4) the FOV crop and the helmet overlay. Resolution is fixed at launch: ACE sizes its render target once,
// from the eye size offered at session start, so the focus views keep their pixels and a live box
// size changes their density.
struct LiveSettings {
    // Sim-QVFR's frame generation's Automatic 2x (layer/framegen.h): on, 2x below, headroom (percent; live).
    bool fgOn = true;  // [experiment] framegen re-read: 0 turns a session launched with it on off live (framegen_live_on)
    bool fgAutomatic = false;
    int fgAutoBelow = 95, fgAutoHeadroom = 25;
    float fgReactiveThreshold = 0.1f;  // [experiment] framegen_reactive_threshold (live)
    int fgReactiveBits = 0;            // [experiment] framegen_reactive_bits (live; framegen_warp.h warp_reactive_bits_of)
    bool fgDebugReactive = false;      // [experiment] framegen_debug_reactive (live)
    int fgGlassMode = 1;               // [experiment] framegen_glass_mode (live; framegen_warp.h warp_glass_mode_of)
    float fgGlassThreshold = 0.15f;    // [experiment] framegen_glass_threshold (live)
    bool fgSoftBlend = true;           // [experiment] framegen_warp_soft_blend (live)
    bool fgDisocclusionBg = true;      // [experiment] framegen_disocclusion_bg (live)
    int fgMode = 0;                    // [experiment] framegen_mode (live; framegen_warp.h FramegenMode)
    bool fgPacedThin = true;           // [experiment] framegen_paced_d3d12_thin (live; the D3D12 paced warp)
    bool fgPacedReactive = true;       // [experiment] framegen_paced_d3d12_reactive (live)
    bool fgPacedFromBefore = true;     // [experiment] framegen_paced_d3d12_from_before (live)
    bool fgPacedDark = false;          // [experiment] framegen_paced_d3d12_dark (live; off until a run has shown it)
    int fgPacedFrameTrace = 0;  // [experiment] framegen_paced_d3d12_frame_trace (live; hooks only if not 0 at start)
    uint64_t fgPacedDump = 0;          // [experiment] framegen_paced_dump (live: a new value dumps the next frames)
    uint32_t fgPacedDumpCount = 1;     // [experiment] framegen_paced_dump_count (1-4)
    int fgHeadRemoval = 1;             // [experiment] framegen_head_removal (live; framegen_warp.h warp_head_removal_of)
    double focusFraction = 0.35, focusFractionY = 0, feather = 0.10, cornerRadius = 0;
    FocusShape shape;  // focus_shape.h; with corners the box's corner radius is not used
    bool border = false, gaze = true;
    FocusOffset offset;
    double gazeDeadzone = 1.5;  // degrees
    float borderColor[4] = {0, 1, 0, 1};
    FovCrop crop;  // views4 only
    HelmetSettings helmet;  // views4 composing only
    int objectDetail = 100;  // [experiment] object_detail, percent (a game with GameFeatures::objectDetail)
    int sharpen = 0;         // [quad] sharpen_percent, percent (a game with GameFeatures::sharpening); 0 off
    int textureMatch = 0;    // [quad] periphery_texture_match, percent (GameFeatures::peripheryTextureMatch); 0 off
    // [quad] periphery_detail_lower and periphery_detail_mips as mip levels (GameFeatures::peripheryTextureDetail); 0 off
    float peripheryDetail = 0;
    // [experiment] ace_multiview_flags_width and ace_multiview_oit_composite (dev A/B keys, live, 1 by default): the
    // multi-view service's rain switches (mv12::set_rain_switches); 0 restores the behaviour before them.
    bool mvFlagsWidth = true, mvOitComposite = true;
    bool mvFlagsEyesGame = true;  // [experiment] ace_multiview_flags_eyes_game (mv12::set_flags_eyes_game)
    bool mvLiveSlice1 = true;     // [experiment] ace_multiview_live_slice1 (mv12::set_live_slice1)
    bool mvLiveCensus = false;    // [experiment] ace_multiview_live_census (mv12::set_live_census)
    bool mvLiveComputePass = true;  // [experiment] ace_multiview_live_compute_pass (mv12::set_live_compute_pass)
    bool mvLiveHoldsOff = false;    // [experiment] ace_multiview_live_holds_off (mv12::set_live_holds_off)
    // [experiment] ace_multiview_resolve_census, _msaa_trace (dev keys, live, 0 by default), _live_slice1_msaa (live, 1
    // by default: an off switch)
    bool mvResolveCensus = false, mvMsaaTrace = false, mvLiveSlice1Msaa = true;
    bool mvMsaaVectorsLog = false;    // [experiment] ace_msaa_vectors_log
    bool mvObjectMotionLog = false;   // [experiment] ace_object_motion_log
    int mvObjectMotion = 0;           // [experiment] ace_object_motion (1 on, 2 the copies only)
    bool mvObjectMotionOwn = false;   // [experiment] ace_object_motion_own
    bool mvMsaaDepthFillOwn = false;  // [experiment] ace_msaa_depth_fill_own_list
    bool fgMsaaVectors = false;       // [experiment] framegen_msaa_vectors
    uint32_t fgMsaaVectorsCockpitCm = 150;  // [experiment] framegen_msaa_vectors_cockpit_cm
    uint32_t fgMsaaVectorsLimitPpm = 1000;  // [experiment] framegen_msaa_vectors_limit_ppm
    uint32_t fgMsaaVectorsCutCm = 300;      // [experiment] framegen_msaa_vectors_cut_cm
    uint32_t fgMsaaVectorsCutDeg = 20;      // [experiment] framegen_msaa_vectors_cut_deg
    bool mvFocusTexturesMsaa = true;  // [experiment] ace_multiview_focus_textures_msaa (live, 1: an off switch)
    bool mvShadowDump = false;      // [experiment] ace_multiview_shadow_dump (mv12::set_shadow_dump)
    // [experiment] ace_multiview_leave_out (text, empty: off), _leave_out_dump (0/1), _leave_out_fill (empty, black or
    // white): dev keys, live (mv12::set_leave_out).
    std::string mvLeaveOut, mvLeaveOutFill;
    bool mvLeaveOutDump = false;
    bool mvLiveMaskFix = true;  // [experiment] ace_multiview_live_mask_fix (live, 1: on; mv12::set_live_mask_fix)
    bool mvLiveReadFix = true;  // [experiment] ace_multiview_live_read_fix (live, 1: on; mv12::set_live_read_fix)
    bool mvLivePatchAhead = false;  // [experiment] ace_multiview_live_patch_ahead (live, 1 by default for ACE, 0: off)
    bool mvFocusHoldSize = true;    // [experiment] ace_multiview_focus_hold_size (live; once a mod reads the next size)
    bool mvLiveMirrorFix = false;   // [experiment] ace_multiview_live_mirror_fix (live, 0 by default; 1: on)
    bool mvSkyEyeLog = false;   // [experiment] ace_multiview_sky_eye_log (at launch, 0: off; mv12::set_sky_eye_log)
    bool mvSkyEyeFix = false;   // [experiment] ace_multiview_sky_eye_fix (live, 0: off; mv12::set_sky_eye_fix)
    bool mvSkyOwnMap = false;   // [experiment] ace_multiview_sky_own_map (live, 0: off; mv12::set_sky_own_map)
    bool mvLiveTileFix = true;  // [experiment] ace_multiview_live_tile_fix (live, 1: on; mv12::set_live_tile_fix)
    bool mvLiveTileWipe = false;  // [experiment] ace_multiview_live_tile_wipe (live, 0: off; mv12::set_live_tile_wipe)
    uint32_t mvLiveBlock = 16;    // [experiment] ace_multiview_live_block (live: 16, 32 or 64; mv12::set_live_block)
    // [experiment] ace_multiview_ghost_probe / _ghost_bisect / _flags_whole_clear / _flags_two_viewports (dev keys,
    // live, 0 by default): the spray ghost's diagnostics and candidate fixes (mv12::set_ghost_probe, ...).
    bool mvGhostProbe = false, mvGhostBisect = false, mvFlagsWholeClear = false, mvFlagsTwoVp = false;
    // [experiment] ace_multiview_focus_group (live, 1 by default): focus textures' focus draws drawn in one bind per
    // pass (mv12::set_focus_group).
    bool mvFocusGroup = true;
    // [experiment] ace_multiview_focus_upscale / _focus_jitter / _focus_mip (live, 1 by default): the focus views' DLSS
    // mode below DLAA, our own jitter for them, their texture detail bias (mv12::set_focus_quality_keys).
    bool mvFocusUpscale = true, mvFocusJitter = true, mvFocusMip = true;
    ColorGrade color;        // [quad] color_correction and its values (a game with GameFeatures::sharpening)
    CarLighting carLight;    // [quad] car_light and its values (a game with GameFeatures::carLighting)
    int outputDensityMax = 400;  // [quad] output_density_max, percent of the native eye (100: composed at native size)
    bool stock = false;      // [quad] stock (a game with GameFeatures::showcase; quad/showcase.h)
    int eyeOff = -1;         // [quad] eye_off (a game with GameFeatures::eyeOff; quad/eye_off.h): -1 none, 0 left, 1 right
    int focusQuadDistance = 100;  // [experiment] focus_quad_distance, metres (focus_layer=2)
    int focusLayerAlpha = -1;     // [experiment] focus_layer_alpha 0-8; -1 unset (the runtime's choice)
    bool focusMask = true;        // [quad] focus_mask (quad/focus_mask.h)
    // [quad] focus_corridor (a game with GameFeatures::focusCorridor): road focus (applied with fixed foveation only).
    bool focusCorridor = kFocusCorridor.def != 0;
    int focusCorridorWidth = kFocusCorridorWidth.def;  // [quad] focus_corridor_width, metres either side
    int focusCorridorHeight = kFocusCorridorHeight.def;  // [quad] focus_corridor_height, tenths of a metre
    int focusCorridorSpread = kFocusCorridorSpread.def;  // [quad] focus_corridor_spread, degrees either side
    int focusCorridorBlend = kFocusCorridorBlend.def;    // [quad] focus_corridor_blend, tenths of a metre
    bool focusCorridorShow = kFocusCorridorShow.def != 0;  // [quad] focus_corridor_show
    // Core isolation's mode (probe/cpu_isolation.h): [experiment] cpu_isolate when above 0 (1 on, N > 1 an A/B of N frames
    // a side), else [cpu] isolate_main_thread (1 on, 0 off).
    int cpuIsolate = 0;
    bool turbo = false;  // [cpu] turbo (layer/turbo.h)
    int focusMaskMargin = 16;     // [experiment] focus_mask_margin, focus view texels
};

// views4: the outer and focus views' sizes, linear scales of the native eye (views4_layout.h), from
// periphery_scale and focus_density and the focus box. Unset, both follow eye_scale (equal quarters:
// periphery = eye_scale, focus density = eye_scale / focus_percent).
struct Views4Sizes {
    double outer = 1, density = 1, focus = 1, focusHeight = 1;
    bool fromEyeScale = false;
};

struct Live {
    std::wstring ini;          // the ini load_experiment read
    std::wstring restartKeys;  // restart_keys when last read
    MenuPlacement menuPlacement;  // the settings menu's place ([menu]) when last read
    FILETIME written{};        // the ini's last write time when last read
};

// Eye gaze for the quad focus box (XR_EXT_eye_gaze_interaction, which ACE enables itself). The
// layer has its own action set with one gaze pose action. OpenXR allows one attach per session and
// replaces a profile's suggested bindings on every call, so the set rides along in ACE's own calls:
// its gaze binding is added to ACE's suggestion for the eye gaze profile, and the set is added to
// ACE's xrAttachSessionActionSets and xrSyncActions.
// The same action set also carries the settings menu's controller actions (menuToggle: open or
// close, menuNavigate: select and step), bound for the common controller profiles next to ACE's own.
struct Gaze {
    std::mutex mutex;
    XrInstance instance = XR_NULL_HANDLE;
    XrActionSet set = XR_NULL_HANDLE;
    XrAction action = XR_NULL_HANDLE;
    XrAction menuToggle = XR_NULL_HANDLE, menuNavigate = XR_NULL_HANDLE;
    XrPath profile = XR_NULL_PATH, pose = XR_NULL_PATH;
    // The layer's bindings per interaction profile (the eye gaze one and the controllers'), and which
    // were suggested, merged into ACE's suggestion or on their own at attach.
    std::map<XrPath, std::vector<XrActionSuggestedBinding>> bindings;
    std::map<XrPath, bool> profileSuggested;
    bool suggested = false, attached = false;
    // Attached alone (a game with no OpenXR input, gaze_attach_alone): nobody else syncs the set, so the gaze thread
    // syncs it itself before each lookup (and the settings menu before reading its controllers).
    bool syncsOwn = false;
    // The game's xrSyncActions this session: how many, when the last one came (qpc_now) and the sets it named. A game
    // may sync for a while and then stop (OpenComposite in a game that reads no input syncs only until it finds a
    // controller), which would leave the gaze action in the state of that last sync. layer_syncs_actions says when the
    // layer syncs in its place, sync_actions does it, with the game's sets so that they stay active.
    uint64_t appSyncs = 0, lapseSyncs = 0;
    int64_t appSyncQpc = 0;
    std::vector<XrActiveActionSet> appSets;
    // The layer syncing itself: when the gaze thread last synced the set, and the settings menu (qpc_now; 0: never).
    // The menu reads its controllers from the thread's sync while it is recent; it syncs at most every kMenuSyncMs
    // itself (a runtime call of ~0.45 ms on the game's thread with Pimax's runtime, when it ran every frame).
    int64_t threadSyncQpc = 0, menuSyncQpc = 0;
    XrSpace space = XR_NULL_HANDLE;
    XrVector3f direction{0, 0, -1};  // last tracked gaze, in the space ACE locates its views in
    XrTime directionTime = 0;
    uint64_t queries = 0, tracked = 0;
    // This session's lookups while the Foveation was eye tracked (experiment.gaze): the lookups also run in Fixed (for
    // a live switch), and a Fixed session's untracked ones are no sign of a missing tracker (issue 39).
    uint64_t wantedQueries = 0;
    bool firstLogged = false;
    // The game's own gaze pose action (from its eye gaze suggestion; X-Plane binds one), and a space of it: the
    // lookups fall back to it while the layer's own action never tracks (its set not synced or not active).
    XrAction gameAction = XR_NULL_HANDLE;
    XrSpace gameSpace = XR_NULL_HANDLE;
    bool syncFailLogged = false, syncLogged = false;
    // XR_EXT_eye_gaze_interaction on the game's instance (the game's own or added by the layer): only then may the
    // system's eye gaze properties be asked for (gaze_session_created).
    bool extensionEnabled = false;
    // The session's state (layerPollEvent). Actions, the gaze among them, are active only while it is FOCUSED: a
    // runtime that keeps the game VISIBLE only (SteamVR with the Steam Frame, issue 37) gives no gaze at all.
    // visibleQpc: when it last became VISIBLE without focus (0: not waiting); focusedQueries: gaze.queries when it
    // first became FOCUSED (the untracked check runs again kGazeUntrackedLookups after it).
    XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;
    int64_t visibleQpc = 0;
    bool everFocused = false, unfocusedLogged = false;
    uint64_t focusedQueries = 0;
};

// The game's head-locked reference spaces (XR_REFERENCE_SPACE_TYPE_VIEW, from its xrCreateReferenceSpace).
// OpenComposite (ACC) locates its views twice a frame: in the scene's space for rendering and in its VIEW
// space for the eyes-to-head transforms. The gaze is looked up in the space a call locates in and held there
// (steady_gaze), so taking it from both mixed two frames: the gaze thread's result from one space was used
// for the other, and the box jumped by the head's turn whenever the two came apart (every few seconds,
// whatever the dead-zone). The gaze now follows only the calls in a scene space while there
// are any; a game that locates only in VIEW space still gets its gaze there.
struct HeadSpaces {
    std::mutex mutex;
    std::vector<XrSpace> view;
    XrTime sceneLocated = 0;  // display time of the last xrLocateViews in a space that is not head-locked
    bool skipLogged = false;
};

// Set by DllMain at DLL_PROCESS_DETACH when the process is ending (lpReserved non-null), before this DLL's globals are
// destroyed (globals.cpp): the other threads are already gone then, perhaps holding a mutex, so the destructors
// below neither lock nor join.
extern std::atomic<bool> processTerminating;

// The gaze thread ([quad] gaze_thread, on by default): ACE's xrLocateViews only reads the latest gaze; this
// thread looks it up (xrLocateSpace on the gaze action's space) at gaze_poll_hz, at the display time ACE last
// located its views for, in the space it located them in. The lookup can be slow (~1.5 ms on the Pimax
// runtime) and now costs ACE's render thread nothing; the gaze it gets is at most a poll period plus a
// lookup old. It runs once ACE has synced actions itself (it does: it binds eye gaze too), or with the layer's
// set attached alone; otherwise, or with gaze_thread=0, xrLocateViews looks the gaze up itself. When the game stops
// syncing, the thread syncs (layer_syncs_actions), under gaze.mutex as every sync, so two never overlap.
// The lookup runs outside gaze.mutex, so ACE's xrSyncActions never waits for it.
struct GazeThread {
    std::mutex mutex;
    // Held by the thread from reading `base` to the end of its xrLocateSpace (taken before `mutex`, and before
    // gaze.mutex): the game's xrDestroySpace (layerDestroySpace) takes it to clear `base` before the space goes, so no
    // lookup runs on a destroyed space.
    std::mutex locateMutex;
    std::condition_variable wake;
    std::thread thread;
    bool stop = false;
    // From xrLocateViews: what to locate against.
    XrSession session = XR_NULL_HANDLE;
    XrSpace base = XR_NULL_HANDLE;
    XrTime time = 0;
    // The thread's last result: the gaze in `base` and the display time it was located at (0: none tracked).
    XrVector3f direction{0, 0, -1};
    XrTime directionTime = 0;
    XrSpace directionBase = XR_NULL_HANDLE;  // the space `direction` was located in (gaze_trace: a mismatch is counted)
    bool frozen = false;  // the tracker's gaze is frozen (quad/gaze_filter.h): `direction` held while it lasts
    bool stuck = false;   // frozen through a head turn: the reading followed with the head (live)
    // For the log: lookups and their time since the last report.
    uint64_t lookups = 0;
    double lookupMs = 0, lookupMaxMs = 0;
    // A running thread left at exit (no xrDestroySession) would end the process in std::terminate. At a
    // process exit it has already ended, perhaps holding `mutex`: detached, not locked or joined.
    ~GazeThread() {
        if (processTerminating.load()) {
            if (thread.joinable())
                thread.detach();
            return;
        }
        {
            std::lock_guard guard(mutex);
            stop = true;
        }
        wake.notify_all();
        if (thread.joinable())
            thread.join();
    }
};

// The gaze the focus box aims at (ACE's render thread only): held while the tracked gaze stays within
// gaze_deadzone of it, so a fixation keeps the focus cameras still, and moved to the gaze at once when it
// leaves (a saccade). Held in the located space, so a fixation on the scene holds through a head turn.
struct GazeHold {
    XrVector3f direction{0, 0, -1};
    bool held = false;
    std::atomic<uint64_t> samples = 0, moves = 0;  // for the log (gaze_hold_report)
    // The noise-adaptive zone by gaze region (eye-in-head: left/centre/right x up/middle/down, 20 deg out), for the log.
    double zoneSum[9] = {}, zoneMax[9] = {};
    uint64_t zoneFrames[9] = {}, zoneWide[9] = {};
};

// The helmet layer's quads: two bands, each once (far depth) or once per eye (near depth).
inline constexpr int kHelmetQuadsMax = 4;

// One of the layer's own swapchains' image acquired and not yet waited for (acquire_wait): a wait that timed out leaves
// it acquired, and OpenXR has the next wait be on that same image (no second acquire, no release before it), so the
// next frame waits on it again. Reset whenever its swapchain goes.
struct PendingImage {
    bool acquired = false;
    uint32_t index = 0;
};

// The bounded wait for a layer image inside the game's own calls: kImageWaitTries waits of kImageWaitNs (about a
// second), never XR_INFINITE_DURATION under the layer's mutexes; the frame goes out without that image if it times out.
inline constexpr XrDuration kImageWaitNs = 100'000'000;
inline constexpr int kImageWaitTries = 10;

// Output density (quad/output_density.h): the composed output's scale of the native eye, this frame's and its chain's.
// Above 1 the runtime gets the focus views' texels instead of their average down to the native eye.
struct OutputDensity {
    double scale = 1;       // this frame's: each eye composed into native x scale (times the FOV crop's kept share)
    double chainScale = 1;  // the output chain's eye is native x this
    double target = 1;      // the scale the focus density wants (output_density_next); above chainScale: a larger chain
    double wanting = 0;     // the most an eye wants this composition (views4_helmet_eye), taken by views4_output_density
    double wanted = 0;      // ... at the last composition; 0 none yet
    double cap = 1;         // output_density_cap: the runtime's largest image and [quad] output_density_max
    double vramCap = 0;     // the scale the video memory left allows (output_vram_scale), 0 none: a lower cap
    uint32_t eyeW = 0, eyeH = 0;  // the chain's eye, pixels
    // Each eye a slice of its own (the chain two slices of eyeW x eyeH) instead of side by side: two native eyes don't
    // fit across the runtime's largest swapchain image (output_eyes_in_slices). The D3D11 chain only.
    bool slices = false;
    double logged = 0;      // the scale last logged
};

// The D3D12 composition (views4_compose, ACE's API path replay_compose): ACE's double-wide eye swapchain is adopted
// (appChain) and composed at its release into this layer's own double-wide output (outChain), which replaces ACE's
// projection layer at xrEndFrame.
struct Quad {
    std::mutex mutex;
    uint32_t nativeW = 0, nativeH = 0;      // runtime's recommended eye size (before eye_scale)
    uint32_t maxW = 0, maxH = 0;            // the runtime's largest image rect, per view (output_density_cap)
    uint32_t maxSwapW = 0, maxSwapH = 0;    // the runtime's largest swapchain image, 0 unknown (output_density_cap)
    uint32_t reportedW = 0, reportedH = 0;  // what ACE was offered
    XrSwapchain appChain = XR_NULL_HANDLE;  // ACE's double-wide colour swapchain
    uint32_t appW = 0, appH = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // ACE's eye chain format, also the output's
    std::vector<ID3D12Resource*> appImages;
    uint32_t appAcquired = 0;
    XrSwapchain outChain = XR_NULL_HANDLE;  // this layer's double-wide output
    std::vector<ID3D12Resource*> outImages;
    // focus_layer on ACE's API path: the output chain isn't made at adoption (nothing is composed at native size; about
    // 1 GB of VRAM at a Pimax's density), but at the first frame that must be composed (the helmet on, the focus layer
    // failed): quad_output_chain, from ACE's chain's description and session kept here.
    bool outDeferred = false;
    XrSession outSession = XR_NULL_HANDLE;
    XrSwapchainCreateInfo outInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    PendingImage outPending;  // outChain's image left acquired by a timed-out wait
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    QuadCompositor compositor;
    uint64_t composed = 0, fallbacks = 0;
    // views4 composition: done at ACE's image release, submitted at xrEndFrame.
    XrFovf v4Fov[2] = {};
    XrFovf v4RuntimeFov[2] = {};  // Original stereo angles before cropping.
    FovCrop v4Crop;  // the FOV crop ACE last located with (views4_output_extent, the helmet's uncropped eye)
    std::wstring helmetPiecesTried[3];  // the pieces' images last loaded (or tried) into the compositor, HelmetPiece order
    std::filesystem::file_time_type helmetPiecesWritten[3] = {};  // their files' write times then (min: missing)
    int64_t helmetPiecesCheck = 0;  // QPC of the next look at the files (helmet_pieces)
    XrQuaternionf v4EyeTurn[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};  // each eye against the head (canted displays), last located
    XrVector3f v4EyeOffset[2] = {{-0.032f, 0, 0}, {0.032f, 0, 0}};  // each eye from the eyes' middle, in the head's frame (m)
    double visorPosition = -1;  // the visor's slide shown (0 closed .. 1 open; < 0: not yet), towards visor_target
    int64_t visorAt = 0;        // QPC of its last step
    std::wstring helmetHinted;  // the settings the last crop hint was logged for
    // The helmet's pieces in their own head-locked quad layer (helmet_layer_resources): its swapchain in
    // VIEW space, drawn at each composition, submitted over the scene. helmetLayerFailed: the pieces go
    // into the scene image instead (its whole FOV; frame generation then mismatches).
    XrSwapchain helmetChain = XR_NULL_HANDLE;
    XrSpace helmetSpace = XR_NULL_HANDLE;
    std::vector<ID3D12Resource*> helmetImages;
    std::vector<ID3D11Texture2D*> helmetImages11;  // the same, for a D3D11 session (ACC)
    PendingImage helmetPending;  // helmetChain's image left acquired by a timed-out wait
    bool helmetPiecesLoaded = false;  // the composing compositor holds pieces (helmet_pieces), for the menu and submit
    bool helmetLayerFailed = false, helmetDrawn = false;
    // Its quads this frame: the bands the pieces draw on (helmet_bands), one or two, from the same image; with a
    // near depth each band twice, one per eye (helmet_layer_draw: kept far so it never covers the menu or overlay).
    XrCompositionLayerQuad helmetQuads[kHelmetQuadsMax] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD},
                                                           {XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    int helmetQuadCount = 0;
    uint32_t helmetSide = 0;   // its swapchain's side (helmet_layer_side when made)
    bool helmetResize = false;  // [helmet] detail changed: made again at the next submission
    std::string helmetBandsLogged;
    ULONGLONG helmetLightLogAt = 0;  // when to ask the compositor for the helmet's light again (log_helmet_light)
    bool v4FovValid = false;
    XrExtent2Di v4Extent[2] = {};  // each composed eye's size in the output (views4_compose), for views4_submit
    OutputDensity outDensity;      // the D3D12 output chain's (made at launch density; not grown live)
    XrFovf v4SubmitFov[2] = {};  // the FOV the composed output covers (views4_compose), for views4_submit
    XrFovf v4LoggedGameFov[2] = {};  // ACE's submitted FOV, as last logged against v4SubmitFov
    bool v4Composed = false;
    // focus_layer on ACE's API path (replay_compose; views4_d3d12 in the log): the focus views drawn into a swapchain of
    // their own (kHelmetLayerFormat, both eyes side by side, focusW x focusH each: the replay's focus image), the
    // periphery submitted out of ACE's own image, nothing composed at native size. The swapchain is made at xrEndFrame
    // (views4_submit, which has the session) once replay_compose asked for its size (focusWantW/H); until then, and with
    // the helmet on, frames are composed as before. focusFailed: its swapchain failed (composed as without it).
    XrSwapchain focusChain = XR_NULL_HANDLE;
    std::vector<ID3D12Resource*> focusImages;
    PendingImage focusPending;
    uint32_t focusW = 0, focusH = 0, focusWantW = 0, focusWantH = 0;
    bool focusFailed = false;
    bool v4Layered = false;  // this frame went out as two layers (replay_compose -> views4_submit)
    // Live periphery (quad/live_tag.h): the last released eye image's tag, kept until the next release; why that
    // release wasn't composed; the frame it came in (endFrames + 1 then); eyes alone: composed without a focus image
    // (its output image's index, for frame generation's guard only).
    LiveTag v4Tag;
    const char* v4Why = nullptr;
    uint64_t v4ReleaseEnd = 0;
    bool v4EyesAlone = false;
    uint32_t v4AloneIndex = UINT32_MAX;
    UncomposedRun v4Uncomposed;
    // [experiment] focus_layer_periphery_upscale: the periphery enlarged into a swapchain of its own (upChain, both eyes
    // side by side, upW x upH each), submitted in place of ACE's image; made at xrEndFrame as focusChain.
    XrSwapchain upChain = XR_NULL_HANDLE;
    std::vector<ID3D12Resource*> upImages;
    PendingImage upPending;
    uint32_t upW = 0, upH = 0, upWantW = 0, upWantH = 0;
    bool upFailed = false, layerPeripheryOwn = false;
    int layerFocusRect[2][4] = {};   // each eye's focus view in focusChain: x, y, w, h
    XrRect2Di layerOuterRect[2] = {};  // each eye's periphery in ACE's image (the live periphery's region)
    float layerFocusTan[2][4] = {}, layerOuterTan[2][4] = {};
    // focus_layer_turned: each eye's turn (eye frame -> the box centre's) and the symmetric FOV submitted in it
    bool layerTurned = false;
    XrQuaternionf layerTurn[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    float layerTurnTan[2][4] = {};
    uint64_t layered = 0;  // frames sent as two layers
    // focus_layer's wobble trace (views4_submit's 'layer trace' lines): frames still to log (Ctrl+Alt+W in a development
    // build, or [experiment] focus_layer_trace at the 600th frame), and what replay_compose used for this frame: the
    // gaze offset the focus was drawn with, the box, its count of composed or layered frames.
    int traceFrames = 0;
    int layerCaptures = 0;  // focus_layer's measuring capture: images still to save (every 8th frame), Ctrl+Alt+W
    bool traceAutoDone = false;
    float layerGaze[2][2] = {};
    double layerBox[2] = {};
    uint64_t composeFrames = 0;
    bool layerHelmetLogged = false, layerGradeLogged = false;
    int captures = 0;
    ULONGLONG lastCapture = 0;
    bool failureLogged = false;
    // Frame generation on this D3D12 composition (layer/framegen_d3d12/): each output image's eyes as replay_compose
    // composed them (by its index), the image it last composed, and the one this frame submitted with its frame
    // (endFrames).
    struct FgEyes {
        float outerTan[2][4] = {};
        float focusTan[2][4] = {};
        float rotation[2][9] = {};
        float feather = 0;
        bool focus = false;
    };
    std::vector<FgEyes> fgEyes;
    uint32_t fgLast = UINT32_MAX, fgSubmitted = UINT32_MAX;
    uint64_t fgSubmittedFrame = 0;
    // wmr fixed output (experiment.fixedOutput; layer/fixed_output.cpp). v4Upscaled: this frame the game's eyes went into
    // our chain enlarged (nothing composed), for views4_submit; fixedGameRect: the game's eye rects as it last submitted
    // them (0 wide: none yet, its image's halves); fixedDrawn: the rects that upscale drew; fixedLast: what last went out
    // on our chain, resubmitted on a frame nothing was drawn into it; fixedWhy: why this frame wasn't composed (the log).
    // The counts go to the log when the chain or the session ends.
    bool v4Upscaled = false, fixedLastValid = false;
    XrRect2Di fixedGameRect[2] = {};
    XrRect2Di fixedDrawn[2] = {};
    XrCompositionLayerProjectionView fixedLast[2] = {};
    const char* fixedWhy = nullptr;
    uint64_t fixedUpscaled = 0, fixedResubmitted = 0, fixedGameChain = 0;
};

// views4 composition for a D3D11 game (experiment.views4ComposeD3D11; ACC): its eye swapchains each hold its whole
// target, all four views in eye columns, so at xrEndFrame the layer composes both eyes from the image the
// projection layer's first view shows into a double-wide output of its own, at the runtime's native eye size,
// and submits that in its place. The game's image was released before xrEndFrame. Some runtimes (Varjo's) share a
// released image with their compositor, so reading it at xrEndFrame gives black or stale texels (issue 61; LMU's
// fix was its own eye images): with copy_at_release (Varjo's runtime, or set in the ini) each chain the layer reads
// is copied at its release into a texture of the layer's own (Chain::held), and every read takes that copy
// (v4d3d11_image).
struct V4D3D11 {
    std::mutex mutex;
    D3D11Compositor compositor;  // on the session's device (sessionGraphics)
    struct Chain {
        int64_t format = 0;
        std::vector<ID3D11Texture2D*> images;
        uint32_t acquired = 0;  // the image last acquired (released by the time of xrEndFrame)
        // copy_at_release: the image as the game last released it. `read`: the layer has read this chain, so its
        // releases are copied (chains the layer never reads cost nothing).
        Microsoft::WRL::ComPtr<ID3D11Texture2D> held;
        bool read = false;
    };
    std::map<XrSwapchain, Chain> chains;  // the game's
    XrSwapchain outChain = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> outImages;
    PendingImage outPending, focusPending;  // each chain's image left acquired by a timed-out wait
    // Frame generation (layer/framegen/): the output's and the focus layer's images last released, and the formats
    // their chains were made with (UINT32_MAX: none since the chain was made).
    uint32_t outLast = UINT32_MAX, focusLast = UINT32_MAX;
    int64_t outFormat = 0, focusFormat = 0;
    // wmr fixed output on this path (views4_d3d11.cpp v4d3d11_fixed_upscale; issue 32): the views last submitted on our
    // chain (composed or the game's eyes enlarged), sent again when a frame has neither, so the runtime never gets the
    // game's chain after ours; and the frames each way, for the log.
    XrCompositionLayerProjectionView fixedLast[2] = {};
    bool fixedLastValid = false;
    uint64_t fixedUpscaled = 0, fixedResubmitted = 0, fixedGameChain = 0;
    // ... and the last composition's outer views' tangents (EyeComposition::outerTan) and its frame (endFrames): the
    // extrapolation's motion map takes the outer views' vectors through them.
    float fgOuterTan[2][4] = {};
    float fgFocusTan[2][4] = {}, fgRotation[2][9] = {}, fgFeather = 0;
    uint64_t fgComposedFrame = 0;
    // Frame generation's UI mask for the composed frame (adapter.h qvfr_ui_mask) and each eye's views in it.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> fgUiMask;
    float fgOuterSource[2][4] = {};
    float fgFocusSource[2][4] = {};
    uint32_t outW = 0, outH = 0;  // one eye's size in it
    OutputDensity outDensity;     // its scale of the native eye; grown live (v4d3d11_resources)
    // A chain replaced by a larger one: destroyed once the runtime is surely done with its last image.
    XrSwapchain retiredChain = XR_NULL_HANDLE;
    int retiredFrames = 0;  // compositions left before it goes
    bool growFailed = false;  // a larger chain failed: the output keeps the size it has
    bool failed = false;          // no compositor or output chain: views 0-1 as they are
    // experiment.focusLayer: the focus views' own swapchain (kHelmetLayerFormat, alpha the feather), eye e from
    // x = e x focusW; made at the first frame with four views, the size of the game's view images.
    XrSwapchain focusChain = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> focusImages;
    uint32_t focusW = 0, focusH = 0;
    bool focusFailed = false;  // its swapchain failed: composed as without focus_layer
    // Native quad views with the FOV crop (v4d3d11_pad_periphery): each eye's periphery as rendered copied texel for
    // texel into a chain of the game's format over the runtime's whole eye, black around it (eye e from x = e x padW),
    // since the runtime may draw views 0-1 over its eye whatever FOV they carry (issue 29). Made at the first such race
    // frame, again larger when a frame needs more (the old one destroyed a few frames later).
    // A fixed stereo FOV (pad_stereo_crop): the same for a frame without a focus atlas.
    XrSwapchain padChain = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> padImages;
    std::vector<ID3D11RenderTargetView*> padTargets;  // per image, made at its first use; owned
    int64_t padFormat = 0;
    uint32_t padW = 0, padH = 0;
    PendingImage padPending;
    XrSwapchain padRetired = XR_NULL_HANDLE;
    int padRetiredFrames = 0;
    bool padFailed = false;  // a chain, view or copy that can't be made: views 0-1 as rendered from then on
    // Colour correction can't grade the periphery's copy (an array or a view the compositor can't read): no colour
    // correction under native quad views from then on, so the focus views never differ from it.
    bool padGradeFailed = false;
    int padGradeRetry = 0;          // frames left before a failed graded copy is tried again (the focus views ungraded)
    bool padGradeLogged = false;    // that failure, logged once a session
    bool ownPeripheryFailLogged = false;  // focus_layer on eye columns: the periphery's own chain missing, once
    bool gradeLayerLogged = false;  // focus_layer without native quad views: "colour correction isn't applied", once
    // How the last race frame's colour correction went (the headset menu's Color page): 0 applied or off, 1 paused
    // (the periphery couldn't be graded this frame), 2 not available in this mode.
    std::atomic<int> gradeState = 0;
    uint64_t padded = 0;     // frames padded
    uint64_t paddedEyesOnly = 0;  // of them, frames without focus views (v4d3d11_pad_eyes)
    float loggedTexelsPerPixel = 0;    // the focus views' texels per display pixel last logged (sharpening)
    uint64_t layered = 0;      // frames submitted as two layers
    // Native quad views: race frames whose views 2-3 covered the runtime's focus views (FocusLayerPS's region), how
    // much of the focus box they showed (its area's share, summed, and the lowest), those whose image was drawn
    // smaller than its texels (larger than the focus chain), those not texel for texel (a turned focus camera), and
    // those without the runtime's focus views (the box alone, as before). Counted since the last note.
    uint64_t regionFrames = 0, regionScaled = 0, regionUnaligned = 0, regionNone = 0;
    double regionShareSum = 0, regionShareMin = 1;
    bool regionLogged = false;  // the first region frame's geometry logged
    bool helmetComposedLogged = false;
    bool padComposedLogged = false;  // focus_layer composed for pad_stereo_crop: said once
    uint64_t composed = 0, fallbacks = 0;
    const char* lastFallback = nullptr;
    // copy_at_release: copies taken, reads that had no fresh copy (the image read after its release, as before),
    // copies that failed; logged with the first copy and every kHeldNoteFrames reads.
    uint64_t heldCopies = 0, heldMisses = 0, heldFailed = 0;
    bool heldLogged = false;
};
// The game's swapchain images are tracked (V4D3D11::chains): to compose them, or to hand the game its own image
// (GameAdapter::qvfr_wants_game_image).
bool v4d3d11_tracks_chains();
// The game's image of `chain` to read at xrEndFrame (under v4d3d11.mutex): its copy taken at release
// (copy_at_release), else the image last acquired; null if unknown. Marks the chain read.
ID3D11Texture2D* v4d3d11_image(V4D3D11::Chain& chain);
// xrReleaseSwapchainImage of a game's chain (copy_at_release): copies the image released into the chain's own
// texture before the runtime gets it back, for a chain the layer read last frame.
void v4d3d11_hold_released(XrSwapchain swapchain);

// views4 debug: the focus region's outline drawn into each outer view (debug_border), on ACE's eye
// image just before ACE releases it. The chain is the one ACE's projection layer submits.
struct Views4Outline {
    std::mutex mutex;
    std::map<XrSwapchain, std::vector<ID3D12Resource*>> images;
    std::map<XrSwapchain, int64_t> formats;
    std::map<XrSwapchain, uint32_t> acquired;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrFovf fov[2] = {};  // last located, per eye
    bool fovValid = false;
    FocusOutline outline;
    bool ready = false, failed = false;
    float rgba[4] = {0, 1, 0, 1};
};

// views4 CPU cost of this layer's hot calls (the focus-cull measurement): each layer entry point
// in total, and the part spent below it (runtime, VectorXR), so the layer's own share is the
// difference. Logged every kCpuReportFrames xrEndFrames next to the views4 report.
struct CpuSpan {
    std::atomic<uint64_t> ticks{0}, maxTicks{0}, calls{0};
    void add(int64_t t) {
        const auto v = static_cast<uint64_t>(t);
        ticks.fetch_add(v, std::memory_order_relaxed);
        calls.fetch_add(1, std::memory_order_relaxed);
        for (uint64_t m = maxTicks.load(std::memory_order_relaxed); v > m && !maxTicks.compare_exchange_weak(m, v);) {
        }
    }
};

struct CpuTimes {
    CpuSpan endFrame, endFrameBelow, locate, locateBelow, compose;
    PFN_xrEndFrame realEndFrame = nullptr;
    PFN_xrLocateViews realLocateViews = nullptr;
    double msPerTick = 0;
};

inline constexpr uint64_t kCpuReportFrames = 900;

// views4 frame pacing (render thread): ACE's xrEndFrame-to-xrEndFrame interval, the time it spends in
// xrWaitFrame (the runtime holding it to the display) and the display period the runtime predicts.
// Logged with the CPU times as a "views4 pacing:" line: frames that miss their display slot wait a whole
// extra period, so the frame rate falls below the refresh even with headroom on average.
// The display period is the headset's steady one (pacing_waited): some runtimes (Varjo's) give a doubled period
// for a while when frames run late, running ACE at half rate; those frames are counted, not taken as the budget.
struct Pacing {
    std::vector<float> interval, wait;  // ms
    int64_t lastEnd = 0;
    double periodMs = 0;
    // pacing_waited's state: the shortest period over this run of waits and the one before (a refresh rate change
    // is taken within two runs).
    XrDuration shortestNs = 0, previousShortestNs = 0;
    uint64_t waits = 0;
    // Frames the runtime gave a period half again or more beyond the steady one, and the longest: this report
    // window's, and the whole session's (with all its frames).
    uint64_t slowFrames = 0, sessionSlowFrames = 0, sessionFrames = 0;
    SceneWindow scenes;  // only measured views4 submissions have scene evidence
    XrDuration slowestNs = 0;
};

// The pacing line, and resets: ACE's frame interval and its time in and outside xrWaitFrame (p50, p90),
// and how many frames took one display period, two, three or more (rounded to the nearest). Returns the
// mean frame interval (0 without frames).
// The latest report's numbers, for the launcher's Diagnostics pane (write_session_summary).
struct SessionSummary {
    double fps = 0, frameP50 = 0, frameP90 = 0, latePercent = 0, periodMs = 0;
    double halfRatePercent = 0;  // the session's frames the runtime ran ACE at a longer period than its refresh
    double cpuMs = -1, gpuMs = -1, gpuBusy = -1, cores = -1;  // the render thread's CPU and the whole GPU per frame
    std::vector<ThreadLoad> threads;
    double threadMs = -1;  // the busiest game thread's time per frame (its share of a core times the frame)
    double gpuGame = -1;   // the game's own share of the GPU, percent (-1 not known)
};

// A write queued for the ini worker (ini_write_later). MenuStep: a settings menu step, which writes every value the
// menu holds, so a newer step queued right behind an older one stands in for it (held keys don't queue for seconds).
enum class IniWrite { Once, MenuStep };

// The helmet's part of one composition (under quad.mutex; for the D3D11 compositor, under v4d3d11.mutex too), for
// either compositor: its pieces looked at, the visor's slide, and whether the pieces go into their own layer or
// (that layer failed) into the scene image over the whole eye. The built-in look draws its lip inside the
// rendered view.
struct V4Helmet {
    bool pieces = false, piecesInScene = false;
    double visorOffset = 0;
    float fullView[2][4] = {};  // each eye's uncropped view (the helmet layer covers both)
};

// Everything the live reload takes from the ini, read in one go (on the ini worker).
struct IniSnapshot {
    LiveSettings live;
    MenuValues menu;
    MenuPlacement menuPlacement;
    OsdPlacement osd;
    ClockPlacement clock;
    Hotkeys hotkeys;
    std::wstring restartKeys;
    // The loaded mods' own settings (mod_api/mod_loader.h loaded_mod_settings), by mod id: the headset menu's mod pages.
    std::vector<std::pair<std::wstring, mod_api::ModValues>> mods;
    uint64_t writesBefore = 0;  // ini_write_later's writes done before it was read (menu_values_changed)
    // The worker's key-by-key comparison with its last read (layer/ini_diff.h): no key outside frame generation's changed
    // (live_reload then re-applies frame generation alone), and the keys that did (its log line). False with nothing to
    // compare (the first read, a new ini) and when a read not yet applied had other keys changed.
    bool framegenOnly = false;
    std::string changedKeys;
};

// The ini worker: every read and write of the ini while the game runs, off the render thread (each
// Get/WritePrivateProfileString opens the file; a menu step wrote and re-read about a hundred keys, up to
// ~130 ms in xrEndFrame). It runs the queued writes (the menu's, the hotkeys'), then, every kLiveCheckMs or
// when woken, reads a snapshot when the ini's write time changed; live_reload applies the latest. Writes go
// through ini_put (only values that differ: each WritePrivateProfileString rewrites the whole ini, ~5 ms).
struct QueuedIniWrite {
    uint64_t number;  // ini_write_later's
    IniWrite kind;
    std::function<void()> write;
    uint64_t queuedMs = 0;  // GetTickCount64 when queued (a menu step's write waits kMenuWriteDebounceMs after the last)
};

struct IniWorker {
    std::mutex mutex;
    std::condition_variable wake, settled;
    std::deque<QueuedIniWrite> writes;
    std::wstring ini;     // the ini watched
    FILETIME written{};   // its write time when last read
    std::optional<IniSnapshot> ready;  // the latest read, not yet applied
    uint64_t requested = 0, done = 0;  // passes asked for (ini_worker_sync) and finished
    uint64_t writesQueued = 0, writesDone = 0;  // ini_write_later's writes, numbered from 1
    bool poke = false, started = false;
    bool flush = false;  // ini_worker_sync: the queued writes now, a menu step's debounce not waited out
};

// The settings menu's QVFR optimizer (quad/qvfr_optimizer.h; run below, after the overlay): the frames
// the overlay's measurement gives it while it runs (osd_measure).
struct Optimize {
    QvfrOptimizer optimizer;
    std::vector<OsdFrame> frames;  // since the last window
    int64_t nextWindow = 0;
    bool shown = false;  // the menu shows its detail (from the first run until the menu reopens)
    std::wstring note;   // why it did not start, shown instead of its own status
};

struct PadWatch {
    std::mutex mutex;
    std::condition_variable wake;
    std::thread thread;
    bool stop = false;
    Hotkeys bindings;              // a copy for the thread
    std::atomic<uint32_t> held{0};  // bit per HotkeyAction
    // Left running at exit (no xrDestroySession), the thread would end the process in std::terminate. At a
    // process exit it has already ended, perhaps holding `mutex`: detached, not locked or joined.
    ~PadWatch() {
        if (processTerminating.load()) {
            if (thread.joinable())
                thread.detach();
            return;
        }
        {
            std::lock_guard guard(mutex);
            stop = true;
        }
        wake.notify_all();
        if (thread.joinable())
            thread.join();
    }
};

// ---- Settings menu ---------------------------------------------------------------------------
// In the headset (settings_menu.h): its hotkeys (above; Ctrl+Alt+arrows by default), or a controller's left
// stick click (open, close) and right stick (select, change). Changes are written to the ini the
// layer reloads from and to the launcher's (SIM_QVFR_SETTINGS), so they apply as the launcher's do.
// Shown as a head-locked quad layer on top of whatever this layer submits, where the launcher's
// Headset menu pane places it ([menu], live); hidden kMenuHideMs after the last input.
struct Menu {
    SettingsMenu model;
    bool visible = false, dirty = true, failed = false, uploaded = false;
    int64_t hideAt = 0;  // QPC
    std::wstring settingsIni;
    XrSpace view = XR_NULL_HANDLE;
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<void*> images;  // the session API's textures
    PendingImage pending;       // chain's image left acquired by a timed-out wait
    std::unique_ptr<PanelUpload> upload;
    XrCompositionLayerQuad layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    int heldKey = -1;  // keyboard repeat: the held arrow (index into kMenuKeys)
    int64_t keyRepeat = 0;
    int stickDir = -1;  // controller repeat: the held stick direction
    int64_t stickRepeat = 0;
    bool togglePrevious = false;
    bool hotkeyTogglePrevious = false;  // the open/close hotkey, held at the last frame
    bool profileLogged = false;
    uint64_t lastWrite = 0;  // ini_write_later's number for the latest step
};

inline constexpr int64_t kMenuHideMs = 6000, kRepeatDelayMs = 400, kRepeatMs = 90;
// With the performance overlay on, the menu stays this long after the last press: a step, then its frame times.
inline constexpr int64_t kMenuHideOverlayMs = 15000;

// ---- Performance overlay ---------------------------------------------------------------------
// [osd] (quad/osd.h): a head-locked card where the launcher's Headset menu pane or the menu places it, redrawn every kOsdDrawMs from the
// frames since the last draw. The numbers are gathered on the frame thread; the card is drawn on a
// worker (GDI takes milliseconds) and uploaded at a later frame. Ctrl+Alt+P while ACE has focus turns it on and off, written to the ini
// the layer reloads from and to the launcher's, as the launcher's Headset menu pane does.
// ACE's frame: xrEndFrame to xrEndFrame; its CPU time: the cycles the thread calling xrEndFrame ran
// between the two (ACE's render thread; time it spends blocked is not counted); its GPU time: the
// views4 GPU frame timer (probe/gpu_frame_timer.h), started when the card first shows.
// Look to show (quad/look_to_show.h): a card's reveal and the pixels its fades upload. On the frame thread; the
// drawing's pixels kept at full opacity (`full`, shared with the fade's worker), the swapchain's at `uploadedLevel`.
struct CardLook {
    LookState state;
    std::shared_ptr<const std::vector<uint32_t>> full;
    uint64_t fullGen = 0, uploadedGen = 0;  // the drawing `full` is, and the one the swapchain holds
    double uploadedLevel = 1;
    std::future<std::vector<uint32_t>> fading;  // `full` at fadingLevel, on a worker
    double fadingLevel = 1;
    uint64_t fadingGen = 0;
    // With XR_KHR_composition_layer_color_scale_bias on the instance: the opacity as the layer's colour scale instead.
    XrCompositionLayerColorScaleBiasKHR scaleBias{XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
};

struct Osd {
    OsdPlacement placement;  // [osd] when last read
    bool read = false, failed = false, uploaded = false, hotkeyHeld = false;
    XrSpace view = XR_NULL_HANDLE;
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<void*> images;  // the session API's textures
    PendingImage pending;       // chain's image left acquired by a timed-out wait (the notice's and the card's)
    std::unique_ptr<PanelUpload> upload;
    XrCompositionLayerQuad layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    std::atomic<int64_t> periodNs{0};  // the display's, from xrWaitFrame (any thread)
    // On the thread calling xrEndFrame.
    int64_t lastEnd = 0;
    DWORD thread = 0;
    uint64_t lastCycles = 0;
    int64_t tscStartQpc = 0;
    uint64_t tscStart = 0;
    double cyclesPerMs = 0;  // the TSC's rate, measured against QPC
    XrTime lastDisplay = 0;        // the previous frame's display time (xrEndFrame's displayTime)
    std::vector<OsdFrame> frames;  // since the last draw
    std::deque<OsdFrame> history;  // the graph: the last kOsdHistory frames
    int64_t nextDraw = 0;
    uint64_t gazeQueries = 0, gazeTracked = 0;  // at the last draw
    uint64_t runtimeGazeMoves = 0;  // nativeQuad.gazeMoves at the last draw
    int64_t runtimeGazeMoved = 0;   // QPC of the last draw that saw the runtime move its focus views
    std::future<std::vector<uint32_t>> drawing;  // the card being drawn
    IDXGIAdapter3* adapter = nullptr;
    // xrWaitFrame's last return (the render thread's work for the frame runs from it to xrEndFrame).
    int64_t waitReturnQpc = 0;
    uint64_t waitReturnCycles = 0;
    DWORD waitThread = 0;
    double waitMs = -1;
    OsdSummary shown;  // the card's numbers at its last draw (for the log)
    bool shownValid = false;
    std::unique_ptr<PanelUpload> compactUpload;  // [osd] style=compact: its smaller image, into the same swapchain
    CardLook look;
    // Look to show: the latest eye gaze in head space (x right, y up, -z ahead), after the gaze filter and dead-zone,
    // and its QPC (0: none yet). Written where the focus takes its gaze (views.cpp pick_gaze), read at xrEndFrame.
    std::atomic<float> lookGazeX{0}, lookGazeY{0}, lookGazeZ{-1};
    std::atomic<int64_t> lookGazeQpc{0};
    // The game enabled XR_KHR_composition_layer_color_scale_bias (xrCreateInstance): the fades as the layer's colour scale.
    bool colorScaleBias = false;
    bool lookPathLogged = false;
};

// ---- Clock -----------------------------------------------------------------------------------
// [clock] (quad/osd.h): the local time on a small head-locked card of its own, placed as the overlay's card. Redrawn
// (on a worker, like the overlay's card) when the minute turns over.
struct Clock {
    ClockPlacement placement;  // [clock] when last read
    bool read = false, failed = false, uploaded = false;
    XrSpace view = XR_NULL_HANDLE;
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<void*> images;  // the session API's textures
    PendingImage pending;       // chain's image left acquired by a timed-out wait
    std::unique_ptr<PanelUpload> upload;
    XrCompositionLayerQuad layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    std::wstring shown;  // the time on the card (or being drawn)
    std::future<std::vector<uint32_t>> drawing;
    bool hotkeyHeld = false;  // the clock hotkey (HotkeyAction::Clock) held at the last frame
    CardLook look;
};

// A notice in the performance overlay's card, for the first kNoticeMs of the session's frames, when the layer
// could not do what it was asked: views4 refused, an ACE build it does not know (the game updated). Without
// it the game would just look as it always does, and nothing would say why. Straight ahead, a little low.
struct Notice {
    std::wstring title;
    std::vector<std::wstring> lines;
    int64_t until = 0;  // set at its first frame
    int64_t durationMs = 0;  // how long it shows (0: kNoticeMs)
    bool uploaded = false;
};

// The capture's start and end in the headset: the settings menu's panel shows for a few seconds with a line
// under its title (with QVFR; with mode=off only the log says).
struct ProfileNotice {
    CpuCaptureGate capture;
    int64_t until = 0;
    bool wasRunning = false;
};

// Native quad views (quad/native_quad.h, native_quad.cpp; [experiment] native_quad_views=1): the runtime's quad view
// support and whether this session uses it. When the instance has the extension, `next`'s BeginSession, LocateViews,
// GetVisibilityMaskKHR and EndFrame are this file's wrappers, which call the functions kept here.
struct NativeQuad {
    std::atomic<bool> extension = false;  // XR_VARJO_quad_views enabled on the game's instance
    std::atomic<bool> foveated = false;   // XR_VARJO_foveated_rendering too: the runtime moves views 2-3 with the eyes
    std::atomic<bool> active = false;     // this session was begun as PRIMARY_QUAD_VARJO
    // The runtime's focus region's share of the left eye's tangent span, across and up/down (0: not located yet).
    std::atomic<float> regionShareX = 0, regionShareY = 0;
    // The gaze as the runtime's foveated rendering has it (foveated): the direction through the middle of its views 2-3
    // in the space and at the time of the last quad xrLocateViews, a fallback for the eye gaze extension (on Pimax's
    // runtime it can give no samples while the runtime's own foveation tracks). Under gazeMutex.
    std::mutex gazeMutex;
    XrVector3f gaze{0, 0, -1};
    XrSpace gazeSpace = XR_NULL_HANDLE;
    XrTime gazeTime = 0;
    float lastCentre[2] = {};  // view 2's FOV centre (tangents), to count the frames the runtime moved it
    uint64_t gazeFrames = 0, gazeMoves = 0;
    bool usedRuntimeGaze = false;  // logged once, the first time it stood in
    PFN_xrEnumerateViewConfigurations EnumerateViewConfigurations = nullptr;
    PFN_xrBeginSession BeginSession = nullptr;
    PFN_xrLocateViews LocateViews = nullptr;
    PFN_xrGetVisibilityMaskKHR GetVisibilityMaskKHR = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
    // Counted on the render thread (EndFrame): frames submitted with the focus views as views 2-3, with copies of
    // the eyes there (no focus views that frame), and projection layers left out (neither two nor four views).
    uint64_t focusFrames = 0, copyFrames = 0, refusedLayers = 0;
    bool loggedFirstFocus = false, loggedFirstCopy = false;
    // The runtime's focus views (2-3) as located, the last few display times': each eye's region in its own frame
    // (quad/native_quad.h FocusRegion: tangents left, right, up, down). Views 2-3 are submitted over them
    // (runtime_focus_regions). Under regionMutex.
    struct Located {
        XrTime time = 0;
        float tan[2][4] = {};
        float eyeTan[2][4] = {};  // the runtime's eyes (views 0-1) as located: tangents left, right, up, down
        bool valid = false;
    };
    std::mutex regionMutex;
    Located located[8];
    uint32_t locatedNext = 0;
    bool loggedRegions = false;  // the first located regions' sizes, logged and written to runtime.ini
    bool loggedTurned = false;   // a focus view turned against its eye: its bounding box used, logged once
    // Render thread: copy frames whose copies were cut to the runtime's focus views; frames that took the latest
    // located views (none at their display time).
    uint64_t croppedFrames = 0, regionMisses = 0;
    // Render thread: frames whose views 0-1 reached the runtime narrower than its located eyes (the FOV crop, where
    // nothing padded them out: native_quad.h eye_pad_image), logged at the first and counted for the session's end.
    uint64_t narrowFrames = 0;
    bool loggedNarrow = false;
};

// The globals (globals.cpp).
extern Dispatch next;
extern NativeQuad nativeQuad;
extern std::mutex chainMutex;
extern std::map<XrSwapchain, std::pair<uint32_t, uint32_t>> chainSizes;
extern Experiment experiment;
extern games::GameAdapter* game;
// The game's focus views drawn by its adapter at the D3D12 level (quad/focus_images.h; ACE's replay), or null.
inline FocusImages* focus_images() { return game ? game->focus_images() : nullptr; }
// Its start from the launch's settings (session.cpp); the early steps take it without the device and queue.
FocusImagesStart focus_images_start(ID3D12Device* device, ID3D12CommandQueue* queue);
extern bool focusLogged;
extern HelmetSettings helmetSettings;
extern Live live;
extern Gaze gaze;
extern HeadSpaces headSpaces;
extern GazeThread gazeThread;
extern GazeHold gazeHold;
extern Quad quad;
extern SessionGraphics sessionGraphics;
extern V4D3D11 v4d3d11;
extern Views4Outline v4outline;
extern uint64_t endFrames;
// measure=1 without the four views (baseline): the game's projection swapchain, recorded at xrEndFrame, whose image
// release ends the GPU frame timer's frame (gpu_frame_timing=1).
extern std::atomic<XrSwapchain> measuredEyeChain;
extern uint64_t locates;
extern CpuTimes cpu;
extern Pacing pacing;
extern SessionSummary summary;
// The settings' generation for the session record's stints (quad/session_stint.h): live_reload counts a change of a
// setting that changes the picture or its cost; the report windows of an older one end its stint.
extern std::atomic<uint32_t> stintGeneration;
extern std::string layersBelow;
extern IDXGIAdapter3* vramAdapter;
extern bool visibilityMaskLogged;
extern bool views4RectsLogged;
extern bool v4EyesOnlyLogged;
extern IniWorker iniWorker;
extern Optimize optimize;
extern Hotkeys hotkeys;
extern PadWatch padWatch;
extern Menu menu;
extern Osd osd;
extern Clock clockCard;
extern Notice notice;
extern bool visorHotkeyHeld;
extern bool cpuProfileHotkeyHeld;
extern bool frameCaptureHotkeyHeld;
extern int frameCensusCapture;  // frames left whose eye images the draw census hotkey asked for (frame_census_take_capture)
extern int frameCensusBurst;    // [experiment] replay_census_burst: consecutive frames saved per press (1-8)
extern ProfileNotice profileNotice;
extern std::atomic<int> loaderNegotiations;
extern std::atomic<bool> instanceReachedLayer;

}  // namespace simqvfr::layer
