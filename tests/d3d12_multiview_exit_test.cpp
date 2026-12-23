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
// Gate: both exit with code 0, one "at exit" line each. Control: the process's end not marked (as before the fix,
// where nothing checked it): both must crash.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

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

// The child: 0 once the texture is held (the exit is what the parent judges), 4-6 when the setup failed.
int child(const char* what, bool markEnding) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(end_with_code);
    const bool room = std::strcmp(what, "room") == 0;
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
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 room ? 2 * kEye : 64,
                                 room ? kEye : 32,
                                 1,
                                 1,
                                 room ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> texture;
    if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                               nullptr, IID_PPV_ARGS(&texture))) ||
        mv::is_room(texture.Get()) != room)
        return 6;
    mv::mask_test_name(texture.Get());
    mv::mask_test_hold(texture.Get());
    texture.Reset();  // (the game's reference let go: maskProduced's is the last; the device lives on with it)
    device.Reset();
    simqvfr::logf("exit test child: a %s held at exit, the process's end %s", room ? "room texture" : "mask",
                  markEnding ? "marked" : "not marked");
    if (markEnding) simqvfr::log_process_ending();  // (DllMain's DLL_PROCESS_DETACH, before the globals go)
    std::fflush(stdout);
    return 0;
}

// This program again as the child for `what`, logging into `log`: its exit code.
DWORD run_child(const char* what, bool markEnding, const fs::path& log) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", log.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_EXIT_WHERE", (log.wstring() + L".where").c_str());
    std::wstring command = L"\"" + std::wstring(exe) + L"\" child ";
    for (const char* c = what; *c; ++c) command += static_cast<wchar_t>(*c);
    command += markEnding ? L" ending" : L" plain";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 0xFFFFFFFF;
    if (WaitForSingleObject(pi.hProcess, 120000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 0xFFFFFFFE);
    DWORD code = 0xFFFFFFFD;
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

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc == 4 && std::strcmp(argv[1], "child") == 0) return child(argv[2], std::strcmp(argv[3], "ending") == 0);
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
    struct Run {
        const char* what;
        bool ending;
        DWORD code = 0;
        int ready = 0, atExit = 0;
    } runs[] = {{"mask", true}, {"room", true}, {"mask", false}, {"room", false}};
    for (Run& r : runs) {
        const fs::path log = dir / (std::string(r.what) + (r.ending ? "-ending.log" : "-plain.log"));
        r.code = run_child(r.what, r.ending, log);
        const std::string text = read_text(log.wstring());
        r.ready = count_of(text, "exit test child: ");
        r.atExit = count_of(text, kAtExit);
        const std::string where = read_text(log.wstring() + L".where");
        std::printf("note child %s %s: exit code 0x%08lX, ready=%d, at-exit lines=%d%s%s\n", r.what,
                    r.ending ? "ending" : "plain", static_cast<unsigned long>(r.code), r.ready, r.atExit,
                    where.empty() ? "" : ", crashed in ", where.c_str());
    }
    const Run &mask = runs[0], &room = runs[1], &maskOld = runs[2], &roomOld = runs[3];
    const bool ok =
        mask.code == 0 && room.code == 0 && mask.ready == 1 && room.ready == 1 && mask.atExit == 1 && room.atExit == 1;
    std::printf(
        "d3d12 multiview gate exit: mask held at exit code=0x%08lX at_exit_lines=%d, room held at exit "
        "code=0x%08lX at_exit_lines=%d (want 0 and 1 each) -> %s\n",
        static_cast<unsigned long>(mask.code), mask.atExit, static_cast<unsigned long>(room.code), room.atExit,
        ok ? "PASS" : "CHECK (a child crashed or its line is missing)");
    // The control is judged only on children that got as far as the exit (ready): a setup failure isn't a crash.
    const bool ctlCrashed = maskOld.ready == 1 && roomOld.ready == 1 && maskOld.code != 0 && roomOld.code != 0 &&
                            maskOld.atExit == 0 && roomOld.atExit == 0;
    std::printf(
        "d3d12 multiview gate exit control: the process's end not marked (nothing checked it, as before): "
        "mask code=0x%08lX room code=0x%08lX -> %s\n",
        static_cast<unsigned long>(maskOld.code), static_cast<unsigned long>(roomOld.code),
        ctlCrashed ? "FAIL as it must" : "CHECK (exited cleanly: the gate proves nothing)");
    check(ok,
          "exit: a texture held by the multi-view's globals at the process's end is released without a crash, "
          "one line says so");
    check(ctlCrashed, "exit: control, the process's end unmarked, the same exit crashes (0xC0000005 in 2.0.6)");
    return test_result();
}
