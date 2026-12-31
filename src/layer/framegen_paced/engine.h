// The paced frame generator ([experiment] framegen_engine): Le Mans Ultimate's and Assetto Corsa's engine, beside
// layer/framegen.h's. Never both: a session that runs on this one has the other off.
//   2x         the game at half the headset's refresh, every other refresh a frame of ours: the game's last one moved on
//              along its motion vectors (warp.h) to the moment it is shown, and drawn from where the eyes are then, so the
//              near things (the cockpit) move with the head in every refresh. It keeps that frame's orientation: the
//              runtime turns it with the head. The other layers are shown again as they are.
//   automatic  2x only while the game cannot hold the full refresh (automatic.h), else nothing is generated.
//   copy       pacing only, the generated frame is the last one again (framegen_mode=copy).
//   picture perfect  (framegen_mode=interpolate, live) 2x with the generated frame between the game's last two instead of
//              past the last one: each frame is shown first moved back half a step along its own vectors, then as it is
//              a refresh later. Nothing is guessed ahead, at the price of one refresh.
//
// The session runs on a D3D11 device and a thread of ours. SteamVR holds the GPU work of a session's device until the last
// frame sent is about to be shown, so with the game's own device the runtime has room for about one refresh of GPU work
// between two frames. The runtime therefore gets our device (xrCreateSession), everything above textures of the game's
// device in place of the swapchains' images (shared_devices.h), and the frame calls are answered here: xrWaitFrame holds
// the game to its pace (pace.h), xrEndFrame hands the frame over. The presenter sends the runtime a frame in every refresh.
//
// Hooked in below everything else of the layer's (hooks.cpp: the dispatch to the runtime), so the composed output, the
// overlay and the menu go through it as the game's own images do. Settled when a session starts. Turned off later, the
// presenter shows the game's frames as they are.
//
// 2x starts once the vectors arrive and stops when they stay away (a menu, loading), so the game then runs at its own
// rate. A single frame without them (a camera jump) is shown again.
//
// Ported from AMS2 QVFR (src/proxy/framegen.h), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <cstdint>
#include <functional>

#include "xr.h"

namespace simqvfr::layer::framegen_paced {

// The runtime's functions.
struct Api {
    PFN_xrWaitFrame wait = nullptr;
    PFN_xrBeginFrame begin = nullptr;
    PFN_xrEndFrame end = nullptr;
    PFN_xrEnumerateSwapchainImages images = nullptr;
    PFN_xrAcquireSwapchainImage acquire = nullptr;
    PFN_xrWaitSwapchainImage waitImage = nullptr;
    PFN_xrReleaseSwapchainImage release = nullptr;
    PFN_xrCreateSession createSession = nullptr;
    PFN_xrCreateSwapchain createSwapchain = nullptr;
    PFN_xrDestroySwapchain destroySwapchain = nullptr;
    PFN_xrDestroySpace destroySpace = nullptr;
    PFN_xrLocateViews locateViews = nullptr;  // without it a generated frame keeps the eye's place of the game's
    // XR_FB_display_refresh_rate, only where the game enabled it: the display's rate, a change of refresh confirmed.
    PFN_xrGetDisplayRefreshRateFB displayRate = nullptr;

    bool complete() const {
        return wait && begin && end && images && acquire && waitImage && release && createSession && createSwapchain &&
               destroySwapchain && destroySpace;
    }
};

struct Settings {
    bool on = false;         // [experiment] framegen
    bool warps = true;       // framegen_mode is not copy
    bool interpolate = false;  // framegen_mode=interpolate (Picture Perfect): see below
    bool automatic = false;  // framegen_automatic
    int belowPercent = 95, headroomPercent = 25;
    // The picture's parts, on in play: the optical flow, the sharp reads, the eyes' own move.
    bool flow = true, sharp = true, head = true;
};

// Why the game runs at its own rate (None: 2x is on).
enum class Block {
    None,
    Off,        // turned off live
    NoSharing,  // the graphics driver cannot give the session a device of its own
    Starting,   // the session has no complete frame yet
    Failed,     // the runtime did not give a frame call back: off until the game restarts
    Broken,     // the generated frames could not be drawn: off until the game restarts
    NoImage,    // no composed eyes: a menu, loading
    NoVectors,  // composed eyes without motion vectors
    FullRate,   // automatic: the game holds the refresh
};
struct Guards {
    bool wanted = false;
    bool sharing = true;  // the session could run on our device
    bool started = false, failed = false;
    bool warps = false;  // the conditions below count
    bool broken = false, image = true, vectors = true, fullRate = false;
};
Block decide(const Guards& g);
const char* block_text(Block b);  // for the log
Block block_now();                // what the last frame of the game was decided by

void set_api(const Api& api);            // a new instance
void set_settings(const Settings& now);  // any thread; live

// The calls from above (hooks.cpp). The ones that return false go to the runtime as they are.
//
// The session with our device in place of the game's. False, with the reason: not made, the caller makes its own.
bool create_session(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session, const char*& why);
bool owns(XrSession session);            // the session runs on our device
void session_begun(XrSession session);   // after xrBeginSession: the presenter starts
void session_ending(XrSession session);  // before xrEndSession: no call of the presenter's stays in the runtime
void session_gone();                     // before the session and its spaces go
void session_released();                 // after the runtime's session went: our device too
// The frame calls, only with owns. The wait may come from another thread than the rest.
XrResult wait_frame(XrSession session, XrFrameState* state);
XrResult begin_frame(XrSession session);
XrResult end_frame(XrSession session, const XrFrameEndInfo* info);
bool create_swapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain, XrResult& result);
bool destroy_swapchain(XrSwapchain chain, XrResult& result);
bool enumerate_images(XrSwapchain chain, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* images,
                      XrResult& result);
bool acquire_image(XrSwapchain chain, uint32_t* index, XrResult& result);
bool wait_image(XrSwapchain chain, XrResult& result);
bool release_image(XrSwapchain chain, XrResult& result);
bool destroy_space(XrSpace space);  // true: it goes once no frame uses it

// Frames the headset gets for one frame of the game: 2 with 2x on, else 1.
int frames_per_game_frame();
// Since the start: the game's frames, and the refreshes that showed something new.
void totals(uint64_t& game, uint64_t& shown);
// The last measured GPU time of a generated frame (ms, -1 none yet), the refresh (ms, 0 not known yet).
void timings(double& generatedGpuMs, double& refreshMs);
// The textures of the generated picture now, in bytes (the stand-in images not counted).
uint64_t picture_bytes();
// The instance's xrGetDisplayRefreshRateFB, where the game enabled XR_FB_display_refresh_rate (null: not); before the
// session.
void set_display_rate(PFN_xrGetDisplayRefreshRateFB get);
// For the tests: lasting refresh changes a fresh pace was started for; the watch left out (the engine before it).
uint64_t refresh_restarts_for_tests();
void refresh_watch_off_for_tests(bool off);
// For the tests: called in the game's xrEndFrame between taking its frame's slots and handing it to the presenter.
void set_end_frame_hold_for_tests(std::function<void()> hold);
void set_end_frame_shift_off_for_tests(bool off);  // (the control: that frame keeps the old pace's slots)

}  // namespace simqvfr::layer::framegen_paced
