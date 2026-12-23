// Frame generation on a D3D12 session: the native D3D12 warp of one generated slot (push, luma, warp) on the
// dedicated queue.
#include "layer/framegen_d3d12.h"

#include <algorithm>
#include <cstring>

#include "log.h"
#include "layer/layer.h"
#include "layer/framegen_d3d12/state.h"

namespace simqvfr::layer {

using namespace framegen_d3d12_impl;

bool framegen_d3d12_native_luma_orientation(int eye, XrTime previousRealTime, unsigned lumaW, unsigned lumaH,
                                            float (&orientation)[4]) {
    if (!framegen_d3d12_native_active() || eye < 0 || eye >= 2 || previousRealTime <= 0)
        return false;
    for (const NativeLuma& l : fg12.native.luma[eye])
        if (l.res && l.w == lumaW && l.h == lumaH && l.time == previousRealTime) {
            std::memcpy(orientation, l.orientation, sizeof(orientation));
            return true;
        }
    return false;
}

bool framegen_d3d12_native_warp_slot(XrSwapchain chain, const NativeD3D12WarpEye* eyes, size_t eyeCount,
                                     uint32_t* countsOut, uint64_t countsSeqIn, bool& countsReady,
                                     uint64_t& countsSeqOut, double& slotGpuMs, int& outIndexUsed,
                                     int& frameIndexUsed) {
    countsReady = false;
    countsSeqOut = 0;
    slotGpuMs = -1.0;
    outIndexUsed = -1;
    frameIndexUsed = -1;
    if (!framegen_d3d12_native_active() || chain == XR_NULL_HANDLE || !eyes || eyeCount == 0 || eyeCount > 2)
        return false;
    const OwnScope own;
    NativeD3D12& n = fg12.native;
    native_retire_collect(n);

    // Acquire the output chain's next image under quad.mutex (never frame N's own).
    std::unique_lock lock(quad.mutex);
    if (chain != quad.outChain)
        return false;
    fg12.acquireFailed = nullptr;
    if (quad.outPending.acquired || quad.outImages.size() < 2) {
        fg12.acquireFailed = quad.outPending.acquired ? "the output's image left out by a timed-out wait"
                                                      : "an output chain of one image";
        return false;
    }
    uint32_t outIndex = 0;
    if (acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex,
                     "framegen: D3D12 native output image wait") != XR_SUCCESS) {
        fg12.acquireFailed = "the output's next image not to be had (its wait timed out or failed)";
        return false;
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (outIndex >= quad.outImages.size() || outIndex == quad.fgSubmitted) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "the output's next image was frame N's";
        return false;
    }
    ID3D12Resource* target = quad.outImages[outIndex];
    const int submittedIdx = quad.fgSubmitted < quad.outImages.size() ? static_cast<int>(quad.fgSubmitted) : -1;
    const DXGI_FORMAT rtvFmt = static_cast<DXGI_FORMAT>(eyes[0].format);
    if (!n.warpPso || n.warpPsoFormat != rtvFmt) {
        ComPtr<ID3D12PipelineState> made;
        if (!native_make_pso(n.device, n.rootSig.Get(), n.vsBlob.Get(), n.psBlob.Get(), rtvFmt, made)) {
            next.ReleaseSwapchainImage(quad.outChain, &release);
            fg12.acquireFailed = "native warp PSO creation failed";
            return false;
        }
        if (n.warpPso)
            n.retired.push_back({n.warpPso, n.fenceValue});
        n.warpPso = std::move(made);
        n.warpPsoFormat = rtvFmt;
    }

    const UINT slot = n.frameCursor % kNativeFrames;
    if (n.slotFence[slot] > 0 && !wait_native_fence(n, n.slotFence[slot], 200)) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "native warp allocator fence timed out";
        return false;
    }
    // Previous submission on this slot has completed on the GPU: drop its retained resources and read back results.
    n.slotRefs[slot].clear();
    if (n.countsPending[slot]) {
        n.countsPending[slot] = false;
        if (countsOut) {
            void* p = nullptr;
            D3D12_RANGE r{0, static_cast<SIZE_T>(kWarpCountsTotal) * 4};
            if (SUCCEEDED(n.countsReadback[slot]->Map(0, &r, &p)) && p) {
                std::memcpy(countsOut, p, static_cast<size_t>(kWarpCountsTotal) * 4);
                D3D12_RANGE none{0, 0};
                n.countsReadback[slot]->Unmap(0, &none);
                countsReady = true;
                countsSeqOut = n.countsSeq[slot];
            }
        }
    }
    if (n.tsPending[slot] && n.tsReadback && n.tsFreq > 0) {
        n.tsPending[slot] = false;
        void* p = nullptr;
        const SIZE_T off = static_cast<SIZE_T>(slot) * 2 * sizeof(UINT64);
        D3D12_RANGE r{off, off + 2 * sizeof(UINT64)};
        if (SUCCEEDED(n.tsReadback->Map(0, &r, &p)) && p) {
            UINT64 t[2] = {};
            std::memcpy(t, static_cast<const uint8_t*>(p) + off, sizeof(t));
            D3D12_RANGE none{0, 0};
            n.tsReadback->Unmap(0, &none);
            if (t[1] >= t[0]) {
                n.lastGpuMs = static_cast<double>(t[1] - t[0]) * 1000.0 / static_cast<double>(n.tsFreq);
                n.gpuSumMs += n.lastGpuMs;
                ++n.gpuSamples;
                slotGpuMs = n.lastGpuMs;
            }
        }
    }

    // Ensure every eye's outer push map exists before recording any barriers or draws, so an allocation failure
    // aborts the whole slot cleanly instead of leaving partial/stale output in target.
    for (size_t i = 0; i < eyeCount; ++i) {
        const int ei = eyes[i].eye & 1;
        if (!native_ensure_tex(n, n.push[ei], eyes[i].texW, eyes[i].texH, DXGI_FORMAT_R16G16_FLOAT)) {
            next.ReleaseSwapchainImage(quad.outChain, &release);
            fg12.acquireFailed = "native outer push map allocation failed";
            return false;
        }
    }

    if (FAILED(n.alloc[slot]->Reset()) || FAILED(n.cmdList->Reset(n.alloc[slot].Get(), nullptr))) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "native command list reset failed";
        return false;
    }

    // Snapshot mutable CPU state tracking; commit to `n` only after cl->Close() succeeds.
    D3D12_RESOURCE_STATES nextCountsState = n.countsState;
    D3D12_RESOURCE_STATES nextPushState[4] = {n.push[0].state, n.push[1].state, n.push[2].state, n.push[3].state};
    D3D12_RESOURCE_STATES nextLumaState[2][2] = {{n.luma[0][0].state, n.luma[0][1].state},
                                                 {n.luma[1][0].state, n.luma[1][1].state}};
    struct LumaUpdate {
        bool valid = false;
        int idx = 0;
        XrTime time = 0;
        float orientation[4] = {};
    } lumaUpdates[2];

    ID3D12GraphicsCommandList* cl = n.cmdList.Get();
    if (n.tsHeap)
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);

    // Collect deduplicated pre/post barriers for frame N and any game input whose declared state lacks PIXEL_SHADER_RESOURCE.
    struct Tracked {
        ID3D12Resource* res;
        D3D12_RESOURCE_STATES state;
    };
    std::vector<Tracked> toRestore;
    std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
    std::vector<ComPtr<ID3D12Resource>> slotRefs;
    const auto retain = [&](ID3D12Resource* r) {
        if (!r)
            return;
        for (const ComPtr<ID3D12Resource>& existing : slotRefs)
            if (existing.Get() == r)
                return;
        slotRefs.emplace_back(r);
    };
    retain(target);
    const auto add_input_barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES st) {
        if (!r)
            return;
        retain(r);
        if (!needs_psr_transition(st))
            return;
        for (const Tracked& t : toRestore)
            if (t.res == r)
                return;
        toRestore.push_back({r, st});
        preBarriers.push_back(make_barrier(r, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    };
    for (size_t i = 0; i < eyeCount; ++i) {
        const NativeD3D12WarpEye& e = eyes[i];
        add_input_barrier(e.frameN, D3D12_RESOURCE_STATE_RENDER_TARGET);
        add_input_barrier(e.motion, static_cast<D3D12_RESOURCE_STATES>(e.motionState));
        add_input_barrier(e.depth, static_cast<D3D12_RESOURCE_STATES>(e.depthState));
        if (e.focus) {
            add_input_barrier(e.focusMotion, static_cast<D3D12_RESOURCE_STATES>(e.focusMotionState));
            add_input_barrier(e.focusDepth, static_cast<D3D12_RESOURCE_STATES>(e.focusDepthState));
        }
        add_input_barrier(e.reactive, static_cast<D3D12_RESOURCE_STATES>(e.reactiveState));
        add_input_barrier(e.focusReactive, static_cast<D3D12_RESOURCE_STATES>(e.focusReactiveState));
        add_input_barrier(e.glassOpaque, static_cast<D3D12_RESOURCE_STATES>(e.glassState));
        add_input_barrier(e.glassComposed, static_cast<D3D12_RESOURCE_STATES>(e.glassState));
        add_input_barrier(e.focusGlassOpaque, static_cast<D3D12_RESOURCE_STATES>(e.focusGlassState));
        add_input_barrier(e.focusGlassComposed, static_cast<D3D12_RESOURCE_STATES>(e.focusGlassState));
    }
    if (nextCountsState != D3D12_RESOURCE_STATE_COPY_DEST) {
        preBarriers.push_back(make_barrier(n.countsBuf.Get(), nextCountsState, D3D12_RESOURCE_STATE_COPY_DEST));
        nextCountsState = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (!preBarriers.empty())
        cl->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());

    // Zero counts UAV via copy from zeroed upload buffer, then transition to UNORDERED_ACCESS.
    cl->CopyBufferRegion(n.countsBuf.Get(), 0, n.countsZeroUpload.Get(), 0, static_cast<UINT64>(kWarpCountsTotal) * 4);
    {
        const D3D12_RESOURCE_BARRIER b =
            make_barrier(n.countsBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cl->ResourceBarrier(1, &b);
        nextCountsState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }

    ID3D12DescriptorHeap* heaps[] = {n.srvHeap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(n.rootSig.Get());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase = n.srvHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase = n.srvHeap->GetGPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpuBase = n.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    UINT drawIdx = 0, rtvIdx = 0;
    bool overflow = false;

    const auto alloc_rtv = [&](ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE& out) {
        if (rtvIdx >= kNativeRtvsPerFrame) {
            overflow = true;
            return false;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvCpuBase;
        h.ptr += static_cast<SIZE_T>(slot * kNativeRtvsPerFrame + rtvIdx++) * n.rtvInc;
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = fmt;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        n.device->CreateRenderTargetView(res, &rd, h);
        out = h;
        return true;
    };
    const auto bind_draw = [&](const WarpConstants& c, ID3D12Resource* const (&srvs)[15],
                               const DXGI_FORMAT (&fmts)[15], bool bindCounts) {
        if (drawIdx >= kNativeDrawsPerFrame) {
            overflow = true;
            return false;
        }
        const UINT cbSlot = slot * kNativeDrawsPerFrame + drawIdx;
        const SIZE_T cbOff = static_cast<SIZE_T>(cbSlot) * kNativeCbStride;
        std::memcpy(n.cbMapped + cbOff, &c, sizeof(c));
        cl->SetGraphicsRootConstantBufferView(0, n.cbUpload->GetGPUVirtualAddress() + cbOff);
        const UINT descBase = slot * kNativeDescsPerFrame + drawIdx * kNativeDescsPerDraw;
        for (UINT s = 0; s < 15; ++s) {
            D3D12_CPU_DESCRIPTOR_HANDLE srvDst = srvCpuBase;
            srvDst.ptr += static_cast<SIZE_T>(descBase + s) * n.srvInc;
            write_srv_2d(n.device, srvs[s], fmts[s], srvDst);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = srvCpuBase;
        uavCpu.ptr += static_cast<SIZE_T>(descBase + 15) * n.srvInc;
        write_counts_uav(n.device, bindCounts ? n.countsBuf.Get() : nullptr, uavCpu);
        D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = srvGpuBase;
        srvGpu.ptr += static_cast<UINT64>(descBase) * n.srvInc;
        D3D12_GPU_DESCRIPTOR_HANDLE uavGpu = srvGpuBase;
        uavGpu.ptr += static_cast<UINT64>(descBase + 15) * n.srvInc;
        cl->SetGraphicsRootDescriptorTable(1, srvGpu);
        cl->SetGraphicsRootDescriptorTable(2, uavGpu);
        ++drawIdx;
        return true;
    };
    const auto set_vp = [&](float x, float y, float w, float h) {
        D3D12_VIEWPORT vp{x, y, w, h, 0.0f, 1.0f};
        D3D12_RECT sc{static_cast<LONG>(x), static_cast<LONG>(y), static_cast<LONG>(x + w), static_cast<LONG>(y + h)};
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
    };

    D3D12_CPU_DESCRIPTOR_HANDLE outRtv{};
    alloc_rtv(target, rtvFmt, outRtv);

    uint64_t eyesWarped = 0;
    for (size_t i = 0; i < eyeCount && !overflow; ++i) {
        const NativeD3D12WarpEye& e = eyes[i];
        const int ei = e.eye & 1;
        if (nextPushState[ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            const D3D12_RESOURCE_BARRIER b =
                make_barrier(n.push[ei].res.Get(), nextPushState[ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
            cl->ResourceBarrier(1, &b);
            nextPushState[ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        // Outer push pass
        {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
            if (!alloc_rtv(n.push[ei].res.Get(), DXGI_FORMAT_R16G16_FLOAT, rtv))
                break;
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(n.pushPso.Get());
            set_vp(0, 0, static_cast<float>(e.texW), static_cast<float>(e.texH));
            ID3D12Resource* srvs[15] = {};
            DXGI_FORMAT fmts[15] = {};
            srvs[1] = e.motion;
            srvs[2] = e.depth;
            if (!bind_draw(e.pushOuter, srvs, fmts, false))
                break;
            cl->DrawInstanced(3, 1, 0, 0);
            const D3D12_RESOURCE_BARRIER b =
                make_barrier(n.push[ei].res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
            nextPushState[ei] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        // Focus push pass
        const bool hasFocus = e.focus && e.focusMotion && e.focusTexW && e.focusTexH &&
                              native_ensure_tex(n, n.push[2 + ei], e.focusTexW, e.focusTexH, DXGI_FORMAT_R16G16_FLOAT);
        if (hasFocus) {
            // Re-sync local snapshot if native_ensure_tex just created a fresh texture (starts in RENDER_TARGET).
            if (n.push[2 + ei].state == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                nextPushState[2 + ei] != D3D12_RESOURCE_STATE_RENDER_TARGET)
                nextPushState[2 + ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (nextPushState[2 + ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(n.push[2 + ei].res.Get(), nextPushState[2 + ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->ResourceBarrier(1, &b);
                nextPushState[2 + ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
            if (!alloc_rtv(n.push[2 + ei].res.Get(), DXGI_FORMAT_R16G16_FLOAT, rtv))
                break;
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(n.pushPso.Get());
            set_vp(0, 0, static_cast<float>(e.focusTexW), static_cast<float>(e.focusTexH));
            ID3D12Resource* srvs[15] = {};
            DXGI_FORMAT fmts[15] = {};
            srvs[1] = e.focusMotion;
            srvs[2] = e.focusDepth;
            if (!bind_draw(e.pushFocus, srvs, fmts, false))
                break;
            cl->DrawInstanced(3, 1, 0, 0);
            const D3D12_RESOURCE_BARRIER b =
                make_barrier(n.push[2 + ei].res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
            nextPushState[2 + ei] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        // Previous real frame's luma for colour check
        int beforeLuma = -1;
        for (int k = 0; k < 2; ++k) {
            const NativeLuma& l = n.luma[ei][k];
            if (l.res && l.w == e.lumaW && l.h == e.lumaH && e.previousRealTime > 0 && l.time == e.previousRealTime)
                beforeLuma = k;
        }
        // Main warp pass directly into quad.outImages[outIndex]
        {
            cl->OMSetRenderTargets(1, &outRtv, FALSE, nullptr);
            cl->SetPipelineState(n.warpPso.Get());
            set_vp(static_cast<float>(e.dstX), static_cast<float>(e.dstY), static_cast<float>(e.dstW),
                   static_cast<float>(e.dstH));
            ID3D12Resource* srvs[15] = {};
            DXGI_FORMAT fmts[15] = {};
            srvs[0] = e.frameN;
            fmts[0] = rtvFmt;
            srvs[1] = n.push[ei].res.Get();
            srvs[2] = e.depth;
            srvs[3] = hasFocus ? n.push[2 + ei].res.Get() : nullptr;
            srvs[4] = hasFocus ? e.focusDepth : nullptr;
            srvs[5] = beforeLuma >= 0 ? n.luma[ei][beforeLuma].res.Get() : nullptr;
            srvs[7] = e.reactive;
            srvs[8] = hasFocus ? e.focusReactive : nullptr;
            srvs[9] = e.glassOpaque;
            srvs[10] = e.glassComposed;
            srvs[11] = hasFocus ? e.focusGlassOpaque : nullptr;
            srvs[12] = hasFocus ? e.focusGlassComposed : nullptr;
            if (!bind_draw(e.warp, srvs, fmts, true))
                break;
            cl->DrawInstanced(3, 1, 0, 0);
        }
        // Update luma history once per real frame
        bool lumaKept = false;
        for (const NativeLuma& l : n.luma[ei])
            lumaKept = lumaKept || (l.res && l.time == e.realTime && l.w == e.lumaW && l.h == e.lumaH);
        if (!lumaKept && e.realTime > 0 && e.lumaW && e.lumaH) {
            const int lumaIdx = beforeLuma == 0 ? 1 : 0;
            NativeLuma& l = n.luma[ei][lumaIdx];
            if (native_ensure_tex(n, l, e.lumaW, e.lumaH, DXGI_FORMAT_R16_FLOAT)) {
                if (l.state == D3D12_RESOURCE_STATE_RENDER_TARGET &&
                    nextLumaState[ei][lumaIdx] != D3D12_RESOURCE_STATE_RENDER_TARGET)
                    nextLumaState[ei][lumaIdx] = D3D12_RESOURCE_STATE_RENDER_TARGET;
                if (nextLumaState[ei][lumaIdx] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                    const D3D12_RESOURCE_BARRIER b =
                        make_barrier(l.res.Get(), nextLumaState[ei][lumaIdx], D3D12_RESOURCE_STATE_RENDER_TARGET);
                    cl->ResourceBarrier(1, &b);
                    nextLumaState[ei][lumaIdx] = D3D12_RESOURCE_STATE_RENDER_TARGET;
                }
                D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
                if (!alloc_rtv(l.res.Get(), DXGI_FORMAT_R16_FLOAT, rtv))
                    break;
                cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                cl->SetPipelineState(n.lumaPso.Get());
                set_vp(0, 0, static_cast<float>(e.lumaW), static_cast<float>(e.lumaH));
                ID3D12Resource* srvs[15] = {};
                DXGI_FORMAT fmts[15] = {};
                srvs[0] = e.frameN;
                fmts[0] = rtvFmt;
                if (!bind_draw(e.warp, srvs, fmts, false))
                    break;
                cl->DrawInstanced(3, 1, 0, 0);
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(l.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                cl->ResourceBarrier(1, &b);
                nextLumaState[ei][lumaIdx] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                lumaUpdates[ei].valid = true;
                lumaUpdates[ei].idx = lumaIdx;
                lumaUpdates[ei].time = e.realTime;
                std::memcpy(lumaUpdates[ei].orientation, e.orientation, sizeof(e.orientation));
            }
        }
        ++eyesWarped;
    }

    if (overflow) {
        cl->Close();
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "native draw or RTV descriptor budget exceeded";
        return false;
    }

    // Copy counts to readback buffer and restore every transitioned input + frameN.
    std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
    postBarriers.push_back(
        make_barrier(n.countsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE));
    nextCountsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    for (const Tracked& t : toRestore)
        postBarriers.push_back(make_barrier(t.res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, t.state));
    cl->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
    cl->CopyBufferRegion(n.countsReadback[slot].Get(), 0, n.countsBuf.Get(), 0,
                         static_cast<UINT64>(kWarpCountsTotal) * 4);

    if (n.tsHeap && n.tsReadback) {
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        cl->ResolveQueryData(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, n.tsReadback.Get(),
                             static_cast<UINT64>(slot) * 2 * sizeof(UINT64));
    }
    if (FAILED(cl->Close())) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.acquireFailed = "native command list close failed";
        return false;
    }

    // Commit state tracking and in-flight resource refs only now that the command list is closed and will execute.
    n.countsState = nextCountsState;
    for (int i = 0; i < 4; ++i)
        n.push[i].state = nextPushState[i];
    for (int ei = 0; ei < 2; ++ei) {
        for (int k = 0; k < 2; ++k)
            n.luma[ei][k].state = nextLumaState[ei][k];
        if (lumaUpdates[ei].valid) {
            NativeLuma& l = n.luma[ei][lumaUpdates[ei].idx];
            l.time = lumaUpdates[ei].time;
            std::memcpy(l.orientation, lumaUpdates[ei].orientation, sizeof(l.orientation));
        }
    }
    n.countsPending[slot] = true;
    n.countsSeq[slot] = countsSeqIn;
    if (n.tsHeap && n.tsReadback)
        n.tsPending[slot] = true;
    n.slotRefs[slot] = std::move(slotRefs);
    ++n.frameCursor;

    // Cross-queue fence sync: warpQueue waits for frame N on quad.queue, executes warp, signals done; quad.queue waits
    // before ReleaseSwapchainImage so OpenXR's presenting queue sees the finished generated image with zero hazard.
    if (n.keptFence > 0)
        n.warpQueue->Wait(n.fence.Get(), n.keptFence);
    ID3D12CommandList* lists[] = {cl};
    n.warpQueue->ExecuteCommandLists(1, lists);
    const UINT64 doneVal = n.fenceValue + 1;
    if (SUCCEEDED(n.warpQueue->Signal(n.fence.Get(), doneVal))) {
        n.fenceValue = doneVal;
        n.slotFence[slot] = doneVal;
        quad.queue->Wait(n.fence.Get(), doneVal);
    } else {
        n.slotFence[slot] = 0;
    }

    next.ReleaseSwapchainImage(quad.outChain, &release);
    fg12.warped += eyesWarped;
    ++fg12.ranSlots;
    ++fg12.inPlaceSlots;
    outIndexUsed = static_cast<int>(outIndex);
    frameIndexUsed = submittedIdx;
    return true;
}

}  // namespace simqvfr::layer
