// Frame generation's eye rings of a new size, made on a thread of their own: see framegen_maker.h.
#include "engine/multiview/framegen_maker.h"

#include <windows.h>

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
        }
        made_ = FgRingSet{};
        if (plan_.made(making_, ok_)) start(plan_.to_make(), f);
    }
    // The ring let go before is read no more: the next size may be made.
    if (plan_.letting_go() && frame >= letGoUntil_) {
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
    thread_ = std::thread([this, key, f] {
        SetThreadDescription(GetCurrentThread(), L"Sim-QVFR frame generation ring maker");
        const Own own;  // (our creations: never taken for the game's)
        const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        bool ok = true;
        for (int i = 0; i < kFgRing && ok; ++i) {
            ok = fg_texture(made_.motion[i], key.w, key.h, f.motion, rest, f.motionFlags) &&
                 fg_texture(made_.depth[i], key.w, key.h, f.depth, rest, D3D12_RESOURCE_FLAG_NONE) &&
                 (f.reactive == DXGI_FORMAT_UNKNOWN ||
                  fg_texture(made_.reactive[i], key.w, key.h, f.reactive, rest, D3D12_RESOURCE_FLAG_NONE));
        }
        ok_ = ok;
        done_.store(true, std::memory_order_release);
    });
}

void FgMaker::stop() {
    if (thread_.joinable()) thread_.join();
    // (textures made and not put in place: released here, the memory guard told)
    for (int i = 0; i < kFgRing; ++i)
        for (ComPtr<ID3D12Resource>* t : {&made_.motion[i], &made_.depth[i], &made_.reactive[i]})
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
    done_.store(false, std::memory_order_release);
}

}  // namespace impl
}  // namespace simqvfr::mv12
