// The paced frame generator's state, shared by its files: engine.cpp (the session, the game's frame calls, the
// conditions, the log), chains.cpp (the stand-in images), picture.cpp (what a frame's picture is made from), presenter.cpp
// (the thread that sends the runtime its frames).
//
// The copy of the layers is ported from Sim-QVFR (layer/framegen.cpp), the rest from AMS2 QVFR (src/proxy/framegen.cpp),
// PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include "layer/framegen_paced/engine.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "layer/framegen_paced/automatic.h"
#include "layer/framegen_paced/clocks.h"
#include "layer/framegen_paced/early_wait.h"
#include "layer/framegen_paced/pace.h"
#include "layer/framegen_paced/refresh_watch.h"
#include "layer/framegen_paced/shared_devices.h"
#include "layer/framegen_paced/warp.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced {

inline constexpr int kImages = 2;          // stand-in images of a swapchain: the one shown and the one being made
inline constexpr int kViews = 4;           // the eyes' outer views, their focus views
inline constexpr int kReadyFrames = 3;     // frames in a row with vectors before 2x starts
inline constexpr int kMissingFrames = 30;  // frames in a row without before it stops

// A swapchain made above. Its images stay with the presenter; what is above draws into stand-ins.
struct Chain {
    XrSwapchain h = XR_NULL_HANDLE;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0, slices = 1;
    bool shared = true;  // false: a depth swapchain, its images the game's alone and never shown
    // The game's side.
    struct Image {
        Texture tex;
        uint64_t content = 0;  // counts what was drawn into the swapchain
    };
    std::vector<Image> images;
    int acquired = -1, released = -1, published = -1;  // published: in the last frame handed over
    uint64_t contents = 0;
    // The presenter's.
    std::vector<ID3D11Texture2D*> real;
    uint64_t shown = 0;   // the content in the last image given to the runtime, 0: a generated one
    bool filled = false;  // one was given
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
    // The first projection layer of a pair of eyes, -1 without.
    int stereo_layer() const {
        for (int i = 0; i < (int)layers.size(); ++i)
            if (layers[i].views.size() == 2) return i;
        return -1;
    }
};

// A frame of the game, handed to the presenter.
struct Frame {
    struct Use {
        ChainPtr chain;
        int image = 0;
        int views = 1;  // the layers' images in it
    };
    uint64_t done = 0;  // the game device's value once it is drawn
    Pace::Frame at;
    int64_t stepNs = 0;  // the game's time between the start of the frame before and this one's
    Kept kept;
    std::vector<Use> uses;
    // What the generated frames are made from, on our device.
    bool moves = false, flow = false, sharp = true, head = false;  // head: drawn from the eyes' place then
    warp::EyeSource eye[2];
    int eyeUse[2] = {-1, -1};  // into `uses`
    int layer = -1;            // the eyes' layer in `kept`
    int views = -1;            // the copies of its vectors (Session::views)
    // The presenter's.
    int64_t ready = 0;         // the slot it was finished in before it was due, 0: not before
    float moved = 0;           // how far the image last given to the runtime was moved on
    XrVector3f place[2] = {};  // the eyes' as the game drew it
};
using FramePtr = std::shared_ptr<Frame>;

struct Stats {
    uint64_t refreshes = 0, lost = 0, gaps = 0;                               // lost: the runtime passed over them
    uint64_t asIs = 0, moved = 0, again = 0, empty = 0, unseenRefreshes = 0;  // the last: the headset showed nothing
    uint64_t back = 0;  // of `moved`: moved back, between two frames of the game (Picture Perfect)
    uint64_t game = 0, late = 0, unseen = 0;  // the game's frames; shown after their slot; never shown
    uint64_t endErrors = 0, discarded = 0;
    double fractions = 0, drifts = 0;  // of the moved ones; metres
    float driftMax = 0;
    Span drawCpu, drawGpu, end, interval, held, imageWait, gameGpu;
};

struct Session {
    XrSession h = XR_NULL_HANDLE;
    Devices dev;
    std::thread thread;
    EarlyWait early;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    // Under g.m; `changed` on a slot, a frame taken, the end.
    std::condition_variable changed;
    bool running = false, quit = false;
    XrResult error = XR_SUCCESS;    // the runtime ended the frame loop with it
    XrResult refused = XR_SUCCESS;  // of an xrEndFrame, for the game's next one
    bool shouldRender = false;
    Pace pace;
    std::vector<ChainPtr> chains, goneChains;  // gone: destroyed above, a frame may still use them
    std::vector<XrSpace> goneSpaces;
    std::deque<FramePtr> pending;
    FramePtr current;
    struct Started {  // a frame the game was let into
        Pace::Frame at;
        int64_t startNs = 0, beforeNs = 0;
        bool shouldRender = false;
    };
    std::deque<Started> waited;  // not begun yet
    int64_t lastStartNs = 0;
    int64_t lastDue = 0;  // the due slot of the last frame the game was let into
    // Every restart's shift added up (refresh_changed): a frame taken from `in` before a restart and handed to the
    // presenter after it gets the shift in between.
    int64_t shifted = 0;
    // The presenter's: a lasting change of the headset's refresh (refresh_watch.h), its last refresh's display time.
    RefreshWatch watch;
    int64_t lastDisplayTime = 0;

    // The game's drawing thread.
    Started in;         // the frame the game is in
    int64_t ready = 0;  // the slot it would have been finished in, but for a hold for an image
    GpuTimer gameGpu;
    struct Views {
        Texture motion[kViews], depth[kViews];
    } views[kImages];

    // The presenter's thread.
    struct Eyes {  // where the runtime says the eyes are in a slot
        int64_t slot = 0;
        XrSpace space = XR_NULL_HANDLE;
        XrVector3f at[2] = {};
    } eyes[8];
    GpuTimer gpu;
    bool warpHeld = false;
    int drawFailsRow = 0, endLogs = 0;
    bool stuck = false;

    ~Session() {
        if (done) CloseHandle(done);
        if (timer) CloseHandle(timer);
    }
    ChainPtr of(XrSwapchain chain) const {
        for (const ChainPtr& c : chains)
            if (c->h == chain) return c;
        return nullptr;
    }
    template <class F>
    bool any_frame(F&& f) const {
        return (current && f(*current)) ||
               std::any_of(pending.begin(), pending.end(), [&](const FramePtr& p) { return f(*p); });
    }
    bool uses(const Chain* c, int image) const {
        return any_frame([&](const Frame& f) {
            return std::any_of(f.uses.begin(), f.uses.end(), [&](const Frame::Use& u) {
                return u.chain.get() == c && (image < 0 || u.image == image);
            });
        });
    }
};
using SessionPtr = std::shared_ptr<Session>;

// An eye of the game's last frame, for the next one's head motion.
struct EyeRecord {
    XrTime time = 0;
    XrSpace space = XR_NULL_HANDLE;
    warp::Pose pose;
    float outerTan[4] = {}, focusTan[4] = {};
    float focusTurn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool focus = false;
};
enum class Input { Ready, Skip, NoImage, NoVectors };  // Skip: this frame only (the first one, a jump)

struct State {
    // `picture` before `m` where both are held.
    std::mutex picture;  // the picture's part below: the game's drawing thread and the one that waits
    std::mutex m;
    Api api;
    SessionPtr s;         // the one on our device
    SessionPtr released;  // ended; its device goes after the runtime's session
    bool armed = false;
    bool sharing = true;
    Block shown = Block::Off;
    double windowMs = 0;    // the start of the log's window
    bool windowOn = false;  // 2x was on in it
    Stats stats;
    warp::Stats warp, warpBase;
    // The picture.
    EyeRecord record[2];
    XrTime realTime = 0;  // the game's last frame
    int readyRow = 0, missingRow = 0;
    Input missing = Input::NoImage;
    bool ready = false, misfitLogged = false, layerLogged = false, formatLogged = false;
    bool between = false;  // Picture Perfect as last logged
    // Automatic.
    Automatic automatic;
    int belowPercent = 0, headroomPercent = 0;
    int64_t lastEndNs = 0, heldNs = 0;  // the game's last xrEndFrame, and what it was held since
    bool unconfirmedLogged = false;     // a whole multiple of the period without the runtime's word, said
};
extern State& g;  // never destroyed: a thread may outlive the DLL's statics
extern std::atomic<bool> wantsInputs;
extern std::atomic<bool> broken;     // the generated frames cannot be drawn
extern std::atomic<bool> abandoned;  // a presenter never came back from the runtime
extern std::atomic<uint64_t> shownTotal;
extern std::atomic<double> generatedMs;

Settings settings();  // now

template <class F>
bool protect(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
        return true;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        broken = true;
        logf("framegen paced: ERROR: exception 0x%08lX (%s); off until the game restarts", code, where);
        return false;
    }
}

// picture.cpp: what the frame's generated ones are made from, if it has what it takes. Under g.picture.
void take_picture(Session& s, Frame& out);
// presenter.cpp.
void present(SessionPtr held);                      // the thread
void stop(const SessionPtr& s, const char* where);  // no call of the presenter's is in the runtime afterwards
void bury(Session& s, const Api& api, bool all);    // what was destroyed above, once no frame uses it
// The session on our device, when it is this one; any.
SessionPtr own(XrSession session);
SessionPtr own();
// A lasting change of the headset's refresh seen by the presenter (refresh_watch.h), judged with the runtime's display
// rate (0 not known): a fresh pace with the frames in flight carried over (true, `shift` the slots' shift), or the pace
// kept (false, said once). Under g.m.
bool refresh_changed(Session& s, int64_t time, int64_t to, double rateHz, int64_t& shift);
bool refresh_watch_off();  // (the tests' control)

}  // namespace simqvfr::layer::framegen_paced
