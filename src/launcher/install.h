// Install: a newer release put in place by the launcher itself (the About pane's Install, after the update
// check found one, update_check.h). Only in a packaged install (VERSION.txt next to the launcher), never while
// ACE runs (the layer's DLL is in use).
//
// 1. The release's zip is downloaded into update\ next to the launcher, from the repository's release
//    downloads only, and checked against the SHA-256 GitHub gives for it.
// 2. Windows' own tar.exe unpacks it into update\staged (where tar.exe can't start, as under Wine or Proton, the
//    launcher's built-in reader, zip_reader.h), and every file is checked against its SHA256.txt.
// 3. Program files are replaced; the user's are kept: sim-qvfr.ini always, anything the release doesn't
//    have (profiles, logs, Cheeky's folder), and any file of the old release the user changed (their helmet
//    images): one that differs from the old release's SHA256.txt (plan_install).
//    Game mods (mods\) are each installed and updated on their own (mod_update.h): over an install that has them
//    (its SHA256.txt lists files under mods\), nothing under mods\ is added, replaced or removed, and the new
//    SHA256.txt keeps the old one's mods\ lines (merge_hash_lists). Going back to stable still moves them away (plan_drop).
// 4. Each file replaced moves into update\backup-<old version>\ first (the running launcher too: a running exe
//    can be renamed). If a step fails, the files moved go back.
// 5. The launcher restarts as the new one; the next start clears update\ but the backup.
// 6. If the new release doesn't suit the player, Go back puts the backup in place again (restore_backup, below).
#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace simqvfr::launcher {

inline constexpr char kReleaseDownloadPrefix[] = "https://github.com/Williem3/Sim-QVFR/releases/download/";

// A SHA256.txt ("HEX  relative/path" lines, as package.ps1 writes it): path (backslashes) -> lowercase hex.
std::map<std::wstring, std::string> parse_sha256_list(const std::string& text);

// Whether `path` (relative, backslashes) lies under mods\.
bool mod_path(const std::wstring& path);
// Every file of Sim-QVFR's own mods installed in `folder` (mods\<id>\..., a first-party id, relative, backslashes): what
// going back to stable moves into the backup with the nightly, so About's Go back brings them back.
std::vector<std::wstring> first_party_mod_files(const std::wstring& folder);
// Whether a release's SHA256.txt lists any file under mods\: an install of the mod line, whose mods an install or Go
// back leaves alone.
bool lists_mods(const std::map<std::wstring, std::string>& release);
// A SHA256.txt for the release in place when its mods\ were left alone: `release`'s lines but those under mods\, then
// `keptMods`'s lines under mods\ (each line as written, so mod_trust.h shipped_by_package still finds the mods).
std::string merge_hash_lists(const std::string& release, const std::string& keptMods);

enum class InstallAction { Add, Replace, KeepSettings, KeepChanged, Same };
struct InstallStep {
    std::wstring path;  // relative, backslashes
    InstallAction action = InstallAction::Add;
};
// What each file of the new release does: Add (not there), Replace (there, as the old release had it), Same
// (there and already the new one), KeepSettings (sim-qvfr.ini), KeepChanged (there but not as the old release
// had it: the user's own). `current` gives an installed file's hash (lowercase hex; empty: not there).
// `keepMods`: the release's files under mods\ get no step at all (the install in place has its own, see above).
std::vector<InstallStep> plan_install(const std::map<std::wstring, std::string>& release,
                                      const std::map<std::wstring, std::string>& oldRelease,
                                      const std::function<std::string(const std::wstring&)>& current,
                                      bool keepMods = false);

// Another channel's release (going back to stable from a nightly): the files the release in place has (its SHA256.txt)
// that the new one doesn't and that are still as it had them (the nightly's own mods\, the SDK's leftovers): they move
// into the backup with the rest, so Go back brings them again. A file the user changed or added stays.
std::vector<std::wstring> plan_drop(const std::map<std::wstring, std::string>& release,
                                    const std::map<std::wstring, std::string>& oldRelease,
                                    const std::function<std::string(const std::wstring&)>& current);

// Downloads `url` (HTTPS) into `file`: exactly `size` bytes, or it fails. `progress` is called as it goes.
struct InstallProgress;
bool download_asset(const std::string& url, const std::wstring& file, unsigned long long size,
                    const std::function<void(const InstallProgress&)>& progress, std::wstring& error);
// Windows' own tar.exe unpacks `zip` into `into` (nothing is run from the download). Only when tar.exe can't start
// (Wine and Proton have none) the launcher's built-in reader does it (unpack_zip_builtin, zip_reader.h), logged in
// logs\install.log; a tar that ran and failed keeps its error.
bool unpack_zip(const std::wstring& zip, const std::wstring& into, std::wstring& error);
// unpack_zip with the tar.exe at `tar` (the tests: one that isn't there).
bool unpack_zip_using(const std::wstring& tar, const std::wstring& zip, const std::wstring& into, std::wstring& error);

// The download URL a release asset may have: the repository's release downloads, over HTTPS.
bool trusted_download(const std::string& url);

// Whether this launcher runs from a packaged install (VERSION.txt next to it).
bool packaged_install(const std::wstring& folder);

// The installer's entry in Settings > Apps (packaging/installer/sim-qvfr.iss: HKCU, per user, its AppId).
inline constexpr wchar_t kAppsEntryKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{A15D5C86-8B48-4FC6-87CF-4C414F94F710}_is1";
// After the launcher updated itself (or went back) in an installed copy: the Apps entry shows `version` ("2.0.0-nightly
// (abc1234)" -> "2.0.0-nightly", as the installer writes it). Only when the entry (HKCU `key`) exists and its
// InstallLocation is `folder`: a portable copy, or another install's entry, is left alone; a "dev" build changes nothing.
// True when it wrote a new DisplayVersion.
bool sync_apps_version(const std::wstring& folder, const std::wstring& version, const wchar_t* key = kAppsEntryKey);

// Where an install stands, for the window (step and a share of it, 0..1), and its outcome.
struct InstallProgress {
    std::wstring step;
    double share = 0;
};
struct InstallResult {
    bool ok = false;
    std::wstring error;
    std::wstring backup;  // where the old files went
    int replaced = 0, added = 0, kept = 0;
};
// Downloads, checks and installs `url` (its SHA-256 `sha256`, lowercase hex, and `size` bytes) into `folder`
// (the launcher's), the old files into update\backup-<oldVersion>. `progress` is called from this thread.
// A file of `staged` (relative) that isn't Authenticode-signed with Sim-QVFR's own certificate (mod_trust.h
// official_thumbprint), among the launcher, the layer and every mod DLL its SHA256.txt lists; empty when all are.
// A nightly launcher installs only such packages and mods (requireSigned): never the unsigned rolling build.
std::wstring unofficial_binary(const std::wstring& staged, const std::vector<std::wstring>& relative);

// `dropOld`: another channel's release, the old release's own files it lacks moved into the backup too (plan_drop).
// `requireSigned`: the launcher, the layer and the mods' DLLs must carry Sim-QVFR's own signature (unofficial_binary).
InstallResult install_release(const std::wstring& folder, const std::string& url, const std::string& sha256, unsigned long long size,
                              const std::wstring& oldVersion, const std::function<void(const InstallProgress&)>& progress,
                              bool dropOld = false, bool requireSigned = false);

// Steps 2 to 4 for a release already unpacked into `staged`: its files checked, then installed into `folder`.
InstallResult install_staged(const std::wstring& folder, const std::wstring& staged, const std::wstring& oldVersion,
                             const std::function<void(const InstallProgress&)>& progress, bool dropOld = false,
                             bool requireSigned = false);

// At a start: update\ cleared but the newest backup.
void clean_update_folder(const std::wstring& folder);

// Going back (the About pane's Go back): the backup an install left put back in place, for a player the new release
// doesn't suit. The release in place goes into update\backup-<its version>\ the same way an install's old files do,
// so going back is itself undone with the same button. The user's files stay as they are, as an install keeps them.
//
// The backup that can be restored: the newest update\backup-*\ with its release's SHA256.txt; `version` from its
// VERSION.txt ("Sim-QVFR 1.1.0-beta" -> "1.1.0-beta"), else from the folder's name. False if there is none.
struct Backup {
    std::wstring folder, version;
};
bool find_backup(const std::wstring& folder, Backup& backup);

enum class RestoreAction { Restore, Remove, Keep };
struct RestoreStep {
    std::wstring path;  // relative, backslashes
    RestoreAction action = RestoreAction::Restore;
};
// What going back does with each file (sim-qvfr.ini and SHA256.txt aside): Restore (the backup has it: the file in
// place, as the release in place has it or missing, swapped for the backup's), Remove (the release in place added it
// and it is still as added), Keep (the user's: changed since, so the backup's or the removal waits). `release` is the
// release in place's list, `backupRelease` the backup's; `inBackup` whether the backup has a file, `current` an
// installed file's hash (lowercase hex; empty: not there). Files neither list has are never touched.
// `keepMods`: nothing under mods\ gets a step (the release in place lists its mods: each is updated on its own).
std::vector<RestoreStep> plan_restore(const std::map<std::wstring, std::string>& backupRelease,
                                      const std::map<std::wstring, std::string>& release,
                                      const std::function<bool(const std::wstring&)>& inBackup,
                                      const std::function<std::string(const std::wstring&)>& current,
                                      bool keepMods = false);

// Puts `backup` (find_backup) back into `folder`, the release in place (`currentVersion`) into
// update\backup-<currentVersion>; the backup's files are checked against its SHA256.txt first, and on a failure
// everything goes back as it was. `result.backup` is where the release in place went. When the release in place lists
// mods\ files, mods\ stays as it is and the SHA256.txt put back keeps the release in place's mods\ lines.
InstallResult restore_backup(const std::wstring& folder, const Backup& backup, const std::wstring& currentVersion,
                             const std::function<void(const InstallProgress&)>& progress);

}  // namespace simqvfr::launcher
