// Whether frame generation wants motion vectors from the game's mod this run: the core's ini keys read in one place, so
// no mod reads them itself (layer/framegen.h; games/adapter.h framegen_caps, framegen_view). [experiment] framegen != 0
// with framegen_mode other than copy (extrapolate, the default): the mod draws the views' vectors, with DLSS or without.
// In a game mod's own DLL (SIM_QVFR_MOD_BUILD) framegen_wanted is the core's answer through the host table
// (mod_api.h SqvfrHost::framegen_wanted; mod_api/core_shim.cpp), false without it, as sqvfr::framegen_wanted. A game whose
// mod asks for the D3D12 paced engine, with that engine selected, also with framegen_mode=copy (framegen_wanted_ini's
// second form).
#pragma once

#include <windows.h>

#include <atomic>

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

// The same with `pacedD3d12Asked`: the game's mod asks for the D3D12 paced engine (SqvfrMod::framegen_paced_d3d12). With
// [experiment] framegen_engine_d3d12=paced that engine runs, and its framegen_mode is live (copy to extrapolate or
// interpolate while the game runs): its vectors are wanted with framegen_mode=copy too. Every other case answers as
// framegen_wanted_ini(ini).
inline bool framegen_wanted_ini(const wchar_t* ini, bool pacedD3d12Asked) {
    if (framegen_wanted_ini(ini)) return true;
    if (!pacedD3d12Asked || !ini || !*ini || GetPrivateProfileIntW(L"experiment", L"framegen", 0, ini) == 0)
        return false;
    wchar_t engine[16] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_engine_d3d12", L"core", engine, 16, ini);
    return _wcsicmp(engine, L"paced") == 0;
}

#ifdef SIM_QVFR_MOD_BUILD
bool framegen_wanted(const wchar_t* ini);
#else
// The game's adapter asks for the D3D12 paced engine: 1 yes, 0 no, -1 not known yet (set at xrCreateInstance, once the
// game's adapter is known: xr_layer.cpp).
inline std::atomic<int> framegenPacedD3d12Asked{-1};
inline bool framegen_wanted(const wchar_t* ini) {
    return framegen_wanted_ini(ini, framegenPacedD3d12Asked.load() > 0);
}
#endif

}  // namespace simqvfr
