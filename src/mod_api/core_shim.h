// The core's services inside a first-party mod's DLL (core_shim.cpp): bound once, by the mod's entry, to the host
// table the core passed it.
#pragma once

#include <cstddef>

#include "mod_api.h"

namespace sqvfr_shim {

// The host table of Sim-QVFR 2.0.0, the oldest core a first-party mod's mod.json names in minSimQvfr: it ends at
// framegen_wanted (appended 2026-12-02); 2.0.0 to 2.0.3 shipped this same table. A shorter one is a pre-2.0.0 core.
constexpr std::size_t kOldestHostSize = offsetof(SqvfrHost, framegen_wanted) + sizeof(SqvfrHost::framegen_wanted);

// False: no table, another ABI, or a table shorter than kOldestHostSize (the mod then refuses the core, logged). A
// table shorter than this mod's own binds: each service checks its entry against the core's size and answers its
// default beyond it (logged once here).
bool bind(const SqvfrHost* host);
// The table bound (null before bind): for a service a mod uses through mod.hpp (sqvfr::Fixation).
const SqvfrHost* bound_host();

}  // namespace sqvfr_shim
