// The core's services for game mods (mod_api.h SqvfrHost): the one table every mod gets, filled from the core's own
// log, ini, hooks and code patches, so a mod shares the process's single copy of each (one log file, one MinHook).
#pragma once

#include <string>

#include "../quad/views4_layout.h"
#include "mod_api.h"

namespace simqvfr::mod_api {

// Lives for the process.
const SqvfrHost& host_table();

// `host` (a mod's own copy of the host table, which lives for the process) is a first-party mod's: its lookups get
// Sim-QVFR's first-party extensions (mod_ext.h). Only the core marks a table, before it calls the mod's entry; a copy
// a mod makes of its table is never a first-party one.
void mark_first_party(const SqvfrHost* host);
bool first_party_host(const SqvfrHost* host);

// The layout SqvfrHost::view_rect answers from: the mod's (one per process) launch layout at its qvfr_start, then
// each live layout, and whether its image is in eye columns.
void note_view_layout(const Views4Layout& layout, bool eyeColumns);

// The ini mods' approvals and settings are in: SIM_QVFR_INI (the launcher sets it), else sim-qvfr.ini beside the core.
std::wstring mods_ini();

}  // namespace simqvfr::mod_api
