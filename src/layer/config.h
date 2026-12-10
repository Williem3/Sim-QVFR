// Reading sim-qvfr.ini at the start of a session: the experiment, live keys, crop and views4 sizes (config.cpp).
#pragma once

#include <string>

#include "games/game.h"
#include "layer/state.h"

namespace simqvfr::layer {

// config.cpp
games::GameFeatures game_features();
LiveSettings read_live(const wchar_t* ini);
std::wstring restart_keys(const wchar_t* ini, bool views4);
Views4Sizes views4_sizes(const wchar_t* ini, double focusFraction, double focusFractionY);
void runtime_info(const wchar_t* key, const std::wstring& value);
std::wstring layer_directory();
// The ini this launch reads: SIM_QVFR_INI from a launcher, else the one next to the DLL.
std::wstring experiment_ini();
// [experiment] native_quad_views (1, auto, the default; 0 off) in it: read before the instance exists, to ask for
// XR_VARJO_quad_views. `why`: the reason, for the log.
bool native_quad_wanted(std::string* why);
// Whether the focus layer's tail (layer/focus_tail.h) is linked in at the end of the chain: [experiment]
// focus_layer_tail (1, the default) with the focus layer asked for as a projection layer ([quad] focus_layer_on=1,
// [experiment] focus_layer not 2). Read before the instance exists, like native_quad_wanted. `why`: for the log.
bool focus_tail_wanted(std::string* why);
void load_experiment();
// Why the showcase's Stock can't run now (quad/showcase.h), null when it can: it is the whole native eye, so not with the
// FOV crop on, nor on ACE's API path launched below the native size (ACE sizes its targets once).
const char* stock_refusal();

}  // namespace simqvfr::layer
