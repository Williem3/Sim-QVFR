// ACC's settings resilience trace ([experiment] acc_settings_trace=1, default 0; games/acc/api_focus.cpp): one log that
// shows which ACC graphics setting changed and which step of the focus views' chain changed with it.
//   - `acc settings: snapshot ...` at the start: ACC's graphics settings only (menuSettings.json's graphicOptions and
//     customGraphicOptions blocks and texCap/texDDS/texMips; vrSettings.json; GameUserSettings.ini's ScalabilityGroups
//     and its resolution and HDR keys; Engine.ini's SystemSettings, ConsoleVariables and ScalabilityGroups). Nothing
//     else of those files is ever read into the log (names, paths, server passwords stay out).
//   - `acc settings: changed KEY OLD to NEW (frame N)`: the files' times looked at about once a second from the frame's
//     end (a file is read only when its time changed), one line per changed key.
//   - The pipeline ledger (WindowLedger): `acc pipeline: frame N ...` at the first frame with a base pass, then a tick
//     line every 5 s whatever happened (counts as median and range, exact fields by majority or a/b when flapping), a
//     `was, now` line when a window's value differs from the previous window's, `flapping` lines; with them per window
//     the recognisers' refusals (`acc pipeline: refusals ...`, every candidate at the eye pair's or output's size) and the
//     tone passes claimed per eye (`acc pipeline: tone claims ...`, double claims).
//   - Near misses (`acc pipeline: unclaimed pass ...`): a candidate pass that failed one test of a recogniser
//     (pass_classify.h), at most 3 lines per (recogniser, test, value got) per epoch (a ledger change or a step).
//   - The self-check (`acc pipeline: self-check OK/FAILED ...`, a 5 s headset card) 60 s after the first base pass.
//   - Captures (`acc pipeline: capture frame N`, logs\captures\acc-passes-N.txt): at the first tick with a base pass,
//     after each `was, now`, each flip of the fixes' A/B, each guided step in each A/B state, and at Ctrl+Alt+K
//     (`acc mark: ...`, optional), at most one per 5 seconds (CaptureLimit).
//   - The fixes' A/B ([experiment] acc_settings_ab_seconds N, AutoAb): the settings resilience fixes flipped together
//     every N seconds, hands-free (`acc pipeline: fixes ON (frame N)` / `fixes OFF`, a headset notice, fixes= in the
//     ledger).
//   - The guided step script ([experiment] acc_settings_steps=1, StepScript; games\acc\acc-settings-steps.txt): ACC
//     writes its settings file only when it exits, so the headset tells the user which setting to change and the log
//     records the step (`acc step: k/N begin ...`, `restore`, `done`; step=k on the trace's lines); each step's active
//     time is split, the fixes ON then OFF.
// The parts here are plain (no device): the files, the ledger's windows, the refusal and tone-claim tallies, the
// near-miss limit, the capture schedule, the step script and the record file. api_focus.cpp gathers the facts
// (api_focus_trace.inl).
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
// One field of a frame's ledger: its value as logged, and whether it is a count (a window gives its median and range).
struct Field {
    std::string name, value;
    bool count = false;
};
std::string bucket(uint64_t n);  // "0", "1-3", "4+"
Field count_field(const char* name, uint64_t n);
Field exact_field(const char* name, const std::string& value);

// The step tag of the guided step script (StepScript): " step=K" appended to every ledger, tick, capture, near-miss and
// refusal line while the script is configured ("" when it is not).
void set_step_tag(const std::string& tag);  // "step=3", or "" (none)
std::string tagged(const std::string& line);

// The ledger by windows of kWindowMs (2026-12-02 phase 3: a ledger that waits for N identical frames can stay silent;
// this one cannot):
//   - `acc pipeline: frame N ...`: the first frame with a base pass, every field as it was.
//   - `acc pipeline: tick frames A-B (n frames, S s) ...`: every kWindowMs of frames, whatever happened: each count field
//     as its median and range over the window (`eyeDraws=87(70-104)`), each exact field as its majority value, or
//     `a/b` when it alternates inside the window (flapping).
//   - `acc pipeline: flapping FIELD a/b xN (a F1 frames, b F2 frames of n)`: an exact field that alternated N times.
//   - `acc pipeline: was, now: ...`: the fields whose windowed value differs from the previous window's (a count: its
//     bucket, or its median by more than 20% and 2).
class WindowLedger {
public:
    static constexpr double kWindowMs = 5000;
    struct Result {
        bool first = false;    // the first frame with a base pass: its line logged
        bool tick = false;     // a window closed: its tick line logged
        bool changed = false;  // ... and its was, now line (a field's windowed value changed)
        bool baseInWindow = false;  // the closed window had a frame with a base pass
        std::vector<std::string> changedFields;  // the was, now line's fields
    };
    Result frame(uint64_t frameNo, double nowMs, bool hasBase, const std::vector<Field>& fields);
    unsigned lines() const { return lines_; }  // ledger lines logged (first, ticks, was-now, flapping)
    int changes() const { return changes_; }
    unsigned ticks() const { return ticks_; }
    const std::vector<Field>& latest() const { return latest_; }
    const std::vector<Field>& windowed() const { return windowed_; }  // the last closed window's values

private:
    struct Column {
        std::string name;
        bool count = false;
        std::vector<std::string> values;
    };
    std::vector<Column> columns_;
    std::vector<Field> latest_, windowed_;
    double windowStartMs_ = 0;
    uint64_t windowFirst_ = 0;
    bool started_ = false, firstLogged_ = false, baseInWindow_ = false;
    unsigned lines_ = 0, ticks_ = 0;
    int changes_ = 0;
};
// A window's value of one field (WindowLedger): counts "median(min-max)" (or "n" when all alike); exact fields their
// majority, or "a/b" (the two most frequent, the majority first) when they alternated; `flap` gets the flapping line's
// words then ("tone 1,1/1,0 x449 (1,1 225 frames, 1,0 225 frames of 450)").
std::string window_value(const std::string& name, bool count, const std::vector<std::string>& values, std::string* flap);
// Whether two windowed values differ (a count's median by bucket, or by more than 20% and 2; anything else exactly).
bool window_differs(bool count, const std::string& before, const std::string& after);
std::string ledger_line(uint64_t frameNo, uint64_t since, const std::vector<Field>& f);
std::string ledger_diff_line(const std::vector<Field>& before, const std::vector<Field>& after);

// Every recogniser's verdicts over a window, for candidates at the eye pair's or the output's size: claims, and the
// refusals by their first failed test (all of them, not only one-test near misses). One line per recogniser:
// "acc pipeline: refusals toneLike: claimed x900; 8-bit or 10-bit final format x120, 3D colour table x40".
class Refusals {
public:
    void add(const std::string& recogniser, bool claimed, const char* firstFailedTest);
    std::vector<std::string> lines() const;
    void clear() { by_.clear(); }
    bool empty() const { return by_.empty(); }

private:
    struct Tally {
        uint64_t claimed = 0;
        std::map<std::string, uint64_t> refused;
    };
    std::map<std::string, Tally> by_;
};

// The tone passes claimed per eye and frame (a second claim of one eye in a frame is a double claim: tone_like taking
// a wrong pass), each claim's viewport, target and whether its DrawRectangle rule matched. One line per site and window:
// "acc pipeline: tone claims output: eye0 450 in 450 frames, eye1 450 in 450 frames, double claims 0; vp 0,0 2080x836
// target 2080x836 R10G10B10A2_UNORM(24) eye1 rect no x450, ...".
class ToneClaims {
public:
    void claim(const std::string& site, int eye, const std::string& desc, int rectMatched);  // rect: 1, 0, -1 (not asked)
    void frame_end();
    std::vector<std::string> lines() const;
    void clear();
    bool empty() const { return sites_.empty(); }
    uint64_t double_claims() const;

private:
    struct Site {
        uint64_t claims[2] = {}, frames[2] = {}, doubles = 0;
        unsigned thisFrame[2] = {};
        std::map<std::string, uint64_t> descs;
    };
    std::map<std::string, Site> sites_;
};

// The trace's self-check, kAfterMs after the first frame with a base pass: OK when the ledger logged, a capture was
// written and the recognisers were asked; else FAILED and why. `notice` gets the headset card's text.
constexpr double kSelfCheckAfterMs = 60000;
std::string self_check_line(unsigned ledgerLines, unsigned captures, uint64_t checks, std::string* notice);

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

// ---- The test run's launches (accset4: the numbered launch files in the package root) -----------------------------
// Which launch this session is, from the settings snapshot (dLSSEnable, aMDFSREnable, isAATemporal; skipIntroSequence
// set by every launch file): 1 DLSS on, 2 DLSS off FXAA, 3 DLSS off FSR; its steps file and its last card. `mismatch`:
// what isn't as that launch intends ("" when it is), shown in the headset at the session's start.
struct LaunchPlan {
    int number = 0;
    std::string condition, mismatch, stepsFile, doneText;
    bool allAsIntended = false;  // every key the launch file set up read as set (expected_differences)
};
LaunchPlan launch_of(const Settings& s);
// Phase 8 (accset7): the launch file's expected graphics keys (games\acc\acc-launch-expected.txt: "key=value" lines as
// the snapshot names them, "(none)": not there; "written=<unix seconds>") against what the session read. Each difference
// as "KEY is VALUE (wanted WANTED)"; numbers compared as numbers. `count`: the keys compared. `writtenAt`: its time (0:
// none given).
std::vector<std::string> expected_differences(const Settings& s, const std::string& expectedText, size_t* count = nullptr,
                                              long long* writtenAt = nullptr);

// ---- The guided step script ([experiment] acc_settings_steps) -----------------------------------------------------
// One step: its title (the log's), the instruction (the headset's card), whether it has anything to put back
// ("norestore": no), whether the user changes anything at all ("nochange": no, its fixes' halves start at once), and
// how long its card waits for the change before moving on by itself.
struct Step {
    unsigned waitSeconds = 20;
    std::string title, instruction;
    bool restore = true, change = true;
    bool waitGiven = false;  // the leading seconds given: for a "nochange" step, the length of its two halves together
    unsigned halvesSeconds = 0;  // "halves N": its fix ON and OFF halves together N s (any step), 0: as above
};
// The steps file: one step per line, "title | instruction [| norestore] [| nochange]" (a leading "seconds |" field: the
// wait for the change instead of 20 s; for a "nochange" step: the two halves together, 30 = 15 s fix ON then 15 s OFF);
// blank lines and '#' comments skipped; a bad line named in `errors` and left out.
std::vector<Step> parse_steps(const std::string& text, std::string* errors = nullptr);

// User-paced (2026-12-02 phase 4: "no waiting on timers"), by the clock at the frames' ends and what the trace sees.
// on_track() (the first frame with more than 100 base-pass draws): the intro card (kIntroMs), then for each step:
//   kBegin: its card "Step k/N: INSTRUCTION", waiting for the change: the trace sees one (a was, now line, the fixes'
//     own flips left out by the caller), Ctrl+Alt+N, or the step's wait (20 s) passes -> kChanged (how);
//   the fixes ON for kHalfMs with a capture kCaptureAtMs in (kCaptureOn), then OFF for kHalfMs (kHalf) with one
//     (kCaptureOff);
//   kRestore: the card "Put it back", waiting the same way (kPutBackWaitMs) -> kPutBack (how), the fixes ON, the next
//     step at once. A "norestore" step goes to the next straight after its halves; a "nochange" step starts its halves
//     at its card. kDone after the last.
class StepScript {
public:
    static constexpr double kIntroMs = 10000, kHalfMs = 8000, kCaptureAtMs = 4000, kPutBackWaitMs = 15000,
                            kCardMs = 8000;
    static constexpr uint64_t kOnTrackBaseDraws = 100;
    enum class Kind { kIntro, kBegin, kChanged, kCaptureOn, kHalf, kCaptureOff, kRestore, kPutBack, kDone };
    enum class How { kNone, kSeen, kKey, kTimeout };
    struct Event {
        Kind kind;
        int step;  // 1-based (kIntro: 0; kDone: the count)
        How how = How::kNone;
    };
    void load(std::vector<Step> steps);
    int count() const { return static_cast<int>(steps_.size()); }
    const Step& at(int k) const { return steps_[static_cast<size_t>(k - 1)]; }
    double half_ms(int k) const;  // step k's halves: kHalfMs, or a "nochange" step's given seconds / 2
    void on_track(double nowMs);  // the first call starts the intro
    // The events by now. `changeSeen`: the trace saw a change this frame; `key`: Ctrl+Alt+N pressed this frame.
    std::vector<Event> tick(double nowMs, bool changeSeen = false, bool key = false);
    bool armed() const { return armed_; }
    bool running() const { return armed_ && !done_; }
    bool done() const { return done_; }
    bool waiting() const { return phase_ == Phase::kWaitChange || phase_ == Phase::kWaitPutBack; }
    int step() const { return step_; }  // 0 before the first, the current one, count() when done
    bool fixes_on() const { return phase_ != Phase::kOff; }
    std::string tag() const;            // "step=0", "step=3", "step=done"

private:
    enum class Phase { kIdle, kIntro, kWaitChange, kOn, kOff, kWaitPutBack, kDone };
    void begin(int k, double nowMs, std::vector<Event>& out);
    void halves(double nowMs, std::vector<Event>& out);
    std::vector<Step> steps_;
    Phase phase_ = Phase::kIdle;
    double since_ = 0;  // the phase's start
    bool captured_ = false;
    bool armed_ = false, done_ = false;
    int step_ = 0;
};
const char* step_how(StepScript::How h);  // "the trace saw it", "Ctrl+Alt+N", "its wait passed"
std::string step_begin_line(int k, int n, const std::string& title, uint64_t frame);  // "acc step: 3/14 begin TITLE (frame F)"
std::string step_changed_line(int k, int n, StepScript::How how, uint64_t frame);     // "acc step: 3/14 changed (...) (frame F)"
std::string step_restore_line(int k, int n, uint64_t frame);                         // "acc step: 3/14 restore (frame F)"
std::string step_put_back_line(int k, int n, StepScript::How how, uint64_t frame);    // "acc step: 3/14 put back (...) (frame F)"
std::string step_done_line(int n, uint64_t frame);

// A capture's record file: the header (the settings, the ledger, the context) and the pass lines (pass_classify.h).
std::string record_header(uint64_t frameNo, const Settings& s, const std::vector<Field>& ledger,
                          const std::vector<std::pair<std::string, std::string>>& context);

// ---- Phase 6 (accset5): the picture, the mirrors, the step pictures -----------------------------------------------
// The picture probe: each second a small downsample of the four views the layer composes (the atlas: eye L, eye R,
// focus L, focus R) read back; its mean luma (Rec. 709 of the stored values, 0..1) and its black share (texels below
// kBlackLuma). The window's mean of them logged at each 5 s tick, and a was, now line when the eyes (or the focus
// views) differ by more than 25% or an image is more than 90% black.
constexpr int kPictureViews = 4;
constexpr double kBlackLuma = 0.03, kPictureDiffer = 0.25, kPictureBlack = 0.90;
extern const char* const kPictureNames[kPictureViews];  // "eye L", "eye R", "focus L", "focus R"
struct PictureSample {
    double luma[kPictureViews] = {};
    double black[kPictureViews] = {};
    bool valid[kPictureViews] = {};
    int mirror = -1;  // its frame drew the mirror View (1), did not (0), unknown (-1)
};
// One view's stats from 8-bit texels (RGBA or BGRA: the luma weights G the same, R and B 0.2126/0.0722 by `bgra`).
void picture_stats(const uint8_t* texels, unsigned w, unsigned h, unsigned pitch, bool bgra, double& luma, double& black);
std::string picture_values(const PictureSample& s);   // "eye L mean luma 0.41, eye R 0.40, focus L ..., black share ..."
std::string picture_trouble(const PictureSample& s);  // "" or "eye R 43% darker than eye L; eye R 95% black"
class PictureWindow {
public:
    void add(const PictureSample& s);
    // At a window's end: "acc picture: ..." (no sample: "acc picture: no sample this window"), and the was, now line
    // ("acc picture: was ..., now ... (TROUBLE)") when the window's trouble is new (not the previous window's).
    std::vector<std::string> tick();
    unsigned samples() const { return n_; }
    // Phase 7: what "fixed" means, from the samples so far (not cleared): "eye L/R within 25% yes (0.130/0.121), black
    // share eye L 24% eye R 20%, focus mirror-frame gap no (0.221 vs 0.219)"; "no sample" without any.
    std::string verdict() const;

private:
    PictureSample sum_{};
    unsigned n_ = 0, nv_[kPictureViews] = {};
    PictureSample last_{};
    bool haveLast_ = false;
    std::string lastTrouble_;
    // the focus views' luma by the sample's frame: [0] without the mirror View, [1] with it
    double focusSum_[2][2] = {};
    unsigned focusN_[2] = {};
};

// Frames of a window by their pattern (the mirror flicker, 2026-12-02: ACC draws its mirror View on some frames only):
// each frame's signature ("mirror View drawn" / "no mirror View") with its claimed prepass and base draws and eye
// redraws. At a tick: "acc pipeline: frames differ: A xN (prepass P, base B, eye redraws E a frame) / B xM (...)" when
// two or more patterns met in the window, nothing otherwise. Cleared.
class FramePatterns {
public:
    void add(const std::string& signature, uint64_t prepass, uint64_t base, uint64_t eyeRedraws);
    std::vector<std::string> lines();

private:
    struct Tally {
        uint64_t frames = 0, prepass = 0, base = 0, eye = 0;
    };
    std::map<std::string, Tally> by_;
};

// The mirrors per window (C4): every draw with a perspective View that is no eye's into the eye pair's depth (ACC's
// planar mirror: 1024x256 at 0,0 of the scene targets, accset4), by its View; the recognisers' verdicts on it.
struct MirrorDraw {
    int viewW = 0, viewH = 0, rectX = 0, rectY = 0, bufferW = 0, bufferH = 0;
    std::string target;     // its target 0: "6336x2544 R16G16B16A16_FLOAT"
    std::string role;       // a recogniser's claim of the draw ("prepass", "base", ...), "" none
    bool intoRoom = false;  // MVR asked to draw it into the room (its focus views)
    bool twinned = false;   // drawn again for the focus views (a twin View bound beside it)
    std::string viewTest;   // the eye View test's outcome: "claimed", or its failing test
};
class MirrorWindow {
public:
    void add(const MirrorDraw& d);
    void copied(int w, int h, const std::string& format);  // the mirror View's image copied into a texture of its size
    // "acc mirror: View 1024x256 at 0,0 in 6336x2544 (target ...): N draws, claimed x K (prepass x a, base x b), MVR
    // asked x M, redrawn for the focus views x T, eye View test: TEST xN; copied to 1024x256 FORMAT", one per View, or
    // "acc mirror: none drawn this window". Cleared.
    std::vector<std::string> lines();
    bool any() const { return !views_.empty(); }

private:
    struct Tally {
        uint64_t draws = 0, claimed = 0, intoRoom = 0, twinned = 0;
        std::map<std::string, uint64_t> roles, tests;
        std::string target;
    };
    std::map<std::string, Tally> views_;
    std::string copied_;
};

// The step pictures (C2): logs\pictures\launchN-stepK-fixesON|OFF-VIEW.png, VIEW eyeL, eyeR, focusL, focusR (mirror:
// the mirror View's own image); at most kPictureBudgetBytes of them a launch.
constexpr uint64_t kPictureBudgetBytes = 60ull << 20;
constexpr unsigned kPictureWidth = 640;
extern const char* const kPictureFiles[kPictureViews];  // "eyeL", "eyeR", "focusL", "focusR"
std::string picture_file(int launch, int step, bool fixesOn, const char* view);
// The picture size for a view w x h at most kPictureWidth wide (its aspect kept, at least 1 x 1).
void picture_size(unsigned w, unsigned h, unsigned& pw, unsigned& ph);
class PictureBudget {
public:
    bool allow(uint64_t bytes);  // false once the launch's pictures would pass kPictureBudgetBytes
    uint64_t used() const { return used_; }

private:
    uint64_t used_ = 0;
};

// Phase 7 (F4): a View that is no eye's met on a prepass or base draw (the draw then isn't redrawn for the focus views,
// unless acc_mirror_stale_view ignores it): the draw's kind, the stage and slot it is bound in, its size, what it draws
// into, whether that stage has no shader on the draw, whether it was ignored.
struct OtherView {
    std::string draw, stage, what;
    int slot = 0, viewW = 0, viewH = 0;
    bool unusedStage = false, ignored = false;
};
class OtherViews {
public:
    void add(const OtherView& v, bool mirrorFrame);
    // "acc pipeline: other Views on prepass/base draws, mirror frames: prepass ps2 View 1024x256 into the eye depth, its
    // stage without a shader x N (ignored x M); ... / other frames: ...", or "... none this window". Cleared.
    std::vector<std::string> lines();

private:
    std::map<std::string, uint64_t> by_[2];  // [0] other frames, [1] mirror frames
};

// Phase 7 (P1): a steps file's "require: key=value, key=value" lines (what the launch needs the build to have read).
std::vector<std::pair<std::string, std::string>> parse_requires(const std::string& text);

// The constant dumps (C3): a buffer's floats as one line, "  cb ps0 2048 B: 0.5 0 0.6703 ... (512 floats)".
std::string cb_dump_line(const char* stage, int slot, unsigned bytes, const float* f, size_t n);

// ---- The log -----------------------------------------------------------------------------------------------------
// Every line this trace logs goes to the log and, for tests, into a list of the latest 2000.
void log(const std::string& line);
std::vector<std::string> recent_lines();
void clear_recent_lines();

}  // namespace acc::settings_trace
