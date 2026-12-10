// The clean streaming mirror ([mirror], quad/mirror_settings.h): a flat 16:9 view cut from one eye's FINAL image (the
// one the runtime gets, after QVFR composed it: focus and periphery merged, no menus or OSD), shown in a "Sim-QVFR
// Mirror" window (OBS Window Capture) and sent as the Spout2 feed "Sim-QVFR" (OBS Spout2 plugin). Part of the signed
// core, so it works with anti-cheat on and for every game, whatever its mod does.
//
// How: the layer's calls below it (xrCreateSwapchain, xrAcquire/ReleaseSwapchainImage, xrEndFrame) are wrapped, so
// the game's own swapchains and the layer's output chains are seen alike. Each xrEndFrame says which swapchain and
// rectangle each eye's final image is in, remembered per swapchain (frame generation submits real and generated frames
// from different chains, or different images of one). When such a swapchain's image is released, one GPU copy of the
// crop goes into a free shared slot on the game's queue; the xrEndFrame that submits that very image publishes it (a
// shared fence signalled, the mirror woken), so every frame the headset gets, real or generated, reaches the mirror in
// order, and an image released but never submitted never does. A thread of the mirror's own, with its own D3D11 device
// on the same GPU, draws the newest published slot into the window and the Spout texture. The game never waits on it.
#pragma once

#include "xr.h"

namespace simqvfr::layer {

struct Dispatch;

// xr_layer.cpp, once the runtime's functions are loaded: wraps the five calls in `d`.
void mirror_wrap_dispatch(Dispatch& d);
// layerCreateSession / layerDestroySession.
void mirror_session_created(const XrBaseInStructure* binding);
void mirror_session_destroyed();
// focus_layer: the layer's focus chain (views4: ACE's D3D12 path, the D3D11 compositor's), made through the wrapped
// xrCreateSwapchain. Its quads (focus_layer=2) are then the focus the mirror stacks over the periphery, never taken for
// a helmet's or an overlay's.
void mirror_focus_chain(XrSwapchain chain);

}  // namespace simqvfr::layer
