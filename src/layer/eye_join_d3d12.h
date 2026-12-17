// Separate eyes on D3D12 (mod_api.h SqvfrFocusImages::separate_eyes): a game that submits each eye in a swapchain of
// its own (an OpenVR game through OpenComposite) has its two eye images joined, as each frame releases them, into a
// double-wide swapchain of the layer's own. That chain is what the quad pipeline adopts (Quad::appChain), so the D3D12
// compositor (views4_compose, replay_compose) and views4_submit read it exactly as they read a double-wide game's (ACE).
// Off unless the game's mod asks: a double-wide game never reaches any of this.
#pragma once

#include "xr.h"

namespace simqvfr::layer {

// layerCreateSwapchain, after the runtime made `chain`: true when it is one of the game's two eye chains (the join
// claims it: not adopted as a double-wide target). Makes and adopts the join chain once both eyes exist.
bool eye_join_created(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain chain);
// layerEnumerateSwapchainImages and layerAcquireSwapchainImage, for an eye chain: its images, and the one acquired.
void eye_join_images(XrSwapchain chain, const XrSwapchainImageD3D12KHR* images, uint32_t count);
void eye_join_acquired(XrSwapchain chain, uint32_t index);

// layerReleaseSwapchainImage, for any chain. NotEye: not an eye chain, carry on. Held: the frame's first eye, its release
// waits for the other (return XR_SUCCESS). Joined: both eyes copied into the join image, which is acquired and is
// Quad::appImages[appAcquired] (compose from it as at a double-wide game's release, then call eye_join_finish).
// Passed: the eye went out unjoined (eye_join_finish releases it).
enum class EyeJoinStep { NotEye, Held, Joined, Passed };
EyeJoinStep eye_join_release(XrSwapchain chain);
// After eye_join_release: releases the join image (if joined) and the game's eye images, `chain`'s last.
XrResult eye_join_finish(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info);

// xrEndFrame, before the pipeline sees the frame: a projection layer whose views are the two eye chains, joined this
// frame, is pointed at the join chain (each eye its half). An eye still held (the other never came) is released.
const XrFrameEndInfo* eye_join_frame_end(const XrFrameEndInfo* info);

// layerDestroySwapchain: an eye chain going takes the join with it; returns the join chain to destroy (the adopted
// chain's teardown), or XR_NULL_HANDLE.
XrSwapchain eye_join_destroyed(XrSwapchain chain);
// The session ended: everything forgotten (the runtime's chains went with it).
void eye_join_session_ended();

}  // namespace simqvfr::layer
