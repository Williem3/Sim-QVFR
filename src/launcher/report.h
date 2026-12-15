// "Report an issue" (the Diagnostics pane): the logs a bug report needs, zipped into one file, and a new
// GitHub issue on the issue form for the kind of problem (.github/ISSUE_TEMPLATE), its fields prefilled: the
// user's description, the known causes the last session shows, and what the launcher can tell on its own
// (settings, the last session, headset, hardware). The zip is stored (not compressed): a small writer here
// rather than a dependency, and GitHub takes attachments up to 25 MB, which kReportMaxBytes stays under.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "../i18n.h"
#include "../text.h"
#include "settings.h"

namespace simqvfr::launcher {

// Where issues go; [launcher] issue_repo in sim-qvfr.ini overrides it (a test repository with the forms).
inline constexpr wchar_t kIssueRepo[] = L"Williem3/Sim-QVFR";
// GitHub answers 414 above about 8 KB of URL; the fields are trimmed to fit (the zip has all of it).
inline constexpr size_t kIssueUrlMax = 8000;
// The zip's limits: newest first, files older than kReportMaxAgeDays left out (the ini files and the
// newest session log excepted), anything that would take the zip past kReportMaxBytes left out.
inline constexpr int kReportLogs = 3, kReportCpuProfiles = 3, kReportDumps = 2, kReportMaxAgeDays = 7;
// (23 MiB, 24.1 MB: under GitHub's 25 MB however it counts a megabyte, with room for the zip's own headers)
inline constexpr uint64_t kReportMaxBytes = 23ull << 20, kReportMaxDumpBytes = 16ull << 20;
// The game's stdout and stderr at a launch (the OpenXR loader's errors and warnings), in its run folder
// logs\run-<time>\. The zip takes the newest run's, its last kReportLoaderOutputBytes, and that run's
// launch.txt (the launch plan).
inline constexpr wchar_t kLoaderOutputName[] = L"openxr-loader.log";
// A launch that failed before the game ran (main.cpp run_and_record): what the launcher printed, its "ERROR: " line
// last, in the game's logs folder; the next launch that starts the game removes it. The zip takes it, and the issue
// its ERROR line (last_launch_error), since a failed launch leaves no session log and maybe no run folder.
inline constexpr wchar_t kLaunchFailedName[] = L"launch-failed.txt";
inline constexpr uint64_t kReportLoaderOutputBytes = 1ull << 20;
// The game's own crash reports (GameInfo::crashReports): a folder per crash. The zip takes the newest
// kReportGameCrashes that happened during a session whose log it carries (from the session's start, its log's
// name, to kReportCrashSlackSeconds after its last line), each as game-crash-<local time>\: the minidump (under
// kReportMaxDumpBytes), CrashContext.runtime-xml and the game's log (its last kReportLoaderOutputBytes), all
// three redacted, since the zip goes into a public issue.
inline constexpr int kReportGameCrashes = 2;
// The captures a zipped session saved (logs\captures\, any folder below it: a burst's images, a frame gen capture's,
// ACC's gate shots): the newest kReportCaptures of its pictures and notes (.png, .txt, .csv, .json) written from a
// zipped session's start to kReportCrashSlackSeconds after its last line, kReportCaptureBytes in all, as
// captures/<their path below it>. Last in the zip, so the size cap drops them before anything else.
inline constexpr int kReportCaptures = 16;
inline constexpr uint64_t kReportCaptureBytes = 8ull << 20;
inline constexpr uint64_t kReportCrashSlackSeconds = 300;
inline constexpr wchar_t kCrashContextName[] = L"CrashContext.runtime-xml";

// One entry of the zip: a file on disk (`path`), or `data` when `path` is empty.
struct ReportFile {
    std::wstring name;  // its name in the zip
    std::wstring path;
    std::string data;
    uint64_t size = 0;
};

struct ReportSources {
    std::wstring logs;         // the logs folder: ace-*.log, cpu-profile-*.txt, hang-*.dmp
    std::wstring runtimeIni;   // runtime.ini
    std::wstring settingsIni;  // the sim-qvfr.ini in use
    std::wstring gameCrashes;  // the game's crash reports folder (game_crashes_folder); empty: none
};

// The files to zip from `sources`, as of `now` (FILETIME units): the newest kReportLogs session logs (each with its
// launch's copy of the game's graphics settings, game-settings-<time>.txt, where the launch made one), the
// two ini files, the game's crash reports during those sessions (kReportGameCrashes), the newest
// kReportCpuProfiles CPU captures and kReportDumps hang dumps (each under kReportMaxDumpBytes) of the last
// kReportMaxAgeDays, then those sessions' picture captures (kReportCaptures); kReportMaxBytes in all.
std::vector<ReportFile> report_files(const ReportSources& sources, uint64_t now);
// %LOCALAPPDATA%\<crashReports>; empty when the game names none.
std::wstring game_crashes_folder(const wchar_t* crashReports);
// CrashContext.runtime-xml without the ids that follow the user: LoginId, MachineId, EpicAccountId, UserName.
std::string redact_crash_context(std::string xml);
// Those ids' values in a CrashContext (the non-empty ones), for redact_dump.
std::vector<std::string> crash_context_ids(const std::string& xml);
// A minidump with each of `ids` overwritten by '0's of the same length, as ASCII or UTF-16 and in any case
// (Unreal copies its crash context into the dump): the dump keeps its size and layout, so it still opens.
std::string redact_dump(std::string dump, const std::vector<std::string>& ids);
// A game's log (or its stdout, openxr-loader.log) without who played: the computer and Windows user names (Unreal's
// LogInit), the game account (ACC's "loaded local account:" line), the Steam name (Steam's "user stats, user:"
// warning), a player's name before their SteamID64 in parentheses (AC EVO's "Creating Car (<name>\t<SteamID64>)"),
// and `names` (learned from the zip's other files, game_log_names), wherever they appear; and every SteamID64.
std::string redact_game_log(std::string log, const std::vector<std::string>& names = {});
// The player names redact_game_log learns from `log`'s lines (4 characters or more), to take out of other files too.
std::vector<std::string> game_log_names(const std::string& log);
// Who this PC's files name: %USERPROFILE%, %USERNAME%, %COMPUTERNAME% (Windows' own calls if a variable is unset),
// and `names`: the player's other names (the Steam account and persona names this PC signed in with, and what the
// zip's game logs give away).
struct Identity {
    std::wstring profile, user, computer;
    std::vector<std::wstring> names;
};
Identity current_identity();
// The AccountName and PersonaName values of Steam's config\loginusers.vdf `vdf`.
std::vector<std::wstring> steam_login_names(const std::string& vdf);
// The ERROR line of `logs`\launch-failed.txt (kLaunchFailedName) without "ERROR: ", `who` taken out (the issue is
// public); empty when there is none (the last launch started the game).
std::wstring last_launch_error(const std::wstring& logs, const Identity& who = current_identity());
// `data` without `who`, in any case, as ASCII/UTF-8 and as UTF-16: the profile folder's name in its paths (with \, /
// or JSON's \\), the user name in paths (\Users\<name>\) and USERNAME=, the computer name after COMPUTERNAME=,
// USERDOMAIN= and \\; a name of 4 characters or more also wherever it stands as a word; each of `who.names` of 4
// characters or more wherever it stands as a word; every SteamID64. Text gets <user>, <computer>, <player> and
// <steam id>; `keepSize` (a minidump: its offsets must hold, as in redact_dump) gets '0's of the same length.
std::string redact_identity(std::string data, const Identity& who, bool keepSize);
// Writes `files` into a new zip at `zip` (stored entries, CRC-32): every text file through redact_game_log (the game's
// stdout in openxr-loader.log names the player as its crash logs do), then each file through redact_identity with
// `who` and the player names any text file gave away (a .dmp or .png keeping its size): launch.txt, the logs and the
// ini name the user's folders, and the zip goes into a public issue. Empty on success, else why.
std::wstring write_zip(const std::wstring& zip, const std::vector<ReportFile>& files,
                       const Identity& who = current_identity());
uint32_t crc32(const void* data, size_t size, uint32_t crc = 0);
// The entries of a stored zip `zip` (write_zip's kind: an old report from an issue) into `files` as data, for
// write_zip to redact again (tools/redact_zip). Empty on success, else why: a compressed or damaged zip.
std::wstring read_zip(const std::string& zip, std::vector<ReportFile>& files);

// The machine, for the issue (system_info() asks Windows; the rest only format, for the test).
struct SystemInfo {
    std::wstring cpu, gpu, gpuDriver, windows, openxrRuntime;
    double ramGb = 0;
};
SystemInfo system_info();
// "Windows 11 24H2 (build 26100.2314)": 22000 and up are Windows 11 (the registry's ProductName says 10).
std::wstring windows_name(int build, const std::wstring& displayVersion, int ubr);
// The driver's Windows version (DXGI's UMD version, "32.0.15.6094"), with NVIDIA's own ("560.94") for NVIDIA.
std::wstring gpu_driver_text(uint32_t vendorId, uint64_t umdVersion);
// The active OpenXR runtime's name: its manifest's runtime.name, else the manifest's file name.
std::wstring openxr_runtime_name(const std::string& manifestJson, const std::wstring& manifestPath);

// What the user says in the launcher before the issue opens: the kind of problem (kIssueKinds, 0: not
// sure) and what happened, in their words.
inline constexpr const wchar_t* kIssueKinds[] = {I18N(L"Not sure"),      I18N(L"Crash or freeze"), I18N(L"Performance"),
                                                 I18N(L"Visual glitch"), I18N(L"Eye tracking"),
                                                 I18N(L"Foveated DLSS or frame generation"), I18N(L"Launcher")};
inline constexpr int kIssueKindCount = static_cast<int>(sizeof(kIssueKinds) / sizeof(kIssueKinds[0]));
// Each kind's issue form in .github/ISSUE_TEMPLATE (bug.yml for "Not sure"); its title prefix is the kind's
// name ("Problem" for bug.yml).
inline constexpr const char* kIssueTemplates[] = {"bug.yml",          "crash.yml", "performance.yml", "visual.yml",
                                                  "eye-tracking.yml", "dlss.yml",  "launcher.yml"};
static_assert(sizeof(kIssueTemplates) / sizeof(kIssueTemplates[0]) == kIssueKindCount);

// A known cause the last session shows, with what to try: the Diagnostics pane lists them before the report
// (many problems end there), and the issue carries them as "Launcher checks".
// A likely cause: in English (title, fix: the report and its issue text) and in the player's language (shownTitle,
// shownFix: the launcher's Diagnostics, Report and Overview).
struct Cause {
    std::wstring title, fix;
    std::wstring shownTitle, shownFix;
};
std::vector<Cause> likely_causes(const Settings& settings, const RuntimeInfo& runtime);

struct IssueReport {
    std::wstring version;  // the launcher's (the layer ships with it)
    Settings settings;
    RuntimeInfo runtime;
    SystemInfo system;
    std::wstring zipName;  // empty: no zip was made
    int kind = 0;               // kIssueKinds
    std::wstring description;   // what happened, as typed in the launcher (may be empty)
    std::vector<Cause> causes;  // likely_causes
    std::wstring gameSettings;  // the newest launch's game graphics (newest_game_settings); empty: none copied
    std::wstring lastCrash;     // whose the last crash or mod fault was (crash_blame.h last_crash_text); empty: none
    std::wstring launchError;   // why the last launch failed (last_launch_error); empty: it didn't
    // The last session's notes for a report, from its log (session_report_notes): a game's own lines that matter to a
    // report (ACC: the rendering method, its DLAA self-check)
    std::vector<std::wstring> gameNotes;
};
// A session log's lines a game wrote for reports ("report: <text>" after the log's time and thread), each text once, in
// order, at most 12; none for an unreadable log.
std::vector<std::wstring> session_report_notes(const std::wstring& logPath);
// The newest run folder's copy of the game's graphics settings (game_settings_snapshot.h), its summary line; empty when
// the newest launch made none (a game with no reader yet).
std::wstring newest_game_settings(const std::wstring& logs);
// "[Performance] <the description's first line, up to ~70 characters>", or "[Performance] Sim-QVFR
// <version>: " when there is no description ("[Problem]" for "Not sure", as bug.yml's title).
std::wstring issue_title(const IssueReport& report);
// The collected part: version, PC, headset, settings and the last session (Markdown).
std::wstring issue_details(const IssueReport& report);
// The whole report as Markdown, for the zip's issue.md: What happened (the description, else a prompt),
// Steps to reproduce, When does it happen, Screenshots and logs (the zip), then the launcher checks (the
// causes) and the details. The issue itself gets them as the form's fields (the link may leave some out).
std::wstring issue_body(const IssueReport& report);

// One prefilled field of the issue form, by its id (every form in .github/ISSUE_TEMPLATE has these).
struct IssueField {
    std::string id;
    std::wstring value;
};
// what (the description), files (the zip to drag in), checks (the causes) and details, in that order.
std::vector<IssueField> issue_fields(const IssueReport& report);
// UTF-16 to UTF-8 (text.h narrow).
inline std::string utf8(const std::wstring& text) { return narrow(text); }
// UTF-8, percent-encoded but for RFC 3986's unreserved characters.
std::string url_encode(const std::wstring& text);
// https://github.com/<repo>/issues/new?template=<form>&title=...&<id>=..., at most `max` characters: lines
// are dropped from the end of the last fields first (details, then checks) until it fits, with a note that
// the zip's issue.md has everything. GitHub reads the forms from the repository's default branch, and opens
// an empty issue, every field dropped, when it has no form of that name.
// `form` empty: a plain new issue (fields such as "body" prefilled).
std::string issue_url(const std::wstring& repo, const char* form, const std::wstring& title,
                      const std::vector<IssueField>& fields, size_t max = kIssueUrlMax);

// ---- A community mod's game: reports go to its author (mod.json "issues", mod_catalog.h) ----

// Where Report an issue goes for the shown game: Sim-QVFR's repository (its own games and mods); the mod author's (a
// game a community mod adds); Sim-QVFR's after all, because the last crash of that game was in Sim-QVFR's own core (said
// in the launcher and the report); or, a community mod naming no GitHub repository, nowhere of Sim-QVFR's: the logs are
// saved and its source page opens.
enum class IssueRoute { Ours, Modder, OursCoreFault, ModderNoRepo };
IssueRoute issue_route(bool communityGame, bool modderRepo, bool coreFault);
// The line the report's issue starts with when it goes to Sim-QVFR for a community mod's game (OursCoreFault).
std::wstring core_fault_note(const std::wstring& modName);

// The fields a mod author's issue form gets, by our keys (the SDK's form, sdk/templates/.github/ISSUE_TEMPLATE/
// sqvfr-report.yml, uses these ids; a mod's "issues".fields maps them to its own form's).
inline constexpr const char* kModIssueKeys[] = {"what", "files", "version", "mod", "game", "headset", "runtime",
                                                "gpu", "settings", "crash"};
struct ModIssueTarget {
    std::wstring repo;                          // "owner/name"
    std::string form;                           // its issue form; empty: a plain issue, the body filled in
    std::map<std::string, std::string> fields;  // our key -> its form's field id (unmapped: our key)
    std::wstring modId, modName, modVersion, game;
    std::wstring source;  // its source page (ModderNoRepo opens it)
};
// Whether the author's form is there before a link names it (GitHub opens its own new-issue page for a form the
// repository's default branch hasn't): the contents API path of .github/ISSUE_TEMPLATE/<form> on `repo`; whether
// that answer (`fetched`: GitHub answered 200) is the form's file; the form to name: `form` when it is there, else
// none (a plain issue, every field in its body), also when the check couldn't be made.
std::wstring issue_form_api_path(const std::wstring& repo, const std::string& form);
bool issue_form_found(bool fetched, const std::string& body);
std::string usable_issue_form(const std::string& form, bool found);

// Our keys' values for the report (each key once, in kModIssueKeys' order), under the target's field ids.
std::vector<IssueField> mod_issue_fields(const IssueReport& report, const ModIssueTarget& target);
// The new-issue link on the author's repository: their form with its fields prefilled, or (no form) a plain issue
// whose body holds every field; trimmed to `max` as issue_url does, the trim said in the text.
std::string mod_issue_url(const IssueReport& report, const ModIssueTarget& target, size_t max = kIssueUrlMax);

}  // namespace simqvfr::launcher
