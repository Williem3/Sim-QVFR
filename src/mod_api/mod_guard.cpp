#include "mod_guard.h"

#include <cstdio>
#include <filesystem>

#include "../log.h"

namespace simqvfr::mod_api {

namespace {

std::atomic<ModGuard*> currentGuard{nullptr};

constexpr uint32_t kCppException = 0xE06D7363;  // MSVC's throw
constexpr int kFaultsLogged = 4;

std::string narrow(const std::wstring& w) {
    std::string out;
    for (wchar_t c : w)
        out += c < 0x80 ? static_cast<char>(c) : '?';
    return out;
}

}  // namespace

ModGuard* current_guard() { return currentGuard.load(); }
void set_current_guard(ModGuard* guard) { currentGuard.store(guard); }
void clear_current_guard(ModGuard* guard) {
    ModGuard* expected = guard;
    currentGuard.compare_exchange_strong(expected, nullptr);
}

bool stops_fault(uint32_t code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_FLT_DENORMAL_OPERAND:
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INEXACT_RESULT:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_STACK_CHECK:
    case EXCEPTION_FLT_UNDERFLOW:
    case kCppException:
        return true;
    default:
        return false;  // a stack overflow (its guard page is gone), a breakpoint, a debugger's notice
    }
}

int fault_filter(const EXCEPTION_POINTERS* pointers, ModFault* out) {
    if (!pointers || !pointers->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD& r = *pointers->ExceptionRecord;
    if (!stops_fault(r.ExceptionCode))
        return EXCEPTION_CONTINUE_SEARCH;
    if (out) {
        out->code = r.ExceptionCode;
        out->address = r.ExceptionAddress;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

std::string fault_place(const void* address, bool* ours) {
    if (ours)
        *ours = false;
    HMODULE module = nullptr;
    if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                        static_cast<LPCWSTR>(address), &module)) {
        char text[32];
        snprintf(text, sizeof text, "0x%p", address);
        return text;
    }
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, MAX_PATH);
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&fault_place), &self);
    if (ours)
        *ours = module == self;
    char offset[32];
    snprintf(offset, sizeof offset, "+0x%llx",
             static_cast<unsigned long long>(static_cast<const char*>(address) - reinterpret_cast<const char*>(module)));
    return narrow(std::filesystem::path(path).filename().wstring()) + offset;
}

std::string fault_line(const std::string& id, const char* entry, uint32_t code, const std::string& place, bool ours) {
    char head[96];
    snprintf(head, sizeof head, "(exception 0x%08X at ", code);
    return "mod: " + id + " faulted in " + (entry ? entry : "?") + " " + head + place +
           (ours ? ", Sim-QVFR's own code, called by the mod" : "") +
           "): it is off for the rest of this session, the game runs on without it";
}

void mod_faulted(ModGuard& guard, const char* entry, const ModFault& fault) {
    guard.off.store(true);
    if (guard.faults.fetch_add(1) >= kFaultsLogged)
        return;
    bool ours = false;
    const std::string place = fault_place(fault.address, &ours);
    log_line(fault_line(guard.id, entry, fault.code, place, ours).c_str());
}

}  // namespace simqvfr::mod_api
