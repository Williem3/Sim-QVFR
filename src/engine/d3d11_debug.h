// Direct3D's debug layer on a game's D3D11 device (development diagnostics): D3D11CreateDevice(AndSwapChain) detoured
// from the layer's instance creation until the game makes its device, the debug flag added (d3d11_3SDKLayers.dll, the
// Windows "Graphics Tools" feature), and the layer's errors, corruption and warnings written to the log, each kind a
// few times. Off by default: the debug layer costs frame time. 2026-11-28: ACC lost its device within 50 ms of the first
// composed frame at 300% focus density, an instant GPU fault no CPU stack names.
#pragma once

struct ID3D11Device;

namespace simqvfr::d3d11_debug {

// Detours device creation; the next device made gets the debug layer. False: MinHook or d3d11.dll unavailable.
bool install(const char* tag);
// The device made with it (null: none yet, or the layer missing: then made without it, as the game asked).
ID3D11Device* device();
// The debug layer's stored messages written to the log (errors, corruption, warnings; each id at most 3 times, 400
// lines in all) and cleared; the errors and corruption among them counted back. Any thread.
unsigned drain();

}  // namespace simqvfr::d3d11_debug
