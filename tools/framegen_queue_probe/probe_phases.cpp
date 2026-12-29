// The queue probe's phases (probe_phases.h): the frame threads and their runtime calls. What they record is summed
// up in probe_summary.cpp.
#include "probe_log.h"
#include "probe_orchestra.h"
#include "probe_run.h"

#include <algorithm>
#include <memory>
#include <thread>

namespace simqvfr::queue_probe {

void Run::error_once(const char* what, XrResult result) {
    if (!loggedError.exchange(true))
        logf("phase %c: %s failed: %s (logged once)", phase, what, xr.text(result).c_str());
}

namespace {

constexpr double kReadyTimeoutMs = 15000;
constexpr double kStoppingTimeoutMs = 3000;
constexpr double kJoinTimeoutMs = 3000;
constexpr double kPickBudget = 0.4;  // of a refresh: how long the presenter waits for the newest game frame
constexpr int kPeriodFrames = 20;    // empty frames that tell the refresh before the loads are calibrated

struct Colour {
    float red, green, blue;
};
constexpr Colour kPhaseColour[3] = {{0.10f, 0.25f, 0.85f}, {0.10f, 0.65f, 0.20f}, {0.90f, 0.50f, 0.05f}};

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = 0;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

Pattern pattern_for(const Run& run, uint64_t frame, uint32_t eye) {
    Pattern pattern;
    pattern.frame = static_cast<uint32_t>(frame);
    pattern.motion = static_cast<uint32_t>(run.phase == 'C' ? frame * 2 : frame);  // the same speed in every phase
    pattern.eye = eye;
    const Colour colour = kPhaseColour[run.phase - 'A'];
    pattern.red = colour.red;
    pattern.green = colour.green;
    pattern.blue = colour.blue;
    return pattern;
}

double display_ms(const Run& run, XrTime time, bool& have) {
    have = false;
    if (!run.xr.xrTimeToQpc) return 0;
    LARGE_INTEGER qpc = {};
    if (XR_FAILED(run.xr.xrTimeToQpc(run.xr.instance, time, &qpc))) return 0;
    have = true;
    return qpc_to_ms(qpc.QuadPart);
}

bool locate(Run& run, XrTime time, XrView (&views)[2]) {
    XrViewLocateInfo info = {XR_TYPE_VIEW_LOCATE_INFO};
    info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    info.displayTime = time;
    info.space = run.session.view();
    XrViewState state = {XR_TYPE_VIEW_STATE};
    uint32_t count = 0;
    views[0] = views[1] = {XR_TYPE_VIEW};
    const XrResult result = run.xr.xrLocateViews(run.session.get(), &info, &state, 2, &count, views);
    if (XR_FAILED(result)) run.error_once("xrLocateViews", result);
    return XR_SUCCEEDED(result) && count == 2;
}

// Acquire and wait for both eyes' images; their indices in index[]. If the second eye fails, the first eye's image
// (acquired and waited) is released again, so the chain is not left holding it.
bool acquire(Run& run, DisplayFrame& frame, uint32_t (&index)[2]) {
    for (uint32_t eye = 0; eye < 2; ++eye) {
        double start = now_ms();
        XrResult result = run.xr.xrAcquireSwapchainImage(run.session.eyes[eye].chain, nullptr, &index[eye]);
        frame.acquireMs += now_ms() - start;
        if (XR_SUCCEEDED(result)) {
            XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wait.timeout = XR_INFINITE_DURATION;
            start = now_ms();
            result = run.xr.xrWaitSwapchainImage(run.session.eyes[eye].chain, &wait);
            frame.imageWaitMs += now_ms() - start;
            if (XR_FAILED(result)) run.error_once("xrWaitSwapchainImage", result);
        } else {
            run.error_once("xrAcquireSwapchainImage", result);
        }
        if (XR_FAILED(result)) {
            if (eye == 1) run.xr.xrReleaseSwapchainImage(run.session.eyes[0].chain, nullptr);
            return false;
        }
    }
    return true;
}

void release(Run& run, DisplayFrame& frame) {
    frame.releaseStart = now_ms();
    for (uint32_t eye = 0; eye < 2; ++eye) {
        const XrResult result = run.xr.xrReleaseSwapchainImage(run.session.eyes[eye].chain, nullptr);
        if (XR_FAILED(result)) run.error_once("xrReleaseSwapchainImage", result);
    }
    frame.releaseEnd = now_ms();
}

void end_frame(Run& run, DisplayFrame& frame, const XrFrameState& state, const XrView (&views)[2], bool withLayer) {
    XrCompositionLayerProjectionView projected[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                     {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    for (uint32_t eye = 0; eye < 2; ++eye) {
        projected[eye].pose = views[eye].pose;
        projected[eye].fov = views[eye].fov;
        projected[eye].subImage.swapchain = run.session.eyes[eye].chain;
        projected[eye].subImage.imageRect.extent = {static_cast<int32_t>(run.session.eyes[eye].width),
                                                    static_cast<int32_t>(run.session.eyes[eye].height)};
    }
    XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    layer.space = run.session.view();
    layer.viewCount = 2;
    layer.views = projected;
    const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer)};
    XrFrameEndInfo info = {XR_TYPE_FRAME_END_INFO};
    info.displayTime = state.predictedDisplayTime;
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    info.layerCount = withLayer ? 1 : 0;
    info.layers = layers;
    frame.endStart = now_ms();
    const XrResult result = run.xr.xrEndFrame(run.session.get(), &info);
    frame.endResult = static_cast<int32_t>(result);
    frame.endEnd = now_ms();
    ++run.framesTried;
    run.shouldRender += frame.shouldRender ? 1 : 0;
    run.shown += withLayer ? 1 : 0;
    if (XR_SUCCEEDED(result))
        ++run.framesEnded;
    else
        run.error_once("xrEndFrame", result);
}

void keep(Run& run, const DisplayFrame& frame) {
    std::lock_guard<std::mutex> hold(run.recordLock);
    run.display.push_back(frame);
    if (frame.releaseEnd > 0) run.calls.push_back({frame.releaseStart, frame.releaseEnd});
    if (frame.endEnd > 0) run.calls.push_back({frame.endStart, frame.endEnd});
}

void keep_game(Run& run, Queue& queue) {
    std::vector<TimedWork> done;
    queue.collect(done);
    std::lock_guard<std::mutex> hold(run.recordLock);
    for (const TimedWork& work : done)
        run.game.push_back({work.tag, work.submitMs, work.gpuStartMs, work.gpuEndMs, work.timed});
}

bool begin_frame(Run& run, DisplayFrame& frame) {
    frame.beginStart = now_ms();
    const XrResult result = run.xr.xrBeginFrame(run.session.get(), nullptr);
    frame.beginEnd = now_ms();
    if (XR_FAILED(result)) {
        ++run.beginsFailed;
        run.error_once("xrBeginFrame", result);
    }
    return XR_SUCCEEDED(result);
}

void fill_wait(Run& run, DisplayFrame& frame, const WaitRecord& wait) {
    frame.waitStart = wait.start;
    frame.waitEnd = wait.end;
    frame.predictedNs = wait.state.predictedDisplayTime;
    frame.periodNs = wait.state.predictedDisplayPeriod;
    frame.shouldRender = wait.state.shouldRender == XR_TRUE;
    frame.displayMs = display_ms(run, wait.state.predictedDisplayTime, frame.haveDisplayMs);
    if (wait.state.predictedDisplayPeriod > 0)
        run.periodMs = static_cast<double>(wait.state.predictedDisplayPeriod) / 1e6;
}

bool wait_frame(Run& run, WaitRecord& wait) {
    wait.state = {XR_TYPE_FRAME_STATE};
    wait.start = now_ms();
    const XrResult result = run.xr.xrWaitFrame(run.session.get(), nullptr, &wait.state);
    wait.end = now_ms();
    if (XR_FAILED(result)) {
        run.error_once("xrWaitFrame", result);
        return false;
    }
    return true;
}

// Phase A: the normal loop, all on one thread, the game queue in the binding draws straight into the images.
void loop_a(Run& run) {
    run.waitThread = run.frameThread = run.gameThread = GetCurrentThreadId();
    uint64_t index = 0;
    while (!run.stop) {
        WaitRecord wait;
        if (!wait_frame(run, wait)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        DisplayFrame frame;
        frame.index = ++index;
        fill_wait(run, frame, wait);
        if (!begin_frame(run, frame)) {
            keep(run, frame);
            continue;
        }
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t image[2] = {};
        const bool draw =
            frame.shouldRender && locate(run, wait.state.predictedDisplayTime, views) && acquire(run, frame, image);
        if (draw) {
            ID3D12GraphicsCommandList* list = run.gpu.game().begin();
            if (list) {
                run.gpu.record_load(list, run.iterations);
                for (uint32_t eye = 0; eye < 2; ++eye) {
                    const Eye& target = run.session.eyes[eye];
                    run.gpu.record_pattern(list, target.targets[image[eye]], target.drawFormat, target.width,
                                           target.height, pattern_for(run, index, eye));
                }
                run.gpu.game().submit(index);
            }
            release(run, frame);
            frame.rendered = true;
            frame.gameFrame = index;
        }
        end_frame(run, frame, wait.state, views, draw);
        keep(run, frame);
        keep_game(run, run.gpu.game());
    }
}

// Phases B and C: xrWaitFrame on its own thread; each return is a tick for the game and a record for the presenter.
void loop_wait(Run& run) {
    run.waitThread = GetCurrentThreadId();
    while (!run.stop && !run.stopWaits) {
        if (run.paused) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        WaitRecord wait;
        if (!wait_frame(run, wait)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        {
            std::lock_guard<std::mutex> hold(run.waitLock);
            run.waits.push_back(wait);
            ++run.ticks;
        }
        run.waitReady.notify_all();
    }
    run.waitReady.notify_all();
}

// The game: one frame per tick (B) or every second tick (C), into a free slot, on the game queue; never a GPU wait.
void loop_game(Run& run) {
    run.gameThread = GetCurrentThreadId();
    uint64_t seenTick = 0, frameNumber = 0;
    double nextPausedMs = now_ms();
    while (!run.stop) {
        if (run.paused) {
            // The runtime's frame loop is paused: the game keeps its pace by the clock alone, the true baseline.
            const double wait = nextPausedMs - now_ms();
            if (wait > 0) std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>(wait * 1000)));
            nextPausedMs = std::max(nextPausedMs + run.periodMs.load(), now_ms());
        } else {
            std::unique_lock<std::mutex> hold(run.waitLock);
            run.waitReady.wait_for(hold, std::chrono::milliseconds(50),
                                   [&] { return run.ticks != seenTick || run.stop || run.paused; });
            if (run.ticks == seenTick) continue;
            seenTick = run.ticks;
            nextPausedMs = now_ms();
            if (run.phase == 'C' && seenTick % 2) continue;
        }
        int slot = -1;
        {
            std::lock_guard<std::mutex> hold(run.slotLock);
            slot = slot_for_game(run.slots, kSlots, run.newest);
            if (slot >= 0 && !slot_free_to_draw(run.slots[slot], run.gpu.own().completed())) {
                ++run.slotBusy;  // our copy out of it is not done: this game frame is skipped, never drawn over it
                slot = -1;
            }
            if (slot >= 0) run.slots[slot].writing = true;
        }
        if (slot < 0) continue;
        SlotState& target = run.slots[slot];
        SlotTextures& textures = run.textures[slot];
        ID3D12GraphicsCommandList* list = run.gpu.game().begin();
        if (!list) {
            std::lock_guard<std::mutex> hold(run.slotLock);
            target.writing = false;
            continue;
        }
        ++frameNumber;
        D3D12_RESOURCE_BARRIER to[2], back[2];
        for (uint32_t eye = 0; eye < 2; ++eye) {
            to[eye] =
                transition(textures.eye[eye].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
            back[eye] =
                transition(textures.eye[eye].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        }
        list->ResourceBarrier(2, to);
        run.gpu.record_load(list, run.iterations);
        for (uint32_t eye = 0; eye < 2; ++eye) {
            const Eye& eyeInfo = run.session.eyes[eye];
            run.gpu.record_pattern(list, textures.target[eye], eyeInfo.drawFormat, eyeInfo.width, eyeInfo.height,
                                   pattern_for(run, frameNumber, eye));
        }
        list->ResourceBarrier(2, back);
        const uint64_t fence = run.gpu.game().submit(frameNumber);
        {
            std::lock_guard<std::mutex> hold(run.slotLock);
            target.writing = false;
            if (fence) {
                target.frame = frameNumber;
                target.gameFence = fence;
                run.newest = slot;
            }
        }
        keep_game(run, run.gpu.game());
    }
}

// Which slot to show: the newest game frame if it is done within kPickBudget of a refresh, else the newest one that
// is done. The slot is marked in use before the wait, so the game can't take it while the presenter waits.
int pick(Run& run, uint64_t shownFrame, DisplayFrame& frame) {
    const double start = now_ms();
    int newest = -1;
    uint64_t fence = 0;
    {
        std::lock_guard<std::mutex> hold(run.slotLock);
        newest = run.newest;
        if (newest >= 0) {
            fence = run.slots[newest].gameFence;
            run.slots[newest].inUse = true;
        }
    }
    const bool done =
        newest >= 0 && run.gpu.game().wait_cpu(fence, static_cast<uint32_t>(run.periodMs.load() * kPickBudget));
    frame.newestSlot = newest;
    frame.newestDone = done;
    std::lock_guard<std::mutex> hold(run.slotLock);
    int slot = done ? newest : -1;
    if (!done) {
        if (newest >= 0) run.slots[newest].inUse = false;
        slot = slot_newest_done(run.slots, kSlots, run.gpu.game().completed());
    }
    if (slot >= 0) {
        run.slots[slot].inUse = true;
        frame.slot = slot;
        frame.gameFrame = run.slots[slot].frame;
        frame.repeated = frame.gameFrame == shownFrame;
    }
    frame.pickWaitMs = now_ms() - start;
    return slot;
}

void copy_slot(Run& run, int slot, const uint32_t (&image)[2], uint64_t tag) {
    SlotTextures& source = run.textures[slot];
    ID3D12GraphicsCommandList* list = run.gpu.own().begin();
    uint64_t fence = 0;
    if (list) {
        D3D12_RESOURCE_BARRIER to[4], back[4];
        for (uint32_t eye = 0; eye < 2; ++eye) {
            ID3D12Resource* target = run.session.eyes[eye].images[image[eye]];
            to[eye * 2] =
                transition(source.eye[eye].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            to[eye * 2 + 1] = transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
            back[eye * 2] =
                transition(source.eye[eye].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            back[eye * 2 + 1] = transition(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        list->ResourceBarrier(4, to);
        for (uint32_t eye = 0; eye < 2; ++eye) {
            D3D12_TEXTURE_COPY_LOCATION from = {}, into = {};
            from.pResource = source.eye[eye].Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            into.pResource = run.session.eyes[eye].images[image[eye]];
            into.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
        }
        list->ResourceBarrier(4, back);
        fence = run.gpu.own().submit(tag);
    }
    std::lock_guard<std::mutex> hold(run.slotLock);
    if (fence) run.slots[slot].readFence = fence;
    run.slots[slot].inUse = false;
}

// The presenter: every runtime call of a frame but xrWaitFrame, and the copy on our queue.
void loop_present(Run& run) {
    run.frameThread = GetCurrentThreadId();
    uint64_t shownFrame = 0;
    uint64_t index = 0;
    while (!run.stop) {
        WaitRecord wait;
        {
            std::unique_lock<std::mutex> hold(run.waitLock);
            run.waitReady.wait_for(hold, std::chrono::milliseconds(50), [&] { return !run.waits.empty() || run.stop; });
            if (run.waits.empty()) continue;
            wait = run.waits.front();
            run.waits.pop_front();
        }
        DisplayFrame frame;
        frame.index = ++index;
        fill_wait(run, frame, wait);
        if (!begin_frame(run, frame)) {
            keep(run, frame);
            continue;
        }
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t image[2] = {};
        bool shownNow = false;
        if (frame.shouldRender && locate(run, wait.state.predictedDisplayTime, views)) {
            const int slot = pick(run, shownFrame, frame);
            if (slot >= 0 && acquire(run, frame, image)) {
                copy_slot(run, slot, image, index);
                release(run, frame);
                shownFrame = frame.gameFrame;
                shownNow = true;
                frame.rendered = true;
            } else if (slot >= 0) {
                std::lock_guard<std::mutex> hold(run.slotLock);
                run.slots[slot].inUse = false;
            }
            frame.blank = !shownNow;
        }
        end_frame(run, frame, wait.state, views, shownNow);
        keep(run, frame);
        std::vector<TimedWork> copies;
        run.gpu.own().collect(copies);
        std::lock_guard<std::mutex> hold(run.recordLock);
        run.copies.insert(run.copies.end(), copies.begin(), copies.end());
    }
}

bool make_slots(Run& run) {
    for (SlotTextures& slot : run.textures) {
        for (uint32_t eye = 0; eye < 2; ++eye) {
            const Eye& info = run.session.eyes[eye];
            slot.eye[eye] = run.gpu.make_texture(info.width, info.height, info.imageFormat);
            if (!slot.eye[eye]) return false;
            slot.target[eye] = run.gpu.make_target(slot.eye[eye].Get(), info.drawFormat);
        }
    }
    return true;
}

// A thread that ends within a time limit or is left behind (a runtime stuck in a call).
struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);
    const char* name = "";

    template <typename F>
    void start(const char* label, F body) {
        name = label;
        auto flag = done;
        thread = std::thread([flag, body] {
            body();
            *flag = true;
        });
    }
    // False: it did not end in time and was left running.
    bool finish(double timeoutMs) {
        if (!thread.joinable()) return true;
        const double start = now_ms();
        while (!*done && now_ms() - start < timeoutMs) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (*done) {
            thread.join();
            return true;
        }
        logf("the %s thread is stuck in a runtime call after %.0f ms: left behind", name, timeoutMs);
        thread.detach();
        return false;
    }
};

// Pumps events for seconds, or until the session stops.
void run_for(Session& session, double seconds) {
    const double end = now_ms() + seconds * 1000;
    while (now_ms() < end && !session.stopping() && !cancelled()) {
        session.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Each load as a share of the refresh; in B each one also with the runtime's frame loop paused.
std::vector<Segment> plan(char phase, const Options& options, const std::vector<uint32_t>& iterations,
                          const std::vector<double>& loadMs) {
    std::vector<Segment> out;
    for (size_t i = 0; i < options.loadShares.size(); ++i) {
        char name[64];
        Segment segment;
        segment.phase = phase;
        segment.loadIndex = i;
        segment.loadShare = options.loadShares[i];
        segment.loadMs = loadMs[i];
        segment.iterations = iterations[i];
        std::snprintf(name, sizeof(name), "%c load %.0f%%", phase, segment.loadShare * 100);
        segment.name = name;
        out.push_back(segment);
        if (phase == 'B') {
            segment.paused = true;
            std::snprintf(name, sizeof(name), "B paused load %.0f%%", segment.loadShare * 100);
            segment.name = name;
            out.push_back(segment);
        }
    }
    return out;
}

// A few empty frames on this thread, before any other thread starts: the runtime's refresh, which the loads follow.
double measure_period(Xr& xr, Session& session) {
    double periodMs = 0;
    for (int i = 0; i < kPeriodFrames && !session.stopping(); ++i) {
        session.pump();
        XrFrameState state = {XR_TYPE_FRAME_STATE};
        if (XR_FAILED(xr.xrWaitFrame(session.get(), nullptr, &state))) break;
        if (XR_FAILED(xr.xrBeginFrame(session.get(), nullptr))) break;
        XrFrameEndInfo info = {XR_TYPE_FRAME_END_INFO};
        info.displayTime = state.predictedDisplayTime;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        if (XR_FAILED(xr.xrEndFrame(session.get(), &info))) break;
        if (state.predictedDisplayPeriod > 0) periodMs = static_cast<double>(state.predictedDisplayPeriod) / 1e6;
    }
    return periodMs;
}

// The runtime wants frames until it says STOPPING. Then the xrWaitFrame helper ends first, while the presenter still
// begins the frames it waited for (a runtime may hold the next xrWaitFrame until the last one began), then the rest.
void stop_threads(Run& run, Session& session, Worker* helper, std::vector<Worker*> others, PhaseResult& result) {
    run.paused = false;
    session.request_exit();
    const double start = now_ms();
    while (!session.stopping() && now_ms() - start < kStoppingTimeoutMs) {
        session.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!session.stopping())
        logf("phase %c: the runtime did not say STOPPING within %.0f ms", run.phase, kStoppingTimeoutMs);
    if (helper) {
        run.stopWaits = true;
        result.abandoned = !helper->finish(kJoinTimeoutMs);
    }
    run.stop = true;
    run.waitReady.notify_all();
    for (Worker* worker : others) result.abandoned = !worker->finish(kJoinTimeoutMs) || result.abandoned;
}

}  // namespace

std::atomic<bool>& cancelled() {
    static std::atomic<bool> flag{false};
    return flag;
}

const char* what_to_see(char phase) {
    switch (phase) {
        case 'B':
            return "GREEN background, a white bar sliding to the right and starting again at the left every few "
                   "seconds, a counter counting up in the middle. Right: steady and smooth. Twice the picture stops "
                   "for "
                   "about 3 s, and afterwards the bar and the counter go on from another place: both are right. In "
                   "the second half the graphics card is slowed down on purpose, so some stutter there is expected";
        case 'C':
            return "ORANGE background, the same bar, moving in small even steps; the counter counts at half speed. "
                   "Right: steady, even steps. Some stutter in the second half is expected. Wrong: flicker, black "
                   "frames, the bar jumping back somewhere other than the right edge";
        case 'A':
            return "BLUE background, the same bar and counter. Right: steady and smooth. Some stutter in the second "
                   "half is expected";
        default:
            return "";
    }
}

PhaseResult run_phase(char phase, Xr& xr, Gpu& gpu, const Options& options, TeardownWatchdog& watchdog) {
    PhaseResult result;
    result.phase = phase;
    const bool own = phase != 'A';
    logf("==== phase %c: %s ====", phase,
         phase == 'A'   ? "the game's queue in the session binding, the normal frame loop"
         : phase == 'B' ? "our own high-priority queue in the binding, presenter thread, xrWaitFrame helper thread"
                        : "as B, the game at half the display rate, each game frame shown twice");
    logf("phase %c: the wearer should see: %s", phase, what_to_see(phase));
    // On the heap: a thread left inside the runtime still uses both, so they are then kept until the process ends.
    auto sessionOwner = std::make_unique<Session>(xr, gpu);
    Session& session = *sessionOwner;
    // Destroyed before the session: the watchdog runs from here on through the instance's teardown (main.cpp).
    struct ArmBeforeTeardown {
        TeardownWatchdog& watchdog;
        const PhaseResult& result;
        ~ArmBeforeTeardown() {
            if (!result.abandoned) watchdog.arm();
        }
    } armBeforeTeardown{watchdog, result};
    const XrResult made = session.create(own ? gpu.own().get() : gpu.game().get(), own ? "own" : "game");
    result.createResult = xr.text(made);
    result.made = XR_SUCCEEDED(made);
    result.setUp = session.set_up();
    result.setupError = session.setup_error();
    if (!result.made) {
        logf("framegen queue probe: phase %c session refused: %s", phase, result.createResult.c_str());
        return result;
    }
    if (!result.setUp) {
        logf("framegen queue probe: phase %c: xrCreateSession took the binding, then %s", phase,
             result.setupError.c_str());
        return result;
    }
    if (!session.begin(kReadyTimeoutMs)) return result;
    result.begun = true;
    result.periodMs = measure_period(xr, session);
    const double periodMs = result.periodMs > 0 ? result.periodMs : kDefaultPeriodMs;
    std::vector<uint32_t> iterations;
    std::vector<double> loadMs;
    for (double share : options.loadShares) {
        double measured = 0;
        iterations.push_back(gpu.calibrate_load(share * periodMs, &measured));
        loadMs.push_back(measured);
        logf("phase %c: load %.0f%% of the %.2f ms refresh%s: %u iterations, measured %.2f ms on the game queue", phase,
             share * 100, periodMs, result.periodMs > 0 ? "" : " (guessed: the runtime gave none)", iterations.back(),
             measured);
    }
    auto runOwner = std::make_unique<Run>(xr, gpu, session, phase);
    Run& run = *runOwner;
    run.periodMs = periodMs;
    if (own && !make_slots(run)) return result;
    logf("phase %c: %u images per swapchain", phase, session.images_per_chain());
    std::vector<Segment> segments = plan(phase, options, iterations, loadMs);
    run.iterations = segments.empty() ? 0 : segments[0].iterations;
    Worker frame, wait, game;
    if (own) {
        wait.start("xrWaitFrame helper", [&] { loop_wait(run); });
        game.start("game", [&] { loop_game(run); });
        frame.start("presenter", [&] { loop_present(run); });
    } else {
        frame.start("frame", [&] { loop_a(run); });
    }
    for (Segment& segment : segments) {
        run.iterations = segment.iterations;
        run.paused = segment.paused;
        segment.startMs = now_ms();
        logf("phase %c: segment %s (%.2f ms) for %.0f s", phase, segment.name.c_str(), segment.loadMs,
             segment.paused ? options.pausedSeconds : options.segmentSeconds);
        run_for(session, segment.paused ? options.pausedSeconds : options.segmentSeconds);
        segment.endMs = now_ms();
        if (cancelled()) {
            logf("phase %c: cancelled (Ctrl+C or the window closed)", phase);
            break;
        }
        if (session.stopping()) {
            logf("phase %c: the runtime stopped the session (state %s)", phase, state_name(session.state()));
            break;
        }
    }
    logf(
        "framegen queue probe: phase %c threads: xrWaitFrame on %lu, xrBeginFrame/acquire/release/xrEndFrame on %lu, "
        "game submits on %lu",
        phase, run.waitThread.load(), run.frameThread.load(), run.gameThread.load());
    if (own)
        stop_threads(run, session, &wait, {&game, &frame}, result);
    else
        stop_threads(run, session, nullptr, {&frame}, result);
    if (!result.abandoned) {
        // The game's slots go with run: their last draw and copy must be done before.
        gpu.game().drain();
        gpu.own().drain();
        session.end();
    } else {
        session.abandon();
    }
    const HRESULT device = gpu.device()->GetDeviceRemovedReason();
    logf("framegen queue probe: phase %c graphics device: %s", phase,
         SUCCEEDED(device) ? "ok" : ("REMOVED " + hresult_text(device)).c_str());
    result.framesTried = run.framesTried;
    result.framesEnded = run.framesEnded;
    result.beginsFailed = run.beginsFailed;
    result.shouldRender = run.shouldRender;
    result.shown = run.shown;
    result.slotBusy = run.slotBusy;
    summarize_segments(run, segments);
    write_csv(run, segments);
    result.segments = segments;
    logf(
        "framegen queue probe: phase %c: session %s, frames ended %llu of %llu, asked for a picture %llu, shown %llu, "
        "xrBeginFrame failed %llu, game frames skipped (copy not done) %llu%s",
        phase, result.createResult.c_str(), static_cast<unsigned long long>(result.framesEnded),
        static_cast<unsigned long long>(result.framesTried), static_cast<unsigned long long>(result.shouldRender),
        static_cast<unsigned long long>(result.shown), static_cast<unsigned long long>(result.beginsFailed),
        static_cast<unsigned long long>(result.slotBusy),
        result.abandoned ? ", a thread was left in a runtime call: no further phase runs" : "");
    if (result.abandoned) {
        (void)runOwner.release();
        (void)sessionOwner.release();
    }
    return result;
}

}  // namespace simqvfr::queue_probe
