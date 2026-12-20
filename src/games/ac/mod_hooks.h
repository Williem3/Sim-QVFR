// Assetto Corsa's mod: the one observer set it installs per session (SqvfrHost::d3d11_hooks_install: one per process),
// handing each call to W0 (mod_w0.h) and the probe (mod_probe.h) that are attached. Nothing thrown by either crosses
// the ABI: an exception stops that part (its fault()), the other goes on.
#pragma once

#include <cstdint>

#include "mod_api.h"

struct ID3D11DeviceContext;

namespace acmod {

class W0;
class Probe;

// Installs on `context` for `w0` and `probe` (either may be null; both null: nothing). True when hooked.
bool hooks_install(const SqvfrHost* host, ID3D11DeviceContext* context, W0* w0, Probe* probe);
// Out again (the observers waited out by the core); the parts may be detached after it.
void hooks_uninstall(const SqvfrHost* host);
bool hooks_installed();
// The D3D11 entries observed (bits of SQVFR_D3D11_*); `w1`: W1's too (ExecuteCommandList).
uint32_t hooks_wanted(bool w0, bool probe, bool w1 = false, bool fg = false, bool look = false, bool watch = false);

}  // namespace acmod
