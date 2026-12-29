// The queue probe's OpenXR side: which runtime the process uses (only by XR_RUNTIME_JSON in its own environment,
// nothing on the PC is changed), which API layers the PC has and which this run keeps, the OpenXR loader loaded from
// beside the exe, and an instance with XR_KHR_D3D12_enable on the head-mounted system.
#pragma once

#include <windows.h>

#include <d3d12.h>

#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <string>

namespace simqvfr::queue_probe {

#define QUEUE_PROBE_XR_FUNCTIONS(X)      \
    X(xrDestroyInstance)                 \
    X(xrGetInstanceProperties)           \
    X(xrResultToString)                  \
    X(xrGetSystem)                       \
    X(xrGetSystemProperties)             \
    X(xrEnumerateViewConfigurationViews) \
    X(xrCreateSession)                   \
    X(xrDestroySession)                  \
    X(xrBeginSession)                    \
    X(xrEndSession)                      \
    X(xrRequestExitSession)              \
    X(xrPollEvent)                       \
    X(xrCreateReferenceSpace)            \
    X(xrDestroySpace)                    \
    X(xrEnumerateSwapchainFormats)       \
    X(xrCreateSwapchain)                 \
    X(xrDestroySwapchain)                \
    X(xrEnumerateSwapchainImages)        \
    X(xrAcquireSwapchainImage)           \
    X(xrWaitSwapchainImage)              \
    X(xrReleaseSwapchainImage)           \
    X(xrWaitFrame)                       \
    X(xrBeginFrame)                      \
    X(xrEndFrame)                        \
    X(xrLocateViews)                     \
    X(xrGetD3D12GraphicsRequirementsKHR)

struct Xr {
    HMODULE loader = nullptr;  // the process's one loader, kept loaded across phases
    PFN_xrGetInstanceProcAddr getProcAddr = nullptr;
    PFN_xrEnumerateApiLayerProperties enumerateLayers = nullptr;
    PFN_xrEnumerateInstanceExtensionProperties enumerateExtensions = nullptr;
    PFN_xrCreateInstance createInstance = nullptr;
#define QUEUE_PROBE_XR_MEMBER(name) PFN_##name name = nullptr;
    QUEUE_PROBE_XR_FUNCTIONS(QUEUE_PROBE_XR_MEMBER)
#undef QUEUE_PROBE_XR_MEMBER
    PFN_xrConvertWin32PerformanceCounterToTimeKHR qpcToXrTime = nullptr;  // optional
    PFN_xrConvertTimeToWin32PerformanceCounterKHR xrTimeToQpc = nullptr;  // optional

    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    std::string runtimeName;
    std::string systemName;
    std::string failure;  // why xr_start failed, in plain words
    LUID adapter = {};
    D3D_FEATURE_LEVEL minLevel = D3D_FEATURE_LEVEL_11_0;

    Xr() = default;
    Xr(const Xr&) = delete;
    Xr& operator=(const Xr&) = delete;
    ~Xr();

    std::string text(XrResult result) const;
};

struct RuntimeChoice {
    std::string path;  // "" when not found
    std::string name;  // the json's runtime "name"
};
// The runtime json --runtime names, read only: "pimax", "steamvr" (the OpenXR registry list or their usual install
// places) or a path. Empty --runtime resolves to nothing (logged with what the PC would have used).
RuntimeChoice resolve_runtime(const std::string& which);
// Sets XR_RUNTIME_JSON for this process only; called only after decide_runtime (probe_guard.h) allowed it.
void use_runtime(const RuntimeChoice& choice);
// Logs the PC's implicit API layers (registry, read only); with switchOff, sets each one's disable variable in this
// process's environment, so the loader leaves it out of this run only.
void implicit_layers(bool switchOff);
// Loads exeDir\openxr_loader.dll, lists the layers it offers, makes the instance and finds the headset. A failure
// is logged in plain words ("no OpenXR runtime", "no headset") and returns false.
bool xr_start(Xr& xr, const std::wstring& exeDir, bool listLayers);
// The loader's API layers, as the loader lists them.
void log_loader_layers(const Xr& xr);

}  // namespace simqvfr::queue_probe
