// The paced frame generator on Direct3D 12 ([experiment] framegen_engine_d3d12=paced; off by default): the D3D11 engine's
// rules (layer/framegen_paced/engine.h) for a D3D12 game whose mod opts in (SqvfrMod::framegen_paced_d3d12). Stage 1a:
// the game at half the headset's refresh, each of its frames shown twice (a copy), every refresh a frame of ours.
//
// The runtime gets the game's device with a DIRECT queue of ours (high priority) in the session binding: our copies and
// the runtime's own work on that queue never wait for the game's queue, and the game's queue never waits for ours (the
// stage 0 probe measured both runtimes: tools/framegen_queue_probe). Everything above draws into stand-ins (committed
// textures on the same device) in place of the swapchains' images; a presenter thread of ours copies the newest finished
// one into the runtime's images on our queue and ends every refresh's frame. The game's queue gets one Signal per frame
// (its xrEndFrame), nothing else.
//
// Who calls what: the game's xrWaitFrame (any thread) is held to its pace (layer/framegen_paced/pace.h); its xrBeginFrame
// holds until each swapchain has a stand-in free; its image calls never hold; its xrEndFrame hands the frame over. The
// presenter calls xrBeginFrame, xrLocateViews, the image calls on the runtime's images and xrEndFrame; a helper of its
// own calls xrWaitFrame (layer/framegen_paced/early_wait.h). Lock order: the layer's own locks before this engine's, never
// the other way; the presenter holds none across a runtime call, a fence wait or ExecuteCommandLists.
//
// A runtime that refuses our queue in the binding keeps today's engine (layer/framegen.h's) for the session, with a log
// line. Not enough graphics memory for the stand-ins: a message, and no frame generation.
//
// Ported from AMS2 QVFR (src/proxy/framegen.h), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <cstdint>
#include <functional>

#include "xr.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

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
    PFN_xrEnumerateViewConfigurationViews viewConfigurationViews = nullptr;  // the memory check's sizes
    PFN_xrLocateViews locateViews = nullptr;  // the eyes' own move in a generated picture (null: not moved)
    // XR_FB_display_refresh_rate, only where the game enabled it: the display's rate, a change of refresh confirmed.
    PFN_xrGetDisplayRefreshRateFB displayRate = nullptr;

    bool complete() const {
        return wait && begin && end && images && acquire && waitImage && release && createSession && createSwapchain &&
               destroySwapchain && destroySpace;
    }
};

struct Settings {
    bool on = false;     // [experiment] framegen, live
    bool trace = false;  // [experiment] framegen_paced_trace=1: a line for each refresh of a frame with a picture (off)
    // [experiment] framegen_automatic, framegen_auto_below_percent, framegen_auto_headroom_percent, live: the D3D11
    // engine's Automatic (layer/framegen_paced/automatic.h), with generated pictures only.
    bool automatic = false;
    int belowPercent = 95, headroomPercent = 25;
};

// Why the game runs at its own rate (None: each frame of the game shown twice).
enum class Block {
    None,
    Off,        // turned off live
    Starting,   // the session has no complete frame yet
    Failed,     // the runtime did not give a frame call back: off until the game restarts
    NoMemory,   // not enough graphics memory for the stand-ins
    Broken,     // generated pictures can't be made (an exception, or a warp fault): off until the game restarts
    NoImage,    // generated pictures without composed eyes (a menu, loading)
    NoVectors,  // ... composed eyes without the mod's motion vectors
    FullRate,   // automatic: the game holds the refresh
};
// `warps`: generated pictures are asked for (framegen_paced_picture=paced, framegen_mode not copy); only then do the
// picture's conditions count, as on D3D11 (copies are asked for on purpose and stay at 2x).
struct Guards {
    bool wanted = false, failed = false, memory = true, started = false;
    bool warps = false, broken = false, image = true, vectors = true, fullRate = false;
};
Block decide(const Guards& g);
const char* block_text(Block b);  // for the log

// Defects planted by the tests (tests/framegen_paced_d3d12_presenter_test.cpp) to prove each check can fail. All off in
// play; nothing outside the tests sets them.
struct Faults {
    bool beginBeforeWait = false;   // the presenter begins a frame before its xrWaitFrame returned
    bool sharedRecord = false;      // xrWaitFrame writes the frame's record where xrEndFrame reads it, unqueued
    bool noReadCheck = false;       // a stand-in is handed out before our copy out of it is done
    bool holdInImageWait = false;   // the hold for a free stand-in inside xrWaitSwapchainImage, as on D3D11
    bool gameWaits = false;         // the game's queue waits on the GPU for our copy (D3D11's game_waits)
    bool skipBarrier = false;       // a runtime image is released in COPY_DEST
    bool joinForever = false;       // the end of a session waits for the presenter without a limit
    bool blankUntilCopied = false;  // the probe's rule: no new copy done, the frame ends without a picture
    bool restartAbandoned = false;  // a second presenter started while the first is still stuck in the runtime
    bool handOutInFrame = false;    // a stand-in a frame still uses handed to the game at once
    bool releaseOnTimeout = false;  // a runtime image that timed out dropped, the others copied and released alone
    bool blankOnMissing = false;    // a layer on a swapchain never released blanks the whole frame
    bool buryAtOnce = false;        // a swapchain destroyed above destroyed below at once, frames or not
    bool selectIgnoresKey = false;  // the launch's choice without [experiment] framegen_engine_d3d12
    bool holdCopied = false;        // memory short: a stand-in held while its frame is shown, though already copied
    bool copyRedrawn = false;       // a stand-in copied whenever its content changed, though the game draws in it again
    bool keepOnEmpty = false;       // every frame without layers keeps the picture before, on purpose or not
    bool neverGiveUp = false;       // a runtime image that is never ready waited for half a refresh in every refresh
    bool imageWaitForever = false;  // the game's xrWaitSwapchainImage with no limit waits as long as a frame uses it
    bool throwInPicture = false;    // an exception raised inside the picture's lock at xrEndFrame (once)
    bool posesOfNewFrame = false;   // every refresh sends the newest frame's layers, whatever its images hold
    bool fractionTwice = false;     // a picture moved on by twice its share of the step
    bool keepWarpWhenOff = false;   // the warp's textures kept when the picture is turned off live
    bool moveWhenShort = false;     // frames moved on after memory went short
    bool releaseEarly = false;      // the picture's objects let go at the session's end before the game's queue is past them
    bool ignoreBroken = false;      // the picture's lock taken again after an exception in it
    bool moveAnyLate = false;       // a frame however far past its due slot still moved on
    bool oldEndWaits = false;       // every wait at the session's end with its own limit, one after the other
    bool unmarkedCalls = false;     // the presenter's calls into the runtime without the presenter's mark
    bool ignoreSizeChange = false;  // a frame of another view or eye size than the frame before moved on all the same
    bool standInsUnowned = false;   // stand-ins made outside our own scope (the multi-view service may take them as rooms)
    bool forgetKept = false;        // xrDestroyInstance after a kept session destroys the runtime's instance all the same
    bool noEndReset = false;        // the session's end's limit and keep not reset when the session begins again
    int makerHangMs = 0;            // the warp maker held so long (a driver hanging in its shader or pipeline creation)
    bool makerFailsOnce = false;    // the warp maker's first try fails
    bool noMakerRetry = false;      // a maker that failed never tried again
    bool makerWaitForever = false;  // the session's end waits for the warp maker without a limit
    bool ignoreAutomatic = false;   // Automatic never fed: always 2x (the engine before it)
    bool zeroGpuUnknown = false;    // a GPU time not known fed to Automatic as 0
    bool ownRateNever = false;      // missing inputs or a broken picture keep 2x (the engine before it)
    bool osdCountsRepeats = false;  // the overlay's total twice the game's frames, repeats counted as generated
    bool noRefreshRestart = false;  // a lasting change of the headset's refresh not seen (pace.h's period kept)
    bool naiveRestart = false;      // ... seen, a fresh pace without carrying the frames in flight over
    bool switchHoldsGame = false;   // at a live switch of framegen_mode the game's next frame held three frames' slots
    bool wholeRestarts = false;     // a lasting whole multiple of the period restarts without the runtime's word
    bool endFrameShiftOff = false;  // a frame taken before a restart and handed over after it keeps the old slots
    bool automaticKept = false;     // Automatic not started over at a fresh pace (left at the full rate)
    bool rateFromCopy = false;  // the runtime's display rate read from the presenter's copy of the calls (its start's)
    bool gpuIgnored = false;        // Automatic fed 1 ms of GPU whatever the game's GPU time
    bool beginHoldUncounted = false;   // the hold for a free stand-in counted as the game's CPU need
    bool imageHoldUncounted = false;   // ... the one in xrWaitSwapchainImage
    bool summedHolds = false;          // the need as the interval less every hold, whichever thread it fell on
    bool wallWaitWork = false;         // split: the waiting thread's wall time as its work, no floor by the holds
    bool noWaitCpu = false;            // split: the waiting thread's own work never known (no floor by its CPU time)
    bool destroyAfterTimeout = false;  // a swapchain destroyed below after our queue's wait ran out (still copying)
};
void set_faults(const Faults& f);

void set_api(const Api& api);            // a new instance
// The instance's xrGetDisplayRefreshRateFB, where the game enabled XR_FB_display_refresh_rate (null: not); before the
// session.
void set_display_rate(PFN_xrGetDisplayRefreshRateFB get);
// framegen_mode=copy at launch: the mod makes no vectors this launch (engine/framegen_wanted.h), for the log's reason.
void set_copy_at_launch(bool on);
void set_settings(const Settings& now);  // any thread; live

// The calls from above (hooks.cpp). The ones that return false go to the runtime as they are.
//
// The session with our queue in the binding. False, with the reason: not made, the caller makes its own (the game's
// binding, today's engine).
bool create_session(XrInstance instance, XrSystemId system, const XrSessionCreateInfo* info, XrSession* session,
                    const char*& why);
bool owns(XrSession session);
void session_begun(XrSession session);   // after xrBeginSession: the presenter starts
void session_ending(XrSession session);  // before xrEndSession: no call of the presenter's stays in the runtime
// Before the session and its spaces go. True: our queue still writes into the runtime's swapchain images (a card that
// hangs), so the runtime's session must not be destroyed: it is kept with ours.
bool session_gone();
// A runtime session was kept at its end (session_gone true), for the rest of the process: the runtime's instance is
// kept too, or it would take that session's images with it.
bool runtime_session_kept();
void session_released();                 // after the runtime's session went
XrResult wait_frame(XrSession session, XrFrameState* state);
XrResult begin_frame(XrSession session);
XrResult end_frame(XrSession session, const XrFrameEndInfo* info);
bool create_swapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain, XrResult& result);
bool destroy_swapchain(XrSwapchain chain, XrResult& result);
bool enumerate_images(XrSwapchain chain, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* images,
                      XrResult& result);
bool acquire_image(XrSwapchain chain, uint32_t* index, XrResult& result);
bool wait_image(XrSwapchain chain, XrDuration timeout, XrResult& result);
bool release_image(XrSwapchain chain, XrResult& result);
bool destroy_space(XrSpace space);  // true: it goes once no frame uses it

// For the overlay and the menu: 2 while each frame of the game is shown twice, else 1; since the start the game's frames
// and the refreshes that showed something new; the refresh (ms, 0 not known yet).
int frames_per_game_frame();
void totals(uint64_t& game, uint64_t& shown);
// Since the start: the refreshes that showed a new picture, a frame of the game's or one generated (a repeat is not).
uint64_t pictures_shown();
double refresh_ms();
Block block_now();  // what the last frame of the game was decided by

// For the tests: the stand-in `index` of `chain` is free of our copies (its read fence is done); a frame still uses it;
// forget a presenter an earlier session left in the runtime (only one such session per process otherwise).
bool stand_in_read_done(XrSwapchain chain, uint32_t index);
bool stand_in_in_frame(XrSwapchain chain, uint32_t index);
void forget_abandoned_for_tests();
void hold_pictures_for_tests(bool on);  // the presenter keeps its frame, takes no new one (alive, as if stuck)
// Runtime swapchains destroyed while our copy into them was pending; those whose destroy was put off for it.
uint64_t destroyed_while_copying_for_tests();
uint64_t destroys_put_off_for_tests();
void stall_presenter_for_tests(int ms);  // the presenter's next refresh held so long after it took its frame
bool picture_lock_held_for_tests();     // the session's picture lock is held now (by nobody who will let it go)
bool picture_broken_for_tests();
uint64_t warp_bytes_for_tests();        // the warp's textures now
uint64_t released_while_busy_for_tests();
bool our_queue_for_tests(uint64_t& done, uint64_t& sent);  // our fence's completed value and the last one sent  // the picture let go at a session's end before the game's queue passed it
// A made-up card for the tests' memory checks: its budget and what else uses it, MB (0: the real card).
void set_memory_for_tests(double budgetMb, double usedMb);
// The game's GPU time for Automatic, ms (kGpuFromLoad: the GPU's load, as in play; kGpuUnknown: not known).
inline constexpr double kGpuFromLoad = -1, kGpuUnknown = -2;
void set_game_gpu_for_tests(double ms);
void set_begin_hold_for_tests(int ms);  // xrBeginFrame holds so long each frame, as for a stand-in that frees late
void set_image_hold_for_tests(int ms);  // xrWaitSwapchainImage holds so long, as for a stand-in a frame still uses
// For the tests: called in the game's xrEndFrame between taking its frame's slots and handing it to the presenter.
void set_end_frame_hold_for_tests(std::function<void()> hold);
uint64_t refresh_restarts_for_tests();  // lasting refresh changes the engine started a fresh pace for
// The reason now, as a frame of the game would set it (the same one again: its held line, once its second is over).
void reason_for_tests(Block b);
Faults faults();

}  // namespace simqvfr::layer::framegen_paced_d3d12
