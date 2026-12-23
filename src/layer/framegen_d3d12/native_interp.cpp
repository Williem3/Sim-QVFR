// Frame generation on a D3D12 session: the native D3D12 interpolated frame (Picture Perfect's history, interp_ps)
// and the held real frame presented again.
#include "layer/framegen_d3d12.h"

#include <algorithm>
#include <cstring>

#include "log.h"
#include "layer/layer.h"
#include "layer/framegen_d3d12/state.h"

namespace simqvfr::layer {

using namespace framegen_d3d12_impl;

bool framegen_d3d12_native_hist_orientation(int eye, XrTime previousRealTime, float (&orientation)[4]) {
    if (!framegen_d3d12_native_active() || eye < 0 || eye >= 2 || previousRealTime <= 0)
        return false;
    const NativeHistFrame& prev = fg12.native.hist;
    if (prev.valid && prev.realTime == previousRealTime) {
        std::memcpy(orientation, prev.orientation[eye], sizeof(orientation));
        return true;
    }
    return false;
}

void framegen_d3d12_native_interp_reset() {
    if (!framegen_d3d12_native_active())
        return;
    fg12.native.hist.valid = false;
}

bool framegen_d3d12_native_interp_present(XrSwapchain chain, const NativeD3D12WarpEye* eyes, size_t eyeCount,
                                          bool canPresentInterp, uint32_t* countsOut, uint64_t countsSeqIn,
                                          bool& countsReady, uint64_t& countsSeqOut, double& slotGpuMs,
                                          int& outIndexUsed, int& frameIndexUsed) {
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

    ID3D12Resource* frameN = eyes[0].frameN;
    if (!frameN)
        return false;
    const D3D12_RESOURCE_DESC frameDesc = frameN->GetDesc();
    const unsigned frameW = static_cast<unsigned>(frameDesc.Width);
    const unsigned frameH = frameDesc.Height;
    const DXGI_FORMAT rtvFmt = static_cast<DXGI_FORMAT>(eyes[0].format);

    // Quarter-res distance per eye (1/4 each axis): keeps VRAM tiny (~6 MB/eye) while staying sharper than outer depth.
    unsigned distW[2] = {}, distH[2] = {};
    for (size_t i = 0; i < eyeCount; ++i) {
        const int ei = eyes[i].eye & 1;
        distW[ei] = std::max(1u, (eyes[i].lumaW + 1) / 2);
        distH[ei] = std::max(1u, (eyes[i].lumaH + 1) / 2);
    }

    bool prevValid = canPresentInterp && n.hist.valid && n.hist.color.res && n.hist.color.w == frameW &&
                     n.hist.color.h == frameH && n.hist.color.format == frameDesc.Format &&
                     eyes[0].previousRealTime > 0 && n.hist.realTime == eyes[0].previousRealTime;
    if (prevValid) {
        for (size_t i = 0; i < eyeCount; ++i) {
            const int ei = eyes[i].eye & 1;
            const NativeTex& pd = n.hist.dist[ei];
            if (!pd.res || pd.w != distW[ei] || pd.h != distH[ei]) {
                prevValid = false;
                break;
            }
        }
    }

    std::unique_lock lock(quad.mutex);
    if (chain != quad.outChain)
        return false;
    const int submittedIdx = quad.fgSubmitted < quad.outImages.size() ? static_cast<int>(quad.fgSubmitted) : -1;

    // Complete all fallible setup (PSO, fence wait, history/push allocations, command list reset) BEFORE acquiring
    // quad.outChain so a VRAM-guard fallback or OOM never acquires and releases an undrawn swapchain image.
    if (prevValid && (!n.interpPso || n.interpPsoFormat != rtvFmt)) {
        ComPtr<ID3D12PipelineState> made;
        if (!native_make_pso(n.device, n.rootSig.Get(), n.vsBlob.Get(), n.interpPsBlob.Get(), rtvFmt, made)) {
            fg12.acquireFailed = "native interp PSO creation failed";
            return false;
        }
        if (n.interpPso)
            n.retired.push_back({n.interpPso, n.fenceValue});
        n.interpPso = std::move(made);
        n.interpPsoFormat = rtvFmt;
    }

    const UINT slot = n.frameCursor % kNativeFrames;
    if (n.slotFence[slot] > 0 && !wait_native_fence(n, n.slotFence[slot], 200)) {
        fg12.acquireFailed = "native interp allocator fence timed out";
        return false;
    }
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

    // Ensure single history color + quarter-res depth targets (and push maps when interpolating).
    if (!native_ensure_copy_tex(n, n.hist.color, frameW, frameH, frameDesc.Format)) {
        fg12.acquireFailed = "native interp history color allocation failed";
        return false;
    }
    for (size_t i = 0; i < eyeCount; ++i) {
        const int ei = eyes[i].eye & 1;
        if (!native_ensure_tex(n, n.hist.dist[ei], distW[ei], distH[ei], DXGI_FORMAT_R16_FLOAT)) {
            fg12.acquireFailed = "native interp history depth allocation failed";
            return false;
        }
        if (prevValid && !native_ensure_tex(n, n.push[ei], eyes[i].texW, eyes[i].texH, DXGI_FORMAT_R16G16_FLOAT)) {
            fg12.acquireFailed = "native interp outer push allocation failed";
            return false;
        }
    }

    if (FAILED(n.alloc[slot]->Reset()) || FAILED(n.cmdList->Reset(n.alloc[slot].Get(), nullptr))) {
        fg12.acquireFailed = "native interp command list reset failed";
        return false;
    }

    // Now acquire the output chain's next image (all fallible setup above has already succeeded).
    uint32_t outIndex = 0;
    ID3D12Resource* target = nullptr;
    bool acquiredOut = false;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (prevValid) {
        fg12.acquireFailed = nullptr;
        if (!quad.outPending.acquired && quad.outImages.size() >= 2 &&
            acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex,
                         "framegen: D3D12 native interp output wait") == XR_SUCCESS) {
            if (outIndex < quad.outImages.size() && outIndex != quad.fgSubmitted) {
                target = quad.outImages[outIndex];
                acquiredOut = true;
            } else {
                next.ReleaseSwapchainImage(quad.outChain, &release);
                fg12.acquireFailed = "the output's next image was frame N's";
                prevValid = false;
            }
        } else {
            fg12.acquireFailed = "the output's next image not to be had for interpolation";
            prevValid = false;
        }
    }
    const auto abort_out = [&]() {
        if (acquiredOut)
            next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    };

    D3D12_RESOURCE_STATES nextCountsState = n.countsState;
    D3D12_RESOURCE_STATES nextPushState[4] = {n.push[0].state, n.push[1].state, n.push[2].state, n.push[3].state};
    D3D12_RESOURCE_STATES nextHistColorState = n.hist.color.state;
    D3D12_RESOURCE_STATES nextHistDistState[2] = {n.hist.dist[0].state, n.hist.dist[1].state};

    ID3D12GraphicsCommandList* cl = n.cmdList.Get();
    if (n.tsHeap)
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);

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
    retain(frameN);
    retain(n.hist.color.res.Get());
    if (prevValid)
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
        add_input_barrier(e.depth, static_cast<D3D12_RESOURCE_STATES>(e.depthState));
        if (e.focus)
            add_input_barrier(e.focusDepth, static_cast<D3D12_RESOURCE_STATES>(e.focusDepthState));
        if (prevValid) {
            add_input_barrier(e.motion, static_cast<D3D12_RESOURCE_STATES>(e.motionState));
            if (e.focus)
                add_input_barrier(e.focusMotion, static_cast<D3D12_RESOURCE_STATES>(e.focusMotionState));
            add_input_barrier(e.reactive, static_cast<D3D12_RESOURCE_STATES>(e.reactiveState));
            add_input_barrier(e.focusReactive, static_cast<D3D12_RESOURCE_STATES>(e.focusReactiveState));
            add_input_barrier(e.glassOpaque, static_cast<D3D12_RESOURCE_STATES>(e.glassState));
            add_input_barrier(e.glassComposed, static_cast<D3D12_RESOURCE_STATES>(e.glassState));
            add_input_barrier(e.focusGlassOpaque, static_cast<D3D12_RESOURCE_STATES>(e.focusGlassState));
            add_input_barrier(e.focusGlassComposed, static_cast<D3D12_RESOURCE_STATES>(e.focusGlassState));
        }
    }
    if (prevValid) {
        preBarriers.push_back(make_barrier(frameN, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
        if (nextHistColorState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
            preBarriers.push_back(
                make_barrier(n.hist.color.res.Get(), nextHistColorState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
            nextHistColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        if (nextCountsState != D3D12_RESOURCE_STATE_COPY_DEST) {
            preBarriers.push_back(make_barrier(n.countsBuf.Get(), nextCountsState, D3D12_RESOURCE_STATE_COPY_DEST));
            nextCountsState = D3D12_RESOURCE_STATE_COPY_DEST;
        }
    }
    if (!preBarriers.empty())
        cl->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());

    if (prevValid) {
        cl->CopyBufferRegion(n.countsBuf.Get(), 0, n.countsZeroUpload.Get(), 0,
                             static_cast<UINT64>(kWarpCountsTotal) * 4);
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

    // Step 1: When N-1 is in hist, run push + interp_ps reading frameN and hist (N-1) into target (N-0.5).
    D3D12_CPU_DESCRIPTOR_HANDLE outRtv{};
    if (prevValid)
        alloc_rtv(target, rtvFmt, outRtv);

    uint64_t eyesWarped = 0;
    if (prevValid) {
        for (size_t i = 0; i < eyeCount && !overflow; ++i) {
            const NativeD3D12WarpEye& e = eyes[i];
            const int ei = e.eye & 1;

            // Outer push pass
            if (nextPushState[ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(n.push[ei].res.Get(), nextPushState[ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->ResourceBarrier(1, &b);
                nextPushState[ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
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

            // Bidirectional interpolation pass into target (N-0.5)
            {
                WarpConstants ic = e.warp;
                ic.hist[1] = static_cast<float>(distW[ei]);
                ic.hist[2] = static_cast<float>(distH[ei]);
                if (!hasFocus) {
                    ic.focus[0] = 0.0f;
                    ic.react[1] = 0.0f;
                    ic.glass[1] = 0.0f;
                }
                cl->OMSetRenderTargets(1, &outRtv, FALSE, nullptr);
                cl->SetPipelineState(n.interpPso.Get());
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
                srvs[7] = e.reactive;
                srvs[8] = hasFocus ? e.focusReactive : nullptr;
                srvs[9] = e.glassOpaque;
                srvs[10] = e.glassComposed;
                srvs[11] = hasFocus ? e.focusGlassOpaque : nullptr;
                srvs[12] = hasFocus ? e.focusGlassComposed : nullptr;
                srvs[13] = n.hist.color.res.Get();
                fmts[13] = rtvFmt;
                srvs[14] = n.hist.dist[ei].res.Get();
                if (!bind_draw(ic, srvs, fmts, true))
                    break;
                cl->DrawInstanced(3, 1, 0, 0);
            }
            ++eyesWarped;
        }
    }

    // Step 2: Update single history color + quarter-res depth in-place with real frame N (used by held slot + next N-1).
    if (!overflow) {
        std::vector<D3D12_RESOURCE_BARRIER> copyPre;
        copyPre.push_back(make_barrier(frameN,
                                       prevValid ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                                                 : D3D12_RESOURCE_STATE_RENDER_TARGET,
                                       D3D12_RESOURCE_STATE_COPY_SOURCE));
        if (nextHistColorState != D3D12_RESOURCE_STATE_COPY_DEST) {
            copyPre.push_back(
                make_barrier(n.hist.color.res.Get(), nextHistColorState, D3D12_RESOURCE_STATE_COPY_DEST));
            nextHistColorState = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        cl->ResourceBarrier(static_cast<UINT>(copyPre.size()), copyPre.data());
        cl->CopyResource(n.hist.color.res.Get(), frameN);
        D3D12_RESOURCE_BARRIER copyPost[2] = {
            make_barrier(n.hist.color.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            make_barrier(frameN, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
        nextHistColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cl->ResourceBarrier(2, copyPost);

        for (size_t i = 0; i < eyeCount && !overflow; ++i) {
            const NativeD3D12WarpEye& e = eyes[i];
            const int ei = e.eye & 1;
            NativeTex& dt = n.hist.dist[ei];
            if (nextHistDistState[ei] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                const D3D12_RESOURCE_BARRIER b =
                    make_barrier(dt.res.Get(), nextHistDistState[ei], D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->ResourceBarrier(1, &b);
                nextHistDistState[ei] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
            if (!alloc_rtv(dt.res.Get(), DXGI_FORMAT_R16_FLOAT, rtv))
                break;
            WarpConstants dc = e.warp;
            dc.hist[1] = static_cast<float>(distW[ei]);
            dc.hist[2] = static_cast<float>(distH[ei]);
            cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cl->SetPipelineState(n.distPso.Get());
            set_vp(0, 0, static_cast<float>(distW[ei]), static_cast<float>(distH[ei]));
            ID3D12Resource* srvs[15] = {};
            DXGI_FORMAT fmts[15] = {};
            srvs[2] = e.depth;
            srvs[4] = e.focus ? e.focusDepth : nullptr;
            if (!bind_draw(dc, srvs, fmts, false))
                break;
            cl->DrawInstanced(3, 1, 0, 0);
            const D3D12_RESOURCE_BARRIER b =
                make_barrier(dt.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
            nextHistDistState[ei] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
    }

    if (overflow) {
        cl->Close();
        fg12.acquireFailed = "native interp draw or RTV descriptor budget exceeded";
        return abort_out();
    }

    std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
    if (prevValid) {
        postBarriers.push_back(
            make_barrier(n.countsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE));
        nextCountsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    for (const Tracked& t : toRestore)
        postBarriers.push_back(make_barrier(t.res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, t.state));
    if (!postBarriers.empty())
        cl->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
    if (prevValid)
        cl->CopyBufferRegion(n.countsReadback[slot].Get(), 0, n.countsBuf.Get(), 0,
                             static_cast<UINT64>(kWarpCountsTotal) * 4);

    if (n.tsHeap && n.tsReadback) {
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        cl->ResolveQueryData(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, n.tsReadback.Get(),
                             static_cast<UINT64>(slot) * 2 * sizeof(UINT64));
    }
    if (FAILED(cl->Close())) {
        fg12.acquireFailed = "native interp command list close failed";
        return abort_out();
    }

    n.countsState = nextCountsState;
    for (int i = 0; i < 4; ++i)
        n.push[i].state = nextPushState[i];
    n.hist.color.state = nextHistColorState;
    n.hist.dist[0].state = nextHistDistState[0];
    n.hist.dist[1].state = nextHistDistState[1];
    n.hist.realTime = eyes[0].realTime;
    for (size_t i = 0; i < eyeCount; ++i)
        std::memcpy(n.hist.orientation[eyes[i].eye & 1], eyes[i].orientation, sizeof(eyes[i].orientation));
    n.hist.valid = true;

    if (prevValid) {
        n.countsPending[slot] = true;
        n.countsSeq[slot] = countsSeqIn;
    }
    if (n.tsHeap && n.tsReadback)
        n.tsPending[slot] = true;
    n.slotRefs[slot] = std::move(slotRefs);
    ++n.frameCursor;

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

    if (prevValid) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        fg12.warped += eyesWarped;
        ++fg12.ranSlots;
        ++fg12.inPlaceSlots;
        outIndexUsed = static_cast<int>(outIndex);
        frameIndexUsed = submittedIdx;
        return true;
    }
    return false;
}

bool framegen_d3d12_native_present_held(XrSwapchain chain, double& slotGpuMs, int& outIndexUsed) {
    slotGpuMs = -1.0;
    outIndexUsed = -1;
    if (!framegen_d3d12_native_active() || chain == XR_NULL_HANDLE)
        return false;
    const OwnScope own;
    NativeD3D12& n = fg12.native;
    native_retire_collect(n);

    NativeHistFrame& cur = n.hist;
    if (!cur.valid || !cur.color.res)
        return false;

    std::unique_lock lock(quad.mutex);
    if (chain != quad.outChain || quad.outPending.acquired || quad.outImages.size() < 2)
        return false;
    uint32_t outIndex = 0;
    if (acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex,
                     "framegen: D3D12 native held frame wait") != XR_SUCCESS)
        return false;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (outIndex >= quad.outImages.size()) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }
    ID3D12Resource* target = quad.outImages[outIndex];
    const D3D12_RESOURCE_DESC td = target->GetDesc();
    if (td.Width != cur.color.w || td.Height != cur.color.h || td.Format != cur.color.format) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }

    const UINT slot = n.frameCursor % kNativeFrames;
    if (n.slotFence[slot] > 0 && !wait_native_fence(n, n.slotFence[slot], 200)) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }
    n.slotRefs[slot].clear();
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

    if (FAILED(n.alloc[slot]->Reset()) || FAILED(n.cmdList->Reset(n.alloc[slot].Get(), nullptr))) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }
    ID3D12GraphicsCommandList* cl = n.cmdList.Get();
    if (n.tsHeap)
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);

    D3D12_RESOURCE_BARRIER pre[2] = {};
    UINT preN = 0;
    pre[preN++] = make_barrier(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    if (cur.color.state != D3D12_RESOURCE_STATE_COPY_SOURCE)
        pre[preN++] = make_barrier(cur.color.res.Get(), cur.color.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->ResourceBarrier(preN, pre);

    cl->CopyResource(target, cur.color.res.Get());

    D3D12_RESOURCE_BARRIER post[2] = {
        make_barrier(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
        make_barrier(cur.color.res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
    cl->ResourceBarrier(2, post);

    if (n.tsHeap && n.tsReadback) {
        cl->EndQuery(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        cl->ResolveQueryData(n.tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, n.tsReadback.Get(),
                             static_cast<UINT64>(slot) * 2 * sizeof(UINT64));
    }
    if (FAILED(cl->Close())) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }

    cur.color.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (n.tsHeap && n.tsReadback)
        n.tsPending[slot] = true;
    n.slotRefs[slot].emplace_back(target);
    n.slotRefs[slot].emplace_back(cur.color.res.Get());
    ++n.frameCursor;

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
    ++fg12.copied;
    outIndexUsed = static_cast<int>(outIndex);
    return true;
}

}  // namespace simqvfr::layer
