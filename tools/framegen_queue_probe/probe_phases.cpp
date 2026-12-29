// The queue probe's phases (probe_phases.h): the frame threads, what they record, and each segment's summary.
#include "probe_phases.h"

#include "probe_log.h"
#include "probe_session.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace simqvfr::queue_probe {
namespace {

constexpr double kReadyTimeoutMs = 15000;
constexpr double kStoppingTimeoutMs = 3000;
constexpr double kJoinTimeoutMs = 3000;
constexpr double kSettleMs = 500;    // the start of a segment is left out of its summary
constexpr double kPickBudget = 0.4;  // of a refresh: how long the presenter waits for the newest game frame
constexpr double kDefaultPeriodMs = 1000.0 / 90;
constexpr int kSlots = 3;
constexpr uint32_t kSlotWaitMs = 200;

struct Colour {
    float red, green, blue;
};
constexpr Colour kPhaseColour[3] = {{0.10f, 0.25f, 0.85f}, {0.10f, 0.65f, 0.20f}, {0.90f, 0.50f, 0.05f}};

// One display frame: the runtime calls around it, on the CPU clock.
struct DisplayFrame {
    uint64_t index = 0;
    double waitStart = 0, waitEnd = 0, beginStart = 0, beginEnd = 0;
    double acquireMs = 0, imageWaitMs = 0, releaseStart = 0, releaseEnd = 0, endStart = 0, endEnd = 0;
    double pickWaitMs = 0, displayMs = 0;
    bool haveDisplayMs = false;
    int64_t predictedNs = 0, periodNs = 0;
    bool shouldRender = false, rendered = false, repeated = false, blank = false;
    XrResult endResult = XR_SUCCESS;
    uint64_t gameFrame = 0;
    int slot = -1, newestSlot = -1;  // the slot shown, and the newest one when the presenter looked
    bool newestDone = false;         // the newest was done within the pick budget
};

struct WaitRecord {
    XrFrameState state{XR_TYPE_FRAME_STATE};
    double start = 0, end = 0;
};

// A game frame kept for the presenter: one texture per eye.
struct Slot {
    ComPtr<ID3D12Resource> eye[2];
    D3D12_CPU_DESCRIPTOR_HANDLE target[2] = {};
    uint64_t frame = 0, gameFence = 0, readFence = 0;
    bool writing = false, inUse = false;
};

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = 0;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

// Everything the threads of one phase share.
struct Run {
    Xr& xr;
    Gpu& gpu;
    Session& session;
    char phase;
    std::atomic<bool> stop{false};
    std::atomic<bool> stopWaits{false};  // the helper ends first: a wait whose frame never begins can block for good
    std::atomic<bool> paused{false};
    std::atomic<uint32_t> iterations{0};
    std::atomic<double> periodMs{kDefaultPeriodMs};
    std::atomic<DWORD> waitThread{0}, frameThread{0}, gameThread{0};
    std::atomic<uint64_t> framesTried{0}, framesEnded{0}, beginsFailed{0};
    std::atomic<bool> loggedError{false};

    std::mutex recordLock;
    std::vector<DisplayFrame> display;
    std::vector<GameFrame> game;
    std::vector<CallWindow> calls;
    std::vector<TimedWork> copies;  // our queue's copies, tag = display frame index

    std::mutex waitLock;
    std::condition_variable waitReady;
    std::deque<WaitRecord> waits;
    uint64_t ticks = 0;

    std::mutex slotLock;
    Slot slots[kSlots];
    int newest = -1;

    Run(Xr& x, Gpu& g, Session& s, char p) : xr(x), gpu(g), session(s), phase(p) {}

    void error_once(const char* what, XrResult result) {
        if (!loggedError.exchange(true))
            logf("phase %c: %s failed: %s (logged once)", phase, what, xr.text(result).c_str());
    }
};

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

// Acquire and wait for both eyes' images; their indices in index[].
bool acquire(Run& run, DisplayFrame& frame, uint32_t (&index)[2]) {
    for (uint32_t eye = 0; eye < 2; ++eye) {
        double start = now_ms();
        XrResult result = run.xr.xrAcquireSwapchainImage(run.session.eyes[eye].chain, nullptr, &index[eye]);
        frame.acquireMs += now_ms() - start;
        if (XR_FAILED(result)) return run.error_once("xrAcquireSwapchainImage", result), false;
        XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        start = now_ms();
        result = run.xr.xrWaitSwapchainImage(run.session.eyes[eye].chain, &wait);
        frame.imageWaitMs += now_ms() - start;
        if (XR_FAILED(result)) return run.error_once("xrWaitSwapchainImage", result), false;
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
    frame.endResult = run.xr.xrEndFrame(run.session.get(), &info);
    frame.endEnd = now_ms();
    ++run.framesTried;
    if (XR_SUCCEEDED(frame.endResult))
        ++run.framesEnded;
    else
        run.error_once("xrEndFrame", frame.endResult);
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
            for (int i = 0; i < kSlots; ++i)
                if (i != run.newest && !run.slots[i].inUse && (slot < 0 || run.slots[i].frame < run.slots[slot].frame))
                    slot = i;
            if (slot >= 0) run.slots[slot].writing = true;
        }
        if (slot < 0) continue;
        Slot& target = run.slots[slot];
        if (!run.gpu.own().wait_cpu(target.readFence, kSlotWaitMs))
            logf("phase %c: our queue's copy of slot %d is not done after %u ms", run.phase, slot, kSlotWaitMs);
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
                transition(target.eye[eye].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
            back[eye] =
                transition(target.eye[eye].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        }
        list->ResourceBarrier(2, to);
        run.gpu.record_load(list, run.iterations);
        for (uint32_t eye = 0; eye < 2; ++eye) {
            const Eye& eyeInfo = run.session.eyes[eye];
            run.gpu.record_pattern(list, target.target[eye], eyeInfo.drawFormat, eyeInfo.width, eyeInfo.height,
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
// is done. The game never draws into that one: it takes the oldest slot that is neither the newest nor in use.
int pick(Run& run, uint64_t shownFrame, DisplayFrame& frame) {
    const double start = now_ms();
    int newest = -1;
    uint64_t fence = 0;
    {
        std::lock_guard<std::mutex> hold(run.slotLock);
        newest = run.newest;
        if (newest >= 0) fence = run.slots[newest].gameFence;
    }
    int slot = -1;
    if (newest >= 0 && run.gpu.game().wait_cpu(fence, static_cast<uint32_t>(run.periodMs.load() * kPickBudget)))
        slot = newest;
    frame.newestSlot = newest;
    frame.newestDone = slot >= 0;
    std::lock_guard<std::mutex> hold(run.slotLock);
    const uint64_t done = run.gpu.game().completed();
    for (int i = 0; !frame.newestDone && i < kSlots; ++i) {
        const Slot& candidate = run.slots[i];
        if (candidate.writing || candidate.frame == 0 || candidate.gameFence > done) continue;
        if (slot < 0 || candidate.frame > run.slots[slot].frame) slot = i;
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
    Slot& source = run.slots[slot];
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
    if (fence) source.readFence = fence;
    source.inUse = false;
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
    for (Slot& slot : run.slots) {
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

template <typename T, typename F>
std::vector<double> values_of(const std::vector<T>& items, F value) {
    std::vector<double> out;
    for (const T& item : items) out.push_back(value(item));
    return out;
}

DisplaySummary summarize_display(const std::vector<DisplayFrame>& frames, const std::vector<TimedWork>& copies) {
    DisplaySummary out;
    out.frames = frames.size();
    std::vector<double> margins;
    for (size_t i = 0; i < frames.size(); ++i) {
        const DisplayFrame& f = frames[i];
        out.ended += XR_SUCCEEDED(f.endResult) && f.endEnd > 0 ? 1 : 0;
        out.endFailed += XR_FAILED(f.endResult) ? 1 : 0;
        out.rendered += f.rendered ? 1 : 0;
        out.repeated += f.repeated ? 1 : 0;
        out.blank += f.blank ? 1 : 0;
        if (i > 0) out.missed += missed_slots(frames[i - 1].predictedNs, f.predictedNs, f.periodNs);
        if (f.haveDisplayMs && f.endEnd > 0) margins.push_back(f.displayMs - f.endEnd);
        out.periodMs = static_cast<double>(f.periodNs) / 1e6;
    }
    uint64_t runFrame = 0;
    size_t runLength = 0;
    for (const DisplayFrame& f : frames) {
        if (!f.rendered) continue;
        if (f.gameFrame == runFrame) {
            ++runLength;
            continue;
        }
        out.shownTwice += runLength == 2 ? 1 : 0;
        out.wentBack += f.gameFrame < runFrame ? 1 : 0;
        ++out.gameFramesShown;
        runFrame = f.gameFrame;
        runLength = 1;
    }
    auto field = [&](auto member) { return values_of(frames, member); };
    const auto wait = field([](const DisplayFrame& f) { return f.waitEnd - f.waitStart; });
    const auto begin = field([](const DisplayFrame& f) { return f.beginEnd - f.beginStart; });
    const auto acquire = field([](const DisplayFrame& f) { return f.acquireMs; });
    const auto imageWait = field([](const DisplayFrame& f) { return f.imageWaitMs; });
    const auto release = field([](const DisplayFrame& f) { return f.releaseEnd - f.releaseStart; });
    const auto end = field([](const DisplayFrame& f) { return f.endEnd - f.endStart; });
    const auto pickWait = field([](const DisplayFrame& f) { return f.pickWaitMs; });
    out.waitP50 = percentile(wait, 0.5), out.waitP90 = percentile(wait, 0.9);
    out.beginP50 = percentile(begin, 0.5), out.beginP90 = percentile(begin, 0.9);
    out.acquireP50 = percentile(acquire, 0.5), out.acquireP90 = percentile(acquire, 0.9);
    out.imageWaitP50 = percentile(imageWait, 0.5), out.imageWaitP90 = percentile(imageWait, 0.9);
    out.releaseP50 = percentile(release, 0.5), out.releaseP90 = percentile(release, 0.9);
    out.endP50 = percentile(end, 0.5), out.endP90 = percentile(end, 0.9);
    out.pickWaitP90 = percentile(pickWait, 0.9);
    std::vector<double> copyGpu, copyStart;
    for (const TimedWork& work : copies)
        if (work.timed) {
            copyGpu.push_back(work.gpuEndMs - work.gpuStartMs);
            copyStart.push_back(work.gpuStartMs - work.submitMs);
        }
    out.copyGpuP50 = percentile(copyGpu, 0.5);
    out.copyStartP90 = percentile(copyStart, 0.9);
    out.haveMargin = !margins.empty();
    out.marginP10 = percentile(margins, 0.1);
    return out;
}

void log_segment(const Segment& s) {
    const WaitSummary& g = s.game;
    const DisplaySummary& d = s.display;
    logf(
        "framegen queue probe: segment %s: game frames %zu (%.1f/s), game queue wait p50 %.2f p90 %.2f max %.2f ms, "
        "waits over 1 ms %zu (in our release/xrEndFrame %zu), game GPU p50 %.2f p90 %.2f ms",
        s.name.c_str(), g.frames, g.framesPerSecond, g.waitP50, g.waitP90, g.waitMax, g.waitsOver1Ms, g.waitsInCalls,
        g.gpuP50, g.gpuP90);
    if (s.paused) {
        logf("framegen queue probe: segment %s: the runtime's frame loop paused (baseline): no runtime calls",
             s.name.c_str());
        return;
    }
    logf(
        "framegen queue probe: segment %s: display frames %zu, ended %zu, failed %zu, shown %zu, repeated %zu, blank "
        "%zu, missed slots %llu, period %.2f ms",
        s.name.c_str(), d.frames, d.ended, d.endFailed, d.rendered, d.repeated, d.blank,
        static_cast<unsigned long long>(d.missed), d.periodMs);
    logf(
        "framegen queue probe: segment %s: CPU ms p50/p90: xrWaitFrame %.2f/%.2f, xrBeginFrame %.2f/%.2f, acquire "
        "%.2f/%.2f, image wait %.2f/%.2f, release %.2f/%.2f, xrEndFrame %.2f/%.2f, pick wait p90 %.2f",
        s.name.c_str(), d.waitP50, d.waitP90, d.beginP50, d.beginP90, d.acquireP50, d.acquireP90, d.imageWaitP50,
        d.imageWaitP90, d.releaseP50, d.releaseP90, d.endP50, d.endP90, d.pickWaitP90);
    logf("framegen queue probe: segment %s: game frames shown %zu, of them exactly twice %zu, went back %zu",
         s.name.c_str(), d.gameFramesShown, d.shownTwice, d.wentBack);
    if (s.phase != 'A')
        logf("framegen queue probe: segment %s: our queue's copy GPU p50 %.3f ms, submit to start p90 %.2f ms",
             s.name.c_str(), d.copyGpuP50, d.copyStartP90);
    if (d.haveMargin)
        logf("framegen queue probe: segment %s: xrEndFrame returned %.2f ms before the predicted display time (p10)",
             s.name.c_str(), d.marginP10);
}

void summarize_segments(Run& run, std::vector<Segment>& segments) {
    std::lock_guard<std::mutex> hold(run.recordLock);
    for (Segment& segment : segments) {
        const double from = segment.startMs + kSettleMs, to = segment.endMs;
        std::vector<GameFrame> game;
        for (const GameFrame& frame : run.game)
            if (frame.submitMs >= from && frame.submitMs < to) game.push_back(frame);
        std::vector<DisplayFrame> display;
        for (const DisplayFrame& frame : run.display)
            if (frame.waitEnd >= from && frame.waitEnd < to) display.push_back(frame);
        std::vector<TimedWork> copies;
        for (const TimedWork& work : run.copies)
            if (work.submitMs >= from && work.submitMs < to) copies.push_back(work);
        segment.game = summarize(game, run.calls);
        segment.display = summarize_display(display, copies);
        log_segment(segment);
    }
}

const char* segment_of(const std::vector<Segment>& segments, double ms) {
    for (const Segment& segment : segments)
        if (ms >= segment.startMs && ms < segment.endMs) return segment.name.c_str();
    return "between";
}

void write_csv(Run& run, const std::vector<Segment>& segments) {
    std::lock_guard<std::mutex> hold(run.recordLock);
    char name[64];
    std::snprintf(name, sizeof(name), "phase-%c-game.csv", run.phase);
    Csv game;
    game.open(name,
              "frame,segment,submit_ms,gpu_start_ms,gpu_end_ms,submit_to_start_ms,wait_ms,gpu_ms,timed,"
              "wait_in_our_call");
    for (size_t i = 0; i < run.game.size(); ++i) {
        const GameFrame& f = run.game[i];
        const double wait = f.timed ? frame_wait_ms(run.game, i) : 0;
        const bool inCall = wait > kWaitCountsMs && overlaps(f.gpuStartMs - wait, f.gpuStartMs, run.calls);
        game.row("%llu,%s,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d", static_cast<unsigned long long>(f.number),
                 segment_of(segments, f.submitMs), f.submitMs, f.gpuStartMs, f.gpuEndMs, f.gpuStartMs - f.submitMs,
                 wait, f.gpuEndMs - f.gpuStartMs, f.timed ? 1 : 0, inCall ? 1 : 0);
    }
    std::snprintf(name, sizeof(name), "phase-%c-display.csv", run.phase);
    Csv display;
    display.open(name,
                 "index,segment,wait_start_ms,wait_ms,predicted_display_ms,period_ms,should_render,begin_ms,"
                 "acquire_ms,image_wait_ms,release_ms,end_frame_ms,end_result,game_frame,shown,repeated,blank,"
                 "pick_wait_ms,missed_slots,copy_submit_to_start_ms,copy_gpu_ms,slot,newest_slot,newest_done");
    size_t copy = 0;
    for (size_t i = 0; i < run.display.size(); ++i) {
        const DisplayFrame& f = run.display[i];
        double copyStart = 0, copyGpu = 0;
        while (copy < run.copies.size() && run.copies[copy].tag < f.index) ++copy;
        if (copy < run.copies.size() && run.copies[copy].tag == f.index && run.copies[copy].timed) {
            copyStart = run.copies[copy].gpuStartMs - run.copies[copy].submitMs;
            copyGpu = run.copies[copy].gpuEndMs - run.copies[copy].gpuStartMs;
        }
        const uint64_t missed = i > 0 ? missed_slots(run.display[i - 1].predictedNs, f.predictedNs, f.periodNs) : 0;
        display.row(
            "%llu,%s,%.3f,%.3f,%.3f,%.3f,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%llu,%d,%d,%d,%.3f,%llu,%.3f,%.3f,%d,%d,%d",
            static_cast<unsigned long long>(f.index), segment_of(segments, f.waitEnd), f.waitStart,
            f.waitEnd - f.waitStart, f.haveDisplayMs ? f.displayMs : 0.0, static_cast<double>(f.periodNs) / 1e6,
            f.shouldRender ? 1 : 0, f.beginEnd - f.beginStart, f.acquireMs, f.imageWaitMs,
            f.releaseEnd - f.releaseStart, f.endEnd - f.endStart, static_cast<int>(f.endResult),
            static_cast<unsigned long long>(f.gameFrame), f.rendered ? 1 : 0, f.repeated ? 1 : 0, f.blank ? 1 : 0,
            f.pickWaitMs, static_cast<unsigned long long>(missed), copyStart, copyGpu, f.slot, f.newestSlot,
            f.newestDone ? 1 : 0);
    }
}

// Pumps events for seconds, or until the session stops.
void run_for(Session& session, double seconds) {
    const double end = now_ms() + seconds * 1000;
    while (now_ms() < end && !session.stopping() && !cancelled()) {
        session.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

std::vector<Segment> plan(char phase, const Options& options, const std::vector<uint32_t>& iterations) {
    std::vector<Segment> out;
    for (size_t i = 0; i < options.loadsMs.size(); ++i) {
        char name[48];
        Segment segment;
        segment.phase = phase;
        segment.loadMs = options.loadsMs[i];
        segment.iterations = iterations[i];
        std::snprintf(name, sizeof(name), "%c load %.0f ms", phase, options.loadsMs[i]);
        segment.name = name;
        out.push_back(segment);
        if (phase == 'B') {
            segment.paused = true;
            std::snprintf(name, sizeof(name), "B paused load %.0f ms", options.loadsMs[i]);
            segment.name = name;
            out.push_back(segment);
        }
    }
    return out;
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
        case 'A':
            return "BLUE background, a white bar sliding left to right, the frame number counting up in the middle. "
                   "Right: steady, smooth, no flicker. At the heavier load it may stutter (the GPU is too slow on "
                   "purpose)";
        case 'B':
            return "GREEN background, the same bar and counter. Right: as steady as blue. Twice for about 3 s the "
                   "picture freezes or the runtime shows its own waiting scene: that is the pause for the baseline";
        case 'C':
            return "ORANGE background, the bar moves at the same speed but in steps of two refreshes; the counter "
                   "counts at half speed. Right: steady, even steps. Wrong: flicker, the bar jumping back, black "
                   "frames";
        default:
            return "";
    }
}

PhaseResult run_phase(char phase, Xr& xr, Gpu& gpu, const Options& options, const std::vector<uint32_t>& iterations) {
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
    const XrResult made = session.create(own ? gpu.own().get() : gpu.game().get(), own ? "own" : "game");
    result.createResult = xr.text(made);
    result.made = XR_SUCCEEDED(made);
    if (!result.made) {
        logf("framegen queue probe: phase %c session refused: %s", phase, result.createResult.c_str());
        return result;
    }
    if (!session.begin(kReadyTimeoutMs)) return result;
    result.begun = true;
    auto runOwner = std::make_unique<Run>(xr, gpu, session, phase);
    Run& run = *runOwner;
    if (own && !make_slots(run)) return result;
    logf("phase %c: %u images per swapchain", phase, session.images_per_chain());
    std::vector<Segment> segments = plan(phase, options, iterations);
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
        logf("phase %c: segment %s for %.0f s", phase, segment.name.c_str(),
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
    summarize_segments(run, segments);
    write_csv(run, segments);
    result.segments = segments;
    logf("framegen queue probe: phase %c: session %s, frames ended %llu of %llu, xrBeginFrame failed %llu%s", phase,
         result.createResult.c_str(), static_cast<unsigned long long>(result.framesEnded),
         static_cast<unsigned long long>(result.framesTried), static_cast<unsigned long long>(result.beginsFailed),
         result.abandoned ? ", a thread was left in a runtime call: no further phase runs" : "");
    if (result.abandoned) {
        (void)runOwner.release();
        (void)sessionOwner.release();
    }
    return result;
}

}  // namespace simqvfr::queue_probe
