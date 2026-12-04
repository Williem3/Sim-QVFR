// Assetto Corsa Competizione's adapter (../adapter.h): QVFR at the D3D11 and OpenXR level (api_focus.h), the focus
// views drawn by ACC's own passes into textures of ours, with NVIDIA's multi-view rendering or instancing beside the
// cut eyes, composed by the D3D11 compositor. ACC runs D3D11 through OpenComposite.
#pragma once

#include "../../mod_api/mod_api.h"
#include "../adapter.h"

namespace acc {

simqvfr::games::GameAdapter& adapter();
// Its game-mod table (mod_entry.cpp): the core calls it built in, or the mod DLL exports it (SIM_QVFR_ACC_AS_MOD).
const SqvfrMod* mod_entry(const SqvfrHost* host);
// ACC's own settings (settings.json: leaf edges) read from the host again, applied when they changed.
void read_mod_settings();
// The rendering method chosen in ACC's tab (settings.json "rendering_method"; [mod_acc] of sim-qvfr.ini in a build with
// ACC built in): true for the four views, false for the API route (the default).
bool rendering_method_four_views(const wchar_t* ini);

}  // namespace acc
