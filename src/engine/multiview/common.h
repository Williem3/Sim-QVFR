// The D3D12 multi-view service (d3d12_multiview.h).
//
// Safety rules this file keeps (each a crash or device-removal risk otherwise):
//  - a twin is bound only at a draw, only when a session started, the service hasn't failed safe and the list's root
//    signature has our CBV bound (the constants exist from the first root signature we append to, zero: flag 0);
//  - every record of a game object (a pipeline's twin, a room texture) goes when the object does: a private-data
//    sentinel on it is released with it; a compute pipeline made at an address drops what that address held;
//  - a both-slice view is made only after the resource's real desc says two layers, and bound only while the resource
//    is still a room texture; a descriptor copied over a game view's handle drops our record of it;
//  - slice 1 follows slice 0's states: each game barrier on one subresource of a room texture is mirrored to slice
//    1's; enhanced barriers or render passes on a room texture make the service fail safe (it can't follow those).
//
// What every file of the service reads first (src/engine/multiview/): the headers the one file included, and the
// namespace its file-local code now lives in (impl).
#pragma once

#include "engine/d3d12_multiview.h"
#include "engine/d3d12_vectors.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <intrin.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <set>
#include <unordered_set>

#include "engine/code_patch.h"
#include "engine/d3d12_focus_cull_logic.h"
#include "engine/d3d12_gpu_profile.h"
#include "engine/d3d12_multiview_framegen_logic.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "engine/dlss_math.h"
#include "engine/dxil_rewrite.h"
#include "engine/focus_home_logic.h"
#include "engine/focus_store_logic.h"
#include "engine/fsr_upscale.h"
#include "engine/ghost_probe_logic.h"
#include "engine/object_vtable.h"
#include "engine/shader_dump.h"
#include "engine/texture_widen.h"
#include "log.h"
#include "probe/framegen_copy.h"
#include "quad/focus_turn.h"

// The service's COM references: WRL's, let go unreleased once the module ends (log.h module_ending). The globals that
// hold them (maskProduced, the tables, our own objects) are destroyed at the process's end, after D3D12 and the
// drivers may have detached and with their locks perhaps held by a killed thread. While the process runs,
// module_ending is false: every reference released as with WRL's. A named namespace, not a global using: the
// service's extern globals of it keep external linkage, and code at global scope can't take WRL's for it unseen.
// (recon: ace/multiview-exit-crash)
namespace simqvfr::mv12 {
inline std::atomic<bool> exitUnreleased{true};  // (the tests' control: false releases them at the end too, as before)
template <class T>
class ComPtr : public Microsoft::WRL::ComPtr<T> {
    using Base = Microsoft::WRL::ComPtr<T>;

  public:
    using Base::Base;
    using Base::operator=;
    ComPtr() = default;
    ComPtr(const ComPtr&) = default;
    ComPtr(ComPtr&&) = default;
    ComPtr(const Base& other) : Base(other) {}
    ComPtr(Base&& other) noexcept : Base(std::move(other)) {}
    ComPtr& operator=(const ComPtr&) = default;
    ComPtr& operator=(ComPtr&&) = default;
    ~ComPtr() {
        // (asked only when it holds one: this runs thousands of times a frame)
        if (this->Get() && exitUnreleased.load(std::memory_order_relaxed) && simqvfr::module_ending()) this->Detach();
    }
};
}  // namespace simqvfr::mv12

extern "C" {
size_t simqvfr_slot_CreateCommittedResource(void);
size_t simqvfr_slot_CreateCommittedResource1(void);
size_t simqvfr_slot_CreateCommittedResource2(void);
size_t simqvfr_slot_CreateCommittedResource3(void);
size_t simqvfr_slot_CreatePlacedResource(void);
size_t simqvfr_slot_CreateRootSignature(void);
size_t simqvfr_slot_CreateGraphicsPipelineState(void);
size_t simqvfr_slot_CreateComputePipelineState(void);
size_t simqvfr_slot_CreatePipelineState(void);
size_t simqvfr_slot_LoadGraphicsPipeline(void);
size_t simqvfr_slot_LoadComputePipeline(void);
size_t simqvfr_slot_LoadPipeline(void);
size_t simqvfr_slot_CreateRenderTargetView(void);
size_t simqvfr_slot_CreateDepthStencilView(void);
size_t simqvfr_slot_CreateShaderResourceView(void);
size_t simqvfr_slot_CreateUnorderedAccessView(void);
size_t simqvfr_slot_CopyDescriptors(void);
size_t simqvfr_slot_CopyDescriptorsSimple(void);
size_t simqvfr_slot_CreateCommandList(void);
size_t simqvfr_slot_CreateCommandList1(void);
size_t simqvfr_slot_Reset(void);
size_t simqvfr_slot_Close(void);
size_t simqvfr_slot_SetPipelineState(void);
size_t simqvfr_slot_SetGraphicsRootSignature(void);
size_t simqvfr_slot_RSSetViewports(void);
size_t simqvfr_slot_RSSetScissorRects(void);
size_t simqvfr_slot_OMSetRenderTargets(void);
size_t simqvfr_slot_ClearRenderTargetView(void);
size_t simqvfr_slot_ClearDepthStencilView(void);
size_t simqvfr_slot_DrawInstanced(void);
size_t simqvfr_slot_DrawIndexedInstanced(void);
size_t simqvfr_slot_ExecuteIndirect(void);
size_t simqvfr_slot_CopyResource(void);
size_t simqvfr_slot_CopyBufferRegion(void);
size_t simqvfr_slot_Dispatch(void);
size_t simqvfr_slot_SetComputeRootSignature(void);
size_t simqvfr_slot_SetGraphicsRootDescriptorTable(void);
size_t simqvfr_slot_SetComputeRootDescriptorTable(void);
size_t simqvfr_slot_CopyTextureRegion(void);
size_t simqvfr_slot_CreateDescriptorHeap(void);
size_t simqvfr_slot_ResourceBarrier(void);
size_t simqvfr_slot_EnhancedBarrier(void);
size_t simqvfr_slot_BeginRenderPass(void);
size_t simqvfr_slot_ResourceGetDesc(void);
size_t simqvfr_slot_ResourceGetDesc1(void);
size_t simqvfr_slot_ResourceSlots(void);
size_t simqvfr_slot_SetComputeRoot32BitConstant(void);
size_t simqvfr_slot_SetComputeRoot32BitConstants(void);
size_t simqvfr_slot_SetComputeRootConstantBufferView(void);
size_t simqvfr_slot_SetComputeRootShaderResourceView(void);
size_t simqvfr_slot_SetComputeRootUnorderedAccessView(void);
size_t simqvfr_slot_SetGraphicsRootUnorderedAccessView(void);
size_t simqvfr_slot_SetGraphicsRootConstantBufferView(void);
size_t simqvfr_slot_SetDescriptorHeaps(void);
size_t simqvfr_slot_EndRenderPass(void);
size_t simqvfr_slot_CreateConstantBufferView(void);
size_t simqvfr_slot_ResolveSubresource(void);
size_t simqvfr_slot_ExecuteCommandLists(void);
size_t simqvfr_slot_CreateCommandSignature(void);
size_t simqvfr_slot_HeapGetDesc(void);
size_t simqvfr_slot_HeapSlots(void);
size_t simqvfr_slot_SetGraphicsRoot32BitConstant(void);
size_t simqvfr_slot_SetGraphicsRoot32BitConstants(void);
size_t simqvfr_slot_SetGraphicsRootShaderResourceView(void);
size_t simqvfr_slot_IASetPrimitiveTopology(void);
size_t simqvfr_slot_IASetVertexBuffers(void);
size_t simqvfr_slot_IASetIndexBuffer(void);
size_t simqvfr_slot_OMSetBlendFactor(void);
size_t simqvfr_slot_OMSetStencilRef(void);
size_t simqvfr_slot_SetPredication(void);
size_t simqvfr_slot_SetViewInstanceMask(void);
size_t simqvfr_slot_WriteBufferImmediate(void);
size_t simqvfr_slot_RSSetShadingRate(void);
size_t simqvfr_slot_RSSetShadingRateImage(void);
size_t simqvfr_slot_ClearUnorderedAccessViewUint(void);
size_t simqvfr_slot_ClearUnorderedAccessViewFloat(void);
size_t simqvfr_slot_ClearState(void);
size_t simqvfr_slot_DiscardResource(void);
size_t simqvfr_slot_CopyTiles(void);
size_t simqvfr_slot_SOSetTargets(void);
size_t simqvfr_slot_BeginQuery(void);
size_t simqvfr_slot_EndQuery(void);
size_t simqvfr_slot_ResolveQueryData(void);
size_t simqvfr_slot_ExecuteBundle(void);
size_t simqvfr_slot_AtomicCopyBufferUINT(void);
size_t simqvfr_slot_AtomicCopyBufferUINT64(void);
size_t simqvfr_slot_OMSetDepthBounds(void);
size_t simqvfr_slot_SetSamplePositions(void);
size_t simqvfr_slot_ResolveSubresourceRegion(void);
size_t simqvfr_slot_SetProtectedResourceSession(void);
size_t simqvfr_slot_InitializeMetaCommand(void);
size_t simqvfr_slot_ExecuteMetaCommand(void);
size_t simqvfr_slot_BuildRaytracingAccelerationStructure(void);
size_t simqvfr_slot_EmitRaytracingAccelerationStructurePostbuildInfo(void);
size_t simqvfr_slot_CopyRaytracingAccelerationStructure(void);
size_t simqvfr_slot_SetPipelineState1(void);
size_t simqvfr_slot_DispatchRays(void);
size_t simqvfr_slot_DispatchMesh(void);
size_t simqvfr_slot_OMSetFrontAndBackStencilRef(void);
size_t simqvfr_slot_RSSetDepthBias(void);
size_t simqvfr_slot_IASetIndexBufferStripCutValue(void);
size_t simqvfr_slot_SetProgram(void);
size_t simqvfr_slot_DispatchGraph(void);
}

namespace simqvfr::mv12 {
// What was one anonymous namespace in one file: found from simqvfr::mv12 as before.
namespace impl {}
using namespace impl;
}  // namespace simqvfr::mv12
