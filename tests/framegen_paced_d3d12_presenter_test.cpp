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
// | the headset's refresh lowered (50 to 33 Hz): each frame twice again, no gap, nothing left out | pace.h's period kept; a fresh pace without the frames in flight |
// Every scene here shows copies (no generated picture): framegen_mode can't matter in them (hookup_test has the pictures).
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_picture_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "framegen_paced_d3d12_fake.h"

#include <dxgi1_4.h>
#include <timeapi.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <thread>

#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/framegen_paced_d3d12/memory.h"
#include "layer/framegen_paced_d3d12/picture.h"
#include "layer/framegen_paced_d3d12/refresh_watch.h"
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
int64_t steady_ns() {
    return std::chrono::steady_clock::now().time_since_epoch().count();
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
    bool twoChains = false;           // a swapchain per eye
    bool quadOnUnreleased = false;    // and a quad layer on a swapchain the game never released
    bool acquireEarly = false;        // the next frame's image acquired right after xrEndFrame, before its begin
    int remakeAt = 0;                 // at this frame the eyes' swapchains are destroyed and made again
    int restartAt = 0;                // at this frame the session is ended and begun again
    int offFrom = 0, offFrames = 0;   // the runtime asks for no picture for so many frames from this one
    int emptyFrom = 0, emptyFrames = 0;  // the game ends so many frames from this one with no layers (a blank screen)
    int holdAt = 0, holdMs = 0;          // at this frame the presenter takes no new frame for so long (alive)
    int timeoutEvery = 0;                // the runtime's wait on the right eye's image times out every so many
    int timeoutAfter = 0;                // ... once so many went through
    UINT chainW = kW, chainH = kH;       // the eyes' swapchain
    double budgetMb = 0, usedMb = 0;     // a made-up card (set_memory_for_tests), 0: the real one
    bool checkEarly = false;             // each picture compared with the game's xrEndFrame of the frame it shows
    XrDuration imageTimeout = XR_INFINITE_DURATION;  // the game's xrWaitSwapchainImage
    int changeAt = 0;                                // at this frame the headset's refresh changes to `changeTo`
    int64_t changeTo = 0;
    int holdEndAt = 0;  // this frame's xrEndFrame held between its slots taken and its hand-over, until a fresh pace
    bool interpolate = false;  // Picture Perfect (framegen_mode=interpolate): each frame due a slot later
    int rateAt = 0;            // at this frame the runtime's display rate call is given to the engine (`rate`)
    PFN_xrGetDisplayRefreshRateFB rate = nullptr;
    fg::Faults faults;
};

// What one run saw.
struct Seen {
    int errors = 0, violations = 0, chainErrors = 0, debugErrors = 0;
    int refreshes = 0, pictures = 0, blank = 0, back = 0, twice = 0, frames = 0, mixed = 0, pictureAfterOff = 0;
    int readBeforeDone = 0, inFrame = 0, mismatches = 0, timeouts = 0;
    int64_t timeoutAskedNs = 0;
    int64_t imageWaitMaxNs = 0, endSessionNs = 0, beginMaxNs = 0;
    int standIns = 0, doubled = 0;  // the eyes' swapchain's images as the game got them; frames each shown twice
    // checkEarly: when the game called xrEndFrame for each red (steady_clock ns); pictures handed over before it
    int64_t endAt[256] = {};
    int early = 0;
    int poseMismatch = 0;  // pictures read back with another frame's poses
    int gameWaits = 0, gameSignals = 0;
    bool owned = false;
    int64_t changeNs = 0, restartNs = 0;  // the refresh changed; the engine's fresh pace first seen (steady_clock ns)
    bool held = false;                    // holdEndAt: that frame was held until the fresh pace
};

class Game {
  public:
    int drawsSkipped = 0;  // draws given up: the allocator's last list ran past the wait's limit (counted as errors)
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
        for (auto& a : allocs_) device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs_[0].Get(), nullptr, IID_PPV_ARGS(&list_));
        list_->Close();
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slow_));
        if (!make_chains()) return false;
        seen.standIns = (int)chains_.front().targets.size();
        if (plan_.quadOnUnreleased) {
            Chain q;
            if (!make_chain(q, 16, 16)) return false;
            quadChain_ = q.h;
            quad_.space = (XrSpace)(uintptr_t)0x62;
            quad_.subImage.swapchain = q.h;
            quad_.subImage.imageRect = {{0, 0}, {16, 16}};
            quad_.size = {1, 1};
        }
        layer_.space = (XrSpace)(uintptr_t)0x61;
        layer_.viewCount = 2;
        layer_.views = views_;
        return true;
    }

    // One frame of the game: its record (from xrWaitFrame, maybe on another thread), then begin, draw, end.
    void frame(const XrFrameState& state, Seen& seen) {
        if (plan_.remakeAt && number == plan_.remakeAt) {
            wait_value(fence_.Get(), value_);
            for (Chain& c : chains_) runtime.DestroySwapchain(c.h);
            if (!make_chains()) ++seen.errors;
        }
        const auto beginFrom = std::chrono::steady_clock::now();
        if (XR_FAILED(runtime.BeginFrame(session_, nullptr))) {
            ++seen.errors;
            return;
        }
        seen.beginMaxNs = std::max<int64_t>(seen.beginMaxNs, (std::chrono::steady_clock::now() - beginFrom).count());
        seen.doubled += fg::frames_per_game_frame() == 2;
        if (began_) began_();
        const bool empty =
            plan_.emptyFrames && seen.frames >= plan_.emptyFrom && seen.frames < plan_.emptyFrom + plan_.emptyFrames;
        const bool render = state.shouldRender == XR_TRUE && !empty;
        if (render) {
            for (Chain& c : chains_) {
                if (!c.early && !acquire(c, seen)) return;
                c.early = false;
                draw(c);
                runtime.ReleaseSwapchainImage(c.h, nullptr);
            }
            ++number;
        }
        if (plan_.drawHoldPeriods) Sleep((DWORD)(plan_.period * plan_.drawHoldPeriods / 10 / 1'000'000));
        const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer_),
                                                        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_)};
        if (plan_.checkEarly && render) seen.endAt[(number - 1) % 250 + 1] = steady_ns();
        if (render)  // the frame's poses carry its red: the runtime must get them with its picture
            for (auto& v : views_) v.pose.position.x = (float)((number - 1) % 250 + 1);
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = state.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        ei.layerCount = render ? (plan_.quadOnUnreleased ? 2 : 1) : 0;
        ei.layers = layers;
        if (XR_FAILED(runtime.EndFrame(session_, &ei))) ++seen.errors;
        ++seen.frames;
        if (plan_.acquireEarly && render)  // the next frame's images, before its wait and begin
            for (Chain& c : chains_) c.early = acquire(c, seen);
    }

    void restart() {
        runtime.EndSession(session_);
        const XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        runtime.BeginSession(session_, &bi);
    }

    void end(Seen& seen) {
        const auto from = std::chrono::steady_clock::now();
        runtime.EndSession(session_);
        seen.endSessionNs = (std::chrono::steady_clock::now() - from).count();
        wait_value(fence_.Get(), value_);
        for (Chain& c : chains_) runtime.DestroySwapchain(c.h);
        if (quadChain_) runtime.DestroySwapchain(quadChain_);
        runtime.DestroySession(session_);
    }

    XrSession session() const { return session_; }
    std::function<void()> began_;  // after each xrBeginFrame (the alternating waits start the next one)
    int number = 0;

  private:
    struct Chain {
        XrSwapchain h = XR_NULL_HANDLE;
        ComPtr<ID3D12DescriptorHeap> rtvs;
        std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> targets;
        uint32_t index = 0;
        bool early = false;  // acquired and waited ahead
    };

    bool make_chain(Chain& c, UINT w, UINT h) {
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc.sampleCount = sc.faceCount = sc.mipCount = sc.arraySize = 1;
        sc.width = w;
        sc.height = h;
        if (XR_FAILED(runtime.CreateSwapchain(session_, &sc, &c.h))) return false;
        uint32_t count = 0;
        runtime.EnumerateSwapchainImages(c.h, 0, &count, nullptr);
        std::vector<XrSwapchainImageD3D12KHR> im(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        runtime.EnumerateSwapchainImages(c.h, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data()));
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&c.rtvs));
        const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (uint32_t i = 0; i < count; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE t = c.rtvs->GetCPUDescriptorHandleForHeapStart();
            t.ptr += (SIZE_T)i * step;
            device->CreateRenderTargetView(im[i].texture, nullptr, t);
            c.targets.push_back(t);
        }
        return true;
    }
    // Both eyes side by side in one swapchain, or one swapchain each.
    bool make_chains() {
        chains_.assign(plan_.twoChains ? 2 : 1, Chain{});
        for (Chain& c : chains_)
            if (!make_chain(c, plan_.twoChains ? plan_.chainW / 2 : plan_.chainW, plan_.chainH)) return false;
        for (int e = 0; e < 2; ++e) {
            views_[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            views_[e].pose.orientation.w = 1;
            const bool own = plan_.twoChains;
            views_[e].subImage.swapchain = chains_[own ? e : 0].h;
            views_[e].subImage.imageRect = {{own ? 0 : (int32_t)(e * plan_.chainW / 2), 0},
                                            {(int32_t)(plan_.chainW / 2), (int32_t)plan_.chainH}};
        }
        if (plan_.timeoutEvery) {
            std::lock_guard lock(fakeXr->m);
            fakeXr->timeoutChain = chains_.back().h;
            fakeXr->timeoutEvery = plan_.timeoutEvery;
            fakeXr->timeoutAfter = plan_.timeoutAfter;
        }
        return true;
    }
    bool acquire(Chain& c, Seen& seen) {
        if (XR_FAILED(runtime.AcquireSwapchainImage(c.h, nullptr, &c.index))) {
            ++seen.errors;
            return false;
        }
        const XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, plan_.imageTimeout};
        const auto from = std::chrono::steady_clock::now();
        if (runtime.WaitSwapchainImage(c.h, &wi) != XR_SUCCESS) ++seen.errors;
        const int64_t waited = (std::chrono::steady_clock::now() - from).count();
        if (!plan_.acquireEarly) seen.imageWaitMaxNs = std::max<int64_t>(seen.imageWaitMaxNs, waited);
        seen.readBeforeDone += !fg::stand_in_read_done(c.h, c.index);
        seen.inFrame += fg::stand_in_in_frame(c.h, c.index);
        return true;
    }
    // The stand-in cleared to the frame's colour on the game's own queue (never through the engine's binding).
    void draw(Chain& c) {
        const int slot = (int)(value_ % 3);
        if (!wait_value(fence_.Get(), allocValue_[slot])) {  // (said: never reset under its last list)
            ++drawsSkipped;
            return;
        }
        allocs_[slot]->Reset();
        list_->Reset(allocs_[slot].Get(), nullptr);
        const float red = (float)(number % 250 + 1) / 255.0f;
        const float colour[4] = {red, 0.5f, 0.25f, 1};
        list_->ClearRenderTargetView(c.targets[c.index], colour, 0, nullptr);
        list_->Close();
        ID3D12CommandList* lists[] = {list_.Get()};
        if (plan_.slowEvery && &c == &chains_.front() && number % plan_.slowEvery == plan_.slowEvery - 1) {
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
    }

    Plan plan_;
    XrSession session_ = XR_NULL_HANDLE;
    std::vector<Chain> chains_;
    XrSwapchain quadChain_ = XR_NULL_HANDLE;
    ComPtr<ID3D12CommandAllocator> allocs_[3];
    uint64_t allocValue_[3] = {};
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> fence_, slow_;
    uint64_t value_ = 0, slowValue_ = 0;
    XrCompositionLayerProjectionView views_[2];
    XrCompositionLayerProjection layer_{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
};

// What the runtime was shown, from the first picture on. Blank counts only refreshes the runtime asked a picture for.
void judge(Seen& seen) {
    std::lock_guard lock(fakeXr->m);
    int last = -1, run = 0;
    bool pictured = false, wasOff = false;
    for (const FakeXr12::Shown& s : fakeXr->shown) {
        ++seen.refreshes;
        if (s.layers) pictured = true;
        if (!s.render) wasOff = true;
        if (!pictured || !s.render) continue;
        if (!s.layers) {
            ++seen.blank;
            continue;
        }
        ++seen.pictures;
        seen.pictureAfterOff += wasOff;
        // A picture of a frame the game had not ended yet: copied from a stand-in it was drawing into again.
        if (s.red > 0 && s.red < 256 && seen.endAt[0] && (!seen.endAt[s.red] || s.at < seen.endAt[s.red])) ++seen.early;
        if (s.red >= 0 && s.redRight >= 0 && s.red != s.redRight) ++seen.mixed;
        if (s.red > 0 && s.poseX >= 0 && (int)s.poseX != s.red) ++seen.poseMismatch;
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
    fg::set_memory_for_tests(p.budgetMb, p.usedMb);
    fg::PictureSettings picture;  // (copies, as every run here; Picture Perfect's timing alone)
    picture.interpolate = p.interpolate;
    fg::set_picture_settings(picture);
    debug_errors();
    counting->waits = 0;
    counting->signals = 0;
    Seen seen;
    seen.endAt[0] = p.checkEarly ? 1 : 0;  // (judge's switch: red 0 is never drawn)
    Game player(p);
    if (!player.start(seen)) {
        ++seen.errors;
        return seen;
    }
    const int mismatchBefore = in_log("a frame's record does not match");
    const uint64_t restartsBefore = fg::refresh_restarts_for_tests();
    if (!p.alternating) {
        for (int i = 0; i < p.frames; ++i) {
            if (p.restartAt && i == p.restartAt) player.restart();
            if (p.holdAt && i == p.holdAt) {
                fg::hold_pictures_for_tests(true);
                std::thread([ms = p.holdMs] {
                    Sleep((DWORD)ms);
                    fg::hold_pictures_for_tests(false);
                }).detach();
            }
            if (p.changeAt && i == p.changeAt) {
                fakeXr->frames.set_period(p.changeTo);
                seen.changeNs = std::chrono::steady_clock::now().time_since_epoch().count();
            }
            if (p.rateAt && i == p.rateAt) fg::set_display_rate(p.rate);
            if (p.holdEndAt && i == p.holdEndAt) {
                fg::set_end_frame_hold_for_tests([&seen, restartsBefore] {
                    const ULONGLONG t0 = GetTickCount64();
                    while (fg::refresh_restarts_for_tests() == restartsBefore && GetTickCount64() - t0 < 4000) Sleep(1);
                    seen.held = fg::refresh_restarts_for_tests() != restartsBefore;
                });
            }
            if (p.holdEndAt && i == p.holdEndAt + 1) fg::set_end_frame_hold_for_tests(nullptr);
            if (seen.changeNs && !seen.restartNs && fg::refresh_restarts_for_tests() != restartsBefore)
                seen.restartNs = std::chrono::steady_clock::now().time_since_epoch().count();
            if (p.offFrames && i == p.offFrom) {
                const int64_t at = fakeXr->frames.slot_now();
                fakeXr->frames.offFrom = at;
                fakeXr->frames.offTo = at + 2 * p.offFrames;
            }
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
    seen.errors += player.drawsSkipped;
    fg::set_end_frame_hold_for_tests(nullptr);
    fg::set_picture_settings({});
    if (p.rateAt) fg::set_display_rate(nullptr);
    fg::set_faults({});
    fg::set_memory_for_tests(0, 0);
    seen.violations = fakeXr->frames.violations;
    seen.chainErrors = fakeXr->chainErrors;
    seen.debugErrors = debug_errors();
    seen.gameWaits = counting->waits;
    seen.gameSignals = counting->signals;
    seen.mismatches = in_log("a frame's record does not match") - mismatchBefore;
    seen.timeouts = fakeXr->timeouts;
    seen.timeoutAskedNs = fakeXr->timeoutAskedNs;
    judge(seen);
    return seen;
}

std::string summary(const Seen& s) {
    return "frames " + n(s.frames) + ", refreshes " + n(s.refreshes) + ", pictures " + n(s.pictures) + ", blank " +
           n(s.blank) + ", back " + n(s.back) + ", shown twice " + n(s.twice) + ", eyes mixed " + n(s.mixed) +
           ", out of order " + n(s.violations) + ", swapchain errors " + n(s.chainErrors) + ", errors " + n(s.errors) +
           ", debug layer " + n(s.debugErrors) + ", game queue waits " + n(s.gameWaits) + " signals " +
           n(s.gameSignals);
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

void eyes_whole() {
    Plan p;
    p.frames = 80;
    p.twoChains = true;
    p.timeoutEvery = 5;  // the right eye's runtime image times out now and then
    const Seen s = play(p);
    gate("eyes_whole", s.timeouts > 0 && !s.mixed && !s.chainErrors && !s.blank && !s.errors && s.pictures > 0,
         "the right eye's image timed out " + n(s.timeouts) + " times: " + summary(s));
    gate("poses_with_pictures", s.timeouts > 0 && !s.poseMismatch && s.pictures > 0,
         "copies not made (" + n(s.timeouts) + " timeouts): pictures with another frame's poses " + n(s.poseMismatch) +
             " of " + n(s.pictures));
    {
        Plan r = p;
        r.faults.posesOfNewFrame = true;
        const Seen c = play(r);
        control("poses_with_pictures", c.poseMismatch > 0,
                "the newest frame's poses every refresh: pictures with another frame's poses " + n(c.poseMismatch));
    }
    p.faults.releaseOnTimeout = true;
    const Seen c = play(p);
    control("eyes_whole", c.mixed > 0 || c.chainErrors > 0,
            "the timed-out one dropped, the other eye copied alone: eyes mixed " + n(c.mixed) + ", swapchain errors " +
                n(c.chainErrors));
}

// The right eye's runtime image never ready again after a while: waited for in 30 refreshes, then only looked at; the
// eyes stay whole (the picture before), never an error.
void image_never_ready() {
    Plan p;
    p.frames = 120;
    p.twoChains = true;
    p.timeoutEvery = 1;
    p.timeoutAfter = 20;
    const Seen s = play(p);
    const int64_t bound = 40 * kPeriod / 2;  // 30 refreshes of half a refresh, and some
    gate("image_never_ready",
         s.timeouts > 60 && s.timeoutAskedNs <= bound && !s.mixed && !s.chainErrors && !s.errors && s.pictures > 0 &&
             in_log("no longer waited for") > 0,
         "the right eye's image not ready after 20 waits: timed out " + n(s.timeouts) + " times, asked for " +
             n(s.timeoutAskedNs / 1'000'000) + " ms in all (bound " + n(bound / 1'000'000) + "); " + summary(s));
    gate("poses_with_pictures_held", !s.poseMismatch,
         "an image given up on: pictures with another frame's poses " + n(s.poseMismatch) + " of " + n(s.pictures));
    {
        Plan r = p;
        r.faults.posesOfNewFrame = true;
        const Seen c = play(r);
        control("poses_with_pictures_held", c.poseMismatch > 0,
                "the newest frame's poses every refresh: pictures with another frame's poses " + n(c.poseMismatch));
    }
    p.faults.neverGiveUp = true;
    const Seen c = play(p);
    control("image_never_ready", c.timeoutAskedNs > bound,
            "waited for half a refresh in every refresh: asked for " + n(c.timeoutAskedNs / 1'000'000) + " ms");
}

// The presenter alive but taking no new frame for 6 s (as if stuck in the runtime): the game's xrWaitSwapchainImage
// with no limit returns within about a second (the stand-in handed out), never an error.
void image_wait_limit() {
    Plan p;
    p.frames = 14;
    p.holdAt = 6;
    p.holdMs = 6000;
    const Seen s = play(p);
    gate("image_wait_limit",
         !s.errors && s.imageWaitMaxNs >= 900'000'000 && s.imageWaitMaxNs < 1'500'000'000 &&
             in_log("handed out (XR_SUCCESS)") > 0,
         "no new frame taken for 6 s: the game's longest image wait (no limit) " + n(s.imageWaitMaxNs / 1'000'000) +
             " ms; " + summary(s));
    p.faults.imageWaitForever = true;
    const Seen c = play(p);
    control("image_wait_limit", c.imageWaitMaxNs >= 2'500'000'000,
            "waited as long as a frame used it: the longest image wait " + n(c.imageWaitMaxNs / 1'000'000) + " ms");
}

void acquire_early() {
    Plan p;
    p.frames = 60;
    p.acquireEarly = true;
    const Seen s = play(p);
    gate("acquire_before_begin", !s.inFrame && !s.errors && !s.blank && s.pictures > 0,
         "the next image acquired right after xrEndFrame: handed out while a frame used it " + n(s.inFrame) + "; " +
             summary(s));
    p.faults.handOutInFrame = true;
    const Seen c = play(p);
    control("acquire_before_begin", c.inFrame > 0, "handed out at once: while a frame used it " + n(c.inFrame));
}

void unreleased_layer() {
    Plan p;
    p.frames = 60;
    p.quadOnUnreleased = true;
    const Seen s = play(p);
    gate("unreleased_layer", !s.blank && s.pictures > 0 && !s.errors,
         "a quad layer on a swapchain never released beside the eyes: " + summary(s));
    p.faults.blankOnMissing = true;
    const Seen c = play(p);
    control("unreleased_layer", c.blank > 0 || c.pictures == 0,
            "the whole frame blanked for it: blank " + n(c.blank) + ", pictures " + n(c.pictures));
}

// A game that ends frames without layers on purpose (loading, a blank screen) while the runtime asks for pictures: the
// headset shows them empty, as it does without the engine; the race picture before does not stay.
void empty_on_purpose() {
    Plan p;
    p.frames = 100;
    p.emptyFrom = 40;
    p.emptyFrames = 30;
    const Seen s = play(p);
    gate("empty_on_purpose",
         !s.errors && !s.violations && s.blank >= p.emptyFrames && s.pictureAfterOff == 0 && s.pictures > 0,
         "30 frames without layers: blank refreshes " + n(s.blank) + "; " + summary(s));
    p.faults.keepOnEmpty = true;
    const Seen c = play(p);
    control("empty_on_purpose", c.blank < p.emptyFrames,
            "every frame without layers keeps the picture before: blank refreshes " + n(c.blank));
}

void headset_off() {
    Plan p;
    p.frames = 120;
    p.offFrom = 40;
    p.offFrames = 30;
    const Seen s = play(p);
    gate("headset_off", !s.errors && !s.violations && !s.blank && s.pictureAfterOff > 0,
         "no picture asked for 30 frames: pictures after " + n(s.pictureAfterOff) + "; " + summary(s));
}

void remade_chain() {
    Plan p;
    p.frames = 100;
    p.remakeAt = 50;
    const Seen s = play(p);
    gate("swapchain_remade", !s.chainErrors && !s.blank && !s.errors && s.pictures > 0,
         "the eyes' swapchain destroyed and made again mid-session: " + summary(s));
    p.faults.buryAtOnce = true;
    const Seen c = play(p);
    control("swapchain_remade", c.chainErrors > 0,
            "destroyed below at once, a frame still showing it: swapchain errors " + n(c.chainErrors));
}

void restarted() {
    Plan p;
    p.frames = 120;
    p.restartAt = 60;
    const Seen s = play(p);
    gate("session_begun_again", !s.errors && !s.violations && !s.blank && s.pictures > 0,
         "the session ended and begun again at frame 60: " + summary(s));
}

// A runtime stuck in one of its calls, `which` (0 xrWaitFrame, 1 xrBeginFrame, 2 xrEndFrame): xrEndSession returns
// within 3 s; begun again, the session answers XR_ERROR_SESSION_LOST and no second presenter calls the runtime.
struct Stuck {
    int64_t endMs = 0;
    bool lostInTime = false;
    int violations = 0;
};
Stuck stuck_in(int which, const fg::Faults& faults) {
    fg::forget_abandoned_for_tests();
    fakeXr = new FakeXr12(kPeriod, Blocks::InWait);
    fg::set_faults(faults);
    Plan p;
    Game player(p);
    Seen seen;
    Stuck out;
    if (!player.start(seen)) return out;
    for (int i = 0; i < 6; ++i) {  // a few frames, so the presenter is in its loop
        XrFrameState st{XR_TYPE_FRAME_STATE};
        if (XR_SUCCEEDED(runtime.WaitFrame(player.session(), nullptr, &st))) player.frame(st, seen);
    }
    (which == 0 ? fakeXr->frames.hang : which == 1 ? fakeXr->frames.hangBegin : fakeXr->frames.hangEnd) = true;
    Sleep(200);
    const auto from = std::chrono::steady_clock::now();
    runtime.EndSession(player.session());
    out.endMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
    const int violationsBefore = fakeXr->frames.violations;
    const XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
    runtime.BeginSession(player.session(), &bi);
    std::atomic<int> result{1};
    std::thread t([&] {
        XrFrameState st{XR_TYPE_FRAME_STATE};
        result = runtime.WaitFrame(player.session(), nullptr, &st);
    });
    for (int i = 0; i < 100 && result == 1; ++i) Sleep(10);
    out.lostInTime = result == XR_ERROR_SESSION_LOST;
    out.violations = fakeXr->frames.violations - violationsBefore;
    fakeXr->frames.release();
    t.join();
    runtime.EndSession(player.session());
    runtime.DestroySession(player.session());
    fg::set_faults({});
    return out;
}

// The stand-ins' size as memory.h counts it, against what the device really takes for them.
void memory_sizes() {
    bool all = true;
    std::string text;
    const std::array<std::array<UINT, 2>, 3> sizes = {{{64, 32}, {2048, 1024}, {5776, 2320}}};
    for (const std::array<UINT, 2>& wh : sizes) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = wh[0];
        d.Height = wh[1];
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        const uint64_t real = device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
        const uint64_t ours = fg::texture_bytes(wh[0], wh[1], 1, 4);
        all = all && ours >= real * 99 / 100 && ours <= real * 101 / 100;
        text += (text.empty() ? "" : ", ") + n(wh[0]) + "x" + n(wh[1]) + ": " + n((int64_t)ours) +
                " against the device's " + n((int64_t)real);
    }
    gate("memory_sizes", all, text);
    // A half-float eye target (FP16): its real texel against the device, and the start's 4-byte guess as the control.
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 2048;
    d.Height = 1024;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const uint64_t real = device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
    const auto close_to = [&](uint64_t ours) { return ours >= real * 99 / 100 && ours <= real * 101 / 100; };
    const uint64_t texel = fg::texture_bytes(2048, 1024, 1, fg::bytes_per_texel(DXGI_FORMAT_R16G16B16A16_FLOAT));
    const uint64_t guess = fg::texture_bytes(2048, 1024, 1, 4);
    gate("memory_sizes_fp16", close_to(texel),
         "2048x1024 FP16: " + n((int64_t)texel) + " against the device's " + n((int64_t)real));
    control("memory_sizes_fp16", !close_to(guess), "4 bytes a texel: " + n((int64_t)guess));
}

// Over the limit in the middle of a session: never an error to the game, no doubling from then on, one stand-in for
// the swapchain made after, and still a picture in every refresh. The game ends each frame a refresh and a half after
// it released its image: every picture read back must be of a frame the game had ended, never what it draws again
// into the one stand-in once that was copied.
void memory_short() {
    Plan p;
    p.frames = 40;
    p.chainW = 2048;
    p.chainH = 1024;
    p.budgetMb = 25;  // 85% less 6 MB used: the start's plan (the menu and the overlay, ~14 MB) fits, the eyes'
    p.usedMb = 6;     // 2 x 8.4 MB then do not
    p.drawHoldPeriods = 15;
    p.checkEarly = true;
    const Seen s = play(p);
    gate("memory_short",
         s.owned && !s.errors && s.standIns == 1 && !s.doubled && !s.blank && s.pictures > 0 &&
             s.beginMaxNs < 500'000'000 && in_log("would pass 85% of the budget") > 0,
         "made-up card of 25 MB, 6 used: the eyes' swapchain got " + n(s.standIns) + " stand-in, doubled frames " +
             n(s.doubled) + ", the longest xrBeginFrame " + n(s.beginMaxNs / 1'000'000) + " ms; " + summary(s));
    gate("memory_short_pictures", s.pictures > 0 && !s.early && !s.back,
         "pictures " + n(s.pictures) + ", of a frame the game had not ended yet " + n(s.early) + ", back in time " +
             n(s.back));
    {
        Plan r = p;
        r.faults.copyRedrawn = true;
        const Seen c = play(r);
        control("memory_short_pictures", c.early > 0,
                "the stand-in copied whenever its content changed: pictures of a frame not ended yet " + n(c.early) +
                    " of " + n(c.pictures));
    }
    p.frames = 4;
    p.faults.holdCopied = true;
    p.imageTimeout = 100'000'000;  // so the planted defect, which never frees the image, can't hold the test forever
    const Seen c = play(p);
    control("memory_short", c.beginMaxNs >= 1'000'000'000,
            "the one stand-in held while its frame is shown: the longest xrBeginFrame " + n(c.beginMaxNs / 1'000'000) +
                " ms");
}

// Last: a stuck runtime leaves the engine off until the game restarts.
void stuck_runtime() {
    {  // the join's control first: it ends once the runtime is let go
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
    const char* names[3] = {"xrWaitFrame", "xrBeginFrame", "xrEndFrame"};
    for (int which = 0; which < 3; ++which) {
        const Stuck s = stuck_in(which, {});
        gate(which == 0   ? "stuck_in_wait"
             : which == 1 ? "stuck_in_begin"
                          : "stuck_in_end",
             s.endMs < 3500 && s.lostInTime && !s.violations,
             std::string("the runtime stuck in ") + names[which] + ": xrEndSession returned after " + n(s.endMs) +
                 " ms; begun again, xrWaitFrame answered SESSION_LOST at once " + n(s.lostInTime) +
                 ", runtime calls out of order " + n(s.violations));
    }
    fg::Faults restart;
    restart.restartAbandoned = true;
    const Stuck c = stuck_in(0, restart);
    control("stuck_in_wait", !c.lostInTime || c.violations > 0,
            "a second presenter while the first is stuck: SESSION_LOST at once " + n(c.lostInTime) + ", out of order " +
                n(c.violations));
    fg::forget_abandoned_for_tests();
}

// The headset's refresh lowered while the game runs (50 Hz to 33 Hz, as 120 to 80 Hz): pace.h alone would count each
// refresh as two slots and the game would run at the refresh, each frame shown once. The engine sees the lasting
// change and starts a fresh pace: each frame shown twice again, no refresh without a picture, nothing back in time.
struct AfterChange {
    int refreshes = 0, frames = 0, longest = 0, back = 0, blank = 0, aroundLongest = 0, skipped = 0;
    std::string text() const {
        return "after it: refreshes " + n(refreshes) + ", frames " + n(frames) + " (" +
               std::to_string(refreshes ? (double)frames / refreshes : 0).substr(0, 4) +
               " a refresh), longest run of one frame " + n(longest) + ", around the fresh pace " + n(aroundLongest) +
               ", frames never shown around it " + n(skipped) + ", back " + n(back) + ", blank " + n(blank);
    }
};
AfterChange after_change(const Seen& seen, int64_t fromNs) {
    std::lock_guard lock(fakeXr->m);
    AfterChange a;
    int last = -1, run = 0;
    for (const FakeXr12::Shown& s : fakeXr->shown) {
        if (s.at < seen.changeNs || !s.render) continue;
        const bool counted = s.at >= fromNs;
        const bool around = seen.restartNs && std::llabs(s.at - seen.restartNs) < 500'000'000;
        if (!s.layers) {
            a.blank += counted || around;
            continue;
        }
        if (s.red < 0) continue;
        if (s.red == last) {
            ++run;
        } else {
            if (last >= 0 && s.red < last && !(last > 200 && s.red < 50)) a.back += counted || around;
            if (around && last >= 0 && s.red > last + 1) a.skipped += s.red - last - 1;
            run = 1;
            a.frames += counted;
        }
        last = s.red;
        a.refreshes += counted;
        if (counted) a.longest = std::max(a.longest, run);
        if (around) a.aroundLongest = std::max(a.aroundLongest, run);
    }
    return a;
}

void refresh_lowered() {
    Plan p;
    p.frames = 200;
    p.changeAt = 40;
    p.changeTo = kPeriod * 3 / 2;
    const Seen s = play(p);
    const int64_t measureFrom = s.changeNs + fg::RefreshWatch::kLastingNs + 1'000'000'000;
    const AfterChange a = after_change(s, measureFrom);
    const double share = a.refreshes ? (double)a.frames / a.refreshes : 0;
    gate("refresh_lowered",
         s.owned && !s.errors && !s.violations && !s.chainErrors && !s.debugErrors && !s.gameWaits && s.restartNs &&
             a.refreshes > 20 && share > 0.4 && share < 0.6 && a.longest <= 2 && a.aroundLongest <= 4 && !a.skipped &&
             !a.back && !a.blank && in_log("the headset's refresh changed") > 0,
         a.text() + "; the fresh pace " + n((s.restartNs - s.changeNs) / 1'000'000) + " ms after the change; " +
             summary(s));
    Plan c = p;
    c.faults.noRefreshRestart = true;
    const Seen k = play(c);
    const AfterChange ka = after_change(k, measureFrom - s.changeNs + k.changeNs);
    control("refresh_lowered", ka.refreshes && (double)ka.frames / ka.refreshes > 0.8,
            "pace.h's shortest period kept: " + ka.text());
    Plan d = p;
    d.faults.naiveRestart = true;
    const Seen nv = play(d);
    const AfterChange na = after_change(nv, measureFrom - s.changeNs + nv.changeNs);
    control("refresh_lowered", na.aroundLongest > 4 || na.skipped > 0 || na.back > 0 || na.blank > 0,
            "a fresh pace that drops the frames in flight: " + na.text());
}

// The headset's refresh halved for real (50 to 25 Hz): a whole multiple of the period, as a runtime showing us every
// other refresh would report. Without the runtime's word the pace is kept (said once); with it (XR_FB_display_refresh_rate)
// a fresh pace, each frame twice again.
void refresh_halved() {
    Plan p;
    p.frames = 160;
    p.changeAt = 40;
    p.changeTo = kPeriod * 2;
    const uint64_t before = fg::refresh_restarts_for_tests();
    const int saidBefore = in_log("taken for frames shown every other refresh");
    const Seen s = play(p);
    const uint64_t kept = fg::refresh_restarts_for_tests() - before;
    const int said = in_log("taken for frames shown every other refresh") - saidBefore;
    const AfterChange a = after_change(s, s.changeNs + fg::RefreshWatch::kLastingNs + 500'000'000);
    gate("refresh_halved_kept", s.owned && !s.errors && !s.violations && !kept && said == 1 && !a.back && !a.blank,
         "no word from the runtime: fresh paces " + n((int64_t)kept) + ", said " + n(said) + "; " + a.text());
    fg::set_display_rate(fake_display_rate);
    const Seen c = play(p);
    fg::set_display_rate(nullptr);
    const AfterChange ca = after_change(c, c.changeNs + fg::RefreshWatch::kLastingNs + 1'000'000'000);
    const double share = ca.refreshes ? (double)ca.frames / ca.refreshes : 0;
    gate("refresh_halved_confirmed",
         c.owned && !c.errors && c.restartNs && share > 0.4 && share < 0.6 && !ca.back && !ca.blank && !ca.skipped,
         "the runtime saying 25 Hz: the fresh pace " + n(c.restartNs ? (c.restartNs - c.changeNs) / 1'000'000 : -1) +
             " ms after the change; " + ca.text());
    Plan w = p;
    w.faults.wholeRestarts = true;
    const Seen k = play(w);
    control("refresh_halved_kept", k.restartNs != 0,
            "a whole multiple restarts without the runtime's word: fresh pace " + n(k.restartNs != 0));
    control("refresh_halved_confirmed", s.restartNs == 0,
            "the same run without its word: fresh pace " + n(s.restartNs != 0));
}

// A frame of the game taken before the fresh pace (its slots read in xrEndFrame) and handed to the presenter after it:
// it gets the restart's shift too, so it is shown in its order, nothing lost around the fresh pace. Control: without the
// shift that frame keeps the old pace's slots. (The game itself is held around the fresh pace, so the frame before is
// shown that long; counted from a second after the change lasted, each frame twice again.)
void refresh_held() {
    Plan p;
    p.frames = 200;
    p.changeAt = 40;
    p.changeTo = kPeriod * 3 / 2;
    p.holdEndAt = 40 + 25;  // (about 1.5 s of the 2 s the change must last: the hold ends at the fresh pace)
    const Seen s = play(p);
    const AfterChange a = after_change(s, s.changeNs + fg::RefreshWatch::kLastingNs + 1'000'000'000);
    gate("refresh_held",
         s.owned && !s.errors && !s.violations && s.held && s.restartNs && a.longest <= 2 && !a.skipped && !a.back &&
             !a.blank,
         "the frame held across the fresh pace " + n(s.held) + "; " + a.text() + "; " + summary(s));
    Plan c = p;
    c.faults.endFrameShiftOff = true;
    const Seen k = play(c);
    const AfterChange ka = after_change(k, k.changeNs + fg::RefreshWatch::kLastingNs + 1'000'000'000);
    control("refresh_held", k.held && (ka.skipped > 0 || ka.back > 0 || ka.longest > 2 || ka.blank > 0),
            "that frame left with the old pace's slots: held " + n(k.held) + "; " + ka.text());
}

// Picture Perfect (each frame due a slot later) across the fresh pace: each frame twice again, in its order.
void refresh_picture_perfect() {
    Plan p;
    p.frames = 200;
    p.changeAt = 40;
    p.changeTo = kPeriod * 3 / 2;
    p.interpolate = true;
    const Seen s = play(p);
    const AfterChange a = after_change(s, s.changeNs + fg::RefreshWatch::kLastingNs + 1'000'000'000);
    const double share = a.refreshes ? (double)a.frames / a.refreshes : 0;
    gate("refresh_picture_perfect",
         s.owned && !s.errors && !s.violations && s.restartNs && share > 0.4 && share < 0.6 && a.aroundLongest <= 4 &&
             !a.skipped && !a.back && !a.blank,
         a.text() + "; " + summary(s));
    Plan c = p;
    c.faults.naiveRestart = true;
    const Seen k = play(c);
    const AfterChange ka = after_change(k, k.changeNs + fg::RefreshWatch::kLastingNs + 1'000'000'000);
    control("refresh_picture_perfect", ka.aroundLongest > 4 || ka.skipped > 0 || ka.back > 0 || ka.blank > 0,
            "a fresh pace that drops the frames in flight: " + ka.text());
}

// The runtime's display rate at a change to twice the period (50 to 25 Hz): its call failing, or saying the old 50 Hz,
// keeps the pace; given to the engine only after the presenter started, it is read as set at the decision (a fresh
// pace). Control: read from the presenter's copy of the calls (its start's: none) it keeps the pace.
XrResult XRAPI_CALL rate_fails(XrSession, float*) {
    return XR_ERROR_RUNTIME_FAILURE;
}
XrResult XRAPI_CALL rate_old(XrSession, float* hz) {
    *hz = (float)(1e9 / (double)kPeriod);
    return XR_SUCCESS;
}
void refresh_rate_call() {
    Plan p;
    p.frames = 160;
    p.changeAt = 40;
    p.changeTo = kPeriod * 2;
    const auto restarts = [&](PFN_xrGetDisplayRefreshRateFB rate, int at, bool fromCopy) {
        Plan q = p;
        q.rate = rate;
        q.rateAt = at;
        q.faults.rateFromCopy = fromCopy;
        if (!at) fg::set_display_rate(rate);
        const uint64_t before = fg::refresh_restarts_for_tests();
        const Seen s = play(q);
        if (!at) fg::set_display_rate(nullptr);
        return (int64_t)(fg::refresh_restarts_for_tests() - before) + (s.errors ? 1000 : 0);
    };
    const int64_t fails = restarts(rate_fails, 0, false), old = restarts(rate_old, 0, false),
                  late = restarts(fake_display_rate, 10, false);
    gate("refresh_rate_call", fails == 0 && old == 0 && late == 1,
         "fresh paces: the call failing " + n(fails) + ", saying the old 50 Hz " + n(old) +
             ", saying 25 Hz but given after the presenter started " + n(late));
    const int64_t copy = restarts(fake_display_rate, 10, true);
    control("refresh_rate_call", copy == 0,
            "read from the presenter's copy of the calls (none at its start): fresh paces " + n(copy));
}

// SQVFR_PRESENTER_ONLY=<scene>[,<scene>...]: those scenes alone.
bool wanted(const char* scene) {
    char only[256] = {};
    if (!GetEnvironmentVariableA("SQVFR_PRESENTER_ONLY", only, sizeof(only))) return true;
    return ("," + std::string(only) + ",").find("," + std::string(scene) + ",") != std::string::npos;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    setvbuf(stdout, nullptr, _IONBF, 0);  // every line out at once, should a run end abruptly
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
    // SQVFR_PRESENTER_PART (ctest sets it, two entries under ctest's limit): "refresh" the refresh scenes alone, "rest"
    // all the others, unset all; SQVFR_PRESENTER_ONLY picks scenes by name within it.
    char part[32] = {};
    GetEnvironmentVariableA("SQVFR_PRESENTER_PART", part, sizeof(part));
    const std::string which(part);
    int ran = 0;
    const auto scene = [&](const char* name, bool isRefresh, void (*play_scene)()) {
        if ((which == "refresh" && !isRefresh) || (which == "rest" && isRefresh) || !wanted(name)) return;
        play_scene();
        ++ran;
    };
    scene("refresh_lowered", true, refresh_lowered);
    scene("refresh_halved", true, refresh_halved);
    scene("refresh_held", true, refresh_held);
    scene("refresh_picture_perfect", true, refresh_picture_perfect);
    scene("refresh_rate_call", true, refresh_rate_call);
    scene("runs", false, runs);
    scene("slow_game", false, slow_game);
    scene("read_fence", false, read_fence);
    scene("image_wait", false, image_wait);
    scene("game_queue", false, game_queue);
    scene("barriers", false, barriers);
    scene("alternating", false, alternating);
    scene("eyes_whole", false, eyes_whole);
    scene("image_never_ready", false, image_never_ready);
    scene("image_wait_limit", false, image_wait_limit);
    scene("acquire_early", false, acquire_early);
    scene("unreleased_layer", false, unreleased_layer);
    scene("headset_off", false, headset_off);
    scene("empty_on_purpose", false, empty_on_purpose);
    scene("remade_chain", false, remade_chain);
    scene("restarted", false, restarted);
    scene("memory_sizes", false, memory_sizes);
    scene("memory_short", false, memory_short);
    scene("refused_queue", false, refused_queue);
    scene("stuck_runtime", false, stuck_runtime);
    std::printf("framegen_paced_d3d12_presenter: %d scenes ran (part %s)\n", ran,
                which.empty() ? "all" : which.c_str());
    check(ran > 0, "framegen_paced_d3d12_presenter: at least one scene ran");  // (a run of none is no pass)
    timeEndPeriod(1);
    return test_result();
}
