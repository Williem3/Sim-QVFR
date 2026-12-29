// Reading sim-qvfr.ini at the start of a session: the experiment, live keys, crop and views4 sizes (config.cpp).
#pragma once

#include <string>

#include "games/game.h"
#include "layer/state.h"

namespace simqvfr::layer {

// config.cpp
games::GameFeatures game_features();
LiveSettings read_live(const wchar_t* ini);
// [experiment] ace_multiview_live_patch_ahead's default: on for ACE (id "ace"), off for every other game.
inline bool live_patch_ahead_default(const char* gameId) {
    return gameId && gameId[0] == 'a' && gameId[1] == 'c' && gameId[2] == 'e' && gameId[3] == 0;
}
std::wstring restart_keys(const wchar_t* ini, bool views4);
Views4Sizes views4_sizes(const wchar_t* ini, double focusFraction, double focusFractionY);
// The scripted size sweep's focus density (percent; 0: the ini's), taken by views4_sizes in place of focus_density.
void size_sweep_density(int percent);
// The focus density (percent) the focus images were last given on the API path, at launch and by each live apply (0:
// none): the headset menu's "(N% now)" for a capped focus says it only for the value the core really draws.
void live_density_sent(int percent);
int live_density_sent();
void runtime_info(const wchar_t* key, const std::wstring& value);
std::wstring layer_directory();
// The ini this launch reads: SIM_QVFR_INI from a launcher, else the one next to the DLL.
std::wstring experiment_ini();
// [experiment] native_quad_views (1, auto, the default; 0 off) in it: read before the instance exists, to ask for
// XR_VARJO_quad_views. `why`: the reason, for the log.
bool native_quad_wanted(std::string* why);
void load_experiment();
// Why the showcase's Stock can't run now (quad/showcase.h), null when it can: it is the whole native eye, so not with the
// FOV crop on, nor on ACE's API path launched below the native size (ACE sizes its targets once).
const char* stock_refusal();

}  // namespace simqvfr::layer
