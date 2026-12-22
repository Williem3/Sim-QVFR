// Assetto Corsa's mod, 0.9.5: phase 7's gate lines (mod_gate_logic.h), the cost's timers in both launches, the stock
// numbers of the off-test launch, and the off test's pass-through. The fence measure is in mod_fence.cpp, the resolve
// watch in mod_resolve_watch.cpp. Built with the SDK alone.
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "mod.hpp"
#include "mod_multi_view.hpp"
#include "mod_gate_internal.h"

namespace acmod {

using namespace gate_impl;

namespace {

constexpr uint64_t kCostEvery = 10;      // a frame in 10 has its eyes' scene parts timed
constexpr size_t kCostTimingsMax = 8;
constexpr uint64_t kCostGiveUp = 120;    // frames a timing is waited for
constexpr uint64_t kStockWriteEvery = 600;  // the stock numbers written again every this many frames (a launch quit hard)

uint64_t thread_time_100ns() {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u))
        return 0;
    const auto v = [](const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return v(k) + v(u);
}

std::wstring stock_path(const SqvfrHost* host) {
    const wchar_t* dir = host && host->log_dir ? host->log_dir() : L"";
    std::wstring p = dir ? dir : L"";
    if (!p.empty() && p.back() != L'\\' && p.back() != L'/')
        p += L'\\';
    const char* name = kStockFile;
    while (*name)
        p += static_cast<wchar_t>(*name++);
    return p;
}

// The stock numbers' file, whole (empty: none).
std::string read_file(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w)
        s += c < 128 ? static_cast<char>(c) : '?';
    return s;
}

}  // namespace

// ---- The off test ----

void W0::measure_stock() {
    stock_.store(true);
    started_.store(true);
    settings_.widen = false;
    settings_.checks = false;
    w1Settings_.on = false;
    w2Settings_.on = false;
    w3Settings_.on = false;
    w4Settings_.on = false;
    w5Settings_.on = false;
}

void W0::off_test_running() { offTestDue_.store(true); }  // (the render thread gives up at its next frame's end)

// ---- The cost's timers (both launches alike) ----

// The cost's timers run with ac_checks or in the off test only: a player's launch has no timing queries of the mod's.
void W0::cost_begin_frame(ID3D11DeviceContext* context) {
    if (!settings_.checks && !stock_.load())
        return;
    if (costTiming_) {
        if (!costTiming_->ended) {
            context->End(costTiming_->disjoint);
            costTiming_->ended = true;
        }
        costTiming_ = nullptr;
    }
    for (CostTiming& t : costTimings_) {
        if (!t.busy || !t.ended)
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        const HRESULT hr = context->GetData(t.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE && current_ < t.frame + kCostGiveUp)
            continue;
        uint64_t ts[4] = {};
        bool all = hr == S_OK && !dj.Disjoint && dj.Frequency;
        for (int i = 0; i < 4 && all; ++i)
            all = t.stamped[i] && context->GetData(t.ts[i], &ts[i], sizeof(ts[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (all && ts[1] >= ts[0] && ts[3] >= ts[2] && (!costWindow_.set() || t.quiet)) {
            costC_.gpuMs += static_cast<double>((ts[1] - ts[0]) + (ts[3] - ts[2])) * 1000.0 / static_cast<double>(dj.Frequency);
            ++costC_.gpuFrames;
        }
        t.busy = false;
    }
    if (current_ % kCostEvery != 0 || !device_)
        return;
    CostTiming* t = nullptr;
    for (CostTiming& x : costTimings_)
        if (!x.busy) {
            t = &x;
            break;
        }
    if (!t && costTimings_.size() < kCostTimingsMax) {
        CostTiming n;
        D3D11_QUERY_DESC dq = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, tq = {D3D11_QUERY_TIMESTAMP, 0};
        bool ok = SUCCEEDED(device_->CreateQuery(&dq, &n.disjoint));
        for (ID3D11Query*& q : n.ts)
            ok = ok && SUCCEEDED(device_->CreateQuery(&tq, &q));
        if (!ok) {
            drop(n.disjoint);
            for (ID3D11Query*& q : n.ts)
                drop(q);
            return;
        }
        costTimings_.push_back(n);
        t = &costTimings_.back();
    }
    if (!t)
        return;
    t->busy = true;
    t->ended = false;
    t->quiet = quiet_;
    t->frame = current_;
    std::memset(t->stamped, 0, sizeof(t->stamped));
    context->Begin(t->disjoint);
    costTiming_ = t;
}

void W0::cost_eye_start(ID3D11DeviceContext* context) {
    const int e = tracker_.eye();
    if (!costTiming_ || e < 0 || e > 1 || costTiming_->stamped[2 * e])
        return;
    context->End(costTiming_->ts[2 * e]);
    costTiming_->stamped[2 * e] = true;
}

void W0::cost_scene_end(ID3D11DeviceContext* context) {
    const int e = tracker_.eye();
    if (!costTiming_ || e < 0 || e > 1 || !costTiming_->stamped[2 * e] || costTiming_->stamped[2 * e + 1])
        return;
    context->End(costTiming_->ts[2 * e + 1]);
    costTiming_->stamped[2 * e + 1] = true;
}

// At a frame's end (finish_frame), the render thread's: its CPU time and the wall time since the last frame's end, for
// the frames that drew eyes.
void W0::cost_frame() {
    if (!settings_.checks && !stock_.load())
        return;
    const uint64_t cpu = thread_time_100ns();
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    // With a quiet window, its frames alone (the frame just finished was in it when quiet_ says so).
    if (costWallMark_ && cpu >= costCpuMark_ && tracker_.last().hadSpan && (!costWindow_.set() || quiet_)) {
        costC_.cpuMs += static_cast<double>(cpu - costCpuMark_) / 10000.0;
        costC_.wallMs += static_cast<double>(now.QuadPart - costWallMark_) * 1000.0 / static_cast<double>(freq.QuadPart);
        ++costC_.frames;
        costSeen_.add(counts_.sceneFrames);
        costOwn_[0] += counts_.checkMs - costOwnMark_[0];
        costOwn_[1] += w1c_.cpuMs - costOwnMark_[1];
        costOwn_[2] += w2c_.cpuMs - costOwnMark_[2];
        costOwn_[3] += w4c_.cpuMs - costOwnMark_[3];
        costSizeChanges_ += w3c_.sizeChanges - costSizeMark_;
    }
    costCpuMark_ = cpu;
    costWallMark_ = now.QuadPart;
    if (stock_.load() && costC_.frames >= costWritten_ + kStockWriteEvery)
        stock_write();
}

void W0::cost_release() {
    for (CostTiming& t : costTimings_) {
        drop(t.disjoint);
        for (ID3D11Query*& q : t.ts)
            drop(q);
    }
    costTimings_.clear();
    costTiming_ = nullptr;
}

GateCost W0::cost_now() const {
    GateCost c;
    c.frames = costC_.frames;
    c.gpuFrames = costC_.gpuFrames;
    c.valid = costC_.frames > 0;
    c.cpuMs = costC_.frames ? costC_.cpuMs / static_cast<double>(costC_.frames) : 0;
    c.fps = costC_.wallMs > 0 ? 1000.0 * static_cast<double>(costC_.frames) / costC_.wallMs : 0;
    c.gpuMs = costC_.gpuFrames ? costC_.gpuMs / static_cast<double>(costC_.gpuFrames) : 0;
    c.windowSet = costWindow_.set();
    c.windowFirst = costSeen_.first;
    c.windowLast = costSeen_.last;
    if (c.windowSet && !costSeen_.frames)
        c.windowFirst = costWindow_.first;  // (not reached)
    c.sizeChanges = costSizeChanges_;
    const double n = costC_.frames ? static_cast<double>(costC_.frames) : 1.0;
    c.frameMs = costC_.wallMs / n;
    c.observersMs = costOwn_[0] / n;
    c.doubledMs = costOwn_[1] / n;
    c.w2Ms = costOwn_[2] / n;
    c.w4Ms = costOwn_[3] / n;
    c.offeredW = offeredW_.load();
    c.offeredH = offeredH_.load();
    c.eyeW = costEyeW_ ? costEyeW_ : c.offeredW;
    c.eyeH = costEyeH_ ? costEyeH_ : c.offeredH;
    if (!stock_.load()) {
        // The eye a stock launch draws at these settings: the offered periphery over its scale of the native eye.
        if (layoutKnown_ && layout_.outer > 0) {
            c.nativeW = static_cast<uint32_t>(c.offeredW / layout_.outer + 0.5);
            c.nativeH = static_cast<uint32_t>(c.offeredH / layout_.outer + 0.5);
        }
        c.extraGpuMs = (w2c_.gpuTransferFrames ? w2c_.gpuTransfer / static_cast<double>(w2c_.gpuTransferFrames) : 0) +
                       (w4c_.gpuFrames ? w4c_.gpuMs / static_cast<double>(w4c_.gpuFrames) : 0);
        c.focusW = w3LastW_ ? w3LastW_ : room_.focusW;
        c.focusH = w3LastH_ ? w3LastH_ : room_.focusH;
    }
    return c;
}

void W0::stock_write() {
    const GateCost c = cost_now();
    costWritten_ = c.frames;
    const std::wstring path = stock_path(host_);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << stock_text(c);
    const bool ok = static_cast<bool>(out);
    log(printf_string("stock cost (session %u, the off test: the game as stock): the eyes' scene parts %.3f ms on the GPU "
                      "(%llu timed frames), the render thread %.3f ms CPU a frame, %.1f fps over %llu frames, the eye drawn "
                      "%ux%u (offered %ux%u; the native eye isn't known to a mod with QVFR off: the QVFR launch's cost "
                      "line judges it), window %s, frame %.3f ms; %s %s",
                      sessions_, c.gpuMs, static_cast<unsigned long long>(c.gpuFrames), c.cpuMs, c.fps,
                      static_cast<unsigned long long>(c.frames), c.eyeW, c.eyeH, c.offeredW, c.offeredH,
                      c.windowSet ? printf_string("%llu..%llu", static_cast<unsigned long long>(c.windowFirst),
                                                  static_cast<unsigned long long>(c.windowLast)).c_str()
                                  : "all frames",
                      c.frameMs,
                      ok ? "written to" : "NOT written to", narrow(path).c_str()));
}

// ---- The gate's lines, at the end of a session that drew ----

void W0::gate_lines() {
    const auto line = [&](const std::string& s) {
        if (host_ && host_->log)
            host_->log(SQVFR_LOG_INFO, s.c_str());
    };
    if (stock_.load()) {
        if (costC_.frames)
            stock_write();
        return;
    }
    fgen_gate_lines();  // (0.9.8: frame generation's rungs, with ac_checks and ac_framegen)
    up_gate_lines();    // (0.9.11: the upscaler's rungs, with ac_checks and ac_upscale)
    cars_gate_lines();  // (0.9.14: fg-objects, with ac_checks and ac_cars)
    if (!settings_.checks || !w2Settings_.on || !w2c_.composed)
        return;
    bool pass = false;
    if (w5Settings_.on && w1Settings_.on) {
        const W5Tally t = w5_tally();
        line(gate_backends(t, pass) + printf_string(" [session %u]", sessions_));
        line(gate_backends_control(t, pass));
        GateRefusal r;
        r.armed = w5Settings_.refuseAfter > 0;
        r.refuseAfter = w5Settings_.refuseAfter;
        r.fellBack = w1FellBack_;
        r.fellBackFrame = w5FellBackFrame_;
        r.afterDraws = w5AfterFallBack_;
        r.eyeAloneFrames = w5EyeAloneAfter_;
        line(gate_refusal(r, pass));
    }
    std::string sizes;
    line(gate_sweep(gateSweep_, pass, &sizes, sweepWanted_, sweepWhy_));
    line(sizes);
    line(mask_gate(maskT_, pass));
    line(mask_gate_control(maskT_, pass));
    line(gate_restart(sessions_, w2c_.composed, pass));
    const std::wstring path = stock_path(host_);
    const GateCost stock = stock_parse(read_file(path));
    line(gate_cost(cost_now(), stock, "read from " + narrow(path), pass));
}

}  // namespace acmod
