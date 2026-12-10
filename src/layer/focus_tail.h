// The focus layer's tail: the focus layer handed to the runtime below every other OpenXR layer.
//
// Why: the launcher loads the other layers (OpenXR Toolkit, OXRMC, OpenKneeboard, ...) below this one, so they see
// what this layer submits. They expect one stereo projection layer and rewrite every projection layer they get:
// OpenXR Toolkit runs each through its post-process, which writes alpha 1 (the focus layer's feather, premultiplied,
// then fades to black: a dark frame around the focus area), writes the eye's whole field of view into each when its
// FOV override or zoom is on (the focus area stretched over the eye), and gives every colour swapchain images of its
// own that only reach the runtime's through that post-process; OXRMC replaces each view's pose with the eye's.
//
// So, with focus_layer on and a layer between this one and the runtime, this layer links a second, tiny layer of its
// own at the chain's end, right above the runtime (focus_tail_splice, at xrCreateApiLayerInstance; nothing for the
// launcher or the loader to know). From then on:
// - The focus layer's swapchain is made on the runtime itself, past the layers between (FocusChainScope around its
//   xrCreateSwapchain; its other calls are routed by the handle). They never see it.
// - At xrEndFrame this layer's last wrapper (focus_tail_wrap_dispatch) takes the focus layer out of the frame and
//   leaves it for the tail; the layers between get the periphery and everything else, as they always did.
// - The tail finds the periphery's layer in the frame as it arrives, carries the focus views over by whatever was
//   done to the periphery's (focus_tail_math.h) and puts the focus layer back right over it.
// Without a layer between, or with [experiment] focus_layer_tail=0, nothing is linked and the frame goes down whole.
//
// The same wrapper is the focus layer's safety net on any route: a runtime that refuses frames holding it (three in a
// row), or a tail the frames never reach, turns the focus layer off for the session (focus_layer_given_up: composed
// as without it), with the reason in the log.
#pragma once

#include "../xr.h"

namespace simqvfr::layer {

struct Dispatch;

inline constexpr char kTailLayerName[] = "XR_APILAYER_SIM_qvfr_tail";

// At xrCreateApiLayerInstance, before the call down: `own` (this layer's node, the layers below it after it) with
// the tail linked at its end, or `own` itself when it isn't needed (no layer between, VectorXR between) or not
// `wanted` (config.cpp's focus_tail_wanted; `why` for the log). The returned list outlives the create call.
const XrApiLayerNextInfo* focus_tail_splice(const XrApiLayerNextInfo* own, bool wanted, const char* why);

// The dispatch table just loaded: its swapchain calls and xrEndFrame wrapped (before every other wrapper of this
// layer's, so they all see the frame whole).
void focus_tail_wrap_dispatch(Dispatch& d);

// Around the focus layer's xrCreateSwapchain (through `next`, on this thread): made on the runtime itself when the
// tail is linked, and known as the focus layer's on any route.
struct FocusChainScope {
    FocusChainScope();
    ~FocusChainScope();
    FocusChainScope(const FocusChainScope&) = delete;
    FocusChainScope& operator=(const FocusChainScope&) = delete;
};

// The tail is linked and reached the runtime's functions (this instance).
bool focus_tail_linked();

// The focus layer is off for this session: the runtime refused the frames holding it, or the tail was never reached.
bool focus_layer_given_up();

void focus_tail_session_ended();

}  // namespace simqvfr::layer
