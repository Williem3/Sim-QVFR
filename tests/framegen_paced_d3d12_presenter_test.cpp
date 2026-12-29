// Offline check of the D3D12 paced frame generator as a whole (layer/framegen_paced_d3d12/) through the calls the layer
// makes to the runtime (hooks.h wrap_dispatch), on a WARP device with the D3D12 debug layer, against a fake runtime in
// real time (framegen_paced_d3d12_fake.h). The "game" clears each frame's stand-in to a colour that tells its number; the
// runtime reads every frame it takes back. Each check below has its control: the same run with the defect it guards
// against planted (engine.h Faults), which must fail. Stage 1a: each frame of the game shown twice.
//
// | Check                                                     | Control that must fail                          |
// | calls in legal order, every refresh after the first has a picture, both runtimes' blocking | the presenter begins before its wait |
// | a slow game queue: still every refresh a picture, none back in time | the probe's rule: no new copy, no picture |
// | waits on alternating threads, 10,000 frames: every record matches | the record shared, unqueued |
// | no stand-in handed out before our copy out of it is done  | the read check removed                          |
// | no hold inside xrWaitSwapchainImage                       | D3D11's hold put back there                     |
// | no Wait ever put on the game's queue                      | D3D11's game_waits                              |
// | released images RENDER_TARGET on our queue (debug layer)  | one barrier left out                            |
// | a runtime stuck in xrWaitFrame: the session ends in 3 s   | the join without a limit                        |
// | a runtime that refuses our queue: today's engine has the session (tests/framegen_paced_d3d12_test.cpp: selection) |
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_picture_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "framegen_paced_d3d12_fake.h"

#include <dxgi1_4.h>
#include <timeapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <thread>

#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/layer.h"
#include "log.h"
#include "test_util.h"

#pragma comment(lib, "winmm.lib")

namespace {

using namespace simqvfr::layer;
namespace fg = simqvfr::layer::framegen_paced_d3d12;

constexpr UINT kW = 64, kH = 32;            // the swapchain: both eyes side by side
constexpr int64_t kPeriod = 20'000'000;     // 50 Hz: WARP draws on the CPU
constexpr int64_t kFastPeriod = 1'000'000;  // the 10,000 frames' run
constexpr int kAlternatingFrames = 10'000;

void gate(const char* rung, bool ok, const std::string& values) {
    std::printf("framegen_paced_d3d12 gate %s: %s -> %s\n", rung, values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, rung);
}
void control(const char* rung, bool failed, const std::string& values) {
    std::printf("framegen_paced_d3d12 gate %s control: %s -> %s\n", rung, values.c_str(),
                failed ? "FAIL as it must" : "PASSED (CHECK: the check can't fail)");
    check(failed, (std::string(rung) + " control").c_str());
}
std::string n(int64_t v) {
    return std::to_string(v);
}

ComPtr<ID3D12Device> device;
ComPtr<ID3D12CommandQueue> gameQueue;  // the real one: the game submits on it directly
CountingQueue* counting = nullptr;     // the engine gets this one in the binding

size_t logStart = 0;
int in_log(const std::string& text) {
    const std::string log = read_text(simqvfr::log_file()).substr(logStart);
    int c = 0;
    for (size_t at = 0; (at = log.find(text, at)) != std::string::npos; at += text.size()) ++c;
    return c;
}

// The debug layer's errors since the last call.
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
            if (errors < 3) std::printf("  debug layer: %s\n", m->pDescription);
            ++errors;
        }
    }
    q->ClearStoredMessages();
    return errors;
}

Dispatch runtime;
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
XrResult XRAPI_CALL fake_proc(XrInstance, const char* name, PFN_xrVoidFunction* f) {
    *f = std::strcmp(name, "xrWaitSwapchainImage") ? nullptr : reinterpret_cast<PFN_xrVoidFunction>(&fake_wait_image);
    return *f ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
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

// What one run is made of.
struct Plan {
    int64_t period = kPeriod;
    Blocks blocks = Blocks::InWait;
    int frames = 120;
    bool readBack = true;
    bool alternating = false;         // xrWaitFrame from two threads by turns, ahead of the frame before's xrEndFrame
    int drawHoldPeriods = 0;          // the game's CPU between its begin and its end, in refreshes (x 10: 25 is 2.5)
    int slowEvery = 0, slowMs = 0;    // the game's queue held up so long, every so many frames
    int stallEvery = 0, stallMs = 0;  // our queue held up by the runtime
    fg::Faults faults;
};

// What one run saw.
struct Seen {
    int errors = 0, violations = 0, chainErrors = 0, debugErrors = 0;
    int refreshes = 0, pictures = 0, blank = 0, back = 0, twice = 0, frames = 0;
    int readBeforeDone = 0, mismatches = 0;
    int64_t imageWaitMaxNs = 0, endSessionNs = 0;
    int gameWaits = 0, gameSignals = 0;
    bool owned = false;
};

class Game {
  public:
    explicit Game(const Plan& p) : plan_(p) {}

    bool start(Seen& seen) {
        XrGraphicsBindingD3D12KHR b{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
        b.device = device.Get();
        b.queue = counting;
        XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
        ci.next = &b;
        ci.systemId = 1;
        if (XR_FAILED(runtime.CreateSession(XR_NULL_HANDLE, &ci, &session_))) return false;
        seen.owned = fg::owns(session_);
        const XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        if (XR_FAILED(runtime.BeginSession(session_, &bi))) return false;
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc.sampleCount = sc.faceCount = sc.mipCount = sc.arraySize = 1;
        sc.width = kW;
        sc.height = kH;
        if (XR_FAILED(runtime.CreateSwapchain(session_, &sc, &chain_))) return false;
        uint32_t count = 0;
        runtime.EnumerateSwapchainImages(chain_, 0, &count, nullptr);
        std::vector<XrSwapchainImageD3D12KHR> im(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        runtime.EnumerateSwapchainImages(chain_, count, &count,
                                         reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data()));
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs_));
        const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (uint32_t i = 0; i < count; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = rtvs_->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)i * step;
            device->CreateRenderTargetView(im[i].texture, nullptr, h);
            targets_.push_back(h);
        }
        for (auto& a : allocs_) device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs_[0].Get(), nullptr, IID_PPV_ARGS(&list_));
        list_->Close();
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slow_));
        views_[0] = views_[1] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        for (int e = 0; e < 2; ++e) {
            views_[e].pose.orientation.w = 1;
            views_[e].subImage.swapchain = chain_;
            views_[e].subImage.imageRect = {{(int32_t)(e * kW / 2), 0}, {(int32_t)(kW / 2), (int32_t)kH}};
        }
        layer_.space = (XrSpace)(uintptr_t)0x61;
        layer_.viewCount = 2;
        layer_.views = views_;
        return true;
    }

    // One frame of the game: its record (from xrWaitFrame, maybe on another thread), then begin, draw, end.
    void frame(const XrFrameState& state, Seen& seen) {
        if (XR_FAILED(runtime.BeginFrame(session_, nullptr))) {
            ++seen.errors;
            return;
        }
        if (began_) began_();
        uint32_t index = 0;
        if (XR_FAILED(runtime.AcquireSwapchainImage(chain_, nullptr, &index))) {
            ++seen.errors;
            return;
        }
        const XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
        const auto from = std::chrono::steady_clock::now();
        runtime.WaitSwapchainImage(chain_, &wi);
        seen.imageWaitMaxNs = std::max<int64_t>(seen.imageWaitMaxNs, (std::chrono::steady_clock::now() - from).count());
        seen.readBeforeDone += !fg::stand_in_read_done(chain_, index);
        draw(index, seen);
        runtime.ReleaseSwapchainImage(chain_, nullptr);
        if (plan_.drawHoldPeriods) Sleep((DWORD)(plan_.period * plan_.drawHoldPeriods / 10 / 1'000'000));
        const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer_)};
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = state.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        ei.layerCount = 1;
        ei.layers = layers;
        if (XR_FAILED(runtime.EndFrame(session_, &ei))) ++seen.errors;
        ++seen.frames;
    }

    void end(Seen& seen) {
        const auto from = std::chrono::steady_clock::now();
        runtime.EndSession(session_);
        seen.endSessionNs = (std::chrono::steady_clock::now() - from).count();
        wait_value(fence_.Get(), value_);
        runtime.DestroySwapchain(chain_);
        runtime.DestroySession(session_);
    }

    XrSession session() const { return session_; }
    std::function<void()> began_;  // after each xrBeginFrame (the alternating waits start the next one)
    int number = 0;

  private:
    // The stand-in cleared to the frame's colour on the game's own queue (never through the engine's binding).
    void draw(uint32_t index, Seen& seen) {
        const int slot = number % 3;
        wait_value(fence_.Get(), allocValue_[slot]);
        allocs_[slot]->Reset();
        list_->Reset(allocs_[slot].Get(), nullptr);
        const float red = (float)(number % 250 + 1) / 255.0f;
        const float colour[4] = {red, 0.5f, 0.25f, 1};
        list_->ClearRenderTargetView(targets_[index], colour, 0, nullptr);
        list_->Close();
        ID3D12CommandList* lists[] = {list_.Get()};
        if (plan_.slowEvery && number % plan_.slowEvery == plan_.slowEvery - 1) {
            gameQueue->Wait(slow_.Get(), ++slowValue_);  // the game's own long pass, on its own queue
            ComPtr<ID3D12Fence> f = slow_;
            const uint64_t v = slowValue_;
            const int ms = plan_.slowMs;
            std::thread([f, v, ms] {
                Sleep((DWORD)ms);
                f->Signal(v);
            }).detach();
        }
        gameQueue->ExecuteCommandLists(1, lists);
        gameQueue->Signal(fence_.Get(), ++value_);
        allocValue_[slot] = value_;
        ++number;
        (void)seen;
    }

    Plan plan_;
    XrSession session_ = XR_NULL_HANDLE;
    XrSwapchain chain_ = XR_NULL_HANDLE;
    ComPtr<ID3D12DescriptorHeap> rtvs_;
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> targets_;
    ComPtr<ID3D12CommandAllocator> allocs_[3];
    uint64_t allocValue_[3] = {};
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> fence_, slow_;
    uint64_t value_ = 0, slowValue_ = 0;
    XrCompositionLayerProjectionView views_[2];
    XrCompositionLayerProjection layer_{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
};

// What the runtime was shown, from the first picture on.
void judge(Seen& seen) {
    std::lock_guard lock(fakeXr->m);
    int last = -1, run = 0;
    bool pictured = false;
    for (const FakeXr12::Shown& s : fakeXr->shown) {
        ++seen.refreshes;
        if (s.layers) pictured = true;
        if (!pictured) continue;
        if (!s.layers) {
            ++seen.blank;
            continue;
        }
        ++seen.pictures;
        if (s.red < 0) continue;
        if (s.red == last) {
            ++run;
            continue;
        }
        // red counts 1..250 and starts again: back in time is a step down that is not the wrap.
        if (last >= 0 && s.red < last && !(last > 200 && s.red < 50)) ++seen.back;
        seen.twice += run == 2;
        last = s.red;
        run = 1;
    }
}

Seen play(const Plan& p) {
    fakeXr = new FakeXr12(p.period, p.blocks);  // left behind if the runtime is left stuck
    fakeXr->readBack = p.readBack;
    fakeXr->stallEvery = p.stallEvery;
    fakeXr->stallMs = p.stallMs;
    fg::set_faults(p.faults);
    debug_errors();
    counting->waits = 0;
    counting->signals = 0;
    Seen seen;
    Game player(p);
    if (!player.start(seen)) {
        ++seen.errors;
        return seen;
    }
    const int mismatchBefore = in_log("a frame's record does not match");
    if (!p.alternating) {
        for (int i = 0; i < p.frames; ++i) {
            XrFrameState st{XR_TYPE_FRAME_STATE};
            if (XR_FAILED(runtime.WaitFrame(player.session(), nullptr, &st))) {
                ++seen.errors;
                break;
            }
            player.frame(st, seen);
        }
    } else {
        // Two waiting threads by turns; each starts the next frame's wait once the frame before is begun.
        std::mutex m;
        std::condition_variable cv;
        std::deque<XrFrameState> ready;
        int begun = 0, asked = 0;
        bool quit = false;
        auto waiter = [&](int which) {
            for (;;) {
                {
                    std::unique_lock lock(m);
                    cv.wait(lock, [&] { return quit || (asked % 2 == which && asked <= begun && asked < p.frames); });
                    if (quit || asked >= p.frames) return;
                    ++asked;
                }
                XrFrameState st{XR_TYPE_FRAME_STATE};
                const XrResult r = runtime.WaitFrame(player.session(), nullptr, &st);
                std::lock_guard lock(m);
                if (XR_FAILED(r)) {
                    quit = true;
                } else {
                    ready.push_back(st);
                }
                cv.notify_all();
            }
        };
        player.began_ = [&] {
            std::lock_guard lock(m);
            ++begun;
            cv.notify_all();
        };
        std::thread w0(waiter, 0), w1(waiter, 1);
        for (int i = 0; i < p.frames; ++i) {
            XrFrameState st;
            {
                std::unique_lock lock(m);
                cv.wait(lock, [&] { return quit || !ready.empty(); });
                if (ready.empty()) break;
                st = ready.front();
                ready.pop_front();
            }
            player.frame(st, seen);
        }
        {
            std::lock_guard lock(m);
            quit = true;
            cv.notify_all();
        }
        w0.join();
        w1.join();
    }
    player.end(seen);
    fg::set_faults({});
    seen.violations = fakeXr->frames.violations;
    seen.chainErrors = fakeXr->chainErrors;
    seen.debugErrors = debug_errors();
    seen.gameWaits = counting->waits;
    seen.gameSignals = counting->signals;
    seen.mismatches = in_log("a frame's record does not match") - mismatchBefore;
    judge(seen);
    return seen;
}

std::string summary(const Seen& s) {
    return "frames " + n(s.frames) + ", refreshes " + n(s.refreshes) + ", pictures " + n(s.pictures) + ", blank " +
           n(s.blank) + ", back " + n(s.back) + ", shown twice " + n(s.twice) + ", out of order " + n(s.violations) +
           ", swapchain errors " + n(s.chainErrors) + ", errors " + n(s.errors) + ", debug layer " + n(s.debugErrors) +
           ", game queue waits " + n(s.gameWaits) + " signals " + n(s.gameSignals);
}

bool healthy(const Seen& s) {
    return s.owned && !s.errors && !s.violations && !s.chainErrors && !s.blank && !s.back && !s.debugErrors &&
           !s.gameWaits && s.gameSignals >= s.frames && s.pictures > 0 && s.twice * 10 >= s.frames * 6;
}

void runs() {
    for (Blocks b : {Blocks::InWait, Blocks::InBegin}) {
        Plan p;
        p.blocks = b;
        const Seen s = play(p);
        gate(b == Blocks::InWait ? "frames_wait_blocks" : "frames_begin_blocks", healthy(s), summary(s));
    }
    Plan bad;
    bad.frames = 40;
    bad.faults.beginBeforeWait = true;
    const Seen c = play(bad);
    control("frames", c.violations > 0, "the presenter begins before its wait: out of order " + n(c.violations));
}

void slow_game() {
    Plan p;
    p.frames = 100;
    p.slowEvery = 20;
    p.slowMs = 5 * (int)(kPeriod / 1'000'000);  // five refreshes with nothing new finished
    const Seen s = play(p);
    gate("slow_game_queue", s.owned && !s.blank && !s.back && s.pictures > 0 && !s.errors, summary(s));
    p.faults.blankUntilCopied = true;
    const Seen c = play(p);
    control("slow_game_queue", c.blank > 0, "the probe's rule (no new copy, no picture): blank " + n(c.blank));
}

void alternating() {
    Plan p;
    p.period = kFastPeriod;
    p.frames = kAlternatingFrames;
    p.readBack = false;
    p.alternating = true;
    p.drawHoldPeriods = 35;  // 3.5 refreshes: the next wait returns before this frame ends
    const Seen s = play(p);
    gate("alternating_waits", s.frames == p.frames && !s.mismatches && !s.errors && !s.violations,
         n(s.frames) + " frames, waits on two threads by turns: records not matching " + n(s.mismatches) + ", errors " +
             n(s.errors) + ", out of order " + n(s.violations));
    Plan bad = p;
    bad.frames = 300;
    bad.faults.sharedRecord = true;
    const Seen c = play(bad);
    control("alternating_waits", c.mismatches > 0, "the record shared, unqueued: not matching " + n(c.mismatches));
}

void read_fence() {
    Plan p;
    p.frames = 80;
    p.readBack = false;  // the runtime doesn't wait for our queue: the presenter goes on while its copies are held up
    p.stallEvery = 3;
    p.stallMs = 70;
    const Seen s = play(p);
    gate("read_fence", !s.readBeforeDone && !s.errors && !s.debugErrors,
         "our queue held up 70 ms every 3rd frame: stand-ins handed out before their copy was done " +
             n(s.readBeforeDone) + "; " + summary(s));
    p.faults.noReadCheck = true;
    const Seen c = play(p);
    control("read_fence", c.readBeforeDone > 0, "the read check removed: handed out early " + n(c.readBeforeDone));
}

void image_wait() {
    // A frame of the game late now and then: both stand-ins in frames when the next one starts, so the game is held.
    Plan p;
    p.frames = 60;
    p.slowEvery = 10;
    p.slowMs = 3 * (int)(kPeriod / 1'000'000);
    const Seen s = play(p);
    constexpr int64_t kLimitNs = 5'000'000;
    gate("image_wait", s.imageWaitMaxNs < kLimitNs,
         "the longest xrWaitSwapchainImage " + n(s.imageWaitMaxNs / 1000) + " us (under " + n(kLimitNs / 1000) + ")");
    p.faults.holdInImageWait = true;
    const Seen c = play(p);
    control("image_wait", c.imageWaitMaxNs >= kLimitNs,
            "D3D11's hold put back in it: the longest " + n(c.imageWaitMaxNs / 1000) + " us");
}

void game_queue() {
    Plan p;
    p.frames = 60;
    const Seen s = play(p);
    gate("game_queue_waits", s.gameWaits == 0 && s.gameSignals >= s.frames,
         "Waits on the game's queue " + n(s.gameWaits) + ", Signals " + n(s.gameSignals) + " for " + n(s.frames) +
             " frames; log 'game queue waits 0' " + n(in_log("game queue waits 0")));
    p.faults.gameWaits = true;
    const Seen c = play(p);
    control("game_queue_waits", c.gameWaits > 0, "D3D11's game_waits: Waits " + n(c.gameWaits));
}

void barriers() {
    Plan p;
    p.frames = 60;
    const Seen s = play(p);
    gate("barriers", s.debugErrors == 0, "debug layer errors " + n(s.debugErrors));
    p.frames = 20;
    p.faults.skipBarrier = true;
    const Seen c = play(p);
    control("barriers", c.debugErrors > 0,
            "the runtime's image left in COPY_DEST: debug layer errors " + n(c.debugErrors));
}

void refused_queue() {
    fakeXr = new FakeXr12(kPeriod, Blocks::InWait);
    fakeXr->onlyQueue = counting;  // takes the game's own queue only
    XrGraphicsBindingD3D12KHR b{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    b.device = device.Get();
    b.queue = counting;
    XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
    ci.next = &b;
    XrSession s = XR_NULL_HANDLE;
    const XrResult r = runtime.CreateSession(XR_NULL_HANDLE, &ci, &s);
    gate("refused_queue",
         XR_SUCCEEDED(r) && fakeXr->refused == 1 && fakeXr->binding.Get() == counting && !fg::owns(s) &&
             experiment.framegen && in_log("the runtime refused our own queue in the session binding") > 0,
         "refused " + n(fakeXr->refused) + ", then the game's own queue: " + n(fakeXr->binding.Get() == counting) +
             ", ours " + n(fg::owns(s)) + ", today's engine on " + n(experiment.framegen));
    runtime.DestroySession(s);
}

// Last: a stuck runtime leaves the engine off until the game restarts.
void stuck_runtime() {
    {  // the control first: it ends once the runtime is let go
        fakeXr = new FakeXr12(kPeriod, Blocks::InWait);
        Plan p;
        Game player(p);
        Seen seen;
        fg::Faults f;
        f.joinForever = true;
        fg::set_faults(f);
        player.start(seen);
        fakeXr->frames.hang = true;
        Sleep(200);
        std::atomic<bool> ended{false};
        std::thread t([&] {
            runtime.EndSession(player.session());
            ended = true;
        });
        Sleep(4000);
        const bool stillIn = !ended;
        fakeXr->frames.release();
        t.join();
        fg::set_faults({});
        runtime.DestroySession(player.session());
        control("stuck_runtime", stillIn, "the join without a limit: still in xrEndSession after 4 s " + n(stillIn));
    }
    fakeXr = new FakeXr12(kPeriod, Blocks::InWait);
    Plan p;
    Game player(p);
    Seen seen;
    player.start(seen);
    fakeXr->frames.hang = true;
    Sleep(200);
    const auto from = std::chrono::steady_clock::now();
    runtime.EndSession(player.session());
    const int64_t ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
    runtime.DestroySession(player.session());
    gate("stuck_runtime", ms < 3500 && in_log("did not give a frame call back") > 0,
         "xrEndSession with the runtime stuck in xrWaitFrame returned after " + n(ms) + " ms");
    fakeXr->frames.release();
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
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
    std::printf("debug layer: %s\n", debug ? "on" : "not installed (the barrier check can't see)");
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gameQueue));
    counting = new CountingQueue(gameQueue.Get());
    experiment.framegen = experiment.views4 = experiment.views4Compose = experiment.cpuSettings = true;
    logStart = read_text(simqvfr::log_file()).size();
    runtime = fake_dispatch();
    const Dispatch before = runtime;
    LiveSettings on;
    on.fgOn = true;
    // Stage 1a's engine is put in place only for a launch that selected it (tests/framegen_paced_d3d12_test.cpp).
    fg::wrap_dispatch(runtime, on);
    check(runtime.WaitFrame != before.WaitFrame && runtime.CreateSession != before.CreateSession,
          "the engine is in the runtime's place");
    runs();
    slow_game();
    read_fence();
    image_wait();
    game_queue();
    barriers();
    alternating();
    refused_queue();
    stuck_runtime();
    timeEndPeriod(1);
    return test_result();
}
