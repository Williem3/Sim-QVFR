// Assetto Corsa EVO's adapter (../adapter.h): its QVFR is the API path (replay_probe.h), gated by fingerprint.h.
#pragma once

#include "../adapter.h"

namespace ace {

simqvfr::games::GameAdapter& adapter();

}  // namespace ace
