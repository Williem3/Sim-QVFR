// The SCS games' anti-aliasing for Sim-QVFR's own DLSS (games::dlss_in_game_chain: ATS, ETS2). Their DLSS runs inside
// the game's TAA chain (scssoftware/corner.h CornerDlss), so with [dlss] on the launcher sets the game's anti-aliasing
// to TAA before each launch, in the one file the game keeps it in: Documents\<game>\config.cfg, the line
// `uset r_aa "<n>"` (0 off, 1-4 SMAA low, medium, high, ultra, 5 TAA, 6 SMAA + TAA: the order of the game's option list
// in its executable, ATS and ETS2 1.62; read 2026-11-30). The profiles' config_local.cfg carry no r_aa (both games
// checked), so one file covers every profile.
//
// Only that line's value changes: the rest of the file's bytes are kept as they are (CRLF, no BOM, the game's own
// spacing), and a copy of the whole file is made first (config.cfg.sim-qvfr-backup beside it, the copy from before
// Sim-QVFR's latest change). Nothing is written when the value is 5 already, when the file or the line is missing (the
// game hasn't saved its settings yet: DLSS then waits for TAA in the game and the headset menu says so), or while the
// game runs (the launch refuses then anyway). The game reads the file at its start and writes it back with any change the
// player makes in its menu: a later launch with DLSS on sets TAA again. No game memory is touched.
#pragma once

#include <string>

namespace simqvfr::launcher {

inline constexpr char kScsTaa[] = "5";  // r_aa: TAA alone

// `text` (config.cfg's bytes) with its `uset r_aa "<n>"` line's value set to kScsTaa, every other byte kept. `before`:
// the value it had. False: no such line (text unchanged).
bool set_scs_taa_text(std::string& text, std::string& before);

// The game's own folder in the player's Documents (FOLDERID_Documents: a redirected Documents too) for the SCS game
// `gameId` ("ats", "ets2"); empty for another game or no Documents folder.
std::wstring scs_documents_folder(const char* gameId);

struct ScsAaChange {
    enum class Outcome { alreadyTaa, set, wouldSet, noFile, noLine, failed } outcome = Outcome::noFile;
    std::string before;  // the r_aa value found
    std::wstring file, backup, error;
};

// config.cfg in `folder` set to TAA (above). `write` false: read only, what a launch would do (a dry run).
ScsAaChange scs_set_taa(const std::wstring& folder, bool write);

// r_aa's value by name ("TAA", "SMAA high"; "unknown" for another value).
const char* scs_aa_name(const std::string& value);

// One line for the launch log: what was found and done.
std::wstring scs_taa_line(const ScsAaChange& c);

}  // namespace simqvfr::launcher
