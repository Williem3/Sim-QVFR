// What other files use from hook_entries.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct HookStats {
    std::atomic<uint64_t> calls{0}, ours{0}, d3d12{0}, slowest{0}, threads{0};  // (QPC ticks)
};
extern HookStats hookStats[kHookKinds];
extern std::atomic<bool> timingAlways;
extern thread_local uint32_t timedKinds;
inline int64_t ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
inline double ms(uint64_t t) {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    return static_cast<double>(t) / perMs;
}
// One hook call: its whole time, less what d3d12() wrapped (the call into D3D12 it passes on), is ours. Our own calls
// (Own) aren't counted again; after the first frame nothing is timed.
class HookClock {
  public:
    explicit HookClock(HookKind kind)
        : kind_(kind),
          on_(!ownCalls &&
              (frames.load(std::memory_order_relaxed) == 0 || timingAlways.load(std::memory_order_relaxed))),
          start_(on_ ? ticks() : 0) {}
    ~HookClock() {
        if (!on_) return;
        const int64_t total = ticks() - start_;
        const uint64_t ours = static_cast<uint64_t>(std::max<int64_t>(0, total - inD3d12_));
        HookStats& s = hookStats[kind_];
        s.calls.fetch_add(1, std::memory_order_relaxed);
        s.ours.fetch_add(ours, std::memory_order_relaxed);
        s.d3d12.fetch_add(static_cast<uint64_t>(inD3d12_), std::memory_order_relaxed);
        uint64_t slowest = s.slowest.load(std::memory_order_relaxed);
        while (ours > slowest && !s.slowest.compare_exchange_weak(slowest, ours, std::memory_order_relaxed)) {
        }
        if (!(timedKinds & (1u << kind_))) {
            timedKinds |= 1u << kind_;
            s.threads.fetch_add(1, std::memory_order_relaxed);
        }
    }
    template <typename Call>
    decltype(auto) d3d12(Call&& call) {
        struct Add {
            HookClock* clock;
            int64_t at;
            ~Add() {
                if (clock->on_) clock->inD3d12_ += ticks() - at;
            }
        } add{this, on_ ? ticks() : 0};
        return call();
    }
    HookClock(const HookClock&) = delete;
    HookClock& operator=(const HookClock&) = delete;

  private:
    HookKind kind_;
    bool on_;
    int64_t start_;
    int64_t inD3d12_ = 0;
};
bool ensure_constants(ID3D12Device* d);

inline D3D12_GPU_VIRTUAL_ADDRESS cbv_at(uint32_t slot, bool focus) {
    const D3D12_GPU_VIRTUAL_ADDRESS va = constantsVa.load(std::memory_order_acquire);
    return va ? va + (slot * kViewsPerFrame + (focus ? 1 : 0)) * kCbvBytes : 0;
}
// An eye's own rows (per_eye_rows), flag 1; masks false: with no mask slot resolved (the eye masks).
inline D3D12_GPU_VIRTUAL_ADDRESS per_eye_cbv(uint32_t slot, int eye, bool masks = true) {
    const D3D12_GPU_VIRTUAL_ADDRESS va = constantsVa.load(std::memory_order_acquire);
    return va ? va + (slot * kViewsPerFrame + (masks ? 2 : 4) + eye) * kCbvBytes : 0;
}
// A mask producer's twin's rows for `eye`: no mask slot resolved, row 7.w `unmapped` (its eye-resolution bindings).
inline D3D12_GPU_VIRTUAL_ADDRESS per_eye_producer_cbv(uint32_t slot, int eye, uint32_t unmapped) {
    const D3D12_GPU_VIRTUAL_ADDRESS va = constantsVa.load(std::memory_order_acquire);
    const uint32_t at =
        6 + static_cast<uint32_t>(eye) * (1u << kMaskUnmappedPlaces) + (unmapped & ((1u << kMaskUnmappedPlaces) - 1));
    return va ? va + (slot * kViewsPerFrame + at) * kCbvBytes : 0;
}
// Flag 1 with no mask slot resolved (the stereo rows of per_eye_cbv(masks false)): the focus views read the eye masks.
inline D3D12_GPU_VIRTUAL_ADDRESS focus_no_masks_cbv(uint32_t slot) {
    const D3D12_GPU_VIRTUAL_ADDRESS va = constantsVa.load(std::memory_order_acquire);
    return va ? va + (slot * kViewsPerFrame + kRowFocusNoMasks) * kCbvBytes : 0;
}
inline D3D12_GPU_VIRTUAL_ADDRESS cbv(bool focus) {
    return cbv_at(frameSlot.load(std::memory_order_acquire), focus);
}

using CommittedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                const D3D12_CLEAR_VALUE*, REFIID, void**);
using Committed1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID,
                                                 void**);
using Committed2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID,
                                                 void**);
using Committed3Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32,
                                                 const DXGI_FORMAT*, REFIID, void**);
using PlacedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
                                             D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using RootFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using GfxPsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using ComputePsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID,
                                                 void**);
using StreamPsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID,
                                                void**);
using LibGfxFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*,
                                             REFIID, void**);
using LibComputeFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR,
                                                 const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using LibStreamFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary1*, LPCWSTR,
                                                const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using RtvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using DsvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using SrvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using UavFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*,
                                       const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescriptorsFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                   UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                   D3D12_DESCRIPTOR_HEAP_TYPE);
using CopySimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                              D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using CreateListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                                                 ID3D12PipelineState*, REFIID, void**);
using CreateList1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                  D3D12_COMMAND_LIST_FLAGS, REFIID, void**);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(List*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(List*);
using PsoFn = void(STDMETHODCALLTYPE*)(List*, ID3D12PipelineState*);
using RootSigFn = void(STDMETHODCALLTYPE*)(List*, ID3D12RootSignature*);
using ViewportsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_VIEWPORT*);
using ScissorsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RECT*);
using OmFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE*);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT,
                                            const D3D12_RECT*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT,
                                            const D3D12_RECT*);
using DrawFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, UINT);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, INT, UINT);
using IndirectFn = void(STDMETHODCALLTYPE*)(List*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64,
                                            ID3D12Resource*, UINT64);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, ID3D12Resource*);
using DispatchFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT);
using TableFn = void(STDMETHODCALLTYPE*)(List*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(List*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                              const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using HeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using BarrierFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RESOURCE_BARRIER*);
using EnhancedBarrierFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT32, const D3D12_BARRIER_GROUP*);
using RenderPassFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT,
                                              const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
                                              const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
using GetDescFn = D3D12_RESOURCE_DESC*(STDMETHODCALLTYPE*)(ID3D12Resource*, D3D12_RESOURCE_DESC*);
using GetDesc1Fn = D3D12_RESOURCE_DESC1*(STDMETHODCALLTYPE*)(ID3D12Resource2*, D3D12_RESOURCE_DESC1*);
extern CommittedFn committedOriginal;
extern Committed1Fn committed1Original;
extern Committed2Fn committed2Original;
extern Committed3Fn committed3Original;
extern PlacedFn placedOriginal;
extern RootFn rootOriginal;
extern GfxPsoFn gfxPsoOriginal;
extern ComputePsoFn computePsoOriginal;
extern StreamPsoFn streamPsoOriginal;
extern LibGfxFn libGfxOriginal;
extern LibComputeFn libComputeOriginal;
extern LibStreamFn libStreamOriginal;
extern RtvFn rtvOriginal;
extern DsvFn dsvOriginal;
extern SrvFn srvOriginal;
extern UavFn uavOriginal;
extern CopyDescriptorsFn copyDescriptorsOriginal;
extern CopySimpleFn copySimpleOriginal;
extern CreateListFn createListOriginal;
extern CreateList1Fn createList1Original;
extern ResetFn resetOriginal;
extern CloseFn closeOriginal;
extern PsoFn psoOriginal;
extern RootSigFn rootSigOriginal;
extern ViewportsFn viewportsOriginal;
extern ScissorsFn scissorsOriginal;
extern OmFn omOriginal;
extern ClearRtvFn clearRtvOriginal;
extern ClearDsvFn clearDsvOriginal;
extern DrawFn drawOriginal;
extern DrawIndexedFn drawIndexedOriginal;
extern IndirectFn indirectOriginal;
extern CopyResourceFn copyResourceOriginal;
extern DispatchFn dispatchOriginal;
extern RootSigFn computeRootSigOriginal;
extern TableFn gfxTableOriginal, computeTableOriginal;
extern CopyRegionFn copyRegionOriginal;
extern HeapFn heapOriginal;
extern BarrierFn barrierOriginal;
extern EnhancedBarrierFn enhancedBarrierOriginal;
extern RenderPassFn renderPassOriginal;
void dropped(int kind, void* key, uint64_t generation);
// After module_ending (log.h): true, and a release's records left alone (once a kind, a line says so).
bool exit_ignored(int kind, const void* key);
enum {
    kKindPipeline,
    kKindRoom,
    kKindHeap,
    kKindLive,
    kKindPerEye,
    kKindCompPs,
    kKindLivePipe,
    kKindLiveBuf,
    kKindFogList
};
bool attach_sentinel(ID3D12Object* object, int kind, uint64_t generation);
void erase_twin(ID3D12PipelineState* pso, uint64_t generation /* 0: any */);

void forget_closed(ID3D12Resource* r);
void forget_stereo_write(ID3D12Resource* r);
void forget_records(ID3D12Resource* r, const char* why);  // (below: records naming it without a reference)
void forget_flags_room(const void* r);                    // (below: a widened flags pass's room no longer one)
void erase_room(ID3D12Resource* r, uint64_t generation /* 0: any */);

void forget_heap(ID3D12DescriptorHeap* heap, uint64_t generation);
void forget_live(ID3D12Resource* r);
void erase_per_eye(ID3D12PipelineState* pso, uint64_t generation);
void comp_ps_forget(const void* pso);
void live_pipe_forget(const void* pso, uint64_t generation);  // (live eyes' record of a pipeline: below)
void live_buffer_forget(const void* buffer, uint64_t va);     // (live eyes' record of a buffer: below)
void dropped(int kind, void* key, uint64_t generation);

}  // namespace impl
}  // namespace simqvfr::mv12
