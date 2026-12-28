// The core's services for game mods (mod_api.h SqvfrHost): the one table every mod gets, filled from the core's own
// log, ini, hooks and code patches, so a mod shares the process's single copy of each (one log file, one MinHook).
#pragma once

#include <string>

#include "../engine/d3d12_multiview.h"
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

// SqvfrHost::d3d12_multiview's sized structs as the core reads them: a struct cut short (a mod built before a field)
// gives that field's default (the eye size offered, no debug image; a density of 1, the box's height as its width).
// The player's keys from the launch's ini (iniOverride: the tests' ini in its place).
mv12::Options mv12_start_options(const SqvfrD3D12MultiViewStart* start, const wchar_t* iniOverride = nullptr);
mv12::FocusAaInputs mv12_focus_aa_args(const SqvfrFocusAaInputs* in);  // (as far as its size)
// ... for the direct focus_aa entry: SQVFR_FOCUS_AA_GAME_FSR dropped (it is focus_aa_after_upscaler's).
mv12::FocusAaInputs mv12_focus_aa_direct_args(const SqvfrFocusAaInputs* in);
// The mod's upscaler (set_focus_upscaler) called with the core's FocusUpscale as the ABI's struct, under the mod's
// guard: true only when it answered 1 (for the tests: the marshalling and the decline mapping).
bool mv12_upscale(void* context, const mv12::FocusUpscale& u);
bool mv12_frame_args(const SqvfrD3D12MultiViewFrame* frame, mv12::Geometry& g, double& scale, double& scaleY,
                     bool& offAxis);

}  // namespace simqvfr::mod_api
