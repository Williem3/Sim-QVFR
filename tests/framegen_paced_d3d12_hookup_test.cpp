// Offline check of the D3D12 paced frame generator's generated pictures through the whole hook-up (layer/
// framegen_paced_d3d12/): a made-up D3D12 mod hands its own motion vectors and depth, the layer's composition record
// names the eyes' swapchain as its composed output (quad.outChain), and every frame goes through the real
// end_frame -> take_picture -> picture_signalled -> presenter -> record_moved, on a WARP device with the debug layer,
// against the fake runtime of tests/framegen_paced_d3d12_fake.h, which reads back a row of every picture it shows.
//
// The scene: a bright bar on a dark ground in each eye, 8 texels further right in every game frame; the mod's vectors say
// so everywhere (8 texels towards the frame before). The game runs at half the refresh: each frame in its own refresh as
// drawn (the bar at 16 + 8k, from the left again every 60 frames), in the next moved on by half a step (16 + 8k + 4).
//
// | Check                                                        | Its control (planted defect)                    |
// |--------------------------------------------------------------|-------------------------------------------------|
// | moved on by half the step, the game's poses, nothing else    | fractionTwice: moved on by a whole step         |
// | each refresh something new                                   | framegen_paced_picture=copy: each frame twice   |
// | Picture Perfect: moved back before its own refresh           | the lowest-latency mode: nothing moved back     |
// | no vectors: shown as drawn, the reason in the log            | with vectors: moved                             |
// | turned off live: as drawn, the warp's textures let go; back on | keepWarpWhenOff: the textures stay           |
// | the eyes' size changed live: still moved on, no error         | the composition record left on the old chain    |
// | memory short in the middle: nothing moved on from then on     | moveWhenShort                                   |
// | the session's end with copies on a held-up game queue: clean  | releaseEarly: freed before the game's queue     |
// | (observed, no gate) a presenter stall of 1 s: what is shown after it                                       |
// | an access violation in the mod's view call: 100 frames go on, | ignoreBroken: pictures made again after it      |
// | pictures off for the session, the game at its own rate        |                                                 |
// | no vectors for a while: the game at its own rate; one frame   | ownRateNever: 2x kept without them              |
// | without them: nothing changes                                 |                                                 |
// | Automatic: a light game to the full rate, a heavy one to 2x,  | ignoreAutomatic: never fed                      |
// | no repeat, step back or frame left out at a change            |                                                 |
// | Automatic: a GPU-bound game stays at 2x; a GPU time not known | the GPU at 2 ms; zeroGpuUnknown: fed as 0       |
// | stays at 2x, said once                                        |                                                 |
// | the overlay's total: new pictures only (copies don't count)   | osdCountsRepeats                                |
// | framegen_mode switched live, extrapolate <-> interpolate      | switchHoldsGame: the game held at each switch   |
// | the presenter holding its frame for two of the game's frames  | fractionTwice                                   |
// | the bars' rule: a step back counted, the bar's wrap not       | made-up rows with a step back and a frame left out |
// Picture Perfect's runs (<scene>_pp) of the scenes its moved-back picture or its pacing changes. The mode can't matter
// for no_vectors (nothing is moved, the game at its own rate), maker_hangs (the warp is never made), end_deadline (our
// queue held: nothing reaches the picture), runtime_calls_marked (the same calls either way) and fault_in_the_mod (the
// fault comes in the mod's call before the mode is used; after it the game at its own rate).
//
// The mod's own textures are copied (not the core's rings), so no lease is made here: the lease count is
// tests/framegen_paced_d3d12_warp_test.cpp's and the core's (engine/multiview).
#include "framegen_paced_d3d12_fake.h"

#include <dxgi1_4.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "games/adapter.h"
#include "games/game.h"
#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/frame_trace.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/framegen_paced_d3d12/picture.h"
#include "layer/framegen_paced_d3d12/warp.h"
#include "layer/layer.h"
#include "layer/state.h"
#include "log.h"
#include "test_util.h"

#pragma comment(lib, "winmm.lib")

namespace simqvfr::mv12::impl {
bool presenter_call_now();  // engine/multiview/live_mirror.h: inside the paced presenter's call into the runtime
}

namespace {

using namespace simqvfr::layer;
namespace fg = simqvfr::layer::framegen_paced_d3d12;
namespace games = simqvfr::games;

constexpr UINT kEyeW = 512, kH = 16;  // each eye; both side by side in one swapchain
constexpr int kStep = 8, kX0 = 16, kBarW = 6;
constexpr int kWrap = 60;  // the bar starts at the left again every so many frames (inside the row read back)
constexpr int64_t kPeriod = 20'000'000;  // 50 Hz: WARP draws on the CPU
constexpr float kEyeX = 0.032f;          // the eyes' places, metres either side

// Picture Perfect's runs of a scene (framegen_mode=interpolate): every run of play() with generated pictures moved back
// first, the gates named <scene>_pp.
bool picturePerfect = false;
std::string rung_of(const char* rung) {
    return std::string(rung) + (picturePerfect ? "_pp" : "");
}
void gate(const char* rung, bool ok, const std::string& values) {
    const std::string r = rung_of(rung);
    std::printf("framegen_paced_d3d12_hookup gate %s: %s -> %s\n", r.c_str(), values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, r.c_str());
}
void control(const char* rung, bool failed, const std::string& values) {
    const std::string r = rung_of(rung);
    std::printf("framegen_paced_d3d12_hookup gate %s control: %s -> %s\n", r.c_str(), values.c_str(),
                failed ? "FAIL as it must" : "PASSED (CHECK: the check can't fail)");
    check(failed, (r + " control").c_str());
}
// A scene's run in Picture Perfect.
template <void (*Scene)()>
void pp() {
    picturePerfect = true;
    Scene();
    picturePerfect = false;
}
std::string n(int64_t v) {
    return std::to_string(v);
}
int64_t steady_ns() {
    return std::chrono::steady_clock::now().time_since_epoch().count();
}

ComPtr<ID3D12Device> device;
ComPtr<ID3D12CommandQueue> gameQueue;
CountingQueue* counting = nullptr;
Dispatch runtime;

size_t logStart = 0;
std::string log_since(size_t from) {
    const std::string log = read_text(simqvfr::log_file());
    return from < log.size() ? log.substr(from) : std::string();
}
int count_of(const std::string& text, const std::string& what) {
    int c = 0;
    for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; at += what.size()) ++c;
    return c;
}
// The numbers after each `what` in the text, summed ("(back 3)" lines).
int64_t sum_after(const std::string& text, const std::string& what) {
    int64_t sum = 0;
    for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; at += what.size())
        sum += std::strtoll(text.c_str() + at + what.size(), nullptr, 10);
    return sum;
}

int debug_errors() {
    ComPtr<ID3D12InfoQueue> q;
    if (FAILED(device.As(&q))) return 0;
    int errors = 0;
    const UINT64 count = q->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T size = 0;
        q->GetMessage(i, nullptr, &size);
        std::vector<char> b(size);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(b.data());
        if (SUCCEEDED(q->GetMessage(i, m, &size)) &&
            (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)) {
            if (errors < 12) std::printf("  debug layer: %s\n", m->pDescription);
            ++errors;
        }
    }
    q->ClearStoredMessages();
    return errors;
}

XrResult XRAPI_CALL fake_begin_session(XrSession, const XrSessionBeginInfo*) {
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_end_session(XrSession) {
    fakeXr->frames.end_session();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_destroy_session(XrSession) {
    fakeXr->destroy_session();
    return XR_SUCCESS;
}
std::atomic<int> instancesDestroyed{0};  // the runtime's instance (its sessions and their images) gone
XrResult XRAPI_CALL fake_destroy_instance(XrInstance) {
    ++instancesDestroyed;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_proc(XrInstance, const char* name, PFN_xrVoidFunction* f) {
    *f = !std::strcmp(name, "xrWaitSwapchainImage") ? reinterpret_cast<PFN_xrVoidFunction>(&fake_wait_image)
         : !std::strcmp(name, "xrDestroyInstance")  ? reinterpret_cast<PFN_xrVoidFunction>(&fake_destroy_instance)
                                                    : nullptr;
    return *f ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}
// The game's xrDestroyInstance, through the layer (its table hands the engine's).
int destroy_instance() {
    PFN_xrVoidFunction f = nullptr;
    if (XR_FAILED(runtime.GetInstanceProcAddr(XR_NULL_HANDLE, "xrDestroyInstance", &f)) || !f) return -1;
    const int before = instancesDestroyed;
    reinterpret_cast<PFN_xrDestroyInstance>(f)(XR_NULL_HANDLE);
    return instancesDestroyed - before;
}
Dispatch fake_dispatch() {
    Dispatch d;
    d.GetInstanceProcAddr = fake_proc;
    d.EnumerateViewConfigurationViews = fake_view_configuration_views;
    d.CreateSession = fake_create_session;
    d.DestroySession = fake_destroy_session;
    d.BeginSession = fake_begin_session;
    d.EndSession = fake_end_session;
    d.WaitFrame = fake_wait;
    d.BeginFrame = fake_begin;
    d.EndFrame = fake_end;
    d.CreateSwapchain = fake_create_swapchain;
    d.DestroySwapchain = fake_destroy_swapchain;
    d.EnumerateSwapchainImages = fake_images;
    d.AcquireSwapchainImage = fake_acquire;
    d.WaitSwapchainImage = fake_wait_image;
    d.ReleaseSwapchainImage = fake_release;
    d.DestroySpace = fake_destroy_space;
    return d;
}

bool wait_queue(ID3D12CommandQueue* q) {
    ComPtr<ID3D12Fence> f;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) return false;
    q->Signal(f.Get(), 1);
    return wait_value(f.Get(), 1, 5000, ": a queue drained");
}

// A texture of `w` x kH filled with one 32-bit texel value, resting in shader reads.
ComPtr<ID3D12Resource> filled(UINT w, DXGI_FORMAT format, uint32_t texel) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = kH;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> t;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&t))))
        return nullptr;
    const UINT pitch = (w * 4 + 255) / 256 * 256;
    D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (UINT64)pitch * kH;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&buffer))))
        return nullptr;
    uint8_t* p = nullptr;
    buffer->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < w; ++x) std::memcpy(p + (size_t)y * pitch + 4 * x, &texel, 4);
    buffer->Unmap(0, nullptr);
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    D3D12_TEXTURE_COPY_LOCATION dst{t.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint.Footprint = {format, w, kH, 1, pitch};
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {t.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                    fg::warp12::kShaderRead};
    l->ResourceBarrier(1, &b);
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    gameQueue->ExecuteCommandLists(1, lists);
    if (!wait_queue(gameQueue.Get())) return nullptr;
    return t;
}

// The made-up mod: its own vectors (8 texels towards the frame before, everywhere) and depth (2 m) for both eyes.
class Mod final : public games::GameAdapter {
  public:
    const games::GameInfo* info() const override {
        static const games::GameInfo none{};
        return &none;
    }
    bool qvfr_start(const games::QvfrStart&) override { return true; }
    void qvfr_set_gaze(const float (&)[2][2], const bool (&)[2], bool) override {}
    bool qvfr_take_frame(simqvfr::Views4Frame&) override { return false; }
    bool qvfr_latest_frame(simqvfr::Views4Frame&) override { return false; }
    void qvfr_set_live_layout(const simqvfr::Views4Layout&) override {}
    void qvfr_set_live(double, double, double, bool) override {}
    bool qvfr_dlss_held() override { return false; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
        render[0] = render[1] = output[0] = output[1] = 0;
    }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_frame_end() override {}

    bool framegen_view(int view, games::FramegenView& out) override {
        if (crashOnce.exchange(false)) {  // a mod's fault in its view call
            volatile int* nowhere = nullptr;
            *nowhere = 1;
        }
        if (view > 1 || !vectors || !motion[view]) return false;
        out.motion12 = motion[view].Get();
        out.depth12 = depth[view].Get();
        out.width = out.viewWidth = w;
        out.height = out.viewHeight = kH;
        out.depthTerms[0] = 0;
        out.depthTerms[1] = 1;
        out.fresh = true;
        out.motionState = out.depthState = (int)fg::warp12::kShaderRead;
        return true;
    }
    bool make(UINT width) {
        w = width;
        const uint32_t half = 0xC800;  // -8.0 as a half float
        for (int e = 0; e < 2; ++e) {
            motion[e] = filled(width, DXGI_FORMAT_R16G16_FLOAT, half);  // (x -8, y 0)
            depth[e] = filled(width, DXGI_FORMAT_R32_FLOAT, 0x3F000000);  // 0.5: 2 m
            if (!motion[e] || !depth[e]) return false;
        }
        return true;
    }
    std::atomic<bool> vectors{true}, crashOnce{false};
    ComPtr<ID3D12Resource> motion[2], depth[2];
    UINT w = 0;
};
Mod* mod = nullptr;

// What one run is made of, and what it saw.
struct Run {
    int frames = 60;
    bool warps = true, interpolate = false;
    bool vectors = true;
    int offAt = 0, onAt = 0;  // the picture turned off and on again live at these frames
    int resizeAt = 0;         // the eyes' swapchain made again at 640 texels an eye
    bool resizeKeepsRecord = false;
    int shortAt = 0;  // memory short from this frame (a new swapchain finds no room)
    int crashAt = 0;  // the mod's view call faults at this frame
    bool slowEnd = false;  // the game's queue held up 300 ms before the last frame's copies
    int stallAt = 0;       // the presenter held 1 s inside a refresh at this frame (as the warp's compile once did)
    int extraChains = 0;   // more swapchains, each a quad layer of every frame
    int liveAt = 0;        // the eyes from 512 to 448 texels inside the same swapchain (live eyes), the mod's vectors too
    bool countMarks = false;  // the runtime counts the presenter's calls with and without its mark
    int stuckAt = 0;       // our queue held for 60 s from this frame (a GPU that hangs, not removed)
    int restartAt = 0, restartAt2 = 0;  // the session ended and begun again (the headset off and on), 5.5 s apart
    int vectorsOffAt = 0, vectorsOnAt = 0;  // the mod hands no vectors from the one to the other
    int switchEvery = 0;  // framegen_mode switched between extrapolate and interpolate every so many frames, live
    int holdAt = 0, holdMs = 0;  // the presenter keeps its frame (takes no new one) for so long from this frame
    int osdFrom = 0, osdTo = 0;  // the overlay's numbers read at these frames (from the first to the second)
    bool automatic = false;
    double gpuMs = fg::kGpuFromLoad;      // the game's GPU time for Automatic
    std::function<bool(int, int&)> each;  // before each frame: false ends the run; sets the game's CPU work (ms)
    int holdQueueAt = 0,
        holdQueueMs = 0;         // our queue held so long from this frame (a GPU busy past every wait's limit)
    bool harnessResets = false;  // plant a premature reset attempt after a timed-out wait
    bool noReadBack = false;     // the fake runtime reads nothing back (the presenter never held by it)
    bool splitWait = false;      // xrWaitFrame on a thread of its own (as AC EVO's game thread), the rest on this one
    int switchWaitAt = 0;        // ... from this wait on another waiting thread (the game's waiting thread changes)
    bool waitAfterEnd = false;   // ... the next wait only once the rendering thread ended its frame (AC EVO's pattern)
    int waitCpuMs = 0;           // ... the waiting thread's own CPU work after each wait
    // A game whose CPU waits for its GPU (AC EVO, suspected): each frame's GPU work `gpuMs` long on its queue (a queue
    // Wait on a fence a thread of the test's signals that long after the queue reached it); after its xrWaitFrame the
    // waiting thread first waits on the CPU for the frame before's GPU work, then works `simMs` before the frame begins.
    int chainGpuMs = 0, chainSimMs = 0;
    int chainLag = 1;  // ... the GPU frame waited for: 1 the frame before, 2 the one before that (two in flight)
    int64_t periodNs = 0;  // the headset's refresh for this run (0: the harness's 50 Hz)
    bool rawBinding = false;       // the binding's queue the game's own, not the counting wrapper (another vtable)
    bool refuseOurQueue = false;   // the fake runtime takes no session on another queue than the game's: refused
    bool otherQueueFirst = false;  // after each wait the game submits on a second queue of its own first
    bool computeWrappedFirst = false;  // ... through a wrapper of a compute queue (the counting one's vtable) first
    int framegenOffAt = 0;
    bool passThrough =
        false;  // the session the game's own (the engine refuses it): its frames go to the runtime  // frame generation switched off live at this frame (framegen=0, the engine still in place)
    fg::Faults faults;
};
struct Seen {
    std::vector<FakeXr12::Shown> shown;
    int errors = 0, debug = 0, chainErrors = 0, frames = 0;
    int64_t offNs = 0, onNs = 0, resizeNs = 0, shortNs = 0, crashNs = 0, stallNs = 0, stuckNs = 0, liveNs = 0,
            restartNs = 0;
    int markedCalls = 0, unmarkedCalls = 0;
    uint64_t warpBytesOff = 0;  // the warp's textures shortly before the picture is on again
    int64_t frameMaxAfterCrashNs = 0;
    bool broken = false, lockHeld = false;
    uint64_t stalls = 0;
    int64_t endMs = 0;
    std::string log;
    int64_t vectorsOffNs = 0, vectorsOnNs = 0, holdNs = 0;
    std::vector<int64_t> switchNs;                            // the live mode switches
    int twoXWhileOff = 0, oneXWhileOff = 0, twoXAfterOn = 0;  // frames_per_game_frame sampled
    double osdReal = 0, osdTotal = 0;
    bool osdRead = false;
    fg::Block blockAtEnd = fg::Block::Off;
    int64_t holdQueueNs = 0;
    int readTimeouts = 0;           // the fake runtime's read-backs given up (their wait ran out)
    uint64_t destroyedCopying = 0;  // runtime swapchains destroyed while our copy into them was pending
    uint64_t putOff = 0;            // ... their destroy put off for it
};
int scenesRan = 0;
std::chrono::steady_clock::time_point controlStart;

// The planted defect tries to reuse a busy allocator. Intercept the attempt at the normal boundary
// while the queue release is locked out. Even a broken guard can call only the spy in this control.
[[noreturn]] void reset_control(FakeXr12& xr) {
    ComPtr<ID3D12InfoQueue> q;
    const uint64_t read = xr.lastRead, done = xr.fence->GetCompletedValue();
    const uint64_t stallDone = xr.stall->GetCompletedValue();
    const unsigned prior = xr.readGuard.succeeded;
    const bool pending = xr.controlArmed && xr.readTimeouts == 1 && read && done < read && stallDone == 0;
    const auto& order = xr.controlOrder;
    const bool ordered = order.matches(xr.readSubmissions, read, done);
    const bool ready = pending && ordered && prior > 1 && xr.readGuard.blocked == 0 && xr.listResets == prior &&
                       xr.readSubmissions == prior && xr.submittedAllocator == xr.alloc.Get() && !xr.chainErrors &&
                       !xr.frames.violation_count() && SUCCEEDED(xr.dev.As(&q)) &&
                       SUCCEEDED(xr.dev->GetDeviceRemovedReason()) && debug_errors() == 0;
    unsigned calls = 0;
    const auto spy = [&](ID3D12CommandAllocator*) {
        ++calls;
        return E_FAIL;
    };
    const auto attempt = ready ? xr.reset_read(spy) : ReadReset::Failed;
    const bool caught = ready && xr.readGuard.intercepted(attempt, calls) && xr.readGuard.done == done &&
                        xr.readGuard.target == read && xr.lastRead == read &&
                        xr.stall->GetCompletedValue() == stallDone && xr.fence->GetCompletedValue() == done &&
                        xr.readGuard.succeeded == prior && xr.listResets == prior && xr.readSubmissions == prior &&
                        SUCCEEDED(xr.dev->GetDeviceRemovedReason()) && debug_errors() == 0;
    std::printf(
        "  held_queue_control: hold_ms=%d timeout_ms=5000 armed=%d wait_hr=0x%08lX stall=%llu/%llu "
        "read=%llu/%llu timeouts=%d ready=%d prior=%u blocked=%u reset_calls=%u lists=%u submits=%u\n",
        xr.controlMs, xr.controlArmed, (unsigned long)xr.controlWait, (unsigned long long)stallDone,
        (unsigned long long)xr.controlTarget, (unsigned long long)done, (unsigned long long)read, xr.readTimeouts,
        ready, prior, xr.readGuard.blocked, calls, xr.listResets, xr.readSubmissions);
    std::printf("  held_queue_control order: before=%u previous=%llu boundary=%llu first=%u binding=%llu "
                "target=%llu ordered=%d\n",
                order.before, (unsigned long long)order.previous, (unsigned long long)order.boundary, order.first,
                (unsigned long long)order.binding, (unsigned long long)order.target, ordered);
    control("held_queue", caught, "premature allocator reuse intercepted after the real texel timeout");
    char part[32] = {};
    GetEnvironmentVariableA("SQVFR_HOOKUP_PART", part, sizeof(part));
    std::printf("framegen_paced_d3d12_hookup scene held_queue_control: %.1f s\n",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - controlStart).count());
    std::printf("framegen_paced_d3d12_hookup: %d scenes ran (part %s)\n", scenesRan, part[0] ? part : "all");
    check(scenesRan > 0, "framegen_paced_d3d12_hookup: at least one scene ran");
    const int result = test_result();
    std::fflush(stdout);
    ExitProcess(result);
}

// A game that waits for its frames on a thread of its own (AC EVO's game thread) and begins, draws and ends them on
// another: the wait for frame N+1 once frame N is begun. `switchAt`: from that wait on another waiting thread.
// After each of SplitWait's waits (a test's): a submission on a queue other than the game's, say.
std::function<void()> afterWait;

class SplitWait {
  public:
    // `afterEnd`: the next wait once frame N ended (AC EVO's game thread waits in its own code for its rendering
    // thread), else once it began. `cpuMs`: the waiting thread hands its frame on, then works so long on the CPU (a
    // game thread a frame ahead of its renderer), and waits again once the rendering thread took that frame, so its
    // work and our hold on the rendering thread overlap.
    void start(XrSession session, int switchAt, bool afterEnd = false, int cpuMs = 0, int simMs = 0,
               ID3D12Fence* gpuDone = nullptr, int lag = 1) {
        lag_ = lag;
        session_ = session;
        afterEnd_ = afterEnd;
        cpuMs_ = cpuMs;
        simMs_ = simMs;
        gpuDone_ = gpuDone;
        threads_.emplace_back([this, switchAt] { run(switchAt ? switchAt : INT32_MAX); });
    }
    void ended() {
        std::lock_guard lock(m_);
        ++ended_;
        cv_.notify_all();
    }
    bool take(XrFrameState& st) {
        std::unique_lock lock(m_);
        cv_.wait(lock, [&] { return quit_ || !ready_.empty(); });
        if (ready_.empty()) return false;
        st = ready_.front();
        ready_.pop_front();
        ++taken_;
        cv_.notify_all();
        return true;
    }
    void begun() {
        std::lock_guard lock(m_);
        ++begun_;
        cv_.notify_all();
    }
    void stop() {
        {
            std::lock_guard lock(m_);
            quit_ = true;
            cv_.notify_all();
        }
        for (;;) {  // (a waiting thread may have added its successor: each taken under the lock, then joined)
            std::thread t;
            {
                std::lock_guard lock(m_);
                if (threads_.empty()) return;
                t = std::move(threads_.front());
                threads_.pop_front();
            }
            t.join();
        }
    }

  private:
    void run(int stopAt) {
        for (;;) {
            {
                std::unique_lock lock(m_);
                cv_.wait(lock, [&] { return quit_ || asked_ <= (cpuMs_ ? taken_ : afterEnd_ ? ended_ : begun_); });
                if (quit_) return;
                if (asked_ == stopAt) {  // the next waits on a new thread
                    threads_.emplace_back([this] { run(INT32_MAX); });
                    return;
                }
                ++asked_;
            }
            XrFrameState st{XR_TYPE_FRAME_STATE};
            const XrResult r = runtime.WaitFrame(session_, nullptr, &st);
            if (afterWait) afterWait();
            if (gpuDone_) {  // the frame before's GPU work first (frame `asked_ - 1`: its done value), on the CPU
                const uint64_t before = (uint64_t)std::max(0, asked_ - lag_);
                if (gpuDone_->GetCompletedValue() < before) {
                    const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (SUCCEEDED(gpuDone_->SetEventOnCompletion(before, e))) WaitForSingleObject(e, 2000);
                    CloseHandle(e);
                }
            }
            if (simMs_) {  // then its own work on the CPU, before the frame may begin
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(simMs_);
                while (std::chrono::steady_clock::now() < until) {
                }
            }
            {
                std::lock_guard lock(m_);
                if (XR_FAILED(r)) {
                    quit_ = true;
                } else {
                    ready_.push_back(st);
                }
                cv_.notify_all();
            }
            if (cpuMs_) {  // (its own work: on the CPU, not a sleep)
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(cpuMs_);
                while (std::chrono::steady_clock::now() < until) {
                }
            }
        }
    }
    XrSession session_ = XR_NULL_HANDLE;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<XrFrameState> ready_;
    std::deque<std::thread> threads_;  // (under m_)
    int asked_ = 0, begun_ = 0, ended_ = 0, taken_ = 0, cpuMs_ = 0, simMs_ = 0;
    ID3D12Fence* gpuDone_ = nullptr;
    int lag_ = 1;
    bool quit_ = false, afterEnd_ = false;
};

// A GPU frame of a set length on the game's queue: the queue Signals `reached`, then Waits on `released`, which a thread
// of the test Signals `ms` after the queue reached it; `done` Signalled after (the game's frame done on its GPU).
class GpuFrames {
  public:
    explicit GpuFrames(int ms) : ms_(ms) {
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&reached_));
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&released_));
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done));
        thread_ = std::thread([this] { run(); });
    }
    ~GpuFrames() {
        quit_ = true;
        released_->Signal(UINT64_MAX);  // (a queue still waiting goes on)
        thread_.join();
    }
    void submit(ID3D12CommandQueue* q) {
        const uint64_t n = ++sent_;
        q->Signal(reached_.Get(), n);
        q->Wait(released_.Get(), n);
        q->Signal(done.Get(), n);
    }
    ComPtr<ID3D12Fence> done;

  private:
    void run() {
        const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (uint64_t n = 1; !quit_; ++n) {
            while (!quit_ && reached_->GetCompletedValue() < n) {
                reached_->SetEventOnCompletion(n, e);
                WaitForSingleObject(e, 50);
            }
            if (quit_) break;
            hold_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(ms_));
            released_->Signal(n);
        }
        CloseHandle(e);
    }
    int ms_;
    ComPtr<ID3D12Fence> reached_, released_;
    std::atomic<uint64_t> sent_{0};
    std::atomic<bool> quit_{false};
    std::thread thread_;
};

class Game {
  public:
    explicit Game(const Run& r) : run_(r) {}
    GpuFrames* gpu = nullptr;
    SplitWait* split = nullptr;
    XrSession session() const { return session_; }

    bool start() {
        XrGraphicsBindingD3D12KHR b{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
        b.device = device.Get();
        b.queue = run_.rawBinding ? gameQueue.Get() : counting;
        XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
        ci.next = &b;
        ci.systemId = 1;
        if (XR_FAILED(runtime.CreateSession(XR_NULL_HANDLE, &ci, &session_)) ||
            (!fg::owns(session_) && !run_.passThrough))
            return false;
        const XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        if (XR_FAILED(runtime.BeginSession(session_, &bi))) return false;
        for (int i = 0; i < 3; ++i) {
            device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs_[i]));
            allocs_[i]->SetName((L"the test game's allocator " + std::to_wstring(i)).c_str());
        }
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs_[0].Get(), nullptr, IID_PPV_ARGS(&list_));
        list_->SetName(L"the test game's list");
        list_->Close();
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slow_));
        for (int i = 0; i < run_.extraChains; ++i) {
            XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
            sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sc.sampleCount = sc.faceCount = sc.mipCount = sc.arraySize = 1;
            sc.width = sc.height = 16;
            XrSwapchain h = XR_NULL_HANDLE;
            if (XR_FAILED(runtime.CreateSwapchain(session_, &sc, &h))) return false;
            extras_.push_back(h);
        }
        return make_chain(kEyeW);
    }

    // One frame: wait, begin, draw the bar, release, the composition's record, end.
    bool frame(int k, Seen& seen, int workMs = 0) {
        XrFrameState st{XR_TYPE_FRAME_STATE};
        if (split ? !split->take(st) : XR_FAILED(runtime.WaitFrame(session_, nullptr, &st))) return false;
        if (XR_FAILED(runtime.BeginFrame(session_, nullptr))) return false;
        if (split) split->begun();
        if (workMs) hold_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(workMs));  // its CPU
        if (XR_FAILED(runtime.AcquireSwapchainImage(chain_, nullptr, &index_))) return false;
        const XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
        if (runtime.WaitSwapchainImage(chain_, &wi) != XR_SUCCESS) return false;
        if (!draw(kX0 + kStep * (k % kWrap))) return false;
        runtime.ReleaseSwapchainImage(chain_, nullptr);
        for (XrSwapchain h : extras_) {  // (not drawn: their content only needs to change)
            uint32_t i = 0;
            if (XR_FAILED(runtime.AcquireSwapchainImage(h, nullptr, &i)) ||
                runtime.WaitSwapchainImage(h, &wi) != XR_SUCCESS)
                return false;
            runtime.ReleaseSwapchainImage(h, nullptr);
        }
        if (run_.slowEnd && k == run_.frames - 1) {  // the game's own long pass ahead of the copies at xrEndFrame
            gameQueue->Wait(slow_.Get(), 1);
            ComPtr<ID3D12Fence> f = slow_;
            std::thread([f] {
                Sleep(300);
                f->Signal(1);
            }).detach();
        }
        {  // as views4_submit records the composed output it submits (frame.cpp raised endFrames first)
            std::lock_guard lock(quad.mutex);
            ++endFrames;
            quad.outChain = recordChain_;
            if (quad.fgEyes.empty()) quad.fgEyes.resize(1);
            Quad::FgEyes& r = quad.fgEyes[0];
            for (int e = 0; e < 2; ++e) {
                const float tan[4] = {-1, 1, 1, -1};
                std::memcpy(r.outerTan[e], tan, sizeof(tan));
                const float turn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
                std::memcpy(r.rotation[e], turn, sizeof(turn));
            }
            r.focus = false;
            quad.fgSubmitted = 0;
            quad.fgSubmittedFrame = endFrames;
        }
        XrCompositionLayerProjectionView views[2];
        for (int e = 0; e < 2; ++e) {
            views[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            views[e].pose.orientation.w = 1;
            views[e].pose.position.x = e ? kEyeX : -kEyeX;
            views[e].fov = {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
            views[e].subImage.swapchain = chain_;
            views[e].subImage.imageRect = {{(int32_t)(e * eyeW_), 0}, {(int32_t)eyeW_, (int32_t)kH}};
        }
        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        layer.space = (XrSpace)(uintptr_t)0x61;
        layer.viewCount = 2;
        layer.views = views;
        std::vector<XrCompositionLayerQuad> quads(extras_.size(), {XR_TYPE_COMPOSITION_LAYER_QUAD});
        std::vector<const XrCompositionLayerBaseHeader*> layers = {
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer)};
        for (size_t i = 0; i < extras_.size(); ++i) {
            quads[i].space = layer.space;
            quads[i].subImage.swapchain = extras_[i];
            quads[i].subImage.imageRect = {{0, 0}, {16, 16}};
            quads[i].size = {0.1f, 0.1f};
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[i]));
        }
        if (gpu) gpu->submit(gameQueue.Get());  // (its GPU frame, after its draw)
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = st.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        ei.layerCount = (uint32_t)layers.size();
        ei.layers = layers.data();
        const XrResult r = runtime.EndFrame(session_, &ei);
        if (split) split->ended();
        if (XR_FAILED(r)) ++seen.errors;
        ++seen.frames;
        return true;
    }

    // The eyes' swapchain made again at `w` an eye; the record follows it unless told not to.
    bool remake(UINT w, bool keepRecord) {
        wait_value(fence_.Get(), value_, 5000, ": the test game's queue before a remake");
        runtime.DestroySwapchain(chain_);
        const XrSwapchain old = recordChain_;
        if (!make_chain(w)) return false;
        if (keepRecord) recordChain_ = old;
        return true;
    }
    // Live eyes: the eyes `w` texels wide inside the same swapchain from now on, the mod's vectors of that size.
    bool live_eyes(UINT w) {
        wait_value(fence_.Get(), value_, 5000, ": the test game's queue before live eyes");
        eyeW_ = w;
        return mod->make(w);
    }
    // The session ended and begun again after `ms` (the headset off and on: STOPPING, READY).
    void restart(int ms) {
        runtime.EndSession(session_);
        Sleep((DWORD)ms);
        const XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        runtime.BeginSession(session_, &bi);
    }
    // A small swapchain made (an overlay): where memory is short it gets one stand-in and frame generation goes off.
    void small_chain() {
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc.sampleCount = sc.faceCount = sc.mipCount = sc.arraySize = 1;
        sc.width = sc.height = 64;
        runtime.CreateSwapchain(session_, &sc, &extra_);
    }

    void end(Seen& seen) {
        const auto from = std::chrono::steady_clock::now();
        // Only the planted defect has a fresh budget per wait. Release it once it has had a chance to
        // exceed the 10 s negative gate. A fast return still fails that gate: join *after* recording it.
        std::thread release;
        HRESULT released = S_OK;
        if (run_.stuckAt && run_.faults.oldEndWaits) {
            release = std::thread([from, f = fakeXr->stall, v = fakeXr->stallValue, &released] {
                std::this_thread::sleep_until(from + std::chrono::milliseconds(12500));
                released = f->Signal(v);
            });
        }
        runtime.EndSession(session_);
        wait_value(fence_.Get(), value_, 5000, ": the test game's queue at its session's end");
        runtime.DestroySwapchain(chain_);
        if (extra_) runtime.DestroySwapchain(extra_);
        for (XrSwapchain h : extras_) runtime.DestroySwapchain(h);
        runtime.DestroySession(session_);
        seen.endMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
        if (release.joinable()) {
            release.join();
            check(SUCCEEDED(released), "end_deadline control: queue released at 12.5 s");
        }
    }

  private:
    bool make_chain(UINT w) {
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc.sampleCount = sc.faceCount = sc.mipCount = sc.arraySize = 1;
        sc.width = 2 * w;
        sc.height = kH;
        if (XR_FAILED(runtime.CreateSwapchain(session_, &sc, &chain_))) return false;
        recordChain_ = chain_;
        eyeW_ = w;
        uint32_t count = 0;
        runtime.EnumerateSwapchainImages(chain_, 0, &count, nullptr);
        std::vector<XrSwapchainImageD3D12KHR> im(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        runtime.EnumerateSwapchainImages(chain_, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data()));
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs_));
        targets_.clear();
        const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (uint32_t i = 0; i < count; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE t = rtvs_->GetCPUDescriptorHandleForHeapStart();
            t.ptr += (SIZE_T)i * step;
            device->CreateRenderTargetView(im[i].texture, nullptr, t);
            targets_.push_back(t);
        }
        return mod->make(w);
    }
    // The ground, then the bar at `x` in each eye, on the game's own queue.
    // False: the allocator's last list still runs past the wait's limit (said): never reset under it.
    bool draw(int x) {
        const int slot = (int)(value_ % 3);
        if (!wait_value(fence_.Get(), allocValue_[slot], 5000, ": the test game's allocator")) return false;
        allocs_[slot]->Reset();
        list_->Reset(allocs_[slot].Get(), nullptr);
        const float ground[4] = {40 / 255.0f, 0.2f, 0.2f, 1}, bar[4] = {1, 1, 1, 1};
        list_->ClearRenderTargetView(targets_[index_], ground, 0, nullptr);
        const D3D12_RECT rects[2] = {{x, 0, x + kBarW, (LONG)kH}, {(LONG)eyeW_ + x, 0, (LONG)eyeW_ + x + kBarW, (LONG)kH}};
        list_->ClearRenderTargetView(targets_[index_], bar, 2, rects);
        list_->Close();
        ID3D12CommandList* lists[] = {list_.Get()};
        gameQueue->ExecuteCommandLists(1, lists);
        gameQueue->Signal(fence_.Get(), ++value_);
        allocValue_[slot] = value_;
        return true;
    }

    Run run_;
    XrSession session_ = XR_NULL_HANDLE;
    XrSwapchain chain_ = XR_NULL_HANDLE, recordChain_ = XR_NULL_HANDLE, extra_ = XR_NULL_HANDLE;
    std::vector<XrSwapchain> extras_;
    UINT eyeW_ = kEyeW;
    uint32_t index_ = 0;
    ComPtr<ID3D12DescriptorHeap> rtvs_;
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> targets_;
    ComPtr<ID3D12CommandAllocator> allocs_[3];
    uint64_t allocValue_[3] = {};
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> fence_, slow_;
    uint64_t value_ = 0;
};

Seen play(const Run& r) {
    fakeXr = new FakeXr12(kPeriod, Blocks::InWait);  // left behind with a session the control leaves stuck
    if (r.periodNs) fakeXr->frames.set_period(r.periodNs);
    if (r.refuseOurQueue) fakeXr->onlyQueue = gameQueue.Get();
    fakeXr->readRowW = r.stuckAt || r.noReadBack ? 0 : kEyeW;  // (a read-back waits for our queue: stuck then)
    fakeXr->readBack = !r.stuckAt && !r.noReadBack;
    fakeXr->readRowY = kH / 2;
    if (r.harnessResets) fakeXr->timeoutControl = reset_control;
    const uint64_t copyingBefore = fg::destroyed_while_copying_for_tests(),
                   putOffBefore = fg::destroys_put_off_for_tests();
    fg::set_faults(r.faults);
    fg::set_memory_for_tests(0, 0);
    if (r.countMarks) fakeXr->markedNow = &simqvfr::mv12::impl::presenter_call_now;
    fg::PictureSettings ps;
    ps.warps = r.warps;
    ps.interpolate = r.warps && (r.interpolate || picturePerfect);
    fg::set_picture_settings(ps);
    fg::Settings on;
    on.on = true;
    on.trace = true;  // the picture trace for the odd ones out
    on.automatic = r.automatic;
    fg::set_settings(on);
    fg::set_game_gpu_for_tests(r.gpuMs);
    mod->vectors = r.vectors;
    debug_errors();
    Seen seen;
    const size_t from = read_text(simqvfr::log_file()).size();
    Game player(r);
    if (!player.start()) {
        ++seen.errors;
        const std::string log = log_since(from);  // the engine's reasons
        for (size_t at = 0, end; (end = log.find('\n', at)) != std::string::npos; at = end + 1)
            if (log.find("framegen", at) < end) std::printf("  log: %s\n", log.substr(at, end - at).c_str());
        return seen;
    }
    std::unique_ptr<GpuFrames> gpuFrames;
    if (r.chainGpuMs) gpuFrames = std::make_unique<GpuFrames>(r.chainGpuMs);
    player.gpu = gpuFrames.get();
    ComPtr<ID3D12CommandQueue> second;  // (otherQueueFirst: its empty list after each wait)
    ComPtr<ID3D12CommandAllocator> secondAlloc;
    ComPtr<ID3D12GraphicsCommandList> secondList;
    if (r.otherQueueFirst) {
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        device->CreateCommandQueue(&qd, IID_PPV_ARGS(&second));
        device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&secondAlloc));
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, secondAlloc.Get(), nullptr,
                                  IID_PPV_ARGS(&secondList));
        secondList->Close();
        afterWait = [&] {
            ID3D12CommandList* lists[] = {secondList.Get()};
            second->ExecuteCommandLists(1, lists);
        };
    }
    ComPtr<ID3D12CommandQueue> compute;  // (computeWrappedFirst: an empty compute list through its wrapper)
    ComPtr<ID3D12CommandAllocator> computeAlloc;
    ComPtr<ID3D12GraphicsCommandList> computeList;
    std::unique_ptr<CountingQueue> computeWrapper;
    if (r.computeWrappedFirst) {
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_COMPUTE};
        device->CreateCommandQueue(&qd, IID_PPV_ARGS(&compute));
        device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&computeAlloc));
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, computeAlloc.Get(), nullptr,
                                  IID_PPV_ARGS(&computeList));
        computeList->Close();
        computeWrapper = std::make_unique<CountingQueue>(compute.Get());
        afterWait = [&] {
            ID3D12CommandList* lists[] = {computeList.Get()};
            computeWrapper->ExecuteCommandLists(1, lists);
        };
    }
    SplitWait waiter;
    if (r.splitWait) {
        waiter.start(player.session(), r.switchWaitAt, r.waitAfterEnd, r.waitCpuMs, r.chainSimMs,
                     gpuFrames ? gpuFrames->done.Get() : nullptr, r.chainLag);
        player.split = &waiter;
    }
    for (int k = 0; k < r.frames; ++k) {
        int workMs = 0;
        if (r.each && !r.each(k, workMs)) break;
        if (r.framegenOffAt && k == r.framegenOffAt) {
            fg::Settings off = on;
            off.on = false;
            fg::set_settings(off);
        }
        if (r.vectorsOffAt && k == r.vectorsOffAt) {
            mod->vectors = false;
            seen.vectorsOffNs = steady_ns();
        }
        if (r.vectorsOnAt && k == r.vectorsOnAt) {
            mod->vectors = true;
            seen.vectorsOnNs = steady_ns();
        }
        if (r.vectorsOffAt) {  // 2x or the game's own rate, sampled
            const bool two = fg::frames_per_game_frame() == 2;
            if (k > r.vectorsOffAt + 35 && k < r.vectorsOnAt) (two ? seen.twoXWhileOff : seen.oneXWhileOff) += 1;
            if (k > r.vectorsOnAt + 10) seen.twoXAfterOn += two;
        }
        if (r.switchEvery && k && k % r.switchEvery == 0) {
            fg::PictureSettings sw = fg::picture_settings();
            sw.interpolate = !sw.interpolate;
            fg::set_picture_settings(sw);
            seen.switchNs.push_back(steady_ns());
        }
        if (r.holdAt && k == r.holdAt) {
            fg::hold_pictures_for_tests(true);
            seen.holdNs = steady_ns();
            std::thread([ms = r.holdMs] {
                Sleep((DWORD)ms);
                fg::hold_pictures_for_tests(false);
            }).detach();
        }
        if ((r.osdFrom && k == r.osdFrom) || (r.osdTo && k == r.osdTo)) {
            double real = 0, total = 0, refreshMs = 0;
            const bool read = fg::osd(real, total, refreshMs);
            if (k == r.osdTo) {
                seen.osdRead = read;
                seen.osdReal = real;
                seen.osdTotal = total;
            }
        }
        if (r.offAt && k == r.offAt) {
            fg::PictureSettings off = ps;
            off.warps = off.interpolate = false;
            fg::set_picture_settings(off);
            seen.offNs = steady_ns();
        }
        if (r.onAt && k == r.onAt - 3) seen.warpBytesOff = fg::warp_bytes_for_tests();
        if (r.onAt && k == r.onAt) {
            fg::set_picture_settings(ps);
            seen.onNs = steady_ns();
        }
        if (r.resizeAt && k == r.resizeAt) {
            if (!player.remake(640, r.resizeKeepsRecord)) ++seen.errors;
            seen.resizeNs = steady_ns();
        }
        if (r.shortAt && k == r.shortAt) {
            fg::set_memory_for_tests(1, 1);
            player.small_chain();
            seen.shortNs = steady_ns();
        }
        if (r.stuckAt && k == r.stuckAt) {
            fakeXr->stallMs = 60000;
            fakeXr->stall_ours(r.faults.oldEndWaits);
            seen.stalls = fakeXr->stallValue;
            uint64_t done = 0, sent = 0;
            fg::our_queue_for_tests(done, sent);
            std::printf("  our queue at the hold (frame %d): done %llu, sent %llu\n", k, (unsigned long long)done,
                        (unsigned long long)sent);
            seen.stuckNs = steady_ns();
        }
        if (r.liveAt && k == r.liveAt) {
            if (!player.live_eyes(448)) ++seen.errors;
            {
                std::lock_guard lock(fakeXr->m);
                fakeXr->readRowW = 448;
            }
            seen.liveNs = steady_ns();
        }
        if ((r.restartAt && k == r.restartAt) || (r.restartAt2 && k == r.restartAt2)) {
            player.restart(k == r.restartAt ? 5500 : 0);
            seen.restartNs = steady_ns();
        }
        if (r.holdQueueAt && k == r.holdQueueAt) {  // our queue held past every wait's limit (5 s and 3 s)
            // Do not arm in the middle of end()'s read. The periodic hold inside end() already owns m.
            std::unique_lock lock(fakeXr->m, std::defer_lock);
            if (r.harnessResets) lock.lock();
            fakeXr->stallMs = r.holdQueueMs;
            fakeXr->stall_ours();
            seen.holdQueueNs = steady_ns();
        }
        if (r.stallAt && k == r.stallAt) {  // the presenter held a second after it took its frame
            fg::stall_presenter_for_tests(1000);
            seen.stallNs = steady_ns();
        }
        if (r.crashAt && k == r.crashAt) {
            mod->crashOnce = true;
            seen.crashNs = steady_ns();
        }
        const int64_t at = steady_ns();
        if (r.stuckAt && k > r.stuckAt) {
            uint64_t done = 0, sent = 0;
            fg::our_queue_for_tests(done, sent);
            std::printf("  frame %d: our queue done %llu, sent %llu\n", k, (unsigned long long)done,
                        (unsigned long long)sent);
        }
        if (!player.frame(k, seen, workMs)) {
            ++seen.errors;
            break;
        }
        if (seen.crashNs) seen.frameMaxAfterCrashNs = std::max(seen.frameMaxAfterCrashNs, steady_ns() - at);
    }
    if (r.stuckAt) {  // our queue as the session's end will find it
        uint64_t done = 0, sent = 0;
        fg::our_queue_for_tests(done, sent);
        std::printf("  our queue before the end: done %llu, sent %llu\n", (unsigned long long)done,
                    (unsigned long long)sent);
    }
    if (r.splitWait) {
        player.split = nullptr;
        waiter.stop();
    }
    afterWait = nullptr;
    gpuFrames.reset();  // (its last frames let go on the game's queue before the session ends)
    player.gpu = nullptr;
    seen.broken = fg::picture_broken_for_tests();
    seen.blockAtEnd = fg::block_now();
    seen.lockHeld = fg::picture_lock_held_for_tests();
    player.end(seen);
    fg::set_faults({});
    fg::set_memory_for_tests(0, 0);
    fg::set_game_gpu_for_tests(fg::kGpuFromLoad);
    fg::hold_pictures_for_tests(false);
    mod->vectors = true;
    seen.debug = debug_errors();
    seen.chainErrors = fakeXr->chainErrors;
    seen.markedCalls = fakeXr->markedCalls;
    seen.unmarkedCalls = fakeXr->unmarkedCalls;
    fakeXr->markedNow = nullptr;
    {
        std::lock_guard lock(fakeXr->m);
        seen.shown = fakeXr->shown;
    }
    seen.log = log_since(from);
    seen.readTimeouts = fakeXr->readTimeouts;
    seen.destroyedCopying = fg::destroyed_while_copying_for_tests() - copyingBefore;
    seen.putOff = fg::destroys_put_off_for_tests() - putOffBefore;
    // A removed device makes every later scene a dead one's: the run stops here, with the reason.
    if (const HRESULT removed = device->GetDeviceRemovedReason(); FAILED(removed)) {
        std::printf("framegen_paced_d3d12_hookup gate device: removed in this run (0x%08lX), the debug layer's lines "
                    "above -> CHECK\n",
                    (unsigned long)removed);
        std::fflush(stdout);
        ExitProcess(1);
    }
    return seen;
}

// The refreshes' bars: as drawn (16 + 8k), moved on by half a step (+ 4), anything else; repeats and steps back.
struct Bars {
    int refreshes = 0, drawn = 0, moved = 0, other = 0, repeats = 0, back = 0, poses = 0;
    int wraps = 0, skipped = 0;  // the bar from the right edge to the left again (the scene's own); frames never shown
    std::vector<int64_t> odd;  // the display times of the refreshes elsewhere
    std::string text() const {
        return "refreshes " + n(refreshes) + ": as drawn " + n(drawn) + ", moved on half a step " + n(moved) +
               ", elsewhere " + n(other) + ", repeated " + n(repeats) + ", back " + n(back) +
               ", poses not the game's " + n(poses) + ", frames never shown " + n(skipped) +
               " (the bar from the left again " + n(wraps) + ")";
    }
};
int edge_of(const std::vector<uint8_t>& row) {
    for (size_t x = 0; x < row.size(); ++x)
        if (row[x] > 150) return (int)x;
    return -1;
}
// Over the refreshes shown after `fromNs` and before `toNs` (0: no limit), the first `skip` of them left out.
Bars bars(const Seen& s, int64_t fromNs = 0, int64_t toNs = 0, int skip = 6) {
    Bars b;
    int last = -1, seen = 0;
    for (const FakeXr12::Shown& sh : s.shown) {
        if (!sh.render || !sh.layers || sh.row.empty()) continue;
        if ((fromNs && sh.at < fromNs) || (toNs && sh.at > toNs)) continue;
        if (seen++ < skip) continue;
        const int edge = edge_of(sh.row);
        if (edge < 0) continue;
        ++b.refreshes;
        // Moved on: half a step, give or take a texel (the share follows the game's real step: 0.35 to 0.65).
        const int off = ((edge - kX0) % kStep + kStep) % kStep;
        if (off == 0) {
            ++b.drawn;
        } else if (off >= kStep / 2 - 1 && off <= kStep / 2 + 1) {
            ++b.moved;
        } else {
            ++b.other;
            b.odd.push_back(sh.time);
            std::printf("  elsewhere: the refresh for %lld, the bar at %d (%d past a frame's own place)\n",
                        (long long)sh.time, edge, off);
        }
        b.repeats += edge == last;
        // Half the row or more to the left is the bar starting again (every kWrap frames), not a step back in time.
        const bool wrap = last >= 0 && last - edge >= kStep * kWrap / 2;
        b.wraps += wrap;
        b.back += last >= 0 && edge < last && !wrap;
        // More than a step to the right (a refresh moves half a step at 2x, a step at the game's own rate): a frame of
        // the game was never shown.
        if (last >= 0 && !wrap && edge - last > kStep + 1) b.skipped += (edge - last - kStep / 2) / kStep;
        b.poses += sh.poseX > -kEyeX + 0.0005f || sh.poseX < -kEyeX - 0.0005f;
        last = edge;
    }
    return b;
}

std::string engine_line(const Seen& s) {
    return "moved on in the log " + n(sum_after(s.log, "pictures: moved on ")) + " (back " +
           n(sum_after(s.log, "(back ")) + "), debug layer " + n(s.debug) + ", swapchain errors " + n(s.chainErrors) +
           ", errors " + n(s.errors);
}

void moving() {
    Run r;
    const Seen s = play(r);
    const Bars b = bars(s);
    for (const int64_t t : b.odd) {  // the engine's own account of each odd one out
        const std::string key = "refresh for " + std::to_string(t) + ",";
        for (size_t at = 0; (at = s.log.find(key, at)) != std::string::npos; at += key.size()) {
            const size_t from = s.log.rfind('\n', at) + 1, to = s.log.find('\n', at);
            std::printf("  log: %s\n", s.log.substr(from, to - from).c_str());
            const size_t next = s.log.find("picture trace: slot", to);  // what came of it
            if (next != std::string::npos)
                std::printf("  log: %s\n", s.log.substr(next, s.log.find('\n', next) - next).c_str());
        }
    }
    gate("moved_on",
         !s.errors && !s.debug && !s.chainErrors && b.moved * 10 >= b.refreshes * 4 && b.drawn * 10 >= b.refreshes * 4 &&
             !b.other && !b.back && !b.poses && count_of(s.log, "the runtime's session kept") == 0,
         b.text() + "; " + engine_line(s));
    gate("each_refresh_new", b.refreshes > 40 && b.repeats * 10 <= b.refreshes, b.text());
    {
        Run c = r;
        c.faults.fractionTwice = true;
        const Bars cb = bars(play(c));
        control("moved_on", !(cb.moved * 10 >= cb.refreshes * 4 && !cb.other),
                "moved on by a whole step: " + cb.text());
    }
    {
        Run c = r;
        c.warps = false;
        const Bars cb = bars(play(c));
        control("each_refresh_new", cb.repeats * 10 > cb.refreshes, "each frame twice (copy): " + cb.text());
    }
    // No vectors from the mod: shown as drawn, the reason named.
    Run v = r;
    v.vectors = false;
    const Seen nv = play(v);
    const Bars nb = bars(nv);
    gate("no_vectors",
         !nv.errors && !nv.debug && !nb.moved && nb.drawn > 0 &&
             count_of(nv.log, "the first for this reason: composed eyes without the mod's motion vectors") > 0,
         "the mod hands no vectors: " + nb.text());
    control("no_vectors", b.moved > 0, "with its vectors: moved on " + n(b.moved));
}

void picture_perfect() {
    Run r;
    r.interpolate = true;
    const Seen s = play(r);
    const Bars b = bars(s);
    const int64_t back = sum_after(s.log, "(back ");
    gate("picture_perfect",
         !s.errors && !s.debug && back > 0 && b.moved > 0 && !b.other && !b.back && !b.skipped &&
             b.repeats * 10 <= b.refreshes,
         "moved back before its own refresh " + n(back) + "; " + b.text() + "; " + engine_line(s));
    Run c;
    const Seen e = play(c);
    control("picture_perfect", sum_after(e.log, "(back ") == 0,
            "the lowest-latency mode: moved back " + n(sum_after(e.log, "(back ")));
}

void off_and_on() {
    Run r;
    r.frames = 90;
    r.offAt = 30;
    r.onAt = 60;
    const Seen s = play(r);
    const Bars before = bars(s, 0, s.offNs), during = bars(s, s.offNs + 6 * kPeriod, s.onNs, 0),
               after = bars(s, s.onNs + 6 * kPeriod, 0, 0);
    gate("off_and_on_live",
         !s.errors && !s.debug && before.moved > 0 && !during.moved && during.drawn > 0 && after.moved > 0 &&
             s.warpBytesOff == 0 && count_of(s.log, "the warp's textures let go") > 0,
         "before: " + before.text() + "; off: " + during.text() + ", the warp's textures " + n((int64_t)s.warpBytesOff) +
             " bytes; on again: " + after.text());
    Run c = r;
    c.faults.keepWarpWhenOff = true;
    const Seen k = play(c);
    control("off_and_on_live", k.warpBytesOff > 0,
            "the textures kept: " + n((int64_t)k.warpBytesOff) + " bytes while off");
}

void size_live() {
    Run r;
    r.frames = 60;
    r.resizeAt = 30;
    const Seen s = play(r);
    const Bars after = bars(s, s.resizeNs + 6 * kPeriod, 0, 0);
    gate("size_live", !s.errors && !s.debug && !s.chainErrors && after.moved > 0 && !after.other && !after.back,
         "the eyes from 512 to 640 texels: after it " + after.text() + "; " + engine_line(s));
    Run c = r;
    c.resizeKeepsRecord = true;
    const Seen k = play(c);
    const Bars ka = bars(k, k.resizeNs + 6 * kPeriod, 0, 0);
    control("size_live", ka.moved == 0, "the composition's record left on the old chain: moved on after it " + n(ka.moved));
}

void memory_short_moving() {
    Run r;
    r.frames = 60;
    r.shortAt = 30;
    const Seen s = play(r);
    const Bars before = bars(s, 0, s.shortNs), after = bars(s, s.shortNs, 0, 0);
    gate("memory_short_moving",
         !s.errors && !s.debug && before.moved > 0 && !after.moved && after.drawn > 0 &&
             count_of(s.log, "frame generation off for this session") > 0,
         "before: " + before.text() + "; memory short from then on: " + after.text());
    Run c = r;
    c.faults.moveWhenShort = true;
    const Seen k = play(c);
    const Bars ka = bars(k, k.shortNs, 0, 0);
    control("memory_short_moving", ka.moved > 0, "moved on after memory went short " + n(ka.moved));
}

void end_with_copies_pending() {
    Run r;
    r.frames = 30;
    r.slowEnd = true;
    const uint64_t busyBefore = fg::released_while_busy_for_tests();
    const Seen s = play(r);
    const uint64_t busy = fg::released_while_busy_for_tests() - busyBefore;
    gate("session_end_pending",
         !s.errors && !s.debug && s.endMs < 3000 && !busy && count_of(s.log, "they are kept, not freed") == 0 &&
             count_of(s.log, "the runtime's session kept") == 0 && count_of(s.log, "still in use after") == 0,
         "the game's queue held up 300 ms with the last copies on it: the session ended in " + n(s.endMs) +
             " ms, the picture let go before the game's queue passed it " + n((int64_t)busy) + ", debug layer " +
             n(s.debug));
    Run c = r;
    c.faults.releaseEarly = true;
    const uint64_t cBefore = fg::released_while_busy_for_tests();
    play(c);
    const uint64_t cBusy = fg::released_while_busy_for_tests() - cBefore;
    control("session_end_pending", cBusy > 0,
            "let go without waiting for the game's queue: before it passed " + n((int64_t)cBusy));
}

// The presenter held a second inside a refresh: the frame shown after it, far past its due slot, as drawn (not moved on
// by what its vectors said a second ago); the stall in the log.
void late_frame() {
    Run r;
    r.frames = 60;
    r.stallAt = 30;
    const Seen s = play(r);
    const Bars after = bars(s, s.stallNs, 0, 0);
    // The engine's account of the stall: its lines, and the trace's refreshes that were not drawn moved.
    int traced = 0;
    for (size_t at = 0, end; (end = s.log.find('\n', at)) != std::string::npos; at = end + 1) {
        const std::string line = s.log.substr(at, end - at);
        const bool trace = line.find("picture trace: refresh for") != std::string::npos;
        if (line.find("refresh came") != std::string::npos || line.find("slots past") != std::string::npos ||
            (trace && line.find("draw 1") == std::string::npos && traced++ < 12))
            std::printf("  log: %s\n", line.c_str());
    }
    // An observation, no gate: the fake runtime's slots after the hold give no frame shown that far past its due one
    // (the rule's check is framegen_paced_d3d12_test's move_limit).
    std::printf("framegen_paced_d3d12_hookup observe late_frame: the presenter held 1 s: after it %s; frames shown as "
                "drawn for being too far past their slot (log lines) %d, stall lines %d\n",
                after.text().c_str(), count_of(s.log, "5 or more slots past its due one"),
                count_of(s.log, "the presenter or the runtime stalled"));
}

// The warp maker held 8 s (a driver hanging in its shader or pipeline creation): the session still ends within its
// limit, the picture kept with the maker, never freed under it.
void maker_hangs() {
    Run r;
    r.frames = 20;
    r.faults.makerHangMs = 8000;
    const Seen s = play(r);
    gate("maker_hangs", !s.errors && s.endMs < 6000 && count_of(s.log, "the warp maker done 0") > 0,
         "the warp maker held 8 s: the session ended in " + n(s.endMs) + " ms; " + engine_line(s));
    Run c = r;
    c.faults.makerWaitForever = true;
    const Seen k = play(c);
    control("maker_hangs", k.endMs >= 6000, "the maker waited for without a limit: the session ended in " + n(k.endMs) +
                                                " ms");
}

// A warp maker that failed is made again once the picture is turned off and on live.
void maker_retry() {
    Run r;
    r.frames = 90;
    r.offAt = 30;
    r.onAt = 50;
    r.faults.makerFailsOnce = true;
    const Seen s = play(r);
    const Bars before = bars(s, 0, s.offNs), after = bars(s, s.onNs + 10 * kPeriod, 0, 0);
    gate("maker_retry",
         !s.errors && !before.moved && after.moved > 0 &&
             count_of(s.log, "the warp is made again when the picture is turned on again") > 0,
         "the first try failed: before off " + before.text() + "; on again " + after.text());
    Run c = r;
    c.faults.noMakerRetry = true;
    const Bars ka = bars(play(c), 0, 0, 0);
    control("maker_retry", ka.moved == 0, "never tried again: moved on " + n(ka.moved));
}

// Our queue held 60 s from the game's last frame (a GPU that hangs, not removed) with six swapchains, our last lists
// behind the hold: the session's end (xrEndSession, the six swapchains destroyed, xrDestroySession) within its one
// limit, what our queue still uses kept with the session.
void end_deadline() {
    Run r;
    r.frames = 30;
    r.extraChains = 5;
    r.stuckAt = 29;  // (the last frame: the game's frames after a hold wait for their stand-ins and outlast it)
    const Seen s = play(r);
    for (size_t at = 0, end; (end = s.log.find('\n', at)) != std::string::npos; at = end + 1) {  // the engine's account
        const std::string line = s.log.substr(at, end - at);
        if (line.find("session's end") != std::string::npos || line.find("did not give") != std::string::npos)
            std::printf("  log: %s\n", line.c_str());
    }
    std::printf("  our queue held: %llu Waits put on it by the fake runtime\n", (unsigned long long)s.stalls);
    gate("end_deadline",
         !s.errors && s.endMs < 6500 && count_of(s.log, "our queue idle 0") > 0 && count_of(s.log, "kept with it") > 0 &&
             count_of(s.log, "the runtime's session kept, not destroyed") > 0,
         "our queue held 60 s, six swapchains: the session ended in " + n(s.endMs) + " ms; " + engine_line(s));
    // Then the game's xrDestroyInstance: kept too (it would take the kept session's images with it).
    const int destroyed = destroy_instance();
    gate("instance_after_kept", destroyed == 0,
         "xrDestroyInstance after the kept session: the runtime's instance destroyed " + n(destroyed));
    Run c = r;
    c.faults.oldEndWaits = true;
    const Seen k = play(c);
    control("end_deadline", k.endMs >= 10000, "each wait with its own limit: the session ended in " + n(k.endMs) + " ms");
    fg::Faults forget;
    forget.forgetKept = true;
    fg::set_faults(forget);
    const int lost = destroy_instance();
    fg::set_faults({});
    control("instance_after_kept", lost > 0, "the kept session forgotten: the runtime's instance destroyed " + n(lost));
}

// The session ended and begun again twice (the headset off and on), the first time 5.5 s apart, longer than the end's
// limit: pictures still move after the second begin, the presenter never left behind.
void ended_and_begun() {
    Run r;
    r.frames = 70;
    r.restartAt = 20;
    r.restartAt2 = 40;
    const Seen s = play(r);
    const Bars after = bars(s, s.restartNs + 8 * kPeriod, 0, 0);
    gate("ended_and_begun",
         !s.errors && after.moved > 0 && !after.back && count_of(s.log, "did not give a frame call back") == 0 &&
             count_of(s.log, "the runtime's session kept") == 0,
         "ended and begun again twice: after the second " + after.text() + "; " + engine_line(s));
    Run c = r;
    c.faults.noEndReset = true;
    const Seen k = play(c);
    control("ended_and_begun", k.errors > 0 || count_of(k.log, "did not give a frame call back") > 0,
            "the end's limit not reset: errors " + n(k.errors) + ", presenter left behind " +
                n(count_of(k.log, "did not give a frame call back")));
    fg::forget_abandoned_for_tests();  // (the control left a presenter behind: later sessions start again)
}

// The presenter's calls into the runtime (its frame loop, the images, its early-wait helper) all inside the presenter's
// runtime-call mark, so a list the runtime makes there is never taken for the game's.
void runtime_calls_marked() {
    Run r;
    r.frames = 30;
    r.countMarks = true;
    const Seen s = play(r);
    gate("runtime_calls_marked", !s.errors && s.markedCalls > 0 && s.unmarkedCalls == 0,
         "the presenter's calls into the runtime: marked " + n(s.markedCalls) + ", not marked " + n(s.unmarkedCalls));
    Run c = r;
    c.faults.unmarkedCalls = true;
    const Seen k = play(c);
    control("runtime_calls_marked", k.unmarkedCalls > 0,
            "the calls without the mark: marked " + n(k.markedCalls) + ", not marked " + n(k.unmarkedCalls));
}

// Live eyes: the eyes from 512 to 448 texels inside the same swapchain and the mod's vectors with them. The frame of the
// change shown twice for its reason, the frames after it moved on again (the warp's maps of the new size made on its
// maker's thread meanwhile).
void live_sizes() {
    Run r;
    r.frames = 60;
    r.liveAt = 25;
    const Seen s = play(r);
    const Bars after = bars(s, s.liveNs + 8 * kPeriod, 0, 0);
    const int reason = count_of(s.log, "size changed since the frame before");
    gate("live_sizes", !s.errors && !s.debug && after.moved > 0 && !after.other && !after.back && reason > 0,
         "the eyes from 512 to 448 texels: after it " + after.text() + "; the reason's line " + n(reason) + "; " +
             engine_line(s));
    Run c = r;
    c.faults.ignoreSizeChange = true;
    const Seen k = play(c);
    control("live_sizes", count_of(k.log, "size changed since the frame before") == 0,
            "the size change not seen: the reason's line " + n(count_of(k.log, "size changed since the frame before")));
}

// The bars' own rule: a refresh a frame back in time is counted, the bar starting at the left again (every kWrap frames,
// the scene's own) is not; a frame of the game never shown is.
void bars_rule() {
    Seen made;
    const auto add = [&](int edge) {
        FakeXr12::Shown sh;
        sh.layers = 1;
        sh.poseX = -kEyeX;
        sh.row.assign(kEyeW, 40);
        for (int x = edge; x < edge + kBarW && x < (int)kEyeW; ++x) sh.row[x] = 255;
        made.shown.push_back(sh);
    };
    for (const int e : {480, 484, 488, 492, 16, 20, 24}) add(e);
    const Bars wrap = bars(made, 0, 0, 0);
    made.shown.clear();
    for (const int e : {16, 20, 24, 28, 24, 28, 32}) add(e);
    const Bars back = bars(made, 0, 0, 0);
    made.shown.clear();
    for (const int e : {16, 20, 24, 36, 40}) add(e);
    const Bars skip = bars(made, 0, 0, 0);
    gate("bars_rule", !wrap.back && wrap.wraps == 1 && !wrap.skipped, "the bar from the left again: " + wrap.text());
    control("bars_rule", back.back > 0 && skip.skipped > 0,
            "a refresh a frame back: " + back.text() + "; a frame never shown: " + skip.text());
}

// The picture's inputs gone for a while (the mod hands no vectors): after 30 frames the game at its own rate, each
// refresh a new frame as drawn; 3 frames with them and 2x again. One frame without them changes nothing.
void own_rate() {
    Run r;
    r.frames = 150;
    r.vectorsOffAt = 30;
    r.vectorsOnAt = 110;
    const Seen s = play(r);
    const Bars off = bars(s, s.vectorsOffNs + 70 * kPeriod, s.vectorsOnNs, 0),
               after = bars(s, s.vectorsOnNs + 12 * kPeriod, 0, 0);
    const int line = count_of(s.log, "waiting for the mod's motion vectors; the game at its own rate");
    gate("own_rate",
         !s.errors && !s.debug && s.oneXWhileOff > 0 && !s.twoXWhileOff && s.twoXAfterOn > 0 && !off.moved &&
             off.drawn > 0 && off.repeats * 10 <= off.refreshes && after.moved > 0 && !after.back && line == 1,
         "no vectors from frame 30: sampled 1x " + n(s.oneXWhileOff) + ", 2x " + n(s.twoXWhileOff) + "; " + off.text() +
             "; back at frame 110: 2x " + n(s.twoXAfterOn) + ", " + after.text() + "; the reason's line " + n(line));
    Run one = r;
    one.frames = 80;
    one.vectorsOnAt = 31;
    const Seen o = play(one);
    const Bars ob = bars(o, o.vectorsOnNs + 6 * kPeriod, 0, 0);
    const int oneLine = count_of(o.log, "waiting for the mod's motion vectors; the game at its own rate");
    gate("own_rate_one_frame", !o.errors && !oneLine && ob.moved > 0 && !ob.back,
         "one frame without vectors: the reason's line " + n(oneLine) + "; after it " + ob.text());
    Run c = r;
    c.faults.ownRateNever = true;
    const Seen k = play(c);
    control("own_rate", k.twoXWhileOff > 0, "missing inputs keep 2x: sampled 2x while off " + n(k.twoXWhileOff));
    // Launched with framegen_mode=copy, switched live to a moving mode: the mod makes no vectors this launch, said so.
    Run copyStart = r;
    copyStart.frames = 80;
    copyStart.vectorsOffAt = 1;
    copyStart.vectorsOnAt = 0;
    fg::set_copy_at_launch(true);
    const Seen cs = play(copyStart);
    fg::set_copy_at_launch(false);
    const std::string plain = "framegen_mode was copy at launch: the mod makes no vectors until the game restarts";
    gate("own_rate_copy_at_launch", !cs.errors && count_of(cs.log, plain) == 1 && cs.blockAtEnd == fg::Block::NoVectors,
         "launched in copy, no vectors: the line " + n(count_of(cs.log, plain)) + ", at the end " +
             fg::block_text(cs.blockAtEnd));
    const Seen moving = play(copyStart);
    control("own_rate_copy_at_launch", count_of(moving.log, plain) == 0,
            "launched in a moving mode, no vectors: the copy line " + n(count_of(moving.log, plain)));
}

// Automatic (framegen_automatic=1): a light game goes to the full rate after the hold, a heavy one back to 2x; no
// repeated picture, step back or frame never shown at either change; frames_per_game_frame right in both.
struct AutoTrack {
    int phase = -1, inPhase = 0;
    int64_t toFullNs = 0, heavyNs = 0, toTwoNs = 0;
    int cap = 0;  // the first phase ends here (the controls)
};
AutoTrack track;
bool automatic_step(int, int& work) {
    const bool two = fg::frames_per_game_frame() == 2;
    ++track.inPhase;
    switch (track.phase) {
        case -1:  // the session's first frames at the game's own rate, until the picture's inputs are there
            if (two) track.phase = 0, track.inPhase = 0;
            break;
        case 0:  // light: 2x until the hold has passed and its needs fit
            if (!two) {
                track.phase = 1, track.inPhase = 0, track.toFullNs = steady_ns();
            } else if (track.inPhase > track.cap) {
                return false;
            }
            break;
        case 1:  // the full rate a while
            if (track.inPhase >= 60) track.phase = 2, track.inPhase = 0, track.heavyNs = steady_ns();
            break;
        case 2:  // heavy (30 ms of CPU a frame, a refresh is 20): back to 2x
            work = 30;
            if (two) {
                track.phase = 3, track.inPhase = 0, track.toTwoNs = steady_ns();
            } else if (track.inPhase > 80) {
                return false;
            }
            break;
        default:
            work = 30;
            if (track.inPhase >= 40) return false;
    }
    return true;
}
// Automatic at the full rate when the headset's refresh changes (50 to 33 Hz). It falls back to 2x by itself while the
// change lasts (the refreshes come late), so the start-over shows afterwards: Automatic keeps the shortest period it saw
// (automatic.h), so without starting over it counts a 30 ms refresh as two 20 ms ones (as 15 ms): the light game's need
// fits that, but at the full rate it delivers half of such a refresh, so it returns there and drops back; started over,
// it stays there. Control: Automatic left as it was at the fresh pace.
struct AutoRefresh {
    bool fullBefore = false, fullAgain = false;
    int after = -1, framesToFull = 0;
    int dropsBack = 0, framesAtTwo = 0;  // once at the full rate again, in the 120 frames after
};
AutoRefresh automatic_refresh_run(const fg::Faults& faults, Seen& seen) {
    Run r;
    r.frames = 1400;
    r.automatic = true;
    r.gpuMs = 2.0;
    r.faults = faults;
    int phase = 0, count = 0;
    bool wasTwo = false;
    uint64_t restartsAt = 0;
    AutoRefresh out;
    r.each = [&](int, int&) {
        const bool two = fg::frames_per_game_frame() == 2;
        ++count;
        if (phase == 0 && two) {  // the picture's inputs there: 2x
            phase = 1, count = 0;
        } else if (phase == 1 && !two) {  // a light game: the full rate; now the change
            out.fullBefore = true;
            restartsAt = fg::refresh_restarts_for_tests();
            fakeXr->frames.set_period(kPeriod * 3 / 2);
            phase = 2, count = 0;
        } else if (phase == 2 && fg::refresh_restarts_for_tests() != restartsAt) {
            out.after = fg::frames_per_game_frame();
            phase = 3, count = 0;
        } else if (phase == 3 && !two) {  // the full rate again at the new refresh
            out.fullAgain = true;
            out.framesToFull = count;
            phase = 4, count = 0;
        } else if (phase == 4) {  // does it stay there?
            out.dropsBack += two && !wasTwo;
            out.framesAtTwo += two;
            if (count >= 120) return false;
        }
        wasTwo = two;
        return count < (phase >= 3 ? 500 : 400);
    };
    seen = play(r);
    fakeXr->frames.set_period(kPeriod);
    return out;
}
void automatic_refresh() {
    Seen s;
    const AutoRefresh a = automatic_refresh_run({}, s);
    gate("automatic_refresh", !s.errors && !s.debug && a.fullBefore && a.after == 2 && a.fullAgain && a.dropsBack == 0,
         "at the full rate before the change " + n(a.fullBefore) + "; at the fresh pace " + n(a.after) +
             " frames a game frame; the full rate again at 33 Hz " + n(a.fullAgain) + " after " + n(a.framesToFull) +
             " frames, then back to 2x " + n(a.dropsBack) + " times, " + n(a.framesAtTwo) + " of 120 frames at 2x");
    fg::Faults kept;
    kept.automaticKept = true;
    Seen k;
    const AutoRefresh c = automatic_refresh_run(kept, k);
    control("automatic_refresh", c.fullBefore && (!c.fullAgain || c.dropsBack > 0),
            "Automatic left as it was at the fresh pace (its shortest period 20 ms): the full rate again " +
                n(c.fullAgain) + ", then back to 2x " + n(c.dropsBack) + " times, " + n(c.framesAtTwo) +
                " of 120 frames at 2x");
}

Seen automatic_run(double gpuMs, int cap, const fg::Faults& faults = {}) {
    Run r;
    r.frames = 600;
    r.automatic = true;
    r.gpuMs = gpuMs;
    r.faults = faults;
    r.each = automatic_step;
    track = AutoTrack{};
    track.cap = cap;
    return play(r);
}

void automatic() {
    const Seen s = automatic_run(2.0, 260);
    const AutoTrack t = track;
    const Bars two = bars(s, 0, t.toFullNs, 6), full = bars(s, t.toFullNs + 4 * kPeriod, t.heavyNs, 0),
               toFull = bars(s, t.toFullNs - 20 * kPeriod, t.toFullNs + 20 * kPeriod, 0),
               back = bars(s, t.toTwoNs + 3 * kPeriod, 0, 0);
    const int up = count_of(s.log, "automatic: to the full rate"), down = count_of(s.log, "automatic: to 2x"),
              times = count_of(s.log, "s at the full rate, ");
    gate("automatic",
         !s.errors && !s.debug && t.toFullNs && t.toTwoNs && up >= 1 && down >= 1 && times > 0 && two.moved > 0 &&
             !full.moved && full.drawn > 0 && full.repeats * 10 <= full.refreshes && toFull.repeats <= 1 &&
             !toFull.back && !toFull.skipped && !toFull.other && back.moved > 0 && !back.back && !back.skipped &&
             !back.other,
         "to the full rate after " + n((t.toFullNs - (s.shown.empty() ? 0 : s.shown.front().at)) / 1'000'000) +
             " ms; 2x " + two.text() + "; the full rate " + full.text() + "; around the change " + toFull.text() +
             "; heavy, back at 2x after " + n((t.toTwoNs - t.heavyNs) / 1'000'000) + " ms: " + back.text() +
             "; lines: to the full rate " + n(up) + ", to 2x " + n(down) + ", time in each " + n(times));
    const Seen c = automatic_run(2.0, 170, [] {
        fg::Faults f;
        f.ignoreAutomatic = true;
        return f;
    }());
    control("automatic", !track.toFullNs,
            "Automatic never fed: to the full rate " + n(track.toFullNs != 0) + ", lines " +
                n(count_of(c.log, "automatic: to the full rate")));
    // Its GPU time counts: a game that needs 30 ms of the GPU stays at 2x (the light one above did not).
    const Seen g = automatic_run(30.0, 170);
    gate("automatic_gpu", !g.errors && !track.toFullNs && count_of(g.log, "automatic: to the full rate") == 0,
         "the game's GPU 30 ms a frame: to the full rate " + n(track.toFullNs != 0));
    const Seen gi = automatic_run(30.0, 170, [] {
        fg::Faults f;
        f.gpuIgnored = true;
        return f;
    }());
    control("automatic_gpu", track.toFullNs != 0,
            "the GPU 30 ms a frame, its time ignored: to the full rate " + n(track.toFullNs != 0) + " (" +
                n(count_of(gi.log, "automatic: to the full rate")) + " lines)");
    // The game held 25 ms each frame in xrBeginFrame for a free stand-in (ours, as ACE's frames are there): that hold
    // is ours, not the game's CPU need, so a light game still reaches the full rate.
    fg::set_begin_hold_for_tests(25);
    const Seen bh = automatic_run(2.0, 260);
    const bool beginFull = track.toFullNs != 0;
    const Seen bhc = automatic_run(2.0, 170, [] {
        fg::Faults f;
        f.beginHoldUncounted = true;
        return f;
    }());
    const bool uncountedFull = track.toFullNs != 0;
    fg::set_begin_hold_for_tests(0);
    gate("automatic_begin_hold", !bh.errors && beginFull && count_of(bh.log, "the game's need,") > 0,
         "25 ms held in xrBeginFrame each frame: to the full rate " + n(beginFull) + "; the need line " +
             n(count_of(bh.log, "the game's need,")));
    control("automatic_begin_hold", !uncountedFull,
            "the hold counted as the game's CPU: to the full rate " + n(uncountedFull) + " (" +
                n(count_of(bhc.log, "automatic: to the full rate")) + " lines)");
    // The hold in xrWaitSwapchainImage alone (25 ms each frame, one thread): ours too.
    fg::set_image_hold_for_tests(25);
    const Seen ih = automatic_run(2.0, 260);
    const bool imageFull = track.toFullNs != 0;
    const Seen ihc = automatic_run(2.0, 170, [] {
        fg::Faults f;
        f.imageHoldUncounted = true;
        return f;
    }());
    const bool imageUncountedFull = track.toFullNs != 0;
    fg::set_image_hold_for_tests(0);
    gate("automatic_image_hold", !ih.errors && imageFull,
         "25 ms held in xrWaitSwapchainImage each frame: to the full rate " + n(imageFull));
    control("automatic_image_hold", !imageUncountedFull,
            "that hold counted as the game's CPU: to the full rate " + n(imageUncountedFull) + " (" +
                n(count_of(ihc.log, "automatic: to the full rate")) + " lines)");
    // A GPU time not known is never 0: 2x stays, said once.
    const Seen u = automatic_run(fg::kGpuUnknown, 170);
    const int said = count_of(u.log, "the game's GPU time not known");
    gate("automatic_gpu_unknown", !u.errors && !track.toFullNs && said == 1,
         "the GPU time not known: to the full rate " + n(track.toFullNs != 0) + ", said " + n(said));
    const Seen z = automatic_run(fg::kGpuUnknown, 170, [] {
        fg::Faults f;
        f.zeroGpuUnknown = true;
        return f;
    }());
    control("automatic_gpu_unknown", track.toFullNs != 0,
            "not known fed as 0: to the full rate " + n(track.toFullNs != 0) + " (" +
                n(count_of(z.log, "automatic: to the full rate")) + " lines)");
}

// The automatic per-second line's CPU need: its averages (ms) over the log, -1 none.
double logged_cpu_need(const std::string& log, int& lines) {
    lines = 0;
    double sum = 0;
    const std::string key = "frames: CPU ";
    for (size_t at = 0; (at = log.find(key, at)) != std::string::npos; at += key.size()) {
        sum += std::strtod(log.c_str() + at + key.size(), nullptr);
        ++lines;
    }
    return lines ? sum / lines : -1;
}

// Split threads (the game waits on one thread, renders on another, as AC EVO): our holds on the two overlap in time, so
// the need is each thread's own work apart, the larger counting (layer/framegen_paced_d3d12/automatic_need.h).
// - render-bound (25 ms of the rendering thread's own work a frame, a refresh 20 ms): 2x stays, no change, the logged
//   need about 25 ms; control: every hold off the interval, whichever thread (the rule before), goes to the full rate.
// - light (2 ms), with the waiting thread changed in mid-run: the full rate reached and kept (at most one change).
Seen split_run(int workMs, int frames, int switchAt, const fg::Faults& faults = {}, bool afterEnd = false,
               int waitCpuMs = 0) {
    Run r;
    r.frames = frames;
    r.automatic = true;
    r.gpuMs = 2.0;
    r.splitWait = true;
    r.switchWaitAt = switchAt;
    r.waitAfterEnd = afterEnd;
    r.waitCpuMs = waitCpuMs;
    r.faults = faults;
    r.each = [workMs](int, int& work) {
        work = workMs;
        return true;
    };
    return play(r);
}
void automatic_split() {
    const Seen heavy = split_run(25, 200, 0);
    int lines = 0;
    const double need = logged_cpu_need(heavy.log, lines);
    const int heavyUp = count_of(heavy.log, "automatic: to the full rate"),
              heavyDown = count_of(heavy.log, "automatic: to 2x");
    gate("automatic_split_heavy",
         !heavy.errors && !heavyUp && !heavyDown && need > 21 && need < 33 &&
             count_of(heavy.log, "automatic: split threads (the game waits on") == 1,
         "25 ms on the rendering thread a frame, waits on another: changes " + n(heavyUp + heavyDown) +
             ", the logged CPU need " + std::to_string(need).substr(0, 5) + " ms over " + n(lines) + " lines");
    const Seen summed = split_run(25, 200, 0, [] {
        fg::Faults f;
        f.summedHolds = true;
        return f;
    }());
    int sl = 0;
    const double summedNeed = logged_cpu_need(summed.log, sl);
    control("automatic_split_heavy", count_of(summed.log, "automatic: to the full rate") > 0,
            "every hold off the interval, whichever thread: to the full rate " +
                n(count_of(summed.log, "automatic: to the full rate")) + " times, the need " +
                std::to_string(summedNeed).substr(0, 5) + " ms");
    // Only that it reaches the full rate is checked: the split-thread test game holds about 83% of 50 Hz on WARP there,
    // so whether it stays isn't tested (a return to 2x then is by the delivered rate, the need playing no part).
    const Seen light = split_run(2, 330, 150);
    const int up = count_of(light.log, "automatic: to the full rate");
    int ll = 0;
    const double lightNeed = logged_cpu_need(light.log, ll);
    gate("automatic_split_light", !light.errors && up >= 1,
         "2 ms a frame, the waiting thread changed at its 150th wait: to the full rate " + n(up) +
             " (whether it stays isn't tested), the logged CPU need " + std::to_string(lightNeed).substr(0, 5) + " ms");

    // AC EVO's pattern: the waiting thread's next wait only once the rendering thread ended its frame, which we hold
    // 38 ms in xrBeginFrame, so the waiting thread is never held in xrWaitFrame. A light game reaches the full rate;
    // control: the waiting thread's wall time as its work (the rule before) never leaves 2x.
    fg::set_begin_hold_for_tests(38);
    const Seen ace = split_run(2, 260, 0, {}, true);
    const int aceUp = count_of(ace.log, "automatic: to the full rate");
    const Seen aceWall = split_run(
        2, 200, 0,
        [] {
            fg::Faults f;
            f.wallWaitWork = true;
            return f;
        }(),
        true);
    fg::set_begin_hold_for_tests(0);
    int al = 0;
    const double aceNeed = logged_cpu_need(ace.log, al);
    gate("automatic_ace_pattern", !ace.errors && aceUp >= 1 && count_of(ace.log, "held waiting 0.") > 0,
         "the waiting thread gated by our 38 ms hold on the rendering thread, never held in xrWaitFrame: to the full "
         "rate " +
             n(aceUp) + ", the logged CPU need " + std::to_string(aceNeed).substr(0, 5) + " ms");
    control("automatic_ace_pattern", count_of(aceWall.log, "automatic: to the full rate") == 0,
            "the waiting thread's wall time as its work: to the full rate " +
                n(count_of(aceWall.log, "automatic: to the full rate")));

    // The same threads with a waiting thread that really computes 25 ms a frame (its CPU time, not a wait), the
    // rendering thread held 30 ms in xrBeginFrame meanwhile (the holds overlap that work): 2x stays, no change, the need
    // its 25 ms (the full rate under 16.84). Controls: the interval less the sum of both threads' holds, and the rule
    // without the waiting thread's CPU time (the interval less the larger hold, about 10 ms): both to the full rate.
    fg::set_begin_hold_for_tests(30);
    const Seen busy = split_run(2, 200, 0, {}, false, 25);
    const auto with = [](bool summed, bool noCpu) {
        fg::Faults f;
        f.summedHolds = summed;
        f.noWaitCpu = noCpu;
        return f;
    };
    const Seen busySummed = split_run(2, 300, 0, with(true, false), false, 25);
    const Seen busyNoCpu = split_run(2, 300, 0, with(false, true), false, 25);
    fg::set_begin_hold_for_tests(0);
    int bl = 0, nl = 0;
    const double busyNeed = logged_cpu_need(busy.log, bl), noCpuNeed = logged_cpu_need(busyNoCpu.log, nl);
    const int busyChanges = count_of(busy.log, "automatic: to the full rate") + count_of(busy.log, "automatic: to 2x");
    gate("automatic_wait_busy", !busy.errors && !busyChanges && busyNeed > 21,
         "the waiting thread computing 25 ms a frame, the rendering thread held 30 ms meanwhile: changes " +
             n(busyChanges) + ", the logged CPU need " + std::to_string(busyNeed).substr(0, 5) + " ms");
    control("automatic_wait_busy", count_of(busySummed.log, "automatic: to the full rate") > 0,
            "the interval less the sum of both threads' holds: to the full rate " +
                n(count_of(busySummed.log, "automatic: to the full rate")));
    control("automatic_wait_busy_cpu", count_of(busyNoCpu.log, "automatic: to the full rate") > 0 && noCpuNeed < 14,
            "without the waiting thread's CPU time: to the full rate " +
                n(count_of(busyNoCpu.log, "automatic: to the full rate")) + ", the logged need " +
                std::to_string(noCpuNeed).substr(0, 5) + " ms");
}

// ---------------------------------------------------------------- the frame trace (frame_trace.h)

// The per-second frame trace lines' averages: `what` followed by a number of ms ("wait return to begin call ").
std::vector<double> trace_values(const std::string& log, const std::string& what) {
    std::vector<double> out;
    for (size_t at = 0; (at = log.find("framegen paced d3d12: frame trace, ", at)) != std::string::npos; ++at) {
        const size_t end = log.find('\n', at), k = log.find(what, at);
        if (k < end && log.compare(k + what.size(), 9, "not known") != 0)
            out.push_back(std::strtod(log.c_str() + k + what.size(), nullptr));
    }
    return out;
}
double mean_of(const std::vector<double>& v, size_t skip = 2) {  // (the first seconds: the warp still being made)
    double s = 0;
    size_t n = 0;
    for (size_t i = skip; i < v.size(); ++i) s += v[i], ++n;
    return n ? s / (double)n : -1;
}
// The game's frames each second and our hold in xrBeginFrame each second, as the engine's lines give them.
std::string seconds_of(const std::string& log) {
    std::string out;
    for (size_t at = 0; (at = log.find("framegen paced d3d12: the game: held to its pace", at)) != std::string::npos;
         ++at) {
        const size_t b = log.find("held in begin ", at);
        const size_t fps = log.rfind("frames (", at);
        if (b == std::string::npos || fps == std::string::npos) continue;
        char one[48];
        std::snprintf(one, sizeof(one), "%.1f/%.1f ", std::strtod(log.c_str() + fps + 8, nullptr),
                      std::strtod(log.c_str() + b + 14, nullptr));
        out += one;
    }
    return out;  // "fps/held ms" a second
}
Run trace_run(int simMs, int gpuMs, int renderMs, int frames, int lag = 1) {
    Run r;
    r.chainLag = lag;
    r.frames = frames;
    r.splitWait = true;
    r.waitAfterEnd = true;
    r.chainSimMs = simMs;
    r.chainGpuMs = gpuMs;
    r.periodNs = 13'888'889;  // 72 Hz
    r.each = [renderMs](int k, int& work) {
        work = renderMs;
        if (k == 100) fg::trace::live(3);  // (a live change, 1 to 3: the next 64 frames dumped)
        return true;
    };
    return r;
}

// A game whose CPU waits for its own GPU work (AC EVO's pattern of threads: the pacer waits after the rendering thread's
// end; 8 ms of the game's CPU after the wait, 7 ms on the rendering thread, 15 ms of GPU) at 72 Hz 2x, with one GPU frame
// in flight (the CPU waits for the frame before's) and with two (for the one before that). The trace names the chain:
// with one in flight the frame before's GPU done about its CPU's 8 ms before this xrBeginFrame, 0 frames in flight at
// it; with two, 1 in flight and the begin before the frame before's GPU end. Control: the two chains told apart by that
// one figure. The key at 0 at the start: nothing hooked, no line.
void frame_trace() {
    fg::trace::set_launch_value(1);
    const Seen chain = play(trace_run(8, 15, 7, 420));
    fg::trace::set_launch_value(1);
    const Seen chain2 = play(trace_run(8, 15, 7, 900, 2));
    // The CSV: a row a second beside the log, also with frame generation switched off live.
    fg::trace::set_launch_value(1);
    Run offLive = trace_run(8, 15, 7, 360);
    offLive.framegenOffAt = 150;
    const Seen fgOff = play(offLive);
    const std::string csv = read_text(fg::trace::csv_path());
    int rows = 0, offRows = 0, offKnown = 0;
    for (size_t at = csv.find('\n'); at != std::string::npos && at + 1 < csv.size(); at = csv.find('\n', at + 1)) {
        const std::string row = csv.substr(at + 1, csv.find('\n', at + 1) - at - 1);
        if (row.empty() || row[0] == '#' || row.rfind("time,", 0) == 0) continue;
        ++rows;
        if (row.find(",off,") != std::string::npos) {
            ++offRows;
            // (wait_to_begin_ms is the 14th column: time,state,seconds,fps,new,again,held,held,framegen,picture,mode,
            // state_changed,frames,)
            size_t c = 0;
            for (int i = 0; i < 13 && c != std::string::npos; ++i) c = row.find(',', c + 1);
            offKnown += c != std::string::npos && c + 1 < row.size() && row[c + 1] != ',';
        }
    }
    gate("frame_trace_csv",
         !fgOff.errors && csv.find("\ntime,state,seconds,game_fps,") != std::string::npos && rows >= 10 &&
             offRows >= 3 && offKnown >= 3 && csv.find(",changed,") != std::string::npos,
         "the CSV " + std::string(csv.empty() ? "empty" : "written") + ": " + n(rows) + " rows, " + n(offRows) +
             " of them with frame generation off live (" + n(offKnown) +
             " with the wait-to-begin known), the switch's row " +
             std::string(csv.find(",changed,") != std::string::npos ? "marked changed" : "not marked"));
    fg::trace::set_launch_value(0);
    const Seen off = play(trace_run(8, 15, 7, 60));
    const auto mean = [](const Seen& x, const char* what) { return mean_of(trace_values(x.log, what)); };
    const double prev1 = mean(chain, "the frame before's GPU done to this begin "),
                 prev2 = mean(chain2, "the frame before's GPU done to this begin "),
                 flight1 = mean(chain, "its frames in flight at its begin "),
                 flight2 = mean(chain2, "its frames in flight at its begin "),
                 endToWait = mean(chain, "end to next wait "), waitBegin = mean(chain, "wait return to begin call "),
                 waitSubmit = mean(chain, "wait return to first submit "),
                 gpuAfter = mean(chain, " after the end call (");
    const int lines = count_of(chain.log, "framegen paced d3d12: frame trace, "),
              dumped = count_of(chain.log, "framegen paced d3d12: frame trace dump: "),
              noPresent = count_of(chain.log, "DXGI's Present not hooked (framegen_paced_d3d12_frame_trace=2");
    std::printf(
        "framegen_paced_d3d12_hookup frame trace: one GPU frame in flight, a second's fps / held in begin ms: "
        "%s\n",
        seconds_of(chain.log).c_str());
    std::printf(
        "framegen_paced_d3d12_hookup frame trace: two GPU frames in flight, a second's fps / held in begin ms: "
        "%s\n",
        seconds_of(chain2.log).c_str());
    gate("frame_trace_chain",
         !chain.errors && lines >= 5 && prev1 > 6 && prev1 < 12 && endToWait >= 0 && endToWait < 3 && waitSubmit >= 0 &&
             count_of(chain.log, "frame trace: hooked: the game queue") == 1 && dumped == 64 && noPresent == 1,
         "one GPU frame in flight: the frame before's GPU done to this begin " + std::to_string(prev1).substr(0, 5) +
             " ms (its CPU's 8), end to next wait " + std::to_string(endToWait).substr(0, 5) +
             ", wait return to begin " + std::to_string(waitBegin).substr(0, 5) + ", to its first submit " +
             std::to_string(waitSubmit).substr(0, 5) + ", its GPU done " + std::to_string(gpuAfter).substr(0, 5) +
             " ms after the end call; " + n(lines) + " lines, " + n(dumped) +
             " frames dumped after a live 1 to 3, DXGI's Present not hooked at 1 (" + n(noPresent) + ")");
    gate("frame_trace_in_flight", flight1 >= 0 && flight1 < 0.3 && flight2 > 0.7 && flight2 < 1.3,
         "the game's frames in flight at its xrBeginFrame: " + std::to_string(flight1).substr(0, 4) +
             " with one GPU frame in flight, " + std::to_string(flight2).substr(0, 4) + " with two");
    control("frame_trace_chain", std::fabs(prev1 - prev2) > 4,
            "the frame before's GPU done to this begin, one in flight " + std::to_string(prev1).substr(0, 5) +
                " ms, two " + std::to_string(prev2).substr(0, 5) +
                " ms (a trace that can't tell the chains apart would give the same)");
    gate("frame_trace_off", !off.errors && count_of(off.log, "framegen paced d3d12: frame trace") == 0,
         "the key at 0 at the start: trace lines " + n(count_of(off.log, "framegen paced d3d12: frame trace")));
    std::fflush(stdout);
}

// The trace's sessions and queues (frame_trace.cpp): a second queue submitting first after each wait gets no Signal and
// is counted apart, the GPU start still the game's queue's; the binding queue the counting wrapper (its own vtable, every
// run above) and then the game's own (another vtable, a second entry); the session ended and begun again, the trace on
// afterwards; a session the runtime refuses: no trace started.
void frame_trace_sessions() {
    const auto mean = [](const Seen& x, const char* what) { return mean_of(trace_values(x.log, what)); };
    fg::trace::set_launch_value(1);
    Run first = trace_run(8, 15, 7, 240);
    first.otherQueueFirst = true;
    const Seen a = play(first);
    const double lag = mean(a, "its queue "),
                 elsewhereFirst = mean(a, "first submissions not on the game's direct queue ");
    gate("frame_trace_other_queue",
         !a.errors && lag >= 0 && lag < 3 && elsewhereFirst > 20 &&
             mean(a, "the frame before's GPU done to this begin ") > 6,
         "a second queue first after each wait: the game's queue reached " + std::to_string(lag).substr(0, 5) +
             " ms after its first submit, first submissions elsewhere " + std::to_string(elsewhereFirst).substr(0, 5) +
             " a second, the frame before's GPU done to this begin " +
             std::to_string(mean(a, "the frame before's GPU done to this begin ")).substr(0, 5) + " ms");
    fg::trace::set_launch_value(1);
    Run raw = trace_run(8, 15, 7, 240);
    raw.rawBinding = true;
    const Seen b = play(raw);
    gate(
        "frame_trace_raw_binding",
        !b.errors && count_of(b.log, "frame trace, ") >= 4 && mean(b, "the frame before's GPU done to this begin ") > 6,
        "a second session on the game's own queue (another vtable than the wrapper's): " +
            n(count_of(b.log, "frame trace, ")) + " lines, the frame before's GPU done to this begin " +
            std::to_string(mean(b, "the frame before's GPU done to this begin ")).substr(0, 5) + " ms");
    fg::trace::set_launch_value(1);
    Run again = trace_run(8, 15, 7, 360);
    again.restartAt = 120;
    again.splitWait = false;  // (the harness's waiting thread ends with a wait the ended session refuses)
    const Seen c = play(again);
    const size_t at = c.log.find("frame trace: the session's end");
    const int after = at == std::string::npos ? 0 : count_of(c.log.substr(at), "framegen paced d3d12: frame trace, ");
    gate("frame_trace_restart", !c.errors && at != std::string::npos && after >= 3,
         "the session ended and begun again: per-second lines after its end " + n(after));
    fg::trace::set_launch_value(1);
    Run refused = trace_run(8, 15, 7, 20);
    refused.refuseOurQueue = true;
    const Seen d = play(refused);
    gate("frame_trace_refused", count_of(d.log, "frame trace: hooked") == 0,
         "a session the runtime refuses: the trace started " + n(count_of(d.log, "frame trace: hooked")) + " times");
    // Two wrapped queues: a compute queue's wrapper (the counting wrapper's vtable) submits first after each wait, passing
    // on to its real queue; the direct queue is still the one under the game's binding.
    fg::trace::set_launch_value(1);
    Run two = trace_run(8, 15, 7, 120);
    two.computeWrappedFirst = true;
    const Seen e = play(two);
    char expected[160];
    std::snprintf(expected, sizeof(expected), "the game's queue %p passes on to %p", static_cast<void*>(counting),
                  static_cast<void*>(gameQueue.Get()));
    gate("frame_trace_two_wrapped", !e.errors && count_of(e.log, expected) == 1,
         std::string("a compute queue's wrapper submitting first: \"") + expected + "\" said " +
             n(count_of(e.log, expected)) + ", any other \"passes on\" " +
             n(count_of(e.log, "passes on to") - count_of(e.log, expected)));
    // An object given a copy of a vtable we patched (a wrapper built from one): every submission reaches its original.
    {
        CountingQueue copy(gameQueue.Get());
        void** const table = *reinterpret_cast<void***>(&copy);
        void* copied[19];  // (ID3D12CommandQueue's 19 methods)
        std::memcpy(copied, table, sizeof(copied));
        *reinterpret_cast<void***>(&copy) = copied;
        fg::trace::set_recording_for_tests(true);
        ComPtr<ID3D12CommandAllocator> al;
        ComPtr<ID3D12GraphicsCommandList> li;
        device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&li));
        li->Close();
        ID3D12CommandList* lists[] = {li.Get()};
        for (int i = 0; i < 50; ++i) copy.ExecuteCommandLists(1, lists);
        fg::trace::set_recording_for_tests(false);
        // (the copied slot is our hook's: the trace hooked the counting wrapper's vtable in the runs above)
        const bool ours = fg::trace::execute_slot_for_tests(reinterpret_cast<ID3D12CommandQueue*>(&copy)) ==
                          fg::trace::execute_slot_for_tests(counting);
        const bool done = wait_queue(gameQueue.Get());
        *reinterpret_cast<void***>(&copy) = table;
        gate("frame_trace_copied_vtable", ours && copy.executes == 50 && done,
             "50 submissions through an object with a copied vtable (its slot our hook's " + n(ours) +
                 "): " + n(copy.executes) + " reached its original, the queue went on " + n(done));
    }
    fg::trace::set_launch_value(0);
    std::fflush(stdout);
}

// The trace without the paced engine (trace_wrap.cpp, a baseline: framegen=0, qvfr_off_test=1): the key at 0 leaves the
// calls as they were; a session the engine runs isn't traced a second time; a session it refuses (the runtime takes no
// other queue than the game's) goes to the runtime as the game made it, traced: CSV rows "passed through" with the
// game's numbers, nothing composed or generated by us; destroyed and made again, traced again.
void frame_trace_passthrough() {
    const std::wstring ini = std::wstring(_wgetenv(L"TEMP")) + L"\\trace_wrap.ini";
    WritePrivateProfileStringW(L"experiment", L"framegen_paced_d3d12_frame_trace", L"0", ini.c_str());
    Dispatch zero = runtime;
    fg::trace::wrap_trace_only(zero, ini.c_str());
    gate("trace_wrap_key0",
         zero.WaitFrame == runtime.WaitFrame && zero.BeginFrame == runtime.BeginFrame &&
             zero.EndFrame == runtime.EndFrame && zero.CreateSession == runtime.CreateSession,
         "the key at 0: the calls as they were");
    WritePrivateProfileStringW(L"experiment", L"framegen_paced_d3d12_frame_trace", L"1", ini.c_str());
    const Dispatch below = runtime;
    Dispatch traced = runtime;
    fg::trace::wrap_trace_only(traced, ini.c_str());
    runtime = traced;
    fg::trace::set_launch_value(1);
    const Seen engine = play(trace_run(8, 15, 7, 120));  // (the engine's session)
    Run pass = trace_run(8, 15, 7, 240);
    pass.rawBinding = pass.refuseOurQueue = pass.passThrough = true;
    const size_t csvFrom = read_text(fg::trace::csv_path()).size();
    const Seen a = play(pass);
    const Seen b = play(pass);  // (destroyed and made again)
    runtime = below;
    fg::trace::set_launch_value(0);
    const std::string csv = read_text(fg::trace::csv_path()).substr(csvFrom);
    int rows = 0, known = 0;
    for (size_t at = csv.find("passed through,"); at != std::string::npos; at = csv.find("passed through,", at + 1)) {
        ++rows;
        size_t c = at;  // (wait_to_begin_ms: the 13th comma after the state's)
        for (int i = 0; i < 12 && c != std::string::npos; ++i) c = csv.find(',', c + 1);
        known += c != std::string::npos && csv[c + 1] != ',';
    }
    gate("trace_wrap_engine_session",
         !engine.errors && count_of(engine.log, "this session is the game's own") == 0 &&
             count_of(engine.log, "framegen paced d3d12: frame trace, ") >= 2,
         "the engine's session: traced by the engine (" +
             n(count_of(engine.log, "framegen paced d3d12: frame trace, ")) + " lines), the wrap silent (" +
             n(count_of(engine.log, "this session is the game's own")) + ")");
    gate("trace_wrap_passthrough",
         !a.errors && !b.errors && count_of(a.log, "this session is the game's own") == 1 &&
             count_of(b.log, "this session is the game's own") == 1 && rows >= 8 && known >= 6 &&
             count_of(a.log, "framegen paced d3d12: each frame twice") == 0 && a.shown.size() <= (size_t)a.frames + 2,
         "a session the engine refused, twice: traced each time, " + n(rows) + " CSV rows passed through (" + n(known) +
             " with the wait-to-begin), the runtime shown " + n((int)a.shown.size()) + " pictures for the game's " +
             n(a.frames) + " frames (none of ours)");
}

// The overlay's total: the new pictures the headset got. Generated ones count, a repeat (a copy) does not.
void overlay() {
    Run r;
    r.frames = 60;
    r.osdFrom = 20;
    r.osdTo = 50;
    const Seen s = play(r);
    Run c = r;
    c.warps = false;
    const Seen k = play(c);
    const double moved = s.osdReal > 0 ? s.osdTotal / s.osdReal : 0,
                 copies = k.osdReal > 0 ? k.osdTotal / k.osdReal : 0;
    const auto text = [](const Seen& x) {
        return "real " + std::to_string(x.osdReal).substr(0, 5) + "/s, total " +
               std::to_string(x.osdTotal).substr(0, 5) + "/s";
    };
    gate("overlay", s.osdRead && k.osdRead && moved > 1.7 && moved < 2.3 && copies > 0.8 && copies < 1.25,
         "generated pictures: " + text(s) + "; copies: " + text(k));
    Run d = c;
    d.faults.osdCountsRepeats = true;
    const Seen o = play(d);
    control("overlay", o.osdReal > 0 && o.osdTotal / o.osdReal > 1.7,
            "repeats counted as generated: copies " + text(o));
}

// framegen_mode switched live between extrapolate and interpolate every 20 frames while 2x runs: no gap, no step
// back, no frame left out, the mode's line each time.
void switch_live() {
    Run r;
    r.frames = 100;
    r.switchEvery = 20;
    const Seen s = play(r);
    const Bars b = bars(s);
    // At a switch the frames on either side are due one or three slots apart, not two: the shared move_on
    // (framegen_paced/pace.h) clamps their share to 0.7 of the plan there, a picture off the half step (counted apart).
    int around = 0, offAtSwitch = 0;
    for (const int64_t at : s.switchNs) {
        const Bars w = bars(s, at, at + 12 * kPeriod, 0);
        around += w.repeats;
        offAtSwitch += w.other;
    }
    const int pp = count_of(s.log, "warped, picture perfect"), ll = count_of(s.log, "warped, lowest latency");
    gate("switch_live",
         !s.errors && !s.debug && b.moved > 0 && b.other == offAtSwitch && offAtSwitch <= (int)s.switchNs.size() &&
             !b.back && !b.skipped && around <= 2 && pp >= 2 && ll >= 2,
         n((int64_t)s.switchNs.size()) + " switches: " + b.text() + "; repeated near a switch " + n(around) +
             ", off the half step near a switch " + n(offAtSwitch) + " (elsewhere " + n(b.other - offAtSwitch) +
             "); lines picture perfect " + n(pp) + ", lowest latency " + n(ll));
    Run c = r;
    c.faults.switchHoldsGame = true;
    const Seen k = play(c);
    int kAround = 0;
    for (const int64_t at : k.switchNs) kAround += bars(k, at, at + 12 * kPeriod, 0).repeats;
    control("switch_live", kAround > 2, "the game held at each switch: repeated near a switch " + n(kAround));
}

// The presenter keeps its frame for two of the game's frames (alive, takes none new): after it the newest frame moved
// on by its share again, nothing back, nothing elsewhere.
void held_two_frames() {
    Run r;
    r.frames = 60;
    r.holdAt = 30;
    r.holdMs = (int)(4 * kPeriod / 1'000'000);
    const Seen s = play(r);
    const Bars after = bars(s, s.holdNs + (4 + 4) * kPeriod, 0, 0);
    gate("held_two_frames",
         !s.errors && !s.debug && after.moved * 10 >= after.refreshes * 4 && !after.other && !after.back,
         "the presenter held 80 ms: after it " + after.text() + "; " + engine_line(s));
    Run c = r;
    c.faults.fractionTwice = true;
    const Bars ca = bars(play(c), 0, 0, 0);
    control("held_two_frames", !(ca.moved * 10 >= ca.refreshes * 4 && !ca.other), "moved a whole step: " + ca.text());
}

// Our queue held 6 s (a GPU busy past every wait's limit: the fake runtime's 5 s, the engine's 3 s): no allocator reset
// under a list still running, anywhere (the debug layer would say so, then remove the device), the fake runtime's
// read-backs given up and counted, pictures moving again after it.
void held_queue() {
    Run r;
    r.frames = 70;
    r.holdQueueAt = 20;
    r.holdQueueMs = 6000;
    const Seen s = play(r);
    const Bars after = bars(s, s.holdQueueNs + 7'000'000'000, 0, 0);
    gate("held_queue", !s.debug && !s.chainErrors && s.readTimeouts > 0 && after.moved > 0 && !after.back,
         "our queue held 6 s: debug layer " + n(s.debug) + ", read-backs given up " + n(s.readTimeouts) + ", errors " +
             n(s.errors) + "; after it " + after.text());
    // Known gap, observed and not gated: the eyes' swapchain made again during the hold doesn't reach bury()'s put-off
    // path yet (the frames still hold the old chain until our queue moves again), so the put-off rule has no scene of
    // its own; its planted defect is destroyAfterTimeout. Under the hold the debug layer also shows the game handed a
    // stand-in our queue still uses (the designed hand-out past the wait's limit, counted in the second's line).
    Run rm = r;
    rm.resizeAt = 22;
    rm.noReadBack = true;
    const Seen m = play(rm);
    std::printf(
        "framegen_paced_d3d12_hookup observe held_queue_remake (known gap): the eyes' swapchain made again "
        "during the hold: destroyed while our copy into it was pending %llu, put off %llu, debug layer %d\n",
        (unsigned long long)m.destroyedCopying, (unsigned long long)m.putOff, m.debug);
}

// The old harness would reset after a timed-out wait. A real timeout now exits at the guard in reset_control.
void held_queue_control() {
    controlStart = std::chrono::steady_clock::now();
    Run r;
    r.warps = false;  // A slow first warp can time out the texel read before the planted hold at frame 20.
    r.frames = 40;
    r.holdQueueAt = 20;
    r.holdQueueMs = 6000;
    r.harnessResets = true;
    play(r);
    control("held_queue", false, "the expected timed-out texel read was not observed");
}

// Each scene within a time limit: a hang ends in a CHECK line and the program, not in ctest's limit.
// SQVFR_HOOKUP_PART (ctest sets it, one entry a part): the scenes of that part (kScenes), unset all; the warm-up always.
void within(const char* scene, int seconds, void (*run)(), const char* scenePart = "") {
    const bool warm = std::strcmp(scene, "warm_up") == 0;
    char part[32] = {};
    if (!warm && GetEnvironmentVariableA("SQVFR_HOOKUP_PART", part, sizeof(part)) && std::strcmp(part, scenePart) != 0)
        return;
    char only[256] = {};  // SQVFR_HOOKUP_ONLY=<scene>[,<scene>...]: those scenes alone (and the warm-up)
    if (GetEnvironmentVariableA("SQVFR_HOOKUP_ONLY", only, sizeof(only)) && !warm) {
        const std::string list = "," + std::string(only) + ",";
        if (list.find("," + std::string(scene) + ",") == std::string::npos) return;
    }
    if (!warm) ++scenesRan;
    const auto from = std::chrono::steady_clock::now();
    std::atomic<bool> done{false};
    std::thread t([&] {
        run();
        done = true;
    });
    for (int i = 0; i < seconds * 10 && !done; ++i) Sleep(100);
    if (!done) {
        std::printf("framegen_paced_d3d12_hookup gate %s: hung past %d s -> CHECK\n", scene, seconds);
        std::fflush(stdout);
        ExitProcess(1);
    }
    t.join();
    std::printf("framegen_paced_d3d12_hookup scene %s: %.1f s\n", scene,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count());
}

// A first session that makes the warp (its shaders compiled once a process) and is not judged.
void warm_up() {
    Run r;
    r.frames = 10;
    const Seen s = play(r);
    for (const char* key : {"the warp's shaders compiled in", "the warp made on a thread of its own in"}) {  // the split
        const size_t at = s.log.find(key);
        if (at != std::string::npos) std::printf("  log: %s\n", s.log.substr(at, s.log.find('\n', at) - at).c_str());
    }
}

// After any exception in the picture, pictures are off for the session and the game goes on.
void fault_in_the_mod() {
    Run r;
    r.frames = 140;
    r.crashAt = 30;
    const Seen s = play(r);
    const Bars after = bars(s, s.crashNs + 4 * kPeriod, 0, 0);
    gate("fault_in_the_mod",
         s.frames == r.frames && !s.errors && s.broken && s.frameMaxAfterCrashNs < 1'000'000'000 && !after.moved &&
             after.drawn > 0 && count_of(s.log, "ERROR: an exception in the picture") > 0 &&
             s.blockAtEnd == fg::Block::Broken && count_of(s.log, "the generated pictures could not be made") > 0,
         "an access violation in the mod's view call at frame 30: frames " + n(s.frames) + " of " + n(r.frames) +
             ", the longest after it " + n(s.frameMaxAfterCrashNs / 1'000'000) + " ms, the picture's lock left held " +
             n(s.lockHeld) + ", the game at its own rate " + n(s.blockAtEnd == fg::Block::Broken) + ", after it " +
             after.text());
    // The control: the picture taken again after the fault, as if nothing had happened.
    Run c = r;
    c.faults.ignoreBroken = true;
    const Seen k = play(c);
    const Bars ka = bars(k, k.crashNs + 4 * kPeriod, 0, 0);
    control("fault_in_the_mod", ka.moved > 0, "the picture taken again after the fault: moved on after it " + n(ka.moved));
}

// Every scene once, with its limit and its part: ctest runs one entry a part (CMakeLists.txt's SIM_QVFR_HOOKUP_PARTS),
// each under 200 s of ctest's 300 on WARP. A part's scenes run in this order.
struct Scene {
    const char* name;
    int seconds;
    void (*run)();
    const char* part;
};
const Scene kScenes[] = {
    {"bars_rule", 10, bars_rule, "rest_a"},
    {"own_rate", 120, own_rate, "rest_a"},
    {"automatic", 300, automatic, "automatic_a"},
    {"automatic_refresh", 420, automatic_refresh, "automatic_b"},
    {"automatic_split", 240, automatic_split, "automatic_c"},
    {"frame_trace", 240, frame_trace, "trace"},
    {"frame_trace_sessions", 240, frame_trace_sessions, "trace"},
    {"frame_trace_passthrough", 240, frame_trace_passthrough, "trace"},
    {"overlay", 90, overlay, "rest_a"},
    {"switch_live", 90, switch_live, "rest_a"},
    {"held_two_frames", 90, held_two_frames, "rest_a"},
    {"held_two_frames_pp", 90, pp<held_two_frames>, "rest_a"},
    // Picture Perfect (framegen_mode=interpolate) through the scenes whose picture or pacing the mode changes.
    {"off_and_on_live_pp", 90, pp<off_and_on>, "rest_a"},
    {"size_live_pp", 90, pp<size_live>, "rest_a"},
    {"memory_short_moving_pp", 90, pp<memory_short_moving>, "rest_b"},
    {"session_end_pending_pp", 60, pp<end_with_copies_pending>, "rest_b"},
    {"late_frame_pp", 90, pp<late_frame>, "rest_b"},
    {"maker_retry_pp", 90, pp<maker_retry>, "rest_b"},
    {"ended_and_begun_pp", 120, pp<ended_and_begun>, "rest_b"},
    {"live_sizes_pp", 90, pp<live_sizes>, "rest_b"},
    {"moved_on", 120, moving, "rest_b"},
    {"picture_perfect", 90, picture_perfect, "rest_b"},
    {"off_and_on_live", 90, off_and_on, "rest_c"},
    {"size_live", 90, size_live, "rest_c"},
    {"memory_short_moving", 90, memory_short_moving, "rest_c"},
    {"session_end_pending", 60, end_with_copies_pending, "rest_c"},
    {"late_frame", 90, late_frame, "rest_c"},
    {"maker_hangs", 90, maker_hangs, "rest_c"},
    {"maker_retry", 90, maker_retry, "rest_c"},
    {"ended_and_begun", 120, ended_and_begun, "rest_c"},
    {"end_deadline", 150, end_deadline, "rest_d"},
    {"runtime_calls_marked", 90, runtime_calls_marked, "rest_d"},
    {"live_sizes", 90, live_sizes, "rest_d"},
    {"fault_in_the_mod", 120, fault_in_the_mod, "rest_d"},
    {"held_queue", 240, held_queue, "rest_d"},
    {"held_queue_control", 120, held_queue_control, "held_control"},  // (last: exits at the reset guard)
};

// SQVFR_HOOKUP_CHECK_PARTS=<part>,<part>...: ctest's entries cover every scene once (no device): each scene's part is
// one entry, each entry has a scene, no entry twice, no scene name twice.
bool parts_cover(const std::string& list, std::string& why) {
    std::vector<std::string> parts;
    for (size_t at = 0; at <= list.size();) {
        const size_t end = std::min(list.find(',', at), list.size());
        if (end > at) parts.push_back(list.substr(at, end - at));
        at = end + 1;
    }
    for (size_t i = 0; i < parts.size(); ++i)
        for (size_t j = i + 1; j < parts.size(); ++j)
            if (parts[i] == parts[j]) {
                why = "the entry " + parts[i] + " twice";
                return false;
            }
    for (const std::string& p : parts) {
        bool used = false;
        for (const Scene& sc : kScenes) used = used || p == sc.part;
        if (!used) {
            why = "the entry " + p + " has no scene";
            return false;
        }
    }
    for (const Scene& sc : kScenes) {
        bool in = false;
        for (const std::string& p : parts) in = in || p == sc.part;
        if (!in) {
            why = std::string("the scene ") + sc.name + " in no entry (its part " + sc.part + ")";
            return false;
        }
        for (const Scene& other : kScenes)
            if (&other != &sc && std::strcmp(other.name, sc.name) == 0) {
                why = std::string("the scene ") + sc.name + " twice";
                return false;
            }
    }
    return true;
}
int check_parts(const std::string& list) {
    ReadOrder order{4, 0, 8, 8, 0, 0};
    ReadOrder early{4, 0, 8, 9, 0, 0};
    early.submitted(5, 9, 10);  // The binding signal was already queued when the hold began.
    order.submitted(5, 9, 10);
    const bool ordered = order.matches(5, 10, 8);
    const bool stale = !early.matches(5, 10, 8) && !order.matches(4, 8, 7) && !order.matches(5, 10, 9);
    order.submitted(6, 11, 12);
    const bool unrelated = !order.matches(6, 12, 10) && order.matches(5, 10, 8);
    std::printf("framegen_paced_d3d12_hookup gate read_order: first post-arm read -> %s\n",
                ordered ? "PASS" : "CHECK");
    std::printf("framegen_paced_d3d12_hookup gate read_order control: pre-arm, signalled, later read -> %s\n",
                stale && unrelated ? "FAIL as it must" : "CHECK");
    ReadGuard guard;
    unsigned resets = 0;
    const auto reset = [&] {
        ++resets;
        return S_OK;
    };
    const bool complete = guard.attempt(9, 9, reset) == ReadReset::Done &&
                          guard.attempt(10, 9, reset) == ReadReset::Done && resets == 2 && guard.succeeded == 2;
    unsigned calls = 0;
    const auto spy = [&] {
        ++calls;
        return E_FAIL;
    };
    const auto blocked = guard.attempt(8, 9, spy);
    const bool intercepted = guard.intercepted(blocked, calls);
    // A defect calls through despite reporting a block. The same evidence check must reject it.
    spy();
    const bool bypass = calls == 1 && !guard.intercepted(blocked, calls);
    const bool failed = guard.attempt(UINT64_MAX, 9, spy) == ReadReset::Failed && calls == 1 &&
                        guard.attempt(9, 9, spy) == ReadReset::Failed && calls == 2 && guard.succeeded == 2 &&
                        guard.blocked == 1;
    std::printf("framegen_paced_d3d12_hookup gate reset_guard: complete, past, pending -> %s\n",
                complete && intercepted ? "PASS" : "CHECK");
    std::printf("framegen_paced_d3d12_hookup gate reset_guard control: removal, failed reset, bypass -> %s\n",
                failed && bypass ? "FAIL as it must" : "CHECK");
    const bool waits = fence_wait_result(S_OK, WAIT_TIMEOUT, 8, 9) == FenceWait::TimedOut &&
                       fence_wait_result(S_OK, WAIT_TIMEOUT, 9, 9) == FenceWait::Complete &&
                       fence_wait_result(S_OK, WAIT_OBJECT_0, 9, 9) == FenceWait::Complete;
    const bool rejected = fence_wait_result(E_FAIL, WAIT_TIMEOUT, 8, 9) == FenceWait::Failed &&
                          fence_wait_result(S_OK, WAIT_FAILED, 9, 9) == FenceWait::Failed &&
                          fence_wait_result(S_OK, WAIT_OBJECT_0, 8, 9) == FenceWait::Failed &&
                          fence_wait_result(S_OK, WAIT_TIMEOUT, UINT64_MAX, 9) == FenceWait::Failed;
    std::printf("framegen_paced_d3d12_hookup gate read_wait: only an outstanding timeout counts -> %s\n",
                waits ? "PASS" : "CHECK");
    std::printf("framegen_paced_d3d12_hookup gate read_wait control: failed setup, wait, stale wake, removal -> %s\n",
                rejected ? "FAIL as it must" : "CHECK");
    std::string why;
    const bool ok = parts_cover(list, why);
    std::printf("framegen_paced_d3d12_hookup gate parts: %zu scenes, entries %s -> %s\n", std::size(kScenes),
                list.c_str(), ok ? "PASS" : ("CHECK (" + why + ")").c_str());
    // The control: the list without its last entry leaves that entry's scenes in none.
    const std::string cut = list.substr(0, list.rfind(','));
    std::string cutWhy;
    const bool caught = !parts_cover(cut, cutWhy);
    std::printf("framegen_paced_d3d12_hookup gate parts control: the last entry left out: %s -> %s\n", cutWhy.c_str(),
                caught ? "FAIL as it must" : "CHECK (the control didn't fail)");
    const bool ordering = ordered && stale && unrelated;
    return ok && caught && waits && rejected && complete && intercepted && failed && bypass && ordering ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (char list[512] = {}; GetEnvironmentVariableA("SQVFR_HOOKUP_CHECK_PARTS", list, sizeof(list)))
        return check_parts(list);
    timeBeginPeriod(1);
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        check(false, "a WARP device");
        return test_result();
    }
    std::printf("debug layer: %s\n", debug ? "on" : "not installed (the barrier checks can't see)");
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gameQueue));
    counting = new CountingQueue(gameQueue.Get());
    experiment.framegen = experiment.views4 = experiment.views4Compose = experiment.cpuSettings = true;
    mod = new Mod;
    game = mod;
    logStart = read_text(simqvfr::log_file()).size();
    runtime = fake_dispatch();
    LiveSettings on;
    on.fgOn = true;
    fg::wrap_dispatch(runtime, on);
    within("warm_up", 60, warm_up);
    for (const Scene& sc : kScenes) within(sc.name, sc.seconds, sc.run, sc.part);
    char part[32] = {};
    GetEnvironmentVariableA("SQVFR_HOOKUP_PART", part, sizeof(part));
    std::printf("framegen_paced_d3d12_hookup: %d scenes ran (part %s)\n", scenesRan, part[0] ? part : "all");
    check(scenesRan > 0, "framegen_paced_d3d12_hookup: at least one scene ran");  // (a run of none is no pass)
    timeEndPeriod(1);
    return test_result();
}
