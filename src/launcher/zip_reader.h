// The launcher's own zip reader (miniz, third_party/miniz): install.cpp's unpack_zip uses it only when Windows' tar.exe
// can't start (Wine and Proton have none). As careful as tar: every entry is checked before anything is written.
#pragma once

#include <string>

namespace simqvfr::launcher {

inline constexpr size_t kUnpackMaxEntries = 20000;                 // far more than a release or a mod has
inline constexpr unsigned long long kUnpackMaxBytes = 1ull << 30;  // unpacked, in all (a release is a few hundred MB)

// The entry `name` (either separator) as a path relative to the target folder, or false when it could land outside it
// or isn't a name Windows keeps as it is: absolute, a drive or any ':' (a stream), a ".." part, a device name (CON,
// NUL, COM1...), a part ending in '.' or ' ', or a character a file name can't have. "." parts are dropped; `relative`
// is empty for a name of nothing else.
bool zip_entry_path(const std::wstring& name, std::wstring& relative);

// Unpacks `zip` into `into` (made if missing): folders made as needed, files written; nothing outside `into`. Refused
// whole, before anything is written, when an entry's name fails zip_entry_path, an entry is encrypted or packed in a
// way miniz can't read, or there are more than kUnpackMaxEntries entries or kUnpackMaxBytes unpacked. False with a
// translated `error`.
bool unpack_zip_builtin(const std::wstring& zip, const std::wstring& into, std::wstring& error);

}  // namespace simqvfr::launcher
