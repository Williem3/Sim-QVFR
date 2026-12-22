// What other files use from barriers_debug.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

struct Debug {
    std::mutex rawLock;          // raw, rawFormat, w, h (the game's threads and the compositor's)
    ComPtr<ID3D12Resource> raw;  // slice 1's focus views, copied from the game's target (its format)
    DXGI_FORMAT rawFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t rawW = 0, rawH = 0;
    uint32_t w = 0, h = 0;
    Geometry rawGeometry;    // the frame the last copy's focus passes were drawn with (under rawLock)
    Geometry imageGeometry;  // ... the image debug_image last answered (under rawLock)
    bool imageGeometryKnown = false;
    uint64_t imageSerial = 0;  // the copies recorded up to the image debug_image last answered (under rawLock)
    std::atomic<uint64_t> copies{0};
    std::atomic<uint64_t> copyFrame{0};  // the frame the last copy was recorded in
    // ... as the game's frame being recorded (+1, as focus_aa's jobs count it): set by the game's own list, kept by
    // our deferred list's copy over it (frame generation pairs its inputs with the image by it)
    std::atomic<uint64_t> copyGameFrame{0};
    std::mutex composeLock;        // the compositor's side
    ComPtr<ID3D12Resource> image;  // the focus image: the submitted swap chain image's format (focus_image_formats)
    ComPtr<ID3D12Resource> stage;  // the debug view's UAV target in that format's group, copied into the image
    uint64_t composed = 0;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandAllocator> allocators[3];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    std::mutex graveLock;
    std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>>
        grave;  // released this many frames on (lists may use them)
};
extern Debug debug;
struct GraveClose {  // (destroyed before `debug`: Companion's destructor stops burying from here on)
    ~GraveClose() { graveOpen.store(false, std::memory_order_release); }
};
extern GraveClose graveClose;
extern ComPtr<ID3D12Device> device;
extern ComPtr<ID3D12CommandQueue> queue;
constexpr uint64_t kGraveFrames = 16;

inline void bury(ComPtr<ID3D12Resource> r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(debug.graveLock);
    debug.grave.emplace_back(frames.load() + kGraveFrames, std::move(r));
}

// The focus image's textures (the image, its stage, the copy) when one can't be made: the old one kept until the new
// one is made (a size change back finds it), asked again every kFocusRetryFrames, not every frame; each kind of failure
// said once (a cap in all), its recovery too.
enum FocusMake : uint32_t { kMakeImage, kMakeStage, kMakeCopy };
constexpr const char* kFocusMakeNames[] = {"the focus image", "the focus image's stage", "the focus image's copy"};
struct FocusMakeState {
    std::atomic<uint64_t> next{0};                         // the frame it is asked again from
    std::atomic<int64_t> failedHr{0};                      // the last failure said (S_OK: none since the last success)
    std::atomic<uint32_t> said{0}, failures{0}, total{0};  // (failures: since the last one made)
};
extern FocusMakeState focusMake[3];
extern std::atomic<uint32_t> focusMakeFailNext;
inline bool focus_make_due(FocusMake k) {
    return frames.load(std::memory_order_relaxed) >= focusMake[k].next.load(std::memory_order_relaxed);
}
void focus_make_failed(FocusMake k, HRESULT hr, uint64_t w, uint32_t h);
inline void focus_make_ok(FocusMake k, uint64_t w, uint32_t h) {
    FocusMakeState& f = focusMake[k];
    if (f.failedHr.exchange(S_OK) != S_OK && f.said.fetch_add(1) < 8)
        logf("d3d12 multiview: focus image: %s %llux%u made after %u failure(s): the focus area back",
             kFocusMakeNames[k], static_cast<unsigned long long>(w), h, f.failures.exchange(0));
    f.next.store(0, std::memory_order_relaxed);
}
HRESULT focus_make(VramWhat what, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES state,
                   ComPtr<ID3D12Resource>& made, bool* past);
bool is_typeless(DXGI_FORMAT f);

DXGI_FORMAT readable(DXGI_FORMAT f);
bool comp_srv(const Companion& c, const ViewRec& rec, D3D12_SHADER_RESOURCE_VIEW_DESC& v,
              const CompView* fit = nullptr);
DXGI_FORMAT readable(DXGI_FORMAT f);
void debug_copy(List* l, ID3D12Resource* target, const Room& room, D3D12_RESOURCE_STATES state, uint32_t slot,
                int sub = -1, bool again = false);
void STDMETHODCALLTYPE barrierHook(List* l, UINT n, const D3D12_RESOURCE_BARRIER* b);

}  // namespace impl
}  // namespace simqvfr::mv12
