#include "mini_loader.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace mini_loader {

namespace {

std::string env(const char* name) {
    char buffer[4096] = {};
    const DWORD n = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return n > 0 && n < sizeof(buffer) ? std::string(buffer, n) : std::string();
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::stringstream in(s);
    for (std::string part; std::getline(in, part, sep);)
        if (!part.empty())
            out.push_back(part);
    return out;
}

// A manifest's "library_path" (the one string a loader needs of it), relative to the manifest's folder when it isn't a
// full path. JSON escapes are undone for backslashes and slashes only: enough for a path.
fs::path library_of(const fs::path& manifest) {
    std::ifstream in(manifest, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const size_t key = text.find("\"library_path\"");
    if (key == std::string::npos)
        return {};
    const size_t open = text.find('"', text.find(':', key) + 1);
    std::string value;
    for (size_t i = open + 1; open != std::string::npos && i < text.size() && text[i] != '"'; ++i) {
        if (text[i] == '\\' && i + 1 < text.size())
            ++i;
        value += text[i];
    }
    const fs::path library = fs::u8path(value);
    return library.is_absolute() ? library : manifest.parent_path() / library;
}

// The end of the chain: the runtime's own xrCreateInstance, which knows nothing of layers.
PFN_xrCreateInstance runtimeCreateInstance = nullptr;
XrResult XRAPI_CALL terminator_create(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo*, XrInstance* instance) {
    return runtimeCreateInstance(info, instance);
}

}  // namespace

bool Loader::load(std::string& why) {
    // The runtime.
    fs::path runtimeJson = fs::u8path(env("XR_RUNTIME_JSON"));
    if (runtimeJson.empty()) {
        char value[MAX_PATH * 2] = {};
        DWORD size = sizeof(value);
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Khronos\\OpenXR\\1", "ActiveRuntime", RRF_RT_REG_SZ, nullptr, value,
                         &size) != ERROR_SUCCESS) {
            why = "no OpenXR runtime is set (SteamVR, Pimax, Varjo... make theirs the active OpenXR runtime)";
            return false;
        }
        runtimeJson = fs::u8path(value);
    }
    const fs::path runtimeDll = library_of(runtimeJson);
    runtime_ = runtimeDll.empty() ? nullptr : LoadLibraryW(runtimeDll.c_str());
    const auto negotiateRuntime = runtime_ ? reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
                                                 GetProcAddress(runtime_, "xrNegotiateLoaderRuntimeInterface"))
                                           : nullptr;
    XrNegotiateLoaderInfo loaderInfo{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                                     sizeof(XrNegotiateLoaderInfo)};
    loaderInfo.minInterfaceVersion = 1;
    loaderInfo.maxInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    loaderInfo.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
    loaderInfo.maxApiVersion = XR_MAKE_VERSION(1, 0x3ff, 0xfff);
    XrNegotiateRuntimeRequest runtimeRequest{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, XR_RUNTIME_INFO_STRUCT_VERSION,
                                             sizeof(XrNegotiateRuntimeRequest)};
    if (!negotiateRuntime || XR_FAILED(negotiateRuntime(&loaderInfo, &runtimeRequest)) ||
        !runtimeRequest.getInstanceProcAddr) {
        why = "the OpenXR runtime " + runtimeDll.u8string() + " won't load";
        return false;
    }
    runtimeGipa_ = top_ = runtimeRequest.getInstanceProcAddr;
    runtimeGipa_(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&runtimeCreateInstance));

    // The explicit layers, nearest the game first.
    const std::vector<std::string> folders = split(env("XR_API_LAYER_PATH"), ';');
    for (const std::string& name : split(env("XR_ENABLE_API_LAYERS"), ';')) {
        fs::path manifest;
        for (const std::string& folder : folders)
            if (fs::exists(fs::u8path(folder) / (name + ".json")))
                manifest = fs::u8path(folder) / (name + ".json");
        const fs::path dll = manifest.empty() ? fs::path() : library_of(manifest);
        Layer layer;
        layer.name = name;
        layer.module = dll.empty() ? nullptr : LoadLibraryW(dll.c_str());
        const auto negotiate = layer.module ? reinterpret_cast<PFN_xrNegotiateLoaderApiLayerInterface>(GetProcAddress(
                                                  layer.module, "xrNegotiateLoaderApiLayerInterface"))
                                            : nullptr;
        XrNegotiateApiLayerRequest request{XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, XR_API_LAYER_INFO_STRUCT_VERSION,
                                           sizeof(XrNegotiateApiLayerRequest)};
        if (!negotiate || XR_FAILED(negotiate(&loaderInfo, name.c_str(), &request)) || !request.getInstanceProcAddr ||
            !request.createApiLayerInstance) {
            why = "the API layer " + name + " won't load";
            return false;
        }
        layer.getInstanceProcAddr = request.getInstanceProcAddr;
        layer.createApiLayerInstance = request.createApiLayerInstance;
        layers_.push_back(layer);
    }
    if (!layers_.empty())
        top_ = layers_.front().getInstanceProcAddr;
    return true;
}

XrResult Loader::create_instance(const XrInstanceCreateInfo& info, XrInstance& instance) {
    if (layers_.empty())
        return runtimeCreateInstance(&info, &instance);
    // One link per layer, each naming the layer it is for and what comes after it: the next layer, or the runtime.
    std::vector<XrApiLayerNextInfo> links(layers_.size());
    for (size_t i = 0; i < layers_.size(); ++i) {
        XrApiLayerNextInfo& link = links[i];
        link.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        link.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        link.structSize = sizeof(XrApiLayerNextInfo);
        strncpy_s(link.layerName, layers_[i].name.c_str(), _TRUNCATE);
        const bool last = i + 1 == layers_.size();
        link.nextGetInstanceProcAddr = last ? runtimeGipa_ : layers_[i + 1].getInstanceProcAddr;
        link.nextCreateApiLayerInstance = last ? terminator_create : layers_[i + 1].createApiLayerInstance;
        link.next = last ? nullptr : &links[i + 1];
    }
    XrApiLayerCreateInfo layerInfo{XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO, XR_API_LAYER_CREATE_INFO_STRUCT_VERSION,
                                   sizeof(XrApiLayerCreateInfo)};
    layerInfo.nextInfo = &links[0];
    return layers_.front().createApiLayerInstance(&info, &layerInfo, &instance);
}

}  // namespace mini_loader
