// XR_APILAYER_SIM_qvfr: logs what the game asks for (views, swapchains, frame submission) and starts the
// log-only engine probes (probe/probe.cpp) at xrCreateSession. With mode=off nothing alters rendering; the
// experiments and QVFR are selected in sim-qvfr.ini. This file has the loader side:
// GetInstanceProcAddr, the layer order and gaze extension checks, CreateApiLayerInstance and the exported
// negotiation; the rest is in src/layer/ (layer.h).
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include "games/adapter.h"
#include "games/game.h"
#include "games/qvfr_off.h"
#include "lang.h"
#include "layer_chain.h"
#include "log.h"
#include "probe/dred.h"
#include "probe/cpp_exceptions.h"
#include "probe/pix_capture.h"
#include "xr.h"
#include "layer/xr_clock.h"
#include "layer/framegen_paced/engine.h"
#include "layer/framegen_paced/hooks.h"
#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/implicit_start.h"
#include "layer/layer.h"
#include "layer/frame_threads.h"
#include "layer/mirror.h"

namespace simqvfr::layer {

void runtime_mark_wrap_dispatch(Dispatch& d);  // (runtime_mark.cpp)

namespace {

// A C++ exception must not cross the C ABI into the loader or the game (std::terminate there): each entry point the
// loader or game gets is this wrapper around ours, which logs and fails the call instead. SEH is not caught.
template <auto F>
struct Guarded;
template <typename... A, XrResult(XRAPI_CALL* F)(A...)>
struct Guarded<F> {
    static XrResult XRAPI_CALL call(A... a) noexcept {
        try {
            return F(a...);
        } catch (const std::exception& e) {
            failed(e.what());
        } catch (...) {
            failed("unknown");
        }
        return XR_ERROR_RUNTIME_FAILURE;
    }
    static void failed(const char* what) noexcept {
        try {
            logf("an exception (%s) inside a layer entry point: the call fails with XR_ERROR_RUNTIME_FAILURE", what);
        } catch (...) {
        }
    }
};

}  // namespace

#define SIMQVFR_INTERCEPT(fn)                                                         \
    if (std::strcmp(name, "xr" #fn) == 0) {                                           \
        *function = reinterpret_cast<PFN_xrVoidFunction>(&Guarded<&layer##fn>::call); \
        return XR_SUCCESS;                                                            \
    }

XrResult XRAPI_CALL layerGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    if (!name || !function)
        return XR_ERROR_VALIDATION_FAILURE;
    SIMQVFR_INTERCEPT(GetInstanceProcAddr)
    // The game's quad view session translated first (offered_quad.cpp): the rest of the layer sees a stereo one.
    if (offered_quad_intercept(name, function))
        return XR_SUCCESS;
    if (next.EndFrame) {
        SIMQVFR_INTERCEPT(EnumerateViewConfigurationViews)
        SIMQVFR_INTERCEPT(CreateSession)
        SIMQVFR_INTERCEPT(DestroySession)
        SIMQVFR_INTERCEPT(BeginSession)
        SIMQVFR_INTERCEPT(EndSession)  // turbo's pending wait joined first (layer/turbo.h)
        SIMQVFR_INTERCEPT(WaitFrame)
        SIMQVFR_INTERCEPT(BeginFrame)
        SIMQVFR_INTERCEPT(CreateSwapchain)
        SIMQVFR_INTERCEPT(EnumerateSwapchainImages)
        SIMQVFR_INTERCEPT(DestroySwapchain)  // the per-swapchain state goes first (layerDestroySwapchain)
        SIMQVFR_INTERCEPT(LocateViews)
        SIMQVFR_INTERCEPT(CreateReferenceSpace)
        SIMQVFR_INTERCEPT(DestroySpace)
        SIMQVFR_INTERCEPT(EndFrame)
        SIMQVFR_INTERCEPT(AcquireSwapchainImage)
        SIMQVFR_INTERCEPT(ReleaseSwapchainImage)
        if (frame_threads_on())  // ([experiment] frame_threads_log: the game's image waits too; else not in its path)
            SIMQVFR_INTERCEPT(WaitSwapchainImage)
        SIMQVFR_INTERCEPT(SuggestInteractionProfileBindings)
        SIMQVFR_INTERCEPT(AttachSessionActionSets)
        SIMQVFR_INTERCEPT(SyncActions)
        if (next.DestroyActionSet)
            SIMQVFR_INTERCEPT(DestroyActionSet)
        SIMQVFR_INTERCEPT(PollEvent)
        if (next.GetVisibilityMaskKHR)
            SIMQVFR_INTERCEPT(GetVisibilityMaskKHR)
    }
    return next.GetInstanceProcAddr ? next.GetInstanceProcAddr(instance, name, function) : XR_ERROR_HANDLE_INVALID;
}

namespace {

// The layers between this one and the runtime. VectorXR's frame generation has to be among them:
// above this layer it would get ACE's four-view image instead of the composed stereo frame.
void log_layer_order(const XrApiLayerNextInfo* below) {
    std::string names;
    bool vectorxrBelow = false;
    for (const XrApiLayerNextInfo* n = below; n; n = n->next) {
        names += names.empty() ? "" : ", ";
        names += n->layerName;
        vectorxrBelow |= std::strstr(n->layerName, "VECTORXR") != nullptr;
    }
    logf("layers below this one: [%s]", names.c_str());
    layersBelow = names;
    experiment.vectorXrLoaded = vectorxrBelow || GetModuleHandleW(L"XR_APILAYER_DIENERTECH_VECTORXR.dll") != nullptr;
    if (!vectorxrBelow && GetModuleHandleW(L"XR_APILAYER_DIENERTECH_VECTORXR.dll"))
        log_line("VectorXR is loaded above this layer: its frame generation would see the game's four-view image; move "
                 "this layer above VectorXR (machine-wide registration, then VectorXR's layer order)");
    // focus_layer hands the runtime two layers (periphery + focus); VectorXR's frame generation works on one composed
    // image: composed as before while VectorXR is loaded (as for Sim-QVFR's own frame generation, config.cpp).
    if (experiment.vectorXrLoaded && experiment.focusLayer) {
        log_line("experiment: focus_layer off for this launch: VectorXR is loaded (its frame generation warps one "
                 "composed image)");
        experiment.focusLayer = 0;
    }
}

// Whether the layer adds XR_EXT_eye_gaze_interaction to the game's instance (layerCreateApiLayerInstance).
enum class GazeExtension {
    Requested,  // the game enables it itself
    Add,        // the runtime (through the layers below) lists it: add it
    Try,        // the list didn't answer: add it, and create the instance without it if that fails
    Absent,     // the runtime doesn't list it: leave the request as it is
};

// `runtimeBelow`: no layer between this one and the runtime. The runtime's list is only asked for then: a layer below
// may not answer before its own xrCreateApiLayerInstance has run (VectorXR forwards the call to a next layer it learns
// of only there, so LMU crashed on a null call), and the Try path needs no list.
GazeExtension gaze_extension(const XrInstanceCreateInfo& info, PFN_xrGetInstanceProcAddr gipa, bool runtimeBelow) {
    for (uint32_t i = 0; i < info.enabledExtensionCount; ++i)
        if (std::strcmp(info.enabledExtensionNames[i], XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0)
            return GazeExtension::Requested;
    if (!runtimeBelow)
        return GazeExtension::Try;
    PFN_xrVoidFunction function = nullptr;
    if (!gipa || XR_FAILED(gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &function)) || !function)
        return GazeExtension::Try;
    const auto enumerate = reinterpret_cast<PFN_xrEnumerateInstanceExtensionProperties>(function);
    uint32_t count = 0;
    if (XR_FAILED(enumerate(nullptr, 0, &count, nullptr)))
        return GazeExtension::Try;
    std::vector<XrExtensionProperties> properties(count, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
    if (count && XR_FAILED(enumerate(nullptr, count, &count, properties.data())))
        return GazeExtension::Try;
    for (const XrExtensionProperties& p : properties)
        if (std::strcmp(p.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0)
            return GazeExtension::Add;
    return GazeExtension::Absent;
}

// Why a game can start flat with this layer loaded: the OpenXR loader negotiates every layer, then can still
// fail xrCreateInstance before the chain reaches this one (a layer named in XR_ENABLE_API_LAYERS whose manifest
// it refuses, an extension nobody provides). The loader prints its reason on the game's stderr, which the launcher
// keeps in the run folder's openxr-loader.log; this log names the layers and says when that happened.
void note_loader_negotiation() {
    const int n = ++loaderNegotiations;
    if (n == 1) {
        char enabled[2048] = {};
        GetEnvironmentVariableA("XR_ENABLE_API_LAYERS", enabled, static_cast<DWORD>(std::size(enabled)));
        logf("OpenXR layers named for this launch: %s", enabled[0] ? enabled : "(none: implicit layers only)");
    } else if (!instanceReachedLayer) {
        log_line("the game's previous xrCreateInstance failed before reaching this layer (no VR: the game starts "
                 "flat). The OpenXR loader's reason is in this launch's run folder, openxr-loader.log");
    }
}

// The layers named in SIM_QVFR_CHAIN, loaded from their manifests in XR_API_LAYER_PATH and linked below
// `self` (layer_chain.h: the launcher does this for a game whose OpenXR loader can't take a list of layers).
// A layer that fails to load is left out and logged, as the loader would. `self` when there is none.
const XrApiLayerNextInfo* chain_layers_below(const XrApiLayerNextInfo* self) {
    static std::vector<XrApiLayerNextInfo> storage;  // outlives the create call down the chain
    wchar_t value[4096] = {}, folder[MAX_PATH * 2] = {};
    const DWORD n = GetEnvironmentVariableW(chain::kChainVariable, value, static_cast<DWORD>(std::size(value)));
    if (n == 0 || n >= std::size(value))
        return self;
    GetEnvironmentVariableW(L"XR_API_LAYER_PATH", folder, static_cast<DWORD>(std::size(folder)));
    std::vector<chain::Layer> layers;
    char names[4096] = {};  // layer names are ASCII
    WideCharToMultiByte(CP_UTF8, 0, value, -1, names, static_cast<int>(std::size(names)), nullptr, nullptr);
    for (const std::string& name : chain::split_names(names)) {
        chain::Layer layer;
        std::string why;
        if (chain::load(folder, name, layer, why)) {
            layers.push_back(layer);
            logf("chain: %s loaded below this layer", name.c_str());
        } else {
            logf("chain: %s left out: %s", name.c_str(), why.c_str());
        }
    }
    return chain::link(layers, self, storage);
}

// OpenXR layers known to pass a quad view session through as it is: they add layers of their own to a frame and touch
// neither the game's views nor its session's view configuration (OpenKneeboard: its kneeboards as quad layers). With
// only these between this layer and the runtime, native quad views ask the runtime itself for its offer, past them
// (issue 29: OpenKneeboard on turned the runtime composition off).
bool passes_quad_views(const char* layerName) {
    static const char* const kKnown[] = {"XR_APILAYER_FREDEMMOTT_OpenKneeboard"};
    for (const char* known : kKnown)
        if (layerName && _stricmp(layerName, known) == 0)
            return true;
    return false;
}

}  // namespace

XrResult XRAPI_CALL layerCreateApiLayerInstance(const XrInstanceCreateInfo* info,
                                                const XrApiLayerCreateInfo* layerInfo, XrInstance* instance) {
    if (!info || !layerInfo || !layerInfo->nextInfo || !instance ||
        std::strcmp(layerInfo->nextInfo->layerName, kLayerName) != 0)
        return XR_ERROR_INITIALIZATION_FAILED;
    instanceReachedLayer = true;
    XrApiLayerCreateInfo nextLayerInfo = *layerInfo;
    // Registered as an implicit layer, so it loads into every OpenXR app: stay silent and pass-through everywhere except
    // a supported game (src/games), before anything of ours runs (the chain below logs and loads other layers' DLLs).
    const games::GameInfo* thisGame = games::current_game();
    if (!thisGame) {
        next = Dispatch{layerInfo->nextInfo->nextGetInstanceProcAddr};
        nextLayerInfo.nextInfo = layerInfo->nextInfo->next;
        return layerInfo->nextInfo->nextCreateApiLayerInstance(info, &nextLayerInfo, instance);
    }
    // This layer's node, with the layers the launcher asked it to chain (SIM_QVFR_CHAIN) linked below it.
    const XrApiLayerNextInfo* own = chain_layers_below(layerInfo->nextInfo);
    nextLayerInfo.nextInfo = own->next;
    PFN_xrGetInstanceProcAddr gipa = own->nextGetInstanceProcAddr;
    // Quad views offered to the game (GameFeatures::quadViewsOffer, offered_quad.cpp): the launcher listed
    // XR_VARJO_quad_views in this launch's manifest; when the game enables it and the runtime doesn't offer it, it is
    // this layer's alone, taken off what goes down. The runtime asked itself past the layers between (as native quad views
    // do below), so a runtime that composes quad views keeps the game's request.
    std::vector<const char*> gameNames;
    XrInstanceCreateInfo gameInfo = *info;
    {
        const XrApiLayerNextInfo* bottom = own;
        while (bottom->next)
            bottom = bottom->next;
        const bool runtimeOffers = extension_offered(bottom->nextGetInstanceProcAddr, true, XR_VARJO_QUAD_VIEWS_EXTENSION_NAME) ==
                                   QuadOffer::Yes;
        if (offered_quad_take(*thisGame, runtimeOffers, *info, gameNames)) {
            gameInfo.enabledExtensionNames = gameNames.data();
            gameInfo.enabledExtensionCount = static_cast<uint32_t>(gameNames.size());
            info = &gameInfo;
        }
    }
    // Eye tracking needs XR_EXT_eye_gaze_interaction on the instance. ACE and X-Plane ask for it themselves; ACC
    // (through OpenComposite) doesn't, so its gaze worked only with a layer below that adds it (Cheeky, OpenXR Toolkit,
    // VectorXR), and failed with none (the eye gaze profile's bindings rejected, XR_ERROR_PATH_UNSUPPORTED). So the
    // layer adds it when the game hasn't and the runtime offers it; with the offer unknown it tries, and creates the
    // instance without it if the runtime refuses.
    const GazeExtension gazeExtension = gaze_extension(*info, gipa, own->next == nullptr);
    // Native quad views ([experiment] native_quad_views=1, layer/native_quad.cpp): XR_VARJO_quad_views on the instance
    // when the runtime offers it (or its offer is unknown: a layer between), for a game with separate views (LMU). Every
    // runtime's offer is logged, wanted or not, so a report says whether the runtime could compose quad views.
    // With it XR_VARJO_foveated_rendering, when offered: the runtime then moves its focus views with the eyes, and the
    // layer takes the gaze from them where the eye gaze extension gives none (runtime_gaze).
    // Auto (native_quad_views=1, the default) asks only when the runtime is known to offer them: with a layer between,
    // an unknown offer would mean a refused instance and a second try on every launch on any runtime; 2 tries then too.
    // Not with VectorXR below (its frame generation works on one composed image).
    // Only layers that pass a quad view session through between (passes_quad_views): the runtime's own list, from the
    // chain's last node (its next is the runtime), which answers before any instance exists as it does directly below.
    const bool runtimeBelow = own->next == nullptr;
    const XrApiLayerNextInfo* last = own;
    bool onlyPassThrough = true;
    std::string passedThrough;
    for (const XrApiLayerNextInfo* n = own->next; n; n = n->next) {
        last = n;
        onlyPassThrough &= passes_quad_views(n->layerName);
        passedThrough += (passedThrough.empty() ? "" : ", ") + std::string(n->layerName);
    }
    const bool runtimeAsked = runtimeBelow || onlyPassThrough;
    PFN_xrGetInstanceProcAddr runtimeGipa = last->nextGetInstanceProcAddr;
    const QuadOffer quadOffer = extension_offered(runtimeGipa, runtimeAsked, XR_VARJO_QUAD_VIEWS_EXTENSION_NAME);
    const QuadOffer foveatedOffer =
        extension_offered(runtimeGipa, runtimeAsked, XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME);
    std::string quadWhy;
    bool quadWanted = native_quad_wanted(&quadWhy) && thisGame->features.nativeQuadViews &&
                      games::adapter_for(thisGame).qvfr_separate_views();
    for (const XrApiLayerNextInfo* n = own->next; n && quadWanted; n = n->next)
        if (std::strstr(n->layerName, "VECTORXR")) {
            quadWanted = false;
            quadWhy = "off with VectorXR below (its frame generation works on one composed image)";
        }
    const bool forceQuad =
        GetPrivateProfileIntW(L"experiment", L"native_quad_views", 1, experiment_ini().c_str()) == 2;
    const bool tryQuad = quadWanted && (quadOffer == QuadOffer::Yes || (forceQuad && quadOffer == QuadOffer::Unknown));
    const bool tryFoveated = tryQuad && foveatedOffer != QuadOffer::No;
    const bool tryGaze = gazeExtension == GazeExtension::Add || gazeExtension == GazeExtension::Try;
    // Frame latency (layer/xr_clock.h): XR_KHR_win32_convert_performance_counter_time puts the runtime's display times
    // and our clock in one. The game's own, or added only with frame generation on and the runtime listing it: asked of
    // the runtime itself (the chain's last node), whatever layers are between (OBSMirror on Willie's Pimax hid the
    // offer, so latency went unmeasured). A refused instance falls back to the game's own request (below).
    bool gameClock = false;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
        gameClock |= std::strcmp(info->enabledExtensionNames[i], XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME) == 0;
    const QuadOffer clockOffer =
        gameClock ? QuadOffer::Yes
                  : extension_offered(runtimeGipa, true, XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
    bool tryClock = !gameClock && clockOffer == QuadOffer::Yes &&
                    GetPrivateProfileIntW(L"experiment", L"framegen", 0, experiment_ini().c_str()) != 0;
    // [experiment] strip_varjo_foveated=1 (a test): the game's own XR_VARJO_foveated_rendering left off the instance (ACE asks
    // for it though it renders without it: 'OpenXR Quad Views eye tracking ... wanted=false'), so the runtime never sees
    // it enabled. To test whether the runtime's handling of a session with it (Pimax) moves focus_layer's layers.
    const bool stripFoveated =
        GetPrivateProfileIntW(L"experiment", L"strip_varjo_foveated", 0, experiment_ini().c_str()) != 0;
    const auto create = [&](bool withGaze, bool withQuad, bool withFoveated) {
        std::vector<const char*> names;
        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
            if (stripFoveated && !withFoveated &&
                std::strcmp(info->enabledExtensionNames[i], XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME) == 0) {
                log_line("experiment: strip_varjo_foveated=1: the game's XR_VARJO_foveated_rendering left off the instance");
                continue;
            }
            names.push_back(info->enabledExtensionNames[i]);
        }
        if (tryClock)
            names.push_back(XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
        if (withGaze)
            names.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
        if (withQuad)
            names.push_back(XR_VARJO_QUAD_VIEWS_EXTENSION_NAME);
        if (withFoveated)
            names.push_back(XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME);
        XrInstanceCreateInfo with = *info;
        with.enabledExtensionCount = static_cast<uint32_t>(names.size());
        with.enabledExtensionNames = names.data();
        return own->nextCreateApiLayerInstance(&with, &nextLayerInfo, instance);
    };
    // Each refusal drops the last addition: foveated rendering, then quad views, then the gaze extension.
    XrResult r = XR_ERROR_EXTENSION_NOT_PRESENT;
    bool quadAdded = false, foveatedAdded = false;
    if (tryFoveated) {
        r = create(tryGaze, true, true);
        quadAdded = foveatedAdded = XR_SUCCEEDED(r);
    }
    if (tryQuad && !quadAdded) {
        r = create(tryGaze, true, false);
        quadAdded = XR_SUCCEEDED(r);
    }
    bool gazeAdded = quadAdded && tryGaze;
    if (!quadAdded && tryGaze) {
        r = create(true, false, false);
        gazeAdded = XR_SUCCEEDED(r);
    }
    if (!quadAdded && !gazeAdded && tryClock) {
        r = create(false, false, false);
        if (XR_FAILED(r))
            tryClock = false;  // refused with it: as the game asked
    }
    if (!quadAdded && !gazeAdded && !tryClock)  // as the game asked (less XR_VARJO_foveated_rendering with strip_varjo_foveated)
        r = stripFoveated ? create(false, false, false) : own->nextCreateApiLayerInstance(info, &nextLayerInfo, instance);
    const bool clockAdded = tryClock && XR_SUCCEEDED(r);
    nativeQuad.extension = quadAdded;
    nativeQuad.foveated = foveatedAdded;
    // Look to show's fades (layer/overlay.cpp): as a colour scale on the cards when the game itself enabled the extension
    // (the layer adds nothing to the instance for it); otherwise re-uploaded in steps.
    for (uint32_t i = 0; XR_SUCCEEDED(r) && i < info->enabledExtensionCount; ++i)
        if (std::strcmp(info->enabledExtensionNames[i], XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME) == 0)
            osd.colorScaleBias = true;
    game = &games::adapter_for(thisGame);
    load_experiment();
    // (A game's QVFR its own start refused, ACE's fingerprints: load_experiment reported it, games/qvfr_off.h.)
    if (experiment.logCppExceptions)
        cpp_exceptions_log_start();
    // A game whose adapter draws the focus views at the D3D12 level (ACE's API path): its early steps, before the game
    // makes its renderer, swap chain or device (single-pass stereo, the sky's pipelines).
    if (experiment.replayProbe)
        if (FocusImages* images = focus_images()) {
            if (experiment.replayProbe == 3 && experiment.replayDlss)
                images->set_dlss_presets(experiment.replayDlssEyePreset, experiment.replayDlssFocusPreset);
            images->early(focus_images_start(nullptr, nullptr));
        }
    // Where the launcher writes live settings while this ACE runs (live_reload).
    runtime_info(L"live_ini", live.ini);
    runtime_info(L"live_pid", std::to_wstring(GetCurrentProcessId()));
    log_layer_order(own->next);
    logf("xrCreateApiLayerInstance app=%s engine=%s extensions=%u result=%d", info->applicationInfo.applicationName,
         info->applicationInfo.engineName, info->enabledExtensionCount, r);
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
        logf("  extension %s", info->enabledExtensionNames[i]);
    switch (gazeExtension) {
    case GazeExtension::Requested: log_line("gaze: the game enables XR_EXT_eye_gaze_interaction itself"); break;
    case GazeExtension::Absent: log_line("gaze: the runtime doesn't offer XR_EXT_eye_gaze_interaction (no eye tracking)"); break;
    case GazeExtension::Add:
    case GazeExtension::Try:
        logf("gaze: XR_EXT_eye_gaze_interaction %s (%s)",
             gazeAdded ? "added for the game" : "NOT added: the runtime refused the instance with it",
             gazeExtension == GazeExtension::Add ? "the runtime offers it" : "the runtime's offer unknown, tried");
        break;
    }
    {
        static const char* const kOffer[] = {"offers them", "doesn't offer them", "offer unknown (a layer between)"};
        const bool hasFeature = thisGame->features.nativeQuadViews;
        if (!runtimeBelow && onlyPassThrough)
            logf("native quad views: only layers that pass quad views through between (%s): the runtime asked past them",
                 passedThrough.c_str());
        logf("native quad views: the runtime %s (XR_VARJO_quad_views); %s%s", kOffer[static_cast<int>(quadOffer)],
             !hasFeature ? "not for this game yet"
             : quadWanted ? (forceQuad ? "native_quad_views=2 (tried even with the offer unknown)" : "auto")
                          : quadWhy.c_str(),
             !tryQuad
                 ? (quadWanted && quadOffer == QuadOffer::Unknown ? ": not asked (native_quad_views=2 asks anyway)" : "")
             : quadAdded ? ": the extension added for the game"
                         : ": NOT added, the runtime refused the instance with it");
        // For the launcher: what the runtime offered and whether this launch asked for them.
        runtime_info(L"quad_views", quadOffer == QuadOffer::Yes ? L"offered" : quadOffer == QuadOffer::No ? L"none" : L"unknown");
        runtime_info(L"quad_views_used", L"0");  // set to 1 when the session runs as a quad view one (native_quad.cpp)
        runtime_info(L"quad_runtime_focus", L"");  // the runtime's own focus views' size, at the first locate (native_quad.cpp)
        if (tryQuad)
            logf("native quad views: foveated rendering (XR_VARJO_foveated_rendering, the runtime's own gaze) %s",
                 foveatedAdded               ? "added"
                 : !tryFoveated              ? "not offered"
                 : quadAdded                 ? "refused by the runtime: gaze from the eye gaze extension only"
                                             : "not added");
    }
    if (XR_FAILED(r))
        return r;
    // Before ACE creates its D3D12 device and renderer, so renderer init sees the patched mode.
    if (experiment.dred)
        dred_enable();
    if (experiment.d3d12Debug)
        d3d12_debug_enable(experiment.gpuValidation);
    if (experiment.pixCaptureFrame || experiment.pixCaptureHotkey)  // before ACE creates its D3D12 device
        pix_capture_load(experiment.pixCaptureFrame);
    game->instance_created(live.ini.c_str(), experiment.mode);
    if (!experiment.views4 && game->adapter_qvfr()) {  // QVFR in the adapter (RF2): its focus box and sizes, at once
        game->qvfr_set_live(experiment.focusFraction.load(), experiment.focus_y(), 1.0 + experiment.feather.load(),
                            experiment.gaze.load());
        const Views4Sizes sizes =
            views4_sizes(live.ini.c_str(), experiment.focusFraction.load(), experiment.focusFractionY.load());
        game->qvfr_set_density(sizes.outer, sizes.focus, sizes.focusHeight);
        game->qvfr_set_regulator(read_regulator(live.ini.c_str()), sizes.density);
        game->qvfr_set_focus_look(experiment.feather.load(), experiment.cornerRadius.load(), experiment.border.load(),
                                  experiment.borderColor,
                                  experiment.gaze.load() ? experiment.gazeOffsetY.load() : experiment.fixedOffsetY.load());
        game->qvfr_set_sharpness(experiment.sharpen.load() / 100.0);  // [quad] sharpen_percent
    }
    if (experiment.views4) {
        games::QvfrStart start;
        start.layout = experiment.views4Layout;
        start.focusFraction = experiment.views4EyeCamera ? 0.0 : experiment.box_x();
        start.focusFractionY = experiment.box_y();
        start.dlssLive = experiment.views4DlssLive;
        // The cull box: the focus box plus its feather band plus a gaze-latency allowance.
        start.focusCull = experiment.views4FocusCull;
        start.focusCullScale = 1.0 + experiment.feather + experiment.views4FocusCullMargin;
        start.focusCullGaze = experiment.gaze && experiment.composing();  // gaze turns only when composing
        start.ini = live.ini.c_str();
        if (game_features().gpuRegulator) { const Views4Sizes sizes = views4_sizes(live.ini.c_str(), experiment.focusFraction.load(), experiment.focusFractionY.load()); game->qvfr_set_regulator(read_regulator(live.ini.c_str()), sizes.density); }
        // [experiment] qvfr_off_test=1 (development builds; games/qvfr_off.h): refused as on a build the game's start
        // doesn't know, so its notice can be checked without a game update.
        const bool forcedOff = games::qvfr_off_test_start() && !games::qvfr_off_reported();
        if (forcedOff) {
            log_line("experiment: QVFR's start skipped: [experiment] qvfr_off_test=1");
            games::qvfr_off(games::QvfrOffReason::GameBuild, "forced by [experiment] qvfr_off_test");
        }
        if (forcedOff || !game->qvfr_start(start)) qvfr_refused_at_start();
    }
    Dispatch d;
    d.GetInstanceProcAddr = gipa;
    bool ok = true;
#define SIMQVFR_LOAD(fn) ok &= XR_SUCCEEDED(gipa(*instance, "xr" #fn, reinterpret_cast<PFN_xrVoidFunction*>(&d.fn))) && d.fn;
    SIMQVFR_LOAD(EnumerateViewConfigurationViews)
    SIMQVFR_LOAD(CreateSession)
    SIMQVFR_LOAD(DestroySession)
    SIMQVFR_LOAD(BeginSession)
    SIMQVFR_LOAD(EndSession)
    SIMQVFR_LOAD(WaitFrame)
    SIMQVFR_LOAD(BeginFrame)
    SIMQVFR_LOAD(CreateSwapchain)
    SIMQVFR_LOAD(EnumerateSwapchainImages)
    SIMQVFR_LOAD(LocateViews)
    SIMQVFR_LOAD(EndFrame)
    SIMQVFR_LOAD(AcquireSwapchainImage)
    SIMQVFR_LOAD(WaitSwapchainImage)
    SIMQVFR_LOAD(ReleaseSwapchainImage)
    SIMQVFR_LOAD(StringToPath)
    SIMQVFR_LOAD(CreateActionSet)
    SIMQVFR_LOAD(CreateAction)
    SIMQVFR_LOAD(SuggestInteractionProfileBindings)
    SIMQVFR_LOAD(AttachSessionActionSets)
    SIMQVFR_LOAD(SyncActions)
    SIMQVFR_LOAD(PollEvent)
    SIMQVFR_LOAD(CreateActionSpace)
    SIMQVFR_LOAD(LocateSpace)
    SIMQVFR_LOAD(CreateReferenceSpace)
    SIMQVFR_LOAD(DestroySpace)
    SIMQVFR_LOAD(DestroySwapchain)
    SIMQVFR_LOAD(GetActionStateBoolean)
    SIMQVFR_LOAD(GetActionStateVector2f)
    SIMQVFR_LOAD(GetActionStatePose)
    SIMQVFR_LOAD(GetCurrentInteractionProfile)
    SIMQVFR_LOAD(PathToString)
#undef SIMQVFR_LOAD
    gipa(*instance, "xrDestroyActionSet", reinterpret_cast<PFN_xrVoidFunction*>(&d.DestroyActionSet));
    gipa(*instance, "xrGetVisibilityMaskKHR", reinterpret_cast<PFN_xrVoidFunction*>(&d.GetVisibilityMaskKHR));
    // The paced frame generator ([experiment] framegen_engine): in the runtime's place for everything above.
    // Its D3D12 twin first, for a game whose mod asks (framegen_engine_d3d12=paced; default core: nothing of it in
    // place, `d` as it was), so such a game's log names one engine, not the D3D11 one's "core" before it.
    const bool paced12 = ok && experiment.framegen &&
                         framegen_paced_d3d12::wrap_if_selected(d, live.ini.c_str(), game, read_live(live.ini.c_str()));
    if (paced12) {  // the display's rate, for a change of refresh, only where the game enabled the extension itself
        PFN_xrGetDisplayRefreshRateFB rate = nullptr;
        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
            if (std::strcmp(info->enabledExtensionNames[i], XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME) == 0)
                gipa(*instance, "xrGetDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction*>(&rate));
        framegen_paced_d3d12::set_display_rate(rate);
    }
    if (ok && !paced12 && experiment.framegen && framegen_paced::selected(live.ini.c_str(), game->info())) {
        framegen_paced::wrap_dispatch(d, read_live(live.ini.c_str()));
        // The display's rate, for a change of refresh, only where the game enabled the extension itself.
        PFN_xrGetDisplayRefreshRateFB rate = nullptr;
        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
            if (std::strcmp(info->enabledExtensionNames[i], XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME) == 0)
                gipa(*instance, "xrGetDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction*>(&rate));
        framegen_paced::set_display_rate(rate);
    }
    // The frame trace also for a D3D12 session the paced engine doesn't run (a baseline), above the engine: only with its
    // key not 0 at the launch.
    if (ok) framegen_paced_d3d12::trace::wrap_trace_only(d, live.ini.c_str());
    if (ok && (experiment.views4 || experiment.measure)) {  // time what runs below this layer (report_cpu_times)
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        cpu.msPerTick = 1000.0 / static_cast<double>(frequency.QuadPart);
        cpu.realEndFrame = d.EndFrame;
        cpu.realLocateViews = d.LocateViews;
        d.EndFrame = timedEndFrameBelow;
        d.LocateViews = timedLocateViewsBelow;
    }
    // The clean mirror (layer/mirror.h): the calls below this layer wrapped, so it sees the final images whoever
    // submits them (the game, or the layer's own output chains).
    if (ok)
        mirror_wrap_dispatch(d);
    // Every call into the runtime marked on its thread (runtime_mark.cpp): the copies made inside one are never taken
    // for the game's.
    if (ok)
        runtime_mark_wrap_dispatch(d);
    next = ok ? d : Dispatch{gipa};
    if (!ok)
        log_line("missing downstream functions; pass-through only");
    else
        gaze_init(*instance, gazeExtension == GazeExtension::Requested || gazeAdded);
    xr_clock::install(ok ? *instance : XR_NULL_HANDLE, gipa, gameClock || clockAdded);
    logf("latency: the runtime's clock against ours %s",
         xr_clock::known()   ? (gameClock ? "through the game's XR_KHR_win32_convert_performance_counter_time"
                                          : "through XR_KHR_win32_convert_performance_counter_time (added for frame latency)")
         : clockOffer == QuadOffer::No ? "unknown: the runtime doesn't offer XR_KHR_win32_convert_performance_counter_time"
         : tryClock || clockAdded ? "unknown: the conversion wasn't found"
                                  : "unknown (frame generation off, or the runtime's offer unknown: not asked)");
    if (ok)
        submit_trace_install();  // the last before whatever is below: the frame as it is handed down
    if (ok)
        eye_off_install();  // right above the runtime: it sees the frame as the runtime will
    if (ok)
        native_quad_install(*instance, gipa);  // its wrappers below everything else of this layer's but eye off's
    else
        nativeQuad.extension = false;
    if (ok)
        offered_quad_install(*instance, gipa);  // the game's quad view session, translated above everything else
    else
        offeredQuad.active = false;
    return r;
}

}  // namespace simqvfr::layer

extern "C" __declspec(dllexport) XrResult XRAPI_CALL
xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loaderInfo, const char* layerName,
                                   XrNegotiateApiLayerRequest* request) {
    if (!loaderInfo || !layerName || !request || std::strcmp(layerName, simqvfr::layer::kLayerName) != 0 ||
        loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION)
        return XR_ERROR_INITIALIZATION_FAILED;
    // A game another program starts (Assetto Corsa from Content Manager): the layer makes the launcher's context itself,
    // before the first log line and before anything reads the SIM_QVFR_* variables (layer/implicit_start.h).
    simqvfr::layer::implicit::run();
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = XR_API_VERSION_1_0;
    request->getInstanceProcAddr = &simqvfr::layer::Guarded<&simqvfr::layer::layerGetInstanceProcAddr>::call;
    request->createApiLayerInstance = &simqvfr::layer::Guarded<&simqvfr::layer::layerCreateApiLayerInstance>::call;
    if (simqvfr::layer::is_game_process()) {
        // The game's code is patched to point into this module and our threads run in it: pinned, the loader's
        // FreeLibrary (instance destroyed, a failed create) can't unload it under them.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&xrNegotiateLoaderApiLayerInterface), &pinned);
        simqvfr::log_line("Loader negotiated API layer interface v1 (Sim-QVFR probe build)");
        simqvfr::layer::note_loader_negotiation();
    }
    return XR_SUCCESS;
}
