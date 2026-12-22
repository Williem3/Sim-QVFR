/* Vtable slot numbers taken from the SDK's C interface definitions, so none are hand-counted. */
#define CINTERFACE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#pragma warning(disable : 4201) /* nameless unions in the SDK's C headers */
#include <windows.h>
#include <d3d12.h>
#include <stddef.h>

#define SLOT(vtbl, method) (offsetof(vtbl, method) / sizeof(void*))

size_t simqvfr_slot_CreateRenderTargetView(void) { return SLOT(ID3D12DeviceVtbl, CreateRenderTargetView); }
size_t simqvfr_slot_OMSetRenderTargets(void) { return SLOT(ID3D12GraphicsCommandListVtbl, OMSetRenderTargets); }
size_t simqvfr_slot_RSSetViewports(void) { return SLOT(ID3D12GraphicsCommandListVtbl, RSSetViewports); }
size_t simqvfr_slot_BeginRenderPass(void) { return SLOT(ID3D12GraphicsCommandList4Vtbl, BeginRenderPass); }
size_t simqvfr_slot_CreateCommittedResource(void) { return SLOT(ID3D12DeviceVtbl, CreateCommittedResource); }
size_t simqvfr_slot_CreatePlacedResource(void) { return SLOT(ID3D12DeviceVtbl, CreatePlacedResource); }
size_t simqvfr_slot_CreateCommittedResource1(void) { return SLOT(ID3D12Device4Vtbl, CreateCommittedResource1); }
size_t simqvfr_slot_CreateCommittedResource2(void) { return SLOT(ID3D12Device8Vtbl, CreateCommittedResource2); }
size_t simqvfr_slot_CreatePlacedResource1(void) { return SLOT(ID3D12Device8Vtbl, CreatePlacedResource1); }
size_t simqvfr_slot_CreateCommittedResource3(void) { return SLOT(ID3D12Device10Vtbl, CreateCommittedResource3); }
size_t simqvfr_slot_CreatePlacedResource2(void) { return SLOT(ID3D12Device10Vtbl, CreatePlacedResource2); }
size_t simqvfr_slot_SetPipelineState(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetPipelineState); }
size_t simqvfr_slot_DrawInstanced(void) { return SLOT(ID3D12GraphicsCommandListVtbl, DrawInstanced); }
size_t simqvfr_slot_DrawIndexedInstanced(void) { return SLOT(ID3D12GraphicsCommandListVtbl, DrawIndexedInstanced); }
size_t simqvfr_slot_Dispatch(void) { return SLOT(ID3D12GraphicsCommandListVtbl, Dispatch); }
size_t simqvfr_slot_CopyBufferRegion(void) { return SLOT(ID3D12GraphicsCommandListVtbl, CopyBufferRegion); }
size_t simqvfr_slot_CopyTextureRegion(void) { return SLOT(ID3D12GraphicsCommandListVtbl, CopyTextureRegion); }
size_t simqvfr_slot_ResourceBarrier(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ResourceBarrier); }
size_t simqvfr_slot_ExecuteIndirect(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ExecuteIndirect); }
size_t simqvfr_slot_Close(void) { return SLOT(ID3D12GraphicsCommandListVtbl, Close); }
size_t simqvfr_slot_Reset(void) { return SLOT(ID3D12GraphicsCommandListVtbl, Reset); }
size_t simqvfr_slot_SetGraphicsRootSignature(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetGraphicsRootSignature); }
size_t simqvfr_slot_SetDescriptorHeaps(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetDescriptorHeaps); }
size_t simqvfr_slot_SetGraphicsRootDescriptorTable(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetGraphicsRootDescriptorTable); }
size_t simqvfr_slot_SetGraphicsRoot32BitConstant(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetGraphicsRoot32BitConstant); }
size_t simqvfr_slot_SetGraphicsRoot32BitConstants(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetGraphicsRoot32BitConstants); }
size_t simqvfr_slot_SetGraphicsRootConstantBufferView(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetGraphicsRootConstantBufferView); }
size_t simqvfr_slot_SetGraphicsRootShaderResourceView(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetGraphicsRootShaderResourceView); }
size_t simqvfr_slot_IASetPrimitiveTopology(void) { return SLOT(ID3D12GraphicsCommandListVtbl, IASetPrimitiveTopology); }
size_t simqvfr_slot_IASetIndexBuffer(void) { return SLOT(ID3D12GraphicsCommandListVtbl, IASetIndexBuffer); }
size_t simqvfr_slot_IASetVertexBuffers(void) { return SLOT(ID3D12GraphicsCommandListVtbl, IASetVertexBuffers); }
size_t simqvfr_slot_RSSetScissorRects(void) { return SLOT(ID3D12GraphicsCommandListVtbl, RSSetScissorRects); }
size_t simqvfr_slot_OMSetStencilRef(void) { return SLOT(ID3D12GraphicsCommandListVtbl, OMSetStencilRef); }
size_t simqvfr_slot_CreateDepthStencilView(void) { return SLOT(ID3D12DeviceVtbl, CreateDepthStencilView); }
size_t simqvfr_slot_ExecuteCommandLists(void) { return SLOT(ID3D12CommandQueueVtbl, ExecuteCommandLists); }
size_t simqvfr_slot_SetComputeRootSignature(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetComputeRootSignature); }
size_t simqvfr_slot_SetComputeRoot32BitConstants(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetComputeRoot32BitConstants); }
size_t simqvfr_slot_SetComputeRootConstantBufferView(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetComputeRootConstantBufferView); }
size_t simqvfr_slot_SetComputeRootDescriptorTable(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetComputeRootDescriptorTable); }
size_t simqvfr_slot_CreateShaderResourceView(void) { return SLOT(ID3D12DeviceVtbl, CreateShaderResourceView); }
size_t simqvfr_slot_CreateUnorderedAccessView(void) { return SLOT(ID3D12DeviceVtbl, CreateUnorderedAccessView); }
size_t simqvfr_slot_CopyDescriptorsSimple(void) { return SLOT(ID3D12DeviceVtbl, CopyDescriptorsSimple); }
size_t simqvfr_slot_CreateConstantBufferView(void) { return SLOT(ID3D12DeviceVtbl, CreateConstantBufferView); }
size_t simqvfr_slot_CreateRootSignature(void) { return SLOT(ID3D12DeviceVtbl, CreateRootSignature); }
size_t simqvfr_slot_CreateDescriptorHeap(void) { return SLOT(ID3D12DeviceVtbl, CreateDescriptorHeap); }
size_t simqvfr_slot_CreateGraphicsPipelineState(void) { return SLOT(ID3D12DeviceVtbl, CreateGraphicsPipelineState); }
size_t simqvfr_slot_CreatePipelineState(void) { return SLOT(ID3D12Device2Vtbl, CreatePipelineState); }
size_t simqvfr_slot_CreatePipelineLibrary(void) { return SLOT(ID3D12Device1Vtbl, CreatePipelineLibrary); }
size_t simqvfr_slot_LoadGraphicsPipeline(void) { return SLOT(ID3D12PipelineLibraryVtbl, LoadGraphicsPipeline); }
size_t simqvfr_slot_LoadPipeline(void) { return SLOT(ID3D12PipelineLibrary1Vtbl, LoadPipeline); }
size_t simqvfr_slot_CreateComputePipelineState(void) { return SLOT(ID3D12DeviceVtbl, CreateComputePipelineState); }
size_t simqvfr_slot_LoadComputePipeline(void) { return SLOT(ID3D12PipelineLibraryVtbl, LoadComputePipeline); }
size_t simqvfr_slot_CreateCommandSignature(void) { return SLOT(ID3D12DeviceVtbl, CreateCommandSignature); }
/* The ACE replay's op census (replay_op_census): pass-through counters on the command list's other calls. */
size_t simqvfr_slot_ClearUnorderedAccessViewUint(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ClearUnorderedAccessViewUint); }
size_t simqvfr_slot_ClearUnorderedAccessViewFloat(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ClearUnorderedAccessViewFloat); }
size_t simqvfr_slot_ClearRenderTargetView(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ClearRenderTargetView); }
size_t simqvfr_slot_ClearDepthStencilView(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ClearDepthStencilView); }
size_t simqvfr_slot_CopyResource(void) { return SLOT(ID3D12GraphicsCommandListVtbl, CopyResource); }
size_t simqvfr_slot_ResolveSubresource(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ResolveSubresource); }
size_t simqvfr_slot_ExecuteBundle(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ExecuteBundle); }
size_t simqvfr_slot_BeginQuery(void) { return SLOT(ID3D12GraphicsCommandListVtbl, BeginQuery); }
size_t simqvfr_slot_EndQuery(void) { return SLOT(ID3D12GraphicsCommandListVtbl, EndQuery); }
size_t simqvfr_slot_ResolveQueryData(void) { return SLOT(ID3D12GraphicsCommandListVtbl, ResolveQueryData); }
size_t simqvfr_slot_SetMarker(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetMarker); }
size_t simqvfr_slot_BeginEvent(void) { return SLOT(ID3D12GraphicsCommandListVtbl, BeginEvent); }
size_t simqvfr_slot_SetGraphicsRootUnorderedAccessView(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetGraphicsRootUnorderedAccessView); }
size_t simqvfr_slot_SetComputeRoot32BitConstant(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetComputeRoot32BitConstant); }
size_t simqvfr_slot_SetComputeRootShaderResourceView(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetComputeRootShaderResourceView); }
size_t simqvfr_slot_SetComputeRootUnorderedAccessView(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetComputeRootUnorderedAccessView); }
size_t simqvfr_slot_SetPredication(void) { return SLOT(ID3D12GraphicsCommandListVtbl, SetPredication); }
size_t simqvfr_slot_DispatchMesh(void) { return SLOT(ID3D12GraphicsCommandList6Vtbl, DispatchMesh); }
size_t simqvfr_slot_CreateCommandList(void) {
    return SLOT(ID3D12DeviceVtbl, CreateCommandList);
}
size_t simqvfr_slot_CreateCommandList1(void) {
    return SLOT(ID3D12Device4Vtbl, CreateCommandList1);
}
size_t simqvfr_slot_CopyDescriptors(void) {
    return SLOT(ID3D12DeviceVtbl, CopyDescriptors);
}
size_t simqvfr_slot_EnhancedBarrier(void) {
    return SLOT(ID3D12GraphicsCommandList7Vtbl, Barrier);
}
size_t simqvfr_slot_EndRenderPass(void) {
    return SLOT(ID3D12GraphicsCommandList4Vtbl, EndRenderPass);
}
size_t simqvfr_slot_ResourceGetDesc(void) {
    return SLOT(ID3D12ResourceVtbl, GetDesc);
}
size_t simqvfr_slot_ResourceGetDesc1(void) {
    return SLOT(ID3D12Resource2Vtbl, GetDesc1);
}
size_t simqvfr_slot_ResourceSlots(void) {
    return sizeof(ID3D12Resource2Vtbl) / sizeof(void*);
}
size_t simqvfr_slot_HeapGetDesc(void) {
    return SLOT(ID3D12DescriptorHeapVtbl, GetDesc);
}
size_t simqvfr_slot_HeapSlots(void) {
    return sizeof(ID3D12DescriptorHeapVtbl) / sizeof(void*);
}
/* focus_aa's deferred redraw: the rest of the state a draw depends on (multi-view core, d3d12_multiview.cpp). */
size_t simqvfr_slot_OMSetBlendFactor(void) {
    return SLOT(ID3D12GraphicsCommandListVtbl, OMSetBlendFactor);
}
size_t simqvfr_slot_WriteBufferImmediate(void) {
    return SLOT(ID3D12GraphicsCommandList2Vtbl, WriteBufferImmediate);
}
size_t simqvfr_slot_SetViewInstanceMask(void) {
    return SLOT(ID3D12GraphicsCommandList1Vtbl, SetViewInstanceMask);
}
size_t simqvfr_slot_RSSetShadingRate(void) {
    return SLOT(ID3D12GraphicsCommandList5Vtbl, RSSetShadingRate);
}
size_t simqvfr_slot_RSSetShadingRateImage(void) {
    return SLOT(ID3D12GraphicsCommandList5Vtbl, RSSetShadingRateImage);
}
/* Focus groups (multi-view core): the list's other calls a recorded focus draw can't be moved across. */
size_t simqvfr_slot_ClearState(void) {
    return SLOT(ID3D12GraphicsCommandListVtbl, ClearState);
}
size_t simqvfr_slot_DiscardResource(void) {
    return SLOT(ID3D12GraphicsCommandListVtbl, DiscardResource);
}
size_t simqvfr_slot_CopyTiles(void) {
    return SLOT(ID3D12GraphicsCommandListVtbl, CopyTiles);
}
size_t simqvfr_slot_SOSetTargets(void) {
    return SLOT(ID3D12GraphicsCommandListVtbl, SOSetTargets);
}
size_t simqvfr_slot_AtomicCopyBufferUINT(void) {
    return SLOT(ID3D12GraphicsCommandList1Vtbl, AtomicCopyBufferUINT);
}
size_t simqvfr_slot_AtomicCopyBufferUINT64(void) {
    return SLOT(ID3D12GraphicsCommandList1Vtbl, AtomicCopyBufferUINT64);
}
size_t simqvfr_slot_OMSetDepthBounds(void) {
    return SLOT(ID3D12GraphicsCommandList1Vtbl, OMSetDepthBounds);
}
size_t simqvfr_slot_SetSamplePositions(void) {
    return SLOT(ID3D12GraphicsCommandList1Vtbl, SetSamplePositions);
}
size_t simqvfr_slot_ResolveSubresourceRegion(void) {
    return SLOT(ID3D12GraphicsCommandList1Vtbl, ResolveSubresourceRegion);
}
size_t simqvfr_slot_SetProtectedResourceSession(void) {
    return SLOT(ID3D12GraphicsCommandList3Vtbl, SetProtectedResourceSession);
}
size_t simqvfr_slot_InitializeMetaCommand(void) {
    return SLOT(ID3D12GraphicsCommandList4Vtbl, InitializeMetaCommand);
}
size_t simqvfr_slot_ExecuteMetaCommand(void) {
    return SLOT(ID3D12GraphicsCommandList4Vtbl, ExecuteMetaCommand);
}
size_t simqvfr_slot_BuildRaytracingAccelerationStructure(void) {
    return SLOT(ID3D12GraphicsCommandList4Vtbl, BuildRaytracingAccelerationStructure);
}
size_t simqvfr_slot_EmitRaytracingAccelerationStructurePostbuildInfo(void) {
    return SLOT(ID3D12GraphicsCommandList4Vtbl, EmitRaytracingAccelerationStructurePostbuildInfo);
}
size_t simqvfr_slot_CopyRaytracingAccelerationStructure(void) {
    return SLOT(ID3D12GraphicsCommandList4Vtbl, CopyRaytracingAccelerationStructure);
}
size_t simqvfr_slot_SetPipelineState1(void) {
    return SLOT(ID3D12GraphicsCommandList4Vtbl, SetPipelineState1);
}
size_t simqvfr_slot_DispatchRays(void) {
    return SLOT(ID3D12GraphicsCommandList4Vtbl, DispatchRays);
}
size_t simqvfr_slot_OMSetFrontAndBackStencilRef(void) {
    return SLOT(ID3D12GraphicsCommandList8Vtbl, OMSetFrontAndBackStencilRef);
}
size_t simqvfr_slot_RSSetDepthBias(void) {
    return SLOT(ID3D12GraphicsCommandList9Vtbl, RSSetDepthBias);
}
size_t simqvfr_slot_IASetIndexBufferStripCutValue(void) {
    return SLOT(ID3D12GraphicsCommandList9Vtbl, IASetIndexBufferStripCutValue);
}
size_t simqvfr_slot_SetProgram(void) {
    return SLOT(ID3D12GraphicsCommandList10Vtbl, SetProgram);
}
size_t simqvfr_slot_DispatchGraph(void) {
    return SLOT(ID3D12GraphicsCommandList10Vtbl, DispatchGraph);
}
