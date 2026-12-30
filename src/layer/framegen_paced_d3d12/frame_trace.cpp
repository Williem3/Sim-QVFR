// The D3D12 paced frame generator's frame trace (frame_trace.h): the hooks, the fence stamps and the log. Off unless
// [experiment] framegen_paced_d3d12_frame_trace is not 0 at the start; it only measures, every call passes through.
// - ExecuteCommandLists: the binding queue's vtable and the device's queues' (they differ under a proxy or a wrapper),
//   each patched vtable with its own saved original; every queue but our presenter's, never from its thread; a frame's
//   are those from our xrWaitFrame's return to the pacer's next call. GPU start: one Signal of the trace's own fence
//   before the frame's first submission on the game's direct queue only (the real one under a wrapper, found when a
//   submission through the binding queue passes on to it), value and Signal in one order under that queue's own lock;
//   a first submission on another queue is counted apart, never Signalled there. The engine's own submissions on the
//   game's queue (inside our xrEndFrame) are counted apart.
// - DXGI's Present and Present1: found on a throwaway flip swapchain of ours (a hidden window, a queue of ours), the
//   vtable all of the process's DXGI swapchains share; each chain the game presents to is named once (window, size,
//   format, buffers, waitable, its frame latency). The layer itself presents to no DXGI window (the mirror uses GDI).
// - A thread of the trace's stamps when the game's queue passed the trace's Signal and the frame's end Signal.
#include "layer/framegen_paced_d3d12/frame_trace.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>

#include <share.h>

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
PresentFn presentOriginal = nullptr;
Present1Fn present1Original = nullptr;

// Every queue vtable patched, with what its slot held (a later session's other vtable gets an entry of its own: one saved
// original for all would send the first one's calls to the wrong function). Written once each, before its slot.
constexpr int kVtables = 4;
struct Patched {
    std::atomic<void**> vtable{nullptr};
    ExecuteFn original = nullptr;
};
Patched patched[kVtables];
std::atomic<int> patchedCount{0};
std::mutex patchM;  // making an entry


int launchValue = 0;
std::atomic<int> value{0};
std::atomic<bool> recording{false};

struct Pending {
    FrameRecord f;
    uint64_t n = 0;
    uint64_t window = 0;                    // its window's number (its GPU start's value goes to it alone)
    uint64_t startValue = 0, endValue = 0;  // the trace fence's before the first submit; the game fence's at the end
    ComPtr<ID3D12Fence> endFence;
    int64_t endedNs = 0;  // when its window closed (its stamps' limit runs from it)
};

std::mutex m;                             // everything below; a leaf: nothing is called with it held, the log neither
ID3D12CommandQueue* gameQueue = nullptr;  // the binding's (a wrapper, maybe)
std::atomic<ID3D12CommandQueue*> directQueue{nullptr};  // the real one under it: GPU start is Signalled only there
std::atomic<bool> directSaid{false};                    // its line written (the trace's thread)
uint64_t windowNo = 0;                                  // (under m)
std::atomic<bool> sessionLive{false};                   // frames since the session began (its end said once)
ID3D12CommandQueue* ourQueue = nullptr;  // the presenter's: never the game's work
std::atomic<DWORD> presenterThread{0};   // its calls into the runtime submit the runtime's work: not the game's
ComPtr<ID3D12Fence> fence;               // the trace's own, Signalled on the direct queue before a frame's first submit
std::mutex signalM;                      // the fence's value taken and its Signal issued, in one order (not `m`)
uint64_t fenceValue = 0;                 // (under signalM)
Pending cur;                             // the frame from our xrWaitFrame's return to the pacer's next call
bool open = false;
Pending* begun = nullptr;  // the frame of the last xrBeginFrame (cur, or one closed before its xrEndFrame came)
uint64_t frameNo = 0;
std::deque<Pending> waiting;  // closed, its GPU stamps to come
int64_t lastWaitCall = 0, presenterEnd = 0, prevGpuEnd = 0;
Summary second;
int64_t secondFrom = 0;
uint64_t outsideSecond = 0, lateEndsSecond = 0, elsewhereFirstSecond = 0;  // said in the per-second line
int dumpLeft = 0;
EngineSecond engine;  // the engine's last second (log_window)
std::atomic<bool> passedThrough{false};  // the session the game's own (trace_wrap.cpp): no engine second
// The CSV: one row a second beside the session log, written on the trace's thread, kCsvLimitBytes at most.
constexpr uint64_t kCsvLimitBytes = 4ull << 20;
std::wstring csvPath;
FILE* csvFile = nullptr;
uint64_t csvBytes = 0;
std::vector<std::string> csvRows;    // (under m: taken by the trace's thread)
Summary csv;                         // the frames finished since the last row (under m)
uint64_t csvOutside = 0, csvLateEnds = 0, csvElsewhereFirst = 0;
std::string csvLastState;
std::vector<IDXGISwapChain*> named;  // the chains said once
std::thread& thread = *new std::thread;  // (never destroyed: a joinable one at the process's end would abort it)
std::atomic<bool> quit{false};
HANDLE wake = nullptr;

// Submissions the hooks saw (said at the session's end): the game's in a frame's window, outside one, the engine's own on
// the game's queue.
std::atomic<uint64_t> seenGame{0}, seenOutside{0}, seenOurs{0};
thread_local int inHook = 0;         // a wrapper's call on to the real queue: counted once
thread_local ID3D12CommandQueue* outerQueue = nullptr;  // the queue of this thread's outermost hooked call
thread_local bool inOurEnd = false;  // inside our xrEndFrame: the engine's own submissions

void record_submit(ID3D12CommandQueue* q) {
    if (!recording.load(std::memory_order_relaxed) || q == ourQueue ||
        GetCurrentThreadId() == presenterThread.load(std::memory_order_relaxed))
        return;
    if (inHook > 1) {  // a submission through the game's binding queue passing on: the real, direct queue under it
        if (outerQueue == gameQueue && !directQueue.load(std::memory_order_relaxed) &&
            q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            ID3D12CommandQueue* none = nullptr;
            directQueue.compare_exchange_strong(none, q);
        }
        return;
    }
    if (inOurEnd) {
        ++seenOurs;
        return;
    }
    const bool direct = q == gameQueue || q == directQueue.load(std::memory_order_relaxed);
    const int64_t now = clock_ns();
    bool signal = false;
    uint64_t window = 0;
    {
        std::lock_guard lock(m);
        if (!open) {
            ++seenOutside;
            ++outsideSecond;
            ++csvOutside;
            return;
        }
        ++seenGame;
        if (!cur.f.firstSubmit) {
            cur.f.firstSubmit = now;
            if (!direct) ++elsewhereFirstSecond, ++csvElsewhereFirst;
        }
        if (direct && !cur.startValue) {
            signal = true;
            window = cur.window;
            cur.f.firstDirect = now;
            cur.startValue = UINT64_MAX;  // (taken: the value follows below)
        }
        cur.f.lastSubmit = now;
        ++cur.f.submits;
        cur.f.elsewhere += !direct;
    }
    if (signal) {
        uint64_t v = 0;
        {
            std::lock_guard lock(signalM);  // one queue, values in the order of their Signals
            v = ++fenceValue;
            q->Signal(fence.Get(), v);  // (the queue reaches it when the work before it is done)
        }
        std::lock_guard lock(m);  // (into the window that took it, closed by now or not)
        if (cur.window == window && cur.startValue == UINT64_MAX) {
            cur.startValue = v;
        } else {
            for (Pending& p : waiting)
                if (p.window == window && p.startValue == UINT64_MAX) p.startValue = v;
        }
    }
}

// One hook per entry, each calling its own entry's original: a copy of a vtable we patched (an object given a copied
// vtable, a wrapper built from one) lands on the right one; every call goes on.
template <int I>
void STDMETHODCALLTYPE execute_hook(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (++inHook == 1) outerQueue = q;
    record_submit(q);
    patched[I].original(q, n, lists);
    --inHook;
}
constexpr ExecuteFn kHooks[kVtables] = {&execute_hook<0>, &execute_hook<1>, &execute_hook<2>, &execute_hook<3>};

// Our hook on `table`'s ExecuteCommandLists, with an entry of its own (false: no room, or not patched).
bool hook_vtable(void** table) {
    std::lock_guard lock(patchM);
    const int n = patchedCount.load();
    for (int i = 0; i < n; ++i)
        if (patched[i].vtable.load() == table) return true;  // (this session's again, or a later one's)
    if (n == kVtables) {
        logf("framegen paced d3d12: frame trace: a %dth queue vtable not hooked (%d at most)", n + 1, kVtables);
        return false;
    }
    void* const held = table[simqvfr_slot_ExecuteCommandLists()];
    for (const ExecuteFn h : kHooks)
        if (held == reinterpret_cast<void*>(h)) return true;  // (a copy of a vtable we patched: its slot is ours)
    patched[n].original = reinterpret_cast<ExecuteFn>(held);  // (before the slot: a call finds its original)
    patched[n].vtable.store(table, std::memory_order_release);
    patchedCount.store(n + 1, std::memory_order_release);
    void* original = nullptr;
    return vtable_patch(table, simqvfr_slot_ExecuteCommandLists(), reinterpret_cast<void*>(kHooks[n]), &original);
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
    FrameRecord* f = open               ? &cur.f
                     : !waiting.empty() ? &waiting.back().f
                                        : nullptr;  // (the window open, else the last)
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
        // Once a process: one original each for Present and Present1; another chain vtable later is refused.
        static void** presentTable = nullptr;
        void** table = *reinterpret_cast<void***>(chain.Get());
        if (presentTable && presentTable != table) {
            why = "a second DXGI chain vtable (one is hooked already): not hooked";
        } else if (!presentTable) {
            if (!vtable_hook(table, kSlotPresent, &present_hook, &presentOriginal) ||
                !vtable_hook(table, kSlotPresent1, &present1_hook, &present1Original))
                why = "its vtable could not be patched";
            else
                presentTable = table;
        }
    }
    chain.Reset();
    DestroyWindow(window);
    return why;
}

std::string ptr_text(const void* p) {
    char b[24];
    std::snprintf(b, sizeof(b), "%p", p);
    return b;
}

// The trace's thread: rows to the CSV, past its limit one last line and nothing more.
void write_csv(const std::vector<std::string>& rows) {
    if (!csvFile) return;
    for (const std::string& r : rows) {
        if (csvBytes + r.size() + 2 > kCsvLimitBytes) {
            std::fputs("# the size limit reached: no more rows\n", csvFile);
            std::fclose(csvFile);
            csvFile = nullptr;
            return;
        }
        std::fputs(r.c_str(), csvFile);
        std::fputc('\n', csvFile);
        csvBytes += r.size() + 1;
    }
    std::fflush(csvFile);
}

void open_csv() {
    if (csvFile) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, std::size(name), L"frame-trace-%04d%02d%02d-%02d%02d%02d.csv", t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond);
    csvPath = log_directory() + L"\\" + name;
    csvFile = _wfsopen(csvPath.c_str(), L"w", _SH_DENYNO);  // (readable while it is written)
    csvBytes = 0;
    if (!csvFile) {
        logf("framegen paced d3d12: frame trace: its CSV %ls could not be made", csvPath.c_str());
        csvPath.clear();
        return;
    }
    const std::string head = std::string(
                                 "time,state,seconds,game_fps,refreshes_new,refreshes_again,held_in_begin_ms,"
                                 "held_to_pace_ms,framegen,picture,mode,state_changed,") +
                             Summary::csv_header() +
                             ",submissions_outside_a_frame,ends_after_next_wait,first_submissions_elsewhere,"
                             "direct_queue_found";
    // (state "passed through": the game's own session; its GPU end is a Signal of the trace's at each xrEndFrame)
    write_csv(
        {"# frame trace: a row a second; state 'four views' the paced engine's session, 'passed through' the "
         "game's own (its GPU end a Signal of the trace's at each xrEndFrame, in the baseline too)",
         head});
    logf("framegen paced d3d12: frame trace: a row a second also in %ls (%llu MB at most)", csvPath.c_str(),
         (unsigned long long)(kCsvLimitBytes >> 20));
}

// Under m: the frame's figures; the lines to write after the lock is let go.
// Under m: one CSV row of the frames finished since the last one, with the engine's second (the same second's: the
// engine hands it, log_window) or, passed through, none. `changed`: the state isn't the last row's.
void csv_row(const EngineSecond& e, bool passed) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    const std::string state =
        passed ? std::string("off,-,-") : std::string(e.framegen) + "," + (e.twoX ? "2x" : "own rate") + "," + e.mode;
    const bool changed = !csvLastState.empty() && csvLastState != state;
    csvLastState = state;
    char head[280];
    if (passed)
        std::snprintf(head, sizeof(head), "%02d:%02d:%02d.%03d,passed through,%.2f,%.2f,,,,,%s,%s,", t.wHour, t.wMinute,
                      t.wSecond, t.wMilliseconds, e.seconds, e.gameFps, state.c_str(), changed ? "changed" : "");
    else
        std::snprintf(head, sizeof(head), "%02d:%02d:%02d.%03d,four views,%.2f,%.2f,%llu,%llu,%.3f,%.3f,%s,%s,",
                      t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, e.seconds, e.gameFps, (unsigned long long)e.fresh,
                      (unsigned long long)e.again, e.heldBeginMs, e.heldPaceMs, state.c_str(),
                      changed ? "changed" : "");
    char counts[96];
    std::snprintf(counts, sizeof(counts), ",%llu,%llu,%llu,%d", (unsigned long long)csvOutside,
                  (unsigned long long)csvLateEnds, (unsigned long long)csvElsewhereFirst, directQueue.load() ? 1 : 0);
    csvRows.push_back(head + csv.csv() + counts);
    csv = Summary{};
    csvOutside = csvLateEnds = csvElsewhereFirst = 0;
}

void finish(Pending& p, std::vector<std::string>& lines) {
    second.add(p.f);
    csv.add(p.f);
    if (dumpLeft > 0) {
        --dumpLeft;
        lines.push_back("framegen paced d3d12: frame trace dump: " + dump_line(p.n, p.f));
    }
    const int64_t now = clock_ns();
    if (!secondFrom) secondFrom = now;
    if (now - secondFrom >= 1'000'000'000 && second.frames()) {
        char tail[200];
        std::snprintf(tail, sizeof(tail),
                      "; submissions outside a frame %llu; ends after the next xrWaitFrame call %llu; first "
                      "submissions not on the game's direct queue %llu%s",
                      (unsigned long long)outsideSecond, (unsigned long long)lateEndsSecond,
                      (unsigned long long)elsewhereFirstSecond,
                      directQueue.load() ? "" : "; the game's direct queue not found (its GPU start not known)");
        lines.push_back("framegen paced d3d12: frame trace, " + second.text() + tail);
        if (passedThrough) {  // (no engine: the game's own frames, a row on the trace's own second)
            const double seconds = (double)(now - secondFrom) / 1e9;
            EngineSecond none;
            none.seconds = seconds;
            none.gameFps = seconds > 0 ? csv.frames() / seconds : 0.0;
            csv_row(none, true);
        }
        second = Summary{};
        secondFrom = now;
        outsideSecond = lateEndsSecond = elsewhereFirstSecond = 0;
    }
}

// The stamps: the trace fence's value before a frame's first submission (its queue reached it) and the game fence's at
// its end (its queue passed it), one event each, the oldest frame first. The log is written here, outside the lock.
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
                if (!p.f.gpuStart && p.startValue && p.startValue != UINT64_MAX) {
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
        std::vector<std::string> lines;
        {
            std::lock_guard lock(m);
            int64_t previous = prevGpuEnd;
            const uint64_t reachedValue = fence ? fence->GetCompletedValue() : 0;
            for (Pending& q : waiting) {
                if (!q.f.gpuStart && q.startValue && q.startValue != UINT64_MAX && reachedValue >= q.startValue)
                    q.f.gpuStart = now;
                if (!q.f.gpuEnd && q.endValue && q.endFence && q.endFence->GetCompletedValue() >= q.endValue)
                    q.f.gpuEnd = now;
            }
            while (!waiting.empty()) {
                Pending& p = waiting.front();
                const bool started = p.f.gpuStart || !p.startValue || p.startValue == UINT64_MAX;
                const bool done = started && p.f.gpuEnd;
                if (!done && now - p.endedNs < kStampLimitNs) break;
                p.f.prevGpuEnd = previous;
                if (p.f.gpuEnd) previous = p.f.gpuEnd;
                if (begun == &p) begun = nullptr;
                finish(p, lines);
                waiting.pop_front();
            }
            prevGpuEnd = previous;
        }
        if (ID3D12CommandQueue* d = directQueue.load(); d && gameQueue && !directSaid.exchange(true))
            lines.insert(lines.begin(),
                         "framegen paced d3d12: frame trace: the game's queue " + ptr_text(gameQueue) +
                             (d == gameQueue ? std::string(" is its direct queue") : " passes on to " + ptr_text(d)));
        std::vector<std::string> rows;
        {
            std::lock_guard lock(m);
            rows.swap(csvRows);
        }
        for (const std::string& l : lines) log_line(l.c_str());
        write_csv(rows);
    }
    CloseHandle(reached);
    CloseHandle(passed);
}

// Under m: a session's figures afresh (its start, its end and begin again).
void reset_session() {
    waiting.clear();
    open = false;
    begun = nullptr;
    cur = Pending{};
    prevGpuEnd = presenterEnd = lastWaitCall = secondFrom = 0;
    frameNo = 0;
    second = Summary{};
    outsideSecond = lateEndsSecond = elsewhereFirstSecond = 0;
    csv = Summary{};
    csvOutside = csvLateEnds = csvElsewhereFirst = 0;
    csvLastState.clear();
    engine = EngineSecond{};  // (the engine's values afresh each session)
    named.clear();
}

}  // namespace

void set_launch_value(int v) {
    launchValue = v;
    value = v;
    if (v)
        logf(
            "framegen paced d3d12: frame trace armed (framegen_paced_d3d12_frame_trace=%d): a D3D12 session's "
            "submissions and GPU stamps hooked at its start%s; a line a second",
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
            reset_session();
            fence = f;
            gameQueue = queue;
            ourQueue = ours;
        }
        {
            std::lock_guard lock(signalM);
            fenceValue = 0;
        }
        directQueue = nullptr;
        directSaid = false;
        // The binding queue's own vtable, and the device's queues' where it is another (a proxy, a wrapper, a debug layer).
        void** const binding = *reinterpret_cast<void***>(queue);
        if (!why && !hook_vtable(binding)) why = "the game queue's ExecuteCommandLists could not be hooked";
        ComPtr<ID3D12CommandQueue> probe;
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        if (!why && SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&probe)))) {
            void** const real = *reinterpret_cast<void***>(probe.Get());
            if (real == binding)
                directQueue = queue;  // (no wrapper: the binding's is the direct queue)
            else
                hook_vtable(real);
        }
    }
    const char* presentWhy = why ? "not tried"
                             : launchValue != kWithPresent
                                 ? "not hooked (framegen_paced_d3d12_frame_trace=2 at the launch)"
                                 : hook_present(device);
    if (why) {
        logf("framegen paced d3d12: frame trace: off for this session (%s)", why);
        return;
    }
    open_csv();  // (made before the thread that writes it)
    quit = false;
    if (!wake) wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!thread.joinable()) thread = std::thread(stamp_thread);
    recording = value.load() != 0;
    logf("framegen paced d3d12: frame trace: hooked: the game queue %p's submissions, DXGI's Present %s",
         static_cast<void*>(queue), presentWhy ? presentWhy : "and Present1 (through a throwaway chain of ours)");
}

// The figures said and started afresh; the trace goes on (the same session begun again).
void session_ended() {
    if (!launchValue || !gameQueue || !sessionLive.exchange(false)) return;  // (one line a session's run)
    logf(
        "framegen paced d3d12: frame trace: the session's end: the game's submissions in its frames %llu, outside "
        "them %llu; the engine's own on the game's queue %llu",
        (unsigned long long)seenGame.exchange(0), (unsigned long long)seenOutside.exchange(0),
        (unsigned long long)seenOurs.exchange(0));
    std::lock_guard lock(m);
    reset_session();
}

void stop() {
    session_ended();
    recording = false;
    quit = true;
    if (wake) SetEvent(wake);
    if (thread.joinable()) thread.join();
    std::lock_guard lock(m);
    reset_session();
    gameQueue = nullptr;
    directQueue = nullptr;
}

void live(int v) {
    if (!launchValue) return;  // (the hooks are only there with the key at the start)
    const int was = value.exchange(v);
    {
        std::lock_guard lock(m);
        recording = v != 0 && gameQueue;
        if (v != was) dumpLeft = v ? kDumpFrames : 0;
    }
    if (v == was) return;
    if (v)
        logf("framegen paced d3d12: frame trace: framegen_paced_d3d12_frame_trace=%d: the next %d frames dumped%s", v,
             kDumpFrames,
             v == kWithPresent && launchValue != kWithPresent
                 ? " (DXGI's Present still not hooked: only 2 at the launch hooks it)"
                 : "");
    else
        log_line("framegen paced d3d12: frame trace: framegen_paced_d3d12_frame_trace=0: nothing recorded");
}

bool on() {
    return recording.load(std::memory_order_relaxed);
}

// The window closes at the pacer's next xrWaitFrame call; its GPU stamps come on the trace's thread. Under m.
void close_window(int64_t now) {
    if (!open) return;
    open = false;
    cur.f.nextWaitCall = now;
    cur.n = ++frameNo;
    cur.endedNs = now;
    waiting.push_back(std::move(cur));
    if (begun == &cur) begun = &waiting.back();  // (its xrEndFrame still to come: it goes to this frame)
    cur = Pending{};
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
    cur = Pending{};
    open = true;
    cur.window = ++windowNo;
    sessionLive = true;
    cur.f.waitCall = lastWaitCall;
    cur.f.waitReturn = now;
    cur.f.waitThread = GetCurrentThreadId();
}

void begin_call() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    if (!open) return;
    begun = &cur;
    cur.f.beginCall = now;
    cur.f.renderThread = GetCurrentThreadId();
    cur.f.presenterEnd = presenterEnd;
    // Its frames in flight: those closed whose GPU end its queue hasn't passed yet.
    int flight = 0;
    for (const Pending& p : waiting) flight += p.endFence && p.endValue && p.endFence->GetCompletedValue() < p.endValue;
    cur.f.inFlight = flight;
}

void begin_return() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    if (begun) begun->f.beginReturn = now;
}

void end_call() {
    inOurEnd = true;
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    if (!begun) return;
    begun->f.endCall = now;
    if (begun != &cur) ++lateEndsSecond, ++csvLateEnds;  // (its window closed before: counted, the end its own frame's)
}

void end_return() {
    inOurEnd = false;
}

void end_signal(ID3D12Fence* f, uint64_t v) {
    if (!on() || !f) return;
    std::lock_guard lock(m);
    if (!begun) return;
    begun->endFence = f;
    begun->endValue = v;
    begun = nullptr;  // (the frame ended)
}

void set_passed_through(bool on) {
    passedThrough = on;
}

void runtime_end_return() {
    if (!on()) return;
    const int64_t now = clock_ns();
    std::lock_guard lock(m);
    presenterEnd = now;  // (the runtime's xrEndFrame return stands in for our presenter's)
}

int launch_value() {
    return launchValue;
}

void engine_second(const EngineSecond& e) {
    if (!launchValue) return;
    std::lock_guard lock(m);
    engine = e;
    if (!passedThrough && recording.load() && csv.frames())
        csv_row(e, false);  // (no row without frames)  // (the engine's second and the trace's frames together)
}

std::wstring csv_path() {
    return csvPath;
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

void* execute_slot_for_tests(ID3D12CommandQueue* q) {
    return (*reinterpret_cast<void***>(q))[simqvfr_slot_ExecuteCommandLists()];
}

}  // namespace simqvfr::layer::framegen_paced_d3d12::trace
