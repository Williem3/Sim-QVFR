// The clean streaming mirror ([mirror], quad/mirror_settings.h): a flat 16:9 view cut from one eye's FINAL image (the
// one the runtime gets, after QVFR composed it: focus and periphery merged, no menus or OSD), shown in a "Sim-QVFR
// Mirror" window (OBS Window Capture) and sent as the Spout2 feed "Sim-QVFR" (OBS Spout2 plugin). Part of the signed
// core, so it works with anti-cheat on and for every game, whatever its mod does.
//
// How: the layer's calls below it (xrCreateSwapchain, xrAcquire/ReleaseSwapchainImage, xrEndFrame) are wrapped, so
// the game's own swapchains and the layer's output chains are seen alike. xrEndFrame says which swapchain and
// rectangle each eye's final image is in; when that swapchain is next released, one GPU copy of the crop goes into a
// shared texture (3 slots, a shared fence) on the game's queue. A thread of the mirror's own, with its own D3D11
// device on the same GPU, draws the newest slot into the window and the Spout texture. The game never waits on it: a
// slot the mirror is still reading is skipped.
#pragma once

#include "xr.h"

namespace simqvfr::layer {

struct Dispatch;

// xr_layer.cpp, once the runtime's functions are loaded: wraps the five calls in `d`.
void mirror_wrap_dispatch(Dispatch& d);
// layerCreateSession / layerDestroySession.
void mirror_session_created(const XrBaseInStructure* binding);
void mirror_session_destroyed();

}  // namespace simqvfr::layer
