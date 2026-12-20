// Which DLSS / FSR card rows the launcher's Picture tab shows for a game (launcher/ui/picture.cpp), from its features
// alone, so the tests read them as the launcher does.
#pragma once

#include "../games/game.h"

namespace simqvfr::launcher {

// A game a mod brings that runs its views through the upscaler service (mod.json "features": {"upscaler": true}).
inline bool upscaler_service_game(const games::GameFeatures& f) {
    return f.upscalerService && !f.sideLoadedDlss;
}

// The DLSS card (FSR's on a PC without an NVIDIA RTX card) at all: Sim-QVFR's own DLSS, or the service's.
inline bool upscaler_card_game(const games::GameFeatures& f) {
    return f.sideLoadedDlss || upscaler_service_game(f);
}

// DLSS and FSR under one switch with the Upscaler row: the SCS games' TAA chain, and the service.
inline bool upscaler_switch_game(const games::GameFeatures& f) {
    return games::dlss_in_game_chain(f) || upscaler_service_game(f);
}

// The Texture sharpening row: not in a game's TAA chain, nor for a game whose mod applies no mip bias (Assetto Corsa).
inline bool texture_sharpening_row(const games::GameFeatures& f) {
    return !games::dlss_in_game_chain(f) && !f.noTextureSharpening;
}

// One game's own tuning rows (light glow, the cars' motion) and the DLSS-NR card: neither in a game's TAA chain nor
// for the service.
inline bool own_tuning_rows(const games::GameFeatures& f) {
    return !games::dlss_in_game_chain(f) && !upscaler_service_game(f);
}

}  // namespace simqvfr::launcher
