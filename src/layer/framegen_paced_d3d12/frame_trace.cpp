// The D3D12 paced frame generator's frame trace (frame_trace.h): the hooks, the fence stamps and the log. Off unless
// [experiment] framegen_paced_d3d12_frame_trace is not 0 at the start; it only measures, every call passes through.
// - ExecuteCommandLists: the binding queue's vtable and the device's queues' (they differ under a proxy or a wrapper),
//   every queue but our presenter's; a frame's are those from our xrWaitFrame's return to the pacer's next call; before
//   the first one Signal of the trace's own fence on that queue (when the queue reached the frame). The engine's own
//   submissions on the game's queue (inside our xrEndFrame) are counted apart.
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
// The key's values: 0 off; 1 (or any other) every part but DXGI's Present; 2 at the launch with it (its hook is made
// only then: no window or swapchain of ours otherwise). Live: 0 records nothing; a change to any other value dumps the
// next 64 frames (1 -> 3, 3 -> 1, ...); it never installs a hook the launch didn't.
constexpr int kWithPresent = 2;
constexpr int64_t kStampLimitNs = 500'000'000;  // a frame whose GPU stamps don't come: summed without them

using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
ExecuteFn executeOriginal = nullptr, executeOriginalReal = nullptr;  // the binding queue's vtable's; the device's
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
    int64_t endedNs = 0;  // when its window closed (its stamps' limit runs from it)
};

std::mutex m;  // everything below; a leaf: nothing is called with it held but the log
ID3D12CommandQueue* gameQueue = nullptr;
ID3D12CommandQueue* ourQueue = nullptr;  // the presenter's: never the game's work
std::atomic<DWORD> presenterThread{0};   // its calls into the runtime submit the runtime's work: not the game's
ComPtr<ID3D12Fence> fence;  // the trace's own, Signalled on the game's queue before a frame's first submission
uint64_t fenceValue = 0;
FrameRecord cur;             // the frame from our xrWaitFrame's return to the pacer's next call
uint64_t curStartValue = 0;  // the trace fence's value Signalled before its first submission
ComPtr<ID3D12Fence> curEndFence;
uint64_t curEndValue = 0;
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

// Submissions the hooks saw (said at the session's end): the game's in a frame's window, outside one, the engine's own on
// the game's queue.
std::atomic<uint64_t> seenGame{0}, seenOutside{0}, seenOurs{0};
thread_local int inHook = 0;         // a wrapper's call on to the real queue: counted once
thread_local bool inOurEnd = false;  // inside our xrEndFrame: the engine's own submissions

void record_submit(ID3D12CommandQueue* q) {
    if (!recording.load(std::memory_order_relaxed) || inHook > 1 || q == ourQueue ||
        GetCurrentThreadId() == presenterThread.load(std::memory_order_relaxed))
        return;
    if (inOurEnd) {
        ++seenOurs;
        return;
    }
    const int64_t now = clock_ns();
    uint64_t signal = 0;
    ID3D12Fence* f = nullptr;
    {
        std::lock_guard lock(m);
        if (!open) {
            ++seenOutside;
            return;
        }
        ++seenGame;
        if (!cur.firstSubmit) {
            cur.firstSubmit = now;
            signal = ++fenceValue;
            f = fence.Get();
        }
        cur.lastSubmit = now;
        ++cur.submits;
        cur.elsewhere += q != gameQueue;
    }
    if (f) {
        q->Signal(f, signal);  // (the queue reaches it when the work before it is done)
        std::lock_guard lock(m);
        if (open && cur.firstSubmit == now) curStartValue = signal;
    }
}

void STDMETHODCALLTYPE execute_hook(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    ++inHook;
    record_submit(q);
    executeOriginal(q, n, lists);
    --inHook;
}
void STDMETHODCALLTYPE execute_hook_real(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    ++inHook;
    record_submit(q);
    executeOriginalReal(q, n, lists);
    --inHook;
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

std::atomic<uint64_t> presentsSeen{0};

void present_record(int64_t in, int64_t out, UINT sync, UINT flags) {
    ++presentsSeen;
    std::lock_guard lock(m);
    FrameRecord* f = open ? &cur : lastEnded ? &lastEnded->f : nullptr;  // (the window open, else the last one)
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
            "framegen paced d3d12: frame trace on (framegen_paced_d3d12_frame_trace=%d): the game's submissions and "
            "the GPU stamps hooked at the session's start%s; a line a second",
            v,
            v == kWithPresent
                ? ", DXGI's Present too (2)"
                : "; DXGI's Present not hooked (only framegen_paced_d3d12_frame_trace=2 at the launch adds it)");
}

void start(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12CommandQueue* ours) {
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
            ourQueue = ours;
        }
        // The binding queue's own vtable, and the device's queues' where it is another (a proxy, a wrapper, a debug layer).
        if (!why && !vtable_hook(*reinterpret_cast<void***>(queue), simqvfr_slot_ExecuteCommandLists(), &execute_hook,
                                 &executeOriginal))
            why = "the game queue's ExecuteCommandLists could not be hooked";
        ComPtr<ID3D12CommandQueue> probe;
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        if (!why && SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&probe))) &&
            *reinterpret_cast<void***>(probe.Get()) != *reinterpret_cast<void***>(queue))
            vtable_hook(*reinterpret_cast<void***>(probe.Get()), simqvfr_slot_ExecuteCommandLists(), &execute_hook_real,
                        &executeOriginalReal);
    }
    const char* presentWhy = why ? "not tried"
                             : launchValue != kWithPresent
                                 ? "not hooked (framegen_paced_d3d12_frame_trace=2 at the launch)"
                                 : hook_present(device);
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
            "framegen paced d3d12: frame trace: the session's end: the game's submissions in its frames %llu, outside "
            "them %llu; the engine's own on the game's queue %llu",
            (unsigned long long)seenGame.exchange(0), (unsigned long long)seenOutside.exchange(0),
            (unsigned long long)seenOurs.exchange(0));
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
            logf("framegen paced d3d12: frame trace: framegen_paced_d3d12_frame_trace=%d: the next %d frames dumped%s",
                 v, kDumpFrames,
                 v == kWithPresent && launchValue != kWithPresent
                     ? " (DXGI's Present still not hooked: only 2 at the launch hooks it)"
                     : "");
        else
            log_line("framegen paced d3d12: frame trace: framegen_paced_d3d12_frame_trace=0: nothing recorded");
    }
}

bool on() {
    return recording.load(std::memory_order_relaxed);
}

// The window closes at the pacer's next xrWaitFrame call; its GPU stamps come on the trace's thread.
void close_window(int64_t now) {
    if (!open) return;
    open = false;
    cur.nextWaitCall = now;
    Pending p;
    p.f = cur;
    p.n = ++frameNo;
    p.startValue = cur.firstSubmit ? curStartValue : 0;
    p.endFence = curEndFence;
    p.endValue = curEndValue;
    p.endedNs = now;
    waiting.push_back(std::move(p));
    lastEnded = &waiting.back();
    curEndFence.Reset();
    curEndValue = 0;
}

void wait_call() {
    if (!on()) return;
    const int64_t now = clock_ns();
    {
        std::lock_guard lock(m);
        lastWaitCall = now;
        close_window(now);
    }
    if (wake) SetEvent(wake);
}

void wait_return() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    close_window(now);  // (a wait whose call wasn't seen)
    cur = FrameRecord{};
    curStartValue = 0;
    open = true;
    cur.waitCall = lastWaitCall;
    cur.waitReturn = now;
    cur.waitThread = GetCurrentThreadId();
}

void begin_call() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    if (!open) return;
    cur.beginCall = now;
    cur.renderThread = GetCurrentThreadId();
    cur.presenterEnd = presenterEnd;
    // Its frames in flight: those ended whose GPU end its queue hasn't passed yet.
    int flight = 0;
    for (const Pending& p : waiting) flight += p.endFence && p.endValue && p.endFence->GetCompletedValue() < p.endValue;
    cur.inFlight = flight;
}

void begin_return() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    if (open) cur.beginReturn = now;
}

void end_call() {
    inOurEnd = true;
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    if (open) cur.endCall = now;
    lastEndCall = now;
}

void end_return() {
    inOurEnd = false;
}

void end_signal(ID3D12Fence* f, uint64_t v) {
    if (!on() || !f) return;
    std::lock_guard lock(m);
    if (!open) return;
    curEndFence = f;
    curEndValue = v;
}

void presenter_end_return() {
    presenterThread = GetCurrentThreadId();
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    presenterEnd = now;
}

const char* hook_present_for_tests(ID3D12Device* device) {
    return hook_present(device);
}

void set_recording_for_tests(bool on) {
    recording = on;
}

uint64_t presents_seen_for_tests() {
    return presentsSeen;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12::trace
