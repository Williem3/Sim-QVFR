// The queue probe's OpenXR side (probe_xr.h).
#include "probe_xr.h"

#include "probe_log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

namespace simqvfr::queue_probe {
namespace {

constexpr wchar_t kKhronosKey[] = L"SOFTWARE\\Khronos\\OpenXR\\1";

std::string narrow(const std::wstring& text) {
    if (text.empty()) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(bytes > 0 ? bytes - 1 : 0), '\0');
    if (bytes > 1) WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), bytes, nullptr, nullptr);
    return out;
}

std::wstring widen(const std::string& text) {
    if (text.empty()) return {};
    const int chars = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring out(static_cast<size_t>(chars > 0 ? chars - 1 : 0), L'\0');
    if (chars > 1) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), chars);
    return out;
}

bool file_exists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring lower(std::wstring text) {
    for (wchar_t& c : text) c = static_cast<wchar_t>(towlower(c));
    return text;
}

// The value names of a registry key (the OpenXR lists keep their json paths there), with their DWORD data.
struct RegistryValue {
    std::wstring name;
    DWORD data = 0;
};

std::vector<RegistryValue> registry_values(HKEY root, const std::wstring& path) {
    std::vector<RegistryValue> out;
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) return out;
    for (DWORD index = 0;; ++index) {
        wchar_t name[1024];
        DWORD nameChars = 1024, type = 0, data = 0, dataBytes = sizeof(data);
        const LSTATUS status =
            RegEnumValueW(key, index, name, &nameChars, nullptr, &type, reinterpret_cast<BYTE*>(&data), &dataBytes);
        if (status == ERROR_NO_MORE_ITEMS) break;
        if (status == ERROR_SUCCESS) out.push_back({name, type == REG_DWORD ? data : 0});
    }
    RegCloseKey(key);
    return out;
}

std::wstring registry_string(HKEY root, const std::wstring& path, const wchar_t* value) {
    wchar_t data[1024] = {};
    DWORD bytes = sizeof(data) - sizeof(wchar_t);
    if (RegGetValueW(root, path.c_str(), value, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, data, &bytes) !=
        ERROR_SUCCESS)
        return {};
    return data;
}

std::wstring environment(const wchar_t* name) {
    wchar_t value[2048] = {};
    const DWORD chars = GetEnvironmentVariableW(name, value, 2048);
    return chars > 0 && chars < 2048 ? value : L"";
}

// The string value of "key" in a small json file (the layer and runtime manifests), the first one found.
std::string json_string(const std::string& text, const char* key) {
    const std::string quoted = std::string("\"") + key + "\"";
    size_t at = text.find(quoted);
    if (at == std::string::npos) return {};
    at = text.find(':', at + quoted.size());
    if (at == std::string::npos) return {};
    at = text.find('"', at);
    if (at == std::string::npos) return {};
    const size_t end = text.find('"', at + 1);
    return end == std::string::npos ? std::string() : text.substr(at + 1, end - at - 1);
}

std::string read_file(const std::wstring& path) {
    std::ifstream file(path, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

// A runtime json for a family: one in the OpenXR registry list whose file name matches, else a usual place.
std::wstring find_runtime(const std::string& which) {
    std::vector<std::wstring> candidates;
    for (const RegistryValue& value :
         registry_values(HKEY_LOCAL_MACHINE, std::wstring(kKhronosKey) + L"\\AvailableRuntimes"))
        candidates.push_back(value.name);
    const std::wstring active = registry_string(HKEY_LOCAL_MACHINE, kKhronosKey, L"ActiveRuntime");
    if (!active.empty()) candidates.push_back(active);
    if (which == "pimax") {
        candidates.push_back(environment(L"ProgramFiles") + L"\\Pimax\\Runtime\\PiOpenXR_64.json");
        for (const std::wstring& path : candidates) {
            const std::wstring name = lower(path.substr(path.find_last_of(L"\\/") + 1));
            if (name.rfind(L"piopenxr", 0) == 0 && name.find(L"64") != std::wstring::npos && file_exists(path))
                return path;
        }
    } else if (which == "steamvr") {
        const std::wstring steam = registry_string(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
        if (!steam.empty()) candidates.push_back(steam + L"\\steamapps\\common\\SteamVR\\steamxr_win64.json");
        candidates.push_back(environment(L"ProgramFiles(x86)") +
                             L"\\Steam\\steamapps\\common\\SteamVR\\steamxr_win64.json");
        for (const std::wstring& path : candidates) {
            const std::wstring name = lower(path.substr(path.find_last_of(L"\\/") + 1));
            if (name == L"steamxr_win64.json" && file_exists(path)) return path;
        }
    }
    return {};
}

// Logs "RESULT: <why>", keeps it in xr.failure (the phase that could not start says it) and returns false.
bool fail(Xr& xr, const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    xr.failure = text;
    logf("RESULT: %s", text);
    return false;
}

// Loaded once for the whole run and never unloaded: each phase makes and destroys only its own instance.
HMODULE g_loader = nullptr;

bool load_loader(Xr& xr, const std::wstring& exeDir) {
    const std::wstring path = exeDir + L"\\openxr_loader.dll";
    if (!g_loader) g_loader = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    xr.loader = g_loader;
    if (!xr.loader) {
        return fail(xr, "no OpenXR loader: %s is missing (it belongs beside the exe)", narrow(path).c_str());
    }
    xr.getProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(xr.loader, "xrGetInstanceProcAddr"));
    if (!xr.getProcAddr) {
        return fail(xr, "%s has no xrGetInstanceProcAddr", narrow(path).c_str());
    }
    xr.getProcAddr(XR_NULL_HANDLE, "xrEnumerateApiLayerProperties",
                   reinterpret_cast<PFN_xrVoidFunction*>(&xr.enumerateLayers));
    xr.getProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
                   reinterpret_cast<PFN_xrVoidFunction*>(&xr.enumerateExtensions));
    xr.getProcAddr(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&xr.createInstance));
    if (!xr.enumerateLayers || !xr.enumerateExtensions || !xr.createInstance)
        return fail(xr,
                    "%s lacks xrEnumerateApiLayerProperties, xrEnumerateInstanceExtensionProperties or "
                    "xrCreateInstance",
                    narrow(path).c_str());
    return true;
}

bool load_functions(Xr& xr) {
    bool ok = true;
#define QUEUE_PROBE_XR_LOAD(name)                                                                                     \
    if (XR_FAILED(xr.getProcAddr(xr.instance, #name, reinterpret_cast<PFN_xrVoidFunction*>(&xr.name))) || !xr.name) { \
        logf("the runtime has no %s", #name);                                                                         \
        ok = false;                                                                                                   \
    }
    QUEUE_PROBE_XR_FUNCTIONS(QUEUE_PROBE_XR_LOAD)
#undef QUEUE_PROBE_XR_LOAD
    return ok;
}

bool has_extension(const std::vector<XrExtensionProperties>& extensions, const char* name) {
    for (const XrExtensionProperties& extension : extensions)
        if (std::strcmp(extension.extensionName, name) == 0) return true;
    return false;
}

}  // namespace

Xr::~Xr() {
    if (instance != XR_NULL_HANDLE && xrDestroyInstance) xrDestroyInstance(instance);
    instance = XR_NULL_HANDLE;
}

std::string Xr::text(XrResult result) const {
    char name[XR_MAX_RESULT_STRING_SIZE] = {};
    if (xrResultToString && instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, result, name)))
        return name;
    return "XrResult " + std::to_string(static_cast<int>(result));
}

RuntimeChoice resolve_runtime(const std::string& which) {
    RuntimeChoice out;
    if (which.empty()) {
        logf("runtime: none named (--runtime); XR_RUNTIME_JSON of the environment: %s, the PC's active runtime: %s",
             narrow(environment(L"XR_RUNTIME_JSON")).c_str(),
             narrow(registry_string(HKEY_LOCAL_MACHINE, kKhronosKey, L"ActiveRuntime")).c_str());
        return out;
    }
    const std::wstring path = which == "pimax" || which == "steamvr" ? find_runtime(which) : widen(which);
    if (path.empty() || !file_exists(path)) {
        logf("runtime: %s not found (looked in the OpenXR registry list and its usual install place)%s", which.c_str(),
             path.empty() ? "" : (": " + narrow(path)).c_str());
        return out;
    }
    out.path = narrow(path);
    out.name = json_string(read_file(path), "name");
    logf("runtime: %s resolves to %s (its name: %s)", which.c_str(), out.path.c_str(), out.name.c_str());
    return out;
}

void use_runtime(const RuntimeChoice& choice) {
    SetEnvironmentVariableW(L"XR_RUNTIME_JSON", widen(choice.path).c_str());
    logf("runtime: for this process only: XR_RUNTIME_JSON=%s", choice.path.c_str());
}

void implicit_layers(bool switchOff) {
    const struct {
        HKEY root;
        const char* label;
    } roots[] = {{HKEY_LOCAL_MACHINE, "HKLM"}, {HKEY_CURRENT_USER, "HKCU"}};
    for (const auto& root : roots) {
        for (const RegistryValue& value :
             registry_values(root.root, std::wstring(kKhronosKey) + L"\\ApiLayers\\Implicit")) {
            const std::string path = narrow(value.name);
            const std::string manifest = file_exists(value.name) ? read_file(value.name) : std::string();
            const std::string name = json_string(manifest, "name");
            const std::string disable = json_string(manifest, "disable_environment");
            const char* decision = value.data != 0    ? "off in the registry"
                                   : manifest.empty() ? "its json is missing"
                                   : !switchOff       ? "kept"
                                   : disable.empty()  ? "kept: it has no disable_environment"
                                                      : "switched off for this process";
            if (switchOff && value.data == 0 && !disable.empty()) SetEnvironmentVariableW(widen(disable).c_str(), L"1");
            logf("implicit layer (%s): %s, %s -> %s%s%s", root.label, name.empty() ? "?" : name.c_str(), path.c_str(),
                 decision, disable.empty() ? "" : ", by ", disable.c_str());
        }
    }
}

void log_loader_layers(const Xr& xr) {
    uint32_t count = 0;
    if (XR_FAILED(xr.enumerateLayers(0, &count, nullptr))) {
        logf("xrEnumerateApiLayerProperties failed");
        return;
    }
    std::vector<XrApiLayerProperties> layers(count, {XR_TYPE_API_LAYER_PROPERTIES});
    xr.enumerateLayers(count, &count, layers.data());
    logf("the loader lists %u API layers (implicit ones load unless switched off):", count);
    for (const XrApiLayerProperties& layer : layers)
        logf("  layer: %s (version %u) %s", layer.layerName, layer.layerVersion, layer.description);
}

bool xr_start(Xr& xr, const std::wstring& exeDir, bool listLayers) {
    if (!load_loader(xr, exeDir)) return false;
    if (listLayers) log_loader_layers(xr);
    uint32_t count = 0;
    XrResult result = xr.enumerateExtensions(nullptr, 0, &count, nullptr);
    if (XR_FAILED(result)) {
        return fail(xr, "no OpenXR runtime (xrEnumerateInstanceExtensionProperties: %d). Is one installed?",
                    static_cast<int>(result));
    }
    std::vector<XrExtensionProperties> extensions(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xr.enumerateExtensions(nullptr, count, &count, extensions.data());
    if (!has_extension(extensions, XR_KHR_D3D12_ENABLE_EXTENSION_NAME)) {
        return fail(xr, "the runtime has no %s", XR_KHR_D3D12_ENABLE_EXTENSION_NAME);
    }
    std::vector<const char*> enabled = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME};
    const bool convert = has_extension(extensions, XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
    if (convert) enabled.push_back(XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
    XrInstanceCreateInfo info = {XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(info.applicationInfo.applicationName, "framegen_queue_probe");
    strcpy_s(info.applicationInfo.engineName, "Sim-QVFR queue probe");
    info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    info.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
    info.enabledExtensionNames = enabled.data();
    result = xr.createInstance(&info, &xr.instance);
    if (XR_FAILED(result)) {
        return fail(xr, "no OpenXR runtime could start (xrCreateInstance: %d)", static_cast<int>(result));
    }
    if (!load_functions(xr)) return fail(xr, "the runtime lacks a function the probe needs (listed above)");
    if (convert) {
        xr.getProcAddr(xr.instance, "xrConvertWin32PerformanceCounterToTimeKHR",
                       reinterpret_cast<PFN_xrVoidFunction*>(&xr.qpcToXrTime));
        xr.getProcAddr(xr.instance, "xrConvertTimeToWin32PerformanceCounterKHR",
                       reinterpret_cast<PFN_xrVoidFunction*>(&xr.xrTimeToQpc));
    }
    XrInstanceProperties properties = {XR_TYPE_INSTANCE_PROPERTIES};
    xr.xrGetInstanceProperties(xr.instance, &properties);
    xr.runtimeName = properties.runtimeName;
    logf("runtime: %s %u.%u.%u", properties.runtimeName, XR_VERSION_MAJOR(properties.runtimeVersion),
         XR_VERSION_MINOR(properties.runtimeVersion), XR_VERSION_PATCH(properties.runtimeVersion));
    XrSystemGetInfo systemInfo = {XR_TYPE_SYSTEM_GET_INFO};
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    result = xr.xrGetSystem(xr.instance, &systemInfo, &xr.system);
    if (XR_FAILED(result)) {
        return fail(xr, "no headset: %s says %s. Is it connected and switched on?", xr.runtimeName.c_str(),
                    xr.text(result).c_str());
    }
    XrSystemProperties system = {XR_TYPE_SYSTEM_PROPERTIES};
    xr.xrGetSystemProperties(xr.instance, xr.system, &system);
    xr.systemName = system.systemName;
    XrGraphicsRequirementsD3D12KHR requirements = {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    result = xr.xrGetD3D12GraphicsRequirementsKHR(xr.instance, xr.system, &requirements);
    if (XR_FAILED(result)) {
        return fail(xr, "xrGetD3D12GraphicsRequirementsKHR failed: %s", xr.text(result).c_str());
    }
    xr.adapter = requirements.adapterLuid;
    xr.minLevel = requirements.minFeatureLevel;
    logf("headset: %s, D3D12 feature level 0x%x at least, time conversion %s", system.systemName,
         static_cast<unsigned>(requirements.minFeatureLevel), convert ? "available" : "not offered");
    return true;
}

}  // namespace simqvfr::queue_probe
