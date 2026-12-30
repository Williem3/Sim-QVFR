// The D3D12 paced frame generator's frame trace (frame_trace.h): the hooks, the fence stamps and the log. Off unless
// [experiment] framegen_paced_d3d12_frame_trace is not 0 at the start; it only measures, every call passes through.
// - The game queue's ExecuteCommandLists: a vtable hook (the queues' vtable, filtered to the game's queue); before the
//   frame's first submission one Signal of the trace's own fence on that queue (when the queue reached the frame).
// - DXGI's Present and Present1: found on a throwaway flip swapchain of ours (a hidden window, a queue of ours), the
//   vtable all of the process's DXGI swapchains share; each chain the game presents to is named once (window, size,
//   format, buffers, waitable, its frame latency). The layer itself presents to no DXGI window (the mirror uses GDI).
// - A thread of the trace's stamps when the game's queue passed the trace's Signal and the frame's end Signal.
#include "layer/framegen_paced_d3d12/frame_trace.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "engine/code_patch.h"
#include "engine/d3d12_multiview.h"
#include "layer/framegen_paced/clocks.h"
#include "log.h"

extern "C" size_t simqvfr_slot_ExecuteCommandLists(void);

namespace simqvfr::layer::framegen_paced_d3d12::trace {
namespace {

using framegen_paced::clock_ns;
using Microsoft::WRL::ComPtr;

constexpr size_t kSlotPresent = 8, kSlotPresent1 = 22;  // IDXGISwapChain::Present, IDXGISwapChain1::Present1
constexpr int kDumpFrames = 64;
constexpr int64_t kStampLimitNs = 500'000'000;  // a frame whose GPU stamps don't come: summed without them

using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
ExecuteFn executeOriginal = nullptr;
PresentFn presentOriginal = nullptr;
Present1Fn present1Original = nullptr;

int launchValue = 0;
std::atomic<int> value{0};
std::atomic<bool> recording{false};

struct Pending {
    FrameRecord f;
    uint64_t n = 0;
    uint64_t startValue = 0, endValue = 0;  // the trace fence's before the first submit; the game fence's at the end
    ComPtr<ID3D12Fence> endFence;
    int64_t endedNs = 0;  // when its xrEndFrame was called (its stamps' limit runs from it)
};

std::mutex m;  // everything below; a leaf: nothing is called with it held but the log
ID3D12CommandQueue* gameQueue = nullptr;
ComPtr<ID3D12Fence> fence;  // the trace's own, Signalled on the game's queue before a frame's first submission
uint64_t fenceValue = 0;
FrameRecord cur;             // the frame between its xrBeginFrame and its xrEndFrame
uint64_t curStartValue = 0;  // the trace fence's value Signalled before its first submission
bool open = false;
uint64_t frameNo = 0;
std::deque<Pending> waiting;  // ended, its GPU stamps to come
int64_t lastWaitReturn = 0, lastWaitCall = 0, presenterEnd = 0, prevGpuEnd = 0;
uint32_t lastWaitThread = 0;
int64_t lastEndCall = 0;
Pending* lastEnded = nullptr;  // for a Present after the end, and the pacer's next wait
Summary second;
int64_t secondFrom = 0;
int dumpLeft = 0;
std::vector<IDXGISwapChain*> named;  // the chains said once
std::thread& thread = *new std::thread;  // (never destroyed: a joinable one at the process's end would abort it)
std::atomic<bool> quit{false};
HANDLE wake = nullptr;

std::atomic<uint64_t> seenGame{0}, seenOther{0}, seenOutside{0};  // submissions the hook saw (said at the end)

void STDMETHODCALLTYPE execute_hook(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (recording.load(std::memory_order_relaxed)) ++(q == gameQueue ? seenGame : seenOther);
    if (recording.load(std::memory_order_relaxed) && q == gameQueue) {
        const int64_t now = clock_ns();
        uint64_t signal = 0;
        ID3D12Fence* f = nullptr;
        {
            std::lock_guard lock(m);
            if (!open && ++seenOutside <= 3)
                logf(
                    "framegen paced d3d12: frame trace: a submission on the game's queue outside a frame (thread %lu): "
                    "%.2f ms after the last xrBeginFrame call, %.2f ms after the last xrEndFrame call",
                    GetCurrentThreadId(), cur.beginCall ? (double)(now - cur.beginCall) / 1e6 : -1.0,
                    lastEndCall ? (double)(now - lastEndCall) / 1e6 : -1.0);
            if (open) {
                if (!cur.firstSubmit) {
                    cur.firstSubmit = now;
                    signal = ++fenceValue;
                    f = fence.Get();
                }
                cur.lastSubmit = now;
                ++cur.submits;
            }
        }
        if (f) {
            q->Signal(f, signal);  // (the queue reaches it when the work before it is done)
            std::lock_guard lock(m);
            if (open && cur.firstSubmit == now) curStartValue = signal;
        }
    }
    executeOriginal(q, n, lists);
}

void name_chain(IDXGISwapChain* chain) {
    {
        std::lock_guard lock(m);
        if (std::find(named.begin(), named.end(), chain) != named.end()) return;
        named.push_back(chain);
    }
    DXGI_SWAP_CHAIN_DESC d{};
    chain->GetDesc(&d);
    UINT latency = 0;
    ComPtr<IDXGISwapChain2> c2;
    const bool waitable = (d.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
    if (waitable && SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&c2)))) c2->GetMaximumFrameLatency(&latency);
    logf(
        "framegen paced d3d12: frame trace: a desktop chain %p presented to: window %p, %ux%u format %d, %u buffers, "
        "swap effect %d, flags 0x%x (%s%s)",
        static_cast<void*>(chain), static_cast<void*>(d.OutputWindow), d.BufferDesc.Width, d.BufferDesc.Height,
        (int)d.BufferDesc.Format, d.BufferCount, (int)d.SwapEffect, d.Flags,
        waitable ? "waitable, its maximum frame latency " : "not waitable",
        waitable ? std::to_string(latency).c_str() : "");
}

void present_record(int64_t in, int64_t out, UINT sync, UINT flags) {
    std::lock_guard lock(m);
    FrameRecord* f = open ? &cur : lastEnded ? &lastEnded->f : nullptr;
    if (!f) return;
    ++f->presents;
    f->presentIn = in;
    f->presentOut = out;
    f->syncInterval = (int)sync;
    f->presentFlags = flags;
    f->presentThread = GetCurrentThreadId();
}

HRESULT STDMETHODCALLTYPE present_hook(IDXGISwapChain* chain, UINT sync, UINT flags) {
    if (!recording.load(std::memory_order_relaxed)) return presentOriginal(chain, sync, flags);
    name_chain(chain);
    const int64_t in = clock_ns();
    const HRESULT r = presentOriginal(chain, sync, flags);
    present_record(in, clock_ns(), sync, flags);
    return r;
}

HRESULT STDMETHODCALLTYPE present1_hook(IDXGISwapChain1* chain, UINT sync, UINT flags,
                                        const DXGI_PRESENT_PARAMETERS* p) {
    if (!recording.load(std::memory_order_relaxed)) return present1Original(chain, sync, flags, p);
    name_chain(chain);
    const int64_t in = clock_ns();
    const HRESULT r = present1Original(chain, sync, flags, p);
    present_record(in, clock_ns(), sync, flags);
    return r;
}

// DXGI's Present through a swapchain of ours on a hidden window: the vtable every flip swapchain in the process uses.
const char* hook_present(ID3D12Device* device) {
    const mv12::OwnScope own;
    ComPtr<ID3D12CommandQueue> q;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return "no queue of ours for the throwaway chain";
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return "no DXGI factory";
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SimQvfrFrameTraceProbe";
    RegisterClassW(&wc);
    const HWND window =
        CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window) return "no window for the throwaway chain";
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = d.Height = 8;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> chain;
    const HRESULT made = factory->CreateSwapChainForHwnd(q.Get(), window, &d, nullptr, nullptr, &chain);
    const char* why = nullptr;
    if (FAILED(made)) {
        why = "the throwaway chain could not be made";
    } else {
        void** table = *reinterpret_cast<void***>(chain.Get());
        if (!vtable_hook(table, kSlotPresent, &present_hook, &presentOriginal) ||
            !vtable_hook(table, kSlotPresent1, &present1_hook, &present1Original))
            why = "its vtable could not be patched";
    }
    chain.Reset();
    DestroyWindow(window);
    return why;
}

void finish(Pending& p) {
    second.add(p.f);
    if (dumpLeft > 0) {
        --dumpLeft;
        logf("framegen paced d3d12: frame trace dump: %s", dump_line(p.n, p.f).c_str());
    }
    const int64_t now = clock_ns();
    if (!secondFrom) secondFrom = now;
    if (now - secondFrom >= 1'000'000'000 && second.frames()) {
        logf("framegen paced d3d12: frame trace, %s", second.text().c_str());
        second = Summary{};
        secondFrom = now;
    }
}

// The stamps: the trace fence's value before a frame's first submission (its queue reached it) and the game fence's at
// its end (its queue passed it), one event each, the oldest frame first.
void stamp_thread() {
    const HANDLE reached = CreateEventW(nullptr, FALSE, FALSE, nullptr),
                 passed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    while (!quit.load()) {
        uint64_t startValue = 0, endValue = 0;
        ComPtr<ID3D12Fence> endFence;
        bool any = false;
        {
            std::lock_guard lock(m);
            for (Pending& p : waiting) {
                if (!p.f.gpuStart && p.startValue) {
                    startValue = p.startValue;
                    any = true;
                    break;
                }
            }
            for (Pending& p : waiting) {
                if (!p.f.gpuEnd && p.endValue && p.endFence) {
                    endValue = p.endValue;
                    endFence = p.endFence;
                    any = true;
                    break;
                }
            }
        }
        HANDLE events[3] = {wake, nullptr, nullptr};
        DWORD count = 1;
        if (startValue && fence && SUCCEEDED(fence->SetEventOnCompletion(startValue, reached)))
            events[count++] = reached;
        if (endValue && SUCCEEDED(endFence->SetEventOnCompletion(endValue, passed))) events[count++] = passed;
        WaitForMultipleObjects(count, events, FALSE, any ? 50 : 200);
        const int64_t now = clock_ns();
        std::lock_guard lock(m);
        int64_t previous = prevGpuEnd;
        const uint64_t reachedValue = fence ? fence->GetCompletedValue() : 0;
        for (Pending& q : waiting) {
            if (!q.f.gpuStart && q.startValue && reachedValue >= q.startValue) q.f.gpuStart = now;
            if (!q.f.gpuEnd && q.endValue && q.endFence && q.endFence->GetCompletedValue() >= q.endValue)
                q.f.gpuEnd = now;
        }
        while (!waiting.empty()) {
            Pending& p = waiting.front();
            const bool done = (p.f.gpuStart || !p.startValue) && p.f.gpuEnd;
            if (!done && now - p.endedNs < kStampLimitNs) break;
            p.f.prevGpuEnd = previous;
            if (p.f.gpuEnd) previous = p.f.gpuEnd;
            if (lastEnded == &p) lastEnded = nullptr;
            finish(p);
            waiting.pop_front();
        }
        prevGpuEnd = previous;
    }
    CloseHandle(reached);
    CloseHandle(passed);
}

}  // namespace

void set_launch_value(int v) {
    launchValue = v;
    value = v;
    if (v)
        logf(
            "framegen paced d3d12: frame trace on (framegen_paced_d3d12_frame_trace=%d): the game queue's "
            "submissions, DXGI's Present and the GPU stamps are hooked at the session's start; a line a second",
            v);
}

void start(ID3D12Device* device, ID3D12CommandQueue* queue) {
    if (!launchValue || !device || !queue) return;
    const char* why = nullptr;
    {
        const mv12::OwnScope own;
        ComPtr<ID3D12Fence> f;
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
            why = "no fence";
        } else {
            std::lock_guard lock(m);
            fence = f;
            gameQueue = queue;
        }
        // The game queue's own vtable (a debug layer or a proxy gives queues vtables of their own).
        if (!why && !vtable_hook(*reinterpret_cast<void***>(queue), simqvfr_slot_ExecuteCommandLists(), &execute_hook,
                                 &executeOriginal))
            why = "the game queue's ExecuteCommandLists could not be hooked";
    }
    const char* presentWhy = why ? "not tried" : hook_present(device);
    if (why) {
        logf("framegen paced d3d12: frame trace: off for this session (%s)", why);
        return;
    }
    quit = false;
    if (!wake) wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!thread.joinable()) thread = std::thread(stamp_thread);
    recording = value.load() != 0;
    logf("framegen paced d3d12: frame trace: hooked: the game queue %p's submissions, DXGI's Present %s",
         static_cast<void*>(queue), presentWhy ? presentWhy : "and Present1 (through a throwaway chain of ours)");
}

void stop() {
    if (launchValue && gameQueue)
        logf(
            "framegen paced d3d12: frame trace: the session's end: submissions seen on the game's queue %llu (%llu "
            "outside xrBeginFrame..xrEndFrame), on other queues %llu",
            (unsigned long long)seenGame.exchange(0), (unsigned long long)seenOutside.exchange(0),
            (unsigned long long)seenOther.exchange(0));
    recording = false;
    quit = true;
    if (wake) SetEvent(wake);
    if (thread.joinable()) thread.join();
    std::lock_guard lock(m);
    waiting.clear();
    lastEnded = nullptr;
    open = false;
    gameQueue = nullptr;
}

void live(int v) {
    if (!launchValue) return;  // (the hooks are only there with the key at the start)
    const int was = value.exchange(v);
    recording = v != 0 && gameQueue;
    if (v != was) {
        std::lock_guard lock(m);
        dumpLeft = v ? kDumpFrames : 0;
        if (v)
            logf("framegen paced d3d12: frame trace: framegen_paced_d3d12_frame_trace=%d: the next %d frames dumped", v,
                 kDumpFrames);
        else
            log_line("framegen paced d3d12: frame trace: framegen_paced_d3d12_frame_trace=0: nothing recorded");
    }
}

bool on() {
    return recording.load(std::memory_order_relaxed);
}

void wait_call() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    lastWaitCall = now;
    if (lastEnded && !lastEnded->f.nextWaitCall) lastEnded->f.nextWaitCall = now;
}

void wait_return() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    lastWaitReturn = now;
    lastWaitThread = GetCurrentThreadId();
}

void begin_call() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    cur = FrameRecord{};
    curStartValue = 0;
    open = true;
    cur.waitCall = lastWaitCall;
    cur.waitReturn = lastWaitReturn;
    cur.waitThread = lastWaitThread;
    cur.beginCall = now;
    cur.renderThread = GetCurrentThreadId();
    cur.presenterEnd = presenterEnd;
}

void begin_return() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    if (open) cur.beginReturn = now;
}

void end_call() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    if (!open) return;
    open = false;
    Pending p;
    p.f = cur;
    p.n = ++frameNo;
    p.startValue = cur.firstSubmit ? curStartValue : 0;
    p.f.endCall = now;
    lastEndCall = now;
    p.endedNs = now;
    waiting.push_back(std::move(p));
    lastEnded = &waiting.back();
}

void end_signal(ID3D12Fence* f, uint64_t v) {
    if (!on() || !f) return;
    {
        std::lock_guard lock(m);
        if (!lastEnded) return;
        lastEnded->endFence = f;
        lastEnded->endValue = v;
    }
    SetEvent(wake);
}

void presenter_end_return() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    presenterEnd = now;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12::trace
