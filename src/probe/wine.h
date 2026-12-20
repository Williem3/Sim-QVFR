// Wine and Proton (Linux): the layer runs there too, but Wine exports some kernel32 functions only as stubs that raise
// EXCEPTION_WINE_STUB (0x80000100) when called: the CPU-set calls the CPU probes make (cpu_placement.cpp,
// cpu_isolation.cpp) are such stubs. These wrappers skip them under Wine (read as "no CPU sets", sets refused) and,
// anywhere else, run them as before behind an SEH backstop that catches only that exception. On Windows nothing
// changes and nothing new is logged.
#pragma once

#include <windows.h>

namespace simqvfr {

inline constexpr DWORD kWineStubException = 0x80000100;  // EXCEPTION_WINE_STUB (Wine's include/winternl.h)

// ntdll exports wine_get_version under Wine and Proton only. Checked once.
bool running_on_wine();
// Wine's version ("9.0", Proton's own), empty on Windows.
const char* wine_version();

// Runs call(context): false when it raised Wine's stub exception (that one only; anything else goes on up).
bool call_guarding_wine_stub(void (*call)(void*), void* context);

// The CPU-set functions of the same names. Under Wine, or when one raises the stub exception: FALSE, *required 0
// (no CPU sets) and ERROR_NOT_SUPPORTED, logged once.
BOOL get_process_default_cpu_sets(HANDLE process, ULONG* ids, ULONG count, ULONG* required);
BOOL get_thread_selected_cpu_sets(HANDLE thread, ULONG* ids, ULONG count, ULONG* required);
BOOL set_process_default_cpu_sets(HANDLE process, const ULONG* ids, ULONG count);
BOOL set_thread_selected_cpu_sets(HANDLE thread, const ULONG* ids, ULONG count);

}  // namespace simqvfr
