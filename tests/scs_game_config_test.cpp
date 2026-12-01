// Offline check of the SCS games' anti-aliasing set to TAA for their DLSS (launcher/scs_game_config.h): only the r_aa
// line's value changes, every other byte kept (CRLF, spacing, the last line without a newline); no line, no change; the
// file written with a backup of the one before, and nothing written when it is TAA already or for a dry run.
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <windows.h>

#include "launcher/scs_game_config.h"
#include "test_util.h"

namespace {

namespace sl = simqvfr::launcher;
namespace fs = std::filesystem;

const std::string kConfig =
    "# prism3d variable config data\r\n"
    "\r\n"
    "uset r_taa_luma_sharpen \"1\"\r\n"
    "uset r_taa_tuning \"0\"\r\n"
    "uset r_aa \"6\"\r\n"
    "uset g_menu_aa_limit \"8\"\r\n"
    "uset r_aa_extra \"3\"";

std::string read(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write(const fs::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // the text alone
        std::string t = kConfig, before;
        check(sl::set_scs_taa_text(t, before), "the r_aa line found");
        check(before == "6", "its value before: SMAA + TAA");
        std::string want = kConfig;
        want.replace(want.find("uset r_aa \"6\""), 13, "uset r_aa \"5\"");
        check(t == want, "only its value changed: every other byte (CRLF, r_taa_*, g_menu_aa_limit, r_aa_extra) kept");

        std::string spaced = "uset\tr_aa   \"0\"\nuset r_aa_x \"1\"\n", b2;
        check(sl::set_scs_taa_text(spaced, b2) && b2 == "0" && spaced == "uset\tr_aa   \"5\"\nuset r_aa_x \"1\"\n",
              "tabs and spaces between, LF endings: the value alone");

        std::string none = "uset r_aa_extra \"3\"\r\nuset g_menu_aa_limit \"8\"\r\n", b3;
        check(!sl::set_scs_taa_text(none, b3) && none == "uset r_aa_extra \"3\"\r\nuset g_menu_aa_limit \"8\"\r\n",
              "no r_aa line (only look-alikes): false, unchanged");

        std::string commented = "# uset r_aa \"2\"\r\n", b4;
        check(!sl::set_scs_taa_text(commented, b4), "a comment isn't the line");

        std::string last = "uset a \"1\"\r\nuset r_aa \"3\"", b5;
        check(sl::set_scs_taa_text(last, b5) && b5 == "3" && last == "uset a \"1\"\r\nuset r_aa \"5\"",
              "the last line without a newline");
    }
    {  // the file: a backup, then the change; nothing for TAA already, a dry run, no file
        std::error_code ec;
        const fs::path dir = fs::temp_directory_path() / L"sim-qvfr-scs-config-test";
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
        const fs::path cfg = dir / L"config.cfg", backup = dir / L"config.cfg.sim-qvfr-backup";

        check(sl::scs_set_taa(dir.wstring(), true).outcome == sl::ScsAaChange::Outcome::noFile, "no config.cfg: not set");

        write(cfg, kConfig);
        sl::ScsAaChange dry = sl::scs_set_taa(dir.wstring(), false);
        check(dry.outcome == sl::ScsAaChange::Outcome::wouldSet && read(cfg) == kConfig && !fs::exists(backup),
              "a dry run: says it would, writes nothing");

        sl::ScsAaChange c = sl::scs_set_taa(dir.wstring(), true);
        check(c.outcome == sl::ScsAaChange::Outcome::set && c.before == "6", "set from 6");
        check(read(backup) == kConfig, "the backup: the whole file as it was");
        check(read(cfg).find("uset r_aa \"5\"\r\n") != std::string::npos && read(cfg).size() == kConfig.size(),
              "the file: r_aa 5, the same size");
        check(!fs::exists(dir / L"config.cfg.sim-qvfr-new"), "no scratch file left");
        check(sl::scs_taa_line(c).find(L"6 (SMAA + TAA) -> 5") != std::wstring::npos, "the log line names both values");

        write(backup, "older");
        sl::ScsAaChange again = sl::scs_set_taa(dir.wstring(), true);
        check(again.outcome == sl::ScsAaChange::Outcome::alreadyTaa && read(backup) == "older",
              "TAA already: nothing written, the backup left alone");

        write(cfg, "uset r_x \"1\"\r\n");
        check(sl::scs_set_taa(dir.wstring(), true).outcome == sl::ScsAaChange::Outcome::noLine &&
                  read(cfg) == "uset r_x \"1\"\r\n",
              "no r_aa line: not set, the file untouched");
        fs::remove_all(dir, ec);
    }
    check(sl::scs_documents_folder("lmu").empty(), "another game: no folder");
    const auto ends = [](const std::wstring& s, const std::wstring& tail) {
        return s.size() > tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
    };
    check(ends(sl::scs_documents_folder("ats"), L"\\American Truck Simulator"), "ATS's Documents folder");
    check(ends(sl::scs_documents_folder("ets2"), L"\\Euro Truck Simulator 2"), "ETS2's Documents folder");
    return test_result();
}
