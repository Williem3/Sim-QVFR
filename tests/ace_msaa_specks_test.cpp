// Offline check of the veil fix (engine/d3d12_multiview_live_veil.h): a focus view's veil sample lands on the same place
// of the scene with the eyes drawn live (packed into the region) as at the launch size; the maths for ACE's 1444x1160
// eye at shares 90, 60, 30%, and the core's veil resample shader on WARP over a veil laid out as the live eyes leave it
// (the scene's place in each texel, garbage outside the region). Control: the launch-size constants under live eyes
// read other places and the garbage. (recon: ace/four-views-msaa-live-specks)
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <vector>

#include "engine/d3d12_multiview_live_eyes.h"
#include "engine/d3d12_multiview_live_veil.h"
#include "test_util.h"

namespace {

namespace mv = simqvfr::mv12;
using Microsoft::WRL::ComPtr;

constexpr uint32_t kEyeW = 1444, kEyeH = 1160, kFocusW = 600, kFocusH = 500;
// The resample's constants as resample_veil fills them at the launch size: two focus boxes in the lower half of each
// eye (the rows the live region cuts), 0.8 eye pixels a focus pixel; our texture the veil's (half the atlas).
void launch_constants(float (&c)[20]) {
    const float k = 0.8f;
    const float v[20] = {2.0f * kEyeW, kEyeH,          kFocusW, kFocusH, 0, 400, 700, 0,
                         kFocusW,      kEyeW + 380.0f, 700,     0,       k, k,   k,   k,
                         kEyeW,        kEyeH / 2.0f,   0,       0};
    std::memcpy(c, v, sizeof(c));
}
// The shader's map for an atlas pixel `a` of the target (a focus view's): the eye atlas pixel it reads.
bool eye_pixel(const float (&c)[20], double ax, double ay, double& px, double& py, int& eye) {
    if (ay >= c[3] || ax >= 2 * c[2]) return false;
    eye = ax >= c[2] ? 1 : 0;
    const float* e = c + 4 + 4 * eye;
    px = e[1] + (ax - e[0]) * c[12 + 2 * eye];
    py = e[2] + ay * c[13 + 2 * eye];
    return true;
}
// That pixel's place in the scene: the eye's own [0, 1) uv, the eye packed at e x w, w x h.
void scene_of(double px, double py, int eye, double w, double h, double& u, double& v) {
    u = (px - eye * w) / w;
    v = py / h;
}

// The maths: at 90, 60, 30% each focus pixel's veil sample on the scene's same place live as at the launch size.
void map_checks() {
    for (const double share : {0.9, 0.6, 0.3}) {
        const mv::LiveEyes le = mv::live_eye_size(kEyeW, kEyeH, share, share);
        float launch[20], live[20];
        launch_constants(launch);
        std::memcpy(live, launch, sizeof(live));
        mv::veil_live_map(live, kEyeW, kEyeH, le.w, le.h);
        double worst = 0, control = 0;
        for (double ay = 0.5; ay < kFocusH; ay += 7)
            for (double ax = 0.5; ax < 2 * kFocusW; ax += 7) {
                double px, py, qx, qy, u0, v0, u1, v1;
                int e0, e1;
                eye_pixel(launch, ax, ay, px, py, e0);
                eye_pixel(live, ax, ay, qx, qy, e1);
                scene_of(px, py, e0, kEyeW, kEyeH, u0, v0);
                scene_of(qx, qy, e1, le.w, le.h, u1, v1);
                worst = std::max({worst, std::fabs(u0 - u1), std::fabs(v0 - v1)});
                scene_of(px, py, e0, le.w, le.h, u1, v1);  // (the launch constants read in the live layout)
                control = std::max({control, std::fabs(u0 - u1), std::fabs(v0 - v1)});
            }
        const bool ok = worst < 1e-5;
        std::printf(
            "ace_msaa_specks gate veil map %.0f%%: region %ux%u, the scene place a focus pixel's veil sample shows, "
            "live "
            "against the launch size: off by at most %.2e; the launch constants read live off by %.3f -> %s\n",
            share * 100, le.w, le.h, worst, control, ok ? "PASS" : "CHECK");
        check(ok, "veil fix: a focus view's veil sample on the same scene place live and at the launch size");
        std::printf(
            "ace_msaa_specks gate veil map %.0f%% control: the launch constants under live eyes, off by %.3f -> "
            "%s\n",
            share * 100, control, control > 0.01 ? "FAIL as it must" : "CHECK");
        check(control > 0.01, "veil fix: the control: unmapped constants read another place live");
    }
    float launch[20], same[20];
    launch_constants(launch);
    std::memcpy(same, launch, sizeof(same));
    mv::veil_live_map(same, kEyeW, kEyeH, kEyeW, kEyeH);  // (the launch size itself: the constants unchanged)
    const bool unchanged = std::memcmp(same, launch, sizeof(same)) == 0;
    std::printf("ace_msaa_specks gate veil map launch size: the constants byte for byte as before=%d -> %s\n",
                unchanged ? 1 : 0, unchanged ? "PASS" : "CHECK");
    check(unchanged, "veil fix: at the launch size the map leaves the constants as they are");
}

// An odd region, 54x43 of a 90x72 eye (both eyes 180x72): the veil map lands on the same scene place, and the rooms'
// outside rects (live_outside_room, what the resolve clear copies zeros into) at mips 0-2 take every texel lying wholly
// outside the region and none with any part of it inside. Control: rects rounded down at mip 2 (the region's floor)
// would clear texels the region still covers.
void odd_checks() {
    mv::LiveEyes le;
    le.launchW = 90, le.launchH = 72, le.w = 54, le.h = 43;
    float c[20] = {180, 72, 30, 20, 0, 10, 40, 0, 30, 90 + 12, 40, 0, 0.9f, 0.9f, 0.9f, 0.9f, 180, 72, 0, 0};
    float m[20];
    std::memcpy(m, c, sizeof(m));
    mv::veil_live_map(m, 90, 72, 54, 43);
    double worst = 0;
    for (double ay = 0.5; ay < 20; ay += 1)
        for (double ax = 0.5; ax < 60; ax += 1) {
            double px, py, qx, qy, u0, v0, u1, v1;
            int e0, e1;
            eye_pixel(c, ax, ay, px, py, e0);
            eye_pixel(m, ax, ay, qx, qy, e1);
            scene_of(px, py, e0, 90, 72, u0, v0);
            scene_of(qx, qy, e1, 54, 43, u1, v1);
            worst = std::max({worst, std::fabs(u0 - u1), std::fabs(v0 - v1)});
        }
    int missed = 0, over = 0, overFloor = 0;
    for (uint32_t mip = 0; mip <= 2; ++mip) {
        D3D12_RECT out[2] = {};
        const uint32_t n = mv::live_outside_room(le, 180, 72, mip, out);
        const uint32_t w = 180 >> mip, h = 72 >> mip, s = 1u << mip;
        const uint32_t rw = mv::live_move_x(le, 180, 180), rh = mv::live_move_y(le, 72, 72);  // (the region, px)
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                bool in = false;
                for (uint32_t k = 0; k < n; ++k)
                    in = in || (static_cast<LONG>(x) >= out[k].left && static_cast<LONG>(x) < out[k].right &&
                                static_cast<LONG>(y) >= out[k].top && static_cast<LONG>(y) < out[k].bottom);
                const bool whollyOut = x * s >= rw || y * s >= rh;
                missed += whollyOut && !in ? 1 : 0;
                over += !whollyOut && in ? 1 : 0;
                if (mip == 2) overFloor += !whollyOut && (x >= rw / s || y >= rh / s) ? 1 : 0;
            }
    }
    const bool ok = worst < 1e-5 && missed == 0 && over == 0;
    std::printf(
        "ace_msaa_specks gate odd region 54x43 of 90x72: veil map off by %.2e; outside rects at mips 0-2: texels "
        "wholly "
        "outside missed=%d, texels with a part inside taken=%d -> %s\n",
        worst, missed, over, ok ? "PASS" : "CHECK");
    check(ok, "odd region: the veil map and the outside rects at a region of no whole block");
    std::printf(
        "ace_msaa_specks gate odd region control: rects rounded down at mip 2 would take %d texel(s) the region "
        "covers -> %s\n",
        overFloor, overFloor > 0 ? "FAIL as it must" : "CHECK");
    check(overFloor > 0, "odd region: the control: a floor at the region's edge clears texels it still covers");
}

// WARP: the core's veil resample over a veil as the live eyes leave it at 30% (each texel the scene place it shows,
// 50 outside the region): with the mapped constants every focus pixel reads its launch place and no garbage; control:
// the launch constants read the garbage below the region.
void warp_checks() {
    ComPtr<IDXGIFactory4> f;
    ComPtr<IDXGIAdapter> a;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumWarpAdapter(IID_PPV_ARGS(&a))) ||
        FAILED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "veil fix on WARP: a device");
        return;
    }
    ComPtr<ID3DBlob> code, err, blob;
    if (FAILED(D3DCompile(mv::kVeilResample, sizeof(mv::kVeilResample) - 1, "veil", nullptr, nullptr, "main", "cs_5_0",
                          0, 0, &code, &err))) {
        check(false, "veil fix on WARP: the core's shader compiles");
        return;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 20};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pso;
    dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    const mv::LiveEyes le = mv::live_eye_size(kEyeW, kEyeH, 0.3, 0.3);
    constexpr UINT kW = kEyeW, kH = kEyeH / 2;  // (the veil: half the atlas)
    std::vector<float> texels(static_cast<size_t>(kW) * kH * 4);
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            const double ax = (x + 0.5) * 2, ay = (y + 0.5) * 2;
            float* t = &texels[(static_cast<size_t>(y) * kW + x) * 4];
            const int eye = ax < le.w ? 0 : 1;
            if (ax >= 2.0 * le.w || ay >= le.h) {
                t[0] = t[1] = t[2] = 50, t[3] = 1;
                continue;
            }
            t[0] = static_cast<float>((ax - eye * le.w) / le.w), t[1] = static_cast<float>(ay / le.h);
            t[2] = static_cast<float>(eye), t[3] = 1;
        }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kW,
                           kH,
                           1,
                           1,
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> veil, out, upload, back;
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                 IID_PPV_ARGS(&veil));
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                 IID_PPV_ARGS(&out));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                 IID_PPV_ARGS(&upload));
    dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                 IID_PPV_ARGS(&back));
    {
        uint8_t* m = nullptr;
        upload->Map(0, nullptr, reinterpret_cast<void**>(&m));
        for (UINT y = 0; y < kH; ++y)
            std::memcpy(m + static_cast<size_t>(y) * fp.Footprint.RowPitch, &texels[static_cast<size_t>(y) * kW * 4],
                        kW * 16);
        upload->Unmap(0, nullptr);
    }
    ComPtr<ID3D12DescriptorHeap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateShaderResourceView(veil.Get(), nullptr, h);
    h.ptr += step;
    dev->CreateUnorderedAccessView(out.Get(), nullptr, nullptr, h);
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> l;
    ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&l));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    uint64_t value = 0;
    bool first = true;
    auto run = [&](const float (&c)[20]) {
        if (!first) {
            al->Reset();
            l->Reset(al.Get(), nullptr);
        }
        if (first) {
            const D3D12_TEXTURE_COPY_LOCATION dst{veil.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src.PlacedFootprint = fp;
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {veil.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            l->ResourceBarrier(1, &b);
            first = false;
        }
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetPipelineState(pso.Get());
        l->SetComputeRootSignature(root.Get());
        l->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        l->SetComputeRoot32BitConstants(1, 20, c, 0);
        l->Dispatch((kW + 7) / 8, (kH + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {out.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        l->ResourceBarrier(1, &b);
        const D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}};
        const D3D12_TEXTURE_COPY_LOCATION src{out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        l->Close();
        ID3D12CommandList* lists[] = {l.Get()};
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence.Get(), ++value);
        while (fence->GetCompletedValue() < value) Sleep(1);
        // Each focus pixel of our texture against the scene place its launch-size map shows.
        float launch[20];
        launch_constants(launch);
        int wrong = 0, garbage = 0, n = 0;
        const uint8_t* m = nullptr;
        back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&m)));
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x) {
                const double ax = (x + 0.5) / kW * c[0], ay = (y + 0.5) / kH * c[1];
                double px, py, u, v;
                int eye;
                if (!eye_pixel(launch, ax, ay, px, py, eye)) continue;
                scene_of(px, py, eye, kEyeW, kEyeH, u, v);
                const float* t =
                    reinterpret_cast<const float*>(m + static_cast<size_t>(y) * fp.Footprint.RowPitch) + x * 4;
                ++n;
                if (t[0] > 10 || t[1] > 10) ++garbage;
                if (std::fabs(t[0] - u) > 2e-3 || std::fabs(t[1] - v) > 2e-3 || t[2] != static_cast<float>(eye))
                    ++wrong;
            }
        back->Unmap(0, nullptr);
        return std::make_tuple(wrong, garbage, n);
    };
    float launch[20], live[20];
    launch_constants(launch);
    std::memcpy(live, launch, sizeof(live));
    mv::veil_live_map(live, kEyeW, kEyeH, le.w, le.h);
    const auto [wrong, garbage, n] = run(live);
    const bool ok = n > 0 && wrong == 0 && garbage == 0;
    std::printf(
        "ace_msaa_specks gate veil warp 30%%: region %ux%u, the core's veil resample with the mapped constants: %d "
        "focus texels, wrong place %d, garbage read %d -> %s\n",
        le.w, le.h, n, wrong, garbage, ok ? "PASS" : "CHECK");
    check(ok, "veil fix on WARP: every focus texel reads its launch place in the live layout, no garbage");
    const auto [wrongC, garbageC, nC] = run(launch);
    std::printf(
        "ace_msaa_specks gate veil warp 30%% control: the launch constants, wrong place %d, garbage read %d of %d -> "
        "%s\n",
        wrongC, garbageC, nC, wrongC > 0 && garbageC > 0 ? "FAIL as it must" : "CHECK");
    check(wrongC > 0 && garbageC > 0, "veil fix on WARP: the control: the launch constants read below the region");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    map_checks();
    odd_checks();
    warp_checks();
    return test_result();
}
