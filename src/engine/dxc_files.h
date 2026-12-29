// The shader compiler's files the four views need beside Sim-QVFR (dxcompiler.dll, dxil.dll: Microsoft's DirectX
// Shader Compiler, shipped with each release): whether one is there and an x64 DLL, read from its headers only (none
// of its code runs). The core's loader (dxil_rewrite.cpp dxc_load) names each place it tried with this and the
// LoadLibrary error; the launcher's launch check (preflight.cpp) says so before a launch.
#pragma once

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <string>

namespace simqvfr::dxc {

enum class FileState { Missing, Unreadable, NotDll, NotX64, Ok };

inline FileState file_state(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return FileState::Missing;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return FileState::Unreadable;
    uint8_t dos[64] = {}, pe[6] = {};
    const bool head = std::fread(dos, 1, sizeof(dos), f) == sizeof(dos) && dos[0] == 'M' && dos[1] == 'Z';
    const long at = head ? static_cast<long>(dos[60] | dos[61] << 8 | dos[62] << 16 | dos[63] << 24) : -1;
    const bool sig = at > 0 && std::fseek(f, at, SEEK_SET) == 0 && std::fread(pe, 1, sizeof(pe), f) == sizeof(pe) &&
                     pe[0] == 'P' && pe[1] == 'E' && pe[2] == 0 && pe[3] == 0;
    std::fclose(f);
    if (!sig) return FileState::NotDll;
    return (pe[4] | pe[5] << 8) == 0x8664 ? FileState::Ok : FileState::NotX64;  // IMAGE_FILE_MACHINE_AMD64
}
inline const char* file_state_text(FileState s) {
    switch (s) {
        case FileState::Missing:
            return "not there";
        case FileState::Unreadable:
            return "can't be read";
        case FileState::NotDll:
            return "not a DLL (damaged)";
        case FileState::NotX64:
            return "not a 64-bit DLL";
        default:
            return "there";
    }
}

}  // namespace simqvfr::dxc
