// The D3D12 multi-view at a process's end (recon: ace/multiview-exit-crash). A game that exits by itself runs this
// module's DllMain (DLL_PROCESS_DETACH, log_process_ending), then the CRT destroys its globals in the reverse order of
// their definitions. A global that still holds a game texture's last reference (maskProduced: a mask our producer
// wrote) lets it go from its destructor, and the texture's sentinel then runs our release path into tables destroyed
// just before it (maskEverNamed: the 2.0.6 crash, 0xC0000005 in forget_records).
//
// The children of this test do as that game did: the service's hooks on (WARP), a texture made through them, named by
// a mask read value and held in maskProduced, the test's own reference let go, then the process's end as DllMain marks
// it and a normal exit (main returns: the CRT destroys the globals in the same order). Two textures: a mask that isn't
// a room (its sentinel reaches forget_records, as in the report) and a room texture (erase_room's tables too).
// - Held: the references are let go unreleased at the end: no sentinel fires, exit 0.
// - Released (the references released at the end, as before): each sentinel reaches dropped()'s guard: exit 0 and a
//   line of its kind ("resource" for the mask, "room texture" for the room). Both in one process, and the resource's
//   sentinel fired twice more: still one line of each kind.
// - Control, the end not marked (nothing checked it, as before the fix): both crash.
// - Shutdown: a release reaches dropped() while ExitProcess detaches the modules, before our DllMain (this program's
//   TLS callback, the last module to detach), with a lock of ours held by a thread ExitProcess killed: exit 0 and a
//   line. Control, only our DllMain's flag asked (as before): it waits on that orphaned lock, and Windows ends the
//   process there (during a shutdown it does not let a wait on a dead thread's lock go on): the rest of the modules'
//   detach, ours with its last log lines, never runs. (Or it hangs: killed after the timeout.) Judged by a file the
//   callback writes once the release returned.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "engine/d3d12_multiview.h"
#include "engine/dxil_rewrite.h"
#include "log.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
namespace mv = simqvfr::mv12;

namespace {

constexpr uint32_t kEye = 64;
constexpr const char* kAtExit = "d3d12 multiview: at exit: ";
constexpr DWORD kHung = 0xFFFFFFFE;

// A crash in the child ends it with the exception's code, without Windows' crash dialog or report. Where it was (the
// module's file name and the address's offset in it) goes into SIM_QVFR_EXIT_WHERE's file for the parent's note.
LONG WINAPI end_with_code(EXCEPTION_POINTERS* e) {
    const DWORD code = e && e->ExceptionRecord ? e->ExceptionRecord->ExceptionCode : 1;
    wchar_t where[MAX_PATH] = {};
    if (e && e->ExceptionRecord && GetEnvironmentVariableW(L"SIM_QVFR_EXIT_WHERE", where, MAX_PATH) > 0) {
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(e->ExceptionRecord->ExceptionAddress), &module);
        char name[MAX_PATH] = "?";
        if (module) GetModuleFileNameA(module, name, MAX_PATH);
        const char* base = std::strrchr(name, '\\');
        char text[400];
        const int n = std::snprintf(
            text, sizeof(text), "%s+0x%llx", base ? base + 1 : name,
            static_cast<unsigned long long>(static_cast<const char*>(e->ExceptionRecord->ExceptionAddress) -
                                            reinterpret_cast<const char*>(module)));
        const HANDLE f = CreateFileW(where, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE && n > 0) {
            DWORD written = 0;
            WriteFile(f, text, static_cast<DWORD>(n), &written, nullptr);
            CloseHandle(f);
        }
    }
    TerminateProcess(GetCurrentProcess(), code);
    return EXCEPTION_EXECUTE_HANDLER;
}

// The shutdown child's release, from this program's TLS callback at DLL_PROCESS_DETACH (ExitProcess, every module's
// detach under way: this program is the last module to detach). A plain value: valid after the destructors.
void* dropAtShutdown = nullptr;
void NTAPI exit_tls_callback(PVOID, DWORD reason, PVOID) {
    if (reason != DLL_PROCESS_DETACH || !dropAtShutdown) return;
    mv::drop_for_tests(static_cast<ID3D12Resource*>(dropAtShutdown));
    wchar_t done[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"SIM_QVFR_EXIT_RETURNED", done, MAX_PATH) > 0) {
        const HANDLE f = CreateFileW(done, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    }
}

// The texture child: 0 once the texture (`room` and `mask`: which) is held (the exit is what the parent judges), 4-6
// when the setup failed. `twice`: the mask's sentinel fired twice more after the end is marked (still one line).
int texture_child(bool room, bool mask, bool markEnding, bool released, bool twice = false) {
    mv::Options o;
    o.eyeW = kEye;
    o.eyeH = kEye;
    o.stages = mv::kStagePost;  // (ACE's: every resource the game makes gets a liveness sentinel)
    o.cacheDir = temp_path(L"mv12-exit-cache");
    if (!mv::early(o)) return 4;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return 5;
    // A room: the eye atlas's colour (two eyes side by side). A mask: a plain target of its own size.
    ID3D12Resource* maskKey = nullptr;
    for (int k = 0; k < 2; ++k) {
        const bool isRoom = k == 1;
        if (isRoom ? !room : !mask) continue;
        const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                     0,
                                     isRoom ? 2 * kEye : 64,
                                     isRoom ? kEye : 32,
                                     1,
                                     1,
                                     isRoom ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        ComPtr<ID3D12Resource> texture;
        if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   nullptr, IID_PPV_ARGS(&texture))) ||
            mv::is_room(texture.Get()) != isRoom)
            return 6;
        mv::mask_test_name(texture.Get());
        mv::mask_test_hold(texture.Get());
        if (!isRoom) maskKey = texture.Get();  // (an address only: its sentinel fired again below)
        texture.Reset();  // (the game's reference let go: maskProduced's is the last; the device lives on with it)
    }
    device.Reset();
    mv::set_exit_unreleased_for_tests(!released);
    simqvfr::logf("exit test child: a %s held at exit, the process's end %s",
                  room && mask ? "mask and a room texture"
                  : room       ? "room texture"
                               : "mask",
                  markEnding ? "marked" : "not marked");
    if (markEnding) simqvfr::log_process_ending();  // (DllMain's DLL_PROCESS_DETACH, before the globals go)
    if (twice && maskKey)
        for (int i = 0; i < 2; ++i) mv::drop_for_tests(maskKey);  // (the same kind again: no second line)
    return 0;
}

// The shutdown child: a thread holds the liveness records' lock (ExitProcess kills it), the release comes at the
// modules' detach. No device: the release is the sentinel's own call (D3D12 has detached by then).
int shutdown_child(bool check) {
    simqvfr::log_shutdown_check_for_tests(check);
    const HANDLE held = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread([held] { mv::hold_records_lock_for_tests(held); }).detach();
    if (!held || WaitForSingleObject(held, 30000) != WAIT_OBJECT_0) return 7;  // (the lock taken: the holder says so)
    static int key = 0;
    dropAtShutdown = &key;
    simqvfr::logf("exit test child: a release at the modules' detach, a lock held, the shutdown check %s",
                  check ? "on" : "off (as before)");
    return 0;
}

int child(const char* what) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(end_with_code);
    int r = 3;
    if (std::strcmp(what, "mask-held") == 0) r = texture_child(false, true, true, false);
    if (std::strcmp(what, "mask-released") == 0) r = texture_child(false, true, true, true);
    if (std::strcmp(what, "room-released") == 0) r = texture_child(true, false, true, true);
    if (std::strcmp(what, "both-released") == 0) r = texture_child(true, true, true, true, true);
    if (std::strcmp(what, "mask-plain") == 0) r = texture_child(false, true, false, true);
    if (std::strcmp(what, "room-plain") == 0) r = texture_child(true, false, false, true);
    if (std::strcmp(what, "shutdown") == 0) r = shutdown_child(true);
    if (std::strcmp(what, "shutdown-old") == 0) r = shutdown_child(false);
    std::fflush(stdout);
    return r;
}

// This program again as the child for `what`, logging into `log`: its exit code (kHung when it was still running after
// `ms`, then ended).
DWORD run_child(const char* what, const fs::path& log, DWORD ms) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_EXIT_WHERE", (log.wstring() + L".where").c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_EXIT_RETURNED", (log.wstring() + L".returned").c_str());
    std::wstring command = L"\"" + std::wstring(exe) + L"\" child ";
    for (const char* c = what; *c; ++c) command += static_cast<wchar_t>(*c);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 0xFFFFFFFF;
    DWORD code = 0xFFFFFFFD;
    if (WaitForSingleObject(pi.hProcess, ms) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, kHung);
        WaitForSingleObject(pi.hProcess, 10000);
    }
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

int count_of(const std::string& text, const char* needle) {
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
}

struct Run {
    const char* what;
    DWORD ms = 120000;
    DWORD code = 0;
    int ready = 0, atExit = 0, resource = 0, room = 0;
    bool returned = false;  // (the shutdown children: the release at the modules' detach returned)
};

}  // namespace

// ExitProcess calls this program's TLS callbacks at DLL_PROCESS_DETACH like a DLL's (the CRT's own are in .CRT$XLA-Z).
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:mv12_exit_tls")
#pragma const_seg(".CRT$XLM")
extern "C" const PIMAGE_TLS_CALLBACK mv12_exit_tls = exit_tls_callback;
#pragma const_seg()

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "child") == 0) return child(argv[2]);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!simqvfr::dxil::dxc_load().compiler) {
        std::puts("note no dxcompiler.dll (SIM_QVFR_DXC_DIR or the Windows SDK): the multi-view's hooks can't start");
        check(false, "exit: dxcompiler.dll found");
        return test_result();
    }
    const fs::path dir = temp_path(L"simqvfr-mv12-exit-test");
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    Run runs[] = {{"mask-held"},  {"mask-released"}, {"room-released"},       {"mask-plain"},
                  {"room-plain"}, {"shutdown"},      {"shutdown-old", 20000}, {"both-released"}};
    for (Run& r : runs) {
        const fs::path log = dir / (std::string(r.what) + ".log");
        r.code = run_child(r.what, log, r.ms);
        const std::string text = read_text(log.wstring());
        const std::string where = read_text(log.wstring() + L".where");
        r.ready = count_of(text, "exit test child: ");
        r.atExit = count_of(text, kAtExit);
        r.resource = count_of(text, "d3d12 multiview: at exit: a resource (");
        r.room = count_of(text, "d3d12 multiview: at exit: a room texture (");
        r.returned = fs::exists(log.wstring() + L".returned", ec);
        std::printf(
            "note child %s: exit code 0x%08lX%s, ready=%d, at-exit lines=%d (resource %d, room texture %d), "
            "release at detach returned=%d%s%s\n",
            r.what, static_cast<unsigned long>(r.code), r.code == kHung ? " (hung: ended)" : "", r.ready, r.atExit,
            r.resource, r.room, r.returned ? 1 : 0, where.empty() ? "" : ", crashed in ", where.c_str());
    }
    const Run &held = runs[0], &mask = runs[1], &room = runs[2], &maskOld = runs[3], &roomOld = runs[4],
              &shut = runs[5], &shutOld = runs[6], &both = runs[7];
    // Held: nothing released at the end, so no sentinel fires. Released: each reaches dropped()'s guard, its kind said.
    const bool heldOk = held.code == 0 && held.ready == 1 && held.atExit == 0;
    const bool releasedOk = mask.code == 0 && mask.ready == 1 && mask.resource == 1 && mask.room == 0 &&
                            room.code == 0 && room.ready == 1 && room.room == 1;
    const bool shutOk = shut.code == 0 && shut.ready == 1 && shut.resource == 1 && shut.returned;
    // Two kinds in one process, the resource's sentinel fired twice more: one line of each kind.
    const bool bothOk = both.code == 0 && both.ready == 1 && both.resource == 1 && both.room == 1 && both.atExit == 2;
    std::printf(
        "d3d12 multiview gate exit two kinds: code=0x%08lX resource_lines=%d room_lines=%d at_exit_lines=%d (want 0, "
        "1, 1, 2) -> %s\n",
        static_cast<unsigned long>(both.code), both.resource, both.room, both.atExit, bothOk ? "PASS" : "CHECK");
    check(bothOk, "exit: two kinds released at the end in one process, the same kind again: one line of each kind");
    std::printf(
        "d3d12 multiview gate exit: held at exit code=0x%08lX lines=%d (want 0, 0: let go unreleased); "
        "released: mask code=0x%08lX resource_lines=%d, room code=0x%08lX room_lines=%d (want 0, 1 each); "
        "shutdown with a lock held code=0x%08lX resource_lines=%d returned=%d (want 0, 1, 1) -> %s\n",
        static_cast<unsigned long>(held.code), held.atExit, static_cast<unsigned long>(mask.code), mask.resource,
        static_cast<unsigned long>(room.code), room.room, static_cast<unsigned long>(shut.code), shut.resource,
        shut.returned ? 1 : 0, heldOk && releasedOk && shutOk ? "PASS" : "CHECK (see the notes)");
    // The controls are judged only on children that got as far as the exit (ready): a setup failure isn't a crash.
    const bool ctlCrashed = maskOld.ready == 1 && roomOld.ready == 1 && maskOld.code != 0 && roomOld.code != 0 &&
                            maskOld.atExit == 0 && roomOld.atExit == 0;
    const bool ctlHung = shutOld.ready == 1 && !shutOld.returned;  // (ended inside the wait, or hung)
    std::printf(
        "d3d12 multiview gate exit control: the end not marked (as before): mask code=0x%08lX room "
        "code=0x%08lX; the shutdown unchecked (as before): code=0x%08lX%s returned=%d -> %s\n",
        static_cast<unsigned long>(maskOld.code), static_cast<unsigned long>(roomOld.code),
        static_cast<unsigned long>(shutOld.code), shutOld.code == kHung ? " (hung)" : "", shutOld.returned ? 1 : 0,
        ctlCrashed && ctlHung ? "FAIL as it must" : "CHECK (exited cleanly: the gate proves nothing)");
    check(heldOk, "exit: the multi-view's references let go unreleased at the module's end (no sentinel fires)");
    check(releasedOk, "exit: released at the end, each sentinel reaches dropped()'s guard, one line of its kind");
    check(shutOk,
          "exit: a release while ExitProcess detaches the modules, before our DllMain, with a lock of ours held: "
          "ignored, exit 0");
    check(ctlCrashed, "exit: control, the end unmarked, the same exit crashes (0xC0000005 in 2.0.6)");
    check(ctlHung,
          "exit: control, the shutdown unchecked, the release waits on the killed thread's lock: never returns "
          "(the process ended there, or hung)");
    return test_result();
}
