// Frame generation on a D3D12 session (ACE's API path, replay_compose): the warp of layer/framegen.cpp is D3D11 code, so
// on D3D12 it runs on a D3D11On12 device made on the game's own device and queue. Its work then lands on the game's
// queue after the frame it reads (the composed output was drawn there at ACE's image release), with no fence of ours.
//
// - The device: made at the first xrWaitFrame with frame generation asked for on a D3D12 session with replay compose
//   (framegen_d3d12_composited, the guard's composedD3D12); framegen.cpp's session_device() returns it there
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
// Every call but framegen_d3d12_composited is made under framegen.cpp's fg.mutex.
#pragma once

#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

#include "games/adapter.h"
#include "xr.h"

namespace simqvfr::layer {

struct ComposedEyes;  // layer.h
struct FgLayerView;   // layer.h

// The guard's composedD3D12: replay compose on a D3D12 session, the D3D11On12 device made (made here at the first call,
// its outcome logged once). False elsewhere (a D3D11 session, a test with no device).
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
// focus_layer (two layers, nothing composed): `chain` view `view` of this frame's two layers (the periphery's own chain,
// upChain, or the focus layer's); frame N's image of either through framegen_d3d12_submitted_image. False: not one.
bool framegen_d3d12_layer_view(XrSwapchain chain, uint32_t view, FgLayerView& out);
// The output chain's next image acquired (quad.mutex held until framegen_d3d12_release), wrapped. Null: not that chain,
// an image already out, a chain of one image, the wait timed out, or frame N's own image came back. With focus_layer
// the same for its focus chain and the periphery's own chain, both acquired in one slot (quad.mutex held until the
// last is released; the first release flushes the slot's work for both).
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
// Views not shown this slot (frame N's image repeated), and why (a literal: counted by it; null: why the last
// framegen_d3d12_acquire gave nothing).
void framegen_d3d12_skipped(const char* why, uint64_t views = 1);
// Of the warped-in-place eyes: one warped, or copied (no vectors of their frame or the warp refused).
void framegen_d3d12_in_place(bool warped);
// Its line on the stats line's cadence (nothing when no slot ran on D3D12).
void framegen_d3d12_log_stats();
// The layer's own chains that go with `chain` (ACE's adopted eye chain: the output, focus_layer's focus chain and the
// periphery's own chain) added to `out`: a kept frame showing any of them is dropped.
void framegen_d3d12_own_chains_of(XrSwapchain chain, std::vector<XrSwapchain>& out);
// `chain` (ACE's eye chain or the layer's output chain) is going: the output's wrappers let go.
void framegen_d3d12_chain_destroyed(XrSwapchain chain);
// The session goes: every wrapper and the device let go.
void framegen_d3d12_session_destroyed();

}  // namespace simqvfr::layer
