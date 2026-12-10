// Offline check of the focus layer's tail (src/layer/focus_tail.h) on a fake chain: this layer, a pass-through layer,
// a layer that does what OpenXR Toolkit does (every projection layer's field of view overwritten, every swapchain
// counted, a frame held back on demand), and a fake runtime that records what reaches it.
//
// What it proves: the tail is called right above the runtime; the focus layer's swapchain never passes the layers
// between; they get the frame without the focus layer; the runtime gets it back right over the periphery, carried
// over by what the layers between did; and the safety net turns the focus layer off (refused frames, frames that
// never reach the tail).
#include <cstring>
#include <vector>

#include "layer/focus_tail.h"
#include "layer/focus_tail_math.h"
#include "layer/layer.h"
#include "test_util.h"

using namespace simqvfr;
using namespace simqvfr::layer;

namespace {

std::vector<std::string> visited;

// ---- The fake runtime -------------------------------------------------------------------------------------------------
struct Runtime {
    int created = 0, destroyed = 0, frames = 0;
    XrResult endFrameResult = XR_SUCCESS;
    std::vector<XrStructureType> types;                // the last frame's layers
    std::vector<XrCompositionLayerProjectionView> v0;  // ... each projection layer's eye 0 view
} rt;

XrResult XRAPI_CALL rtCreateSwapchain(XrSession, const XrSwapchainCreateInfo*, XrSwapchain* chain) {
    *chain = reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(0x1000 + ++rt.created));
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rtEnumerate(XrSwapchain, uint32_t, uint32_t* count, XrSwapchainImageBaseHeader*) {
    *count = 3;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rtAcquire(XrSwapchain, const XrSwapchainImageAcquireInfo*, uint32_t* index) {
    *index = 0;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rtWait(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL rtRelease(XrSwapchain, const XrSwapchainImageReleaseInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL rtDestroy(XrSwapchain) {
    ++rt.destroyed;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rtEndFrame(XrSession, const XrFrameEndInfo* info) {
    ++rt.frames;
    rt.types.clear();
    rt.v0.clear();
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        rt.types.push_back(info->layers[i]->type);
        if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            rt.v0.push_back(reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i])->views[0]);
    }
    return rt.endFrameResult;
}

XrResult XRAPI_CALL runtimeGipa(XrInstance, const char* name, PFN_xrVoidFunction* function) {
    *function = nullptr;
#define RT(n, f)                                             \
    if (std::strcmp(name, n) == 0)                           \
        *function = reinterpret_cast<PFN_xrVoidFunction>(f);
    RT("xrCreateSwapchain", &rtCreateSwapchain)
    RT("xrEnumerateSwapchainImages", &rtEnumerate)
    RT("xrAcquireSwapchainImage", &rtAcquire)
    RT("xrWaitSwapchainImage", &rtWait)
    RT("xrReleaseSwapchainImage", &rtRelease)
    RT("xrDestroySwapchain", &rtDestroy)
    RT("xrEndFrame", &rtEndFrame)
#undef RT
    return *function ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}

// What the loader puts at the bottom: the runtime's xrCreateInstance behind the terminator.
XrResult XRAPI_CALL runtimeCreate(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo* layerInfo, XrInstance* instance) {
    visited.push_back(layerInfo->nextInfo ? "runtime (with a node left over)" : "runtime");
    *instance = reinterpret_cast<XrInstance>(static_cast<uintptr_t>(0x1234));
    return XR_SUCCESS;
}

// ---- The layers between: A passes everything on; B is the Toolkit-like one ----------------------------------------------
struct Between {
    PFN_xrGetInstanceProcAddr nextGipa = nullptr;
    PFN_xrCreateSwapchain nextCreateSwapchain = nullptr;
    PFN_xrEndFrame nextEndFrame = nullptr;
    int swapchainsSeen = 0, framesSeen = 0, projectionLayersSeen = 0;
    bool changeFov = false, holdBack = false;
} layerA, layerB;

const XrFovf kToolkitFov{-0.60f, 0.62f, 0.55f, -0.50f};  // what B writes into every projection view

template <Between* L>
XrResult XRAPI_CALL betweenCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain) {
    ++L->swapchainsSeen;
    return L->nextCreateSwapchain(session, info, chain);
}

template <Between* L>
XrResult XRAPI_CALL betweenEndFrame(XrSession session, const XrFrameEndInfo* info) {
    ++L->framesSeen;
    if (L->holdBack)
        return XR_SUCCESS;  // (a layer that sends its frames later, from a thread of its own)
    std::vector<XrCompositionLayerProjection> projections(info->layerCount);
    std::vector<std::vector<XrCompositionLayerProjectionView>> views(info->layerCount);
    std::vector<const XrCompositionLayerBaseHeader*> layers(info->layers, info->layers + info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            continue;
        ++L->projectionLayersSeen;
        if (!L->changeFov)
            continue;
        projections[i] = *reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
        views[i].assign(projections[i].views, projections[i].views + projections[i].viewCount);
        for (XrCompositionLayerProjectionView& v : views[i])
            v.fov = kToolkitFov;  // "Patch the FOV if it was overriden": every projection layer, whatever it holds
        projections[i].views = views[i].data();
        layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections[i]);
    }
    XrFrameEndInfo out = *info;
    out.layers = layers.data();
    return L->nextEndFrame(session, &out);
}

template <Between* L>
XrResult XRAPI_CALL betweenGipa(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    if (std::strcmp(name, "xrCreateSwapchain") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&betweenCreateSwapchain<L>);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrEndFrame") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&betweenEndFrame<L>);
        return XR_SUCCESS;
    }
    return L->nextGipa(instance, name, function);
}

// A layer's xrCreateApiLayerInstance, as mbucchia's and Cheeky's do it: its own node or refuse, then down, then its
// own table from the next layer's xrGetInstanceProcAddr.
template <Between* L, int N>
XrResult XRAPI_CALL betweenCreate(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo,
                                  XrInstance* instance) {
    static const char* const kNames[] = {"XR_APILAYER_A", "XR_APILAYER_MBUCCHIA_toolkit"};
    if (!layerInfo || !layerInfo->nextInfo || std::strcmp(layerInfo->nextInfo->layerName, kNames[N]) != 0)
        return XR_ERROR_INITIALIZATION_FAILED;
    visited.push_back(kNames[N]);
    XrApiLayerCreateInfo next = *layerInfo;
    next.nextInfo = layerInfo->nextInfo->next;
    const XrResult r = layerInfo->nextInfo->nextCreateApiLayerInstance(info, &next, instance);
    if (XR_FAILED(r))
        return r;
    L->nextGipa = layerInfo->nextInfo->nextGetInstanceProcAddr;
    L->nextGipa(*instance, "xrCreateSwapchain", reinterpret_cast<PFN_xrVoidFunction*>(&L->nextCreateSwapchain));
    L->nextGipa(*instance, "xrEndFrame", reinterpret_cast<PFN_xrVoidFunction*>(&L->nextEndFrame));
    return r;
}

// ---- This layer's part, as xr_layer.cpp does it ---------------------------------------------------------------------------
XrApiLayerNextInfo node(const char* name, PFN_xrGetInstanceProcAddr gipa, PFN_xrCreateApiLayerInstance create,
                        XrApiLayerNextInfo* next) {
    XrApiLayerNextInfo n{};
    n.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
    n.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
    n.structSize = sizeof(XrApiLayerNextInfo);
    std::snprintf(n.layerName, sizeof(n.layerName), "%s", name);
    n.nextGetInstanceProcAddr = gipa;
    n.nextCreateApiLayerInstance = create;
    n.next = next;
    return n;
}

// The chain [this layer, A, B (as named)], the instance made through it, this layer's table loaded and wrapped.
struct Chain {
    XrApiLayerNextInfo nodes[3];
    Dispatch d;
    XrInstance instance = XR_NULL_HANDLE;
    bool create(bool wanted) {
        visited.clear();
        rt = Runtime{};
        layerA = Between{};
        layerB = Between{};
        // Each node: the layer's name and the functions of what is below it (the loader's list).
        nodes[2] = node("XR_APILAYER_MBUCCHIA_toolkit", &runtimeGipa, &runtimeCreate, nullptr);
        nodes[1] = node("XR_APILAYER_A", &betweenGipa<&layerB>, &betweenCreate<&layerB, 1>, &nodes[2]);
        nodes[0] = node("XR_APILAYER_SIM_qvfr", &betweenGipa<&layerA>, &betweenCreate<&layerA, 0>, &nodes[1]);
        const XrApiLayerNextInfo* own = &nodes[0];
        XrApiLayerCreateInfo layerInfo{};
        layerInfo.nextInfo = focus_tail_splice(own, wanted, "the test")->next;
        XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
        if (XR_FAILED(own->nextCreateApiLayerInstance(&info, &layerInfo, &instance)))
            return false;
        d = Dispatch{};
        const PFN_xrGetInstanceProcAddr gipa = own->nextGetInstanceProcAddr;
#define LOAD(name) gipa(instance, "xr" #name, reinterpret_cast<PFN_xrVoidFunction*>(&d.name));
        LOAD(CreateSwapchain)
        LOAD(EnumerateSwapchainImages)
        LOAD(AcquireSwapchainImage)
        LOAD(WaitSwapchainImage)
        LOAD(ReleaseSwapchainImage)
        LOAD(DestroySwapchain)
        LOAD(EndFrame)
#undef LOAD
        focus_tail_wrap_dispatch(d);
        return true;
    }
};

const XrSession kSession = reinterpret_cast<XrSession>(static_cast<uintptr_t>(0x77));

XrCompositionLayerProjectionView view(XrSwapchain chain, const XrFovf& fov, int32_t x, int32_t w, int32_t h) {
    XrCompositionLayerProjectionView v{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
    v.pose.orientation = {0, 0, 0, 1};
    v.pose.position = {0.03f, 1.2f, 0.1f};
    v.fov = fov;
    v.subImage.swapchain = chain;
    v.subImage.imageRect = {{x, 0}, {w, h}};
    return v;
}

// A frame as views4_submit sends it: the periphery, the focus layer over it, a menu quad on top.
struct Frame {
    XrCompositionLayerProjectionView peripheryViews[2], focusViews[2];
    XrCompositionLayerProjection periphery{XR_TYPE_COMPOSITION_LAYER_PROJECTION}, focus{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad menu{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[3];
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    Frame(XrSwapchain eyes, XrSwapchain focusChain) {
        const XrFovf eye{-0.9f, 0.8f, 0.85f, -0.85f};
        const XrFovf box{-0.25f, 0.15f, 0.2f, -0.18f};  // the eye's own pose, an off-centre field of view
        for (int e = 0; e < 2; ++e) {
            peripheryViews[e] = view(eyes, eye, e * 1000, 1000, 1200);
            focusViews[e] = view(focusChain, box, e * 800, 800, 760);
        }
        periphery.viewCount = focus.viewCount = 2;
        periphery.views = peripheryViews;
        focus.views = focusViews;
        focus.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&periphery);
        layers[1] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&focus);
        layers[2] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&menu);
        info.layerCount = 3;
        info.layers = layers;
    }
};

bool same_fov(const XrFovf& a, const XrFovf& b, float eps = 1e-5f) {
    return std::fabs(a.angleLeft - b.angleLeft) <= eps && std::fabs(a.angleRight - b.angleRight) <= eps &&
           std::fabs(a.angleUp - b.angleUp) <= eps && std::fabs(a.angleDown - b.angleDown) <= eps;
}

XrSwapchain make_chain(Chain& c, bool focus) {
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    XrSwapchain chain = XR_NULL_HANDLE;
    if (focus) {
        const FocusChainScope scope;
        c.d.CreateSwapchain(kSession, &info, &chain);
    } else {
        c.d.CreateSwapchain(kSession, &info, &chain);
    }
    return chain;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    Chain c;
    // 1. Linked: the order of the create calls, the tail right above the runtime.
    check(c.create(true), "linked: the instance is made through the spliced chain");
    check(visited == std::vector<std::string>{"XR_APILAYER_A", "XR_APILAYER_MBUCCHIA_toolkit", "runtime"},
          "linked: every layer between found its own node, the runtime got none left over");
    check(focus_tail_linked(), "linked: the tail reached the runtime's swapchain and frame calls");
    // 2. Swapchains: the game's pass the layers between, the focus layer's doesn't.
    const XrSwapchain eyes = make_chain(c, false);
    check(layerA.swapchainsSeen == 1 && layerB.swapchainsSeen == 1 && rt.created == 1,
          "the game's swapchain passes both layers between");
    const XrSwapchain focusChain = make_chain(c, true);
    check(layerA.swapchainsSeen == 1 && layerB.swapchainsSeen == 1 && rt.created == 2 && focusChain != XR_NULL_HANDLE,
          "the focus layer's swapchain is made on the runtime, unseen by the layers between");
    // 3. A frame, the layers between passive: the runtime gets all three layers, the focus layer bit for bit.
    {
        Frame f(eyes, focusChain);
        const XrResult r = c.d.EndFrame(kSession, &f.info);
        check(XR_SUCCEEDED(r) && layerB.framesSeen == 1 && layerB.projectionLayersSeen == 1,
              "passive: the layers between got one projection layer (the periphery), not the focus layer");
        check(rt.types == std::vector<XrStructureType>{XR_TYPE_COMPOSITION_LAYER_PROJECTION,
                                                       XR_TYPE_COMPOSITION_LAYER_PROJECTION,
                                                       XR_TYPE_COMPOSITION_LAYER_QUAD},
              "passive: the runtime got periphery, focus, menu, in that order");
        check(rt.v0.size() == 2 && rt.v0[1].subImage.swapchain == focusChain &&
                  std::memcmp(&rt.v0[1].fov, &f.focusViews[0].fov, sizeof(XrFovf)) == 0 &&
                  std::memcmp(&rt.v0[1].pose, &f.focusViews[0].pose, sizeof(XrPosef)) == 0,
              "passive: the focus view reached the runtime exactly as sent");
    }
    // 4. The Toolkit-like layer overwrites the field of view: the focus layer follows the periphery.
    {
        layerB.changeFov = true;
        Frame f(eyes, focusChain);
        const XrResult r = c.d.EndFrame(kSession, &f.info);
        XrCompositionLayerProjectionView arrived = f.peripheryViews[0];
        arrived.fov = kToolkitFov;
        const XrCompositionLayerProjectionView expect =
            tailmath::carry(f.peripheryViews[0], arrived, f.focusViews[0], nullptr);
        check(XR_SUCCEEDED(r) && rt.v0.size() == 2 && same_fov(rt.v0[0].fov, kToolkitFov),
              "fov overwritten: the periphery reached the runtime with the other layer's field of view");
        check(rt.v0.size() == 2 && same_fov(rt.v0[1].fov, expect.fov) && !same_fov(rt.v0[1].fov, kToolkitFov) &&
                  !same_fov(rt.v0[1].fov, f.focusViews[0].fov),
              "fov overwritten: the focus view was carried by the same change (not overwritten, not left as sent)");
        // The focus box keeps its place in the periphery's image: its left edge at the same fraction of the eye's width.
        const auto frac = [](const XrFovf& outer, float angle) {
            return (std::tan(angle) - std::tan(outer.angleLeft)) / (std::tan(outer.angleRight) - std::tan(outer.angleLeft));
        };
        check(rt.v0.size() == 2 &&
                  close_to(frac(f.peripheryViews[0].fov, f.focusViews[0].fov.angleLeft),
                           frac(rt.v0[0].fov, rt.v0[1].fov.angleLeft), 1e-5) &&
                  close_to(frac(f.peripheryViews[0].fov, f.focusViews[0].fov.angleRight),
                           frac(rt.v0[0].fov, rt.v0[1].fov.angleRight), 1e-5),
              "fov overwritten: the box covers the same part of the periphery's image as before");
        layerB.changeFov = false;
    }
    // 5. The safety net: three refused frames in a row turn the focus layer off; a session's end resets it.
    {
        Frame f(eyes, focusChain);
        rt.endFrameResult = XR_ERROR_LAYER_INVALID;
        c.d.EndFrame(kSession, &f.info);
        c.d.EndFrame(kSession, &f.info);
        check(!focus_layer_given_up(), "refused: two refused frames keep the focus layer");
        const XrResult r = c.d.EndFrame(kSession, &f.info);
        check(r == XR_ERROR_LAYER_INVALID && focus_layer_given_up(),
              "refused: the third in a row turns it off (the game still gets the runtime's answer)");
        focus_tail_session_ended();
        rt.endFrameResult = XR_SUCCESS;
        check(!focus_layer_given_up(), "a session's end: the next session tries the focus layer again");
    }
    // 6. A refusal about the session's state isn't the focus layer's fault.
    {
        const XrSwapchain focus2 = make_chain(c, true);
        Frame f(eyes, focus2);
        rt.endFrameResult = XR_ERROR_SESSION_NOT_RUNNING;
        for (int i = 0; i < 5; ++i)
            c.d.EndFrame(kSession, &f.info);
        rt.endFrameResult = XR_SUCCESS;
        check(!focus_layer_given_up(), "refused for the session's state (not running): the focus layer stays");
        // 7. A layer between that holds the frames back: 90 in a row without the focus layer turn it off.
        layerB.holdBack = true;
        for (int i = 0; i < 89; ++i)
            c.d.EndFrame(kSession, &f.info);
        check(!focus_layer_given_up(), "held back: 89 frames without the focus layer keep trying");
        c.d.EndFrame(kSession, &f.info);
        check(focus_layer_given_up(), "held back: the 90th turns the focus layer off (composed from then on)");
        layerB.holdBack = false;
        focus_tail_session_ended();
        // 8. The swapchain's destruction goes to the runtime, not through the layers between.
        const int before = rt.destroyed;
        c.d.DestroySwapchain(focus2);
        check(rt.destroyed == before + 1, "the focus layer's swapchain is destroyed on the runtime");
    }
    // 9. Not wanted ([experiment] focus_layer_tail=0): the chain as it was, the frame whole through the layers between.
    {
        check(c.create(false) && !focus_tail_linked(), "not wanted: the chain is left as the loader made it");
        check(visited == std::vector<std::string>{"XR_APILAYER_A", "XR_APILAYER_MBUCCHIA_toolkit", "runtime"},
              "not wanted: the same create calls");
        const XrSwapchain eyes2 = make_chain(c, false);
        const XrSwapchain focus2 = make_chain(c, true);
        check(layerB.swapchainsSeen == 2, "not wanted: the focus layer's swapchain passes the layers between");
        Frame f(eyes2, focus2);
        c.d.EndFrame(kSession, &f.info);
        check(layerB.projectionLayersSeen == 2 && rt.types.size() == 3,
              "not wanted: the layers between get both projection layers, as in 2.0.3");
        rt.endFrameResult = XR_ERROR_LAYER_INVALID;
        for (int i = 0; i < 3; ++i)
            c.d.EndFrame(kSession, &f.info);
        check(focus_layer_given_up(), "not wanted: three refused frames still turn the focus layer off");
        focus_tail_session_ended();
    }
    // 10. VectorXR between: never linked.
    {
        XrApiLayerNextInfo vx = node("XR_APILAYER_VECTORXR_framegen", &runtimeGipa, &runtimeCreate, nullptr);
        XrApiLayerNextInfo own = node("XR_APILAYER_SIM_qvfr", &runtimeGipa, &runtimeCreate, &vx);
        check(focus_tail_splice(&own, true, "the test") == &own && !focus_tail_linked(), "VectorXR between: not linked");
    }
    // 11. No layer between: nothing to link.
    {
        XrApiLayerNextInfo alone = node("XR_APILAYER_SIM_qvfr", &runtimeGipa, &runtimeCreate, nullptr);
        check(focus_tail_splice(&alone, true, "the test") == &alone && !focus_tail_linked(),
              "no layer between this one and the runtime: nothing linked");
    }
    return test_result();
}
