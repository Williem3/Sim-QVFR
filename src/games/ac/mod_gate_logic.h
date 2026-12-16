// Assetto Corsa's mod, 0.9.5: phase 7's verdict lines in the gate's convention ("ac gate <rung>: name=value ... -> PASS"
// or "-> CHECK (<what failed>)"; a control "ac gate <rung> control: ... -> FAIL as it must"), their pure parts (the tests
// run them alone). Built with the SDK alone. Logged at the end of a session that composed frames, with ac_checks 1; the
// `ac mvr: W<n>:` lines stay as they are beside them.
//
// The cost against the stock game: the off-test launch ([experiment] qvfr_off_test=1: the mod refuses QVFR at its start
// and the game draws as without Sim-QVFR, at the full offered size) measures the same timers as a QVFR launch and writes
// them to a small text file in the session log's folder (kStockFile); a QVFR launch reads it for its cost line. The
// timers, like for like in both: the GPU time of the eyes' scene parts (each eye's depth clear to its post's first draw,
// D3D11 timestamps every 10th frame: the part QVFR changes, its own extra work beside it), the render thread's CPU time
// a frame (GetThreadTimes, user and kernel, over the frames that drew eyes; the mod's observers are in both launches),
// and the frames a second.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "mod_probe_logic.h"
#include "mod_w5_logic.h"

namespace acmod {

// ---- backends ----

inline std::string gate_backends(const W5Tally& t, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    const W5Backend& n = t.b[kW5Nvidia];
    const W5Backend& i = t.b[kW5Instancing];
    if (!n.frames)
        fail("NVIDIA's multi-view rendering didn't run");
    if (!i.frames)
        fail("instancing didn't run");
    for (int k = 0; k < 2; ++k) {
        if (t.b[k].frames && t.b[k].comparePass < kW5MinComparesPerBackend)
            fail(printf_string("%s: %llu compares passed (%llu wanted)", w5_backend_name(k),
                               static_cast<unsigned long long>(t.b[k].comparePass),
                               static_cast<unsigned long long>(kW5MinComparesPerBackend)));
        if (t.b[k].compareFail)
            fail(printf_string("%s: %llu compares failed", w5_backend_name(k),
                               static_cast<unsigned long long>(t.b[k].compareFail)));
    }
    uint64_t draws = 0, again = 0;
    for (const W5Backend& b : t.b) {
        draws += b.sceneDraws;
        again += b.redrawn + b.eyeAlone;
    }
    const auto per = [](double sum, uint64_t n) { return n ? sum / static_cast<double>(n) : 0.0; };
    const bool gpu = n.gpuFrames && i.gpuFrames, cpu = n.sceneCpuFrames && i.sceneCpuFrames;
    const std::string gpuDelta = gpu ? printf_string("%.3f", per(i.gpuMs, i.gpuFrames) - per(n.gpuMs, n.gpuFrames)) : "na";
    const std::string cpuDelta =
        cpu ? printf_string("%.3f", per(i.sceneCpuMs, i.sceneCpuFrames) - per(n.sceneCpuMs, n.sceneCpuFrames)) : "na";
    const std::string ownDelta =
        n.frames && i.frames ? printf_string("%.3f", per(i.cpuMs, i.frames) - per(n.cpuMs, n.frames)) : "na";
    pass = failed.empty();
    return printf_string("ac gate backends: nvidia_ok=%llu instanced_ok=%llu redrawn=%.2f eye_alone_draws=%llu "
                         "gpu_delta_ms=%s cpu_delta_ms=%s own_cpu_delta_ms=%s nvidia_frames=%llu instanced_frames=%llu "
                         "switches=%llu (instancing minus NVIDIA's; GPU: the eyes' scene parts, CPU: the render thread over "
                         "them; redrawn: %% of scene draws drawn again or for the eye alone) -> %s",
                         static_cast<unsigned long long>(n.comparePass), static_cast<unsigned long long>(i.comparePass),
                         draws ? 100.0 * static_cast<double>(again) / static_cast<double>(draws) : 0.0,
                         static_cast<unsigned long long>(n.eyeAlone + i.eyeAlone), gpuDelta.c_str(), cpuDelta.c_str(),
                         ownDelta.c_str(), static_cast<unsigned long long>(n.frames),
                         static_cast<unsigned long long>(i.frames), static_cast<unsigned long long>(t.switches),
                         pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

// The control: the same tally with instancing's frames dropped, as if it never ran. It must CHECK.
inline std::string gate_backends_control(const W5Tally& t, bool& failedAsItMust) {
    W5Tally c = t;
    c.b[kW5Instancing] = W5Backend();
    bool pass = false;
    gate_backends(c, pass);
    failedAsItMust = !pass;
    return printf_string("ac gate backends control: instanced_ok=0 instanced_frames=0 (the same tally, instancing's "
                         "frames dropped) -> %s",
                         failedAsItMust ? "FAIL as it must" : "CHECK (it passed: the rung can't see a backend missing)");
}

// ---- refusal ----

struct GateRefusal {
    bool armed = false;          // ac_w5_refuse_after set
    uint64_t refuseAfter = 0;
    bool fellBack = false;
    uint64_t fellBackFrame = 0;
    uint64_t afterDraws = 0;     // scene draws reaching the second view by instancing after it
    uint64_t eyeAloneFrames = 0; // frames after it with a scene draw drawn for the eye alone
};
inline std::string gate_refusal(const GateRefusal& r, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    if (!r.armed)
        fail("ac_w5_refuse_after not set");
    else if (!r.fellBack)
        fail("NVIDIA's two views were never refused");
    else if (!r.afterDraws)
        fail("no scene draw reached the focus view by instancing after the refusal");
    if (r.eyeAloneFrames)
        fail(printf_string("%llu frames with a draw for the eye alone after it", static_cast<unsigned long long>(r.eyeAloneFrames)));
    pass = failed.empty();
    return printf_string("ac gate refusal: eye_alone=%llu refused_at_frame=%llu after_draws=%llu refuse_after=%llu -> %s",
                         static_cast<unsigned long long>(r.eyeAloneFrames), static_cast<unsigned long long>(r.fellBackFrame),
                         static_cast<unsigned long long>(r.afterDraws), static_cast<unsigned long long>(r.refuseAfter),
                         pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

// ---- sweep: the live focus sizes a session saw ----

struct GateSize {
    uint32_t w = 0, h = 0;
    uint64_t frames = 0, pass = 0, fail = 0;
};
struct GateSweep {
    std::vector<GateSize> sizes;
    static constexpr size_t kMax = 64;
    GateSize* at(uint32_t w, uint32_t h) {
        for (GateSize& s : sizes)
            if (s.w == w && s.h == h)
                return &s;
        if (sizes.size() >= kMax)
            return nullptr;
        sizes.push_back({w, h});
        return &sizes.back();
    }
    void frame(uint32_t w, uint32_t h) {
        if (GateSize* s = w && h ? at(w, h) : nullptr)
            ++s->frames;
    }
    void compare(uint32_t w, uint32_t h, bool ok) {
        if (GateSize* s = w && h ? at(w, h) : nullptr)
            (ok ? s->pass : s->fail) += 1;
    }
};
// `wanted`: the distinct sizes the run must compose and compare ([mod_ac] ac_sweep_sizes; 8 with the core's scripted
// sweep on, else 1).
inline std::string gate_sweep(const GateSweep& s, bool& pass, std::string* detail = nullptr, uint64_t wanted = 1,
                              const std::string& wantedWhy = std::string()) {
    uint64_t judged = 0, failed = 0, unjudged = 0;
    std::string list;
    for (const GateSize& z : s.sizes) {
        if (z.pass + z.fail) {
            ++judged;
            failed += z.fail ? 1 : 0;
        } else {
            ++unjudged;
        }
        list += printf_string("%s%ux%u %llu frames %llu/%llu", list.empty() ? "" : ", ", z.w, z.h,
                              static_cast<unsigned long long>(z.frames), static_cast<unsigned long long>(z.pass),
                              static_cast<unsigned long long>(z.pass + z.fail));
    }
    pass = judged >= std::max<uint64_t>(wanted, 1) && !failed;
    if (detail)
        *detail = "ac gate sweep sizes: " + (list.empty() ? std::string("none") : list) +
                  " (the focus view's size, its frames, its compares passed / made)";
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    return printf_string("ac gate sweep: sizes=%llu failed=%llu uncompared=%llu seen=%zu wanted=%llu -> %s", u(judged),
                         u(failed), u(unjudged), s.sizes.size(), u(wanted),
                         pass ? "PASS"
                         : failed ? printf_string("CHECK (%llu sizes with a failed compare)", u(failed)).c_str()
                         : !judged
                             ? "CHECK (no size compared: ac_checks 0, or no size held long enough)"
                             : printf_string("CHECK (%llu distinct sizes composed and compared, %llu wanted%s%s: the "
                                             "scripted sweep ([experiment] size_sweep) or the headset menu's sizes)",
                                             u(judged), u(wanted), wantedWhy.empty() ? "" : " by ",
                                             wantedWhy.c_str())
                                   .c_str());
}

// ---- restart ----

inline std::string gate_restart(uint32_t sessions, uint64_t composed, bool& pass) {
    pass = sessions >= 2 && composed > 0;
    return printf_string("ac gate restart: sessions=%u composed=%llu -> %s", sessions,
                         static_cast<unsigned long long>(composed),
                         pass ? "PASS"
                         : sessions < 2 ? "CHECK (one session in this launch: no restart seen)"
                                        : "CHECK (this session composed nothing)");
}

// ---- cost ----

struct GateCost {
    bool valid = false;
    double gpuMs = 0;    // the eyes' scene parts a frame (both eyes)
    double extraGpuMs = 0;  // QVFR only: the mod's own GPU work outside them (the snapshots, atlas, the post replayed)
    double cpuMs = 0;    // the render thread's CPU a frame
    double fps = 0;
    uint64_t frames = 0, gpuFrames = 0;
    uint32_t eyeW = 0, eyeH = 0;    // the eye as the game drew it (its scene target's size; the offered size until seen)
    uint32_t offeredW = 0, offeredH = 0;  // the eye size the layer offered the game
    uint32_t focusW = 0, focusH = 0;  // QVFR: the focus view
    // QVFR: the eye a stock launch should draw at these settings (the offered periphery over its scale of the native
    // eye, the FOV crop kept: the layout of qvfr_start); 0: not known. A stock launch can't know it (the core skips the
    // mod's start there: no layout reaches the mod).
    uint32_t nativeW = 0, nativeH = 0;
    // The quiet window the numbers come from (scene frames first..last; windowSet false: every frame), the live focus
    // size changes inside it, the frame's wall time (the frame's period on the render thread: its work and its wait
    // together; xrWaitFrame isn't visible to a mod), and the mod's own CPU a frame by part (QVFR only).
    bool windowSet = false;
    uint64_t windowFirst = 0, windowLast = 0, sizeChanges = 0;
    double frameMs = 0;
    double observersMs = 0, doubledMs = 0, w2Ms = 0, w4Ms = 0;
};

// ---- The quiet window ([mod_ac] ac_cost_window=<first scene frame>:<frames>) ----

struct CostWindow {
    uint64_t first = 0, frames = 0;  // frames 0: none (every frame counts)
    bool set() const { return frames > 0; }
    bool contains(uint64_t sceneFrame) const { return set() && sceneFrame >= first && sceneFrame < first + frames; }
};
inline constexpr uint64_t kCostWindowFirst = 1200, kCostWindowFrames = 1800;
// "first:frames" (both whole numbers, frames > 0); empty or "0": `def`; anything else: `def` too (`ok` false).
inline CostWindow cost_window(const std::string& text, const CostWindow& def, bool* ok = nullptr) {
    if (ok)
        *ok = true;
    if (text.empty())
        return def;
    if (text == "0")
        return CostWindow();
    const size_t colon = text.find(':');
    char* end = nullptr;
    const unsigned long long a = std::strtoull(text.c_str(), &end, 10);
    const bool firstOk = colon != std::string::npos && end == text.c_str() + colon;
    const unsigned long long b = firstOk ? std::strtoull(text.c_str() + colon + 1, &end, 10) : 0;
    if (!firstOk || !end || *end != '\0' || b == 0) {
        if (ok)
            *ok = false;
        return def;
    }
    return CostWindow{a, b};
}

// The window's bookkeeping: frames counted inside it, its first and last scene frame seen.
struct CostWindowSeen {
    uint64_t frames = 0, first = 0, last = 0;
    void add(uint64_t sceneFrame) {
        if (!frames)
            first = sceneFrame;
        last = sceneFrame;
        ++frames;
    }
};

inline constexpr const char* kStockFile = "ac-stock-cost.txt";
inline constexpr double kStockEyeTolerance = 0.97;  // the stock eye at least this share of the native one, each way

inline std::string stock_text(const GateCost& c) {
    return printf_string("gpu_ms=%.4f\ncpu_ms=%.4f\nfps=%.3f\nframes=%llu\ngpu_frames=%llu\neye_w=%u\neye_h=%u\n"
                         "offered_w=%u\noffered_h=%u\nwindow_first=%llu\nwindow_last=%llu\nframe_ms=%.4f\n",
                         c.gpuMs, c.cpuMs, c.fps, static_cast<unsigned long long>(c.frames),
                         static_cast<unsigned long long>(c.gpuFrames), c.eyeW, c.eyeH, c.offeredW, c.offeredH,
                         static_cast<unsigned long long>(c.windowSet ? c.windowFirst : 0),
                         static_cast<unsigned long long>(c.windowSet ? c.windowLast : 0), c.frameMs);
}
inline GateCost stock_parse(const std::string& text) {
    GateCost c;
    size_t at = 0;
    int got = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string k = line.substr(0, eq);
        const double v = std::strtod(line.c_str() + eq + 1, nullptr);
        if (k == "gpu_ms")
            c.gpuMs = v, got |= 1;
        else if (k == "cpu_ms")
            c.cpuMs = v, got |= 2;
        else if (k == "fps")
            c.fps = v, got |= 4;
        else if (k == "frames")
            c.frames = static_cast<uint64_t>(v);
        else if (k == "gpu_frames")
            c.gpuFrames = static_cast<uint64_t>(v);
        else if (k == "eye_w")
            c.eyeW = static_cast<uint32_t>(v);
        else if (k == "eye_h")
            c.eyeH = static_cast<uint32_t>(v);
        else if (k == "offered_w")
            c.offeredW = static_cast<uint32_t>(v);
        else if (k == "offered_h")
            c.offeredH = static_cast<uint32_t>(v);
        else if (k == "window_first")
            c.windowFirst = static_cast<uint64_t>(v);
        else if (k == "window_last")
            c.windowLast = static_cast<uint64_t>(v);
        else if (k == "frame_ms")
            c.frameMs = v;
    }
    c.valid = got == 7 && c.frames > 0;
    c.windowSet = c.windowLast > 0;
    return c;
}

inline std::string gate_cost(const GateCost& q, const GateCost& stock, const std::string& stockWhere, bool& pass) {
    std::string failed;
    if (!q.valid)
        failed = "no QVFR timings this session";
    if (!stock.valid)
        failed += std::string(failed.empty() ? "" : "; ") + "no stock numbers (" + stockWhere + ")";
    else if (!stock.gpuFrames)
        failed += std::string(failed.empty() ? "" : "; ") + "the stock launch timed no GPU frame";
    if (q.valid && !q.gpuFrames)
        failed += std::string(failed.empty() ? "" : "; ") + "no GPU frame timed this session";
    if (stock.valid && q.nativeW && q.nativeH &&
        (stock.eyeW < kStockEyeTolerance * q.nativeW || stock.eyeH < kStockEyeTolerance * q.nativeH))
        failed += std::string(failed.empty() ? "" : "; ") +
                  printf_string("the stock launch drew its eyes at %ux%u, under the %ux%u the headset's native eye gives at "
                                "these settings (an eye_scale under 100 in the off launch?): not the stock game's cost",
                                stock.eyeW, stock.eyeH, q.nativeW, q.nativeH);
    const auto more = [&](const std::string& why) { failed += std::string(failed.empty() ? "" : "; ") + why; };
    if (q.windowSet && !q.frames)
        more("the quiet window wasn't reached this session");
    if (q.windowSet && q.sizeChanges)
        more(printf_string("%llu live size changes inside the quiet window (the sweep or the menu): not one setting",
                           static_cast<unsigned long long>(q.sizeChanges)));
    if (q.windowSet && stock.valid &&
        (!stock.windowSet || stock.windowFirst != q.windowFirst || stock.windowLast < q.windowFirst))
        more(printf_string("the stock numbers aren't from the same frames (stock %llu..%llu, QVFR %llu..%llu)",
                           static_cast<unsigned long long>(stock.windowFirst),
                           static_cast<unsigned long long>(stock.windowLast),
                           static_cast<unsigned long long>(q.windowFirst), static_cast<unsigned long long>(q.windowLast)));
    pass = failed.empty();
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    return printf_string(
        "ac gate cost: gpu_ms=%.3f stock_gpu_ms=%.3f cpu_ms=%.3f stock_cpu_ms=%.3f fps=%.1f stock_fps=%.1f "
        "frame_ms=%.3f stock_frame_ms=%.3f extra_gpu_ms=%.3f own_observers_ms=%.3f own_doubled_ms=%.3f own_w2_ms=%.3f "
        "own_w4_ms=%.3f eye=%ux%u stock_eye=%ux%u native=%ux%u focus=%ux%u gpu_frames=%llu stock_gpu_frames=%llu "
        "window=%s stock_window=%s (gpu: the eyes' scene parts, both eyes, D3D11 timestamps; extra_gpu_ms: the mod's own "
        "work outside them, QVFR only; cpu: the render thread a frame, GetThreadTimes; frame_ms: the render thread's "
        "frame period, work and wait together: the wait in xrWaitFrame isn't visible to a mod, the core's \"views4 "
        "pacing:\" line has it; own_*: the mod's own CPU a frame by part) -> %s",
        q.gpuMs, stock.gpuMs, q.cpuMs, stock.cpuMs, q.fps, stock.fps, q.frameMs, stock.frameMs, q.extraGpuMs,
        q.observersMs, q.doubledMs, q.w2Ms, q.w4Ms, q.eyeW, q.eyeH, stock.eyeW, stock.eyeH, q.nativeW, q.nativeH,
        q.focusW, q.focusH, u(q.gpuFrames), u(stock.gpuFrames),
        q.windowSet ? printf_string("%llu..%llu", u(q.windowFirst), u(q.windowLast)).c_str() : "all",
        stock.windowSet ? printf_string("%llu..%llu", u(stock.windowFirst), u(stock.windowLast)).c_str() : "all",
        pass ? "PASS" : ("CHECK (" + failed + ")").c_str());
}

}  // namespace acmod
