#include "engine/gpu_marks.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include "log.h"

namespace simqvfr::gpu_marks {
namespace {

using Microsoft::WRL::ComPtr;

constexpr uint64_t kRing = 8192;  // marks remembered (labels by value)
struct Mark {
    std::atomic<const char*> label{nullptr};
    std::atomic<uint64_t> detail{0}, value{0};
};
Mark ring[kRing];
ComPtr<ID3D11Fence> fence;
ComPtr<ID3D11DeviceContext4> context4;
std::atomic<uint64_t> issued{0};
std::atomic<unsigned> armedFrames{0};
std::string tagText = "gpu marks";
std::thread watcher;
std::mutex waitMutex;
std::condition_variable waitCv;
bool quit = false;

const char* label_of(uint64_t v, uint64_t& detail) {
    const Mark& m = ring[v % kRing];
    if (m.value.load(std::memory_order_acquire) != v) {
        detail = 0;
        return "(overwritten)";
    }
    detail = m.detail.load(std::memory_order_relaxed);
    const char* l = m.label.load(std::memory_order_relaxed);
    return l ? l : "?";
}

void log_around(uint64_t completed, uint64_t top, const char* why) {
    std::string text;
    char b[160];
    const uint64_t from = completed > 6 ? completed - 6 : 1;
    for (uint64_t v = from; v <= completed && v; ++v) {
        uint64_t d;
        const char* l = label_of(v, d);
        std::snprintf(b, sizeof(b), "%s%llu %s %llu (done)", text.empty() ? "" : "; ", static_cast<unsigned long long>(v), l,
                      static_cast<unsigned long long>(d));
        text += b;
    }
    for (uint64_t v = completed + 1; v <= top && v <= completed + 12; ++v) {
        uint64_t d;
        const char* l = label_of(v, d);
        std::snprintf(b, sizeof(b), "%s%llu %s %llu", text.empty() ? "" : "; ", static_cast<unsigned long long>(v), l,
                      static_cast<unsigned long long>(d));
        text += b;
    }
    logf("%s: %s; the GPU passed mark %llu of %llu issued: %s", tagText.c_str(), why,
         static_cast<unsigned long long>(completed), static_cast<unsigned long long>(top), text.c_str());
}

void watch() {
    uint64_t lastCompleted = 0, stalledSince = 0, reportedAt = ~0ull;
    auto stallStart = std::chrono::steady_clock::now();
    bool removedLogged = false;
    for (;;) {
        {
            std::unique_lock lock(waitMutex);
            if (waitCv.wait_for(lock, std::chrono::milliseconds(200), [] { return quit; }))
                return;
        }
        const uint64_t top = issued.load(std::memory_order_acquire);
        if (!top)
            continue;
        const uint64_t done = fence->GetCompletedValue();
        if (done == UINT64_MAX) {  // the device is removed
            if (!removedLogged)
                log_around(lastCompleted, top, "the device was removed");
            removedLogged = true;
            continue;
        }
        const auto now = std::chrono::steady_clock::now();
        if (done != lastCompleted || done >= top) {
            lastCompleted = done;
            stalledSince = done;
            stallStart = now;
            continue;
        }
        // Not moved: work pending and the fence standing still.
        const double s = std::chrono::duration<double>(now - stallStart).count();
        if (s >= 1.5 && reportedAt != stalledSince) {
            reportedAt = stalledSince;
            char why[96];
            std::snprintf(why, sizeof(why), "the GPU has not moved for %.1f s", s);
            log_around(done, top, why);
        }
    }
}

}  // namespace

bool start(ID3D11Device* device, const char* tag) {
    if (fence || !device)
        return fence != nullptr;
    ComPtr<ID3D11Device5> d5;
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d5))) || FAILED(ctx.As(&context4)) ||
        FAILED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        context4.Reset();
        fence.Reset();
        logf("%s: no D3D11.4 fence on this device: off", tag ? tag : "gpu marks");
        return false;
    }
    if (tag)
        tagText = tag;
    quit = false;
    watcher = std::thread(watch);
    logf("%s: on (a fence signalled at labelled points while armed; a stall over 1.5 s or a removed device logs where the "
         "GPU stopped)",
         tagText.c_str());
    return true;
}

void stop() {
    if (!fence)
        return;
    {
        std::lock_guard lock(waitMutex);
        quit = true;
    }
    waitCv.notify_all();
    if (watcher.joinable())
        watcher.join();
    fence.Reset();
    context4.Reset();
}

void arm(unsigned frames) {
    if (fence)
        armedFrames.store(frames, std::memory_order_relaxed);
}
bool armed() { return fence && armedFrames.load(std::memory_order_relaxed) > 0; }

void mark(ID3D11DeviceContext* context, const char* label, uint64_t detail) {
    if (!armed() || !context)
        return;
    ComPtr<ID3D11DeviceContext4> c4;
    if (context != context4.Get()) {  // only the immediate context (a deferred one's order isn't the GPU's)
        if (FAILED(context->QueryInterface(IID_PPV_ARGS(&c4))) || c4.Get() != context4.Get())
            return;
    }
    const uint64_t v = issued.load(std::memory_order_relaxed) + 1;
    Mark& m = ring[v % kRing];
    m.label.store(label, std::memory_order_relaxed);
    m.detail.store(detail, std::memory_order_relaxed);
    m.value.store(v, std::memory_order_release);
    if (SUCCEEDED(context4->Signal(fence.Get(), v)))
        issued.store(v, std::memory_order_release);
}

void frame_end(ID3D11DeviceContext* context, uint64_t frame) {
    if (!armed())
        return;
    mark(context, "frame end", frame);
    armedFrames.fetch_sub(1, std::memory_order_relaxed);
}

}  // namespace simqvfr::gpu_marks
