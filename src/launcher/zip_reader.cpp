// The launcher's own zip reader (zip_reader.h): miniz reads the archive through a Windows file handle; every entry is
// checked first, then written under the target folder.
#include "zip_reader.h"

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <vector>

#include <windows.h>

#include <miniz.h>

#include "../lang.h"

namespace simqvfr::launcher {
namespace {

namespace fs = std::filesystem;
using lang::tr;
using lang::trf;

constexpr mz_uint16 kZipUtf8Flag = 0x0800;  // general purpose bit 11: the name is UTF-8
constexpr UINT kZipLegacyCodePage = 437;    // a name without that bit: IBM PC (DOS) code page, as zip defines it

// miniz's reads, at an offset of the archive (a wide path, which miniz's own file reader can't open).
size_t read_at(void* opaque, mz_uint64 offset, void* buffer, size_t bytes) {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD got = 0;
    const DWORD want = bytes > MAXDWORD ? MAXDWORD : static_cast<DWORD>(bytes);
    return ReadFile(static_cast<HANDLE>(opaque), buffer, want, &got, &at) ? got : 0;
}

std::wstring decode_name(const char* name, bool utf8) {
    const int length = static_cast<int>(strlen(name));
    if (length == 0)
        return {};
    const UINT pages[] = {utf8 ? static_cast<UINT>(CP_UTF8) : kZipLegacyCodePage, CP_UTF8, kZipLegacyCodePage};
    for (UINT page : pages) {
        const DWORD flags = page == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
        const int wide = MultiByteToWideChar(page, flags, name, length, nullptr, 0);
        if (wide <= 0)
            continue;
        std::wstring out(static_cast<size_t>(wide), L'\0');
        MultiByteToWideChar(page, flags, name, length, out.data(), wide);
        return out;
    }
    return {};
}

bool device_name(const std::wstring& part) {
    std::wstring stem = part.substr(0, part.find(L'.'));
    stem.erase(stem.find_last_not_of(L' ') + 1);  // Windows ignores spaces before the extension: "NUL .txt" is NUL
    for (wchar_t& c : stem)
        c = static_cast<wchar_t>(std::towupper(c));
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" || stem == L"CONIN$" || stem == L"CONOUT$")
        return true;
    return stem.size() == 4 && (stem.compare(0, 3, L"COM") == 0 || stem.compare(0, 3, L"LPT") == 0) &&
           wcschr(L"0123456789\u00B9\u00B2\u00B3", stem[3]) != nullptr;  // COM\u00B9..\u00B3 are devices too
}

bool part_ok(const std::wstring& part) {
    if (part == L".." || part.back() == L'.' || part.back() == L' ' || device_name(part))
        return false;
    for (wchar_t c : part)
        if (c < 0x20 || wcschr(L"<>\"|?*", c))
            return false;
    return true;
}

struct Entry {
    mz_uint index = 0;
    std::wstring relative;
    bool folder = false;
    mz_uint64 bytes = 0;
};

struct Archive {
    HANDLE file = INVALID_HANDLE_VALUE;
    mz_zip_archive zip{};
    bool open = false;
    ~Archive() {
        if (open)
            mz_zip_reader_end(&zip);
        if (file != INVALID_HANDLE_VALUE)
            CloseHandle(file);
    }
};

struct Output {
    HANDLE file;
    mz_uint64 left;  // the entry's own size: miniz never gives more, but a lie is stopped here too
    DWORD writeError = 0;  // WriteFile's, when it failed
};

size_t write_out(void* opaque, mz_uint64, const void* buffer, size_t bytes) {
    auto& out = *static_cast<Output*>(opaque);
    if (bytes > out.left || bytes > MAXDWORD)
        return 0;
    DWORD written = 0;
    if (!WriteFile(out.file, buffer, static_cast<DWORD>(bytes), &written, nullptr) || written != bytes) {
        const DWORD code = GetLastError();
        out.writeError = code ? code : ERROR_HANDLE_DISK_FULL;  // a short write without an error: the disk is full
        return 0;
    }
    out.left -= bytes;
    return bytes;
}

std::wstring unreadable() {
    return tr(
        L"the zip couldn't be unpacked: the launcher can't read it (damaged, encrypted or an unusual kind of zip); "
        L"download it again");
}

// Every entry checked: names, kinds, counts and sizes. False with `error` at the first one refused.
bool list_entries(mz_zip_archive& zip, std::vector<Entry>& entries, std::wstring& error) {
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    if (count > kUnpackMaxEntries) {
        error =
            trf(L"the zip couldn't be unpacked: it has {count} entries, more than the {max} a release or mod can have",
                {{L"count", std::to_wstring(count)}, {L"max", std::to_wstring(kUnpackMaxEntries)}});
        return false;
    }
    mz_uint64 total = 0;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip, i, &stat) || stat.m_is_encrypted || !stat.m_is_supported) {
            error = unreadable();
            return false;
        }
        Entry e{i, {}, stat.m_is_directory != MZ_FALSE, stat.m_uncomp_size};
        const std::wstring name = decode_name(stat.m_filename, (stat.m_bit_flag & kZipUtf8Flag) != 0);
        if (!zip_entry_path(name, e.relative)) {
            error = trf(L"the zip couldn't be unpacked: its entry \"{entry}\" has a name Windows can't safely use or "
                        L"would land outside its folder; it isn't safe to install",
                        {{L"entry", name}});
            return false;
        }
        total += e.bytes;
        if (e.bytes > kUnpackMaxBytes || total > kUnpackMaxBytes) {
            error = trf(L"the zip couldn't be unpacked: it unpacks to more than {max} MB",
                        {{L"max", std::to_wstring(kUnpackMaxBytes >> 20)}});
            return false;
        }
        if (!e.relative.empty())
            entries.push_back(std::move(e));
    }
    return true;
}

bool write_entry(mz_zip_archive& zip, const Entry& e, const fs::path& into, std::wstring& error) {
    const fs::path target = into / e.relative;
    std::error_code ec;
    fs::create_directories(e.folder ? target : target.parent_path(), ec);
    if (e.folder)
        return true;  // a failed folder shows when a file in it can't be written
    const HANDLE file =
        CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const auto unwritable = [&](DWORD code) {
        error = trf(L"the zip couldn't be unpacked: {file} couldn't be written (error {code})",
                    {{L"file", target.wstring()}, {L"code", std::to_wstring(code)}});
    };
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        unwritable(code);
        return false;
    }
    Output out{file, e.bytes};
    const bool ok = mz_zip_reader_extract_to_callback(&zip, e.index, write_out, &out, 0) && out.left == 0;
    CloseHandle(file);
    if (!ok && out.writeError)
        unwritable(out.writeError);
    else if (!ok)
        error = unreadable();
    return ok;
}

}  // namespace

bool zip_entry_path(const std::wstring& name, std::wstring& relative) {
    relative.clear();
    if (name.empty() || name[0] == L'/' || name[0] == L'\\' || name.find(L':') != std::wstring::npos)
        return false;
    fs::path out;
    size_t start = 0;
    while (start <= name.size()) {
        const size_t end = std::min(name.find_first_of(L"/\\", start), name.size());
        const std::wstring part = name.substr(start, end - start);
        start = end + 1;
        if (part.empty() || part == L".")
            continue;
        if (!part_ok(part))
            return false;
        out /= part;
    }
    relative = out.wstring();
    return true;
}

bool unpack_zip_builtin(const std::wstring& zipText, const std::wstring& intoText, std::wstring& error) {
    Archive a;
    a.file = CreateFileW(zipText.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
    LARGE_INTEGER size{};
    if (a.file == INVALID_HANDLE_VALUE || !GetFileSizeEx(a.file, &size)) {
        error = trf(L"the zip couldn't be unpacked: it couldn't be opened (error {code})",
                    {{L"code", std::to_wstring(GetLastError())}});
        return false;
    }
    a.zip.m_pRead = read_at;
    a.zip.m_pIO_opaque = a.file;
    a.open = mz_zip_reader_init(&a.zip, static_cast<mz_uint64>(size.QuadPart), 0) != MZ_FALSE;
    if (!a.open) {
        error = unreadable();
        return false;
    }
    std::vector<Entry> entries;
    if (!list_entries(a.zip, entries, error))
        return false;
    const fs::path into = intoText;
    std::error_code ec;
    fs::create_directories(into, ec);
    for (const Entry& e : entries)
        if (!write_entry(a.zip, e, into, error))
            return false;
    return true;
}

}  // namespace simqvfr::launcher
