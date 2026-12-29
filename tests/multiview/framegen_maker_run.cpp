// Frame generation's ring makers (engine/multiview/framegen_maker.h) on the service's WARP session: the real FgMaker
// with its thread and the memory guard's bookings.
//   sizes_20   20 ring sizes one after the other, the old ring leased 3 frames after its swap: never more than two sizes
//              of rings alive (in place, being made, let go but still leased), the newest in place at the end. Control:
//              the size rule off.
//   bookings   a make that fails partway gives back what it booked. Control: the old fault (its bookings kept).
#include "multiview/framegen_maker_run.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/framegen_maker.h"
#include "engine/multiview/resource_guard.h"

namespace mv12test {

namespace {

namespace mi = simqvfr::mv12::impl;
using simqvfr::mv12::SizeKey;

const mi::FgRingFormats kFormats{DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_NONE};

void let_go(mi::FgRingSet& s) {  // (the test's own: given back to the guard as the grave does)
    for (int i = 0; i < mi::kFgRing; ++i)
        for (ComPtr<ID3D12Resource>* t :
             {std::addressof(s.motion[i]), std::addressof(s.depth[i]), std::addressof(s.reactive[i])})
            if (*t) {
                mi::vram_unmade(mi::kVramFramegen, mi::alloc_bytes(mi::device.Get(), (*t)->GetDesc()));
                t->Reset();
            }
}

struct SizesRun {
    int aliveMax = 0, swaps = 0;
    bool newest = false;
};
SizesRun sizes_run(bool rule) {
    SizesRun r;
    mi::FgMaker m;
    m.set_rule(rule);
    mi::FgRingSet ring;
    struct Held {
        uint64_t until;
        mi::FgRingSet set;
    };
    std::vector<Held> held;  // old rings still leased
    SizeKey last;
    for (uint64_t frame = 1; frame <= 160; ++frame) {
        if (frame <= 20) last = mi::fg_ring_key(16 + 4 * static_cast<uint32_t>(frame), 16, kFormats);
        const auto leased = [&](ID3D12Resource* res) {
            for (const Held& h : held)
                for (int i = 0; i < mi::kFgRing; ++i)
                    if (h.set.motion[i].Get() == res || h.set.depth[i].Get() == res) return true;
            return false;
        };
        mi::FgRingSet in;
        if (m.want(last, kFormats, frame, leased, in) == mi::FgMaker::State::Swap) {
            std::vector<ID3D12Resource*> old;
            for (int i = 0; i < mi::kFgRing; ++i)
                for (ComPtr<ID3D12Resource>* t : {std::addressof(ring.motion[i]), std::addressof(ring.depth[i])})
                    if (*t) old.push_back(t->Get());
            if (!old.empty()) held.push_back({frame + 3, std::move(ring)});
            ring = std::move(in);
            m.let_go(std::move(old), frame);
            ++r.swaps;
        }
        for (size_t i = 0; i < held.size();)
            if (held[i].until <= frame) {
                let_go(held[i].set);
                held.erase(held.begin() + static_cast<long>(i));
            } else {
                ++i;
            }
        const int alive = (ring.motion[0] ? 1 : 0) + static_cast<int>(held.size()) + (m.making() ? 1 : 0);
        r.aliveMax = std::max(r.aliveMax, alive);
        Sleep(1);  // (the maker's thread runs meanwhile)
    }
    r.newest = ring.motion[0] && ring.motion[0]->GetDesc().Width == last.w;
    m.stop();
    let_go(ring);
    for (Held& h : held) let_go(h.set);
    return r;
}

// A make that fails after `failAfter` textures: the guard's bookings before and after it.
uint64_t bookings_after_failure(bool keep, uint64_t& before) {
    before = simqvfr::mv12::vram_counted_for_tests(mi::kVramFramegen);
    mi::FgMaker m;
    m.failAfterForTests = 4;
    m.keepBookingsForTests = keep;
    const SizeKey key = mi::fg_ring_key(64, 32, kFormats);
    const auto none = [](ID3D12Resource*) { return false; };
    mi::FgRingSet in;
    m.want(key, kFormats, 1, none, in);
    for (int i = 0; i < 2000 && m.making(); ++i) Sleep(1);
    m.want(key, kFormats, 2, none, in);  // (its result taken: failed)
    m.stop();
    return simqvfr::mv12::vram_counted_for_tests(mi::kVramFramegen);
}

}  // namespace

void framegen_maker_checks() {
    const SizesRun r = sizes_run(true);
    const bool ok = r.aliveMax <= 2 && r.newest && r.swaps > 0;
    std::printf("ace gate p1-framegen-maker sizes_20: alive_max=%d swaps=%d newest_in_place=%d -> %s\n", r.aliveMax,
                r.swaps, r.newest ? 1 : 0, ok ? "PASS" : "CHECK (sizes piled up, or the newest never came)");
    check(ok, "framegen maker: 20 sizes in a row, never more than two rings alive, the newest in place");
    const SizesRun c = sizes_run(false);
    const bool piled = c.aliveMax > 2;
    std::printf("ace gate p1-framegen-maker sizes_20 control: fault=no_rule alive_max=%d -> %s\n", c.aliveMax,
                piled ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
    check(piled, "framegen maker control: without the size rule rings pile up");
    uint64_t b0 = 0, k0 = 0;
    const uint64_t b1 = bookings_after_failure(false, b0);
    const bool booked = b1 == b0;
    std::printf(
        "ace gate p1-framegen-maker bookings: a make failing after 4 textures: booked %llu before, %llu after -> %s\n",
        static_cast<unsigned long long>(b0), static_cast<unsigned long long>(b1),
        booked ? "PASS" : "CHECK (a failed make kept its bookings)");
    check(booked, "framegen maker: a failed make gives back what it booked");
    const uint64_t k1 = bookings_after_failure(true, k0);
    const bool kept = k1 != k0;
    std::printf("ace gate p1-framegen-maker bookings control: fault=keep_bookings %llu before, %llu after -> %s\n",
                static_cast<unsigned long long>(k0), static_cast<unsigned long long>(k1),
                kept ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
    check(kept, "framegen maker control: the old fault keeps a failed make's bookings");
    if (k1 > k0) mi::vram_unmade(mi::kVramFramegen, k1 - k0);  // (the control's own, given back)
}

}  // namespace mv12test
