// The frame trace's DXGI Present hook (layer/framegen_paced_d3d12/frame_trace.cpp, framegen_paced_d3d12_frame_trace=2)
// without the engine: a WARP device, a hidden window and a flip swapchain on a D3D12 queue of the test's. 200 presents
// without the hook (Present and Present1, sync interval 0 and 1), the hook made while another thread presents, the same
// 200 through it passing through, then recording, then the chain and its window destroyed and a new one presented to.
// Each phase says it began and ended (flushed): a process that ends names the phase it ended in. First, in this fresh
// process, the key at 0: the trace's start leaves every vtable slot as it was.
#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

#include "layer/framegen_paced_d3d12/frame_trace.h"
#include "test_util.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace tr = simqvfr::layer::framegen_paced_d3d12::trace;

void gate(const char* rung, bool ok, const std::string& values) {
    std::printf("framegen_paced_d3d12_present gate %s: %s -> %s\n", rung, values.c_str(), ok ? "PASS" : "CHECK");
    std::fflush(stdout);
    check(ok, rung);
}
void phase(const char* what) {
    std::printf("framegen_paced_d3d12_present: %s\n", what);
    std::fflush(stdout);
}

struct Desktop {
    HWND window = nullptr;
    ComPtr<IDXGISwapChain1> chain;
    bool make(IDXGIFactory2* factory, ID3D12CommandQueue* queue) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SimQvfrPresentTest";
        RegisterClassW(&wc);
        window =
            CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 64, 48, nullptr, nullptr, wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = 64;
        d.Height = 48;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        return window && SUCCEEDED(factory->CreateSwapChainForHwnd(queue, window, &d, nullptr, nullptr, &chain));
    }
    void destroy() {
        chain.Reset();
        if (window) DestroyWindow(window);
        window = nullptr;
    }
};

// `n` presents in four kinds; the failures (an HRESULT that is neither S_OK nor a status: occluded counts as fine).
int presents(IDXGISwapChain1* chain, int n) {
    int failed = 0;
    for (int i = 0; i < n; ++i) {
        const UINT sync = (i / (n / 4)) % 2;
        const DXGI_PRESENT_PARAMETERS p{};
        const HRESULT r = (i / (n / 2)) % 2 ? chain->Present1(sync, 0, &p) : chain->Present(sync, 0);
        failed += FAILED(r);
    }
    return failed;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
        check(false, "a WARP device and its queue");
        return test_result();
    }
    Desktop a;
    gate("chain", a.make(factory.Get(), queue.Get()), "a hidden window's flip chain on a D3D12 queue");
    if (!a.chain) return test_result();

    // The key at 0 (this process fresh): the trace's start touches neither the queues' nor the chains' vtable.
    void** const chainTable = *reinterpret_cast<void***>(a.chain.Get());
    void* const executeBefore = tr::execute_slot_for_tests(queue.Get());
    void* const presentBefore = chainTable[8];
    void* const present1Before = chainTable[22];
    tr::set_launch_value(0);
    tr::start(device.Get(), queue.Get(), nullptr);
    tr::live(1);  // (live: no hook the launch didn't make)
    gate("key0_untouched",
         tr::execute_slot_for_tests(queue.Get()) == executeBefore && chainTable[8] == presentBefore &&
             chainTable[22] == present1Before && !tr::on(),
         "the key at 0 at the start, then 1 live: ExecuteCommandLists, Present and Present1 slots as they were");

    phase("200 presents without the hook: begun");
    const int plain = presents(a.chain.Get(), 200);
    phase("200 presents without the hook: ended");
    gate("without_hook", plain == 0, "failed presents " + std::to_string(plain));

    phase("the hook made while another thread presents: begun");
    std::atomic<bool> stop{false};
    std::atomic<int> during{0}, duringFailed{0};
    std::thread other([&] {
        while (!stop) {
            duringFailed += FAILED(a.chain->Present(0, 0));
            ++during;
        }
    });
    Sleep(50);
    const char* why = tr::hook_present_for_tests(device.Get());
    Sleep(50);
    stop = true;
    other.join();
    phase("the hook made while another thread presents: ended");
    gate("hook_made", !why && during > 0 && duringFailed == 0,
         std::string("hooked: ") + (why ? why : "yes") + ", presents on the other thread meanwhile " +
             std::to_string(during) + " (failed " + std::to_string(duringFailed) + ")");

    phase("200 presents through the hook, passing through: begun");
    const uint64_t seen0 = tr::presents_seen_for_tests();
    const int through = presents(a.chain.Get(), 200);
    const uint64_t seen1 = tr::presents_seen_for_tests();
    phase("200 presents through the hook, passing through: ended");
    gate("passing_through", through == 0 && seen1 == seen0,
         "failed presents " + std::to_string(through) + ", recorded " + std::to_string(seen1 - seen0) + " (none)");

    phase("200 presents through the hook, recording: begun");
    tr::set_recording_for_tests(true);
    const int recorded = presents(a.chain.Get(), 200);
    const uint64_t seen2 = tr::presents_seen_for_tests();
    tr::set_recording_for_tests(false);
    phase("200 presents through the hook, recording: ended");
    gate("recording", recorded == 0 && seen2 - seen1 == 200,
         "failed presents " + std::to_string(recorded) + ", recorded " + std::to_string(seen2 - seen1) + " of 200");

    phase("the chain and its window destroyed, a new one presented to: begun");
    a.destroy();
    Desktop b;
    const bool remade = b.make(factory.Get(), queue.Get());
    tr::set_recording_for_tests(true);
    const int again = remade ? presents(b.chain.Get(), 40) : -1;
    tr::set_recording_for_tests(false);
    b.destroy();
    phase("the chain and its window destroyed, a new one presented to: ended");
    gate("remade", remade && again == 0,
         "a new chain made " + std::to_string(remade) + ", failed presents " + std::to_string(again));
    gate("device", SUCCEEDED(device->GetDeviceRemovedReason()), "the device not removed");
    return test_result();
}
