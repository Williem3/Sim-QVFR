// ACC's API-level probe, log only ([experiment] acc_api_probe=1, with baseline=1: ACC's own two eyes). The census the
// D3D11-layer QVFR is designed from (docs/recon-acc.md "API-level QVFR + multi-view: fit"), seen through Direct3D
// alone: no game code hooked, no game memory read or written.
//
// - Shaders, at their creation on ACC's device (the device its OpenXR session is given, on a vtable copy,
//   engine/object_vtable.h; UE makes it before xrCreateInstance, so devices created later are the runtime's or
//   OpenComposite's and are left alone; shaders made before the session aren't seen): each distinct vertex
//   shader converted both ways (dxbc::add_second_view, add_instanced_view; the instanced twin created by D3D11 and
//   released), each pixel shader's input signature read (SV_Position read, the eye index UE packs for its
//   instanced views), whether reflection data was left in. acc_api_dump=1 saves the bytecode in logs\shaders (the
//   game's code: local only).
// - Constant buffers: created (size, usage, with data or not), mapped, updated: how UE fills its View uniform buffer.
// - The immediate context (engine/context_hooks.h): every draw kind, dispatches, render-target and viewport binds.
//   UE's View uniform buffer is recognised by its size: the buffer bound at vertex slot 0 of its instanced-stereo
//   scene draws (even instance counts). Every 8th frame the draws are classified (instanced or not, which slots hold
//   a View buffer, the viewport) and a summary logged every 900 frames.
// - The census frames (acc_api_census_frame, default 1800, then every acc_api_census_every = 2700 frames,
//   acc_api_censuses = 5 in all, so one lands in the cockpit): every pass of such a frame, one line each (targets,
//   viewports, draw kinds, dispatches, View buffer slots, first shaders), in logs\acc-api-census-<frame>.txt, and the
//   View buffers' contents (logs\captures\acc-view-ub-<frame>-<n>.bin) for the focus View's offline derivation.
#pragma once

struct ID3D11Device;

namespace acc {

struct ApiProbeConfig {
    bool on = false;
    bool dump = false;
    unsigned censusFrame = 1800;
    unsigned censusEvery = 2700;  // then again every so many frames (0: once)
    unsigned censuses = 5;
};
ApiProbeConfig api_probe_config(const wchar_t* ini);

// xrCreateInstance: the probe readied (nothing hooked yet).
bool api_probe_install(const ApiProbeConfig& config);
// xrCreateSession: the game's device (its shader and buffer creation hooked; again for a new device at a later
// session), its immediate context's hooks installed.
void api_probe_device(ID3D11Device* device);
// Every xrEndFrame: the frame count, the context hooks rescanned, the census and summaries written.
void api_probe_frame_end();
void api_probe_stop();

// For tests: what the probe found so far.
struct ApiProbeTotals {
    unsigned long long vsDistinct = 0, vsSecondView = 0, vsInstanced = 0, vsInstancedCreated = 0;
    unsigned long long psDistinct = 0, psReadPosition = 0, psEyeIndex = 0, withReflection = 0;
    unsigned long long cbCreated = 0, cbMapped = 0, cbUpdated = 0;
    unsigned viewSize = 0;  // the View uniform buffer's size in bytes (0: not found yet)
    unsigned long long sampledFrames = 0, draws = 0, pairDraws = 0, viewPairDraws = 0, viewDraws = 0, viewDispatches = 0,
                       dispatches = 0, noCountDraws = 0;
    unsigned long long censusLines = 0, viewBuffersSaved = 0;
};
ApiProbeTotals api_probe_totals();

}  // namespace acc
