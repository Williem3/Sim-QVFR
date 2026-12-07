// Assetto Corsa Competizione's mod table (adapter.h mod_entry): its GameAdapter forwarded entry for entry
// (mod_api/adapter_mod.h), its focus views' questions through SqvfrMod's public focus-view entries (its launch keys,
// configure, still through the "sqvfr.focus_views" extension, mod_ext.h).
#include "adapter.h"

#include <windows.h>

#include <cstring>

#include "../../mod_api/adapter_mod.h"
#include "../../mod_api/mod.hpp"
#include "api_focus.h"
#include "game.h"

namespace acc {

const SqvfrMod* mod_entry(const SqvfrHost* host) {
    if (!host || host->abi != SQVFR_ABI_VERSION || !host->gameId || _stricmp(host->gameId, kGame.id) != 0)
        return nullptr;
    static simqvfr::mod_api::AdapterMod mod(adapter());
    static const SqvfrMod table = sqvfr::mod_table(mod, kGame.id);
    return &table;
}

}  // namespace acc
