// A minimal OpenXR loader, so the demo game builds from the SDK alone (no Khronos loader to fetch). It does what the
// demo needs of the real one, nothing more:
//   - the active runtime: XR_RUNTIME_JSON, else HKLM\SOFTWARE\Khronos\OpenXR\1 ActiveRuntime;
//   - the explicit API layers XR_ENABLE_API_LAYERS names, found in XR_API_LAYER_PATH (how the Sim-QVFR launcher
//     starts a game: Sim-QVFR's layer is one of them). Implicit layers aren't loaded.
// A real game ships Khronos' openxr_loader.dll; your mod never sees the difference.
#pragma once

#include <windows.h>

#include <string>
#include <vector>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <d3d11.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

namespace mini_loader {

struct Layer {
    std::string name;
    HMODULE module = nullptr;
    PFN_xrGetInstanceProcAddr getInstanceProcAddr = nullptr;
    PFN_xrCreateApiLayerInstance createApiLayerInstance = nullptr;
};

class Loader {
public:
    // Loads the runtime and the layers. False with `why` set when something is missing.
    bool load(std::string& why);
    // xrCreateInstance through the layers (the first named is nearest the game), down to the runtime.
    XrResult create_instance(const XrInstanceCreateInfo& info, XrInstance& instance);
    // A function of `instance`, through the layers.
    template <class Fn> Fn get(XrInstance instance, const char* name) const {
        PFN_xrVoidFunction fn = nullptr;
        top_(instance, name, &fn);
        return reinterpret_cast<Fn>(fn);
    }
    const std::vector<Layer>& layers() const { return layers_; }

private:
    HMODULE runtime_ = nullptr;
    PFN_xrGetInstanceProcAddr runtimeGipa_ = nullptr;
    PFN_xrGetInstanceProcAddr top_ = nullptr;  // the first layer's, or the runtime's
    std::vector<Layer> layers_;
};

}  // namespace mini_loader
