// Updates for Sim-QVFR's own game mods (docs/architecture/mod-manager-plan.md phase 7), from the Settings panel's Mods
// section: each mod is released on its own, on this repository's releases, tagged "mod-<id>-v<version>" with one
// asset "sqvfr-mod-<id>-<version>.zip" (package.ps1 makes it: the mod folder's files and their SHA256.txt).
//
// Install: the zip downloaded into mods\.update\ (the repository's release downloads only) and checked against the
// SHA-256 GitHub gives; unpacked by Windows' tar.exe (or the launcher's built-in reader where tar.exe can't start, as
// under Wine or Proton: install.h unpack_zip); every file checked against its SHA256.txt, and its mod.json must
// be the same mod; then mods\<id> moves to mods\.backup\<id>-<old version> and the new folder takes its place (on a
// failure the old one goes back). Go back swaps the backup in again the same way. Never while a game runs.
// Only first-party mods (mod_api/mod_trust.h first_party_mod) are offered updates: a third-party mod's author ships it.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "install.h"

namespace simqvfr::launcher {

struct ModRelease {
    std::wstring tag, version;  // "mod-scs-v1.3.0", "1.3.0"
    std::string zipUrl, zipSha256;
    unsigned long long zipSize = 0;
    // From the mods index (pick_mod_release): before installing, GitHub's own release of `tag` must give that asset
    // the same SHA-256 and size (check_against_github), so the index alone never vouches for a download.
    bool fromIndex = false;
};

// The newest release of mod `id` in GitHub's releases JSON: not a draft, tagged mod-<id>-v<version>, with its
// sqvfr-mod-<id>-<version>.zip and a SHA-256 for it; pre-releases only with `prereleases` (a nightly launcher). False:
// none.
bool newest_mod_release(const std::string& json, const std::wstring& id, bool prereleases, ModRelease& release);

// mod.json's "version" vs a release's: newer (>0), same (0), older (<0); a version without numbers ("dev") is older
// than any.
int compare_mod_versions(const std::wstring& installed, const std::wstring& release);

// The newest backup of mod `id` (mods\.backup\<id>-<version>), for Go back. False: none.
bool find_mod_backup(const std::wstring& modsFolder, const std::wstring& id, std::wstring& folder, std::wstring& version);

// Checks a staged mod folder: every file in it listed in its SHA256.txt with that hash (and nothing listed missing),
// its mod.json the mod `id`. Empty when it is good, else why not.
std::wstring check_staged_mod(const std::wstring& staged, const std::wstring& id);

// ---- The mods index: Sim-QVFR's own mods' releases in one small file ----
// sqvfr-mods-index.json, the one asset of the rolling release tagged "mods-index" (tools\mods-index.ps1 writes it at
// each mod release): {"schema":1,"updated":"<ISO UTC>","mods":[{"id","name","game","description","latest":{...},
// "history":[up to 5 older, the same shape]}]}, each release {"version","tag","asset","url","size","sha256",
// "minSimQvfr"}. The update check reads it first, so it can offer the newest release this Sim-QVFR can run, and falls
// back to the releases list (newest_mod_release) when it is missing or doesn't read. A download is checked as before:
// the SHA-256 (the index's), its SHA256.txt, Sim-QVFR's signature on a nightly.
inline constexpr char kModsIndexUrl[] = "https://github.com/Williem3/Sim-QVFR/releases/download/mods-index/sqvfr-mods-index.json";
inline constexpr size_t kModsIndexMaxBytes = 256 * 1024;
inline constexpr size_t kModsIndexHistory = 5;

struct ModIndexRelease {
    std::wstring version, tag, asset, minSimQvfr;
    std::string url, sha256;
    unsigned long long size = 0;
};
struct ModIndexEntry {
    std::wstring id, name, game, description;
    ModIndexRelease latest;
    std::vector<ModIndexRelease> history;  // older releases, newest first
};
struct ModsIndex {
    std::wstring updated;
    std::vector<ModIndexEntry> mods;
};
// Reads the index: schema 1, at most kModsIndexMaxBytes, every release a first-party mod's (tag mod-<id>-v<version>,
// asset sqvfr-mod-<id>-<version>.zip, its URL the repository's download of that asset, a SHA-256, a size). False with
// `error` when any of it isn't so: then the update check falls back to the releases list.
bool parse_mods_index(const std::string& json, ModsIndex& index, std::wstring& error);
// What the index offers mod `id` on Sim-QVFR `core`: the newest release (latest or history) whose minSimQvfr `core`
// meets (`found`), and the newest release it doesn't (`blocked`, when newer than the one found).
struct ModIndexPick {
    bool found = false;
    ModRelease release;
    bool blocked = false;
    std::wstring blockedVersion, blockedNeeds;
};
ModIndexPick pick_mod_release(const ModsIndex& index, const std::wstring& id, const std::wstring& core);
// "<name> <version> needs Sim-QVFR <needs>. Update Sim-QVFR first."
std::wstring needs_newer_core_notice(const std::wstring& name, const std::wstring& version, const std::wstring& needs);
// The GitHub API path of the release tagged `tag` in Sim-QVFR's repository.
std::wstring mod_release_api_path(const std::wstring& tag);
// Why GitHub's own release (its JSON, one release) doesn't vouch for `release` from the mods index, or empty when it
// does: not a draft, the same tag, its asset sqvfr-mod-<id>-<version>.zip with the same download URL, size and a
// "sha256:" digest equal to the index's.
std::wstring check_against_github(const std::string& releaseJson, const ModRelease& release);

// GETs kModsIndexUrl (HTTPS, the repository's release download, following GitHub's redirect), at most
// kModsIndexMaxBytes. False with `error`: offline, not there yet (404), too large.
// `notPublished`: GitHub has no mods index (404): nothing is published yet, which the window says plainly.
bool fetch_mods_index(std::string& body, std::wstring& error, bool* notPublished = nullptr);

// ---- Test packages only: compiled in with CMake SIM_QVFR_TEST_BUILD (package.ps1 -TestBuild), never in a package
// that is published (publish-nightly.ps1 and publish-mod.ps1 never pass it; the launcher says TEST BUILD) ----
#if defined(SIM_QVFR_TEST_BUILD)
// test-releases.txt in `launcherFolder` (its first line a folder): a stand-in for GitHub's mods index and mod releases,
// for trying the game picker before anything is published. A file of its own, never sim-qvfr.ini: an install that
// keeps or copies settings (the installer's portable copy) can't lose it. <folder>\sqvfr-mods-index.json is the index, <folder>\<tag>\<asset> each
// release's zip. Its installs skip GitHub's digest (there is no GitHub) and the signature rule (a test package's mods
// aren't signed); the index's SHA-256, the zip's SHA256.txt and every other check stay. Empty: off.
std::wstring test_releases_folder(const std::wstring& launcherFolder);
// Turns the stand-in on for this process (fetch_mods_index, install_mod_release read it); empty: off.
void set_test_releases(const std::wstring& folder);
#endif
// Whether this launcher takes its mods from a test stand-in (always false outside a test build).
bool test_releases_on();

// Why a mod that needs Sim-QVFR `minSimQvfr` (mod.json) can't run on Sim-QVFR `core` (this launcher's version), or
// empty when it can: no floor, a core of no known version (a development build), or one at least that new.
std::wstring needs_newer_core(const std::wstring& minSimQvfr, const std::wstring& core);

// Adding a mod from a zip the user chose or dropped on the window (Settings > Mods: Add a mod…). Step 1, on a worker:
// unpacked by Windows' tar.exe (or the built-in reader, install.h unpack_zip) into mods\.update\add, the mod's folder
// found (the zip's root, or its one folder), its mod.json read (an id a folder can have, a DLL that is there) and,
// when it has a SHA256.txt, every file checked. Nothing is approved by it: a third-party mod still runs only once the
// user approves it.
struct StagedMod {
    std::wstring folder;  // where it is unpacked
    std::wstring id, name, author, version, source, license;
    bool replaces = false;     // mods\<id> is there already (it is kept as mods\.backup\<id>-<its version>)
    std::wstring minSimQvfr;   // the oldest Sim-QVFR it needs (mod.json), empty: any
    bool hashList = false;     // its zip has a SHA256.txt (every file checked against it)
    bool patchesGameCode = false;  // mod.json "patchesGameCode": the Add sheet says it
    std::wstring error;        // why it can't be added; empty: it can
};
// `core`: this launcher's version (needs_newer_core): a mod that needs a newer Sim-QVFR isn't added.
StagedMod stage_mod_zip(const std::wstring& modsFolder, const std::wstring& zip, const std::wstring& core = {});
// Step 2: the staged mod into mods\<id> (one in place goes to mods\.backup, as an update's does).
InstallResult add_staged_mod(const std::wstring& modsFolder, const StagedMod& staged, const std::wstring& oldVersion);

// ---- A community mod's own releases (mod.json "updates": its repository and asset pattern) ----

// The GitHub API path of `repo`'s ("owner/name") releases.
std::wstring community_releases_path(const std::wstring& repo);
// The newest release in `repo`'s releases JSON with an asset named by `pattern` ("demo-beta-*.zip", the "*" a
// version), downloaded from that repository's own releases; pre-releases only with `prereleases`, never a draft.
// `release.zipSha256` is GitHub's digest of it, empty when GitHub gives none (then the zip's SHA256.txt must vouch).
bool newest_community_release(const std::string& json, const std::wstring& repo, const std::wstring& pattern,
                              bool prereleases, ModRelease& release);
// `url` is a download from `repo`'s own releases (https://github.com/<repo>/releases/download/...).
bool community_download(const std::string& url, const std::wstring& repo);
// Developer mode's stand-in for GitHub ([mods] developer_mode=1 and developer_releases=<folder>): the
// releases of <owner>/<name> are <folder>\<owner>\<name>\releases.json (GitHub's own JSON), and each asset's
// download https://github.com/<owner>/<name>/releases/download/<tag>/<file> is <folder>\<owner>\<name>\<tag>\<file>.
// So a mod's author can try a release, and its update in the launcher, before publishing it. Empty: GitHub.
std::wstring developer_releases_folder(const std::wstring& ini);
// `repo`'s releases JSON: from `localFolder` when set, else GitHub. False with `error`.
bool fetch_community_releases(const std::wstring& repo, const std::wstring& localFolder, std::string& body,
                              std::wstring& error);
// Installs `release` of community mod `id` (from `repo`): downloaded (or copied from `localFolder`), checked against
// GitHub's SHA-256 when there is one and against its SHA256.txt when it has one (one of the two at least), unpacked
// and read as Add a mod does (stage_mod_zip: the same mod id, its DLL, no first-party id, `core` new enough), then
// swapped in with a backup (Go back). Never recorded as first-party: whether it runs is the approval's (mod_trust.h
// kSignedUpdatesKeepApproval).
InstallResult install_community_release(const std::wstring& modsFolder, const std::wstring& id, const std::wstring& repo,
                                        const ModRelease& release, const std::wstring& localFolder,
                                        const std::wstring& oldVersion,
                                        const std::function<void(const InstallProgress&)>& progress,
                                        const std::wstring& core = {});

// `requireSigned` (a nightly launcher): every DLL of the mod must carry Sim-QVFR's own signature (install.h
// unofficial_binary), or nothing is installed. `core`: this launcher's version: a release that needs a newer Sim-QVFR
// (its mod.json minSimQvfr) isn't installed, and the error says which.
InstallResult install_mod_release(const std::wstring& modsFolder, const std::wstring& id, const ModRelease& release,
                                  const std::wstring& oldVersion, const std::function<void(const InstallProgress&)>& progress,
                                  bool requireSigned = false, const std::wstring& core = {});
// After an install or Go back of Sim-QVFR's own mod `id` (first_party_mod): each DLL in mods\<id> that its
// SHA256.txt lists with that very hash (a release's, already checked against GitHub's) recorded as first-party in
// `ini` (mod_trust.h record_first_party_update), so an unsigned build doesn't ask for it as a community mod's. Never
// for another id. Returns how many were recorded.
int record_mod_update(const std::wstring& ini, const std::wstring& modsFolder, const std::wstring& id);

// Takes Sim-QVFR's own mod `id` out (Settings > Mods, Remove): mods\<id> into mods\.backup\<id>-<version> (one backup
// of it kept), so Go back (restore_mod_backup) puts it back. The game's settings (games\<id>\ beside the ini) aren't
// touched. Only a first-party mod (first_party_mod); never while its DLL is in use (the move fails, nothing changes).
InstallResult remove_first_party_mod(const std::wstring& modsFolder, const std::wstring& id, const std::wstring& version);

// Files players add to a mod's folder (mod.json "keepFiles": a player's nvngx_dlssnr.dll), carried over from the folder
// an update, Add a mod's replacement or Go back replaces, where the new one has none of that name (InstallResult::kept).
// At most kKeepFilesMax entries, each a file name of the mod's folder with optional * wildcards ("*.ini"); the mod's own
// package files (mod.json, SHA256.txt, settings.json, layout.json, its DLL) are never carried. A kept file that Windows
// could load as code counts for the online rule as any file in the folder does (mod_trust.h: all signed by the author).
inline constexpr size_t kKeepFilesMax = 16;
// A "keepFiles" entry: 1 to 60 characters, no folder (\ / :), no ? " < > |, not "..".
bool valid_keep_pattern(const std::wstring& pattern);
// `name` matches `pattern` (any case; * any run of characters, also none).
bool keep_file_match(const std::wstring& pattern, const std::wstring& name);

// Go back: the backup in place again, the mod in place to mods\.backup\<id>-<currentVersion>.
InstallResult restore_mod_backup(const std::wstring& modsFolder, const std::wstring& id, const std::wstring& currentVersion);

}  // namespace simqvfr::launcher
