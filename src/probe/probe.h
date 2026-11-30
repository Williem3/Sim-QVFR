// The D3D12 trace's sampling window (probe/d3d12_trace.h): every 1800 frames, the next few frames' calls in order. (The
// log-only hooks on ACE's engine functions this file once held went with ACE's addresses: deprecate/ace-abi-addresses.)
#pragma once

namespace simqvfr {

// Called by the OpenXR layer once per xrEndFrame to drive the per-frame sampling window.
void probe_frame_end();
// True while the periodic every-call sampling window is open.
bool probe_sequence_active();

}  // namespace simqvfr
