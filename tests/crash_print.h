// A test process's death printed (tests/*.cpp): the exception's code and name, its address as module+offset, the
// thread, and the faulting thread's stack (symbols from the PDBs beside the program where there are any), so a fault
// seen once in a run says where it was. install_crash_print() at the start of a test's main.
#pragma once

#include <cstdio>
#include <cstring>

#include <windows.h>
#include <dbghelp.h>

// (dbghelp loaded only when a death is printed: never imported, so a test process that must not have it loaded, the
// hang watch's stuck one, doesn't)

namespace {

// What a code is, for the CRASH line (0x87D: facility D3D12, raised by the debug layer, e.g. a pass bound with a view
// of a released resource; the exit code is then 0x87D, 125 in a shell that keeps its low byte).
const char* crash_name(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
            return "access violation";
        case EXCEPTION_STACK_OVERFLOW:
            return "stack overflow";
        case 0xC0000409:
            return "fail fast (/GS, CFG or a runtime check)";
        case 0xC0000374:
            return "heap corruption";
        case EXCEPTION_ILLEGAL_INSTRUCTION:
            return "illegal instruction";
        case 0xE06D7363:
            return "C++ exception not caught";
        case 0x87D:
            return "raised by the D3D12 debug layer (see the D3D12 ERROR line above)";
        default:
            return "unhandled exception";
    }
}
// "module+0xoffset" of an address (no PDB needed: a system module's frames named too).
void module_offset(DWORD64 address, char* out, size_t size) {
    HMODULE m = nullptr;
    char path[MAX_PATH] = {};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &m) &&
        GetModuleFileNameA(m, path, MAX_PATH)) {
        const char* name = std::strrchr(path, '\\');
        std::snprintf(out, size, "%s+0x%llx", name ? name + 1 : path,
                      static_cast<unsigned long long>(address - reinterpret_cast<DWORD64>(m)));
    } else {
        std::snprintf(out, size, "?");
    }
}
// A crash in the test process: its stack printed (symbols from the PDBs beside the binary) before the process ends,
// so a fault seen once in a run says where it was.
LONG WINAPI crash_print(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    static LONG once = 0;
    if (InterlockedExchange(&once, 1)) return EXCEPTION_CONTINUE_SEARCH;
    char where[MAX_PATH + 32];
    module_offset(reinterpret_cast<DWORD64>(e->ExceptionRecord->ExceptionAddress), where, sizeof(where));
    std::printf("CRASH 0x%08lx %s at %p %s (thread %lu)", code, crash_name(code), e->ExceptionRecord->ExceptionAddress,
                where, GetCurrentThreadId());
    if (code == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->NumberParameters >= 2)
        std::printf(" %s %p", e->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                    reinterpret_cast<void*>(e->ExceptionRecord->ExceptionInformation[1]));
    std::printf("\n");
    const HANDLE p = GetCurrentProcess();
    const HMODULE dh = LoadLibraryW(L"dbghelp.dll");
    const auto symInit = dh ? reinterpret_cast<decltype(&SymInitialize)>(GetProcAddress(dh, "SymInitialize")) : nullptr;
    const auto walk = dh ? reinterpret_cast<decltype(&StackWalk64)>(GetProcAddress(dh, "StackWalk64")) : nullptr;
    const auto tableAccess =
        dh ? reinterpret_cast<PFUNCTION_TABLE_ACCESS_ROUTINE64>(GetProcAddress(dh, "SymFunctionTableAccess64"))
           : nullptr;
    const auto moduleBase =
        dh ? reinterpret_cast<PGET_MODULE_BASE_ROUTINE64>(GetProcAddress(dh, "SymGetModuleBase64")) : nullptr;
    const auto fromAddr = dh ? reinterpret_cast<decltype(&SymFromAddr)>(GetProcAddress(dh, "SymFromAddr")) : nullptr;
    const auto lineFrom =
        dh ? reinterpret_cast<decltype(&SymGetLineFromAddr64)>(GetProcAddress(dh, "SymGetLineFromAddr64")) : nullptr;
    if (!symInit || !walk || !tableAccess || !moduleBase || !fromAddr || !lineFrom) {
        std::printf("CRASH   (no stack: dbghelp.dll not loaded)\n");
        std::fflush(stdout);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    symInit(p, nullptr, TRUE);
    CONTEXT c = *e->ContextRecord;
    STACKFRAME64 f{};
    f.AddrPC = {c.Rip, 0, AddrModeFlat};
    f.AddrFrame = {c.Rbp, 0, AddrModeFlat};
    f.AddrStack = {c.Rsp, 0, AddrModeFlat};
    for (int i = 0; i < 40 && walk(IMAGE_FILE_MACHINE_AMD64, p, GetCurrentThread(), &f, &c, nullptr, tableAccess,
                                   moduleBase, nullptr);
         ++i) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 off = 0;
        IMAGEHLP_LINE64 line{sizeof(line)};
        DWORD lineOff = 0;
        const bool named = fromAddr(p, f.AddrPC.Offset, &off, sym);
        const bool lined = lineFrom(p, f.AddrPC.Offset, &lineOff, &line);
        char module[MAX_PATH + 32];
        module_offset(f.AddrPC.Offset, module, sizeof(module));
        std::printf("CRASH   #%02d %p %s %s+0x%llx %s:%lu\n", i, reinterpret_cast<void*>(f.AddrPC.Offset), module,
                    named ? sym->Name : "?", static_cast<unsigned long long>(off), lined ? line.FileName : "",
                    lined ? line.LineNumber : 0ul);
    }
    std::fflush(stdout);
    return EXCEPTION_CONTINUE_SEARCH;
}
// First chance, for the faults something might swallow on the way.
LONG WINAPI crash_stack(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_STACK_OVERFLOW && code != 0xC0000409 &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    return crash_print(e);
}
// Any exception nobody handles (the debug layer's 0x87D ended the run without a line before this).
LONG WINAPI crash_unhandled(EXCEPTION_POINTERS* e) {
    crash_print(e);
    return EXCEPTION_CONTINUE_SEARCH;
}
inline void install_crash_print() {
    AddVectoredExceptionHandler(1, crash_stack);
    SetUnhandledExceptionFilter(crash_unhandled);
}

}  // namespace
