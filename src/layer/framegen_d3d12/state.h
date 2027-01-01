// Frame generation on a D3D12 session (layer/framegen_d3d12.h): native D3D12 warp on a dedicated DIRECT command
// queue (default, [experiment] framegen_d3d12_native=1) with cross-queue fence sync against quad.queue, or D3D11On12
// fallback (framegen_d3d12_native=0, for A/B).
// This header: what its parts (native_device, native_interp, native_warp, selftests, bridge) share; the objects
// and shared helpers live in state.cpp and native_device.cpp.
#pragma once

#include <d3d11on12.h>
#include <dxgi1_4.h>

#include <atomic>
#include <mutex>
#include <vector>

#include "engine/d3d12_multiview.h"
#include "layer/framegen_d3d12.h"

namespace simqvfr::layer {

namespace framegen_d3d12_impl {

using Microsoft::WRL::ComPtr;

struct Wrapped {
    ID3D12Resource* resource = nullptr;  // (a reference held by the wrapper)
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11Resource> resource11;
    ComPtr<ID3D11ShaderResourceView> srv;  // inputs: their view
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    bool output = false;  // one of the layer's output chain's images
    int outIndex = -1;
    bool acquired = false;
    uint64_t used = 0;  // the slot it was last read in
};

struct Skip {
    const char* why = nullptr;
    uint64_t count = 0;
    bool logged = false;
};

// Native D3D12 warp state (dedicated DIRECT command queue, fence-synced with quad.queue).
constexpr UINT kNativeFrames = 3;
constexpr UINT kNativeDrawsPerFrame = 12;
constexpr UINT kNativeDescsPerDraw = 16;  // 15 SRVs (t0..t14) + 1 UAV (u1)
constexpr UINT kNativeDescsPerFrame = kNativeDrawsPerFrame * kNativeDescsPerDraw;
constexpr UINT kNativeCbStride = 1024;    // >= sizeof(WarpConstants) (720), 256-byte aligned
constexpr UINT kNativeRtvsPerFrame = 12;

struct NativeTex {
    ComPtr<ID3D12Resource> res;
    unsigned w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct NativeLuma : NativeTex {
    XrTime time = 0;
    float orientation[4] = {0, 0, 0, 1};
};

struct NativeHistFrame {
    NativeTex color;               // single full-res copy (updated in-place after interp_ps to halve VRAM)
    NativeTex dist[2];             // quarter-res linear distance (R16_FLOAT) per eye (updated after interp_ps)
    XrTime realTime = 0;
    float orientation[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    bool valid = false;
};

struct NativeRetired {
    ComPtr<IUnknown> obj;
    UINT64 fence = 0;
};

struct NativeD3D12 {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* gameQueue = nullptr;
    ComPtr<ID3D12CommandQueue> warpQueue;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0;
    UINT64 keptFence = 0;
    UINT64 slotFence[kNativeFrames] = {};
    std::vector<ComPtr<ID3D12Resource>> slotRefs[kNativeFrames];
    ComPtr<ID3D12CommandAllocator> alloc[kNativeFrames];
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3DBlob> vsBlob, psBlob, pushPsBlob, lumaPsBlob, distPsBlob, interpPsBlob;
    ComPtr<ID3D12PipelineState> pushPso, lumaPso, warpPso, distPso, interpPso;
    DXGI_FORMAT warpPsoFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT interpPsoFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    UINT srvInc = 0, rtvInc = 0;
    ComPtr<ID3D12Resource> cbUpload;
    uint8_t* cbMapped = nullptr;
    ComPtr<ID3D12Resource> countsBuf;
    D3D12_RESOURCE_STATES countsState = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> countsZeroUpload;
    ComPtr<ID3D12Resource> countsReadback[kNativeFrames];
    bool countsPending[kNativeFrames] = {};
    uint64_t countsSeq[kNativeFrames] = {};
    ComPtr<ID3D12QueryHeap> tsHeap;
    ComPtr<ID3D12Resource> tsReadback;
    bool tsPending[kNativeFrames] = {};
    UINT64 tsFreq = 0;
    NativeTex push[4];
    NativeLuma luma[2][2];
    NativeHistFrame hist;
    ComPtr<IDXGIAdapter3> adapter;
    bool vramLogged = false;
    uint32_t vramSkipCooldown = 0;
    std::vector<NativeRetired> retired;
    UINT frameCursor = 0;
    double gpuSumMs = 0, lastGpuMs = -1.0;
    uint64_t gpuSamples = 0;
};

bool needs_psr_transition(D3D12_RESOURCE_STATES state);
D3D12_RESOURCE_BARRIER make_barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
bool wait_native_fence(NativeD3D12& n, UINT64 val, DWORD ms);

struct Fg12 {
    std::mutex create;
    std::atomic<bool> wantNative{true};
    std::atomic<bool> tried{false}, ready{false}, nativeReady{false};
    std::atomic<ID3D11Device*> device{nullptr};
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11On12Device> on12;
    NativeD3D12 native;
    // Under fg.mutex (framegen/state.h):
    std::vector<Wrapped> wraps;
    XrSwapchain outChain = XR_NULL_HANDLE;  // the chain the output wrappers are of
    std::unique_lock<std::mutex> quadHold;  // quad.mutex from the acquire of the output's next image to its release
    uint64_t slots = 0;
    bool slotOpen = false;
    bool releasedThisSlot = false;  // the output released (and flushed) in the open slot
    uint64_t flushesSkipped = 0;    // since the stats line: slots whose end needed no second flush (framegen_trim_flush)
    bool loggedImage = false, loggedInput[4] = {}, loggedInputFail = false;
    bool loggedReactive[4] = {}, loggedReactiveFail = false;
    bool loggedGlass[4] = {}, loggedGlassFail = false;
    // Since the stats line.
    uint64_t ranSlots = 0, inPlaceSlots = 0, warped = 0, copied = 0;
    std::vector<Skip> skips;
    const char* acquireFailed = nullptr;  // why framegen_d3d12_acquire gave nothing (framegen_d3d12_skipped(nullptr))
    DWORD slotOwnThread = 0;              // the thread whose slot holds the multi-view service's own scope (0: none)
};
extern Fg12 fg12;

// D3D11On12's own D3D12 work (its device's objects, its lists and submissions) is ours, not the game's: the D3D12
// multi-view service passes it through untouched (no root signature appended, no heap tail, no room, no submission
// hook's work), as for the compositor. Held from a slot's begin to its end, and around every other call into it.
using OwnScope = mv12::OwnScope;

DXGI_FORMAT srv_format(DXGI_FORMAT f);
bool native_compile(const char* entry, const char* profile, ComPtr<ID3DBlob>& out);
bool native_compile_interp(const char* entry, const char* profile, ComPtr<ID3DBlob>& out);
bool native_make_pso(ID3D12Device* device, ID3D12RootSignature* rs, ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rtvFormat,
                     ComPtr<ID3D12PipelineState>& out);
bool native_ensure_tex(NativeD3D12& n, NativeTex& t, unsigned w, unsigned h, DXGI_FORMAT fmt);
bool native_ensure_copy_tex(NativeD3D12& n, NativeTex& t, unsigned w, unsigned h, DXGI_FORMAT fmt);
void native_retire_collect(NativeD3D12& n);
size_t native_release_slot_refs(NativeD3D12& n);

constexpr size_t kNativeKeptMax = 4;
size_t native_kept_collect();
void native_shutdown(NativeD3D12& n, bool keepOnTimeout = true);
// The WARP tests may supply the six fixed shader blobs from an earlier successful initialization.
struct SelftestShaders {
    ComPtr<ID3DBlob> vs, ps, push, luma, dist, interp;
};
bool native_init(NativeD3D12& n, ID3D12Device* device, ID3D12CommandQueue* gameQueue,
                 const SelftestShaders* shaders = nullptr);
void write_srv_2d(ID3D12Device* device, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst);
void write_counts_uav(ID3D12Device* device, ID3D12Resource* buf, D3D12_CPU_DESCRIPTOR_HANDLE dst);

}  // namespace framegen_d3d12_impl

}  // namespace simqvfr::layer
