// A game's own short notice in the headset: a title and a few lines on the layer's notice card (the one "Sim-QVFR is
// off" shows on, games/qvfr_off.h) for a few seconds, from any thread, never blocking. A later one replaces one of
// these still showing; it never covers one of the layer's own (that one shows first, then the latest of these if it
// is still due). Sim-QVFR's own game mods reach it through the host extension "sqvfr.notice" (mod_api/mod_ext.h).
// ACC's settings trace says with it which state its fixes' A/B switched to, and that a setting change was recorded
// (games/acc/api_focus_trace.inl).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::games {

// UTF-8 title and lines (split at '\n'), shown for `ms` milliseconds (0: the card's usual time).
void game_notice(const char* titleUtf8, const char* linesUtf8, uint32_t ms);

struct GameNotice {
    std::wstring title;
    std::vector<std::wstring> lines;
    uint32_t ms = 0;
    unsigned sequence = 0;  // 1, 2, ... in the order posted
};
// The layer, from its frame thread: the latest notice posted after sequence `seen`, at most once (seen is then its
// sequence). Notices posted in between are skipped: only the latest one is worth showing.
bool game_notice_take(unsigned& seen, GameNotice& out);

}  // namespace simqvfr::games
