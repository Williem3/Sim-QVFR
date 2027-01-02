// A fake OpenXR runtime on Direct3D 12 for the D3D12 paced frame generator's test
// (tests/framegen_paced_d3d12_presenter_test.cpp), in real time. Its frame loop keeps OpenXR's rules and counts every
// call out of order; it blocks either in xrWaitFrame (as Pimax's runtime does) or in xrBeginFrame (as SteamVR's does:
// 10.5 ms there, stage 0 probe). Its swapchains' images are committed textures on the session's device in RENDER_TARGET
// after a wait; every frame it takes is read back on a queue of its own after a Signal on the binding's queue, as a real
// compositor would. It can stall the binding's queue (a Wait of its own on it) to make our copies late. Also a counting
// proxy of the game's queue: every Signal and Wait put on it.
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_fake.h, framegen_fake_d3d.h),
// PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "xr.h"

#include <wrl/client.h>

namespace {

using Microsoft::WRL::ComPtr;

// Sleep() rounds up to 15.6 ms without timeBeginPeriod: the last part is a spin.
void hold_until(std::chrono::steady_clock::time_point until) {
    while (until - std::chrono::steady_clock::now() > std::chrono::milliseconds(3)) Sleep(1);
    while (std::chrono::steady_clock::now() < until) SwitchToThread();
}

enum class Blocks { InWait, InBegin };

class FakeFrames12 {
  public:
    FakeFrames12(int64_t period, Blocks blocks) : period_(period), blocks_(blocks) {}

    int violations = 0, discarded = 0;
    int violation_count() {
        std::lock_guard lock(m_);
        return violations;
    }
    std::atomic<bool> hang{false};              // xrWaitFrame does not return
    std::atomic<bool> hangBegin{false};         // xrBeginFrame does not return
    std::atomic<bool> hangEnd{false};           // xrEndFrame does not return
    std::atomic<int> blockedCall{-1};
    std::atomic<int64_t> offFrom{0}, offTo{0};  // slots with shouldRender false (the headset off its head)

    XrResult wait(XrFrameState* st) {
        std::unique_lock lock(m_);
        if (inFlight_++) ++violations;
        cv_.wait(lock, [&] {
            if (hang) blockedCall = 0;
            return !waited_ && !hang;
        });
        if (blockedCall == 0) blockedCall = -1;
        int64_t j = lastSlot_ + 1;
        while (now() > time_of(j) + period_ / 2) ++j;
        lastSlot_ = j;
        const int64_t at = time_of(j);
        lock.unlock();
        if (blocks_ == Blocks::InWait) hold_until(start_ + std::chrono::nanoseconds(at));
        lock.lock();
        waited_ = true;
        slot_ = j;
        --inFlight_;
        st->predictedDisplayTime = time_of(j + 2);
        st->predictedDisplayPeriod = period_;
        st->shouldRender = j >= offFrom && j < offTo ? XR_FALSE : XR_TRUE;
        return XR_SUCCESS;
    }
    XrResult begin() {
        int64_t at = 0;
        {
            std::lock_guard lock(m_);
            if (!waited_) {
                ++violations;
                return XR_ERROR_CALL_ORDER_INVALID;
            }
            at = time_of(slot_);
        }
        if (blocks_ == Blocks::InBegin) hold_until(start_ + std::chrono::nanoseconds(at));
        std::unique_lock lock(m_);
        if (hangBegin) blockedCall = 1;
        cv_.wait(lock, [&] { return !hangBegin; });
        if (blockedCall == 1) blockedCall = -1;
        waited_ = false;
        cv_.notify_all();
        if (begun_) {
            ++discarded;
            return XR_FRAME_DISCARDED;
        }
        begun_ = true;
        return XR_SUCCESS;
    }
    XrResult end() {
        std::unique_lock lock(m_);
        // Check call order at entry. A planted hang can return after the session itself has ended.
        if (!begun_) {
            ++violations;
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        begun_ = false;
        if (hangEnd) blockedCall = 2;
        cv_.wait(lock, [&] { return !hangEnd; });
        if (blockedCall == 2) blockedCall = -1;
        return XR_SUCCESS;
    }
    void end_session() {
        std::lock_guard lock(m_);
        if (inFlight_) ++violations;
        waited_ = begun_ = false;
    }
    void release() {
        std::lock_guard lock(m_);
        hang = hangBegin = hangEnd = false;
        cv_.notify_all();
    }
    int64_t slot_now() const { return baseSlot_ + (now() - baseNs_) / period_; }
    int64_t period_now() {
        std::lock_guard lock(m_);
        return period_;
    }
    // The headset's refresh changed: the slots after the next one come every `period` (a runtime's display rate change).
    void set_period(int64_t period) {
        std::lock_guard lock(m_);
        const int64_t j = lastSlot_ + 1;
        baseNs_ = time_of(j);
        baseSlot_ = j;
        period_ = period;
    }

  private:
    int64_t now() const {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_).count();
    }
    int64_t time_of(int64_t slot) const { return baseNs_ + (slot - baseSlot_) * period_; }
    int64_t period_;
    int64_t baseNs_ = 0, baseSlot_ = 0;  // the slots from baseSlot_ on are period_ apart from baseNs_
    const Blocks blocks_;
    const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::mutex m_;
    std::condition_variable cv_;
    int64_t lastSlot_ = 0, slot_ = 0;
    int inFlight_ = 0;
    bool waited_ = false, begun_ = false;
};

enum class FenceWait { Complete, TimedOut, Failed };
constexpr FenceWait fence_wait_result(HRESULT armed, DWORD waited, uint64_t done, uint64_t target) {
    if (FAILED(armed) || (waited != WAIT_OBJECT_0 && waited != WAIT_TIMEOUT) || done == UINT64_MAX)
        return FenceWait::Failed;
    if (done >= target) return FenceWait::Complete;
    return waited == WAIT_TIMEOUT ? FenceWait::TimedOut : FenceWait::Failed;
}

// Waits on the CPU for a fence value.
// (a wait that ran out of time is said: whatever the caller does next with that fence's allocator is then unsafe)
inline bool wait_value(ID3D12Fence* f, uint64_t v, DWORD ms = 5000, const char* what = "", bool* timedOut = nullptr) {
    if (timedOut) *timedOut = false;
    const uint64_t before = f->GetCompletedValue();
    if (before >= v) return before != UINT64_MAX;
    HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!e) return false;
    const HRESULT armed = f->SetEventOnCompletion(v, e);
    const DWORD waited = SUCCEEDED(armed) ? WaitForSingleObject(e, ms) : WAIT_FAILED;
    const uint64_t done = f->GetCompletedValue();
    const auto result = fence_wait_result(armed, waited, done, v);
    if (timedOut) *timedOut = result == FenceWait::TimedOut;
    CloseHandle(e);
    if (result == FenceWait::TimedOut)
        std::printf("  wait_value: fence %p not at %llu after %lu ms (at %llu)%s\n", (void*)f, (unsigned long long)v,
                    (unsigned long)ms, (unsigned long long)done, what);
    return result == FenceWait::Complete;
}

// The sole path to Reset on the read-back allocator. A removed device reports UINT64_MAX.
enum class ReadReset { Done, Blocked, Failed };
struct ReadGuard {
    unsigned succeeded = 0, blocked = 0;
    uint64_t done = 0, target = 0;
    bool intercepted(ReadReset result, unsigned calls) const {
        return result == ReadReset::Blocked && blocked == 1 && calls == 0 && done < target;
    }
    template <class Reset>
    ReadReset attempt(uint64_t completed, uint64_t required, Reset reset) {
        done = completed;
        target = required;
        if (done == UINT64_MAX) return ReadReset::Failed;
        if (done < target) {
            ++blocked;
            return ReadReset::Blocked;
        }
        if (FAILED(reset())) return ReadReset::Failed;
        ++succeeded;
        return ReadReset::Done;
    }
};

// The wait and the reads are serialized by FakeXr12::m. Only the very next submission can prove the hold.
struct ReadOrder {
    unsigned before = 0, first = 0;
    uint64_t previous = 0, boundary = 0, binding = 0, target = 0;
    void submitted(unsigned index, uint64_t signal, uint64_t read) {
        if (first) return;
        first = index;
        binding = signal;
        target = read;
    }
    bool matches(unsigned index, uint64_t read, uint64_t done) const {
        return before && first == before + 1 && index == first && previous && previous <= boundary &&
               boundary < binding && binding < target && read == target && previous <= done && done < binding;
    }
};

struct FakeXr12 {
    struct Chain {
        XrSwapchain h = XR_NULL_HANDLE;
        std::vector<ComPtr<ID3D12Resource>> images;
        uint32_t next = 0;
        int acquired = -1, last = -1;
        bool waited = false;
    };
    struct Shown {
        int64_t time = 0;
        uint32_t layers = 0;
        bool render = true;           // the runtime had asked for a picture for it
        int red = -1, redRight = -1;  // each eye's first texel, -1 not read
        int64_t at = 0;               // steady_clock, ns: when it was handed over
        float poseX = -1;             // the projection layer's left eye's position x (the tests write the frame's red)
        std::vector<uint8_t> row;     // readRowW: the left eye's row readRowY, red, from its rect's left
    };

    FakeXr12(int64_t period, Blocks blocks) : frames(period, blocks) {}
    FakeFrames12 frames;
    std::mutex m;
    std::vector<Chain> chains;
    std::vector<Shown> shown;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> binding;  // the session's queue: the engine's own
    ID3D12CommandQueue* onlyQueue =
        nullptr;  // set: a session on any other queue is refused (a runtime that won't take ours)
    ComPtr<ID3D12CommandQueue> own;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence, stall, bindingDrain;
    ComPtr<ID3D12Resource> readback;
    uint64_t fenceValue = 0, stallValue = 0, drainValue = 0;
    uint64_t nextHandle = 0x2000;
    int chainErrors = 0, sessions = 0, refused = 0;
    XrResult releaseResult = XR_SUCCESS;  // return an error after relinquishing the real index
    int releaseCalls = 0;
    bool readBack = true;
    bool awaitProjection = false;  // history fixture only: measure pixel reads after the cold draw retires
    int projectionWaits = 0, projectionOver5s = 0;
    int64_t projectionTotalUs = 0, projectionMaxUs = 0;
    std::condition_variable shownChanged;
    UINT readRowW = 0, readRowY = 0;  // a row of the left eye read back too (at most 1024 texels)
    // Each call of the frame loop and the images (the presenter's and its helper's) counted by whether it came inside the
    // presenter's runtime-call mark; null: not counted.
    bool (*markedNow)() = nullptr;
    std::atomic<int> markedCalls{0}, unmarkedCalls{0};
    void note_call() {
        if (markedNow) ++(markedNow() ? markedCalls : unmarkedCalls);
    }
    // A read-back's allocator is reset only once its last read is done: a read that waited too long is counted and
    // given up, never its allocator reset under it. The control attempts the same guard with a spy.
    uint64_t lastRead = 0;
    ID3D12CommandAllocator* submittedAllocator = nullptr;
    ReadGuard readGuard;
    unsigned listResets = 0, readSubmissions = 0;
    int readTimeouts = 0, destroyedBusy = 0;
    void (*timeoutControl)(FakeXr12&) = nullptr;
    std::mutex releaseGuard;
    bool controlArmed = false, heldRead = false;
    ReadOrder controlOrder;
    uint64_t controlBinding = 0;
    HRESULT controlWait = E_PENDING;
    uint64_t controlTarget = 0;
    int controlMs = 0;
    // A setup or device failure invalidates the run, even if another read really did time out.
    [[noreturn]] static void read_failure(const char* what) {
        std::printf("  fake runtime read-back: infrastructure failure%s -> CHECK\n", what);
        std::fflush(stdout);
        ExitProcess(1);
    }
    bool read_done(const char* what) {
        bool timedOut = false;
        if (wait_value(fence.Get(), lastRead, 5000, what, &timedOut)) return true;
        if (!timedOut) read_failure(what);
        ++readTimeouts;
        if (controlArmed && !timeoutControl && !heldRead) {
            // The matching timeout can only be observed before the same planted Wait is released.
            std::lock_guard lock(releaseGuard);
            const auto done = fence->GetCompletedValue(), released = stall->GetCompletedValue();
            heldRead = released == 0 && controlOrder.matches(readSubmissions, lastRead, done);
            std::printf(
                "  held_queue read: armed=%d wait_hr=0x%08lX stall=%llu/%llu read=%llu/%llu "
                "boundary=%llu binding=%llu ordered=%d\n",
                controlArmed, (unsigned long)controlWait, (unsigned long long)released,
                (unsigned long long)controlTarget, (unsigned long long)done, (unsigned long long)lastRead,
                (unsigned long long)controlOrder.boundary, (unsigned long long)controlOrder.binding, heldRead);
        }
        return false;
    }
    template <class Reset>
    ReadReset reset_read(Reset reset) {
        if (!alloc || !fence || (lastRead && submittedAllocator != alloc.Get())) return ReadReset::Failed;
        return readGuard.attempt(fence->GetCompletedValue(), lastRead, [&] { return reset(alloc.Get()); });
    }
    bool read_free() {
        if (!read_done(": the fake runtime's read-back")) return false;
        if (FAILED(binding->Signal(fence.Get(), ++fenceValue)) || FAILED(own->Wait(fence.Get(), fenceValue)) ||
            reset_read([](ID3D12CommandAllocator* a) { return a->Reset(); }) != ReadReset::Done ||
            FAILED(list->Reset(alloc.Get(), nullptr)))
            read_failure(": queue ordering or allocator/list reset");
        if (controlArmed) controlBinding = fenceValue;
        ++listResets;
        return true;
    }
    void submit_read() {
        if (FAILED(list->Close())) read_failure(": list close");
        ID3D12CommandList* lists[] = {list.Get()};
        own->ExecuteCommandLists(1, lists);
        if (FAILED(own->Signal(fence.Get(), ++fenceValue))) read_failure(": queue signal");
        lastRead = fenceValue;
        submittedAllocator = alloc.Get();
        ++readSubmissions;
        if (controlArmed) controlOrder.submitted(readSubmissions, controlBinding, lastRead);
    }
    int stallEvery = 0;  // every so many frames our queue is held up for `stallMs` (a Wait of the runtime's on it)
    int stallMs = 0;
    int ends = 0;
    XrSwapchain timeoutChain = XR_NULL_HANDLE;  // every `timeoutEvery`-th wait on its image times out
    int timeoutEvery = 0, timeoutWaits = 0, timeouts = 0;
    int timeoutAfter = 0;          // ... once so many waits on it went through
    int64_t timeoutAskedNs = 0;    // the timeouts the waits that timed out asked for, summed (none is slept)
    std::vector<XrSwapchain> destroyed;
    std::vector<Chain> graveyard;
    std::vector<std::thread> stallers;

    ~FakeXr12() {
        for (std::thread& t : stallers) t.join();
    }
    Chain* of(XrSwapchain h) {
        for (Chain& c : chains)
            if (c.h == h) return &c;
        ++chainErrors;
        return nullptr;
    }
    size_t shown_count() {
        std::lock_guard lock(m);
        return shown.size();
    }
    XrResult create_session(const XrSessionCreateInfo* info, XrSession* s) {
        std::lock_guard lock(m);
        auto* b = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(info->next);
        if (!b || b->type != XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
        if (onlyQueue && b->queue != onlyQueue) {
            ++refused;
            return XR_ERROR_GRAPHICS_DEVICE_INVALID;
        }
        dev = b->device;
        binding = b->queue;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&own))) ||
            FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
            FAILED(
                dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&bindingDrain))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&stall))))
            return XR_ERROR_RUNTIME_FAILURE;
        // A replacement allocator and fence have no previous submission on this session.
        lastRead = drainValue = 0;
        submittedAllocator = nullptr;
        readGuard = {};
        listResets = readSubmissions = 0;
        controlArmed = heldRead = false;
        controlWait = E_PENDING;
        controlTarget = 0;
        controlMs = 0;
        controlOrder = {};
        controlBinding = 0;
        alloc->SetName(L"the fake runtime's read-back allocator");
        list->SetName(L"the fake runtime's read-back list");
        if (FAILED(list->Close())) read_failure(": initial list close");
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 4096;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&readback))))
            read_failure(": read-back buffer creation");
        *s = (XrSession)(uintptr_t)nextHandle++;
        ++sessions;
        return XR_SUCCESS;
    }
    void destroy_session() {
        std::lock_guard lock(m);
        // Only our queue can reach this value. A failed drain must not release its allocator or list.
        if ((!own && (list || alloc)) ||
            (own && (!fence || FAILED(own->Signal(fence.Get(), ++fenceValue)) ||
                     !wait_value(fence.Get(), fenceValue, 5000, ": the fake runtime's session end, our queue") ||
                     fence->GetCompletedValue() != fenceValue)))
            read_failure(": session end before read-back retirement");
        // A session may also end with live chains. Keep their images just as for an explicit destroy.
        for (Chain& c : chains) graveyard.push_back(std::move(c));
        chains.clear();
        list.Reset(), alloc.Reset(), own.Reset(), binding.Reset(), dev.Reset();
    }
    bool renderAsked = true;
    XrResult wait(XrFrameState* st) {
        const XrResult r = frames.wait(st);
        std::lock_guard lock(m);
        renderAsked = st->shouldRender == XR_TRUE;
        return r;
    }
    XrResult end(const XrFrameEndInfo* info) {
        const XrResult r = frames.end();
        if (XR_FAILED(r)) return r;
        std::lock_guard lock(m);
        Shown f;
        f.time = info->displayTime;
        f.at = std::chrono::steady_clock::now().time_since_epoch().count();
        f.layers = info->layerCount;
        f.render = renderAsked;
        for (uint32_t i = 0; i < info->layerCount; ++i) {
            if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD)
                image_of(reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[i])->subImage.swapchain);
            if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION || !readBack) continue;
            if (awaitProjection) {
                const auto start = std::chrono::steady_clock::now();
                const bool complete =
                    SUCCEEDED(binding->Signal(bindingDrain.Get(), ++drainValue)) &&
                    wait_value(bindingDrain.Get(), drainValue, 15000, ": history projection completion");
                const auto duration = std::chrono::steady_clock::now() - start;
                const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
                ++projectionWaits;
                projectionTotalUs += us;
                projectionMaxUs = std::max(projectionMaxUs, us);
                if (duration >= std::chrono::seconds(5) || !complete) {
                    projectionOver5s += duration >= std::chrono::seconds(5);
                    std::printf("  history projection %d: render_wait_us=%lld completed=%d\n", projectionWaits,
                                (long long)us, complete);
                }
                if (!complete) read_failure(": history projection did not complete");
            }
            auto p = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
            if (p->viewCount) f.poseX = p->views[0].pose.position.x;
            for (int e = 0; e < 2; ++e)
                if (ID3D12Resource* t = image_of(p->views[e].subImage.swapchain))
                    (e ? f.redRight : f.red) = read_red(t, (UINT)p->views[e].subImage.imageRect.offset.x);
            if (readRowW && p->viewCount)
                if (ID3D12Resource* t = image_of(p->views[0].subImage.swapchain))
                    f.row = read_row(t, (UINT)p->views[0].subImage.imageRect.offset.x, readRowY, readRowW);
        }
        shown.push_back(f);
        if (awaitProjection) shownChanged.notify_all();
        if (stallEvery && ++ends % stallEvery == 0) stall_ours();
        return r;
    }
    XrResult create_swapchain(const XrSwapchainCreateInfo* info, XrSwapchain* h) {
        std::lock_guard lock(m);
        Chain c;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = info->width;
        d.Height = info->height;
        d.DepthOrArraySize = (UINT16)info->arraySize;
        d.MipLevels = 1;
        d.Format = (DXGI_FORMAT)info->format;
        d.SampleDesc.Count = 1;
        const bool depth = info->format == DXGI_FORMAT_D32_FLOAT;
        d.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        for (int i = 0; i < 3; ++i) {
            ComPtr<ID3D12Resource> t;
            if (FAILED(dev->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &d,
                    depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                    IID_PPV_ARGS(&t))))
                return XR_ERROR_RUNTIME_FAILURE;
            c.images.push_back(t);
        }
        c.h = *h = (XrSwapchain)(uintptr_t)nextHandle++;
        chains.push_back(std::move(c));
        return XR_SUCCESS;
    }
    XrResult destroy_swapchain(XrSwapchain h) {
        std::lock_guard lock(m);
        if (!of(h)) return XR_ERROR_HANDLE_INVALID;
        // The binding's drain must never advance the read-back allocator's fence past an outstanding copy.
        bool timedOut = false;
        if (!binding || !bindingDrain || FAILED(binding->Signal(bindingDrain.Get(), ++drainValue)))
            read_failure(": swapchain drain signal");
        if (!wait_value(bindingDrain.Get(), drainValue, 5000, ": a swapchain's destroy, our queue", &timedOut)) {
            if (!timedOut) read_failure(": swapchain drain failed");
            ++destroyedBusy;
        }
        destroyed.push_back(h);
        // Its images kept alive (a test that destroys one too early must count it, not crash on it): any later use of
        // the handle is a swapchain error.
        for (Chain& c : chains)
            if (c.h == h) graveyard.push_back(std::move(c));
        std::erase_if(chains, [&](const Chain& x) { return x.h == h || x.h == XR_NULL_HANDLE; });
        // Even the early-release control observes the defect at release, not by timing out this drain.
        if (timedOut) read_failure(": swapchain binding still busy at destroy after 5 s (images retained)");
        return XR_SUCCESS;
    }
    XrResult list_images(XrSwapchain h, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* to) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        *count = (uint32_t)c->images.size();
        if (!capacity) return XR_SUCCESS;
        auto* im = reinterpret_cast<XrSwapchainImageD3D12KHR*>(to);
        for (uint32_t i = 0; i < *count; ++i) im[i].texture = c->images[i].Get();
        return XR_SUCCESS;
    }
    XrResult acquire(XrSwapchain h, uint32_t* index) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        if (c->acquired >= 0) ++chainErrors;
        *index = c->next;
        c->acquired = (int)c->next;
        c->next = (c->next + 1) % (uint32_t)c->images.size();
        c->waited = false;
        return XR_SUCCESS;
    }
    XrResult wait_image(XrSwapchain h, XrDuration timeout = 0) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        if (c->acquired < 0 || c->waited) ++chainErrors;
        if (h == timeoutChain && timeoutEvery && ++timeoutWaits > timeoutAfter && timeoutWaits % timeoutEvery == 0) {
            ++timeouts;
            timeoutAskedNs += timeout > 0 ? timeout : 0;
            return XR_TIMEOUT_EXPIRED;  // the image stays acquired, not waited
        }
        c->waited = true;
        return XR_SUCCESS;
    }
    XrResult release(XrSwapchain h) {
        std::lock_guard lock(m);
        Chain* c = of(h);
        if (!c) return XR_ERROR_HANDLE_INVALID;
        if (c->acquired < 0 || !c->waited) ++chainErrors;
        c->last = c->acquired;
        c->acquired = -1;
        ++releaseCalls;
        return releaseResult;
    }

  private:
    ID3D12Resource* image_of(XrSwapchain h) {
        Chain* c = of(h);
        if (!c) return nullptr;
        // The compositor shows the swapchain's last released image, also while another one of it is acquired.
        if (c->last < 0) {
            ++chainErrors;
            return nullptr;
        }
        return c->images[c->last].Get();
    }
    // As a compositor: the binding queue's work so far first (a Signal there, our queue waits for it), then a copy of
    // the texel on a queue of the runtime's own.
    int read_red(ID3D12Resource* t, UINT x) {
        if (!read_free()) return -1;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        src.pResource = t;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256};
        const D3D12_BOX box{x, 0, 0, x + 1, 1, 1};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
        submit_read();
        if (!read_done(": the fake runtime's texel read")) {
            if (timeoutControl) {
                std::lock_guard lock(releaseGuard);
                timeoutControl(*this);
            }
            return -1;
        }
        void* p = nullptr;
        const D3D12_RANGE range{0, 4};
        if (FAILED(readback->Map(0, &range, &p))) read_failure(": texel map");
        const int red = static_cast<const uint8_t*>(p)[0];
        readback->Unmap(0, nullptr);
        return red;
    }
    // A row's red channel, as read_red reads a texel.
    std::vector<uint8_t> read_row(ID3D12Resource* t, UINT x, UINT y, UINT w) {
        std::vector<uint8_t> out;
        if (!w || w > 1024 || !read_free()) return out;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        src.pResource = t;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, 1, 1, (w * 4 + 255) / 256 * 256};
        const D3D12_BOX box{x, y, 0, x + w, y + 1, 1};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
        submit_read();
        if (!read_done(": the fake runtime's row read")) return out;
        void* p = nullptr;
        const D3D12_RANGE range{0, (SIZE_T)w * 4};
        if (FAILED(readback->Map(0, &range, &p))) read_failure(": row map");
        for (UINT i = 0; i < w; ++i) out.push_back(static_cast<const uint8_t*>(p)[4 * i]);
        readback->Unmap(0, nullptr);
        return out;
    }
  public:
    // Our queue held up for a while, as a long pass of the game would: copies on it are late.
    void stall_ours(bool releaseAtEnd = false, bool trackHold = false) {
        const HRESULT queued = binding->Wait(stall.Get(), ++stallValue);
        const bool track = trackHold || timeoutControl;
        if (track) {
            std::lock_guard lock(releaseGuard);
            controlWait = queued;
            controlTarget = stallValue;
            controlMs = stallMs;
            heldRead = false;
            controlOrder = {readSubmissions, 0, lastRead, fenceValue, 0, 0};
            controlArmed = SUCCEEDED(queued) && stallMs == 6000 && stallValue == 1;
            if (FAILED(queued)) read_failure(": queue hold");
        }
        if (releaseAtEnd) return;
        ComPtr<ID3D12Fence> f = stall;
        const uint64_t v = stallValue;
        const int ms = stallMs;
        stallers.emplace_back([guard = track ? &releaseGuard : nullptr, f, v, ms] {
            Sleep((DWORD)ms);
            if (guard) {
                std::lock_guard lock(*guard);
                if (FAILED(f->Signal(v))) read_failure(": queue release");
            } else {
                f->Signal(v);
            }
        });
    }
};

FakeXr12* fakeXr = nullptr;
XrResult XRAPI_CALL fake_create_session(XrInstance, const XrSessionCreateInfo* i, XrSession* s) {
    return fakeXr->create_session(i, s);
}
XrResult XRAPI_CALL fake_wait(XrSession, const XrFrameWaitInfo*, XrFrameState* s) {
    fakeXr->note_call();
    return fakeXr->wait(s);
}
XrResult XRAPI_CALL fake_begin(XrSession, const XrFrameBeginInfo*) {
    fakeXr->note_call();
    return fakeXr->frames.begin();
}
XrResult XRAPI_CALL fake_end(XrSession, const XrFrameEndInfo* i) {
    fakeXr->note_call();
    return fakeXr->end(i);
}
XrResult XRAPI_CALL fake_create_swapchain(XrSession, const XrSwapchainCreateInfo* i, XrSwapchain* h) {
    return fakeXr->create_swapchain(i, h);
}
XrResult XRAPI_CALL fake_destroy_swapchain(XrSwapchain h) {
    return fakeXr->destroy_swapchain(h);
}
XrResult XRAPI_CALL fake_images(XrSwapchain h, uint32_t n, uint32_t* c, XrSwapchainImageBaseHeader* i) {
    return fakeXr->list_images(h, n, c, i);
}
XrResult XRAPI_CALL fake_acquire(XrSwapchain h, const XrSwapchainImageAcquireInfo*, uint32_t* i) {
    fakeXr->note_call();
    return fakeXr->acquire(h, i);
}
XrResult XRAPI_CALL fake_wait_image(XrSwapchain h, const XrSwapchainImageWaitInfo* info) {
    fakeXr->note_call();
    return fakeXr->wait_image(h, info ? info->timeout : 0);
}
XrResult XRAPI_CALL fake_release(XrSwapchain h, const XrSwapchainImageReleaseInfo*) {
    fakeXr->note_call();
    return fakeXr->release(h);
}
// XR_FB_display_refresh_rate's xrGetDisplayRefreshRateFB: the display's rate now.
XrResult XRAPI_CALL fake_display_rate(XrSession, float* hz) {
    *hz = (float)(1e9 / (double)fakeXr->frames.period_now());
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_destroy_space(XrSpace) {
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_view_configuration_views(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t capacity,
                                                  uint32_t* count, XrViewConfigurationView* v) {
    *count = 2;
    for (uint32_t i = 0; i < capacity && i < 2; ++i) {
        v[i].recommendedImageRectWidth = 64;
        v[i].recommendedImageRectHeight = 32;
    }
    return XR_SUCCESS;
}

// The game's queue as the engine gets it in the binding: every call passed on, its Signals and Waits counted.
class CountingQueue final : public ID3D12CommandQueue {
  public:
    explicit CountingQueue(ID3D12CommandQueue* real) : real_(real) {}
    std::atomic<int> waits{0}, signals{0}, executes{0};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(ID3D12CommandQueue) || riid == __uuidof(ID3D12Pageable) ||
            riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12Object) || riid == __uuidof(IUnknown)) {
            *out = this;
            AddRef();
            return S_OK;
        }
        return real_->QueryInterface(riid, out);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }  // owned by the test
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* s, void* d) override {
        return real_->GetPrivateData(g, s, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT s, const void* d) override {
        return real_->SetPrivateData(g, s, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* d) override {
        return real_->SetPrivateDataInterface(g, d);
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR n) override { return real_->SetName(n); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** d) override { return real_->GetDevice(riid, d); }
    void STDMETHODCALLTYPE UpdateTileMappings(ID3D12Resource* r, UINT n, const D3D12_TILED_RESOURCE_COORDINATE* c,
                                              const D3D12_TILE_REGION_SIZE* s, ID3D12Heap* h, UINT rn,
                                              const D3D12_TILE_RANGE_FLAGS* f, const UINT* o, const UINT* rc,
                                              D3D12_TILE_MAPPING_FLAGS fl) override {
        real_->UpdateTileMappings(r, n, c, s, h, rn, f, o, rc, fl);
    }
    void STDMETHODCALLTYPE CopyTileMappings(ID3D12Resource* d, const D3D12_TILED_RESOURCE_COORDINATE* dc,
                                            ID3D12Resource* s, const D3D12_TILED_RESOURCE_COORDINATE* sc,
                                            const D3D12_TILE_REGION_SIZE* r, D3D12_TILE_MAPPING_FLAGS f) override {
        real_->CopyTileMappings(d, dc, s, sc, r, f);
    }
    void STDMETHODCALLTYPE ExecuteCommandLists(UINT n, ID3D12CommandList* const* l) override {
        ++executes;
        real_->ExecuteCommandLists(n, l);
    }
    void STDMETHODCALLTYPE SetMarker(UINT m, const void* d, UINT s) override { real_->SetMarker(m, d, s); }
    void STDMETHODCALLTYPE BeginEvent(UINT m, const void* d, UINT s) override { real_->BeginEvent(m, d, s); }
    void STDMETHODCALLTYPE EndEvent() override { real_->EndEvent(); }
    HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence* f, UINT64 v) override {
        ++signals;
        return real_->Signal(f, v);
    }
    HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence* f, UINT64 v) override {
        ++waits;
        return real_->Wait(f, v);
    }
    HRESULT STDMETHODCALLTYPE GetTimestampFrequency(UINT64* f) override { return real_->GetTimestampFrequency(f); }
    HRESULT STDMETHODCALLTYPE GetClockCalibration(UINT64* g, UINT64* c) override {
        return real_->GetClockCalibration(g, c);
    }
    D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() override { return real_->GetDesc(); }

  private:
    ID3D12CommandQueue* real_;
    std::atomic<ULONG> refs_{1};
};

}  // namespace
