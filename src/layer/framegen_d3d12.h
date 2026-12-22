// Frame generation on a D3D12 session (ACE's API path, replay_compose): the warp of layer/framegen/ is D3D11 code, so
// on D3D12 it runs on a D3D11On12 device made on the game's own device and queue. Its work then lands on the game's
// queue after the frame it reads (the composed output was drawn there at ACE's image release), with no fence of ours.
//
// - The device: made at the first xrWaitFrame with frame generation asked for on a D3D12 session with replay compose
//   (framegen_d3d12_composited, the guard's composedD3D12); framegen/keep.cpp's session_device() returns it there
//   (sessionGraphics.d3d11 stays null on D3D12: other code keeps its meaning).
// - The layer's D3D12 output chain (quad.outChain): each image wrapped once (CreateWrappedResource, RENDER_TARGET in and
//   out: the state an OpenXR D3D12 colour image rests in, which the compositor keeps), cached, let go when the chain goes.
//   Frame N's composed image and its eyes' geometry (the record replay_compose keeps per output image) stand in for
//   views4_d3d11's v4d3d11_submitted_image / v4d3d11_composed_eyes; the chain's next image for the in-place warp
//   (v4d3d11_framegen_acquire / release) is acquired under quad.mutex, held until its release, so ACE's own composition
//   at its image release never interleaves its acquire with ours.
// - The game's D3D12 inputs (FramegenView::motion12 / depth12): wrapped per resource in the state the mod says they rest
//   in, cached (let go after kIdleSlots slots unused).
// - Per slot: the wrapped resources the slot reads acquired (AcquireWrappedResources) before the warp's D3D11 work, released
//   and flushed to the game's queue before the output image's xrReleaseSwapchainImage (the runtime reads it after).
// - No D3D11 swapchain of the layer's own on D3D12: a view that can't be warped or copied in place is skipped (the
//   runtime shows frame N's image again), counted with its reason for the stats line.
// Every call but framegen_d3d12_composited is made under framegen/state.h's fg.mutex.
#pragma once

#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

#include "games/adapter.h"
#include "layer/framegen_warp.h"
#include "xr.h"

namespace simqvfr::layer {

struct ComposedEyes;  // layer.h

// Whether native D3D12 warp (dedicated DIRECT queue, no D3D11On12) is requested ([experiment] framegen_d3d12_native=1).
void framegen_d3d12_configure(bool native);
// True when the native D3D12 warp backend is active (dedicated DIRECT queue; D3D11On12 not used).
bool framegen_d3d12_native_active();
// Called in framegen_keep() right before next.EndFrame: signals the cross-queue fence on quad.queue so the dedicated
// warp queue waits until all frame N producers (composition, DLAA copies, D3D12 vectors/flow) finish on the GPU.
void framegen_d3d12_mark_kept();
// Native D3D12: frame N's submitted output image (quad.outImages[quad.fgSubmitted]) and its view format.
bool framegen_d3d12_submitted_image12(XrSwapchain chain, ID3D12Resource** image, int64_t* format);

// One eye's native D3D12 warp inputs and precomputed constants (built by framegen/, executed on fg12's DIRECT queue).
struct NativeD3D12WarpEye {
    int eye = 0;  // 0 left, 1 right
    ID3D12Resource* frameN = nullptr;
    int64_t format = 0;
    int32_t dstX = 0, dstY = 0, dstW = 0, dstH = 0;
    int32_t srcX = 0, srcY = 0, srcW = 0, srcH = 0;
    ID3D12Resource *motion = nullptr, *depth = nullptr;
    int motionState = 0, depthState = 0;
    unsigned texW = 0, texH = 0;
    bool focus = false;
    ID3D12Resource *focusMotion = nullptr, *focusDepth = nullptr;
    int focusMotionState = 0, focusDepthState = 0;
    unsigned focusTexW = 0, focusTexH = 0;
    ID3D12Resource *reactive = nullptr, *focusReactive = nullptr;
    int reactiveState = 0, focusReactiveState = 0;
    ID3D12Resource *glassOpaque = nullptr, *glassComposed = nullptr;
    ID3D12Resource *focusGlassOpaque = nullptr, *focusGlassComposed = nullptr;
    int glassState = 0, focusGlassState = 0;
    WarpConstants pushOuter{}, pushFocus{}, warp{};
    XrTime realTime = 0, previousRealTime = 0;
    float orientation[4] = {0, 0, 0, 1};
    unsigned lumaW = 0, lumaH = 0;
};

// Native D3D12: previous real frame's luma orientation for eye `eye` (if kept for `previousRealTime` at lumaW x lumaH).
bool framegen_d3d12_native_luma_orientation(int eye, XrTime previousRealTime, unsigned lumaW, unsigned lumaH,
                                            float (&orientation)[4]);

// Native D3D12 interpolation: previous real frame's orientation for eye `eye` (when hist[prev] matches previousRealTime).
bool framegen_d3d12_native_hist_orientation(int eye, XrTime previousRealTime, float (&orientation)[4]);

// Native D3D12 interpolation: copies real frame N into the 2-slot history ring (plus half-res linear depth per eye).
// When `canPresentInterp` is true and history holds N-1, acquires the next output image, renders midpoint N-0.5 into it,
// releases it (so the caller's next.EndFrame presents N-0.5), and returns true (real N is held for the next slot).
bool framegen_d3d12_native_interp_present(XrSwapchain chain, const NativeD3D12WarpEye* eyes, size_t eyeCount,
                                          bool canPresentInterp, uint32_t* countsOut, uint64_t countsSeqIn,
                                          bool& countsReady, uint64_t& countsSeqOut, double& slotGpuMs,
                                          int& outIndexUsed, int& frameIndexUsed);

// Native D3D12 interpolation: presents the held real frame N from the history ring into the next output image on the
// intermediate slot via CopyResource (~0.1 ms GPU).
bool framegen_d3d12_native_present_held(XrSwapchain chain, double& slotGpuMs, int& outIndexUsed);

// Native D3D12 interpolation: invalidates history ring (on disarm, resize, swapchain or session teardown).
void framegen_d3d12_native_interp_reset();

// Native D3D12: acquires the next image of `chain`, runs push + warp + luma on the dedicated DIRECT queue synced via
// fence with quad.queue, releases the swapchain image, and returns true if drawn. `countsOut` (when non-null and a
// previous slot's readback finished) receives kWarpCountsTotal uint32s along with its `countsSeqOut`; `slotGpuMs`
// receives the latest completed slot GPU time (negative if none ready yet).
bool framegen_d3d12_native_warp_slot(XrSwapchain chain, const NativeD3D12WarpEye* eyes, size_t eyeCount,
                                     uint32_t* countsOut, uint64_t countsSeqIn, bool& countsReady,
                                     uint64_t& countsSeqOut, double& slotGpuMs, int& outIndexUsed,
                                     int& frameIndexUsed);

// Offline test helper: verifies native D3D12 barrier helper logic and compiles kWarpShader + kInterpShader entry points.
bool framegen_d3d12_native_selftest();
// Offline D3D12 WARP pixel-level gates: run push_ps + dist_ps + interp_ps (Picture Perfect) and push_ps + ps
// (Lowest Latency) across symmetric VR driving scenarios and assert zero doubling, slivers, or clipping.
bool framegen_d3d12_native_interp_warp_selftest();
bool framegen_d3d12_native_extrap_warp_selftest();
// The two gates' fence wait slice (5000 ms; 0: a GPU never done within one wait, as on a loaded PC) and how many of
// their waits ran past a slice (they wait on until done, never reuse what is in flight).
// wait_native_fence after a timed-out wait: `stale` the event left set by the earlier value, `waited` the next value
// waited for to its own completion (not ended by that wake). False: the setup failed.
bool framegen_d3d12_fence_wait_selftest(bool& stale, bool& waited);
void framegen_d3d12_selftest_slice_ms(unsigned long ms);
uint32_t framegen_d3d12_selftest_past_slice();
// A native session ended with its warp queue's last work held on the GPU (a WARP queue waiting on a fence the gate
// signals later). Counts are references besides the gate's own; kept counts are states kept past their end.
struct NativeShutdownSelftest {
    int queueRefsAfterEnd = -1;        // the held session's queue, right after its end
    int keptAfterEnd = -1;             // states kept after that end (from none)
    int inputRefsAfterRelease = -1;    // a slot reference of the held list, after a chain's end let the slots go
    size_t inputsKept = 0;             // slot references kept by that release
    bool restartFresh = false;         // a new session on the same device started with its own queue
    int normalQueueRefsAfterEnd = -1;  // that session (its work done) after its end
    bool capRefused = false;           // a start refused once the most states are kept
    int keptAtCap = -1;
    int keptAfterDone = -1;  // once the held work finished: states still kept
    int queueRefsAfterDone = -1, inputRefsAfterDone = -1;
};
// keepOnTimeout false: the old rule (freed after the wait either way), the control; it stops after queueRefsAfterEnd.
bool framegen_d3d12_native_shutdown_selftest(bool keepOnTimeout, NativeShutdownSelftest& out);

// The guard's composedD3D12: replay compose on a D3D12 session, the D3D12/D3D11On12 backend made (made here at the
// first call, its outcome logged once). False elsewhere (a D3D11 session, a test with no device).
bool framegen_d3d12_composited();
// "framegen: on" for the D3D12 case (logged with framegen_log_line(None) when composedD3D12 armed it).
const char* framegen_d3d12_log_line();
// The D3D11On12 device (null: none made).
ID3D11Device* framegen_d3d12_device();
// A slot's work on D3D12 (the device made): true.
bool framegen_d3d12_active();
// The layer's D3D12 output chain: frame N's image (the one this frame submitted), wrapped, and the format its views take.
bool framegen_d3d12_submitted_image(XrSwapchain chain, ID3D11Texture2D** image, int64_t* format);
// Its composition's eyes, if `chain` is the output chain and this frame (endFrames) submitted a composed image.
bool framegen_d3d12_composed_eyes(XrSwapchain chain, ComposedEyes& eyes);
// The output chain's next image acquired (quad.mutex held until framegen_d3d12_release), wrapped. Null: not that chain,
// an image already out, a chain of one image, the wait timed out, or frame N's own image came back.
ID3D11Texture2D* framegen_d3d12_acquire(XrSwapchain chain);
// The slot's D3D11 work flushed to the game's queue (its wrapped resources released first), then the image released.
void framegen_d3d12_release(XrSwapchain chain);
// The output chain's index of a wrapped image (-1: not one).
int framegen_d3d12_out_index(ID3D11Texture2D* image);
// A D3D12 game's inputs (FramegenView::motion12 / depth12) as views of their wrappers: fv.motion / fv.depth set to them
// (held by `motion` / `depth` and the cache). False: not wrapped (logged once). With `reactive`, the reactive mask
// (FramegenView::reactive12) wrapped too into fv.reactive (left null if it can't be: the vectors used without it).
bool framegen_d3d12_inputs(int view, games::FramegenView& fv, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& motion,
                           Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& depth,
                           Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>* reactive = nullptr,
                           Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>* glassOpaque = nullptr,
                           Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>* glassComposed = nullptr);
// The slot begins: the wrapped resources behind `used` (textures and views' textures) acquired for the D3D11 work. Its
// end: whatever is still acquired released, the context flushed, idle input wrappers let go. `skipEmptyFlush`: no flush
// when nothing is acquired and the slot's output release flushed already (the caller recorded nothing after it:
// framegen_trim_flush).
void framegen_d3d12_slot_begin(const std::vector<ID3D11Resource*>& used);
void framegen_d3d12_slot_end(bool skipEmptyFlush = false);
// Queries recorded outside a slot (the real frame's GPU time) sent to the queue.
void framegen_d3d12_flush();
// D3D11 work on the D3D11On12 device outside a slot (the real frame's GPU timing, the cost timer's start, a dump's
// captures): held inside the D3D12 multi-view service's own scope while the D3D12 backend runs (its D3D12 objects and
// submissions pass the service's hooks untouched), counted by site in the stats line.
enum Fg12OwnSite { kFg12OwnGpuMark, kFg12OwnCost, kFg12OwnDump, kFg12OwnSites };
class Fg12Own {
public:
    explicit Fg12Own(Fg12OwnSite site);
    ~Fg12Own();
    Fg12Own(const Fg12Own&) = delete;
    Fg12Own& operator=(const Fg12Own&) = delete;

private:
    bool on_ = false;
};
// Views not shown this slot (frame N's image repeated), and why (a literal: counted by it; null: why the last
// framegen_d3d12_acquire gave nothing).
void framegen_d3d12_skipped(const char* why, uint64_t views = 1);
// Of the warped-in-place eyes: one warped, or copied (no vectors of their frame or the warp refused).
void framegen_d3d12_in_place(bool warped);
// Its line on the stats line's cadence (nothing when no slot ran on D3D12).
void framegen_d3d12_log_stats();
// The layer's output chain that goes with `chain` (ACE's adopted eye chain), or null: a kept frame showing it is dropped.
XrSwapchain framegen_d3d12_output_of(XrSwapchain chain);
// `chain` (ACE's eye chain or the layer's output chain) is going: the output's wrappers let go.
void framegen_d3d12_chain_destroyed(XrSwapchain chain);
// The session goes: every wrapper and the device let go.
void framegen_d3d12_session_destroyed();

}  // namespace simqvfr::layer
