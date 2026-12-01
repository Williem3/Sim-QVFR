// What DLSS / DLAA on the SCS games would need, read off one headset run, log only ([experiment] scs_dlss_probe=1,
// development builds; default 0). Nothing the game draws changes, nothing of the game's is read but its D3D11 calls,
// its constant buffers' contents as the GPU sees them and its shaders' own reflection; no game code or memory. Log lines
// "scs dlss probe:". The questions (LMU's path, engine/dlss_views.h, is the model):
//   A. the camera: which constant buffers the eye passes' draws bind (slot, size, ranged), how the CPU fills them (Map
//      kinds, Update, threads; command lists), the 4x4s in them (a projection, a view, world -> clip: per view or per
//      object), against the located FOV, and the shaders' constant names where their reflection keeps them;
//   B. the jitter's reach: whether the projection follows the located FOV frame to frame ([experiment]
//      scs_dlss_probe_nudge=1: 60 s into driving, 120 frames of a half-pixel FOV shift, its sign +-1 frame by frame
//      from a pseudo-random sequence, so the frame lag between locate and draw is readable too; the game submits the
//      FOV it rendered with, so the headset shows the frames where they belong);
//   C. the game's own TAA: the off-centre terms frame to frame, the post chain's full-screen draws (shader, inputs and
//      target, a history read, motion-vector-like inputs), the G-buffer's formats;
//   D. the eye's scene target before post and the first draw that reads it;
//   E. the depth target, and a whole copy of it timed on the GPU per eye;
//   F. OpenXR: the submitted space, views, FOVs and image rectangles against the eye targets (Scaling).
// Cost: the eye passes' draws are looked at in detail on a handful of frames (5 at the start, then one every 10 s); on
// every other frame one draw's constants per eye (512 bytes) are copied for the jitter. GPU copies only, read back a few
// frames later without waiting (DO_NOT_WAIT), as fixation.cpp's.
#pragma once

#include "../../engine/context_hooks.h"
#include "../../xr.h"

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceChild;

namespace scs {

// The adapter at launch ([experiment] scs_dlss_probe, scs_dlss_probe_nudge).
void dlss_probe_wanted(bool on, bool nudge);
bool dlss_probe_on();
// The context hooks' entries the probe adds and its observers for them (Map, UpdateSubresource, ExecuteCommandList:
// none of the corner's or the pass probe's), set into `o` (the others left as they are).
uint32_t dlss_probe_entries();
void dlss_probe_observers(simqvfr::context_hooks::Observers& o);
// The hooks' install (the thread that ends the frames) and the session's end (after the hooks stop).
void dlss_probe_start(ID3D11Device* device);
void dlss_probe_stop();
// From the corner's or the pass probe's observers, first thing (any thread: the probe follows the thread of the first
// G-buffer bind itself).
void dlss_probe_targets(UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
void dlss_probe_draw(simqvfr::context_hooks::Entry entry, UINT count, UINT instances);
// ExecuteCommandList seen by an observer that keeps its own (the pass probe's).
void dlss_probe_command_list();
// Every xrEndFrame (adapter frame_end).
void dlss_probe_frame_end();
// The game's stereo xrLocateViews, last (the layer's views_located): noted, and nudged during the test. `spaceType`: the
// located space's reference space type (0: not one seen created).
void dlss_probe_located(const XrViewLocateInfo* info, XrView* views, uint32_t count, int spaceType);
void dlss_probe_space(XrSpace space, int type);
// The frame the game submits (before the corner's cut), on the thread that ends the frames.
void dlss_probe_submitted(const XrFrameEndInfo* info);
// lmu::mvr_probe's shader creation (any thread): its reflection read, an id attached.
void dlss_probe_shader(bool pixel, const void* code, size_t size, ID3D11DeviceChild* shader);

}  // namespace scs
