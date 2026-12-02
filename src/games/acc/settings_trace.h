// ACC's settings resilience trace ([experiment] acc_settings_trace=1, default 0; games/acc/api_focus.cpp): one log that
// shows which ACC graphics setting changed and which step of the focus views' chain changed with it.
//   - `acc settings: snapshot ...` at the start: ACC's graphics settings only (menuSettings.json's graphicOptions and
//     customGraphicOptions blocks and texCap/texDDS/texMips; vrSettings.json; GameUserSettings.ini's ScalabilityGroups
//     and its resolution and HDR keys; Engine.ini's SystemSettings, ConsoleVariables and ScalabilityGroups). Nothing
//     else of those files is ever read into the log (names, paths, server passwords stay out).
//   - `acc settings: changed KEY OLD to NEW (frame N)`: the files' times looked at about once a second from the frame's
//     end (a file is read only when its time changed), one line per changed key.
//   - The pipeline ledger (`acc pipeline: frame N ...`, `acc pipeline: was, now ...`): one line of every chain step's
//     facts per frame, logged when its signature (counts as 0 / 1-3 / 4+, the rest exact) changed and held 30 frames.
//   - Near misses (`acc pipeline: unclaimed pass ...`): a candidate pass that failed one test of a recogniser
//     (pass_classify.h), at most 3 lines per (recogniser, test, value got) between two logged ledger changes.
//   - Skips (`acc pipeline: skipped ...`) when their buckets change and hold; captures (`acc pipeline: capture frame N`,
//     logs\captures\acc-passes-N.txt) 60 frames after a logged ledger change, after each flip of the fixes' A/B and
//     at Ctrl+Alt+K (`acc mark: ...`, optional: nothing depends on it), at most one per 5 seconds (CaptureLimit).
//   - The fixes' A/B ([experiment] acc_settings_ab_seconds N, AutoAb): the settings resilience fixes flipped together
//     every N seconds, hands-free (`acc pipeline: fixes ON (frame N)` / `fixes OFF`, a headset notice, fixes= in the
//     ledger).
// The parts here are plain (no device): the files, the ledger's signature and hold, the near-miss limit, the capture
// schedule and the record file. api_focus.cpp gathers the facts (api_focus_trace.inl).
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace acc::settings_trace {

// ---- The settings files -------------------------------------------------------------------------------------------
using Settings = std::map<std::string, std::string>;  // "menu.graphicOptions.dLSSEnable" -> "true"
// menuSettings.json (UTF-8, a BOM or not; UTF-16 too): graphicOptions.* and customGraphicOptions.* (their scalars and
// the scalars of objects inside them, as graphicOptions.resolution.x), texCap, texDDS, texMips. "menu." first.
Settings parse_menu_settings(const std::string& bytes);
// vrSettings.json: every scalar at its top level, "vr." first.
Settings parse_vr_settings(const std::string& bytes);
// GameUserSettings.ini: [ScalabilityGroups] (all), [/Script/Engine.GameUserSettings]'s resolution, screen, fullscreen
// and HDR keys. "gus." first.
Settings parse_game_user_settings(const std::string& bytes);
// Engine.ini: [SystemSettings], [ConsoleVariables], [ScalabilityGroups] (all their keys). "engine." first.
Settings parse_engine_ini(const std::string& bytes);

struct Change {
    std::string key, before, after;  // "(none)": not in that copy
};
std::vector<Change> diff(const Settings& before, const Settings& after);
std::string snapshot_line(const Settings& s);                // "acc settings: snapshot k=v k=v ..."
std::string change_line(const Change& c, uint64_t frame);    // "acc settings: changed k OLD to NEW (frame N)"

// The files watched; empty paths are skipped. default_files: Documents\Assetto Corsa Competizione\Config and
// %LOCALAPPDATA%\AC2\Saved\Config\WindowsNoEditor.
struct Files {
    std::wstring menu, vr, gameUser, engine;
};
Files default_files();
// Every file read now; their settings together (each file's keys under its own prefix). `missing`: the files not read.
Settings read_all(const Files& f, std::string* missing = nullptr);

class Watch {
public:
    // Reads every file and logs the snapshot line (and which files were missing).
    void start(const Files& files);
    // From the frame's end: at most once a second (by `nowMs`), each file's time; a changed one read again and every
    // changed key logged (and added to `changes`). True when something changed.
    bool poll(uint64_t frame, double nowMs, std::vector<Change>* changes = nullptr);
    const Settings& current() const { return settings_; }
    bool started() const { return started_; }

private:
    Files files_;
    Settings settings_;
    uint64_t stamps_[4] = {};
    double lastPollMs_ = -1e9;
    bool started_ = false;
};

// ---- The pipeline ledger ------------------------------------------------------------------------------------------
// One field of a frame's ledger: its value as logged, and whether its signature takes the value bucketed (a count).
struct Field {
    std::string name, value;
    bool count = false;
};
std::string bucket(uint64_t n);  // "0", "1-3", "4+"
Field count_field(const char* name, uint64_t n);
Field exact_field(const char* name, const std::string& value);

class Ledger {
public:
    static constexpr int kHold = 30;
    // This frame's fields. Logs the full line and the changed fields once a new signature has held kHold frames; true
    // then (the caller arms a capture).
    bool frame(uint64_t frameNo, const std::vector<Field>& fields);
    int epoch() const { return epoch_; }
    const std::vector<Field>& logged() const { return logged_; }
    const std::vector<Field>& latest() const { return latest_; }
    uint64_t logged_frame() const { return loggedFrame_; }

private:
    static std::string signature(const std::vector<Field>& f);
    std::vector<Field> logged_, latest_, candidate_;
    std::string loggedSig_, candidateSig_;
    uint64_t candidateSince_ = 0, loggedFrame_ = 0;
    int held_ = 0, epoch_ = 0;
};
std::string ledger_line(uint64_t frameNo, uint64_t since, const std::vector<Field>& f);
std::string ledger_diff_line(const std::vector<Field>& before, const std::vector<Field>& after);

// The skip counters' summary: logged when their buckets change and hold kHold frames.
class Skips {
public:
    bool frame(uint64_t frameNo, uint64_t noView, uint64_t noTwin, uint64_t otherDepth, uint64_t eyeSkipped);

private:
    std::string logged_ = "0 0 0 0", candidate_;
    int held_ = 0;
};

// Near misses: at most kPerKey lines per (recogniser, test, value got) in a ledger epoch.
class NearMisses {
public:
    static constexpr int kPerKey = 3;
    bool wanted(int epoch, const std::string& recogniser, const std::string& test, const std::string& got);
    // Whether one would still be wanted (nothing counted).
    bool allowed(int epoch, const std::string& recogniser, const std::string& test, const std::string& got) const;
    unsigned long long total() const { return total_; }

private:
    int epoch_ = -1;
    std::map<std::string, int> seen_;
    unsigned long long total_ = 0;
};
std::string near_miss_line(const std::string& recogniser, const std::string& test, const std::string& wanted,
                           const std::string& got, const std::string& pass);

// ---- Captures -----------------------------------------------------------------------------------------------------
class Captures {
public:
    static constexpr uint64_t kAfterChange = 60;
    void arm(uint64_t frameNo);
    bool due(uint64_t frameNo) const;
    void done(uint64_t frameNo);
    bool any_from(uint64_t frameNo) const;  // one armed at this frame or later

private:
    std::vector<uint64_t> at_;
};
// At most one capture per kMinGapMs, whatever armed it (a change, a flip, the marker): a capture costs the frames its
// census and gates take. allow() at the frame a capture would start: true takes it (and it counts).
class CaptureLimit {
public:
    static constexpr double kMinGapMs = 5000;
    bool allow(uint64_t frameNo, double nowMs);
    uint64_t last_frame() const { return lastFrame_; }
    double last_ms() const { return lastMs_; }
    uint64_t dropped() const { return dropped_; }

private:
    bool any_ = false;
    double lastMs_ = 0;
    uint64_t lastFrame_ = 0, dropped_ = 0;
};
std::string capture_dropped_line(uint64_t frameNo, uint64_t lastFrame, double sinceMs);

// ---- The fixes' A/B ([experiment] acc_settings_ab_seconds) --------------------------------------------------------
// Hands-free: from start() the fixes are on; every `seconds` they flip (off, on, off, ...), by the clock at the frames'
// ends. A late frame (a stall, a loading screen) flips once, and the next flip is a whole period after it.
class AutoAb {
public:
    void start(unsigned seconds, double nowMs);
    // At a frame's end: +1 flipped on, -1 flipped off, 0 no flip (never while off).
    int tick(double nowMs);
    bool active() const { return seconds_ > 0; }
    bool fixes_on() const { return on_; }
    unsigned seconds() const { return seconds_; }
    unsigned flips() const { return flips_; }

private:
    unsigned seconds_ = 0, flips_ = 0;
    double nextMs_ = 0;
    bool on_ = true;
};
// "acc pipeline: fixes ON (frame N); A/B every S s, flip K"
std::string ab_line(bool on, uint64_t frameNo, unsigned seconds, unsigned flip);
// The headset notice's lines for changed settings: "key = value" each (the file's prefix kept), at most four, then
// "+N more"; joined by '\n' (games/game_notice.h).
std::string settings_notice_lines(const std::vector<Change>& changes);

// A capture's record file: the header (the settings, the ledger, the context) and the pass lines (pass_classify.h).
std::string record_header(uint64_t frameNo, const Settings& s, const std::vector<Field>& ledger,
                          const std::vector<std::pair<std::string, std::string>>& context);

// ---- The log -----------------------------------------------------------------------------------------------------
// Every line this trace logs goes to the log and, for tests, into a list of the latest 2000.
void log(const std::string& line);
std::vector<std::string> recent_lines();
void clear_recent_lines();

}  // namespace acc::settings_trace
