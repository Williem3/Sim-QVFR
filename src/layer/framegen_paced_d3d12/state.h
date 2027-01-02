// The D3D12 paced frame generator's state, shared by its files: engine.cpp (the session, the game's frame calls, the
// conditions, the log), chains.cpp (the stand-ins), presenter.cpp (the thread that sends the runtime its frames),
// queue.cpp (our queue and the game queue's fence), picture.h (what a generated frame is made from).
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0, except the copy of the layers
// (Kept), which is Sim-QVFR's own (layer/framegen.cpp) and not part of the port.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/picture.h"

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "layer/framegen_paced/clocks.h"
#pragma warning(push)
#pragma warning(disable : 4459)  // (its locals named like the layer's globals, which some of our files see first)
#include "layer/framegen_paced/automatic.h"
#pragma warning(pop)
#include "layer/framegen_paced/early_wait.h"
#include "layer/framegen_paced/pace.h"
#include "layer/framegen_paced_d3d12/automatic_need.h"
#include "layer/framegen_paced_d3d12/queue.h"
#include "layer/framegen_paced_d3d12/refresh_watch.h"
#include "layer/framegen_paced_d3d12/rules.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

using framegen_paced::Automatic;
using framegen_paced::clock_ns;
using framegen_paced::EarlyWait;
using framegen_paced::ms_of;
using framegen_paced::Pace;
using framegen_paced::Span;
using Microsoft::WRL::ComPtr;

inline constexpr int kImages = 2;  // stand-ins of a swapchain: the one shown and the one being made (design section 2)

// A swapchain made above. Its runtime images stay with the presenter; what is above draws into stand-ins.
struct Chain {
    XrSwapchain h = XR_NULL_HANDLE;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0, slices = 1;
    bool shared = true;  // false: a depth swapchain, its stand-ins the game's alone and never shown
    D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_RENDER_TARGET;  // a stand-in's state between the game's uses
    struct Image : ImageAccess {
        ComPtr<ID3D12Resource> res;
    };
    std::vector<Image> images;
    bool waiting = false;    // wait in progress, distinct from acquired and from the granted write
    uint64_t guardRead = 0;  // last local guard refusal on this acquisition, under g.m
    bool guardReserved = false;
    int64_t inFrameSinceNs = 0;                        // stale-use guard spans retries of one acquisition only
    int acquired = -1, released = -1, published = -1;  // published: in the last frame handed over
    uint64_t contents = 0;
    uint64_t bytes = 0;
    // The presenter's.
    std::vector<ID3D12Resource*> real;
    uint32_t realMips = 1;
    uint64_t shown = 0;   // the content in the last image given to the runtime
    bool filled = false;  // one was given
    bool moved = false;   // ... a picture moved on from `shown`, not the stand-in as drawn
    int heldIndex = -1;   // a runtime image acquired and not released yet (its wait timed out, or another's did)
    bool heldWaited = false;
    int notReadyRow = 0;   // refreshes in a row its runtime image was not ready
    bool keptAtEnd = false;  // kept at the session's end: our queue still copied into it (never destroyed below)
    bool givenUp = false;  // ... so many that it is only looked at, no longer waited for
    bool putOffSaid = false;  // its destroy put off (our queue still copied into it), said
};
using ChainPtr = std::shared_ptr<Chain>;

// The layers of a frame of the game. Of the chained structures only a layer's colour scale is carried: the others
// describe the game's own frame.
struct Kept {
    struct Layer {
        union {
            XrCompositionLayerBaseHeader header;
            XrCompositionLayerProjection projection;
            XrCompositionLayerQuad quad;
            XrCompositionLayerCylinderKHR cylinder;
            XrCompositionLayerEquirect2KHR equirect;
        };
        std::vector<XrCompositionLayerProjectionView> views;
        XrCompositionLayerColorScaleBiasKHR scaleBias{};
        Layer() : projection{} {}
    };
    XrFrameEndInfo info{};
    std::vector<Layer> layers;
    std::vector<const XrCompositionLayerBaseHeader*> headers;

    Kept() = default;
    Kept(const Kept&) = delete;  // its layers point into it
    Kept& operator=(const Kept&) = delete;

    bool copy(const XrFrameEndInfo& from);  // false: a layer of a type it does not know was left out
    template <class F>
    void each_chain(F&& f) const {
        for (const Layer& l : layers) {
            if (l.header.type == XR_TYPE_COMPOSITION_LAYER_QUAD) f(l.quad.subImage.swapchain);
            if (l.header.type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) f(l.cylinder.subImage.swapchain);
            if (l.header.type == XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR) f(l.equirect.subImage.swapchain);
            for (const auto& v : l.views) f(v.subImage.swapchain);
        }
    }
    bool uses(XrSpace space) const {
        return std::any_of(layers.begin(), layers.end(), [&](const Layer& l) { return l.header.space == space; });
    }
    // Leaves out the layers that show a swapchain `shows` names; the others stay as they are.
    template <class P>
    void drop_layers(P&& shows) {
        std::vector<Layer> kept;
        for (Layer& l : layers) {
            bool drop = false;
            if (l.header.type == XR_TYPE_COMPOSITION_LAYER_QUAD) drop |= shows(l.quad.subImage.swapchain);
            if (l.header.type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) drop |= shows(l.cylinder.subImage.swapchain);
            if (l.header.type == XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR) drop |= shows(l.equirect.subImage.swapchain);
            for (const auto& v : l.views) drop |= shows(v.subImage.swapchain);
            if (!drop) kept.push_back(std::move(l));
        }
        layers = std::move(kept);
        relink();
    }
    void relink();  // the headers and pointers into `layers` again (engine.cpp)
};

// A frame of the game, handed to the presenter.
struct Frame {
    struct Use {
        ChainPtr chain;
        int image = 0;
        uint64_t content = 0;  // what the stand-in held at xrEndFrame: the only content the frame may copy from it
    };
    uint64_t done = 0;  // the game queue's fence value once it is drawn
    Pace::Frame at;
    Kept kept;
    std::vector<Use> uses;
    int64_t ready = 0;  // the slot it was found finished in before it was due, 0: not before
    int64_t stepNs = 0;  // the game's time between the start of the frame before and this one's (0: not known)
    // Without layers while the runtime asked for no picture (or just after): the picture before stays. Without layers
    // on purpose otherwise (loading, a blank screen): shown empty, as without the engine.
    bool keepsPicture = false;
    // The generated pictures' inputs (picture.h), null: shown as drawn. `pictureUses`: `uses` as the picture names them.
    std::vector<PictureUse> pictureUses;
    FramePicturePtr picture;
    bool prepared = false;  // its tone recorded (prepare_picture): the presenter's
    // Once the session's picture broke (an exception), a picture is never let go: its leases would take mv12's lock,
    // which the exception may have left held.
    std::shared_ptr<std::atomic<bool>> pictureBroken;
    Frame() = default;
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;
    ~Frame() {
        if (picture && pictureBroken && *pictureBroken) new FramePicturePtr(std::move(picture));
    }
};
using FramePtr = std::shared_ptr<Frame>;

struct Stats {
    uint64_t refreshes = 0, lost = 0, gaps = 0;
    uint64_t fresh = 0, again = 0, empty = 0, unseenRefreshes = 0;
    uint64_t game = 0, late = 0, unseen = 0, mismatched = 0;
    uint64_t endErrors = 0, discarded = 0, copyFailed = 0;
    uint64_t wentBack = 0;  // a frame's stand-in drawn again before it was copied (never copied then)
    uint64_t heldBack = 0;  // refreshes whose copies left out the layers of a runtime image given up on
    uint64_t handedOut = 0;  // stand-ins handed to the game past the wait's limit, still in a frame
    uint64_t gameWaits = 0;  // GPU waits put on the game's queue: always 0 in play
    // The pictures (framegen_paced_picture=paced): refreshes moved on (back: Picture Perfect's), and why the picture
    // before stayed or the frame was shown as drawn.
    uint64_t moved = 0, movedBack = 0, tooLate = 0, warpNotReady = 0, eyesNotDrawn = 0, noInputs = 0;
    uint64_t pastLimit = 0;  // refreshes of a frame too far past its due slot to be moved on (as drawn)
    Span copyCpu, copyGpu, queueDelay, end, begin, interval, held, imageWait, pickWait;
};

// One presenter list. Reserve all source generations together under g.m, then publish before any
// runtime release, including when the tone pass alone read a stand-in.
struct ReadBatch {
    std::vector<Frame::Use> sources;
    bool reserve() const {
        for (const auto& u : sources)
            if (!u.chain->images[u.image].readable(u.content)) return false;
        for (const auto& u : sources) u.chain->images[u.image].reserved = true;
        return true;
    }
    void publish(uint64_t value) const {
        for (const auto& u : sources) u.chain->images[u.image].publish(value);
    }
};

struct Session {
    XrSession h = XR_NULL_HANDLE;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> gameQueue;  // the game's, as its binding had it
    OurQueue ours;
    GameFence gameFence;
    std::thread thread;
    EarlyWait early;
    std::atomic<PFN_xrWaitFrame> earlyCall{nullptr};
    bool abandoned = false;         // its presenter never came back from the runtime: no second one is started
    std::atomic<bool> lost{false};  // so its frame calls answer XR_ERROR_SESSION_LOST
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    // Under g.m; `changed` on a slot, a frame taken, a stand-in freed, the end.
    std::condition_variable changed;
    bool running = false;
    // stop sets quit before joining or detaching. Only a successful restart may clear it.
    std::atomic<bool> quit{false};
    bool stopping() const { return quit || lost; }
    uint64_t generation = 0;
    uint64_t beginSerial = 0, claimedBegin = 0;
    FramePtr ending;  // only its frozen layer uses are shared until Signal and publication
    uint64_t endingGeneration = 0;
    std::deque<FramePtr> withheld;  // game work sent during stop, never handed to the picker
    enum class CopyFault { None, Planning, Recording, Submission };
    std::atomic<CopyFault> copyFaultForTests{CopyFault::None};
    std::atomic<bool> signalFaultForTests{false};
    std::atomic<bool> holdBeforeCopyForTests{false};
    std::atomic<bool> holdAfterSignalForTests{false};
    XrResult error = XR_SUCCESS;    // the runtime ended the frame loop with it
    XrResult refused = XR_SUCCESS;  // of an xrEndFrame, for the game's next one
    bool shouldRender = false;
    Pace pace;
    std::vector<ChainPtr> chains, goneChains;  // gone: destroyed above, a frame may still use them
    std::vector<XrSpace> goneSpaces;
    std::deque<FramePtr> pending;
    FramePtr current;
    FramePtr untracked;  // never eligible for picking or GPU events after a failed game Signal
    void fail_session(XrResult reason, const FramePtr& unsafe = nullptr) {  // under g.m
        if (unsafe) untracked = unsafe;
        error = reason;
        lost = true;
        quit = true;
        changed.notify_all();
    }
    struct Started {  // a frame the game was let into
        Pace::Frame at;
        bool shouldRender = false;
        int64_t startNs = 0, beforeNs = 0;  // when it and the one before were let in
    };
    std::deque<Started> waited;  // not begun yet
    Started in;                  // begun, not ended yet
    bool inOpen = false;
    int64_t lastDue = 0;           // the due slot of the last frame the game was let into
    // Every restart's shift added up (refresh_changed): a frame taken from `in` before a restart and handed to the
    // presenter after it gets the shift in between.
    int64_t shifted = 0;
    bool lastInterpolate = false;  // Picture Perfect at the game's last xrWaitFrame (the planted switchHoldsGame's)
    RefreshWatch watch;            // the presenter's: a lasting change of the headset's refresh
    int64_t lastDisplayTime = 0;   // ... its last refresh's display time
    uint64_t memoryBytes = 0;   // the stand-ins booked
    uint64_t plannedBytes = 0;  // what the start planned for them (memory.h)
    QueueDelay delay;           // the presenter's
    // The layers last handed to the runtime, each with the poses of the frame whose picture its images hold (written by
    // the presenter under g.m; its swapchains and spaces are not destroyed while it shows them).
    Kept onShow;
    int64_t lastStartNs = 0;    // under g.m
    int64_t unseenNs = 0;       // under g.m: the game's last xrEndFrame of a frame the runtime asked no picture for
    // The generated pictures' (picture.h; its own lock, taken before g.m, never under it). `pictureWanted`: the
    // render thread's, inputs taken at the last xrEndFrame.
    SessionPicture picture;
    bool pictureWanted = false;
    // An exception inside the picture's code may leave its lock held (SEH does not unwind): its lock is never taken
    // again in the session, and every frame is shown as drawn.
    std::shared_ptr<std::atomic<bool>> pictureBrokenShared = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool>& pictureBroken = *pictureBrokenShared;
    // The warp is made (its shaders compiled once a process, seconds) on a thread of its own, never the presenter's,
    // which holds the session while it runs: 0 not yet, 1 being made, 2 ready, 3 failed. The presenter leaves the warp
    // alone until 2. Never joined: the session's end waits for it within its limit, else keeps the picture with it.
    std::atomic<int> warpBuilt{0};
    std::atomic<bool> sizesMaking{false};  // the warp's maps of a new view size being made (the same thread, live eyes)
    int64_t makerStartNs = 0;  // the presenter's
    bool makerLogged = false;
    // The session's end: all its waits share one limit from the first of them (end_left); what is still in use then is
    // kept with the session, never freed.
    std::atomic<int64_t> endUntilNs{0};  // (any thread: the game's destroys, the presenter's bury)
    bool endKeep = false;
    uint64_t lastWarpValue = 0;  // the presenter's: our queue's value of the last list that used the warp
    bool warpHeld = false;       // ... and the warp's textures are made

    // The presenter's thread.
    bool stuck = false;
    int endLogs = 0;
    int buryLogs = 0;   // swapchains whose destroy was put off (our queue still copied into them), said
    int stallLogs = 0;  // the presenter's refreshes that came far too late, logged (a few a session)
    std::deque<uint64_t> warped;  // our queue's values of the submissions that warped, for their GPU time
    int64_t pictureLogNs = 0;
    DWORD waitThread = 0, beginThread = 0, imageThread = 0;  // the game's, for the log

    ~Session() {
        if (done) CloseHandle(done);
        if (timer) CloseHandle(timer);
    }
    ChainPtr of(XrSwapchain chain) const {
        for (const ChainPtr& c : chains)
            if (c->h == chain) return c;
        return nullptr;
    }
    // Under g.m. Cancelled, never presented: only the game's input copies can still use these pictures.
    // Drop the actual references after unlocking, since a picture may have to return a ring lease.
    void retire_withheld(uint64_t doneValue, std::vector<FramePtr>& retired) {
        if (!doneValue || doneValue == UINT64_MAX) return;
        for (auto it = withheld.begin(); it != withheld.end();) {
            if (!(*it)->done || (*it)->done > doneValue) {
                ++it;
                continue;
            }
            retired.push_back(std::move(*it));
            it = withheld.erase(it);
        }
    }
    // Under g.m after stop. A failed drain retains implicit chains as well as those explicitly destroyed.
    bool retire_frames(bool idle, bool copied, std::deque<FramePtr>& frames, std::vector<ChainPtr>& images) {
        if (ending || untracked || !idle || !copied || endKeep) return false;
        frames.swap(pending);
        for (auto& frame : withheld) frames.push_back(std::move(frame));
        withheld.clear();
        frames.push_back(std::move(current));
        images.swap(chains);
        return true;
    }
    template <class F>
    bool any_frame(F&& f) const {
        return (ending && f(*ending)) || (current && f(*current)) ||
               std::any_of(pending.begin(), pending.end(), [&](const FramePtr& p) { return f(*p); });
    }
    bool on_show(XrSwapchain chain) const {
        bool found = false;
        onShow.each_chain([&](XrSwapchain c) { found |= c == chain; });
        return found;
    }
    bool uses(const Chain* c, int image) const {
        return any_frame([&](const Frame& f) {
            return std::any_of(f.uses.begin(), f.uses.end(), [&](const Frame::Use& u) {
                return u.chain.get() == c && (image < 0 || u.image == image);
            });
        });
    }
    // The game's side of a chain's stand-ins (rules.h). Under g.m. `releaseCopied` (memory short, one stand-in a
    // chain): a stand-in whose content the runtime's image already has is free again, though its frame is still shown;
    // frame generation is off then, so nothing needs it a second time. Not one a frame with a picture uses, nor one
    // whose image holds a moved picture: those are read again.
    std::vector<StandIn> stand_ins(const Chain& c, bool releaseCopied = false) const {
        std::vector<StandIn> out(c.images.size());
        // Acquire ahead of EndFrame must wait for the old image, not the one about to replace it.
        // Keep the committed index intact in case the end is cancelled.
        int protect = c.published;
        if (ending && endingGeneration == generation)
            for (const auto& use : ending->uses)
                if (use.chain.get() == &c) protect = use.image;
        for (int i = 0; i < (int)c.images.size(); ++i) {
            const bool pictured = releaseCopied && any_frame([&](const Frame& f) {
                                      return (&f == ending.get() || f.picture) &&
                                             std::any_of(f.uses.begin(), f.uses.end(), [&](const Frame::Use& u) {
                                                 return u.chain.get() == &c && u.image == i;
                                             });
                                  });
            const bool copied = releaseCopied && c.filled && c.heldIndex < 0 && c.shown == c.images[i].content &&
                                !c.moved && !pictured;
            const auto& image = c.images[i];
            out[i] = {image.reserved || image.writing || (uses(&c, i) && !copied), i == protect && c.images.size() > 1,
                      image.read};
        }
        return out;
    }
};
using SessionPtr = std::shared_ptr<Session>;

// Automatic's inputs over the log's second (feed_automatic): the game's CPU and GPU need it was fed.
struct Need {
    unsigned frames = 0, unknown = 0, split = 0;  // split: of them on split threads
    int64_t cpuSum = 0, cpuMax = 0, gpuSum = 0, gpuMax = 0;
    // split: the waiting thread's CPU time, the rendering thread's own time, the two holds, from our xrBeginFrame's
    // release to the next xrWaitFrame call (sums; `gaps` of the last)
    int64_t waitCpuSum = 0, renderOwnSum = 0, waitHoldSum = 0, renderHeldSum = 0, gapSum = 0;
    unsigned gaps = 0, waitCpus = 0;  // waitCpus: of the split ones, those with the waiting thread's CPU time known
    void add(int64_t cpuNs, int64_t gpuNs, bool gpuUnknown) {
        ++frames;
        unknown += gpuUnknown;
        cpuSum += cpuNs, gpuSum += gpuNs;
        cpuMax = std::max(cpuMax, cpuNs), gpuMax = std::max(gpuMax, gpuNs);
    }
};

struct State {
    std::mutex m;
    Api api;
    SessionPtr s;         // the one on our queue
    SessionPtr released;  // ended; it goes after the runtime's session
    bool armed = false;
    bool memory = true;
    Block shown = Block::Off;
    double windowMs = 0;
    bool windowOn = false;
    Stats stats;
    XrTime realTime = 0;  // the game's last frame
    Faults faults;
    // The picture's state at the game's last xrEndFrame (picture_ready; read where SessionPicture's lock is free): its
    // inputs came for a few frames in a row (3 in, 30 out: a single missing frame doesn't switch), why not, broken.
    bool pictureReady = false, pictureBroken = false;
    Input pictureMissing = Input::NoImage;
    Why pictureWhy = Why::NoComposedEyes;
    // Automatic: its settings now, the game's last xrEndFrame and the time it was held to its pace since.
    Automatic automatic;
    int belowPercent = 0, headroomPercent = 0;
    int64_t lastEndNs = 0, heldNs = 0;
    Need need;
    // The game's frame calls for Automatic's need by thread (automatic_need.h): the waiting thread's last return, its
    // own work between its last two waits; the rendering thread's xrBeginFrame call and our holds since.
    DWORD needWaitThread = 0, needBeginThread = 0;
    int64_t waitReturnNs = 0, waitWorkNs = -1, beginCallNs = 0, renderHeldNs = 0;
    uint64_t waitReturnCycles = 0;  // the waiting thread's cycle count at its last return (QueryThreadCycleTime)
    int64_t waitCpuNs = -1, waitHoldNs = -1, beginReturnNs = 0, gapNs = -1;
    bool splitLogged = false;
    bool gpuUnknownLogged = false, gpuSourceLogged = false;
    bool unconfirmedLogged = false;  // a whole multiple of the period without the runtime's word, said (once a session)
    // show(): the reason last logged, when, and the changes since (a reason that comes and goes: a line a second).
    Block showLogged = Block::Off;
    double showLoggedMs = -1e18;
    int showChanges = 0;
};
extern State& g;                     // never destroyed: a thread may outlive the DLL's statics
extern std::atomic<bool> abandoned;  // a presenter never came back from the runtime
extern std::atomic<uint64_t> shownTotal;
extern std::atomic<uint64_t> picturesTotal;  // refreshes with a new picture: a frame of the game's or a generated one
extern std::atomic<int64_t> warpGpuNs;       // the last warp's GPU time (our queue's timestamps), 0 none yet
extern std::atomic<uint64_t> refreshRestarts;
// A lasting change of the headset's refresh seen by the presenter (refresh_watch.h): a fresh Pace, the frames in flight
// carried over, Automatic started over. Under g.m. True (restarted, the planted naiveRestart's too); `shift` the slots'
// shift, which may be 0.
bool refresh_changed(Session& s, int64_t time, int64_t period, int64_t& shift);
// A lasting period that is a whole multiple of the pace's, not confirmed by the runtime: kept, said once. Under g.m.
void refresh_unconfirmed(int64_t to, int64_t paced, double rateHz);

Settings settings();

template <class F>
bool protect(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
        return true;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        logf("framegen paced d3d12: ERROR: exception 0x%08lX (%s)", code, where);
        return false;
    }
}

void present(SessionPtr held);
void stop(const SessionPtr& s, const char* where);
// `atEnd`: the session's end, within its shared limit; a chain our queue still copies into is kept, not destroyed.
void bury(Session& s, const Api& api, bool all, bool atEnd = false);
// What is left of the session's end's shared limit (kEndLimitMs from the first wait), at most `oldMs` (the wait's own
// limit before it); the planted defect oldEndWaits gives each its own again.
DWORD end_left(Session& s, DWORD oldMs);
SessionPtr own(XrSession session);
SessionPtr own();
// The log's window, once a second (engine.cpp). Under g.m.
void log_window(bool always = false);
// A hold of ours in xrWaitSwapchainImage, for Automatic's need (engine.cpp). Under g.m.
void image_held(int64_t ns);
int image_hold_for_tests();
// The card's memory now, MB (a test's made-up one if set: set_memory_for_tests). False: the driver doesn't say.
bool card_memory(ID3D12Device* device, double& usedMb, double& budgetMb);

}  // namespace simqvfr::layer::framegen_paced_d3d12
