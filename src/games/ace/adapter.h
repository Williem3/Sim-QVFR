// Assetto Corsa EVO's adapter (../adapter.h): its QVFR is the API path (replay_probe.h), gated by fingerprint.h.
#pragma once

#include "../adapter.h"
#include "../../mod_api/mod_api.h"

namespace ace {

simqvfr::games::GameAdapter& adapter();

// Its game-mod table (mod_entry.cpp): the core calls it built in, or the mod DLL exports it (SIM_QVFR_ACE_AS_MOD).
const SqvfrMod* mod_entry(const SqvfrHost* host);

}  // namespace ace
