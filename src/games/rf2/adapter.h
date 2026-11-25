// rFactor 2's adapter (../adapter.h): QVFR at the D3D11 level (renderer.h).
#pragma once

#include "../adapter.h"
#include "../../mod_api/mod_api.h"

namespace rf2 {

simqvfr::games::GameAdapter& adapter();

// Its game-mod table (mod_entry.cpp): the core calls it built in, or the mod DLL exports it (SIM_QVFR_RF2_AS_MOD).
const SqvfrMod* mod_entry(const SqvfrHost* host);

}  // namespace rf2
