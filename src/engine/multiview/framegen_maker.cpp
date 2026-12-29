// Frame generation's eye rings of a new size, made on a thread of their own: see framegen_maker.h.
#include "engine/multiview/framegen_maker.h"

#include <windows.h>

#include <algorithm>
#include <memory>

#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/core.h"
#include "engine/multiview/resource_guard.h"
#include "log.h"

namespace simqvfr::mv12 {
namespace impl {

FgMaker fgMakers[4];

FgMaker::State FgMaker::want(SizeKey key, const FgRingFormats& f, uint64_t frame,
                             const std::function<bool(ID3D12Resource*)>& leased, FgRingSet& in) {
    bool swap = false;
    if (thread_.joinable() && done_.load(std::memory_order_acquire)) {
        thread_.join();
        if (ok_) {
            in = std::move(made_);
            swap = true;
            retryMs_ = kRetryFirstMs;
        } else {
            retryAtMs_ = GetTickCount64() + retryMs_;  // (asked again then, doubling)
            retryMs_ = std::min(retryMs_ * 2, kRetryMaxMs);
        }
        made_ = FgRingSet{};
        if (plan_.made(making_, ok_)) start(plan_.to_make(), f);
    }
    // A size that couldn't be made: asked again once its time came.
    if (plan_.failed() && retryAtMs_ && GetTickCount64() >= retryAtMs_) {
        plan_.forget_failed();
        failSaid = false;
        retryAtMs_ = 0;
    }
    // The ring let go before is read no more: the next size may be made. (Not in the call that swapped: the ring it
    // let go is handed to let_go after it.)
    if (!swap && plan_.letting_go() && frame >= letGoUntil_) {
        bool read = false;
        for (ID3D12Resource* r : letGo_) read = read || leased(r);
        if (!read) {
            plan_.freed();
            letGo_.clear();
        }
    }
    switch (plan_.ask(key)) {
        case SizePlan::Ask::Use:
            return swap ? State::Swap : State::Ready;
        case SizePlan::Ask::Start:
            start(plan_.to_make(), f);
            return swap ? State::Swap : State::Waiting;
        case SizePlan::Ask::Making:
            return swap ? State::Swap : State::Waiting;
        case SizePlan::Ask::Failed:
            return swap ? State::Swap : State::Failed;
    }
    return State::Waiting;
}

void FgMaker::let_go(std::vector<ID3D12Resource*> old, uint64_t until) {
    letGo_ = std::move(old);
    letGoUntil_ = until;
}

void FgMaker::start(SizeKey key, const FgRingFormats& f) {
    if (thread_.joinable()) thread_.join();  // (done: made() is called only once it is)
    making_ = key;
    makingFormats_ = f;
    ok_ = false;
    done_.store(false, std::memory_order_release);
    const int failAfter = failAfterForTests;
    const bool keep = keepBookingsForTests;
    thread_ = std::thread([this, key, f, failAfter, keep] {
        SetThreadDescription(GetCurrentThread(), L"Sim-QVFR frame generation ring maker");
        const Own own;  // (our creations: never taken for the game's)
        ok_ = fg_ring_make(made_, key, f, failAfter, keep);
        done_.store(true, std::memory_order_release);
    });
}

bool fg_ring_make(FgRingSet& set, SizeKey key, const FgRingFormats& f, int failAfter, bool keepBookings) {
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    int made = 0;
    const auto one = [&](ComPtr<ID3D12Resource>& t, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
        if (failAfter >= 0 && made >= failAfter) return false;
        const bool ok = fg_texture(t, key.w, key.h, format, rest, flags);
        made += ok;
        return ok;
    };
    bool ok = true;
    for (int i = 0; i < kFgRing && ok; ++i)
        ok = one(set.motion[i], f.motion, f.motionFlags) && one(set.depth[i], f.depth, D3D12_RESOURCE_FLAG_NONE) &&
             (f.reactive == DXGI_FORMAT_UNKNOWN || one(set.reactive[i], f.reactive, D3D12_RESOURCE_FLAG_NONE));
    if (ok) return true;
    // (what it had made let go, its bookings given back: a failure books nothing for good)
    for (int i = 0; i < kFgRing; ++i)
        for (ComPtr<ID3D12Resource>* t :
             {std::addressof(set.motion[i]), std::addressof(set.depth[i]), std::addressof(set.reactive[i])})
            if (*t) {
                if (!keepBookings) vram_unmade(kVramFramegen, alloc_bytes(device.Get(), (*t)->GetDesc()));
                t->Reset();
            }
    return false;
}

void FgMaker::stop() {
    if (thread_.joinable()) thread_.join();
    // (textures made and not put in place: released here, the memory guard told)
    for (int i = 0; i < kFgRing; ++i)
        for (ComPtr<ID3D12Resource>* t :
             {std::addressof(made_.motion[i]), std::addressof(made_.depth[i]), std::addressof(made_.reactive[i])})
            if (*t) {
                vram_unmade(kVramFramegen, alloc_bytes(device.Get(), (*t)->GetDesc()));
                t->Reset();
            }
    const bool rule = plan_.rule;
    plan_ = SizePlan(rule);
    letGo_.clear();
    letGoUntil_ = 0;
    lastW = lastH = 0;
    failSaid = false;
    retryAtMs_ = 0;
    retryMs_ = kRetryFirstMs;
    done_.store(false, std::memory_order_release);
}

}  // namespace impl
}  // namespace simqvfr::mv12
