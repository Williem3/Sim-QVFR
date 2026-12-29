// Offline check of the D3D12 paced frame generator's picture (layer/framegen_paced_d3d12/picture.h) and of the lease
// on the core's input rings (engine/multiview/framegen_lease.h), on a WARP device with the D3D12 debug layer on:
// - the lease on real ring entries: a copy goes past a leased one, none free when all are, free again once the reader's
//   fence passes, all let go at the session's end; an entry written again after it was handed is refused (control: that
//   check off);
// - whatever else the picture decides per frame, in the sections below.
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_warp_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>

#include "engine/d3d12_multiview.h"
#include "engine/multiview/framegen_lease.h"
#include "test_util.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace mv12 = simqvfr::mv12;
constexpr const char* kName = "framegen_paced_d3d12_picture";

ComPtr<ID3D12Device> device;
ComPtr<ID3D12Fence> fence;

void gate(const char* name, bool ok, const std::string& values, const char* why) {
    char what[512];
    std::snprintf(what, sizeof(what), "%s gate %s: %s -> %s%s%s", kName, name, values.c_str(), ok ? "PASS" : "CHECK (",
                  ok ? "" : why, ok ? "" : ")");
    check(ok, what);
}
void control(const char* name, bool failed, const std::string& values) {
    char what[512];
    std::snprintf(what, sizeof(what), "%s gate %s control: %s -> %s", kName, name, values.c_str(),
                  failed ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(failed, what);
}
std::string n(uint64_t v) {
    return std::to_string(v);
}

// The newest entry of view 0 as framegen_view hands it.
ID3D12Resource* handed() {
    mv12::FramegenView v;
    return mv12::framegen_view(0, v) ? v.motion : nullptr;
}

void lease_ring() {
    printf(" the lease on the core's rings\n");
    mv12::set_framegen_for_tests(true);
    mv12::framegen_ring_for_tests(0, device.Get(), 2);  // entries 0-2, the newest 2, the next copy into 2
    const mv12::FgLeaseCounts c0 = mv12::framegen_lease_counts();
    ID3D12Resource* two = handed();
    const bool leased = mv12::framegen_lease(two, fence.Get(), mv12::kFgLeaseHeld) == mv12::FgLeaseResult::Leased;
    const int past = mv12::framegen_copy_for_tests(0);  // past 2 (leased) into 0
    ID3D12Resource* zero = handed();
    mv12::framegen_lease(zero, fence.Get(), mv12::kFgLeaseHeld);
    const int next = mv12::framegen_copy_for_tests(0);  // into 1
    ID3D12Resource* one = handed();
    mv12::framegen_lease(one, fence.Get(), mv12::kFgLeaseHeld);
    const int none = mv12::framegen_copy_for_tests(0);  // all three leased
    const mv12::FgLeaseCounts c1 = mv12::framegen_lease_counts();
    gate("lease_skip",
         leased && past == 0 && next == 1 && none == -1 && c1.skipped == c0.skipped + 1 &&
             c1.noneFree == c0.noneFree + 1,
         "leased=" + n(leased) + " past_a_leased_entry_into=" + std::to_string(past) + " then=" + std::to_string(next) +
             " all_leased=" + std::to_string(none) + " skipped=" + n(c1.skipped - c0.skipped) +
             " none_free=" + n(c1.noneFree - c0.noneFree),
         "a copy into a leased entry, or one copied when none was free");

    // Entry 1 read until the fence reaches 5: busy before, free after.
    const uint64_t at = fence->GetCompletedValue() + 5;
    mv12::framegen_lease(one, fence.Get(), at);
    const int before = mv12::framegen_copy_for_tests(0);
    fence->Signal(at);
    const int after = mv12::framegen_copy_for_tests(0);
    gate("lease_fence", before == -1 && after == 1,
         "before_the_fence=" + std::to_string(before) + " after_the_fence=" + std::to_string(after),
         "the entry not free once the reader's fence passed, or free before");

    // Entry 1 was written again after it was handed (the copy just above): its lease is refused.
    const mv12::FgLeaseResult again = mv12::framegen_lease(one, fence.Get(), mv12::kFgLeaseHeld);
    const mv12::FgLeaseCounts c2 = mv12::framegen_lease_counts();
    gate("lease_rewritten", again == mv12::FgLeaseResult::Rewritten && c2.rewritten == c1.rewritten + 1,
         "result=" + std::to_string((int)again) + " rewritten=" + n(c2.rewritten - c1.rewritten),
         "a lease on an entry that holds the next frame by now");
    mv12::set_lease_check_for_tests(false);
    const mv12::FgLeaseResult unchecked = mv12::framegen_lease(one, fence.Get(), mv12::kFgLeaseHeld);
    mv12::set_lease_check_for_tests(true);
    control("lease_rewritten", unchecked == mv12::FgLeaseResult::Leased,
            "the seq check off: result=" + std::to_string((int)unchecked) +
                " (leased: frame N's poses with N+1's vectors)");

    mv12::framegen_leases_end();
    const int freed = mv12::framegen_copy_for_tests(0);
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = d.Height = 8;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R16G16_FLOAT;
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> mine;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    IID_PPV_ARGS(&mine));
    const mv12::FgLeaseResult notRing = mv12::framegen_lease(mine.Get(), fence.Get(), mv12::kFgLeaseHeld);
    gate(
        "lease_end", freed == 2 && notRing == mv12::FgLeaseResult::NotRing,
        "after_leases_end_the_next_copy_into=" + std::to_string(freed) + " own_texture=" + std::to_string((int)notRing),
        "a lease left after the session's end, or a texture of the mod's own taken for a ring entry");
    mv12::framegen_ring_for_tests(0, nullptr, 0);
    mv12::set_framegen_for_tests(false);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
        FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        check(false, "a WARP device");
        return test_result();
    }
    lease_ring();
    return test_result();
}
