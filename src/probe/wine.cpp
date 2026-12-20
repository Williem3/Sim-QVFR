// Wine and Proton: the CPU-set calls guarded (wine.h).
#include "wine.h"

#include <atomic>

#include "../log.h"

namespace simqvfr {
namespace {

struct WineInfo {
    bool wine = false;
    const char* version = "";
};

const WineInfo& wine_info() {
    static const WineInfo info = [] {
        WineInfo found;
        using GetVersion = const char*(__cdecl*)();
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto get = ntdll ? reinterpret_cast<GetVersion>(GetProcAddress(ntdll, "wine_get_version")) : nullptr;
        if (get) {
            found.wine = true;
            const char* version = get();
            found.version = version ? version : "?";
        }
        return found;
    }();
    return info;
}

std::atomic<bool> skipLogged{false}, stubLogged{false};

// The CPU-set call left out: no sets, refused.
BOOL no_cpu_sets(ULONG* required) {
    if (required)
        *required = 0;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

bool skip_on_wine() {
    if (!running_on_wine())
        return false;
    if (!skipLogged.exchange(true))
        logf("platform: Wine %s (Proton or Wine): CPU-set queries skipped (Wine stubs them)", wine_version());
    return true;
}

struct CpuSetCall {
    enum Kind { GetProcess, GetThread, SetProcess, SetThread } kind;
    HANDLE handle;
    ULONG* ids;
    const ULONG* setIds;
    ULONG count;
    ULONG* required;
    BOOL result = FALSE;
};

void run_cpu_set_call(void* context) {
    auto& c = *static_cast<CpuSetCall*>(context);
    switch (c.kind) {
    case CpuSetCall::GetProcess:
        c.result = GetProcessDefaultCpuSets(c.handle, c.ids, c.count, c.required);
        break;
    case CpuSetCall::GetThread:
        c.result = GetThreadSelectedCpuSets(c.handle, c.ids, c.count, c.required);
        break;
    case CpuSetCall::SetProcess:
        c.result = SetProcessDefaultCpuSets(c.handle, c.setIds, c.count);
        break;
    case CpuSetCall::SetThread:
        c.result = SetThreadSelectedCpuSets(c.handle, c.setIds, c.count);
        break;
    }
}

BOOL guarded(CpuSetCall call, const char* name) {
    if (skip_on_wine())
        return no_cpu_sets(call.required);
    if (call_guarding_wine_stub(run_cpu_set_call, &call))
        return call.result;
    // A Wine that hides wine_get_version: the backstop caught the stub.
    if (!stubLogged.exchange(true))
        logf("platform: %s raised Wine's stub exception (0x%08lx): treated as no CPU sets", name,
             static_cast<unsigned long>(kWineStubException));
    return no_cpu_sets(call.required);
}

}  // namespace

bool running_on_wine() { return wine_info().wine; }

const char* wine_version() { return wine_info().version; }

bool call_guarding_wine_stub(void (*call)(void*), void* context) {
    __try {
        call(context);
        return true;
    } __except (GetExceptionCode() == kWineStubException ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

BOOL get_process_default_cpu_sets(HANDLE process, ULONG* ids, ULONG count, ULONG* required) {
    return guarded({CpuSetCall::GetProcess, process, ids, nullptr, count, required}, "GetProcessDefaultCpuSets");
}

BOOL get_thread_selected_cpu_sets(HANDLE thread, ULONG* ids, ULONG count, ULONG* required) {
    return guarded({CpuSetCall::GetThread, thread, ids, nullptr, count, required}, "GetThreadSelectedCpuSets");
}

BOOL set_process_default_cpu_sets(HANDLE process, const ULONG* ids, ULONG count) {
    return guarded({CpuSetCall::SetProcess, process, nullptr, ids, count, nullptr}, "SetProcessDefaultCpuSets");
}

BOOL set_thread_selected_cpu_sets(HANDLE thread, const ULONG* ids, ULONG count) {
    return guarded({CpuSetCall::SetThread, thread, nullptr, ids, count, nullptr}, "SetThreadSelectedCpuSets");
}

}  // namespace simqvfr
