// The SCS games' anti-aliasing set to TAA for Sim-QVFR's own DLSS (scs_game_config.h).
#include "scs_game_config.h"

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <cstring>
#include <fstream>
#include <iterator>

#include "../text.h"

namespace simqvfr::launcher {

namespace {

bool blank(char c) { return c == ' ' || c == '\t'; }

// The game's AA value's name, for the log.
const char* aa_name(const std::string& v) {
    if (v == "0")
        return "off";
    if (v == "1")
        return "SMAA low";
    if (v == "2")
        return "SMAA medium";
    if (v == "3")
        return "SMAA high";
    if (v == "4")
        return "SMAA ultra";
    if (v == "5")
        return "TAA";
    if (v == "6")
        return "SMAA + TAA";
    return "unknown";
}

bool read_all(const std::wstring& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

}  // namespace

const char* scs_aa_name(const std::string& value) { return aa_name(value); }

bool set_scs_taa_text(std::string& text, std::string& before) {
    size_t at = 0;
    while (at < text.size()) {
        const size_t end = text.find('\n', at);
        const size_t lineEnd = end == std::string::npos ? text.size() : end;
        size_t p = at;
        while (p < lineEnd && blank(text[p]))
            ++p;
        // `uset r_aa "<value>"` (the game's own form), spaces or tabs between.
        if (text.compare(p, 4, "uset") == 0 && p + 4 < lineEnd && blank(text[p + 4])) {
            p += 4;
            while (p < lineEnd && blank(text[p]))
                ++p;
            if (text.compare(p, 4, "r_aa") == 0 && p + 4 < lineEnd && blank(text[p + 4])) {
                p += 4;
                while (p < lineEnd && blank(text[p]))
                    ++p;
                if (p < lineEnd && text[p] == '"') {
                    const size_t open = p + 1, close = text.find('"', open);
                    if (close != std::string::npos && close < lineEnd) {
                        before = text.substr(open, close - open);
                        text.replace(open, close - open, kScsTaa);
                        return true;
                    }
                }
            }
        }
        if (end == std::string::npos)
            break;
        at = end + 1;
    }
    return false;
}

std::wstring scs_documents_folder(const char* gameId) {
    const wchar_t* name = nullptr;
    if (gameId && std::strcmp(gameId, "ats") == 0)
        name = L"American Truck Simulator";
    else if (gameId && std::strcmp(gameId, "ets2") == 0)
        name = L"Euro Truck Simulator 2";
    if (!name)
        return {};
    PWSTR docs = nullptr;
    std::wstring folder;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs)
        folder = std::wstring(docs) + L"\\" + name;
    CoTaskMemFree(docs);
    return folder;
}

ScsAaChange scs_set_taa(const std::wstring& folder, bool write) {
    ScsAaChange c;
    c.file = folder + L"\\config.cfg";
    c.backup = c.file + L".sim-qvfr-backup";
    std::string text;
    if (folder.empty() || !read_all(c.file, text)) {
        c.outcome = ScsAaChange::Outcome::noFile;
        return c;
    }
    std::string changed = text;
    if (!set_scs_taa_text(changed, c.before)) {
        c.outcome = ScsAaChange::Outcome::noLine;
        return c;
    }
    if (c.before == kScsTaa) {
        c.outcome = ScsAaChange::Outcome::alreadyTaa;
        return c;
    }
    if (!write) {
        c.outcome = ScsAaChange::Outcome::wouldSet;
        return c;
    }
    // The whole file copied first; the new text into a file beside it, then put in the file's place in one step.
    if (!CopyFileW(c.file.c_str(), c.backup.c_str(), FALSE)) {
        c.outcome = ScsAaChange::Outcome::failed;
        c.error = L"could not copy it to " + c.backup + L" (error " + std::to_wstring(GetLastError()) + L")";
        return c;
    }
    const std::wstring temp = c.file + L".sim-qvfr-new";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(changed.data(), static_cast<std::streamsize>(changed.size()));
        if (!out) {
            c.outcome = ScsAaChange::Outcome::failed;
            c.error = L"could not write " + temp;
            DeleteFileW(temp.c_str());
            return c;
        }
    }
    if (!MoveFileExW(temp.c_str(), c.file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        c.outcome = ScsAaChange::Outcome::failed;
        c.error = L"could not replace it (error " + std::to_wstring(GetLastError()) + L")";
        DeleteFileW(temp.c_str());
        return c;
    }
    c.outcome = ScsAaChange::Outcome::set;
    return c;
}

std::wstring scs_taa_line(const ScsAaChange& c) {
    const std::wstring was = widen(c.before) + L" (" + widen(aa_name(c.before)) + L")";
    switch (c.outcome) {
        case ScsAaChange::Outcome::alreadyTaa: return L"anti-aliasing: TAA already (r_aa 5 in " + c.file + L")";
        case ScsAaChange::Outcome::set:
            return L"anti-aliasing: set to TAA for DLSS/FSR (r_aa " + was + L" -> 5 in " + c.file + L"; the file before it: " +
                   c.backup + L")";
        case ScsAaChange::Outcome::wouldSet:
            return L"anti-aliasing: a real launch would set it to TAA for DLSS/FSR (r_aa " + was + L" -> 5 in " + c.file + L")";
        case ScsAaChange::Outcome::noFile:
            return L"anti-aliasing: NOT set (no " + c.file +
                   L": the game hasn't saved its settings yet); DLSS/FSR waits for TAA (set it in the game's graphics options)";
        case ScsAaChange::Outcome::noLine:
            return L"anti-aliasing: NOT set (no r_aa line in " + c.file +
                   L"); DLSS/FSR waits for TAA (set it in the game's graphics options)";
        default:
            return L"anti-aliasing: NOT set (" + c.file + L": " + c.error +
                   L"); DLSS/FSR waits for TAA (set it in the game's graphics options)";
    }
}

}  // namespace simqvfr::launcher
