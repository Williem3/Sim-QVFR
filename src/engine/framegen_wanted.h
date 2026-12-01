// Whether frame generation wants motion vectors from the game's mod this run: the core's ini keys read in one place, so
// no mod reads them itself (layer/framegen.h; games/adapter.h framegen_caps, framegen_view). [experiment] framegen != 0
// with framegen_mode other than copy (extrapolate, the default): the mod draws the views' vectors, with DLSS or without.
#pragma once

#include <windows.h>

namespace simqvfr {

// [experiment] framegen_mode=copy: the plain copy of the last real frame, no vectors.
inline bool framegen_mode_copy(const wchar_t* ini) {
    wchar_t mode[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_mode", L"extrapolate", mode, 32, ini);
    return _wcsicmp(mode, L"copy") == 0;
}

inline bool framegen_wanted(const wchar_t* ini) {
    return ini && GetPrivateProfileIntW(L"experiment", L"framegen", 0, ini) != 0 && !framegen_mode_copy(ini);
}

}  // namespace simqvfr
