// Maintainer tool: an old report or Export logs zip (from an issue) through today's redaction, for a clean copy to
// keep or attach again. Reads the zip as data only; nothing in it is run.
//   sqvfr_redact_zip <in.zip> [<out.zip>]     (out: <in>-redacted.zip)
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>

#include "launcher/report.h"

using namespace simqvfr::launcher;

namespace {

bool read_all(const std::wstring& path, std::string& out) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    char buffer[1 << 16];
    for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), f)) > 0;) out.append(buffer, n);
    std::fclose(f);
    return true;
}

size_t count(const std::string& text, const char* what) {
    size_t n = 0;
    for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; at += std::strlen(what)) ++n;
    return n;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || argc > 3) {
        std::fwprintf(stderr, L"usage: sqvfr_redact_zip <in.zip> [<out.zip>]\n");
        return 2;
    }
    const std::wstring in = argv[1];
    std::wstring out =
        argc == 3 ? argv[2] : in.substr(0, in.size() - (in.ends_with(L".zip") ? 4 : 0)) + L"-redacted.zip";
    std::string bytes;
    if (!read_all(in, bytes)) {
        std::fwprintf(stderr, L"redact_zip: can't read %ls\n", in.c_str());
        return 1;
    }
    std::vector<ReportFile> files;
    if (const std::wstring error = read_zip(bytes, files); !error.empty()) {
        std::fwprintf(stderr, L"redact_zip: %ls: %ls\n", in.c_str(), error.c_str());
        return 1;
    }
    // No names of this PC: only what the zip itself gives away, its SteamIDs and the game log rules.
    if (const std::wstring error = write_zip(out, files, Identity{}); !error.empty()) {
        std::fwprintf(stderr, L"redact_zip: can't write %ls: %ls\n", out.c_str(), error.c_str());
        return 1;
    }
    std::string redacted;
    read_all(out, redacted);
    std::wprintf(L"redact_zip: %zu files -> %ls\n", files.size(), out.c_str());
    for (const char* mark : {"<steam id>", "<player>", "<steam name>", "<account>", "<user>", "<computer>"})
        std::wprintf(L"  %-14hs %zu before, %zu after\n", mark, count(bytes, mark), count(redacted, mark));
    return 0;
}
