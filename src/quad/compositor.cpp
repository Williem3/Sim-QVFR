#include "compositor.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <utility>

#include <d3dcompiler.h>
#include <wincodec.h>

#include "../engine/d3d12_multiview.h"
#include "../log.h"
#include "../probe/d3d11_capture.h"  // write_png_bgra
#include "compose_shader.h"
#include "dxgi_formats.h"
#include "report_images.h"

namespace simqvfr {
namespace {

constexpr UINT kConstants = kComposeConstants;
constexpr UINT kSrvsPerSlot = 6;  // outer, focus, light, the helmet's visor, bottom and top

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

// GetCompletedValue reads UINT64_MAX once the device is removed.
bool device_removed(ID3D12Fence* fence) { return fence->GetCompletedValue() == UINT64_MAX; }

// Waits up to `ms` for `value`; true only when the GPU really got there. A timeout (or a removed device)
// leaves the work possibly running, so nothing it uses may be reset, rewritten or freed.
bool wait_fence(ID3D12Fence* fence, HANDLE event, UINT64 value, DWORD ms) {
    UINT64 done = fence->GetCompletedValue();
    if (done == UINT64_MAX)
        return false;
    if (done >= value)
        return true;
    if (event && SUCCEEDED(fence->SetEventOnCompletion(value, event)))
        WaitForSingleObject(event, ms);
    done = fence->GetCompletedValue();
    return done != UINT64_MAX && done >= value;
}

}  // namespace

bool QuadCompositor::initialize(ID3D12Device* device, ID3D12CommandQueue* queue, DXGI_FORMAT viewFormat) {
    if (ready_)
        return true;
    if (failInitialize) {
        log_line("compositor: initialize failed (forced by a test)");
        return false;
    }
    device_ = device;
    queue_ = queue;
    viewFormat_ = viewFormat;

    Com<ID3DBlob> vs, ps, lightPs, helmetPs, focusLayerPs, upscalePs, errors;
    if (FAILED(D3DCompile(kComposeShader, sizeof(kComposeShader) - 1, "quad-compose", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs,
                          &errors)) ||
        FAILED(D3DCompile(kComposeShader, sizeof(kComposeShader) - 1, "quad-compose", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps,
                          &errors)) ||
        FAILED(D3DCompile(kComposeShader, sizeof(kComposeShader) - 1, "quad-compose", nullptr, nullptr, "LightPS", "ps_5_0", 0, 0,
                          &lightPs, &errors)) ||
        FAILED(D3DCompile(kComposeShader, sizeof(kComposeShader) - 1, "quad-compose", nullptr, nullptr, "HelmetLayerPS", "ps_5_0", 0, 0,
                          &helmetPs, &errors)) ||
        FAILED(D3DCompile(kComposeShader, sizeof(kComposeShader) - 1, "quad-compose", nullptr, nullptr, "FocusLayerPS", "ps_5_0", 0, 0,
                          &focusLayerPs, &errors)) ||
        FAILED(D3DCompile(kComposeShader, sizeof(kComposeShader) - 1, "quad-compose", nullptr, nullptr, "UpscalePS", "ps_5_0", 0, 0,
                          &upscalePs, &errors))) {
        logf("compositor: shader compile failed: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return false;
    }

    D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvsPerSlot, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, kComposeRootConstants};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &srvRange};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsDesc{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Com<ID3DBlob> rsBlob;
    if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errors)) ||
        FAILED(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                           IID_PPV_ARGS(&rootSignature_)))) {
        log_line("compositor: root signature failed");
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
    pso.pRootSignature = rootSignature_.Get();
    pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = viewFormat;
    pso.SampleDesc.Count = 1;
    if (FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline_)))) {
        logf("compositor: pipeline state failed for format %d", viewFormat);
        return false;
    }
    {  // draw_scaled: UpscalePS into the view format (wmr fixed output only: refused without it)
        D3D12_GRAPHICS_PIPELINE_STATE_DESC scaled = pso;
        scaled.PS = {upscalePs->GetBufferPointer(), upscalePs->GetBufferSize()};
        if (FAILED(device->CreateGraphicsPipelineState(&scaled, IID_PPV_ARGS(&scalePipeline_)))) scalePipeline_.Reset();
    }
    // The helmet layer: into its own swapchain image, no blending (it carries its own alpha).
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC layer = pso;
        layer.PS = {helmetPs->GetBufferPointer(), helmetPs->GetBufferSize()};
        layer.RTVFormats[0] = kHelmetLayerFormat;
        if (FAILED(device->CreateGraphicsPipelineState(&layer, IID_PPV_ARGS(&helmetLayerPipeline_)))) {
            log_line("compositor: helmet layer pipeline failed");
            return false;
        }
        // focus_layer: the focus views into their own swapchain (the same format, alpha the feather)
        layer.PS = {focusLayerPs->GetBufferPointer(), focusLayerPs->GetBufferSize()};
        if (FAILED(device->CreateGraphicsPipelineState(&layer, IID_PPV_ARGS(&focusLayerPipeline_))))
            focusLayerPipeline_.Reset();  // focus_layer only: draw_focus_layer refuses, composed as without it
        layer.PS = {upscalePs->GetBufferPointer(), upscalePs->GetBufferSize()};
        if (FAILED(device->CreateGraphicsPipelineState(&layer, IID_PPV_ARGS(&upscalePipeline_))))
            upscalePipeline_.Reset();  // focus_layer_periphery_upscale only: refused, the periphery as ACE drew it
    }
    // The helmet's light pass: into the light texture, blended with the last frames' by the blend factor.
    pso.PS = {lightPs->GetBufferPointer(), lightPs->GetBufferSize()};
    pso.RTVFormats[0] = kLightFormat;
    D3D12_RENDER_TARGET_BLEND_DESC& blend = pso.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_BLEND_FACTOR;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    D3D12_HEAP_PROPERTIES lightHeap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC lightDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 2, 1, 1, kLightFormat, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    if (FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&lightPipeline_))) ||
        FAILED(device->CreateCommittedResource(&lightHeap, D3D12_HEAP_FLAG_NONE, &lightDesc,
                                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&light_)))) {
        log_line("compositor: helmet light pass setup failed");
        return false;
    }
    {  // read_light's buffer
        UINT64 total = 0;
        device->GetCopyableFootprints(&lightDesc, 0, 1, 0, &lightFootprint_, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bufferDesc = {};
        bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufferDesc.Width = total;
        bufferDesc.Height = bufferDesc.DepthOrArraySize = bufferDesc.MipLevels = 1;
        bufferDesc.SampleDesc.Count = 1;
        bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&lightReadback_))))
            lightReadback_.Reset();  // no light in the log; the overlay itself is unaffected
    }

    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kSrvsPerSlot,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kSlots + 2};  // + the light texture, the helmet layer
    if (FAILED(device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srvHeap_))) ||
        FAILED(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap_))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        log_line("compositor: descriptor heap or fence creation failed");
        return false;
    }
    srvIncrement_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtvIncrement_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    {
        D3D12_CPU_DESCRIPTOR_HANDLE lightRtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
        lightRtv.ptr += static_cast<SIZE_T>(kSlots) * rtvIncrement_;
        device->CreateRenderTargetView(light_.Get(), nullptr, lightRtv);
    }
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (Slot& s : slots_) {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr,
                                             IID_PPV_ARGS(&s.list)))) {
            log_line("compositor: command list creation failed");
            return false;
        }
        s.list->Close();
    }
    ready_ = true;
    logf("compositor: ready (view format %d)", viewFormat);
    return true;
}

QuadCompositor::Slot* QuadCompositor::next_slot() {
    Slot& slot = slots_[slotIndex_++ % kSlots];
    // The GPU may still run this slot's list (and read its views): skip the frame rather than reset under it.
    if (slot.fenceValue && !wait_fence(fence_.Get(), fenceEvent_, slot.fenceValue, 1000)) {
        if (!gpuWaitLogged_)
            logf("compositor: the GPU hasn't finished an earlier composition%s: frame skipped",
                 device_removed(fence_.Get()) ? " (device removed)" : " after 1 s");
        gpuWaitLogged_ = true;
        return nullptr;
    }
    for (auto& k : slot.keep)
        k.Reset();
    if (FAILED(slot.allocator->Reset()) || FAILED(slot.list->Reset(slot.allocator.Get(), nullptr)))
        return nullptr;
    return &slot;
}

bool QuadCompositor::submit(Slot& slot) {
    if (const HRESULT hr = slot.list->Close(); FAILED(hr)) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 4)
            logf(
                "compositor: our command list refused at Close (0x%08lx): a barrier or call in it isn't valid; nothing "
                "composed this frame",
                static_cast<unsigned long>(hr));
        return false;
    }
    ID3D12CommandList* lists[] = {slot.list.Get()};
    queue_->ExecuteCommandLists(1, lists);
    slot.fenceValue = ++fenceCounter_;
    return SUCCEEDED(queue_->Signal(fence_.Get(), slot.fenceValue));
}

D3D12_CPU_DESCRIPTOR_HANDLE QuadCompositor::srv_cpu(UINT index) const {
    D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(index) * srvIncrement_;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE QuadCompositor::srv_gpu(UINT index) const {
    D3D12_GPU_DESCRIPTOR_HANDLE h = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(index) * srvIncrement_;
    return h;
}

bool QuadCompositor::capture_outer(ID3D12Resource* appImage) {
    if (!ready_ || !appImage)
        return false;
    const D3D12_RESOURCE_DESC desc = appImage->GetDesc();
    bool fresh = false;
    if (!outer_ || outer_->GetDesc().Width != desc.Width || outer_->GetDesc().Height != desc.Height ||
        outer_->GetDesc().Format != desc.Format) {  // (a new chain format: CopyResource needs the same one)
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC outerDesc = desc;
        outerDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        outer_.Reset();
        const mv12::OwnScope
            own;  // (an eye-atlas-size texture of ours: never a room texture of the multi-view service)
        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &outerDesc,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&outer_)))) {
            log_line("compositor: outer texture creation failed");
            return false;
        }
        fresh = true;
        logf("compositor: outer texture %llux%u format %d", static_cast<unsigned long long>(desc.Width), desc.Height,
             desc.Format);
    }
    Slot* slot = next_slot();
    if (!slot)
        return false;
    D3D12_RESOURCE_BARRIER before[2] = {
        transition(appImage, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(outer_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
    slot->list->ResourceBarrier(fresh ? 1 : 2, before);
    slot->list->CopyResource(outer_.Get(), appImage);
    D3D12_RESOURCE_BARRIER after[2] = {
        transition(appImage, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
        transition(outer_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
    slot->list->ResourceBarrier(2, after);
    outerValid_ = submit(*slot);
    return outerValid_;
}

bool QuadCompositor::compose(ID3D12Resource* focusImage, ID3D12Resource* output, const EyeComposition (&eyes)[2],
                             D3D12_RESOURCE_STATES focusState) {
    if (!ready_ || !outerValid_ || !output)  // (no focus image: the eyes alone, its view a null one)
        return false;
    const UINT slotIndex = slotIndex_ % kSlots;
    Slot* slot = next_slot();
    if (!slot)
        return false;

    const UINT pieceMask = bind_sources(slotIndex, focusImage);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(slotIndex) * rtvIncrement_;
    const D3D12_RESOURCE_DESC outDesc = output->GetDesc();
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = is_typeless_colour(outDesc.Format) ? viewFormat_ : outDesc.Format;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(output, &rtvDesc, rtv);

    ID3D12GraphicsCommandList* list = slot->list.Get();
    // (a focus image resting as ALL_SHADER_RESOURCE or PIXEL_SHADER_RESOURCE is already readable by the pixel shader; a
    // transition to the state it is in is an invalid barrier: the list's Close fails and nothing is composed)
    const bool focusTransition = focusImage && (focusState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0;
    D3D12_RESOURCE_BARRIER toRead = transition(focusImage, focusState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (focusTransition)
        list->ResourceBarrier(1, &toRead);
    ID3D12DescriptorHeap* heaps[] = {srvHeap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rootSignature_.Get());
    list->SetGraphicsRootDescriptorTable(1, srv_gpu(slotIndex * kSrvsPerSlot));
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const bool lightCopied =
        (eyes[0].helmet > 0 || eyes[1].helmet > 0) && record_light(list, eyes[0].outerSource, eyes[1].outerSource);
    list->SetPipelineState(pipeline_.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const float eyeWidth = static_cast<float>(outDesc.Width) / 2.0f;
    for (int eye = 0; eye < 2; ++eye) {
        const EyeComposition& c = eyes[eye];
        // The FOV crop draws the eye into the top left of its half, at the same density.
        const float w = eyeWidth * (c.outputSize[0] > 0 ? c.outputSize[0] : 1.0f),
                    h = static_cast<float>(outDesc.Height) * (c.outputSize[1] > 0 ? c.outputSize[1] : 1.0f);
        D3D12_VIEWPORT vp{eye * eyeWidth, 0, w, h, 0, 1};
        D3D12_RECT scissor{static_cast<LONG>(eye * eyeWidth), 0, static_cast<LONG>(std::ceil(eye * eyeWidth + w)),
                           static_cast<LONG>(std::ceil(h))};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &scissor);
        float constants[kConstants] = {};
        compose_constants(c, eye, constants);
        helmet_constants(c, pieceMask, visor_tints(c.visorBlend), visor_white_point(), constants);
        list->SetGraphicsRoot32BitConstants(0, kComposeRootConstants, constants, 0);
        list->DrawInstanced(3, 1, 0, 0);
    }
    D3D12_RESOURCE_BARRIER back = transition(focusImage, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, focusState);
    if (focusTransition)
        list->ResourceBarrier(1, &back);
    const bool ok = submit(*slot);
    if (ok && lightCopied)
        lightCopyFence_ = slot->fenceValue;
    return ok;
}

UINT QuadCompositor::bind_sources(UINT slotIndex, ID3D12Resource* focus) {
    auto srv = [&](ID3D12Resource* r, UINT index) {
        const D3D12_RESOURCE_DESC d = r->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC v = {};
        v.Format = compose_read_format(d.Format, viewFormat_);  // (one rule: eyes, focus, pieces)
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(r, &v, srv_cpu(index));
    };
    if (outer_) {
        srv(outer_.Get(), slotIndex * kSrvsPerSlot);
    } else {  // focus_layer: no outer copy made (FocusLayerPS's modes 7-8 never read it)
        D3D12_SHADER_RESOURCE_VIEW_DESC none = {};
        none.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        none.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        none.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(nullptr, &none, srv_cpu(slotIndex * kSrvsPerSlot));
    }
    if (focus) {
        srv(focus, slotIndex * kSrvsPerSlot + 1);
    } else {  // (the eyes alone: a null view, read as 0 under a focus weight of 0)
        D3D12_SHADER_RESOURCE_VIEW_DESC none = {};
        none.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        none.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        none.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(nullptr, &none, srv_cpu(slotIndex * kSrvsPerSlot + 1));
    }
    if (outer_ &&
        focus) {  // (each change: the focus image must be decoded as the eyes are, or it looks lifted and milky)
        const DXGI_FORMAT focusFormat = focus->GetDesc().Format, outerFormat = outer_->GetDesc().Format;
        if (focusFormat != focusSaid_ || outerFormat != outerSaid_) {
            focusSaid_ = focusFormat;
            outerSaid_ = outerFormat;
            const DXGI_FORMAT focusRead = compose_read_format(focusFormat, viewFormat_),
                              outerRead = compose_read_format(outerFormat, viewFormat_);
            logf("compositor: focus image fmt %d read as %d, eyes fmt %d read as %d (view fmt %d): %s",
                 static_cast<int>(focusFormat), static_cast<int>(focusRead), static_cast<int>(outerFormat),
                 static_cast<int>(outerRead), static_cast<int>(viewFormat_),
                 is_srgb_colour(focusRead) == is_srgb_colour(outerRead)
                     ? "decoded as the eyes are"
                     : "NOT decoded as the eyes are (sRGB on one side only)");
        }
    }
    srv(light_.Get(), slotIndex * kSrvsPerSlot + 2);
    UINT pieceMask = 0;
    for (UINT p = 0; p < 3; ++p) {
        if (pieces_[p]) {
            srv(pieces_[p].Get(), slotIndex * kSrvsPerSlot + 3 + p);
            pieceMask |= 1u << p;
        } else {  // a null view: reads 0, never sampled without the piece
            D3D12_SHADER_RESOURCE_VIEW_DESC none = {};
            none.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            none.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            none.Texture2D.MipLevels = 1;
            device_->CreateShaderResourceView(nullptr, &none, srv_cpu(slotIndex * kSrvsPerSlot + 3 + p));
        }
    }
    return pieceMask;
}

bool QuadCompositor::record_light(ID3D12GraphicsCommandList* list, const float (&source0)[4], const float (&source1)[4]) {
    bool lightCopied = false;
    {
        // The helmet's light: each eye's sides, from the outer views, blended over frames.
        D3D12_CPU_DESCRIPTOR_HANDLE lightRtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
        lightRtv.ptr += static_cast<SIZE_T>(kSlots) * rtvIncrement_;
        D3D12_RESOURCE_BARRIER toTarget =
            transition(light_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &toTarget);
        list->SetPipelineState(lightPipeline_.Get());
        list->OMSetRenderTargets(1, &lightRtv, FALSE, nullptr);
        const float factor = lightFresh_ ? 1.0f : kLightBlend, factors[4] = {factor, factor, factor, factor};
        list->OMSetBlendFactor(factors);
        const D3D12_VIEWPORT lightVp{0, 0, 4, 2, 0, 1};
        const D3D12_RECT lightScissor{0, 0, 4, 2};
        list->RSSetViewports(1, &lightVp);
        list->RSSetScissorRects(1, &lightScissor);
        float constants[kConstants] = {};
        light_constants(source0, source1, constants);
        list->SetGraphicsRoot32BitConstants(0, kComposeRootConstants, constants, 0);
        list->DrawInstanced(3, 1, 0, 0);
        if (lightWanted_ && lightReadback_ && !lightCopyFence_) {  // for read_light
            D3D12_RESOURCE_BARRIER toCopy =
                transition(light_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1, &toCopy);
            D3D12_TEXTURE_COPY_LOCATION dst{lightReadback_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint = lightFootprint_;
            D3D12_TEXTURE_COPY_LOCATION src{light_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            D3D12_RESOURCE_BARRIER back =
                transition(light_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &back);
            lightCopied = true;
            lightWanted_ = false;
        } else {
            D3D12_RESOURCE_BARRIER lightToRead =
                transition(light_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &lightToRead);
        }
        lightFresh_ = false;
    }
    return lightCopied;
}

bool QuadCompositor::draw_helmet_layer(ID3D12Resource* target, const HelmetLayerDraw& d) {
    if (!ready_ || !outerValid_ || !target || !has_helmet_pieces())
        return false;
    const UINT slotIndex = slotIndex_ % kSlots;
    Slot* slot = next_slot();
    if (!slot)
        return false;
    const UINT pieceMask = bind_sources(slotIndex, outer_.Get());  // no focus view here
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(kSlots + 1) * rtvIncrement_;
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = kHelmetLayerFormat;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(target, &rtvDesc, rtv);
    ID3D12GraphicsCommandList* list = slot->list.Get();
    ID3D12DescriptorHeap* heaps[] = {srvHeap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rootSignature_.Get());
    list->SetGraphicsRootDescriptorTable(1, srv_gpu(slotIndex * kSrvsPerSlot));
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const bool lightCopied = record_light(list, d.outerSource[0], d.outerSource[1]);
    list->SetPipelineState(helmetLayerPipeline_.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    const D3D12_VIEWPORT vp{0, 0, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0, 1};
    list->RSSetViewports(1, &vp);
    float constants[kConstants] = {};
    helmet_layer_constants(d, pieceMask, visor_tints(d.visorBlend), visor_white_point(), constants);
    list->SetGraphicsRoot32BitConstants(0, kComposeRootConstants, constants, 0);
    // Only the bands the pieces draw on (the rest of the image is never submitted).
    const std::vector<HelmetBand> whole = {{0, 1}};
    for (const HelmetBand& b : d.bands.empty() ? whole : d.bands) {
        const D3D12_RECT scissor{0, static_cast<LONG>(std::floor(b.top * desc.Height)), static_cast<LONG>(desc.Width),
                                 static_cast<LONG>(std::ceil(b.bottom * desc.Height))};
        list->RSSetScissorRects(1, &scissor);
        list->DrawInstanced(3, 1, 0, 0);
    }
    const bool ok = submit(*slot);
    if (ok && lightCopied)
        lightCopyFence_ = slot->fenceValue;
    return ok;
}

bool QuadCompositor::draw_focus_layer(ID3D12Resource* focusImage, D3D12_RESOURCE_STATES focusState, ID3D12Resource* target,
                                      const EyeComposition (&eyes)[2], const int (&rects)[2][4]) {
    if (!ready_ || !focusLayerPipeline_ || !focusImage || !target)
        return false;
    const UINT slotIndex = slotIndex_ % kSlots;
    Slot* slot = next_slot();
    if (!slot)
        return false;
    bind_sources(slotIndex, focusImage);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(slotIndex) * rtvIncrement_;
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = kHelmetLayerFormat;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(target, &rtvDesc, rtv);
    ID3D12GraphicsCommandList* list = slot->list.Get();
    const bool focusTransition = (focusState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0;  // (as compose)
    D3D12_RESOURCE_BARRIER toRead = transition(focusImage, focusState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (focusTransition)
        list->ResourceBarrier(1, &toRead);
    ID3D12DescriptorHeap* heaps[] = {srvHeap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rootSignature_.Get());
    list->SetGraphicsRootDescriptorTable(1, srv_gpu(slotIndex * kSrvsPerSlot));
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetPipelineState(focusLayerPipeline_.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    // The whole image cleared first: past a smaller focus view (a live resize) nothing shows (alpha 0).
    const float clear[4] = {0, 0, 0, 0};
    list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    for (int eye = 0; eye < 2; ++eye) {
        float constants[kConstants] = {};
        compose_constants(eyes[eye], eye, constants);
        for (int i = 0; i < 4; ++i)  // FocusLayerPS: the region's tangents in the helmet opening's slot (none: the box)
            constants[40 + i] = eyes[eye].regionTan[i];
        const D3D12_VIEWPORT vp{static_cast<float>(rects[eye][0]), static_cast<float>(rects[eye][1]),
                                static_cast<float>(rects[eye][2]), static_cast<float>(rects[eye][3]), 0, 1};
        const D3D12_RECT scissor{rects[eye][0], rects[eye][1], rects[eye][0] + rects[eye][2], rects[eye][1] + rects[eye][3]};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &scissor);
        list->SetGraphicsRoot32BitConstants(0, kComposeRootConstants, constants, 0);
        list->DrawInstanced(3, 1, 0, 0);
    }
    D3D12_RESOURCE_BARRIER back = transition(focusImage, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, focusState);
    if (focusTransition)
        list->ResourceBarrier(1, &back);
    return submit(*slot);
}

bool QuadCompositor::draw_periphery_upscale(ID3D12Resource* target, const float (&src)[2][4], const int (&dst)[2][4]) {
    if (!ready_ || !outerValid_ || !upscalePipeline_ || !target)
        return false;
    const UINT slotIndex = slotIndex_ % kSlots;
    Slot* slot = next_slot();
    if (!slot)
        return false;
    bind_sources(slotIndex, outer_.Get());  // (t1 unused here)
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(slotIndex) * rtvIncrement_;
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = kHelmetLayerFormat;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(target, &rtvDesc, rtv);
    ID3D12GraphicsCommandList* list = slot->list.Get();
    ID3D12DescriptorHeap* heaps[] = {srvHeap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rootSignature_.Get());
    list->SetGraphicsRootDescriptorTable(1, srv_gpu(slotIndex * kSrvsPerSlot));
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetPipelineState(upscalePipeline_.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    for (int eye = 0; eye < 2; ++eye) {
        float constants[kConstants] = {};
        for (int i = 0; i < 4; ++i)
            constants[20 + i] = src[eye][i];  // outerSrc
        const D3D12_VIEWPORT vp{static_cast<float>(dst[eye][0]), static_cast<float>(dst[eye][1]),
                                static_cast<float>(dst[eye][2]), static_cast<float>(dst[eye][3]), 0, 1};
        const D3D12_RECT scissor{dst[eye][0], dst[eye][1], dst[eye][0] + dst[eye][2], dst[eye][1] + dst[eye][3]};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &scissor);
        list->SetGraphicsRoot32BitConstants(0, kComposeRootConstants, constants, 0);
        list->DrawInstanced(3, 1, 0, 0);
    }
    return submit(*slot);
}

bool QuadCompositor::draw_scaled(ID3D12Resource* source, ID3D12Resource* target, const float (&src)[2][4],
                                 const int (&dst)[2][4]) {
    if (!ready_ || !scalePipeline_ || !source || !target) return false;
    const UINT slotIndex = slotIndex_ % kSlots;
    Slot* slot = next_slot();
    if (!slot) return false;
    bind_sources(slotIndex, source);
    {  // the source in the outer view's place (t0, which UpscalePS reads)
        const D3D12_RESOURCE_DESC d = source->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC v = {};
        v.Format = compose_read_format(d.Format, viewFormat_);  // (one rule: eyes, focus, pieces)
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(source, &v, srv_cpu(slotIndex * kSrvsPerSlot));
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(slotIndex) * rtvIncrement_;
    const D3D12_RESOURCE_DESC targetDesc = target->GetDesc();
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = is_typeless_colour(targetDesc.Format) ? viewFormat_ : targetDesc.Format;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(target, &rtvDesc, rtv);
    ID3D12GraphicsCommandList* list = slot->list.Get();
    D3D12_RESOURCE_BARRIER toRead =
        transition(source, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(1, &toRead);
    ID3D12DescriptorHeap* heaps[] = {srvHeap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rootSignature_.Get());
    list->SetGraphicsRootDescriptorTable(1, srv_gpu(slotIndex * kSrvsPerSlot));
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetPipelineState(scalePipeline_.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    for (int eye = 0; eye < 2; ++eye) {
        float constants[kConstants] = {};
        for (int i = 0; i < 4; ++i) constants[20 + i] = src[eye][i];  // outerSrc
        const D3D12_VIEWPORT vp{static_cast<float>(dst[eye][0]),
                                static_cast<float>(dst[eye][1]),
                                static_cast<float>(dst[eye][2]),
                                static_cast<float>(dst[eye][3]),
                                0,
                                1};
        const D3D12_RECT scissor{dst[eye][0], dst[eye][1], dst[eye][0] + dst[eye][2], dst[eye][1] + dst[eye][3]};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &scissor);
        list->SetGraphicsRoot32BitConstants(0, kComposeRootConstants, constants, 0);
        list->DrawInstanced(3, 1, 0, 0);
    }
    D3D12_RESOURCE_BARRIER back =
        transition(source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ResourceBarrier(1, &back);
    return submit(*slot);
}

bool QuadCompositor::read_light(float (&rgb)[2][4][3]) {
    if (!lightCopyFence_ || !fence_ || fence_->GetCompletedValue() < lightCopyFence_)
        return false;
    lightCopyFence_ = 0;
    uint8_t* mapped = nullptr;
    if (FAILED(lightReadback_->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
        return false;
    for (int eye = 0; eye < 2; ++eye)
        for (int side = 0; side < 4; ++side) {
            uint16_t texel[4];
            std::memcpy(texel, mapped + lightFootprint_.Offset + static_cast<size_t>(eye) * lightFootprint_.Footprint.RowPitch +
                                   static_cast<size_t>(side) * sizeof(texel),
                        sizeof(texel));
            for (int c = 0; c < 3; ++c)
                rgb[eye][side][c] = half_to_float(texel[c]);
        }
    const D3D12_RANGE nothing{0, 0};
    lightReadback_->Unmap(0, &nothing);
    return true;
}

bool QuadCompositor::upload_piece(int which, const std::vector<uint8_t>& pixels, uint32_t width, uint32_t height) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT}, upload{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
                             DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    D3D12_RESOURCE_DESC bufferDesc = {};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = total;
    bufferDesc.Height = bufferDesc.DepthOrArraySize = bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Com<ID3D12Resource> texture, buffer;
    uint8_t* mapped = nullptr;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                nullptr, IID_PPV_ARGS(&texture))) ||
        FAILED(device_->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer))) ||
        FAILED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
        return false;
    for (UINT y = 0; y < height; ++y)
        std::memcpy(mapped + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    &pixels[static_cast<size_t>(y) * width * 4], static_cast<size_t>(width) * 4);
    buffer->Unmap(0, nullptr);
    Slot* slot = next_slot();
    if (!slot)
        return false;
    D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = footprint;
    slot->list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER ready =
        transition(texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    slot->list->ResourceBarrier(1, &ready);
    if (!submit(*slot)) {
        slot->keep[0] = buffer;  // the list may have gone in before the failed signal
        slot->keep[1] = texture;
        return false;
    }
    if (!wait_fence(fence_.Get(), fenceEvent_, slot->fenceValue, 5000)) {  // the upload buffer must outlive the copy
        slot->keep[0] = buffer;  // freed when the slot is next reused, after the GPU is done with it
        slot->keep[1] = texture;
        log_line("compositor: a helmet image copy didn't finish in 5 s: not loaded");
        return false;
    }
    pieces_[which] = texture;
    return true;
}

bool QuadCompositor::save_left_eye(ID3D12Resource* image, D3D12_RESOURCE_STATES state, const std::wstring& path,
                                   UINT widthDivisor) {
    const D3D12_RESOURCE_DESC desc = image->GetDesc();
    const UINT width = static_cast<UINT>(desc.Width / widthDivisor), height = desc.Height;
    D3D12_RESOURCE_DESC eye = desc;
    eye.Width = width;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 total = 0;
    device_->GetCopyableFootprints(&eye, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bufferDesc = {};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = total;
    bufferDesc.Height = bufferDesc.DepthOrArraySize = bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Com<ID3D12Resource> buffer;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer))))
        return false;
    Slot* slot = next_slot();
    if (!slot)
        return false;
    D3D12_RESOURCE_BARRIER toCopy = transition(image, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    slot->list->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION dst{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION src{image, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    const D3D12_BOX box{0, 0, 0, width, height, 1};
    slot->list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    D3D12_RESOURCE_BARRIER back = transition(image, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    slot->list->ResourceBarrier(1, &back);
    if (!submit(*slot)) {
        slot->keep[0] = buffer;
        return false;
    }
    if (!wait_fence(fence_.Get(), fenceEvent_, slot->fenceValue, 5000)) {
        slot->keep[0] = buffer;  // still being written: freed when the slot is next reused
        log_line("compositor: a capture copy didn't finish in 5 s: not saved");
        return false;
    }

    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
    uint8_t* mapped = nullptr;
    if (FAILED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
        return false;
    for (UINT y = 0; y < height; ++y) {
        uint8_t* row = &pixels[static_cast<size_t>(y) * width * 4];
        std::memcpy(row, mapped + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    static_cast<size_t>(width) * 4);
        for (UINT x = 0; x < width; ++x) {  // RGBA -> BGRA (what every WIC PNG encoder takes), opaque
            std::swap(row[x * 4], row[x * 4 + 2]);
            row[x * 4 + 3] = 255;
        }
    }
    buffer->Unmap(0, nullptr);

    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        Com<IWICImagingFactory> wic;
        Com<IWICStream> stream;
        Com<IWICBitmapEncoder> encoder;
        Com<IWICBitmapFrameEncode> frame;
        WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
        ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
             SUCCEEDED(wic->CreateStream(&stream)) &&
             SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
             SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
             SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
             SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
             SUCCEEDED(frame->SetSize(width, height)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
             format == GUID_WICPixelFormat32bppBGRA &&
             SUCCEEDED(frame->WritePixels(height, width * 4, static_cast<UINT>(pixels.size()), pixels.data())) &&
             SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    }
    if (SUCCEEDED(co))
        CoUninitialize();
    return ok;
}

bool QuadCompositor::save_report_image(ID3D12Resource* image, D3D12_RESOURCE_STATES state, const std::wstring& path,
                                       UINT widthDivisor, std::shared_ptr<std::atomic<uint64_t>> budgetUsed) {
    if (!ready_ || !image || !budgetUsed) return false;
    const D3D12_RESOURCE_DESC desc = image->GetDesc();
    const DXGI_FORMAT f = desc.Format;
    const bool rgba =
        f == DXGI_FORMAT_R8G8B8A8_TYPELESS || f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    const bool bgra = f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
                      f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8X8_UNORM ||
                      f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    if ((!rgba && !bgra) || desc.SampleDesc.Count != 1 || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        logf("report images: %ls not saved: format %d, %u samples (8-bit colour, one sample only)", path.c_str(),
             static_cast<int>(f), desc.SampleDesc.Count);
        return false;
    }
    const UINT width = static_cast<UINT>(desc.Width / std::max(1u, widthDivisor)), height = desc.Height;
    D3D12_RESOURCE_DESC part = desc;
    part.Width = width;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 total = 0;
    device_->GetCopyableFootprints(&part, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bufferDesc = {};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = total;
    bufferDesc.Height = bufferDesc.DepthOrArraySize = bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Com<ID3D12Resource> buffer;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer))))
        return false;
    Slot* slot = next_slot();
    if (!slot) return false;
    D3D12_RESOURCE_BARRIER toCopy = transition(image, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    slot->list->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION dst{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION src{image, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    const D3D12_BOX box{0, 0, 0, width, height, 1};
    slot->list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    D3D12_RESOURCE_BARRIER back = transition(image, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    slot->list->ResourceBarrier(1, &back);
    slot->keep[0] = buffer;  // (the thread holds it too: freed by whichever lets go last)
    if (!submit(*slot)) return false;
    // The wait, the read and the PNG on a thread of ours: the caller is inside the game's xrReleaseSwapchainImage.
    std::thread([fence = fence_, value = slot->fenceValue, buffer, footprint, width, height, swap = rgba, path,
                 budgetUsed] {
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool done = event && SUCCEEDED(fence->SetEventOnCompletion(value, event)) &&
                          WaitForSingleObject(event, 10000) == WAIT_OBJECT_0 &&
                          fence->GetCompletedValue() != UINT64_MAX;
        if (event) CloseHandle(event);
        uint8_t* mapped = nullptr;
        if (!done || FAILED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) {
            logf("report images: %ls not saved (the copy didn't finish in 10 s)", path.c_str());
            return;
        }
        unsigned w = 0, h = 0;
        const std::vector<uint8_t> bgra = report_images::shrink_bgra(
            mapped + footprint.Offset, width, height, footprint.Footprint.RowPitch,
            report_images::shrink_factor(width, report_images::kReportImageMaxWidth), swap, w, h);
        const D3D12_RANGE none{0, 0};
        buffer->Unmap(0, &none);
        // A PNG is at most its raw size (plus a little): reserved first, the file's real size kept.
        const uint64_t reserve = bgra.size() + 4096;
        uint64_t used = budgetUsed->load();
        while (report_images::fits(used, reserve) && !budgetUsed->compare_exchange_weak(used, used + reserve)) {
        }
        if (!report_images::fits(used, reserve)) {
            logf("report images: %ls not saved: the session's %llu MB for report pictures are used", path.c_str(),
                 static_cast<unsigned long long>(report_images::kReportImageBytes >> 20));
            return;
        }
        const bool ok = write_png_bgra(path, bgra, w, h);
        WIN32_FILE_ATTRIBUTE_DATA a{};
        const uint64_t bytes = ok && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)
                                   ? (uint64_t{a.nFileSizeHigh} << 32) | a.nFileSizeLow
                                   : 0;
        budgetUsed->fetch_sub(reserve - std::min(reserve, bytes));
        logf("report images: %ls %s (%ux%u from %ux%u, %llu KB)", path.c_str(), ok ? "saved" : "FAILED", w, h, width,
             height, static_cast<unsigned long long>(bytes >> 10));
    }).detach();
    return true;
}

bool QuadCompositor::save_views4_captures(ID3D12Resource* views, ID3D12Resource* output, const std::wstring& prefix) {
    if (!ready_)
        return false;
    return save_left_eye(views, D3D12_RESOURCE_STATE_RENDER_TARGET, prefix + L"-views.png", 1) &&
           save_left_eye(output, D3D12_RESOURCE_STATE_RENDER_TARGET, prefix + L"-output.png");
}

bool QuadCompositor::save_census_captures(ID3D12Resource* views, ID3D12Resource* focus, D3D12_RESOURCE_STATES focusState,
                                          ID3D12Resource* output, const std::wstring& prefix) {
    if (!ready_)
        return false;
    return save_left_eye(views, D3D12_RESOURCE_STATE_RENDER_TARGET, prefix + L"-views.png", 1) &&
           (!focus || save_left_eye(focus, focusState, prefix + L"-focus.png", 1)) &&
           save_left_eye(output, D3D12_RESOURCE_STATE_RENDER_TARGET, prefix + L"-output.png", 1);
}

bool QuadCompositor::save_captures(ID3D12Resource* focusImage, ID3D12Resource* output, const std::wstring& prefix) {
    if (!ready_ || !outerValid_)
        return false;
    return save_left_eye(outer_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, prefix + L"-outer.png") &&
           save_left_eye(focusImage, D3D12_RESOURCE_STATE_RENDER_TARGET, prefix + L"-focus.png") &&
           save_left_eye(output, D3D12_RESOURCE_STATE_RENDER_TARGET, prefix + L"-output.png");
}

void QuadCompositor::shutdown() {
    // Nothing is released under the GPU: wait in steps (a hung GPU gets removed by the driver's timeout,
    // after which releasing is fine); past the cap the objects are leaked rather than freed while in use.
    bool idle = true;
    if (fence_ && fenceCounter_) {
        for (int step = 0; step < 30 && !wait_fence(fence_.Get(), fenceEvent_, fenceCounter_, 1000); ++step) {
            if (device_removed(fence_.Get()))
                break;
            if (step == 0)
                log_line("compositor: shutdown waiting for the GPU to finish its compositions");
            if (!fenceEvent_)
                Sleep(1000);
        }
        idle = device_removed(fence_.Get()) || fence_->GetCompletedValue() >= fenceCounter_;
    }
    if (!idle) {
        log_line("compositor: the GPU didn't finish in 30 s: its resources are leaked, not released");
        for (Slot& s : slots_) {
            s.allocator.Detach();
            s.list.Detach();
            for (auto& k : s.keep)
                k.Detach();
        }
        for (auto& p : pieces_)
            p.Detach();
        outer_.Detach();
        light_.Detach();
        lightReadback_.Detach();
        lightPipeline_.Detach();
        helmetLayerPipeline_.Detach();
        focusLayerPipeline_.Detach();
        upscalePipeline_.Detach();
        scalePipeline_.Detach();
        pipeline_.Detach();
        rootSignature_.Detach();
        srvHeap_.Detach();
        rtvHeap_.Detach();
        fence_.Detach();
        fenceEvent_ = nullptr;  // the fence may still signal it
    }
    for (Slot& s : slots_)
        s = Slot{};
    outer_.Reset();
    light_.Reset();
    lightReadback_.Reset();
    lightCopyFence_ = 0;
    lightWanted_ = false;
    for (auto& p : pieces_)
        p.Reset();
    clear_pieces();
    lightPipeline_.Reset();
    helmetLayerPipeline_.Reset();
    focusLayerPipeline_.Reset();
    upscalePipeline_.Reset();
    scalePipeline_.Reset();
    lightFresh_ = true;
    pipeline_.Reset();
    rootSignature_.Reset();
    srvHeap_.Reset();
    rtvHeap_.Reset();
    fence_.Reset();
    queue_.Reset();
    device_.Reset();
    if (fenceEvent_)
        CloseHandle(fenceEvent_);
    fenceEvent_ = nullptr;
    outerValid_ = ready_ = gpuWaitLogged_ = false;
}

}  // namespace simqvfr
