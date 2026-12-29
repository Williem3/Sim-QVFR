// Whether the queue probe may load the OpenXR loader at all: only on the simulated headset named by its path, or on
// Pimax's or SteamVR's runtime when run-pimax.cmd / run-steamvr.cmd started it (--wearer-present). Never on the PC's
// active runtime by default. Pure, so --self-test checks every case without a loader.
#pragma once

#include <string>

namespace simqvfr::queue_probe {

// The simulated headset's runtime json, as the lab builds it.
constexpr char kSimulatedJsonName[] = "phantomhmd-openxr.json";
constexpr char kSimulatedRuntimeName[] = "PhantomHMD";

struct GuardInput {
    std::string runtime;         // --runtime as given: "", "pimax", "steamvr" or a path
    bool wearerPresent = false;  // --wearer-present, passed by the two run files only
    std::string resolvedPath;    // the json --runtime resolved to ("" when not found)
    std::string manifestName;    // that json's runtime "name"
};

struct GuardDecision {
    bool allowed = false;
    std::string why;
};

inline std::string lower_ascii(std::string text) {
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}

inline std::string file_name_of(const std::string& path) {
    const size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

inline GuardDecision decide_runtime(const GuardInput& in) {
    const std::string runtime = lower_ascii(in.runtime);
    if (runtime.empty()) return {false, "no --runtime given: the probe never uses the PC's active runtime"};
    if (in.resolvedPath.empty()) return {false, "the runtime json for --runtime " + in.runtime + " was not found"};
    if (runtime == "pimax" || runtime == "steamvr") {
        if (!in.wearerPresent)
            return {false, "--runtime " + runtime + " is a real headset: start it with run-" + runtime + ".cmd"};
        return {true, "real headset runtime " + runtime + ", started by its run file"};
    }
    const bool simulatedFile = lower_ascii(file_name_of(in.resolvedPath)) == kSimulatedJsonName;
    if (simulatedFile && in.manifestName == kSimulatedRuntimeName)
        return {true, "the simulated headset, named by its path"};
    return {false, "--runtime " + in.runtime + " is not the simulated headset (" + kSimulatedJsonName + ", runtime " +
                       kSimulatedRuntimeName + "); real runtimes only by name from their run file"};
}

}  // namespace simqvfr::queue_probe
