// The OpenXR layer's internal header (src/layer/): the state, the configuration, and every function one
// of the layer's files calls in another, including the hooked layer* entry points. The tests include it.
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "games/game.h"
#include "input/hotkeys.h"
#include "quad/compositor.h"
#include "quad/eye_off.h"
#include "quad/helmet.h"
#include "quad/osd.h"
#include "quad/session_graphics.h"
#include "quad/settings_menu.h"
#include "quad/showcase.h"
#include "xr.h"
#include "layer/state.h"
#include "layer/config.h"

namespace simqvfr::layer {

// gaze_actions.cpp
bool gaze_skips_space(XrSpace space, XrTime time);
XrResult XRAPI_CALL layerCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo* info, XrSpace* space);
XrResult XRAPI_CALL layerDestroySpace(XrSpace space);
XrVector3f rotate(const XrQuaternionf& q, const XrVector3f& v);
void gaze_init(XrInstance instance, bool extensionEnabled = true);
// At xrCreateSession: the session's focus state reset, and the system's eye gaze support logged (with the extension).
void gaze_session_created(XrInstance instance, XrSystemId system);
std::string path_name(XrInstance instance, XrPath path);
XrResult XRAPI_CALL layerSuggestInteractionProfileBindings(XrInstance instance,
                                                          const XrInteractionProfileSuggestedBinding* suggested);
XrResult XRAPI_CALL layerAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo* info);
void gaze_attach_alone(XrSession session);
XrResult XRAPI_CALL layerPollEvent(XrInstance instance, XrEventDataBuffer* event);
// The sessions alive and attached, for the interaction profile changes layerPollEvent lets through (xrCreateSession,
// xrDestroySession, a successful xrAttachSessionActionSets by the game or gaze_attach_alone).
void profile_events_session_created(XrSession session);
void profile_events_session_destroyed(XrSession session);
void profile_events_attached(XrSession session);

// gaze_sync.cpp
XrResult XRAPI_CALL layerSyncActions(XrSession session, const XrActionsSyncInfo* info);
XrResult XRAPI_CALL layerCreateActionSet(XrInstance instance, const XrActionSetCreateInfo* info, XrActionSet* set);
XrResult XRAPI_CALL layerDestroyActionSet(XrActionSet set);
// Whether the layer has to sync actions itself at `now` (qpc_now): the game never did this session, or it stopped.
// Under gaze.mutex.
bool layer_syncs_actions(int64_t now);
// The layer's sync before a lookup of the gaze action's `space` at `time`, when one is due. Takes gaze.syncMutex and
// gaze.mutex itself, the runtime's calls outside gaze.mutex. `view`: a VIEW space, for the lookup before the sync.
struct LookupSync {
    bool synced = false, focused = false, compared = false;
    bool wantsHead = false;  // sync_after_lookup needs the gaze eye-in-head
    double atMs = 0;
    GazeLook before;
};
LookupSync sync_before_lookup(XrSession session, XrSpace space, XrSpace view, XrTime time, SyncBy by);
// What that lookup gave: tracked or not, and eye-in-head (`head` null: not looked up). Under gaze.mutex.
void sync_after_lookup(const LookupSync& sync, bool tracked, const XrVector3f* head);
void sync_for_menu(XrSession session);  // the settings menu's, unless the gaze lookups see to it
void gaze_sync_reset();                 // a new session or instance. Under gaze.syncMutex and gaze.mutex
void gaze_sync_report(double seconds);

// gaze.cpp
bool gaze_direction(XrSession session, XrSpace base, XrTime time, XrVector3f& direction);
void gaze_thread_stop();
bool gaze_now(XrSession session, XrSpace base, XrTime time, XrVector3f& direction);
// The held gaze through the noise-adaptive dead-zone (quad/gaze_steady.h); `head` the head's orientation in the gaze's
// space. Returns the zone's width in degrees (0: not tracked).
double steady_gaze(bool tracked, XrVector3f& direction, const XrQuaternionf& head);
void gaze_hold_report();
void gaze_thread_report(double seconds);
// What the last gaze_now (render thread) did, for the gaze trace: the path, and the result's space, display time, age.
struct GazeNowInfo {
    char via = '-';  // 'T': the gaze thread's result, 'D': looked up directly, '-': not called
    bool ok = false;
    XrSpace resultBase = XR_NULL_HANDLE;
    XrTime resultTime = 0;
    XrVector3f direction{0, 0, -1};
};
const GazeNowInfo& gaze_now_info();

// gaze_trace.cpp ([experiment] gaze_trace=1): a per-frame record of the gaze.
struct GazeTraceFrame {
    int site = 0;  // 0: views4, 1: stereo (the adapter's QVFR), 2: the API path
    XrSpace space = XR_NULL_HANDLE;
    XrTime time = 0;
    XrQuaternionf head{0, 0, 0, 1};  // the eyes' middle orientation in `space`
    char source = 'C';               // R runtime focus region, E eye gaze extension, N runtime gaze, C none (fixed box)
    bool regionHave = false, regionExact = false;
    float regionTan[2][2] = {};      // the runtime focus regions' centres (tangents), each eye
    bool runtimeOk = false;          // the runtime's gaze (native quad, foveated) at this time and space
    XrVector3f runtimeDir{0, 0, -1};
    XrVector3f raw{0, 0, -1}, held{0, 0, -1};  // before and after the dead-zone
    double zoneDeg = 0;                         // the dead-zone's width (noise-adaptive)
    bool holdMoved = false;
    bool gazing = false;
    double distance = 0;
    bool fromGame = false;
    float tan[2][2] = {};
    bool valid[2] = {};
};
bool gaze_trace_on();
void gaze_trace_frame(GazeTraceFrame& frame);
// From the gaze thread or the direct lookup: 'T' or 'D', the lookup in the game's space; then (the thread) the same gaze
// in a VIEW space of the trace's own (ok false: none), the lookup's time and the gap since the thread's last.
void gaze_trace_lookup(char path, XrSpace base, XrTime time, XrResult result, XrSpaceLocationFlags flags,
                       const XrQuaternionf& orientation, double ms);
void gaze_trace_view(XrTime time, XrResult result, XrSpaceLocationFlags flags, const XrQuaternionf& orientation);
void gaze_trace_session_ended();
// An event of the gaze filter's (gaze.cpp) in the trace: E rows, and the trace's own log lines.
void gaze_trace_note(const char* what, const char* detail);

// quad_state.cpp
SessionGraphics session_graphics_now();
HelmetPieceSet& helmet_set();
bool views4_outline_on();
void views4_outline_draw(XrSwapchain swapchain);
void quad_fail(const char* why);
bool sampled(uint64_t count);
// An image of the layer's own swapchain `chain` to write: the next one acquired (or the one a timed-out wait left
// acquired, `pending`) and waited for, up to `tries` waits of `timeout` each (`stage`: the hang watch's name for the
// wait, or null). XR_SUCCESS: `index` is ready; release it after. XR_TIMEOUT_EXPIRED: still acquired and not waited for:
// don't release it (OpenXR), the next call waits on it again. A failure code: the acquire's or the wait's.
XrResult acquire_wait(XrSwapchain chain, PendingImage& pending, XrDuration timeout, int tries, uint32_t& index,
                      const char* stage = nullptr);

// reports.cpp
int64_t qpc_now();
XrResult XRAPI_CALL timedEndFrameBelow(XrSession session, const XrFrameEndInfo* info);
XrResult XRAPI_CALL timedLocateViewsBelow(XrSession session, const XrViewLocateInfo* info, XrViewState* state,
                                          uint32_t capacity, uint32_t* countOutput, XrView* views);
double report_pacing();
XrDuration pacing_waited(XrDuration predicted);
void report_load(double frameMs);
// Swapchains the game destroyed off its frame thread (GameAdapter::defer_swapchain_destroy), destroyed now: at
// xrEndFrame (on the frame thread) and before the session goes.
void deferred_destroys_flush(const char* where);
void deferred_destroys_frame_thread(DWORD thread);
void report_cpu_times();
bool is_game_process();

// session.cpp
XrResult XRAPI_CALL layerEnumerateViewConfigurationViews(XrInstance instance, XrSystemId system,
                                                         XrViewConfigurationType type, uint32_t capacity,
                                                         uint32_t* countOutput, XrViewConfigurationView* views);
XrResult XRAPI_CALL layerCreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session);
XrResult XRAPI_CALL layerDestroySession(XrSession session);
XrResult XRAPI_CALL layerWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state);
XrResult XRAPI_CALL layerBeginFrame(XrSession session, const XrFrameBeginInfo* info);
XrResult XRAPI_CALL layerBeginSession(XrSession session, const XrSessionBeginInfo* info);
XrResult XRAPI_CALL layerEndSession(XrSession session);
// The session's state, from layerPollEvent: the hang watch stands down once the session is ending (session.cpp).
void hang_watch_session_state(XrSession session, XrSessionState state);
void turbo_frame_ended();  // the game's xrEndFrame (layerEndFrame): turbo's frame generator count
// Every game frame (layerEndFrame): every 30th, video memory against its budget and the GPU's clocks and load, logged
// every 900 frames with the views4 lines (reports.cpp, "gpu watch:").
void gpu_watch_frame();
void gpu_watch_stop();  // xrDestroySession: the clocks' thread ended
// The GPU watch's latest video memory sample (every 30th frame): this process's use and budget, what it has in system
// memory (MB), and how long ago it was taken (ms). False: none yet.
bool gpu_watch_vram_latest(double& usedMb, double& budgetMb, double& systemMb, double& msAgo);
// Frame generation 2x (layer/framegen.h, framegen/; [experiment] framegen=1).
// framegen_keep: the frame views4_submit is about to submit kept, to be shown again (true: kept);
// framegen_real_ended: the runtime's xrEndFrame for it returned `result`.
bool framegen_keep(const XrFrameEndInfo* submitted);
void framegen_real_ended(XrResult result, XrTime displayTime, bool kept);
// The game's xrWaitFrame, when armed: the slot between filled, then the game's own wait (`result`, held `waitMs` in
// all). False: not armed, the caller waits as without it.
bool framegen_wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, bool vectorXr,
                   XrResult& result, double& waitMs);
// The game's xrBeginFrame succeeded: armed, the runtime's wait for the slot after starts on the layer's worker.
void framegen_began(XrSession session);
void framegen_session_ended(XrSession session);
void framegen_session_destroyed();
void framegen_swapchain_destroyed(XrSwapchain chain);
void framegen_space_destroyed(XrSpace space);
XrResult XRAPI_CALL layerCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain);
XrResult XRAPI_CALL layerEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t capacity, uint32_t* countOutput,
                                                  XrSwapchainImageBaseHeader* images);
XrResult XRAPI_CALL layerAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* info,
                                               uint32_t* index);
XrResult XRAPI_CALL layerDestroySwapchain(XrSwapchain swapchain);

// helmet_layer.cpp
void helmet_layer_release();

// views4.cpp (under quad.mutex; quad/output_density.h)
XrExtent2Di views4_output_extent(const OutputDensity& d);
// A new output chain's size for `d`: the launch focus density or what the last compositions wanted, if more.
// `slicesAllowed` (the D3D11 chain): each eye in a slice of its own where two don't fit side by side (d.slices).
void views4_output_chain(OutputDensity& d, bool slicesAllowed = false);
// focus_layer's deferred output chain (Quad::outDeferred), made now (under quad.mutex). False: it failed (logged); the
// frame then goes out as ACE drew it.
bool quad_output_chain();
// After a composition: the next one's scale from what its eyes wanted (views4_helmet_eye); `who` names the path in the log.
void views4_output_density(OutputDensity& d, const char* who);

// fixed_output.cpp (wmr fixed output, quad/fixed_output.h; under quad.mutex unless said)
// At xrCreateSession: experiment.fixedOutput for the runtime named `runtimeName` ([experiment] wmr_fixed_output), logged.
void fixed_output_for_runtime(const std::string& runtimeName);
// Decide once per session whether stereo projection views must use the FOV returned by xrLocateViews.
bool fixed_stereo_fov(XrInstance instance, XrSystemId system, const std::string& name);
// Check whether this frame needs padding to cover the full stereo FOV. Caller holds quad.mutex.
bool pad_stereo_crop();
// replay_compose with nothing composed this frame (`why`, for the log), in ACE's xrReleaseSwapchainImage: ACE's eyes
// enlarged over the whole recommended eye of our output chain. True: drawn (quad.v4Upscaled, for views4_submit).
bool fixed_output_upscale_eyes(const char* why);
// views4_submit, ACE's projection layer `proj` (`views` its copy) not composed this frame: `views` set to go out on our
// chain (this frame's enlarged eyes, or our chain's last image again); false: nothing of ours yet, ACE's own chain goes
// out (logged). Notes ACE's rects for the next upscale.
bool fixed_output_submit(const XrCompositionLayerProjection* proj,
                         std::vector<XrCompositionLayerProjectionView>& views);
// A composed frame: ACE's eye rects in `proj` kept for the next upscale, and what went out on our chain (`views`, both
// eyes) kept for a frame nothing is drawn into it.
void fixed_output_composed(const XrCompositionLayerProjection* proj, const XrCompositionLayerProjectionView* views);
// The adopted chain or the session gone: the counts logged, the state cleared.
void fixed_output_reset();

// helmet_layer.cpp
void log_helmet_light();
V4Helmet views4_helmet_start(const HelmetSettings& helmet);
// `out`: the output's density (its scale this frame; the eye's wish added); `focusTexels`: the focus view's width in
// its source, texels (0: unknown, the output's scale not measured from this eye).
void views4_helmet_eye(const HelmetSettings& helmet, V4Helmet& h, int e, EyeComposition& c, XrFovf& submitFov,
                       XrExtent2Di& extent, OutputDensity& out, double focusTexels);
void views4_helmet_layer(const HelmetSettings& helmet, const V4Helmet& h, const EyeComposition (&eyes)[2],
                         ID3D11Texture2D* views11);
void views4_helmet_submit(XrSession session, int layer, XrCompositionLayerQuad (&quads)[kHelmetQuadsMax], int& count,
                          int& after);

// views4.cpp
XrResult XRAPI_CALL layerReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* info);

// captures.cpp
bool quad_capture_due();
void views4_capture(ID3D12Resource* views, ID3D12Resource* output);
// The draw census hotkey's capture (development builds): ACE's eye image, the focus views and the composed output, all
// of each (both eyes), as frame `index` of a burst (v4censNN-hhmmss-fK-*.png).
// focus_layer's measuring capture (captures.cpp): the periphery as submitted and the focus image, named by frame.
void focus_layer_capture(ID3D12Resource* periphery, ID3D12Resource* focus, D3D12_RESOURCE_STATES focusState,
                         unsigned long long frame);
void views4_census_capture(ID3D12Resource* views, ID3D12Resource* focus, D3D12_RESOURCE_STATES focusState,
                           ID3D12Resource* output, int index);

// visibility_mask.cpp
XrResult XRAPI_CALL layerGetVisibilityMaskKHR(XrSession session, XrViewConfigurationType type, uint32_t viewIndex,
                                              XrVisibilityMaskTypeKHR maskType, XrVisibilityMaskKHR* mask);

// views.cpp
void log_submitted_fov(uint32_t eye, const XrFovf& submitted, const XrFovf& composed);

// views4.cpp
XrResult views4_submit(XrSession session, const XrFrameEndInfo* info);

// views4_d3d11.cpp (v4d3d11_tracks_chains: state.h)
// The game's image (eye columns: the whole target in the first eye's swapchain) to the game's adapter, with each
// view's rect in it (GameAdapter::qvfr_game_image), before anything composes it.
void v4d3d11_game_image(const XrCompositionLayerProjection* proj, const Views4Layout& layout);
// Composes both eyes of `proj` into the D3D11 output chain and points `copy` at it; false: nothing changed. With
// focus_layer (`focus` given): the periphery in `copy`, the focus views' layer in `focus`, `*layered` true.
// Native quad views with the FOV crop, a frame with the game's own views 0-1: padded out to the runtime's eyes (`copy`
// pointed at the pad chain). A fixed stereo FOV (pad_stereo_crop): the same. False: `copy` as it was.
bool v4d3d11_pad_eyes(XrSession session, std::vector<XrCompositionLayerProjectionView>& copy, XrTime displayTime);
// Frame generation: the image `chain` last showed (the output, focus layer or one of the game's chains) and its chain's
// format. False: unknown.
bool v4d3d11_submitted_image(XrSwapchain chain, ID3D11Texture2D** image, int64_t* format);
// Frame generation's extrapolation: `chain` is the composed output and this frame (endFrames) was composed into it: its
// eyes' outer views' tangents (EyeComposition::outerTan: left, right, up, down). False: not composed this frame.
// The last composition's per-eye geometry (EyeComposition's): the outer views' tangents, the focus views' tangents in
// their own frames, the eye's frame -> the focus view's turn (row-major), the feather; `focus` false: no focus views.
struct ComposedEyes {
    float outerTan[2][4] = {};
    float focusTan[2][4] = {};
    float rotation[2][9] = {};
    float feather = 0;
    bool focus = false;
    // The game's UI mask for the frame (adapter.h qvfr_ui_mask: R8, 1 - the UI's coverage, laid out as the views'
    // atlas; null: none) and each eye's outer and focus view in it (u0, v0, du, dv). Held by the composition's state.
    ID3D11Texture2D* uiMask = nullptr;
    float outerSource[2][4] = {};
    float focusSource[2][4] = {};
};
bool v4d3d11_composed_eyes(XrSwapchain chain, ComposedEyes& eyes);
// Frame generation warping in place: the composed output chain's next image acquired (its last released, frame N's,
// is never the next in a round robin of two or more), and released. Null: not that chain, an image already out, a
// chain of one image, or the wait timed out (the image then stays out for the next composition's wait).
ID3D11Texture2D* v4d3d11_framegen_acquire(XrSwapchain chain);
ID3D11Texture2D* v4d3d11_framegen_acquire_any(XrSwapchain chain);
void v4d3d11_framegen_release(XrSwapchain chain);
// The composed output chain's index of `image` (-1: not one of its images; the copy below: the image it holds).
int v4d3d11_out_index(ID3D11Texture2D* image);
// Frame generation on a runtime that shares a released swapchain image with its compositor (Varjo's: read after its
// release it comes back black): the D3D11 output's and focus layer's images copied just before their release, and
// v4d3d11_submitted_image gives the copy. framegen_copy_for_runtime decides it at xrCreateSession ([experiment]
// framegen_copy_before_release: unset on for such a runtime, 1 / 0 forced) and says so; framegen_copy_before_release
// reads it. v4d3d11_framegen_copies: the copies taken and failed since the last call, and the bytes they hold;
// v4d3d11_framegen_copies_end: the copies let go (session end, under v4d3d11.mutex).
void framegen_copy_for_runtime(const std::string& runtime, bool sharesReleased);
bool framegen_copy_before_release();
void v4d3d11_framegen_copies(uint64_t& copies, uint64_t& failed, uint64_t& bytes);
void v4d3d11_framegen_copies_end();
// The output chain's image `index` released after a composition into it (under v4d3d11.mutex): copied first when
// framegen_copy_before_release, then released and marked the last (outLast).
void v4d3d11_release_output(uint32_t index);
// [experiment] framegen_mode, framegen_motion_limit, framegen_suppression, framegen_debug, framegen_reactive_threshold
// (layer/framegen_warp.h; the threshold also live: framegen_live_reactive), read
// at launch (config.cpp).
void framegen_configure(const wchar_t* ini);
// The performance overlay's frame generation figures since its last call (layer/overlay.cpp): the real frames and the
// generated ones the runtime took, per second over that window (measured: a missed slot shows as fewer), the copy and
// warp's GPU time per generated frame (ms, -1 unknown), the headset's refresh period (ms, from the slots' display
// times; 0 unknown). False: the layer's frame generation isn't generating (off, blocked, not started, or no generated
// frame in the window).
bool framegen_osd(double& realFps, double& totalFps, double& slotGpuMs, double& refreshMs);
// The frame capture hotkey with frame generation on: the last ~2 s of slots between (times, fraction, head, what each
// eye had) into the log. False: frame generation off.
// sweepCapture: framegen_sweep's own capture (the files tagged sweepK; a press with the sweep on: sweepK-key).
bool framegen_dump(bool sweepCapture = false);
// [experiment] framegen_sweep=1 (a test): each frame, the sweep's step and its capture when due (the frame thread).
void framegen_sweep_poll();
// framegen_sweep's headset label: its sequence (0 none yet; bumped each step), title and line.
unsigned framegen_sweep_label(std::wstring& title, std::wstring& line);
// [experiment] framegen_capture=1 (the glitch capture's images kept for framegen_dump).
bool framegen_capture_on();
// The game's xrWaitFrame returned to it (any path; frame generation's Automatic 2x measures its work from here).
void framegen_game_waited(int64_t predictedDisplayPeriod, double waitMs);
// The headset menu's frame generation settings, live: Automatic (else Fixed 2x), 2x below this share of the refresh, the
// headroom before the full rate again (percent).
void framegen_live_automatic(bool automatic, int belowPercent, int headroomPercent);
// [experiment] framegen re-read, live: 0 disarms frame generation (FramegenBlock::MenuOff; the headset menu's Mode Off),
// 1 arms it again. Nothing in a session launched with it off.
void framegen_live_on(bool on);
// [experiment] framegen_reactive_threshold (0-1, default 0.1; framegen_warp.h warp_reactive_weight) as the ini has it, and
// applied live (its own line when it changes).
float framegen_reactive_threshold_ini(const wchar_t* ini);
// [experiment] framegen_reactive_bits (warp_reactive_bits_of: -1 the threshold, 0 off, 1-255 the flags held) and
// framegen_debug_reactive (the flags tinted in the generated frames) as the ini has them; all three applied live.
int framegen_reactive_bits_ini(const wchar_t* ini);
bool framegen_debug_reactive_ini(const wchar_t* ini);
void framegen_live_reactive(float threshold, int bits, bool debugReactive);
// [experiment] framegen_glass_mode (0 warp, 1 hold, 2 two layers: run as 1; framegen_warp.h warp_glass_mode_of) and
// framegen_glass_threshold (warp_glass_threshold_of) as the ini has them; both applied live.
int framegen_glass_mode_ini(const wchar_t* ini);
float framegen_glass_threshold_ini(const wchar_t* ini);
void framegen_live_glass(int mode, float threshold);
// [experiment] framegen_head_removal (framegen_warp.h warp_head_removal_of: 0 off, 1 as made, 2-6 the check's other
// conventions) as the ini has it; applied live.
int framegen_head_removal_ini(const wchar_t* ini);
void framegen_live_head_removal(int mode);
// [experiment] framegen_warp_soft_blend (1 frame N's pixel blended in where the gather is unsettled / disoccluded, 0 not)
// as the ini has it; applied live.
bool framegen_soft_blend_ini(const wchar_t* ini);
void framegen_live_soft_blend(bool on);
// [experiment] framegen_disocclusion_bg (1 disoccluded pixels keep background read(p), 0 blend to read(q)) as the ini
// has it; applied live.
bool framegen_disocclusion_bg_ini(const wchar_t* ini);
void framegen_live_disocclusion_bg(bool on);
// [experiment] framegen_mode (extrapolate | interpolate | copy; framegen_warp.h FramegenMode) as the ini has it;
// applied live, resetting interpolation history on mode switch.
int framegen_mode_ini(const wchar_t* ini);
void framegen_live_mode(int mode);
// Whether the active frame generation backend supports Picture Perfect (bidirectional interpolation).
bool framegen_supports_interpolate();
// Offline D3D11 WARP pixel-level test for Picture Perfect bidirectional interpolation (dist_ps + push_ps + interp_ps).
bool framegen_d3d11_interp_warp_selftest();
// The ini worker applied a re-read now (the framegen stall lines name it).
void framegen_note_ini_applied();
// The headset's refresh as frame generation last saw it (Hz; 0 not yet).
double framegen_refresh_hz();
int framegen_auto_below_percent();
// The overlay: 0 Fixed 2x (or off), 1 Automatic at 2x, 2 Automatic at the full rate.
int framegen_osd_mode();
bool v4d3d11_compose(XrSession session, const XrCompositionLayerProjection* proj,
                     std::vector<XrCompositionLayerProjectionView>& copy,
                     XrCompositionLayerProjectionView (*focus)[2] = nullptr, bool* layered = nullptr,
                     XrTime displayTime = 0);
// wmr fixed output: the D3D11 compositor made at the game's first colour swapchain (`format` its), before FOCUSED.
void v4d3d11_prepare(int64_t format);

// views.cpp
XrResult XRAPI_CALL layerLocateViews(XrSession session, const XrViewLocateInfo* info, XrViewState* state,
                                     uint32_t capacity, uint32_t* countOutput, XrView* views);

// live_ini.cpp
uint64_t ini_write_later(std::function<void()> write, IniWrite kind = IniWrite::Once);
void ini_worker_sync();
void live_reload();
// [experiment] size_sweep=<seconds per step> (development builds; quad/size_sweep.h): the key read again and the sweep
// reset at each xrCreateSession; stepped after live_reload once the session composes (frame.cpp).
void size_sweep_session_start();
void size_sweep_tick();
// At xrDestroySession: a sweep cut short puts the launch's values back and the density override off.
void size_sweep_session_end();
// [launcher] language (lang.h) made current when it changed: at start-up (config), then on every ini worker pass.
void follow_language(const wchar_t* ini);
// How long the headset menu stays after the last press: kMenuHideOverlayMs with the performance overlay on, else
// kMenuHideMs (overlay.cpp).
int64_t menu_hide_ms();
// The menu's frame line from what the overlay shows (or how to see it), redrawing the menu when it changed (overlay.cpp).
void menu_frame_line();
// The session record's first stint: the settings the launch read, for live_reload to compare with (reports.cpp, once).
void stint_key_init();

// hotkey_watch.cpp
void pad_watch_ensure();
void pad_watch_stop();
void hotkeys_changed(const Hotkeys& h);
bool key_held(const KeyCombo& key);
bool pad_held(HotkeyAction action);
bool hotkey_held(HotkeyAction action);
// `action`'s key held whether or not the game's window is in front (frame generation's capture: the headset on, the
// game's window not always the foreground one); the second: whether the game's window is.
bool hotkey_held_anywhere(HotkeyAction action, bool& gameFocused);
std::wstring menu_hint();
std::wstring hotkey_footer(bool helmetOn);

// menu.cpp
int64_t qpc_ms(int64_t ms);
bool game_focused();
void menu_values_changed(const IniSnapshot& s);
void menu_placement_changed(const MenuPlacement& placement);
std::wstring game_settings_ini(const std::wstring& settings);
void menu_open(int64_t now);
void menu_press(MenuKey key, int64_t now);
const XrFrameEndInfo* menu_frame(XrSession session, const XrFrameEndInfo* info, XrFrameEndInfo& storage,
                                 std::vector<const XrCompositionLayerBaseHeader*>& layers);
void menu_shutdown();
// The A/B table's pixel rows (quad/showcase.h) for the menu's values, as the menu's pixel counts have them.
AbPixels ab_pixels(const MenuValues& values);

// session.cpp
// views4 asked for, the game's QVFR start refused it (xrCreateApiLayerInstance): views4 off and the game offered the
// native eye at xrEnumerateViewConfigurationViews; reports "Sim-QVFR is off" when the game's start didn't.
void qvfr_refused_at_start();

// overlay.cpp
// The menu's values from the latest live reload: the A/B table's pixel rows follow them.
void ab_values_changed(const MenuValues& values);
// VRAM: this process's use against its budget, logged with `when` (reports.cpp); the game's adapter, found once.
void log_vram(const char* when);
IDXGIAdapter3* vram_adapter();
void notice_set(std::wstring title, std::vector<std::wstring> lines);

bool notice_pending();
// A game's "Sim-QVFR is off" (games/qvfr_off.h): its notice set once, from the frame thread (menu_frame).
void notice_qvfr_off_poll();
// The glow study's step label (engine/dlss_views.h dlss_glow_study_label), when it changed.
void notice_glow_study_poll();
// framegen_sweep's step label (framegen_sweep_label), for a few seconds when it changed.
void notice_framegen_sweep_poll();
// A game's own short notice (games/game_notice.h: ACC's settings trace), the latest, when no notice of the layer's own holds.
void notice_game_poll();
// A game's test label (games/qvfr_off.h test_label_set: ACC's acc_rt_ab), from the frame thread.
void notice_game_test_poll();
// Game Lighting Enhancement on as saved but off for this run (the optical flow takes the cars' motion: engine/
// flow_cars.h): its notice once, at the first frame no other notice holds.
void notice_car_light_flow_poll();
void osd_waited(XrDuration period);
bool osd_shown(OsdSummary& out);
void osd_wait_returned(double waitMs);
// Turbo (layer/turbo.h): the runtime's wait held the game in xrBeginFrame for `heldMs` (`heldTicks` QPC ticks) after
// its xrWaitFrame returned at once: taken as the frame's wait, and out of its work.
void osd_wait_held(double heldMs, int64_t heldTicks);
void osd_measure(XrTime displayTime);  // xrEndFrame's: the frame's display time
void osd_placement_changed();
void osd_placement_changed(const OsdPlacement& placement);
const XrCompositionLayerBaseHeader* osd_frame(XrSession session, int64_t now);
void osd_shutdown();
void clock_placement_changed(const ClockPlacement& placement);
const XrCompositionLayerBaseHeader* clock_frame(XrSession session);  // the clock's card while it is on
void clock_shutdown();

// optimizer.cpp
void optimize_tick(int64_t now);
void frame_capture_poll();
// views.cpp (development builds): the self-test's fixed head pose ([experiment] dev_pose*, live).
void dev_pose_set(bool on, float yawDeg, float pitchDeg);
// True for the next replay_census_burst frames after the draw census hotkey (replay_census_hotkey): the composed frame
// saves ACE's eye image, the focus views and the output, both eyes. `index` is the frame's place in the burst.
bool frame_census_take_capture(int& index);
void frame_census_set_burst(int frames);
void cpu_profile_poll();

// frame.cpp
XrResult XRAPI_CALL layerEndFrame(XrSession session, const XrFrameEndInfo* info);
XrResult end_frame(XrSession session, const XrFrameEndInfo* frameInfo);

// offered_quad.cpp: quad views offered to a game (GameFeatures::quadViewsOffer) on a runtime without them; the game's
// quad view session translated into a stereo one at this layer's top edge.
struct OfferedQuad {
    bool offered = false;  // the game has the feature (the launcher listed the extension in this launch's manifest)
    bool active = false;   // the game enabled XR_VARJO_quad_views and this layer runs it (the runtime doesn't offer it)
    std::atomic<bool> session{false};  // the game began a PRIMARY_QUAD_VARJO session
    uint32_t eyeW = 0, eyeH = 0, focusW = 0, focusH = 0;  // the sizes offered for views 0-1 and 2-3
};
extern OfferedQuad offeredQuad;
// At xrCreateApiLayerInstance: `names` the game's extensions, less XR_VARJO_quad_views when this layer takes it (the game
// enabled it, has the feature, the runtime doesn't offer it: `runtimeOffers` false). True when taken.
bool offered_quad_take(const games::GameInfo& game, bool runtimeOffers, const XrInstanceCreateInfo& info,
                       std::vector<const char*>& names);
// After the instance exists: the runtime's view configuration calls loaded (the wrappers need them).
void offered_quad_install(XrInstance instance, PFN_xrGetInstanceProcAddr gipa);
// layerGetInstanceProcAddr, first: the translating wrapper for `name` when the layer runs the game's quad views.
bool offered_quad_intercept(const char* name, PFN_xrVoidFunction* function);
// At xrDestroySession: the counts logged, the state reset.
void offered_quad_session_ended();

// native_quad.cpp (quad/native_quad.h): the runtime composes quad views ([experiment] native_quad_views=1).
enum class QuadOffer { Yes, No, Unknown };
// Whether the runtime lists extension `name` (XR_VARJO_quad_views, XR_VARJO_foveated_rendering); Unknown with a layer
// between this one and it (or no answer).
QuadOffer extension_offered(PFN_xrGetInstanceProcAddr gipa, bool runtimeBelow, const char* name);
// The gaze from the runtime's foveated rendering (NativeQuad::gaze) for a xrLocateViews in `space` at `time`; false
// without it (no quad view session, no foveated rendering, another call).
bool runtime_gaze(XrSpace space, XrTime time, XrVector3f& direction);
// A quad view session: the runtime's focus views (2-3) as located for `time`, each eye's region in that eye's frame
// (tangents left, right, up, down); the latest located when none was for `time` (`exact` false). False: none located
// (no quad view session, or before its first locate). Views 2-3 go to the runtime over exactly these.
bool runtime_focus_regions(XrTime time, float (&tan)[2][4], bool* exact = nullptr);
// A quad view session: the runtime's eyes (views 0-1) as located for `time` (the latest located when none was), each
// eye's FOV in tangents (left, right, up, down). Views 0-1 go to the runtime over at least these (native_quad.h
// eye_union): it may draw them over its own eyes whatever FOV they carry. False: none located.
bool runtime_eye_tangents(XrTime time, float (&tan)[2][4]);
// With the extension on the instance (nativeQuad.extension): the wrappers into `next`, after it is loaded.
void native_quad_install(XrInstance instance, PFN_xrGetInstanceProcAddr gipa);
// At xrCreateSession: whether the session will be begun as a quad view one (the system has it, the run wants it).
void native_quad_plan(XrInstance instance, XrSystemId system);
// At xrDestroySession: the session's counts logged, the state reset.
void native_quad_session_ended();
// The part of the focus box the headset shows, to the game (GameAdapter::qvfr_set_focus_visible): under native quad
// views with fixed foveation, the runtime's focus region within a box larger than it; else all of it. At the region's
// first locate and at every live change of the box.
void native_quad_focus_visible();
// menu.cpp: the runtime's focus region (percent of the eye, the left eye's) known at its first locate: a Road focus
// preset set before it was (road_focus_capped) is capped to it, in the run's ini and the player's; the live reload
// resizes the box, the launcher follows the ini.
void road_focus_region_known(int regionWidth, int regionHeight);

// eye_off.cpp (quad/eye_off.h): one eye off at the runtime's xrEndFrame. Installed into `next` before native quad
// views' wrappers, so it is the last of the layer's before the runtime.
void eye_off_install();
// submit_trace.cpp (quad/submit_trace.h): the frame as it is handed down, logged per new shape, and the motion
// compensators in the process. Installed into `next` before eye off's wrapper: the very last of the layer's.
void submit_trace_install();
// A reference space the game created (the others the trace sees are the layer's own).
void submit_trace_game_space(XrSpace space);
void submit_trace_session_ended();
// At xrDestroySession: its black image released, the counts logged.
void eye_off_session_ended();

// xr_layer.cpp
XrResult XRAPI_CALL layerGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);
XrResult XRAPI_CALL layerCreateApiLayerInstance(const XrInstanceCreateInfo* info,
                                                const XrApiLayerCreateInfo* layerInfo, XrInstance* instance);

}  // namespace simqvfr::layer
