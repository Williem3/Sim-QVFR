// sim-qvfr-rf2.dll's one export (SIM_QVFR_RF2_AS_MOD): rFactor 2's mod entry (mod_entry.cpp), with the core's services
// bound to the host table first (mod_api/core_shim.h).
#include "../../mod_api/core_shim.h"
#include "adapter.h"

extern "C" __declspec(dllexport) const SqvfrMod* sqvfr_mod_entry(const SqvfrHost* host) {
    if (!sqvfr_shim::bind(host))
        return nullptr;
    return rf2::mod_entry(host);
}
