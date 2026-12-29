// Whether frame generation wants motion vectors from the game's mod this run: the core's ini keys read in one place, so
// no mod reads them itself (layer/framegen.h; games/adapter.h framegen_caps, framegen_view). [experiment] framegen != 0
// with framegen_mode other than copy (extrapolate, the default): the mod draws the views' vectors, with DLSS or without.
// In a game mod's own DLL (SIM_QVFR_MOD_BUILD) framegen_wanted is the core's answer through the host table
// (mod_api.h SqvfrHost::framegen_wanted; mod_api/core_shim.cpp), false without it, as sqvfr::framegen_wanted.
#pragma once

#include <windows.h>

namespace simqvfr {

// [experiment] framegen_mode=copy: the plain copy of the last real frame, no vectors.
inline bool framegen_mode_copy(const wchar_t* ini) {
    wchar_t mode[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_mode", L"extrapolate", mode, 32, ini);
    return _wcsicmp(mode, L"copy") == 0;
}

inline bool framegen_wanted_ini(const wchar_t* ini) {
    return ini && *ini && GetPrivateProfileIntW(L"experiment", L"framegen", 0, ini) != 0 && !framegen_mode_copy(ini);
}

#ifdef SIM_QVFR_MOD_BUILD
bool framegen_wanted(const wchar_t* ini);
#else
inline bool framegen_wanted(const wchar_t* ini) { return framegen_wanted_ini(ini); }
#endif

}  // namespace simqvfr
