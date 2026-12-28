// What other files use from deferred_camera.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/deferred_capture.h"

namespace simqvfr::mv12 {
namespace impl {

void comp_submitted(UINT n, ID3D12CommandList* const* cmds, std::vector<std::shared_ptr<const CompSet>>& letGo);

// focus_aa's deferred list: one list of ours per queue (a ring of allocators, our fence), recorded and submitted
// right after the game's ExecuteCommandLists that holds a captured final pass (aa_deferred).
struct DeferredRing {
    static constexpr uint32_t kSlots = 8;
    std::mutex lock;
    ID3D12Device* device = nullptr;  // (identity: the device its objects were made on)
    ComPtr<ID3D12CommandAllocator> alloc[kSlots];
    uint64_t value[kSlots] = {};
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t counter = 0, next = 0;
    bool failed = false;
    // The captures each slot's list drew from (pipeline, root signature, heaps, textures): released when the slot is
    // used again, its fence passed (outside the ring's lock: a release may free a room texture).
    std::vector<FinalCapture> held[kSlots];
};
extern std::unordered_map<const void*, std::shared_ptr<DeferredRing>> deferredRings;
extern std::vector<std::shared_ptr<DeferredRing>> deferredGraveyard;
extern std::mutex deferredRingsLock;
std::shared_ptr<DeferredRing> deferred_ring(ID3D12CommandQueue* q);
void release_held(bool wait);
extern std::mutex deferredLastLock;
extern ComPtr<ID3D12Fence> deferredLastFence;
extern ID3D12CommandQueue* deferredLastQueue;
extern uint64_t deferredLastValue;
extern uint64_t deferredLastFrame;
extern std::atomic<uint64_t> deferredImageMatched, deferredImageWaits;
extern ID3D12Device* deferredLastDevice;
bool deferred_read_state(ID3D12Resource* r, D3D12_RESOURCE_STATES& out, const char*& why);
void say_written_after(const AaJob& j, const std::unordered_map<const void*, uint64_t>& seqOf);
struct CameraGpu {
    ID3D12Device* device = nullptr;
    bool tried = false, ready = false;
    std::string why;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;  // 8 slots x 3 (depth SRV, vectors UAV, counter UAV)
    UINT step = 0, slot = 0;
    ComPtr<ID3D12Resource> counter, zero, readback;  // (a count of the texels filled, read back once)
    int counted = 0;  // 0 not yet, 1 copied to the readback (frame in countFrame), 2 logged
    uint64_t countFrame = 0;
    dxil::CameraMotionEncoding enc;
    const void* pso0 = nullptr;
};
extern CameraGpu cam;
extern std::mutex camLock;
const char* camera_motion(ID3D12GraphicsCommandList* l, const FinalCapture& f,
                          std::vector<ComPtr<ID3D12Resource>>& keep);
const char* deferred_ours(const AaJob& j, const FinalCapture& f, FocusAaInputs& a,
                          std::vector<ComPtr<ID3D12Resource>>& keep);
extern ComPtr<ID3D12Resource> aaExposure[2];
void deferred_exposure(ID3D12GraphicsCommandList* l, const AaJob& j, FocusAaInputs& a);
extern std::atomic<uint64_t> aaDeferredTicks;
extern std::atomic<uint64_t> aaBookTicks;
void aa_deferred_body(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
inline void aa_deferred(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    if (!aa_auto()) return;
    const int64_t t0 = ticks();
    aa_deferred_body(q, n, cmds);
    aaDeferredTicks.fetch_add(static_cast<uint64_t>(ticks() - t0), std::memory_order_relaxed);
}
extern thread_local int64_t aaBookStart;
inline void aa_book_done() {
    if (aaBookStart) aaBookTicks.fetch_add(static_cast<uint64_t>(ticks() - aaBookStart), std::memory_order_relaxed);
    aaBookStart = 0;
}

}  // namespace impl
}  // namespace simqvfr::mv12
