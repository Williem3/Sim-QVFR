// The gaze trace ([experiment] gaze_trace=1): a diagnostic for a focus box that lags, loses the eyes or jumps. Every
// gaze lookup (the gaze thread's or a direct one, and the same gaze against a VIEW space of the trace's own: eye-in-head,
// whatever space the game uses) and every xrLocateViews' pick (the source, its space and age, the dead-zone, the
// convergence, the boxes) go to <log folder>/gaze-trace-<time>.csv, written by a thread of its own. The log gets the
// events (lost and regained, a box jump, a gaze from another space, a stale gaze, a marker) and a summary every
// kSummaryFrames frames and at the session's end. Ctrl+Alt+E marks a moment ("it just jumped"). Nothing on screen changes.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include "log.h"
#include "xr.h"
#include "quad/focus_turn.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

constexpr uint64_t kSummaryFrames = 900;
constexpr uint64_t kFileLimitBytes = 400ull << 20;
constexpr int kEventLogLimit = 200;          // event lines in the log (all of them stay in the CSV)
constexpr float kJumpTan = 0.12f;            // a box move this big in one frame (~7 deg at the centre) is a jump
constexpr double kStaleMs = 40;              // the gaze used is this much older than the frame's display time
constexpr double kRadToDeg = 57.29577951308232;

using TraceClock = std::chrono::steady_clock;

// The writer: rows queued by any thread, written by its own every 200 ms. Heap-held and never destroyed, so a process
// exit without the session's end never joins (or terminates on) a running thread.
struct Writer {
    std::mutex mutex;
    std::condition_variable wake;
    std::string pending;
    std::thread thread;
    FILE* file = nullptr;
    uint64_t written = 0;
    bool stop = false, started = false, full = false;
    TraceClock::time_point t0 = TraceClock::now();
};
Writer& writer() {
    static Writer* w = new Writer;
    return *w;
}

void writer_run() {
    Writer& w = writer();
    std::unique_lock lock(w.mutex);
    while (true) {
        w.wake.wait_for(lock, std::chrono::milliseconds(200), [&] { return w.stop; });
        std::string out;
        out.swap(w.pending);
        const bool stop = w.stop;
        lock.unlock();
        if (!out.empty() && w.file) {
            std::fwrite(out.data(), 1, out.size(), w.file);
            std::fflush(w.file);
        }
        lock.lock();
        if (stop)
            break;
    }
}

double now_ms() { return std::chrono::duration<double, std::milli>(TraceClock::now() - writer().t0).count(); }

void start_writer() {
    Writer& w = writer();
    if (w.started)
        return;
    w.started = true;
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[64];
    std::swprintf(name, std::size(name), L"\\gaze-trace-%04u%02u%02u-%02u%02u%02u.csv", st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond);
    const std::wstring path = log_directory() + name;
    if (_wfopen_s(&w.file, path.c_str(), L"wb") != 0 || !w.file) {
        w.file = nullptr;
        logf("gaze trace: could not open %ls; the trace goes to the log's summaries only", path.c_str());
        return;
    }
    logf("gaze trace: on ([experiment] gaze_trace=1), rows to %ls; Ctrl+Alt+E marks a moment", path.c_str());
    w.pending =
        "# Sim-QVFR gaze trace. Angles in degrees (yaw right +, pitch up +); times in ms; display times relative to the "
        "first.\n"
        "# T/D rows: a gaze lookup (T: the gaze thread, D: direct) in the game's space: kind,ms,display,space,result,"
        "flags,yaw_space,pitch_space,lookup_ms,gap_ms\n"
        "# V rows: the same gaze against VIEW (eye-in-head, the tracker's own): kind,ms,display,result,flags,yaw_head,"
        "pitch_head\n"
        "# F rows: one xrLocateViews' pick: kind,ms,display,site,space,source(R region/E ext/N runtime/G gliding back/C none),gazing,"
        "ext_via,ext_ok,ext_space_match,ext_age_ms,raw_yaw_head,raw_pitch_head,held_yaw_head,held_pitch_head,hold_moved,"
        "runtime_ok,runtime_yaw_head,runtime_pitch_head,region_have,region_exact,regionL_x,regionL_y,distance_m,"
        "from_game,boxL_x,boxL_y,boxR_x,boxR_y,validL,validR,deadzone_deg\n"
        "# E rows: an event: kind,ms,display,what,detail\n";
    w.thread = std::thread(writer_run);
}

void emit(const char* format, ...) {
    char line[768];
    va_list args;
    va_start(args, format);
    const int n = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n <= 0)
        return;
    Writer& w = writer();
    std::lock_guard guard(w.mutex);
    if (!w.file || w.full)
        return;
    const size_t len = std::min<size_t>(static_cast<size_t>(n), sizeof(line) - 1);
    if (w.written + len > kFileLimitBytes) {
        w.full = true;
        w.pending += "# file limit reached, rows stop here\n";
        return;
    }
    w.written += len;
    w.pending.append(line, len);
}

// Yaw and pitch (degrees) of a direction, as it is or turned into the head's frame.
void angles(const XrVector3f& d, double& yaw, double& pitch) {
    yaw = std::atan2(d.x, -d.z) * kRadToDeg;
    pitch = std::atan2(d.y, std::sqrt(d.x * d.x + d.z * d.z)) * kRadToDeg;
}
void head_angles(const XrQuaternionf& head, const XrVector3f& d, double& yaw, double& pitch) {
    angles(rotate(qconj(head), d), yaw, pitch);
}

// The display times relative to the first one seen.
std::atomic<XrTime> firstTime{0};
double rel_ms(XrTime t) {
    XrTime first = firstTime.load(std::memory_order_relaxed);
    if (first == 0 && t != 0) {
        XrTime expected = 0;
        firstTime.compare_exchange_strong(expected, t);
        first = firstTime.load();
    }
    return t ? (t - first) / 1e6 : 0.0;
}

uint32_t space_id(XrSpace s) { return static_cast<uint32_t>(reinterpret_cast<uint64_t>(s) & 0xffffffffu); }

// The thread's lookups: the gap since the last (a starved thread shows here).
TraceClock::time_point lastLookup{};
std::atomic<uint64_t> lookups{0}, lookupsUntracked{0}, lookupsBackwards{0}, viewUntracked{0};
std::atomic<double> maxGapMs{0}, maxLookupMs{0};

// Render thread: the frames' state and counts since the last summary (`s`) and the session (`all`).
struct Counts {
    uint64_t frames = 0, bySource[5] = {}, losses = 0, jumps = 0, foreignSpace = 0, stale = 0, holdMoves = 0,
             regionMisses = 0, marks = 0;
    double longestLossMs = 0, maxAgeMs = 0;
};
Counts s, all;
struct Prev {
    bool have = false, gazing = false;
    char source = 'C';
    XrSpace space = XR_NULL_HANDLE;
    float tan[2] = {};
    bool valid = false;
    double lostAtMs = 0;
    double lastYaw = 0, lastPitch = 0;  // the last tracked gaze, eye-in-head
} prev;
int eventLines = 0;
bool markHeld = false;

int source_index(char c) { return c == 'R' ? 0 : c == 'E' ? 1 : c == 'N' ? 2 : c == 'G' ? 4 : 3; }

void event(double ms, double display, const char* what, const char* detail) {
    emit("E,%.3f,%.3f,%s,%s\n", ms, display, what, detail);
    if (eventLines < kEventLogLimit) {
        ++eventLines;
        logf("gaze trace: %s at %.1f s: %s%s", what, ms / 1000, detail,
             eventLines == kEventLogLimit ? " (further events in the CSV only)" : "");
    }
}

void log_summary(const Counts& c, const char* when) {
    if (!c.frames)
        return;
    const double f = 100.0 / c.frames;
    const uint64_t n = lookups.load();
    logf("gaze trace %s: %llu frames: runtime region %.1f%%, eye gaze ext %.1f%%, runtime gaze %.1f%%, none %.1f%%, gliding back %.1f%%; "
         "losses %llu (longest %.0f ms), jumps %llu, gaze from another space %llu, stale (>%.0f ms) %llu (max age "
         "%.0f ms), dead-zone moves %llu, region misses %llu, marks %llu; thread lookups %llu (untracked %llu, "
         "backwards %llu, VIEW untracked %llu), max gap %.1f ms, max lookup %.2f ms",
         when, static_cast<unsigned long long>(c.frames), c.bySource[0] * f, c.bySource[1] * f, c.bySource[2] * f,
         c.bySource[3] * f, c.bySource[4] * f, static_cast<unsigned long long>(c.losses), c.longestLossMs,
         static_cast<unsigned long long>(c.jumps), static_cast<unsigned long long>(c.foreignSpace), kStaleMs,
         static_cast<unsigned long long>(c.stale), c.maxAgeMs, static_cast<unsigned long long>(c.holdMoves),
         static_cast<unsigned long long>(c.regionMisses), static_cast<unsigned long long>(c.marks),
         static_cast<unsigned long long>(n), static_cast<unsigned long long>(lookupsUntracked.load()),
         static_cast<unsigned long long>(lookupsBackwards.load()), static_cast<unsigned long long>(viewUntracked.load()),
         maxGapMs.load(), maxLookupMs.load());
}

void add(Counts& into, const Counts& c) {
    into.frames += c.frames;
    for (int i = 0; i < 5; ++i)
        into.bySource[i] += c.bySource[i];
    into.losses += c.losses;
    into.jumps += c.jumps;
    into.foreignSpace += c.foreignSpace;
    into.stale += c.stale;
    into.holdMoves += c.holdMoves;
    into.regionMisses += c.regionMisses;
    into.marks += c.marks;
    into.longestLossMs = std::max(into.longestLossMs, c.longestLossMs);
    into.maxAgeMs = std::max(into.maxAgeMs, c.maxAgeMs);
}

}  // namespace

bool gaze_trace_on() {
    if (!experiment.gazeTrace)
        return false;
    start_writer();
    return true;
}

void gaze_trace_lookup(char path, XrSpace base, XrTime time, XrResult result, XrSpaceLocationFlags flags,
                       const XrQuaternionf& orientation, double ms) {
    if (!gaze_trace_on())
        return;
    const auto now = TraceClock::now();
    double gap = 0;
    if (path == 'T') {
        if (lastLookup != TraceClock::time_point{})
            gap = std::chrono::duration<double, std::milli>(now - lastLookup).count();
        lastLookup = now;
        ++lookups;
        if (gap > maxGapMs.load())
            maxGapMs = gap;
        if (ms > maxLookupMs.load())
            maxLookupMs = ms;
    }
    const bool tracked = XR_SUCCEEDED(result) && (flags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                         (flags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT);
    if (path == 'T' && !tracked)
        ++lookupsUntracked;
    double yaw = 0, pitch = 0;
    angles(rotate(orientation, {0, 0, -1}), yaw, pitch);
    emit("%c,%.3f,%.3f,%08x,%d,0x%llx,%.2f,%.2f,%.3f,%.2f\n", path, now_ms(), rel_ms(time), space_id(base), result,
         static_cast<unsigned long long>(flags), yaw, pitch, ms, gap);
}

void gaze_trace_view(XrTime time, XrResult result, XrSpaceLocationFlags flags, const XrQuaternionf& orientation) {
    if (!gaze_trace_on())
        return;
    const bool tracked = XR_SUCCEEDED(result) && (flags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                         (flags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT);
    if (!tracked)
        ++viewUntracked;
    const XrVector3f d = rotate(orientation, {0, 0, -1});
    if (XR_SUCCEEDED(result) && (flags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) && d.z > 0)
        ++lookupsBackwards;  // an eye can't look behind the head: a runtime with +Z forward (AMS2-QVFR saw one, Pimax)
    double yaw = 0, pitch = 0;
    angles(d, yaw, pitch);
    emit("V,%.3f,%.3f,%d,0x%llx,%.2f,%.2f\n", now_ms(), rel_ms(time), result, static_cast<unsigned long long>(flags), yaw,
         pitch);
}

void gaze_trace_frame(GazeTraceFrame& f) {
    const double ms = now_ms(), display = rel_ms(f.time);
    const GazeNowInfo& ext = gaze_now_info();
    const bool spaceMatch = ext.resultBase == f.space;
    const double age = ext.resultTime ? (f.time - ext.resultTime) / 1e6 : -1;
    double rawYaw, rawPitch, heldYaw, heldPitch, rtYaw = 0, rtPitch = 0;
    head_angles(f.head, f.raw, rawYaw, rawPitch);
    head_angles(f.head, f.held, heldYaw, heldPitch);
    if (f.runtimeOk)
        head_angles(f.head, f.runtimeDir, rtYaw, rtPitch);
    emit("F,%.3f,%.3f,%d,%08x,%c,%d,%c,%d,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%d,%d,%.2f,%.2f,%d,%d,%.4f,%.4f,%.3f,%d,%.4f,%.4f,%.4f,"
         "%.4f,%d,%d,%.2f\n",
         ms, display, f.site, space_id(f.space), f.source, f.gazing, ext.via, ext.ok, spaceMatch, age, rawYaw, rawPitch,
         heldYaw, heldPitch, f.holdMoved, f.runtimeOk, rtYaw, rtPitch, f.regionHave, f.regionExact, f.regionTan[0][0],
         f.regionTan[0][1], f.distance, f.fromGame, f.tan[0][0], f.tan[0][1], f.tan[1][0], f.tan[1][1], f.valid[0],
         f.valid[1], f.zoneDeg);

    ++s.frames;
    ++s.bySource[source_index(f.source)];
    s.holdMoves += f.holdMoved;
    if (f.regionHave && !f.regionExact)
        ++s.regionMisses;
    char detail[400];
    // The gaze used was located in another space than this call's (the gaze thread's result is not tagged by space).
    if (f.gazing && ext.via != '-' && ext.ok && !spaceMatch) {
        ++s.foreignSpace;
        std::snprintf(detail, sizeof(detail), "the gaze used was located in space %08x, this call locates in %08x",
                      space_id(ext.resultBase), space_id(f.space));
        event(ms, display, "FOREIGN_SPACE", detail);
    }
    if (f.gazing && age >= 0) {
        s.maxAgeMs = std::max(s.maxAgeMs, age);
        if (age > kStaleMs) {
            ++s.stale;
            if (s.stale <= 5) {
                std::snprintf(detail, sizeof(detail), "the gaze used is %.1f ms older than this frame (via %c)", age, ext.via);
                event(ms, display, "STALE", detail);
            }
        }
    }
    // Lost and regained: the box goes to the fixed place (C) after kGazeHoldNs without a tracked gaze. In a quad view
    // session (R: the box in the runtime's region) the eye gaze extension's loss, which moves nothing on screen.
    const bool gazingNow = f.source == 'R' ? f.gazing : f.source != 'C';
    if (prev.have && prev.gazing && !gazingNow) {
        ++s.losses;
        prev.lostAtMs = ms;
        std::snprintf(detail, sizeof(detail),
                      "no gaze%s; the last tracked gaze %.1f right %.1f up (eye-in-head), ext via %c age %.1f ms",
                      f.source == 'R' ? " from the eye gaze extension (the box stays in the runtime's region)"
                                      : ": box to the fixed place",
                      prev.lastYaw, prev.lastPitch, ext.via, age);
        event(ms, display, "LOST", detail);
    } else if (prev.have && !prev.gazing && gazingNow && prev.lostAtMs > 0) {
        const double lost = ms - prev.lostAtMs;
        s.longestLossMs = std::max(s.longestLossMs, lost);
        std::snprintf(detail, sizeof(detail), "gaze back after %.0f ms (+0.5 s hold before the loss), at %.1f right %.1f up",
                      lost, rawYaw, rawPitch);
        event(ms, display, "REGAINED", detail);
    }
    if (prev.have && prev.source != f.source) {
        std::snprintf(detail, sizeof(detail), "%c -> %c", prev.source, f.source);
        event(ms, display, "SOURCE", detail);
    }
    if (prev.have && prev.space != f.space) {
        std::snprintf(detail, sizeof(detail), "%08x -> %08x", space_id(prev.space), space_id(f.space));
        event(ms, display, "SPACE", detail);
    }
    if (prev.have && prev.valid && f.valid[0]) {
        const float dx = f.tan[0][0] - prev.tan[0], dy = f.tan[0][1] - prev.tan[1];
        if (std::sqrt(dx * dx + dy * dy) > kJumpTan) {
            ++s.jumps;
            std::snprintf(detail, sizeof(detail),
                          "left box moved %.3f,%.3f (tangents) in one call; source %c->%c, raw gaze %.1f right %.1f up, "
                          "dead-zone moved %d, ext via %c age %.1f ms space match %d, distance %.2f m",
                          dx, dy, prev.source, f.source, rawYaw, rawPitch, f.holdMoved, ext.via, age, spaceMatch,
                          f.distance);
            event(ms, display, "JUMP", detail);
        }
    }
    // The marker (Ctrl+Alt+E): "it just happened".
    const bool mark = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                      (GetAsyncKeyState('E') & 0x8000);
    if (mark && !markHeld) {
        ++s.marks;
        std::snprintf(detail, sizeof(detail), "marker %llu (Ctrl+Alt+E)", static_cast<unsigned long long>(all.marks + s.marks));
        event(ms, display, "MARK", detail);
    }
    markHeld = mark;

    prev.have = true;
    prev.gazing = gazingNow;
    prev.source = f.source;
    prev.space = f.space;
    prev.valid = f.valid[0];
    prev.tan[0] = f.tan[0][0];
    prev.tan[1] = f.tan[0][1];
    if (gazingNow) {
        prev.lastYaw = rawYaw;
        prev.lastPitch = rawPitch;
    }
    if (s.frames >= kSummaryFrames) {
        log_summary(s, "(last 900 frames)");
        add(all, s);
        s = Counts{};
    }
}

void gaze_trace_note(const char* what, const char* detail) {
    if (!gaze_trace_on())
        return;
    emit("E,%.3f,,%s,%s\n", now_ms(), what, detail);  // any thread: not in the log (gaze.cpp logs its own)
}

void gaze_trace_session_ended() {
    if (!experiment.gazeTrace)
        return;
    add(all, s);
    s = Counts{};
    log_summary(all, "(session)");
    all = Counts{};
    prev = Prev{};
    lastLookup = {};
    Writer& w = writer();
    {
        std::lock_guard guard(w.mutex);
        w.stop = true;
    }
    w.wake.notify_all();
    if (w.thread.joinable())
        w.thread.join();
    std::lock_guard guard(w.mutex);
    if (w.file) {
        std::fclose(w.file);
        w.file = nullptr;
    }
    // The next session opens a new file.
    w.stop = w.started = w.full = false;
    w.written = 0;
    w.pending.clear();
    firstTime = 0;
}

}  // namespace simqvfr::layer
