#include "layer/xr_clock.h"

#include <atomic>
#include <mutex>

namespace simqvfr::layer::xr_clock {

namespace {

std::mutex mutex;
XrInstance clockInstance = XR_NULL_HANDLE;
PFN_xrConvertWin32PerformanceCounterToTimeKHR convert = nullptr;
int64_t cachedOffset = 0, cachedAt = 0;  // the offset and when (qpc_ns) it was measured
bool cached = false;

}  // namespace

void install(XrInstance instance, PFN_xrGetInstanceProcAddr gipa, bool enabled) {
    std::lock_guard guard(mutex);
    clockInstance = instance;
    convert = nullptr;
    cached = false;
    if (!enabled || !gipa || instance == XR_NULL_HANDLE)
        return;
    PFN_xrVoidFunction f = nullptr;
    if (XR_SUCCEEDED(gipa(instance, "xrConvertWin32PerformanceCounterToTimeKHR", &f)) && f)
        convert = reinterpret_cast<PFN_xrConvertWin32PerformanceCounterToTimeKHR>(f);
}

void uninstall() {
    std::lock_guard guard(mutex);
    clockInstance = XR_NULL_HANDLE;
    convert = nullptr;
    cached = false;
}

bool known() {
    std::lock_guard guard(mutex);
    return convert != nullptr;
}

bool offset(int64_t& ns) {
    std::lock_guard guard(mutex);
    if (!convert)
        return false;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const int64_t ours = qpc_ns(t.QuadPart);
    if (cached && ours - cachedAt < 1'000'000'000) {
        ns = cachedOffset;
        return true;
    }
    XrTime xr = 0;
    if (XR_FAILED(convert(clockInstance, &t, &xr)))
        return false;
    cachedOffset = xr - ours;
    cachedAt = ours;
    cached = true;
    ns = cachedOffset;
    return true;
}

}  // namespace simqvfr::layer::xr_clock
