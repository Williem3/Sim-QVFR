// Frame generation on a D3D12 session: the offline self-tests of the native D3D12 warp (shaders, fence waits,
// session end, and the pixel-level WARP gates).
#include "layer/framegen_d3d12.h"

#include <atomic>
#include <cstring>
#include <thread>

#include "log.h"
#include "layer/layer.h"
#include "layer/framegen_d3d12/state.h"

namespace simqvfr::layer {

using namespace framegen_d3d12_impl;

namespace {
// One fixed set on the WARP test's thread. Never retain a device, PSO, descriptor, resource or queue.
// A rejected session (including the kept-state cap control) cannot populate the cache.
struct WarpCache {
    SelftestShaders shaders;
    unsigned hits = 0, misses = 0;
    bool enabled = false;
};
WarpCache& warp_cache() {
    static thread_local WarpCache cache;
    return cache;
}
bool init_warp(NativeD3D12& n, ID3D12Device* device) {
    auto& cache = warp_cache();
    const bool hit = cache.enabled && cache.shaders.vs;
    if (!native_init(n, device, nullptr, hit ? &cache.shaders : nullptr)) return false;
    if (hit) {
        ++cache.hits;
    } else {
        ++cache.misses;
        if (cache.enabled)
            cache.shaders = {n.vsBlob, n.psBlob, n.pushPsBlob, n.lumaPsBlob, n.distPsBlob, n.interpPsBlob};
    }
    return true;
}
}  // namespace

// Called only by the offline framegen_test, on its thread. Empty on entry and released before exit.
void framegen_d3d12_selftest_cache(bool enable, unsigned& hits, unsigned& misses) {
    auto& cache = warp_cache();
    hits = cache.hits;
    misses = cache.misses;
    cache = {};
    cache.enabled = enable;
}

bool framegen_d3d12_native_selftest() {
    ComPtr<ID3DBlob> vs, ps, pushPs, lumaPs, distPs, interpPs;
    const bool shadersOk = native_compile("vs", "vs_5_0", vs) && native_compile("ps", "ps_5_0", ps) &&
                           native_compile("push_ps", "ps_5_0", pushPs) && native_compile("luma_ps", "ps_5_0", lumaPs) &&
                           native_compile_interp("dist_ps", "ps_5_0", distPs) &&
                           native_compile_interp("interp_ps", "ps_5_0", interpPs);
    const bool barriersOk = needs_psr_transition(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
                            needs_psr_transition(D3D12_RESOURCE_STATE_RENDER_TARGET) &&
                            !needs_psr_transition(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) &&
                            !needs_psr_transition(static_cast<D3D12_RESOURCE_STATES>(
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    return shadersOk && barriersOk && sizeof(WarpConstants) <= kNativeCbStride;
}

// The WARP self-tests' wait: until the GPU is done with the list, in slices (never on after a timed-out wait: the
// next scene resets the allocator and rewrites the buffers the list still reads, a fault on WARP's own thread).
// False only for a removed device (its work is gone).
namespace {
std::atomic<DWORD> selftestSliceMs{5000};
std::atomic<uint32_t> selftestPastSlice{0};
bool selftest_wait(NativeD3D12& n, ID3D12Device* device, UINT64 val, const char* gate) {
    const ULONGLONG start = GetTickCount64();
    uint32_t slices = 0;
    while (!wait_native_fence(n, val, selftestSliceMs.load())) {
        if (device->GetDeviceRemovedReason() != S_OK) {
            logf("framegen %s WARP gate: the device removed while waiting for fence %llu: stopped", gate,
                 static_cast<unsigned long long>(val));
            return false;
        }
        ++slices;
    }
    if (slices) {
        selftestPastSlice.fetch_add(1);
        logf(
            "framegen %s WARP gate: fence %llu done after %llu ms, past %u wait(s) of %lu ms: waited on, nothing "
            "reused in flight",
            gate, static_cast<unsigned long long>(val), GetTickCount64() - start, slices, selftestSliceMs.load());
    }
    return true;
}
}  // namespace

bool framegen_d3d12_fence_wait_selftest(bool& stale, bool& waited) {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warpAdapter;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))) ||
        FAILED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return false;
    NativeD3D12 n{};
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&n.fence)))) return false;
    n.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // Value 1 timed out, then reached (its late signal left on the event), then value 2 reached 150 ms into its wait.
    const bool first = wait_native_fence(n, 1, 0);
    n.fence->Signal(1);
    stale = WaitForSingleObject(n.fenceEvent, 0) == WAIT_OBJECT_0;
    if (stale) SetEvent(n.fenceEvent);  // (put back: the next wait meets it as a game's frame would)
    ID3D12Fence* f = n.fence.Get();
    std::thread late([f] {
        Sleep(150);
        f->Signal(2);
    });
    waited = wait_native_fence(n, 2, 2000);
    late.join();
    CloseHandle(n.fenceEvent);
    return !first;
}

bool framegen_d3d12_native_shutdown_selftest(bool keepOnTimeout, NativeShutdownSelftest& out) {
    out = {};
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warpAdapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> blocker;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))) ||
        FAILED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&blocker))))
        return false;
    const auto others = [](IUnknown* p) {
        p->AddRef();
        return static_cast<int>(p->Release()) - 1;
    };
    // A session whose last work waits for `blocker`: its end can't see that work done.
    const auto start_held = [&](NativeD3D12& n) {
        if (!init_warp(n, device.Get())) return false;
        n.warpQueue->Wait(blocker.Get(), 1);
        if (FAILED(n.warpQueue->Signal(n.fence.Get(), n.fenceValue + 1))) return false;
        ++n.fenceValue;
        return true;
    };
    const size_t kept0 = native_kept_collect();
    NativeD3D12 n{};
    if (!start_held(n)) {
        native_shutdown(n);
        return false;
    }
    const ComPtr<ID3D12CommandQueue> queue = n.warpQueue;
    const ComPtr<ID3D12Fence> fence = n.fence;
    const UINT64 heldValue = n.fenceValue;
    const auto release_held = [&] {
        blocker->Signal(1);
        for (int i = 0; i < 1000 && fence->GetCompletedValue() < heldValue; ++i) Sleep(10);
    };

    // A chain's end with the slot's list in flight: its input stays referenced (retired to the list's fence).
    ComPtr<ID3D12Resource> input;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&input)))) {
            release_held();
            native_shutdown(n);
            return false;
        }
    }
    n.slotRefs[0].push_back(input);
    n.slotFence[0] = heldValue;
    if (keepOnTimeout) {
        out.inputsKept = native_release_slot_refs(n);
        out.inputRefsAfterRelease = others(input.Get());
    }

    native_shutdown(n, keepOnTimeout);
    out.queueRefsAfterEnd = others(queue.Get());
    out.keptAfterEnd = static_cast<int>(native_kept_collect() - kept0);
    if (!keepOnTimeout) {
        release_held();
        return true;
    }

    // The same process starts again: a state of its own, its finished work freed at its end.
    {
        NativeD3D12 r{};
        out.restartFresh = init_warp(r, device.Get()) && r.warpQueue && r.warpQueue.Get() != queue.Get();
        const ComPtr<ID3D12CommandQueue> rq = r.warpQueue;
        if (rq && SUCCEEDED(rq->Signal(r.fence.Get(), r.fenceValue + 1))) ++r.fenceValue;
        native_shutdown(r);
        out.normalQueueRefsAfterEnd = rq ? others(rq.Get()) : -1;
    }

    // Held ends up to the most kept: the next start is refused (no growth without end).
    for (int i = 0; i < 2 * static_cast<int>(kNativeKeptMax) && native_kept_collect() < kNativeKeptMax; ++i) {
        NativeD3D12 m{};
        start_held(m);
        native_shutdown(m);
    }
    out.keptAtCap = static_cast<int>(native_kept_collect());
    {
        NativeD3D12 c{};
        out.capRefused = !init_warp(c, device.Get());
        native_shutdown(c);
    }

    release_held();
    size_t left = native_kept_collect();
    for (int i = 0; i < 500 && left > kept0; ++i) {
        Sleep(10);
        left = native_kept_collect();
    }
    out.keptAfterDone = static_cast<int>(left - kept0);
    out.queueRefsAfterDone = others(queue.Get());
    out.inputRefsAfterDone = others(input.Get());
    return true;
}

void framegen_d3d12_selftest_slice_ms(unsigned long ms) {
    selftestSliceMs = ms;
}
uint32_t framegen_d3d12_selftest_past_slice() {
    return selftestPastSlice.load();
}

bool framegen_d3d12_native_interp_warp_selftest() {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return false;
    ComPtr<IDXGIAdapter> warpAdapter;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))))
        return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return false;

    NativeD3D12 n{};
    if (!init_warp(n, device.Get())) {
        native_shutdown(n);
        return false;
    }
    if (!native_make_pso(device.Get(), n.rootSig.Get(), n.vsBlob.Get(), n.interpPsBlob.Get(),
                         DXGI_FORMAT_R8G8B8A8_UNORM, n.interpPso)) {
        native_shutdown(n);
        return false;
    }

    constexpr unsigned kW = 256, kH = 128;
    constexpr unsigned kDistW = kW / 4, kDistH = kH / 4;
    const auto make_tex = [&](unsigned w, unsigned h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                              D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };
    const auto make_buf = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state,
                              ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };

    ComPtr<ID3D12Resource> colorPrev, colorNow, depthPrev, depthNow, motionNow, pushTex, prevDistTex, outTex;
    if (!make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, colorPrev) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, colorNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, depthPrev) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, depthNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, motionNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, pushTex) ||
        !make_tex(kDistW, kDistH, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, prevDistTex) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, outTex)) {
        native_shutdown(n);
        return false;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpRgba{}, fpR32{}, fpRg32{};
    UINT64 szRgba = 0, szR32 = 0, szRg32 = 0;
    const D3D12_RESOURCE_DESC dRgba = colorNow->GetDesc(), dR32 = depthNow->GetDesc(), dRg32 = motionNow->GetDesc();
    device->GetCopyableFootprints(&dRgba, 0, 1, 0, &fpRgba, nullptr, nullptr, &szRgba);
    device->GetCopyableFootprints(&dR32, 0, 1, 0, &fpR32, nullptr, nullptr, &szR32);
    device->GetCopyableFootprints(&dRg32, 0, 1, 0, &fpRg32, nullptr, nullptr, &szRg32);

    ComPtr<ID3D12Resource> upColorPrev, upColorNow, upDepthPrev, upDepthNow, upMotionNow, rbOut;
    if (!make_buf(D3D12_HEAP_TYPE_UPLOAD, szRgba, D3D12_RESOURCE_STATE_GENERIC_READ, upColorPrev) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szRgba, D3D12_RESOURCE_STATE_GENERIC_READ, upColorNow) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szR32, D3D12_RESOURCE_STATE_GENERIC_READ, upDepthPrev) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szR32, D3D12_RESOURCE_STATE_GENERIC_READ, upDepthNow) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szRg32, D3D12_RESOURCE_STATE_GENERIC_READ, upMotionNow) ||
        !make_buf(D3D12_HEAP_TYPE_READBACK, szRgba, D3D12_RESOURCE_STATE_COPY_DEST, rbOut)) {
        native_shutdown(n);
        return false;
    }

    struct Scene {
        const char* name;
        int prevX0, prevY0, carW, carH;
        int dx, dy;          // car motion from N-1 to N (pixels)
        int roadDx, roadDy;  // background/road motion from N-1 to N (pixels, e.g. own car moving / spinning)
        float velGradX;      // optional horizontal velocity gradient across car (curved panel test)
        float headYawRad;    // optional head yaw rotation between N-1 and N (non-identity hrot test)
    };
    const Scene scenes[] = {
        {"slow_4px", 80, 32, 60, 64, 4, 0, 0, 0, 0.0f, 0.0f},
        {"med_16px", 60, 32, 60, 64, 16, 0, 0, 0, 0.0f, 0.0f},
        {"fast_60px_left_to_right", 40, 32, 60, 64, 60, 0, 0, 0, 0.0f, 0.0f},
        {"fast_60px_right_to_left", 150, 32, 60, 64, -60, 0, 0, 0, 0.0f, 0.0f},
        {"oversteer_left_slide", 60, 32, 60, 64, 30, 0, 36, 0, 0.0f, 0.0f},
        {"oversteer_right_slide", 136, 32, 60, 64, -30, 0, -36, 0, 0.0f, 0.0f},
        {"spin_opposing_car_lr", 130, 32, 60, 64, -24, 0, 48, 0, 0.0f, 0.0f},
        {"spin_opposing_car_rl", 66, 32, 60, 64, 24, 0, -48, 0, 0.0f, 0.0f},
        {"diag_36x20px", 50, 20, 60, 56, 36, 20, 0, 0, 0.0f, 0.0f},
        {"diag_pass_moving_road", 50, 20, 60, 56, 40, 16, -10, 4, 0.0f, 0.0f},
        {"diag_reverse_moving_road", 146, 52, 60, 56, -40, -16, 10, -4, 0.0f, 0.0f},
        {"curved_grad_20px", 60, 32, 60, 64, 20, 0, 0, 0, 0.08f, 0.0f},
        {"head_yaw_turn_3deg", 80, 32, 60, 64, 16, 0, 0, 0, 0.0f, 0.05236f},
    };

    bool firstScene = true;
    bool allPassed = true;
    for (const Scene& sc : scenes) {
        const int nowX0 = sc.prevX0 + sc.dx, nowY0 = sc.prevY0 + sc.dy;
        const int midX0 = sc.prevX0 + sc.dx / 2, midY0 = sc.prevY0 + sc.dy / 2;

        // Fill upload buffers: road = dark blue (20, 40, 200) at 100 m; car = bright red (230, 30, 20) at 10 m.
        const auto fill_frame = [&](ID3D12Resource* upC, ID3D12Resource* upD, ID3D12Resource* upM, int cx0, int cy0,
                                    bool writeMotion) {
            uint8_t *pC = nullptr, *pD = nullptr, *pM = nullptr;
            upC->Map(0, nullptr, reinterpret_cast<void**>(&pC));
            upD->Map(0, nullptr, reinterpret_cast<void**>(&pD));
            if (writeMotion)
                upM->Map(0, nullptr, reinterpret_cast<void**>(&pM));
            for (unsigned y = 0; y < kH; ++y) {
                uint8_t* rowC = pC + static_cast<size_t>(y) * fpRgba.Footprint.RowPitch;
                float* rowD = reinterpret_cast<float*>(pD + static_cast<size_t>(y) * fpR32.Footprint.RowPitch);
                float* rowM = writeMotion ? reinterpret_cast<float*>(pM + static_cast<size_t>(y) * fpRg32.Footprint.RowPitch)
                                          : nullptr;
                for (unsigned x = 0; x < kW; ++x) {
                    const bool inCar = static_cast<int>(x) >= cx0 && static_cast<int>(x) < cx0 + sc.carW &&
                                       static_cast<int>(y) >= cy0 && static_cast<int>(y) < cy0 + sc.carH;
                    if (inCar) {
                        rowC[x * 4 + 0] = 230;
                        rowC[x * 4 + 1] = 30;
                        rowC[x * 4 + 2] = 20;
                        rowC[x * 4 + 3] = 255;
                        rowD[x] = 0.1f / 10.0f;  // reversed-Z: depth = 0.1 / distance
                        if (rowM) {
                            const float relX = static_cast<float>(static_cast<int>(x) - cx0) - sc.carW * 0.5f;
                            // Motion vector points from N toward N-1: -(dx, dy)
                            rowM[x * 2 + 0] = -(static_cast<float>(sc.dx) + sc.velGradX * relX);
                            rowM[x * 2 + 1] = -static_cast<float>(sc.dy);
                        }
                    } else {
                        rowC[x * 4 + 0] = 20;
                        rowC[x * 4 + 1] = 40;
                        rowC[x * 4 + 2] = 200;
                        rowC[x * 4 + 3] = 255;
                        rowD[x] = 0.1f / 100.0f;
                        if (rowM) {
                            rowM[x * 2 + 0] = -static_cast<float>(sc.roadDx);
                            rowM[x * 2 + 1] = -static_cast<float>(sc.roadDy);
                        }
                    }
                }
            }
            upC->Unmap(0, nullptr);
            upD->Unmap(0, nullptr);
            if (writeMotion)
                upM->Unmap(0, nullptr);
        };
        const int headShiftPx = static_cast<int>(std::lround(-std::tan(sc.headYawRad) * (kW * 0.5f)));
        fill_frame(upColorPrev.Get(), upDepthPrev.Get(), nullptr, sc.prevX0 + headShiftPx, sc.prevY0, false);
        fill_frame(upColorNow.Get(), upDepthNow.Get(), upMotionNow.Get(), nowX0, nowY0, true);

        n.alloc[0]->Reset();
        n.cmdList->Reset(n.alloc[0].Get(), nullptr);
        ID3D12GraphicsCommandList* cl = n.cmdList.Get();

        if (!firstScene) {
            D3D12_RESOURCE_BARRIER prep[8] = {
                make_barrier(colorPrev.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(colorNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(depthPrev.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(depthNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(motionNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(pushTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                make_barrier(prevDistTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                make_barrier(outTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(8, prep);
        }
        firstScene = false;

        const auto copy_up = [&](ID3D12Resource* dst, ID3D12Resource* src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
            D3D12_TEXTURE_COPY_LOCATION dl{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION sl{src, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            sl.PlacedFootprint = fp;
            cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        };
        copy_up(colorPrev.Get(), upColorPrev.Get(), fpRgba);
        copy_up(colorNow.Get(), upColorNow.Get(), fpRgba);
        copy_up(depthPrev.Get(), upDepthPrev.Get(), fpR32);
        copy_up(depthNow.Get(), upDepthNow.Get(), fpR32);
        copy_up(motionNow.Get(), upMotionNow.Get(), fpRg32);

        D3D12_RESOURCE_BARRIER toPsr[5] = {
            make_barrier(colorPrev.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(colorNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(depthPrev.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(depthNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(motionNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        };
        cl->ResourceBarrier(5, toPsr);

        ID3D12DescriptorHeap* heaps[] = {n.srvHeap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetGraphicsRootSignature(n.rootSig.Get());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase = n.srvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase = n.srvHeap->GetGPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase = n.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        UINT drawIdx = 0, rtvIdx = 0;

        const auto make_rtv = [&](ID3D12Resource* res, DXGI_FORMAT fmt) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = rtvCpuBase;
            h.ptr += static_cast<SIZE_T>(rtvIdx++) * n.rtvInc;
            D3D12_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = fmt;
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(res, &rd, h);
            return h;
        };
        const auto draw_pass = [&](ID3D12PipelineState* pso, ID3D12Resource* rt, DXGI_FORMAT rtFmt, unsigned vw,
                                   unsigned vh, const WarpConstants& c, ID3D12Resource* const (&srvs)[15]) {
            const D3D12_CPU_DESCRIPTOR_HANDLE rtv = make_rtv(rt, rtFmt);
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(pso);
            D3D12_VIEWPORT vp{0, 0, static_cast<float>(vw), static_cast<float>(vh), 0, 1};
            D3D12_RECT sr{0, 0, static_cast<LONG>(vw), static_cast<LONG>(vh)};
            cl->RSSetViewports(1, &vp);
            cl->RSSetScissorRects(1, &sr);
            const SIZE_T cbOff = static_cast<SIZE_T>(drawIdx) * kNativeCbStride;
            std::memcpy(n.cbMapped + cbOff, &c, sizeof(c));
            cl->SetGraphicsRootConstantBufferView(0, n.cbUpload->GetGPUVirtualAddress() + cbOff);
            const UINT base = drawIdx * kNativeDescsPerDraw;
            for (UINT s = 0; s < 15; ++s) {
                D3D12_CPU_DESCRIPTOR_HANDLE dst = srvCpuBase;
                dst.ptr += static_cast<SIZE_T>(base + s) * n.srvInc;
                write_srv_2d(device.Get(), srvs[s], DXGI_FORMAT_UNKNOWN, dst);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpuBase;
            uavCpu.ptr += static_cast<SIZE_T>(base + 15) * n.srvInc;
            write_counts_uav(device.Get(), n.countsBuf.Get(), uavCpu);
            D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = srvGpuBase;
            srvGpu.ptr += static_cast<UINT64>(base) * n.srvInc;
            D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpuBase;
            uavGpu.ptr += static_cast<UINT64>(base + 15) * n.srvInc;
            cl->SetGraphicsRootDescriptorTable(1, srvGpu);
            cl->SetGraphicsRootDescriptorTable(2, uavGpu);
            ++drawIdx;
            cl->DrawInstanced(3, 1, 0, 0);
        };

        const WarpThresholds thr = warp_thresholds(90);
        WarpConstants c{};
        c.outTan[0] = -1, c.outTan[1] = 1, c.outTan[2] = 1, c.outTan[3] = -1;
        c.outerTan[0] = -1, c.outerTan[1] = 1, c.outerTan[2] = 1, c.outerTan[3] = -1;
        c.size[0] = kW, c.size[1] = kH, c.size[2] = kW, c.size[3] = kH;
        c.src[0] = 0, c.src[1] = 0, c.src[2] = kW, c.src[3] = kH;
        c.dst[0] = 0, c.dst[1] = 0, c.dst[2] = kW * 0.4f, c.dst[3] = 0.5f;
        c.dsz[0] = kW, c.dsz[1] = kH;
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio, c.thr[3] = 1.0f;
        c.misc[0] = 1.0f, c.misc[1] = 1.0f, c.misc[2] = 0.0f, c.misc[3] = 0.0f;
        c.misc2[0] = 0.1f, c.misc2[1] = kWarpStill, c.misc2[2] = 1.0f;  // reversed-Z: 0.1 / distance
        c.hrot0[0] = std::cos(sc.headYawRad);
        c.hrot0[2] = std::sin(sc.headYawRad);
        c.hrot1[1] = 1.0f;
        c.hrot2[0] = -std::sin(sc.headYawRad);
        c.hrot2[2] = std::cos(sc.headYawRad);
        c.hist[0] = 1, c.hist[1] = kDistW, c.hist[2] = kDistH;

        // Pass 1: dist_ps on N-1 depth -> prevDistTex
        {
            ID3D12Resource* srvs[15] = {};
            srvs[2] = depthPrev.Get();
            draw_pass(n.distPso.Get(), prevDistTex.Get(), DXGI_FORMAT_R16_FLOAT, kDistW, kDistH, c, srvs);
            const D3D12_RESOURCE_BARRIER b = make_barrier(prevDistTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
        }
        // Pass 2: push_ps on N motion + depth -> pushTex
        {
            ID3D12Resource* srvs[15] = {};
            srvs[1] = motionNow.Get();
            srvs[2] = depthNow.Get();
            draw_pass(n.pushPso.Get(), pushTex.Get(), DXGI_FORMAT_R16G16_FLOAT, kW, kH, c, srvs);
            const D3D12_RESOURCE_BARRIER b = make_barrier(pushTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
        }
        // Pass 3: interp_ps -> outTex
        {
            ID3D12Resource* srvs[15] = {};
            srvs[0] = colorNow.Get();
            srvs[1] = pushTex.Get();
            srvs[2] = depthNow.Get();
            srvs[13] = colorPrev.Get();
            srvs[14] = prevDistTex.Get();
            draw_pass(n.interpPso.Get(), outTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, c, srvs);
        }

        const D3D12_RESOURCE_BARRIER toCopy =
            make_barrier(outTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->ResourceBarrier(1, &toCopy);
        D3D12_TEXTURE_COPY_LOCATION dl{rbOut.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dl.PlacedFootprint = fpRgba;
        D3D12_TEXTURE_COPY_LOCATION sl{outTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        cl->Close();

        ID3D12CommandList* lists[] = {cl};
        n.warpQueue->ExecuteCommandLists(1, lists);
        const UINT64 fv = ++n.fenceValue;
        n.warpQueue->Signal(n.fence.Get(), fv);
        if (!selftest_wait(n, device.Get(), fv, "interp")) {
            native_shutdown(n);
            return false;
        }

        uint8_t* pOut = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(szRgba)};
        rbOut->Map(0, &rr, reinterpret_cast<void**>(&pOut));
        int badInterior = 0, badRoad = 0, totalInterior = 0, totalRoad = 0;
        // Check every pixel outside a 2-pixel anti-aliasing margin around the exact midpoint car box.
        for (unsigned y = 0; y < kH; ++y) {
            const uint8_t* row = pOut + static_cast<size_t>(y) * fpRgba.Footprint.RowPitch;
            for (unsigned x = 0; x < kW; ++x) {
                const int ix = static_cast<int>(x), iy = static_cast<int>(y);
                const bool strictlyCar =
                    ix >= midX0 + 2 && ix < midX0 + sc.carW - 2 && iy >= midY0 + 2 && iy < midY0 + sc.carH - 2;
                const bool strictlyRoad =
                    ix < midX0 - 2 || ix >= midX0 + sc.carW + 2 || iy < midY0 - 2 || iy >= midY0 + sc.carH + 2;
                const int r = row[x * 4 + 0], b = row[x * 4 + 2];
                if (strictlyCar) {
                    ++totalInterior;
                    if (r < 200 || b > 50)
                        ++badInterior;
                } else if (strictlyRoad) {
                    ++totalRoad;
                    if (b < 170 || r > 50)
                        ++badRoad;
                }
            }
        }
        D3D12_RANGE none{0, 0};
        rbOut->Unmap(0, &none);
        const bool ok = badInterior == 0 && badRoad == 0;
        std::printf("     interp WARP [%s]: badCar=%d/%d badRoad=%d/%d -> %s\n", sc.name, badInterior, totalInterior,
                    badRoad, totalRoad, ok ? "PASS" : "FAIL");
        logf("framegen interp WARP gate [%s]: badCar=%d/%d badRoad=%d/%d -> %s", sc.name, badInterior, totalInterior,
             badRoad, totalRoad, ok ? "PASS" : "FAIL");
        allPassed = allPassed && ok;
    }

    native_shutdown(n);
    return allPassed;
}

bool framegen_d3d12_native_extrap_warp_selftest() {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return false;
    ComPtr<IDXGIAdapter> warpAdapter;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter))))
        return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return false;

    NativeD3D12 n{};
    if (!init_warp(n, device.Get())) {
        native_shutdown(n);
        return false;
    }
    if (!native_make_pso(device.Get(), n.rootSig.Get(), n.vsBlob.Get(), n.psBlob.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
                         n.warpPso)) {
        native_shutdown(n);
        return false;
    }

    constexpr unsigned kW = 256, kH = 128;
    const auto make_tex = [&](unsigned w, unsigned h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                              D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };
    const auto make_buf = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state,
                              ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                         IID_PPV_ARGS(&out)));
    };

    ComPtr<ID3D12Resource> colorNow, depthNow, motionNow, pushTex, outTex;
    if (!make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, colorNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, depthNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, motionNow) ||
        !make_tex(kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, pushTex) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, outTex)) {
        native_shutdown(n);
        return false;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpRgba{}, fpR32{}, fpRg32{};
    UINT64 szRgba = 0, szR32 = 0, szRg32 = 0;
    const D3D12_RESOURCE_DESC dRgba = colorNow->GetDesc(), dR32 = depthNow->GetDesc(), dRg32 = motionNow->GetDesc();
    device->GetCopyableFootprints(&dRgba, 0, 1, 0, &fpRgba, nullptr, nullptr, &szRgba);
    device->GetCopyableFootprints(&dR32, 0, 1, 0, &fpR32, nullptr, nullptr, &szR32);
    device->GetCopyableFootprints(&dRg32, 0, 1, 0, &fpRg32, nullptr, nullptr, &szRg32);

    ComPtr<ID3D12Resource> upColorNow, upDepthNow, upMotionNow, rbOut;
    if (!make_buf(D3D12_HEAP_TYPE_UPLOAD, szRgba, D3D12_RESOURCE_STATE_GENERIC_READ, upColorNow) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szR32, D3D12_RESOURCE_STATE_GENERIC_READ, upDepthNow) ||
        !make_buf(D3D12_HEAP_TYPE_UPLOAD, szRg32, D3D12_RESOURCE_STATE_GENERIC_READ, upMotionNow) ||
        !make_buf(D3D12_HEAP_TYPE_READBACK, szRgba, D3D12_RESOURCE_STATE_COPY_DEST, rbOut)) {
        native_shutdown(n);
        return false;
    }

    struct Scene {
        const char* name;
        int nowX0, nowY0, carW, carH;
        int dx, dy;          // car motion per real frame (N-1 -> N); extrapolated N+0.5 sits at now + (dx/2, dy/2)
        int roadDx, roadDy;  // background/road motion per real frame
        float velGradX;
    };
    const Scene scenes[] = {
        {"slow_4px", 80, 32, 60, 64, 4, 0, 0, 0, 0.0f},
        {"med_16px", 76, 32, 60, 64, 16, 0, 0, 0, 0.0f},
        {"fast_40px_left_to_right", 70, 32, 60, 64, 40, 0, 0, 0, 0.0f},
        {"fast_40px_right_to_left", 120, 32, 60, 64, -40, 0, 0, 0, 0.0f},
        {"oversteer_left_slide", 70, 32, 60, 64, 30, 0, 36, 0, 0.0f},
        {"oversteer_right_slide", 126, 32, 60, 64, -30, 0, -36, 0, 0.0f},
        {"spin_opposing_car_lr", 110, 32, 60, 64, -24, 0, 48, 0, 0.0f},
        {"spin_opposing_car_rl", 86, 32, 60, 64, 24, 0, -48, 0, 0.0f},
        {"diag_pass_moving_road", 76, 28, 60, 56, 32, 16, -10, 4, 0.0f},
        {"diag_reverse_moving_road", 120, 44, 60, 56, -32, -16, 10, -4, 0.0f},
        {"curved_grad_20px", 76, 32, 60, 64, 20, 0, 0, 0, 0.08f},
    };

    bool firstScene = true;
    bool allPassed = true;
    for (const Scene& sc : scenes) {
        const int extX0 = sc.nowX0 + sc.dx / 2, extY0 = sc.nowY0 + sc.dy / 2;
        uint8_t *pC = nullptr, *pD = nullptr, *pM = nullptr;
        upColorNow->Map(0, nullptr, reinterpret_cast<void**>(&pC));
        upDepthNow->Map(0, nullptr, reinterpret_cast<void**>(&pD));
        upMotionNow->Map(0, nullptr, reinterpret_cast<void**>(&pM));
        for (unsigned y = 0; y < kH; ++y) {
            uint8_t* rowC = pC + static_cast<size_t>(y) * fpRgba.Footprint.RowPitch;
            float* rowD = reinterpret_cast<float*>(pD + static_cast<size_t>(y) * fpR32.Footprint.RowPitch);
            float* rowM = reinterpret_cast<float*>(pM + static_cast<size_t>(y) * fpRg32.Footprint.RowPitch);
            for (unsigned x = 0; x < kW; ++x) {
                const bool inCar = static_cast<int>(x) >= sc.nowX0 && static_cast<int>(x) < sc.nowX0 + sc.carW &&
                                   static_cast<int>(y) >= sc.nowY0 && static_cast<int>(y) < sc.nowY0 + sc.carH;
                if (inCar) {
                    rowC[x * 4 + 0] = 230;
                    rowC[x * 4 + 1] = 30;
                    rowC[x * 4 + 2] = 20;
                    rowC[x * 4 + 3] = 255;
                    rowD[x] = 0.1f / 10.0f;
                    const float relX = static_cast<float>(static_cast<int>(x) - sc.nowX0) - sc.carW * 0.5f;
                    rowM[x * 2 + 0] = -(static_cast<float>(sc.dx) + sc.velGradX * relX);
                    rowM[x * 2 + 1] = -static_cast<float>(sc.dy);
                } else {
                    rowC[x * 4 + 0] = 20;
                    rowC[x * 4 + 1] = 40;
                    rowC[x * 4 + 2] = 200;
                    rowC[x * 4 + 3] = 255;
                    rowD[x] = 0.1f / 100.0f;
                    rowM[x * 2 + 0] = -static_cast<float>(sc.roadDx);
                    rowM[x * 2 + 1] = -static_cast<float>(sc.roadDy);
                }
            }
        }
        upColorNow->Unmap(0, nullptr);
        upDepthNow->Unmap(0, nullptr);
        upMotionNow->Unmap(0, nullptr);

        n.alloc[0]->Reset();
        n.cmdList->Reset(n.alloc[0].Get(), nullptr);
        ID3D12GraphicsCommandList* cl = n.cmdList.Get();

        if (!firstScene) {
            D3D12_RESOURCE_BARRIER prep[5] = {
                make_barrier(colorNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(depthNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(motionNow.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                make_barrier(pushTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                make_barrier(outTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            };
            cl->ResourceBarrier(5, prep);
        }
        firstScene = false;

        const auto copy_up = [&](ID3D12Resource* dst, ID3D12Resource* src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
            D3D12_TEXTURE_COPY_LOCATION dl{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION sl{src, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            sl.PlacedFootprint = fp;
            cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        };
        copy_up(colorNow.Get(), upColorNow.Get(), fpRgba);
        copy_up(depthNow.Get(), upDepthNow.Get(), fpR32);
        copy_up(motionNow.Get(), upMotionNow.Get(), fpRg32);

        D3D12_RESOURCE_BARRIER toPsr[3] = {
            make_barrier(colorNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(depthNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(motionNow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        };
        cl->ResourceBarrier(3, toPsr);

        ID3D12DescriptorHeap* heaps[] = {n.srvHeap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetGraphicsRootSignature(n.rootSig.Get());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase = n.srvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase = n.srvHeap->GetGPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase = n.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        UINT drawIdx = 0, rtvIdx = 0;

        const auto draw_pass = [&](ID3D12PipelineState* pso, ID3D12Resource* rt, DXGI_FORMAT rtFmt, unsigned vw,
                                   unsigned vh, const WarpConstants& c, ID3D12Resource* const (&srvs)[15]) {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvCpuBase;
            rtv.ptr += static_cast<SIZE_T>(rtvIdx++) * n.rtvInc;
            D3D12_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = rtFmt;
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(rt, &rd, rtv);
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(pso);
            D3D12_VIEWPORT vp{0, 0, static_cast<float>(vw), static_cast<float>(vh), 0, 1};
            D3D12_RECT sr{0, 0, static_cast<LONG>(vw), static_cast<LONG>(vh)};
            cl->RSSetViewports(1, &vp);
            cl->RSSetScissorRects(1, &sr);
            const SIZE_T cbOff = static_cast<SIZE_T>(drawIdx) * kNativeCbStride;
            std::memcpy(n.cbMapped + cbOff, &c, sizeof(c));
            cl->SetGraphicsRootConstantBufferView(0, n.cbUpload->GetGPUVirtualAddress() + cbOff);
            const UINT base = drawIdx * kNativeDescsPerDraw;
            for (UINT s = 0; s < 15; ++s) {
                D3D12_CPU_DESCRIPTOR_HANDLE dst = srvCpuBase;
                dst.ptr += static_cast<SIZE_T>(base + s) * n.srvInc;
                write_srv_2d(device.Get(), srvs[s], DXGI_FORMAT_UNKNOWN, dst);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpuBase;
            uavCpu.ptr += static_cast<SIZE_T>(base + 15) * n.srvInc;
            write_counts_uav(device.Get(), n.countsBuf.Get(), uavCpu);
            D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = srvGpuBase;
            srvGpu.ptr += static_cast<UINT64>(base) * n.srvInc;
            D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpuBase;
            uavGpu.ptr += static_cast<UINT64>(base + 15) * n.srvInc;
            cl->SetGraphicsRootDescriptorTable(1, srvGpu);
            cl->SetGraphicsRootDescriptorTable(2, uavGpu);
            ++drawIdx;
            cl->DrawInstanced(3, 1, 0, 0);
        };

        const WarpThresholds thr = warp_thresholds(90);
        WarpConstants c{};
        c.outTan[0] = -1, c.outTan[1] = 1, c.outTan[2] = 1, c.outTan[3] = -1;
        c.outerTan[0] = -1, c.outerTan[1] = 1, c.outerTan[2] = 1, c.outerTan[3] = -1;
        c.size[0] = kW, c.size[1] = kH, c.size[2] = kW, c.size[3] = kH;
        c.src[0] = 0, c.src[1] = 0, c.src[2] = kW, c.src[3] = kH;
        c.dst[0] = 0, c.dst[1] = 0, c.dst[2] = kW * 0.4f, c.dst[3] = 0.5f;
        c.dsz[0] = kW, c.dsz[1] = kH;
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio, c.thr[3] = 1.0f;
        c.misc[0] = 1.0f, c.misc[1] = 1.0f, c.misc[2] = 0.0f, c.misc[3] = 0.0f;
        c.misc2[0] = 0.1f, c.misc2[1] = kWarpStill, c.misc2[2] = 1.0f;
        c.cnt[1] = 1.0f;  // disocclusion_bg = 1 (default)

        {
            ID3D12Resource* srvs[15] = {};
            srvs[1] = motionNow.Get();
            srvs[2] = depthNow.Get();
            draw_pass(n.pushPso.Get(), pushTex.Get(), DXGI_FORMAT_R16G16_FLOAT, kW, kH, c, srvs);
            const D3D12_RESOURCE_BARRIER b = make_barrier(pushTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
        }
        {
            ID3D12Resource* srvs[15] = {};
            srvs[0] = colorNow.Get();
            srvs[1] = pushTex.Get();
            srvs[2] = depthNow.Get();
            draw_pass(n.warpPso.Get(), outTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, c, srvs);
        }

        const D3D12_RESOURCE_BARRIER toCopy =
            make_barrier(outTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->ResourceBarrier(1, &toCopy);
        D3D12_TEXTURE_COPY_LOCATION dl{rbOut.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dl.PlacedFootprint = fpRgba;
        D3D12_TEXTURE_COPY_LOCATION sl{outTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        cl->Close();

        ID3D12CommandList* lists[] = {cl};
        n.warpQueue->ExecuteCommandLists(1, lists);
        const UINT64 fv = ++n.fenceValue;
        n.warpQueue->Signal(n.fence.Get(), fv);
        if (!selftest_wait(n, device.Get(), fv, "extrap")) {
            native_shutdown(n);
            return false;
        }

        uint8_t* pOut = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(szRgba)};
        rbOut->Map(0, &rr, reinterpret_cast<void**>(&pOut));
        int badCar = 0, badRoad = 0, totalCar = 0, totalRoad = 0;
        for (unsigned y = 0; y < kH; ++y) {
            const uint8_t* row = pOut + static_cast<size_t>(y) * fpRgba.Footprint.RowPitch;
            for (unsigned x = 0; x < kW; ++x) {
                const int ix = static_cast<int>(x), iy = static_cast<int>(y);
                const bool strictlyCar =
                    ix >= extX0 + 2 && ix < extX0 + sc.carW - 2 && iy >= extY0 + 2 && iy < extY0 + sc.carH - 2;
                const bool strictlyRoad =
                    ix < extX0 - 2 || ix >= extX0 + sc.carW + 2 || iy < extY0 - 2 || iy >= extY0 + sc.carH + 2;
                const int r = row[x * 4 + 0], b = row[x * 4 + 2];
                if (strictlyCar) {
                    ++totalCar;
                    if (r < 200 || b > 50)
                        ++badCar;
                } else if (strictlyRoad) {
                    ++totalRoad;
                    if (b < 170 || r > 50)
                        ++badRoad;
                }
            }
        }
        D3D12_RANGE none{0, 0};
        rbOut->Unmap(0, &none);
        const bool ok = badCar == 0 && badRoad == 0;
        std::printf("     extrap WARP [%s]: badCar=%d/%d badRoad=%d/%d -> %s\n", sc.name, badCar, totalCar, badRoad,
                    totalRoad, ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        logf("framegen extrap WARP gate [%s]: badCar=%d/%d badRoad=%d/%d -> %s", sc.name, badCar, totalCar, badRoad,
             totalRoad, ok ? "PASS" : "FAIL");
        allPassed = allPassed && ok;
    }

    native_shutdown(n);
    return allPassed;
}

}  // namespace simqvfr::layer
