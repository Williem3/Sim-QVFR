// Fail-soft for game mods (docs/architecture/mod-manager-plan.md, "A crash in a mod is its author's"): every call the
// core makes into a mod's code (its table, mod_api.h, and the callbacks it gave the host table) goes through `guarded`.
// A fault there (an access violation, an illegal instruction, a C++ exception escaping the C ABI, ...) doesn't take the
// game down: the core logs "mod: <id> faulted in <entry> (<code> at <module>+<offset>)", turns that mod off for the rest
// of the session (its entries answer as if it left them null, its callbacks are skipped) and the game runs on without
// it. Where the fault was says whose it is: in the mod's DLL it is the mod's; in sim-qvfr.dll (a host entry the mod
// called) it stays ours, and the log line says so; elsewhere (the game, a driver) it is named as it is.
//
// The mod's hooks into the game, outside these calls, are not guarded: a fault there is a crash, which the launcher
// attributes from the crash dump or Windows' crash record (launcher/crash_blame.h).
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>

namespace simqvfr::mod_api {

// One mod's state for the session: who it is (for the log) and whether a fault has turned it off.
struct ModGuard {
    std::string id;  // its mods\<id> folder, else its game's id
    std::atomic<bool> off{false};
    std::atomic<int> faults{0};
};

// The guard of the mod the host table's callbacks belong to: the last mod loaded (one game, so one mod, a process).
ModGuard* current_guard();
void set_current_guard(ModGuard* guard);
// Clears it if it is still `guard` (its mod's adapter going away).
void clear_current_guard(ModGuard* guard);

// What the filter kept of a fault.
struct ModFault {
    uint32_t code = 0;
    const void* address = nullptr;
};

// The faults `guarded` stops: EXCEPTION_EXECUTE_HANDLER for an access violation, in-page error, illegal or privileged
// instruction, integer divide by zero or overflow, misalignment, array bounds, a floating-point fault, or a C++
// exception leaving the mod (0xE06D7363); EXCEPTION_CONTINUE_SEARCH for everything else (a stack overflow, a breakpoint,
// a debugger's notice), which goes on as it would without the guard.
bool stops_fault(uint32_t code);
int fault_filter(const EXCEPTION_POINTERS* pointers, ModFault* out);

// Whose code was at `address`: "sim-qvfr-ats.dll+0x1a2b0" and whether that is sim-qvfr.dll itself (ours).
std::string fault_place(const void* address, bool* ours);

// The log line for `guard`'s fault in `entry` (pure, for the test): "mod: ats faulted in frame_end (exception
// 0xC0000005 at sim-qvfr-ats.dll+0x1a2b0): it is off for the rest of this session ...".
std::string fault_line(const std::string& id, const char* entry, uint32_t code, const std::string& place, bool ours);

// After a stopped fault: logs it (the first few) and turns the mod off.
void mod_faulted(ModGuard& guard, const char* entry, const ModFault& fault);

// `fn(args...)` under the guard: R{} (0, null) once the mod is off or when the call faults.
template <class R, class... P, class... A> R guarded(ModGuard& guard, const char* entry, R (*fn)(P...), A... args) {
    if (guard.off.load(std::memory_order_relaxed)) {
        if constexpr (std::is_void_v<R>)
            return;
        else
            return R{};
    }
    ModFault fault;
    __try {
        if constexpr (std::is_void_v<R>) {
            fn(args...);
            return;
        } else {
            return fn(args...);
        }
    } __except (fault_filter(GetExceptionInformation(), &fault)) {
        mod_faulted(guard, entry, fault);
    }
    if constexpr (!std::is_void_v<R>)
        return R{};
}

// A mod's entry `fn` with its name and guard: called like the entry, it goes through `guarded`. False (as a bool)
// when there is no entry or the mod is off, so `if (auto fn = entry(...)) fn(...)` keeps its shape.
template <class Fn> struct GuardedEntry;
template <class R, class... P> struct GuardedEntry<R (*)(P...)> {
    R (*fn)(P...) = nullptr;
    const char* name = "";
    ModGuard* guard = nullptr;
    explicit operator bool() const { return fn && !(guard && guard->off.load(std::memory_order_relaxed)); }
    template <class... A> R operator()(A... args) const {
        return guard ? guarded(*guard, name, fn, args...) : fn(args...);
    }
};

}  // namespace simqvfr::mod_api
