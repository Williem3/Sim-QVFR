// What the launcher's cards show for a game's features (ui/picture.cpp, ui/pane_diagnostics.cpp), pure so the tests
// read a game's rows from its GameInfo (launcher_settings_test: Assetto Corsa). GameFeatures says what a game has; these
// say what the cards make of it.
#pragma once

#include "../games/game.h"

namespace simqvfr::launcher {

// When the Resolution card's sizes reach the running game (its notes; the card's badge stays "Now when lowered").
enum class ResolutionLive {
    NextLaunch,       // no live resolution: everything at the next launch
    InGameSize,       // the D3D11 layer's QVFR (ATS, ETS2): every size live, inside the game's own render size
    Lowered,          // live down from the launch's sizes and back up to them
    FocusOnly,        // the focus views' sizes live (as Lowered), the periphery at the game's next start (AC: the next race)
};
inline ResolutionLive resolution_live(const games::GameFeatures& f) {
    if (f.layerMultiView)
        return ResolutionLive::InGameSize;
    if (!f.liveResolution)
        return ResolutionLive::NextLaunch;
    return f.peripheryNextStart ? ResolutionLive::FocusOnly : ResolutionLive::Lowered;
}

// The Rendering card and the overview's "Focus view by ..." (how each eye's pass draws its focus view).
inline bool multi_view_rows(const games::GameFeatures& f) { return f.multiView || f.layerMultiView || f.multiViewSwitch; }
// The Resolution card's Sharpening slider and the Color card: every game whose compositor runs.
inline bool sharpening_rows(const games::GameFeatures& f) { return f.sharpening; }
// The View & helmet card, with the crop's rows and the helmet's as the game has them.
inline bool view_helmet_card(const games::GameFeatures& f) { return f.fovCrop || f.helmet; }
// Lower periphery texture detail's rows: only where something applies it. For a game with the Render path card
// (Assetto Corsa EVO) that is its Four views path; its classic replay carries no bias.
inline bool texture_detail_rows(const games::GameFeatures& f, bool renderPathCard, bool fourViews) {
    return f.peripheryTextureDetail && (!renderPathCard || fourViews);
}

// The Diagnostics pane's Detailed logs ([launcher] debug_logs): the launcher counts its launches down (main.cpp). A game
// another program starts (GameInfo::externalStart: Assetto Corsa from Content Manager) has no launch of the launcher's
// to count: each of its starts logs in detail while the switch is on (layer/implicit_start.cpp), until it's switched off
// or a launch from the launcher counts it down; the pane says so.
inline bool detailed_logs_counted(const games::GameInfo& game) { return !game.externalStart; }

}  // namespace simqvfr::launcher
