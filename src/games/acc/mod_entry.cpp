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

namespace {
const SqvfrHost* modHost = nullptr;
int leafTrees = -1, leafFences = -1;
}  // namespace

// ACC's own settings (settings.json, the launcher's Game tab, [mod_acc] of sim-qvfr.ini): leaf edges, read again
// every call (the adapter's frame end, every half second), so a change on the launcher reaches the drive.
void read_mod_settings() {
    if (!modHost)
        return;
    const int trees = static_cast<int>(sqvfr::setting_int(modHost, "leaf_edges_trees", 110));
    const int fences = static_cast<int>(sqvfr::setting_int(modHost, "leaf_edges_fences", 0));
    if (trees == leafTrees && fences == leafFences)
        return;
    leafTrees = trees;
    leafFences = fences;
    api_focus_set_leaf_edges(trees, fences);
}

bool rendering_method_four_views(const wchar_t* ini) {
    if (modHost)
        return sqvfr::setting_choice(modHost, "rendering_method", "api") == "four_views";
    wchar_t v[32] = {};
    GetPrivateProfileStringW(L"mod_acc", L"rendering_method", L"api", v, 32, ini);
    return _wcsicmp(v, L"four_views") == 0;
}

const SqvfrMod* mod_entry(const SqvfrHost* host) {
    if (!host || host->abi != SQVFR_ABI_VERSION || !host->gameId || _stricmp(host->gameId, kGame.id) != 0)
        return nullptr;
    modHost = host;
    static simqvfr::mod_api::AdapterMod mod(adapter());
    static const SqvfrMod table = sqvfr::mod_table(mod, kGame.id);
    return &table;
}

}  // namespace acc
