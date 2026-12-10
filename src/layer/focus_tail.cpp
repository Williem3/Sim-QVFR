// The focus layer's tail (layer/focus_tail.h): linked at the chain's end at xrCreateApiLayerInstance, the focus
// layer's swapchain made on the runtime itself, the focus layer taken out of the frame above the layers between and
// put back, carried over, below them.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "log.h"
#include "layer/focus_tail.h"
#include "layer/focus_tail_math.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

// The calls this layer routes: its own table's (the first layer below it) and the runtime's (below the tail).
struct Calls {
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage WaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
    bool all() const {
        return CreateSwapchain && EnumerateSwapchainImages && AcquireSwapchainImage && WaitSwapchainImage &&
               ReleaseSwapchainImage && DestroySwapchain && EndFrame;
    }
};

// The focus layer as this layer's wrapper left it for the tail, one frame's.
struct Slot {
    bool armed = false;     // left by the wrapper, not yet taken by the tail
    bool reached = false;   // the tail saw this frame (with or without the periphery's layer in it)
    bool placed = false;    // ... and put the focus layer back
    XrSession session = XR_NULL_HANDLE;
    XrCompositionLayerProjection focus{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView focusViews[2]{};
    XrCompositionLayerProjectionView periphery[2]{};  // as handed down
};

constexpr int kChains = 8;              // the focus layer's swapchains alive at once (one; a larger one made on a resize)
constexpr int kRefusalsGiveUp = 3;      // frames with the focus layer the runtime refused in a row
constexpr int kUnreachedGiveUp = 90;    // frames in a row whose focus layer never got to the runtime
constexpr uint64_t kNoteEvery = 5400;

struct Tail {
    // The chain (xrCreateApiLayerInstance; one instance at a time).
    PFN_xrGetInstanceProcAddr runtimeGipa = nullptr;  // below the tail
    std::atomic<bool> linked{false};
    std::string between;  // the layers between this one and the tail
    Calls runtime;        // below the tail
    Calls below;          // below this layer (its table, before any of its wrappers)
    // The focus layer's swapchains: the handle, and whether it was made on the runtime itself.
    std::atomic<XrSwapchain> chains[kChains]{};
    std::atomic<bool> direct[kChains]{};
    std::mutex mutex;
    Slot slot;
    std::atomic<bool> givenUp{false};
    // The thread that submits frames only.
    uint64_t frames = 0, placed = 0, unplaced = 0;
    int refusedRun = 0, unreachedRun = 0;
    bool noPeripheryAboveLogged = false;
    // The tail's side (the thread the frame arrives on).
    uint64_t tailFrames = 0, lost = 0;
    bool changeLogged = false;
    tailmath::Change lastChange[2];
} tail;

thread_local int focusCreateDepth = 0;

int chain_index(XrSwapchain chain) {
    if (chain == XR_NULL_HANDLE)
        return -1;
    for (int i = 0; i < kChains; ++i)
        if (tail.chains[i].load(std::memory_order_relaxed) == chain)
            return i;
    return -1;
}

bool chain_direct(XrSwapchain chain) {
    const int i = chain_index(chain);
    return i >= 0 && tail.direct[i].load(std::memory_order_relaxed);
}

void give_up(const char* why) {
    if (tail.givenUp.exchange(true))
        return;
    logf("focus_layer: OFF for this session, composed as without it: %s", why);
}

// ---- The tail: the layer right above the runtime ----------------------------------------------------------------------

std::string fov_text(const XrFovf& f) {
    char text[96];
    std::snprintf(text, sizeof(text), "%.2f %.2f %.2f %.2f", f.angleLeft * 57.29578, f.angleRight * 57.29578,
                  f.angleUp * 57.29578, f.angleDown * 57.29578);
    return text;
}

// A line when what the layers between do to the periphery changes kind (nothing; the pose; the field of view; the
// image rect), with eye 0's numbers: the debug trail of a misplaced focus area with another layer loaded.
void log_change(const Slot& s, const XrCompositionLayerProjectionView* arrived,
                const XrCompositionLayerProjectionView* carried, const tailmath::Change* change) {
    if (tail.changeLogged && change[0] == tail.lastChange[0] && change[1] == tail.lastChange[1])
        return;
    tail.changeLogged = true;
    tail.lastChange[0] = change[0];
    tail.lastChange[1] = change[1];
    if (!change[0].any() && !change[1].any()) {
        logf("focus_layer tail: frame %llu: the layers between [%s] left the periphery as it was sent: the focus layer "
             "put back over it as sent",
             static_cast<unsigned long long>(tail.tailFrames), tail.between.c_str());
        return;
    }
    const tailmath::Change& c = change[0].any() ? change[0] : change[1];
    const int e = change[0].any() ? 0 : 1;
    const XrRect2Di& sr = s.periphery[e].subImage.imageRect;
    const XrRect2Di& ar = arrived[e].subImage.imageRect;
    logf("focus_layer tail: frame %llu: the layers between [%s] changed the periphery's%s%s%s (eye %d: pose by %.3f deg "
         "%.4f m; fov %s -> %s deg; rect %d,%d %dx%d -> %d,%d %dx%d): the focus layer carried with it (its fov %s -> %s "
         "deg)%s",
         static_cast<unsigned long long>(tail.tailFrames), tail.between.c_str(), c.pose ? " pose" : "",
         c.fov ? " field of view" : "", c.rect ? " image rect" : "", e, c.poseDeg, c.poseM,
         fov_text(s.periphery[e].fov).c_str(), fov_text(arrived[e].fov).c_str(), sr.offset.x, sr.offset.y, sr.extent.width,
         sr.extent.height, ar.offset.x, ar.offset.y, ar.extent.width, ar.extent.height,
         fov_text(s.focusViews[e].fov).c_str(), fov_text(carried[e].fov).c_str(),
         c.fov && c.turned ? "; a turned focus view with a changed field of view: exact at its centre and edge midpoints only"
                           : "");
}

XrResult XRAPI_CALL tailEndFrame(XrSession session, const XrFrameEndInfo* info) {
    const PFN_xrEndFrame down = tail.runtime.EndFrame;
    Slot s;
    bool have = false;
    {
        std::lock_guard guard(tail.mutex);
        if (tail.slot.armed && tail.slot.session == session && info && info->layers) {
            s = tail.slot;
            tail.slot.armed = false;
            tail.slot.reached = true;
            have = true;
        }
    }
    if (!have)
        return down(session, info);  // a frame without the focus layer (or not this layer's: passed on as it is)
    ++tail.tailFrames;
    const int at = tailmath::find_periphery(*info, s.periphery[0].subImage.swapchain, s.periphery[1].subImage.swapchain);
    if (at < 0) {
        if (++tail.lost == 1 || tail.lost % kNoteEvery == 0)
            logf("focus_layer tail: frame %llu: the periphery's layer isn't in the frame below the layers between [%s] "
                 "(%llu such frames): the focus layer left out of it",
                 static_cast<unsigned long long>(tail.tailFrames), tail.between.c_str(),
                 static_cast<unsigned long long>(tail.lost));
        return down(session, info);
    }
    const auto* periphery = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[at]);
    XrCompositionLayerProjectionView views[2];
    tailmath::Change change[2];
    for (int e = 0; e < 2; ++e)
        views[e] = tailmath::carry(s.periphery[e], periphery->views[e], s.focusViews[e], &change[e]);
    log_change(s, periphery->views, views, change);
    XrCompositionLayerProjection focus = s.focus;
    focus.next = nullptr;
    focus.space = periphery->space;  // (its poses were carried in the periphery's own)
    focus.viewCount = 2;
    focus.views = views;
    std::vector<const XrCompositionLayerBaseHeader*> layers(info->layers, info->layers + info->layerCount);
    layers.insert(layers.begin() + at + 1, reinterpret_cast<const XrCompositionLayerBaseHeader*>(&focus));
    XrFrameEndInfo out = *info;
    out.layers = layers.data();
    out.layerCount = static_cast<uint32_t>(layers.size());
    {
        std::lock_guard guard(tail.mutex);
        tail.slot.placed = true;
    }
    return down(session, &out);
}

XrResult XRAPI_CALL tailGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    const PFN_xrGetInstanceProcAddr gipa = tail.runtimeGipa;
    if (!gipa || !name || !function)
        return XR_ERROR_HANDLE_INVALID;
    const XrResult r = gipa(instance, name, function);
    if (XR_SUCCEEDED(r) && *function && std::strcmp(name, "xrEndFrame") == 0) {
        tail.runtime.EndFrame = reinterpret_cast<PFN_xrEndFrame>(*function);
        *function = reinterpret_cast<PFN_xrVoidFunction>(&tailEndFrame);
    }
    return r;
}

XrResult XRAPI_CALL tailCreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo,
                                               XrInstance* instance) {
    if (!layerInfo || !layerInfo->nextInfo || !instance || std::strcmp(layerInfo->nextInfo->layerName, kTailLayerName) != 0)
        return XR_ERROR_INITIALIZATION_FAILED;
    tail.linked = false;
    XrApiLayerCreateInfo nextLayerInfo = *layerInfo;
    nextLayerInfo.nextInfo = layerInfo->nextInfo->next;
    const XrResult r = layerInfo->nextInfo->nextCreateApiLayerInstance(info, &nextLayerInfo, instance);
    if (XR_FAILED(r))
        return r;  // (the layers above may try again with other extensions: linked then)
    const PFN_xrGetInstanceProcAddr gipa = layerInfo->nextInfo->nextGetInstanceProcAddr;
    tail.runtimeGipa = gipa;
    Calls c;
#define SIMQVFR_TAIL_LOAD(name) gipa(*instance, "xr" #name, reinterpret_cast<PFN_xrVoidFunction*>(&c.name));
    SIMQVFR_TAIL_LOAD(CreateSwapchain)
    SIMQVFR_TAIL_LOAD(EnumerateSwapchainImages)
    SIMQVFR_TAIL_LOAD(AcquireSwapchainImage)
    SIMQVFR_TAIL_LOAD(WaitSwapchainImage)
    SIMQVFR_TAIL_LOAD(ReleaseSwapchainImage)
    SIMQVFR_TAIL_LOAD(DestroySwapchain)
    SIMQVFR_TAIL_LOAD(EndFrame)
#undef SIMQVFR_TAIL_LOAD
    tail.runtime = c;
    tail.linked = c.all();
    return r;
}

// ---- This layer's side: the last wrappers of its table --------------------------------------------------------------

XrResult XRAPI_CALL sendCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain) {
    if (focusCreateDepth <= 0)
        return tail.below.CreateSwapchain(session, info, chain);
    const bool direct = tail.linked.load();
    const XrResult r = (direct ? tail.runtime.CreateSwapchain : tail.below.CreateSwapchain)(session, info, chain);
    if (XR_SUCCEEDED(r) && chain && *chain) {
        int slot = -1;
        for (int i = 0; i < kChains && slot < 0; ++i) {
            XrSwapchain none = XR_NULL_HANDLE;
            if (tail.chains[i].compare_exchange_strong(none, *chain))
                slot = i;
        }
        if (slot >= 0)
            tail.direct[slot] = direct;
        if (slot < 0 && direct) {
            // Not to happen (a chain is freed at its destruction and at the session's end). A chain of the runtime's
            // the layers between never saw must not pass through them: made again their way.
            tail.runtime.DestroySwapchain(*chain);
            log_line("focus_layer tail: no room to track the focus layer's swapchain: made through the layers between");
            return tail.below.CreateSwapchain(session, info, chain);
        }
        logf("focus_layer: the focus layer's swapchain %p made %s", static_cast<void*>(*chain),
             direct ? "on the runtime itself, past the layers between (the tail hands its layer over)"
                    : "through the layers below, as every other");
    }
    return r;
}

XrResult XRAPI_CALL sendEnumerateSwapchainImages(XrSwapchain chain, uint32_t capacity, uint32_t* count,
                                                 XrSwapchainImageBaseHeader* images) {
    return (chain_direct(chain) ? tail.runtime.EnumerateSwapchainImages : tail.below.EnumerateSwapchainImages)(
        chain, capacity, count, images);
}

XrResult XRAPI_CALL sendAcquireSwapchainImage(XrSwapchain chain, const XrSwapchainImageAcquireInfo* info, uint32_t* index) {
    return (chain_direct(chain) ? tail.runtime.AcquireSwapchainImage : tail.below.AcquireSwapchainImage)(chain, info, index);
}

XrResult XRAPI_CALL sendWaitSwapchainImage(XrSwapchain chain, const XrSwapchainImageWaitInfo* info) {
    return (chain_direct(chain) ? tail.runtime.WaitSwapchainImage : tail.below.WaitSwapchainImage)(chain, info);
}

XrResult XRAPI_CALL sendReleaseSwapchainImage(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info) {
    return (chain_direct(chain) ? tail.runtime.ReleaseSwapchainImage : tail.below.ReleaseSwapchainImage)(chain, info);
}

XrResult XRAPI_CALL sendDestroySwapchain(XrSwapchain chain) {
    const int i = chain_index(chain);
    const bool direct = i >= 0 && tail.direct[i].load();
    if (i >= 0) {
        tail.chains[i] = XR_NULL_HANDLE;
        tail.direct[i] = false;
    }
    return (direct ? tail.runtime.DestroySwapchain : tail.below.DestroySwapchain)(chain);
}

// A refusal that says nothing about the frame's layers: the session's state or the frame loop's.
bool refusal_of_state(XrResult r) {
    return r == XR_ERROR_SESSION_NOT_RUNNING || r == XR_ERROR_CALL_ORDER_INVALID || r == XR_ERROR_SESSION_LOST ||
           r == XR_ERROR_INSTANCE_LOST || r == XR_ERROR_TIME_INVALID || r == XR_ERROR_SESSION_NOT_READY;
}

// The safety net, on either route: the runtime refused kRefusalsGiveUp frames holding the focus layer in a row.
void note_result(XrResult r) {
    if (XR_SUCCEEDED(r) || refusal_of_state(r)) {
        if (XR_SUCCEEDED(r))
            tail.refusedRun = 0;
        return;
    }
    if (++tail.refusedRun < kRefusalsGiveUp)
        return;
    char why[200];
    std::snprintf(why, sizeof(why),
                  "the runtime refused %d frames in a row that held the focus layer (xrEndFrame result=%d, frame %llu)",
                  tail.refusedRun, static_cast<int>(r), static_cast<unsigned long long>(endFrames));
    give_up(why);
}

XrResult XRAPI_CALL sendEndFrame(XrSession session, const XrFrameEndInfo* info) {
    if (!info || !info->layers || !info->layerCount)
        return tail.below.EndFrame(session, info);
    // The focus layer: a projection layer on one of its swapchains.
    int focusAt = -1;
    bool direct = false;
    for (uint32_t i = 0; i < info->layerCount && focusAt < 0; ++i) {
        const XrCompositionLayerBaseHeader* layer = info->layers[i];
        if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
        if (proj->viewCount != 2 || !proj->views)
            continue;
        const int chain = chain_index(proj->views[0].subImage.swapchain);
        if (chain >= 0) {
            focusAt = static_cast<int>(i);
            direct = tail.direct[chain].load();
        }
    }
    if (focusAt < 0)
        return tail.below.EndFrame(session, info);  // nothing of the focus layer's in this frame
    ++tail.frames;
    if (!direct) {
        // No tail: the frame whole, through whatever is below (the runtime itself, on most installs).
        const XrResult r = tail.below.EndFrame(session, info);
        note_result(r);
        return r;
    }
    // The periphery: the projection layer right under the focus layer's.
    int peripheryAt = -1;
    for (int i = focusAt - 1; i >= 0 && peripheryAt < 0; --i) {
        const XrCompositionLayerBaseHeader* layer = info->layers[i];
        if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION &&
            reinterpret_cast<const XrCompositionLayerProjection*>(layer)->viewCount >= 2 &&
            reinterpret_cast<const XrCompositionLayerProjection*>(layer)->views)
            peripheryAt = i;
    }
    if (peripheryAt < 0 && !tail.noPeripheryAboveLogged) {
        tail.noPeripheryAboveLogged = true;
        logf("focus_layer tail: frame %llu holds the focus layer with no projection layer under it: left out (its "
             "swapchain is unknown to the layers between)",
             static_cast<unsigned long long>(endFrames));
    }
    {
        std::lock_guard guard(tail.mutex);
        tail.slot = Slot{};  // this frame's: nothing of the last one's
    }
    if (peripheryAt >= 0) {
        const auto* focus = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[focusAt]);
        const auto* periphery = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[peripheryAt]);
        std::lock_guard guard(tail.mutex);
        Slot& s = tail.slot;
        s.armed = true;
        s.session = session;
        s.focus = *focus;
        for (int e = 0; e < 2; ++e) {
            s.focusViews[e] = focus->views[e];
            s.focusViews[e].next = nullptr;
            s.periphery[e] = periphery->views[e];
        }
    }
    // The frame without it, for the layers between.
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    layers.reserve(info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i)
        if (static_cast<int>(i) != focusAt)
            layers.push_back(info->layers[i]);
    XrFrameEndInfo out = *info;
    out.layers = layers.data();
    out.layerCount = static_cast<uint32_t>(layers.size());
    const XrResult r = tail.below.EndFrame(session, &out);
    bool reached = false, placed = false;
    {
        std::lock_guard guard(tail.mutex);
        reached = tail.slot.reached;
        placed = tail.slot.placed;
        tail.slot.armed = false;
    }
    if (placed) {
        ++tail.placed;
        tail.unreachedRun = 0;
        note_result(r);
    } else if (XR_SUCCEEDED(r) && peripheryAt >= 0) {
        // The frame went out without its focus layer: a layer between held it back, sent it from another thread, or
        // replaced the periphery's layer. Once is a hiccup; kUnreachedGiveUp in a row, the tail doesn't work here.
        ++tail.unplaced;
        if (++tail.unreachedRun == 1 || tail.unreachedRun == kUnreachedGiveUp)
            logf("focus_layer tail: frame %llu went out without its focus layer (%s; %llu such frames, %d in "
                 "a row)",
                 static_cast<unsigned long long>(endFrames),
                 reached ? "the periphery's layer wasn't in the frame below the layers between"
                         : "the frame never reached the tail inside this xrEndFrame: a layer between held it back or "
                           "sends it later",
                 static_cast<unsigned long long>(tail.unplaced), tail.unreachedRun);
        if (tail.unreachedRun >= kUnreachedGiveUp) {
            char why[200];
            std::snprintf(why, sizeof(why),
                          "%d frames in a row went out without the focus layer with [%s] between (see the lines above)",
                          tail.unreachedRun, tail.between.c_str());
            give_up(why);
        }
    }
    return r;
}

}  // namespace

const XrApiLayerNextInfo* focus_tail_splice(const XrApiLayerNextInfo* own, bool wanted, const char* why) {
    static std::vector<XrApiLayerNextInfo> storage;  // outlives the create call down the chain
    tail.linked = false;
    tail.runtimeGipa = nullptr;
    tail.runtime = Calls{};
    tail.between.clear();
    if (!own)
        return own;
    if (!own->next) {
        log_line("focus_layer tail: not linked: no layer between this one and the runtime (the frame goes down whole)");
        return own;
    }
    size_t count = 0;
    bool vectorxr = false;
    for (const XrApiLayerNextInfo* n = own; n; n = n->next) {
        if (count > 0) {
            tail.between += (tail.between.empty() ? "" : ", ") + std::string(n->layerName);
            vectorxr |= std::strstr(n->layerName, "VECTORXR") != nullptr;
        }
        ++count;
    }
    if (!wanted || vectorxr) {
        logf("focus_layer tail: not linked: %s (layers between: [%s])",
             vectorxr ? "VectorXR is between (its frame generation needs the frame it is handed; focus_layer is off with it)"
                      : (why ? why : "not wanted"),
             tail.between.c_str());
        return own;
    }
    // The chain copied, the tail's node added at its end: the last layer's node now leads to the tail, the tail's to
    // what that layer's led to (the runtime, behind the loader's terminator).
    storage.assign(count + 1, XrApiLayerNextInfo{});
    size_t i = 0;
    for (const XrApiLayerNextInfo* n = own; n; n = n->next, ++i) {
        storage[i] = *n;
        storage[i].next = &storage[i + 1];
    }
    XrApiLayerNextInfo& last = storage[count - 1];
    XrApiLayerNextInfo& node = storage[count];
    node = last;  // the struct's type, version and size; the runtime's functions
    std::snprintf(node.layerName, sizeof(node.layerName), "%s", kTailLayerName);
    node.next = nullptr;
    tail.runtimeGipa = last.nextGetInstanceProcAddr;
    last.nextGetInstanceProcAddr = &tailGetInstanceProcAddr;
    last.nextCreateApiLayerInstance = &tailCreateApiLayerInstance;
    last.next = &node;
    logf("focus_layer tail: linked at the chain's end, right above the runtime, below [%s]: they get the periphery "
         "alone, the focus layer goes to the runtime past them",
         tail.between.c_str());
    return &storage[0];
}

void focus_tail_wrap_dispatch(Dispatch& d) {
    Calls c;
    c.CreateSwapchain = d.CreateSwapchain;
    c.EnumerateSwapchainImages = d.EnumerateSwapchainImages;
    c.AcquireSwapchainImage = d.AcquireSwapchainImage;
    c.WaitSwapchainImage = d.WaitSwapchainImage;
    c.ReleaseSwapchainImage = d.ReleaseSwapchainImage;
    c.DestroySwapchain = d.DestroySwapchain;
    c.EndFrame = d.EndFrame;
    if (!c.all())
        return;
    tail.below = c;
    d.CreateSwapchain = sendCreateSwapchain;
    d.EnumerateSwapchainImages = sendEnumerateSwapchainImages;
    d.AcquireSwapchainImage = sendAcquireSwapchainImage;
    d.WaitSwapchainImage = sendWaitSwapchainImage;
    d.ReleaseSwapchainImage = sendReleaseSwapchainImage;
    d.DestroySwapchain = sendDestroySwapchain;
    d.EndFrame = sendEndFrame;
    for (int i = 0; i < kChains; ++i) {  // a new instance: no chain of the last one's
        tail.chains[i] = XR_NULL_HANDLE;
        tail.direct[i] = false;
    }
    tail.givenUp = false;
    if (tail.runtimeGipa && !tail.linked.load())
        logf("focus_layer tail: linked but not usable (the runtime's swapchain or frame calls weren't found below it): "
             "the frame goes down whole, through [%s]",
             tail.between.c_str());
}

FocusChainScope::FocusChainScope() { ++focusCreateDepth; }
FocusChainScope::~FocusChainScope() { --focusCreateDepth; }

bool focus_tail_linked() { return tail.linked.load(); }

bool focus_layer_given_up() { return tail.givenUp.load(std::memory_order_relaxed); }

void focus_tail_session_ended() {
    if (tail.frames)
        logf("focus_layer: the session's %llu frames with the focus layer%s", static_cast<unsigned long long>(tail.frames),
             !tail.linked.load() ? ""
             : (std::string(": ") + std::to_string(tail.placed) + " put back below [" + tail.between + "], " +
                std::to_string(tail.unplaced) + " went out without it")
                   .c_str());
    {
        std::lock_guard guard(tail.mutex);
        tail.slot = Slot{};
    }
    for (int i = 0; i < kChains; ++i) {  // (the runtime's: gone with the session)
        tail.chains[i] = XR_NULL_HANDLE;
        tail.direct[i] = false;
    }
    tail.givenUp = false;
    tail.frames = tail.placed = tail.unplaced = tail.tailFrames = tail.lost = 0;
    tail.refusedRun = tail.unreachedRun = 0;
    tail.noPeripheryAboveLogged = tail.changeLogged = false;
}

}  // namespace simqvfr::layer
