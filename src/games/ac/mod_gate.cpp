// Assetto Corsa's mod, 0.9.5: phase 7's gate lines (mod_gate_logic.h), the cost's timers in both launches, the stock
// numbers of the off-test launch, and the off test's pass-through. 0.9.17: the fence measure and plain QVFR's cycle
// (ac_qvfr_ab; mod_fence_logic.h, mod_fence_draw.h), then 0.9.18's resolve watch (mod_resolve_logic.h,
// mod_resolve_draw.h), at the end of this file. Built with the SDK alone.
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

namespace acmod {

namespace {

constexpr uint64_t kCostEvery = 10;      // a frame in 10 has its eyes' scene parts timed
constexpr size_t kCostTimingsMax = 8;
constexpr uint64_t kCostGiveUp = 120;    // frames a timing is waited for
constexpr uint64_t kStockWriteEvery = 600;  // the stock numbers written again every this many frames (a launch quit hard)

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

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

// ---- 0.9.17: the fence measure and plain QVFR's cycle (ac_qvfr_ab, ini only, off by default) ----
// The measure reads eye 0's scene colour at its scene's end (its samples averaged: the resolve the post takes) with its
// multisampled depth, its focus view's scene in the room the same way, and its focus picture after W2's atlas; per tile
// flips and solid events (mod_fence_logic.h), a phase's lines at its end. The cycle switches one thing a phase
// (fence_variant) and the marker shows the phase's place in both eyes and focus pictures. Every GPU step on the fence
// pass's own deferred context, executed restoring the game's state.

namespace {

constexpr uint64_t kFenceSummaryEvery = 600;  // W0's summary period (mod_w0.cpp kSummaryEvery): its sampled frame
constexpr uint64_t kFenceCensusFrame = 600;   // the census's first line, session frames in
constexpr uint32_t kFenceEventLines = 10;
constexpr size_t kFencePendingMax = 24;  // read-backs waiting (8 frames of 3 views): more, the oldest waited for
const char* const kFenceViewName[3] = {"eye0", "eye0_focus_scene", "eye0_focus_picture"};

double fence_qpc_s(int64_t a, int64_t b) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return static_cast<double>(b - a) / static_cast<double>(f.QuadPart);
}

DXGI_FORMAT fence_read_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return f;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

bool fence_float_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT ||
           f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
           f == DXGI_FORMAT_R32G32B32A32_TYPELESS;
}

std::string fence_narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += c < 128 ? static_cast<char>(c) : '?';
    return s;
}

// The census's look at a dumped pixel shader (ac_dump_shaders writes <captures>\shaders\ps-<hash>.dxbc).
std::string fence_asm_of(const SqvfrHost* host, bool identified, uint64_t hash) {
    if (!identified) return "bytecode not known (no identity: made before the service saw the device)";
    char name[17];
    sqvfr::multi_view_shader_name(hash, name);
    const wchar_t* dir = host && host->captures_dir ? host->captures_dir() : L"";
    std::wstring path = std::wstring(dir) + L"\\shaders\\ps-";
    for (const char* c = name; *c; ++c) path += static_cast<wchar_t>(*c);
    path += L".dxbc";
    std::ifstream in(path, std::ios::binary);
    const std::string code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (code.size() < 20) return "bytecode not dumped (ac_dump_shaders=1 writes it)";
    ID3DBlob* text = nullptr;
    if (FAILED(D3DDisassemble(code.data(), code.size(), 0, nullptr, &text)) || !text)
        return "bytecode dumped but not disassembled";
    const std::string t(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
    text->Release();
    return fence_asm_text(fence_scan_asm(t));
}

}  // namespace

void W0::fence_session_start() {
    fenceOn_ = fenceCycle_ = false;
    fenceVar_ = FenceVariant();
    fencePhase_ = -1;
    fenceFrames_ = 0;
    fenceA2c_ = fenceGuardRestore_ = false;
    fencePending_.clear();
    fenceDropped_ = fenceWaited_ = 0;
    for (FenceTracker& t : fenceTrack_) t.reset();
    for (auto& phase : fenceTally_)
        for (FenceTally& t : phase) t = FenceTally();
    for (int v = 0; v < 3; ++v) {
        fenceLastQpc_[v] = 0;
        fenceLastPhase_[v] = -1;
    }
    fenceFocusMixed_.clear();
    fenceFocusMixedFrame_ = UINT64_MAX;
    fenceFocusUnmatched_ = fenceOffThread_ = 0;
    for (uint64_t& n : fenceResolves_) n = 0;
    for (FenceRec& r : fenceRec_) r = FenceRec();
    fenceFrameQpc_ = 0;
    fenceBoxKnown_ = false;
    fenceEventsSaid_ = 0;
    fenceSizeMark_ = w3c_.sizeChanges;
    fenceCensus_.clear();
    fenceCensusAt_ = -1;
    for (int e = 0; e < 2; ++e) {
        fenceResolve_[e] = nullptr;
        fenceResolveFrame_[e] = fenceMarked_[e] = UINT64_MAX;
        fenceMarkRes_[e] = nullptr;
        std::memset(fenceFocusMarkRect_[e], 0, sizeof(fenceFocusMarkRect_[e]));
    }
    fenceMarkSaid_ = fenceFocusMarkSaid_ = fenceMeasureSaid_ = false;
    fenceCaptures_ = 0;
    if (!fenceSettings_.ab) return;
    if (upSettings_.on && upSettings_.ab) {
        log(printf_string(
            "ac fence: ac_qvfr_ab 1 set aside (session %u): ac_upscale_ab 1 runs its own cycle and marker "
            "this launch",
            sessions_));
        return;
    }
    fenceOn_ = true;
    fenceCycle_ = !stock_.load() && w2Settings_.on;
    std::string phases;
    for (size_t i = 0; i < fence_list_size(fenceSettings_); ++i) {
        const int ph = fenceSettings_.list.empty() ? static_cast<int>(i) : fenceSettings_.list[i];
        const FenceVariant v = fence_variant(ph);
        phases += printf_string("%s%c %s", phases.empty() ? "" : "; ", v.letter, v.what);
    }
    const std::string marker =
        fenceSettings_.marker
            ? printf_string(
                  "on (ac_qvfr_ab_marker 1): k white squares for the k-th phase of the list, %.0f%% of the width "
                  "in from the nasal side, %.0f%% of the height up, in both eyes and both focus pictures",
                  fenceSettings_.markerX, fenceSettings_.markerY)
            : std::string("off (ac_qvfr_ab_marker 0)");
    const std::string what =
        stock_.load() ? std::string(
                            "the off test: the game as without Sim-QVFR, measured as phase stock (no switch, no "
                            "marker)")
        : fenceCycle_ ? printf_string(
                            "the cycle %s, %llu frames a phase (ac_qvfr_ab_phases, ac_qvfr_ab_frames): %s; the "
                            "marker %s",
                            fence_list_text(fenceSettings_).c_str(),
                            static_cast<unsigned long long>(fenceSettings_.frames), phases.c_str(), marker.c_str())
                      : std::string("no cycle (W2 off: no focus view): the measure alone, as phase a");
    const std::string capture =
        fenceSettings_.capture
            ? printf_string(
                  "on (ac_fence_capture 1): crops of eye 0 at the first %d large events and the frame before, "
                  "written beside the log",
                  kFenceCaptures)
            : std::string("off (ac_fence_capture 0)");
    log(printf_string(
        "ac fence: on (ac_qvfr_ab 1, session %u): %s; eye 0's scene colour measured at its scene's end (its samples "
        "averaged: the resolve the post takes)%s, in tiles of %d px: flips over the steady tiles and solid events (a "
        "see-through tile's luma variance under %.0f%% of its slow reference's while its mean moves by over %.2f, for "
        "1 "
        "to %d frames, then back), see-through tiles apart (over %.0f%% of their pixels' depth samples %.0f%% apart); "
        "capture %s",
        sessions_, what.c_str(),
        stock_.load() ? ""
                      : ", its focus view's scene in the room the same way, and its focus picture after W2's atlas",
        kFenceTile, 100.0 * kFenceVarFrac, kFenceMove, kFenceMaxLen, 100.0 * kFenceSeeShare, 100.0 * kFenceMixedRel,
        capture.c_str()));
    if (fenceSettings_.listBad)
        log("ac fence: ac_qvfr_ab_phases=" + fenceSettings_.listText + " holds no phase letter a-k: phases a-i taken");
    bool must = false;
    log(fence_control_line(must) + printf_string(" [session %u]", sessions_));
}

void W0::fence_session_end() {
    if (fenceOn_) {
        const bool here = context_ && GetCurrentThreadId() == renderThread_.load();
        if (here) {
            fence_read(context_, true);
            fence_capture_read(context_, true);
        }
        fence_phase_apply(-1);  // (phases b and g: the switch put back)
        // Every phase measured, final, and the ranking.
        for (int v = 0; v < 3; ++v) {
            std::vector<std::pair<double, std::string>> flips, events;
            for (int ph = 0; ph <= kFencePhases; ++ph) {
                const FenceTally& t = fenceTally_[ph][v];
                if (!t.frames) continue;
                bool pass = false;
                log(fence_flips_line(fence_phase_name(ph), ph == kFenceStock ? "Sim-QVFR off" : fence_variant(ph).what,
                                     kFenceViewName[v], t, pass) +
                    printf_string(" [session %u, final]", sessions_));
                flips.emplace_back(fence_flip_share(t, 1), fence_phase_name(ph));
                events.emplace_back(fence_event_rate(t, 0) + fence_event_rate(t, 1), fence_phase_name(ph));
            }
            if (flips.empty()) continue;
            std::sort(flips.begin(), flips.end());
            std::sort(events.begin(), events.end());
            std::string a, b;
            for (const auto& f : flips)
                a += printf_string("%s%s %.4f%%", a.empty() ? "" : ", ", f.second.c_str(), f.first);
            for (const auto& e : events)
                b += printf_string("%s%s %.1f", b.empty() ? "" : ", ", e.second.c_str(), e.first);
            const std::string unmatched =
                v == 2 ? printf_string(
                             ", focus pictures without their scene's mixed shares %llu, composed off the "
                             "render thread (not measured) %llu",
                             static_cast<unsigned long long>(fenceFocusUnmatched_),
                             static_cast<unsigned long long>(fenceOffThread_))
                       : std::string();
            log(
                printf_string("ac gate fence-flips summary: view=%s phases by see-through flips over the steady tiles "
                              "(fewest first): %s; by solid events per 1000 see-through tiles a minute: %s; read-backs "
                              "waited for %llu, dropped %llu%s [session %u]",
                              kFenceViewName[v], a.c_str(), b.c_str(), static_cast<unsigned long long>(fenceWaited_),
                              static_cast<unsigned long long>(fenceDropped_), unmatched.c_str(), sessions_));
        }
        fence_census_line(true);
    }
    for (FencePending& p : fencePending_) drop(p.staging);
    fencePending_.clear();
    if (fenceGuardRestore_) drop(fenceGuardBlend_);
    fenceGuardRestore_ = false;
    drop(fenceSceneSrv_);
    fenceSceneSrvOf_ = nullptr;
    for (int e = 0; e < 2; ++e) drop(fenceMarkRtv_[e]);
    for (FenceRingSlot& r : fenceRing_) {
        drop(r.colourUav);
        drop(r.mixedUav);
        drop(r.colour);
        drop(r.mixed);
        r = FenceRingSlot();
    }
    for (FenceCaptureRead& c : fenceCaptureReads_) {
        drop(c.colour);
        drop(c.mixed);
    }
    fenceCaptureReads_.clear();
    fenceDraw_.release();
    fenceOn_ = fenceCycle_ = false;
    fenceVar_ = FenceVariant();
    fencePhase_ = -1;
}

// Phases b and g: their live switches set at the phase's start and put back at its end (the value they had).
void W0::fence_phase_apply(int phase) {
    const FenceVariant was = fenceVar_;
    const FenceVariant now = phase >= 0 && phase < kFencePhases && fenceCycle_ ? fence_variant(phase) : FenceVariant();
    if (now.fixedBox && !was.fixedBox) {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        fenceSavedFollow_ = w3Follow_;
        w3Follow_ = false;
    } else if (!now.fixedBox && was.fixedBox) {
        std::lock_guard<std::mutex> guard(w2Mutex_);
        w3Follow_ = fenceSavedFollow_;
    }
    if (now.noW4 && !was.noW4) {
        fenceSavedW4_ = w4Live_.load();
        w4Live_.store(false);
    } else if (!now.noW4 && was.noW4) {
        w4Live_.store(fenceSavedW4_);
    }
    fenceVar_ = now;
}

void W0::fence_frame_begin(ID3D11DeviceContext* context) {
    if (!fenceOn_) {
        fenceVar_ = FenceVariant();
        return;
    }
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    const double interval = fenceFrameQpc_ ? 1000.0 * fence_qpc_s(fenceFrameQpc_, q.QuadPart) : 0.0;
    fenceFrameQpc_ = q.QuadPart;
    const uint64_t f = fenceFrames_++;
    const int phase = stock_.load() ? kFenceStock : fenceCycle_ ? fence_phase(f, fenceSettings_) : 0;
    if (phase != fencePhase_) {
        if (fencePhase_ >= 0) fence_lines(fencePhase_, false);  // (the phase's numbers so far, every view)
        fence_phase_apply(phase);
        const FenceVariant v = fence_variant(phase);
        const int slot = fence_slot(f, fenceSettings_);
        const std::string place =
            fenceCycle_ ? printf_string("; place %d of the list %s; the marker %d square%s%s", slot + 1,
                                        fence_list_text(fenceSettings_).c_str(), slot + 1, slot ? "s" : "",
                                        fenceSettings_.marker ? "" : " (not drawn: ac_qvfr_ab_marker 0)")
                        : std::string();
        const std::string apply =
            !fenceCycle_ ? std::string()
            : v.fixedBox ? printf_string("; ac_w3_follow off live (was %d, put back at the phase's end)",
                                         fenceSavedFollow_ ? 1 : 0)
            : v.noW4 ? printf_string("; ac_w4 off live (was %d, put back at the phase's end)", fenceSavedW4_ ? 1 : 0)
            : v.redrawAll && !w5Settings_.on ? std::string("; ac_w5 is 0 this launch: no redraw, the phase draws as a")
                                             : std::string();
        log(printf_string("ac fence ab: phase %s (%s) from session frame %llu (frame %llu, session %u)%s%s",
                          fence_phase_name(phase).c_str(),
                          phase == kFenceStock ? "Sim-QVFR off: the game as without us" : v.what,
                          static_cast<unsigned long long>(f), static_cast<unsigned long long>(current_), sessions_,
                          place.c_str(), apply.c_str()));
        fencePhase_ = phase;
    }
    {  // the frame before's resolve of eye 0's scene, counted
        const FenceRec& before = fenceRec_[(current_ + kFenceRec - 1) % kFenceRec];
        if (before.frame + 1 == current_) ++fenceResolves_[before.resolve & 3];
    }
    FenceRec& r = fenceRec_[current_ % kFenceRec];
    r = FenceRec();
    r.frame = current_;
    r.intervalMs = interval;
    r.phase = phase;
    if (w3c_.sizeChanges != fenceSizeMark_) {  // (a size change seen during the frame before)
        fenceSizeMark_ = w3c_.sizeChanges;
        FenceRec& before = fenceRec_[(current_ + kFenceRec - 1) % kFenceRec];
        if (before.frame + 1 == current_)
            before.work += before.work.empty() ? "focus size change" : ", focus size change";
    }
    fence_read(context, false);
    fence_capture_read(context, false);
    if (f == kFenceCensusFrame) fence_census_line(false);
}

// An eye's scene draw about to go on: alpha-to-coverage? Its census (eye 0), this frame's record.
void W0::fence_draw_before(ID3D11DeviceContext* context) {
    fenceA2c_ = false;
    fenceCensusAt_ = -1;
    const int e = tracker_.eye();
    if (boundKind_ != BindKind::Scene || tracker_.phase() != Phase::Scene || e < 0 || e > 1) return;
    ID3D11BlendState* bs = nullptr;
    float factor[4];
    UINT mask = 0;
    context->OMGetBlendState(&bs, factor, &mask);
    if (!bs) return;
    D3D11_BLEND_DESC bd = {};
    bs->GetDesc(&bd);
    fenceA2c_ = bd.AlphaToCoverageEnable != FALSE;
    if (fenceA2c_ && e == 0) {
        FenceRec& r = fenceRec_[current_ % kFenceRec];
        if (r.frame == current_) {
            ++r.a2c;
            if (std::find(r.masks, r.masks + r.nMasks, mask) == r.masks + r.nMasks && r.nMasks < 4)
                r.masks[r.nMasks++] = mask;
            if (std::find(r.blends, r.blends + r.nBlends, bs) == r.blends + r.nBlends && r.nBlends < 4)
                r.blends[r.nBlends++] = bs;
        }
        ID3D11PixelShader* ps = nullptr;
        context->PSGetShader(&ps, nullptr, nullptr);
        auto it =
            std::find_if(fenceCensus_.begin(), fenceCensus_.end(), [&](const FenceCensus& c) { return c.ps == ps; });
        if (it == fenceCensus_.end() && fenceCensus_.size() < kFenceCensusMax) {
            FenceCensus c;
            c.ps = ps;
            if (ps) {
                const PsInfo& i = ps_info(ps);
                c.identified = i.identified;
                c.hash = i.hash;
                c.facts = i.facts;
                c.posTwin = i.posTwin != nullptr;
                c.scaleTwin = i.scaleTwin != nullptr;
                c.msDims = i.marked;
                c.seen = i.seen;
            }
            ID3D11VertexShader* vs = nullptr;
            context->VSGetShader(&vs, nullptr, nullptr);
            if (vs) {
                const VsInfo& i = vs_info(vs);
                c.vsIdentified = i.identified;
                c.vsHash = i.hash;
                c.vsNvTwin = i.nvTwin != nullptr;
                c.vsInstTwin = i.instTwin != nullptr;
                vs->Release();
            }
            fenceCensus_.push_back(c);
            it = fenceCensus_.end() - 1;
        }
        if (it != fenceCensus_.end()) {
            ++it->draws;
            it->masks |= mask;
            fenceCensusAt_ = static_cast<int>(it - fenceCensus_.begin());
        }
        if (ps) ps->Release();
    }
    bs->Release();
}

// Right before the draw (W1's state bound): how the census's draw reaches the focus view; phase i's guard.
void W0::fence_draw_after_w1(ID3D11DeviceContext* context) {
    if (fenceCensusAt_ >= 0 && fenceCensusAt_ < static_cast<int>(fenceCensus_.size())) {
        FenceCensus& c = fenceCensus_[static_cast<size_t>(fenceCensusAt_)];
        (w1Draw_ ? c.doubled : w5Pending_.on ? c.redrawn : c.alone) += 1;
    }
    if (!fenceVar_.guard || !fenceA2c_) return;
    ID3D11BlendState* bs = nullptr;
    float factor[4];
    UINT mask = 0;
    context->OMGetBlendState(&bs, factor, &mask);
    context->OMSetBlendState(bs, factor, 0xffffffffu);
    if (mask != 0xffffffffu) {  // (put back after the draw: the game's next draws keep its own mask)
        fenceGuardRestore_ = true;
        fenceGuardBlend_ = bs;
        std::memcpy(fenceGuardFactor_, factor, sizeof(factor));
        fenceGuardMask_ = mask;
    } else if (bs) {
        bs->Release();
    }
}

void W0::fence_draw_after(ID3D11DeviceContext* context) {
    if (fenceGuardRestore_) {
        context->OMSetBlendState(fenceGuardBlend_, fenceGuardFactor_, fenceGuardMask_);
        drop(fenceGuardBlend_);
        fenceGuardRestore_ = false;
    }
    fence_post_draw_after(context);
}

ID3D11ShaderResourceView* W0::fence_scene_view() {
    if (fenceSceneSrvOf_ == sceneResource_ && fenceSceneSrv_) return fenceSceneSrv_;
    drop(fenceSceneSrv_);
    fenceSceneSrvOf_ = sceneResource_;
    auto* res = static_cast<ID3D11Resource*>(sceneResource_);
    ID3D11Texture2D* t = nullptr;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t)
        return nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    t->GetDesc(&d);
    t->Release();
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = fence_read_format(d.Format);
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (sd.Format == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count < 2 || !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
        FAILED(device_->CreateShaderResourceView(res, &sd, &fenceSceneSrv_)))
        fenceSceneSrv_ = nullptr;
    return fenceSceneSrv_;
}

// Eye 0's scene is complete (its post's first draw): the eye's and its focus view's scene measured.
void W0::fence_scene_end(ID3D11DeviceContext* context, int e) {
    if (!fenceOn_ || e != 0 || !sceneResource_) return;
    FenceRec& r = fenceRec_[current_ % kFenceRec];
    const W2Eye& g = w2Frame_[0];
    if (r.frame == current_) {
        if (!stock_.load() && g.valid) {
            const double ax = std::atan(g.centre[0]) * 57.29577951, ay = std::atan(g.centre[1]) * 57.29577951;
            r.boxDeg = fenceBoxKnown_ ? std::hypot(ax - fenceBoxLast_[0], ay - fenceBoxLast_[1]) : 0.0;
            fenceBoxLast_[0] = static_cast<float>(ax);
            fenceBoxLast_[1] = static_cast<float>(ay);
            fenceBoxKnown_ = true;
        }
        std::string w = r.work;
        const auto add = [&](const char* what) { w += (w.empty() ? "" : ", ") + std::string(what); };
        if (current_ % kFenceSummaryEvery == kFenceSummaryEvery - 2) add("W0's twins census (summary)");
        if (carsFrame_) add("cars census");
        if (carsLearn_) add("cars learning");
        if (w1OffFrame_) add("W1 A/B frame without the focus view");
        if (w1CompareFrame_) add("W1 compare");
        if (selfCheckPending_) add("self-check");
        if (!stock_.load()) add("the fixation read (every frame)");
        r.work = w;
    }
    if (!fenceDraw_.tools(device_)) {
        if (!fenceMeasureSaid_) {
            fenceMeasureSaid_ = true;
            log(printf_string(
                "ac fence: the measure's shaders or deferred context couldn't be made (session %u): nothing "
                "measured",
                sessions_));
        }
        return;
    }
    ID3D11ShaderResourceView* colour = fence_scene_view();
    ID3D11ShaderResourceView* depth = own_depth_view();
    ID3D11Texture2D* t = nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    if (SUCCEEDED(static_cast<ID3D11Resource*>(sceneResource_)
                      ->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) &&
        t) {
        t->GetDesc(&d);
        t->Release();
    }
    const uint32_t eyeW = sceneWide_.widened ? sceneWide_.askedW : d.Width,
                   eyeH = sceneWide_.widened ? sceneWide_.askedH : d.Height;
    // The depth terms: the camera's once read (frame generation's or the upscaler's), else AC's own (near 0.05 m).
    const bool termsKnown = fgenSettled_;
    const float a = termsKnown ? static_cast<float>(fgenTerms_[0]) : 1.0f,
                b = termsKnown ? static_cast<float>(fgenTerms_[1]) : -0.05f;
    if (!fenceMeasureSaid_) {
        fenceMeasureSaid_ = true;
        const std::string focus = !stock_.load() && g.valid
                                      ? printf_string("; its focus view's scene at %.0f,%.0f %.0fx%.0f in the room",
                                                      g.fv.x, g.fv.y, g.fv.w, g.fv.h)
                                      : std::string();
        log(printf_string(
            "ac fence: measure (session %u, frame %llu): eye 0's scene colour %s %ux%u of %ux%u x%u%s; its depth %s; "
            "the "
            "depth terms %.9g %.9g (%s)%s",
            sessions_, static_cast<unsigned long long>(current_), colour ? "read" : "NOT readable (no view of it)",
            eyeW, eyeH, sceneWide_.widened ? sceneWide_.w : d.Width, sceneWide_.widened ? sceneWide_.h : d.Height,
            d.SampleDesc.Count, sceneWide_.widened ? " (the eye's part of the widened target)" : " (as stock)",
            depth ? "read (the mixed shares)" : "NOT readable (no mixed shares: every tile counted with the others)", a,
            b, termsKnown ? "the camera's" : "Assetto Corsa's near 0.05 m: the camera wasn't read this launch",
            focus.c_str()));
    }
    if (!colour || !eyeW || !eyeH) return;
    const int32_t rect[4] = {0, 0, static_cast<int32_t>(eyeW), static_cast<int32_t>(eyeH)};
    int32_t excl[4] = {0, 0, 0, 0};
    const UmMarker m = fence_marker_now(g.view & 1);
    if (m.count > 0)
        for (int k = 0; k < 4; ++k) excl[k] = m.rect[k];
    // ac_fence_capture: this frame's tone-mapped pixels and mixed flags into the ring.
    ID3D11UnorderedAccessView *capC = nullptr, *capM = nullptr;
    if (fenceSettings_.capture && fenceCaptures_ < kFenceCaptures) {
        FenceRingSlot& slot = fenceRing_[current_ % kFenceRing];
        if (!slot.colour || slot.w != eyeW || slot.h != eyeH) {
            drop(slot.colourUav);
            drop(slot.mixedUav);
            drop(slot.colour);
            drop(slot.mixed);
            D3D11_TEXTURE2D_DESC cd = {
                eyeW, eyeH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS,
                0,    0};
            bool ok = SUCCEEDED(device_->CreateTexture2D(&cd, nullptr, &slot.colour)) &&
                      SUCCEEDED(device_->CreateUnorderedAccessView(slot.colour, nullptr, &slot.colourUav));
            cd.Format = DXGI_FORMAT_R8_UNORM;
            ok = ok && SUCCEEDED(device_->CreateTexture2D(&cd, nullptr, &slot.mixed)) &&
                 SUCCEEDED(device_->CreateUnorderedAccessView(slot.mixed, nullptr, &slot.mixedUav));
            slot.w = ok ? eyeW : 0;
            slot.h = ok ? eyeH : 0;
            slot.frame = UINT64_MAX;
        }
        if (slot.colourUav && slot.mixedUav && slot.w) {
            slot.frame = current_;
            capC = slot.colourUav;
            capM = slot.mixedUav;
        }
    }
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    const auto queue = [&](ID3D11Buffer* st, int view, uint32_t tw, uint32_t th) {
        if (!st) return;
        if (fencePending_.size() >= 2 * kFencePendingMax) {  // (never with the frame's pacing: the oldest given up)
            fenceDraw_.recycle(fencePending_.front().staging);
            fencePending_.erase(fencePending_.begin());
            ++fenceDropped_;
        }
        FencePending p;
        p.staging = st;
        p.frame = current_;
        p.view = view;
        p.phase = fencePhase_;
        p.tw = tw;
        p.th = th;
        p.qpc = q.QuadPart;
        fencePending_.push_back(p);
    };
    uint32_t tw = 0, th = 0;
    ID3D11Buffer* st = fenceDraw_.tiles(context, colour, true, depth, rect, excl, a, b, true, tw, th, capC, capM);
    queue(st, 0, tw, th);
    if (!stock_.load() && g.valid && g.fv.w >= 1 && g.fv.h >= 1) {
        const int32_t fr[4] = {static_cast<int32_t>(g.fv.x), static_cast<int32_t>(g.fv.y), static_cast<int32_t>(g.fv.w),
                               static_cast<int32_t>(g.fv.h)};
        const int32_t none[4] = {0, 0, 0, 0};
        st = fenceDraw_.tiles(context, colour, true, depth, fr, none, a, b, true, tw, th);
        queue(st, 1, tw, th);
    }
}

void W0::fence_resolve_seen(int e, void* dst, uint32_t format) {
    if (e == 0) {
        FenceRec& r = fenceRec_[current_ % kFenceRec];
        if (r.frame == current_) r.resolve |= 1;
    }
    if (!fenceCycle_ || e < 0 || e > 1) return;
    fenceResolve_[e] = dst;
    fenceResolveFmt_[e] = static_cast<DXGI_FORMAT>(format);
    fenceResolveFrame_[e] = current_;
}

void W0::fence_post_start(ID3D11DeviceContext* context, int e) {
    if (!fenceCycle_ || !fenceSettings_.marker || e < 0 || e > 1 || fenceMarked_[e] == current_ ||
        fenceResolveFrame_[e] != current_ || !fenceResolve_[e])
        return;
    fenceMarked_[e] = current_;
    fence_marker_into(context, e, static_cast<ID3D11Resource*>(fenceResolve_[e]), fenceResolveFmt_[e]);
}

// After a post draw: the first one writing an eye-size single-sampled float target while reading the eye's scene colour
// is its resolve (0.9.16's rule): the marker into its target; eye 0's resolve kind recorded.
void W0::fence_post_draw_after(ID3D11DeviceContext* context) {
    if (tracker_.phase() != Phase::Post) return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || fenceMarked_[e] == current_ || !sceneResource_) return;
    const bool marker = fenceCycle_ && fenceSettings_.marker;
    if (!marker && e != 0) return;
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return;
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rtv->GetDesc(&rd);
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    rtv->Release();
    bool target = false;
    if (res) {
        ID3D11Texture2D* t = nullptr;
        if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
            D3D11_TEXTURE2D_DESC td = {};
            t->GetDesc(&td);
            t->Release();
            target = td.SampleDesc.Count == 1 && td.Width == offeredW_.load() && td.Height == offeredH_.load() &&
                     fence_float_format(rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format);
        }
    }
    bool readsScene = false;
    if (target) {
        ID3D11ShaderResourceView* srvs[16] = {};
        context->PSGetShaderResources(0, 16, srvs);
        for (ID3D11ShaderResourceView*& v : srvs) {
            if (v && !readsScene) {
                ID3D11Resource* r = nullptr;
                v->GetResource(&r);
                readsScene = r == sceneResource_;
                drop(r);
            }
            drop(v);
        }
    }
    if (target && readsScene) {
        fenceMarked_[e] = current_;
        FenceRec& r = fenceRec_[current_ % kFenceRec];
        if (e == 0 && r.frame == current_) r.resolve |= 2;
        if (marker) fence_marker_into(context, e, res, rd.Format);
    }
    drop(res);
}

UmMarker W0::fence_marker_now(int view) const {
    if (!fenceCycle_ || !fenceSettings_.marker || !fenceFrames_) return UmMarker();
    const int k = fence_slot(fenceFrames_ - 1, fenceSettings_) + 1;
    return um_marker(view, static_cast<int>(offeredW_.load()), static_cast<int>(offeredH_.load()), k,
                     fenceSettings_.markerX, fenceSettings_.markerY);
}

// The marker into an eye's resolved scene colour (the post reads it next), on the fence pass's deferred context.
bool W0::fence_marker_into(ID3D11DeviceContext* context, int e, ID3D11Resource* target, DXGI_FORMAT format) {
    const UmMarker m = fence_marker_now(w2Frame_[e].view & 1);
    if (m.count <= 0 || !target) return false;
    ID3D11Texture2D* tex = nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    if (SUCCEEDED(target->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex) {
        tex->GetDesc(&td);
        tex->Release();
    }
    const DXGI_FORMAT f = fence_read_format(td.Format) != td.Format ? format : td.Format;
    const char* why = nullptr;
    if (!(td.BindFlags & D3D11_BIND_RENDER_TARGET) || td.SampleDesc.Count != 1 || fence_read_format(f) != f)
        why = "the eye's colour isn't a single-sample typed render target";
    else if (!upMeasure_.tools(device_) || !fenceDraw_.tools(device_))
        why = "the mod's shaders couldn't be made";
    if (!why && (fenceMarkRes_[e] != target || fenceMarkFmt_[e] != f || !fenceMarkRtv_[e])) {
        drop(fenceMarkRtv_[e]);
        fenceMarkRes_[e] = target;
        fenceMarkFmt_[e] = f;
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = f;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device_->CreateRenderTargetView(target, &rd, &fenceMarkRtv_[e]))) fenceMarkRtv_[e] = nullptr;
        if (!fenceMarkRtv_[e]) why = "no render target view of the eye's colour";
    }
    bool drawn = false;
    if (!why) {
        ID3D11DeviceContext* dc = fenceDraw_.deferred();
        drawn = upMeasure_.marker(dc, fenceMarkRtv_[e], td.Width, td.Height, m, 1.0f);
        ID3D11CommandList* list = nullptr;
        if (SUCCEEDED(dc->FinishCommandList(FALSE, &list)) && list) {
            context->ExecuteCommandList(list, TRUE);  // the game's state as it was
            list->Release();
        } else {
            drawn = false;
        }
        if (!drawn) why = "the draw failed";
    }
    if (!fenceMarkSaid_) {
        fenceMarkSaid_ = true;
        const std::string state = why ? printf_string("NOT drawn (%s)", why) : std::string("drawn");
        log(printf_string(
            "ac fence ab: the marker (session %u, frame %llu, eye %d): %s; %d squares of %.0f px (rim %.0f "
            "px) at %.0f,%.0f of the eye's %ux%u, white 1.0 linear (the post tone-maps it); the eye's "
            "measure leaves its rectangle out",
            sessions_, static_cast<unsigned long long>(current_), e, state.c_str(), m.count, m.size, m.rim, m.x0, m.y0,
            td.Width, td.Height));
    }
    return drawn;
}

// Inside W2's atlas list (`d` its deferred context): the marker mapped into focus picture `v` (tracker eye `e`).
void W0::fence_focus_marker(ID3D11DeviceContext* d, int v, int e, uint32_t fw, uint32_t fh) {
    if (v < 0 || v > 1) return;
    std::memset(fenceFocusMarkRect_[v], 0, sizeof(fenceFocusMarkRect_[v]));
    if (!fenceCycle_ || !fenceSettings_.marker || e < 0 || e > 1) return;
    const W2Eye& g = w2Snap_[e].g;
    UmMarker m = fence_marker_now(v);
    if (m.count <= 0 || g.f.w <= 0 || g.f.h <= 0 || !fw || !fh) return;
    const float sx = static_cast<float>(fw) / g.f.w, sy = static_cast<float>(fh) / g.f.h;
    m.x0 = (m.x0 - g.f.x) * sx;
    m.y0 = (m.y0 - g.f.y) * sy;
    m.size *= sx;
    m.gap *= sx;
    m.rim = (std::max)(1.0f, m.rim * sx);
    const float row = m.count * m.size + (m.count - 1) * m.gap;
    if (m.x0 + row < 0 || m.y0 + m.size < 0 || m.x0 >= fw || m.y0 >= fh) return;  // (the box doesn't cover it)
    if (!w2FocusFinal_[v].rtv || !upMeasure_.tools(device_)) return;
    const bool drawn = upMeasure_.marker(d, w2FocusFinal_[v].rtv, fw, fh, m, 1.0f);
    fenceFocusMarkRect_[v][0] = static_cast<int32_t>(std::floor(m.x0)) - 2;
    fenceFocusMarkRect_[v][1] = static_cast<int32_t>(std::floor(m.y0)) - 2;
    fenceFocusMarkRect_[v][2] = static_cast<int32_t>(row) + 4;
    fenceFocusMarkRect_[v][3] = static_cast<int32_t>(m.size) + 4;
    if (!fenceFocusMarkSaid_) {
        fenceFocusMarkSaid_ = true;
        log(printf_string(
            "ac fence ab: the marker in focus picture %d (session %u, frame %llu): %s at %.0f,%.0f of its "
            "%ux%u (the box covers the eye's marker there)",
            v, sessions_, static_cast<unsigned long long>(current_), drawn ? "drawn" : "NOT drawn", m.x0, m.y0, fw,
            fh));
    }
}

// After W2's atlas list ran: eye 0's focus picture (view `v`, the scene of `frame`) measured.
void W0::fence_focus_final(ID3D11DeviceContext* context, int v, uint64_t frame) {
    if (!fenceOn_ || stock_.load() || v < 0 || v > 1 || !w2FocusFinal_[v].srv || !fenceDraw_.tools(device_)) return;
    if (GetCurrentThreadId() != renderThread_.load()) {  // (the queue is the render thread's: not measured, counted)
        ++fenceOffThread_;
        return;
    }
    const int32_t rect[4] = {0, 0, static_cast<int32_t>(w2FocusFinal_[v].w), static_cast<int32_t>(w2FocusFinal_[v].h)};
    uint32_t tw = 0, th = 0;
    ID3D11Buffer* st = fenceDraw_.tiles(context, w2FocusFinal_[v].srv, false, nullptr, rect, fenceFocusMarkRect_[v], 0,
                                        0, false, tw, th);
    if (!st) return;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    if (fencePending_.size() >= 2 * kFencePendingMax) {
        fenceDraw_.recycle(fencePending_.front().staging);
        fencePending_.erase(fencePending_.begin());
        ++fenceDropped_;
    }
    FencePending p;
    p.staging = st;
    p.frame = frame;
    p.view = 2;
    p.phase = fencePhase_;
    p.tw = tw;
    p.th = th;
    p.qpc = q.QuadPart;
    fencePending_.push_back(p);
}

// The read-backs in the order they were made (never waited for but at the session's end): into their phase's tally.
void W0::fence_read(ID3D11DeviceContext* context, bool wait) {
    while (!fencePending_.empty()) {
        FencePending& p = fencePending_.front();
        // (the GPU more than the queue's frames behind, as a frame-unpaced test runs: the oldest waited for, counted)
        const bool force = !wait && fencePending_.size() > kFencePendingMax;
        if (!wait && !force && current_ < p.frame + 2) return;
        std::vector<FenceTile> tiles;
        if (force) ++fenceWaited_;
        if (!FenceDraw::read(context, p.staging, p.tw, p.th, tiles, wait || force)) {
            if (current_ < p.frame + 60) return;
            ++fenceDropped_;
            fenceDraw_.recycle(p.staging);
            fencePending_.erase(fencePending_.begin());
            continue;
        }
        const FencePending done = p;
        fenceDraw_.recycle(p.staging);
        fencePending_.erase(fencePending_.begin());
        const int v = done.view;
        if (v == 1) {
            fenceFocusMixed_ = tiles;
            fenceFocusMixedFrame_ = done.frame;
        } else if (v == 2) {
            // The focus picture's see-through tiles: its scene's mixed shares (the same pixels at the same size).
            const bool match = fenceFocusMixedFrame_ == done.frame && fenceFocusMixed_.size() == tiles.size();
            for (size_t k = 0; k < tiles.size(); ++k) tiles[k].mixed = match ? fenceFocusMixed_[k].mixed : 0.0f;
            fenceFocusUnmatched_ += match ? 0 : 1;
        }
        if (done.phase < 0 || done.phase > kFencePhases) continue;
        if (fenceLastPhase_[v] != done.phase) fenceTrack_[v].reset();  // (a phase's first frames build its references)
        const double dt = fenceLastPhase_[v] == done.phase && fenceLastQpc_[v] && done.qpc > fenceLastQpc_[v]
                              ? fence_qpc_s(fenceLastQpc_[v], done.qpc)
                              : 0.0;
        fenceLastQpc_[v] = done.qpc;
        fenceLastPhase_[v] = done.phase;
        FenceTally& t = fenceTally_[done.phase][v];
        const FenceStep s = fenceTrack_[v].step(tiles, done.frame, t.flips, t.ev);
        ++t.frames;
        t.seconds += dt <= 0.25 ? dt : 0.0;
        if (s.large && fenceEventsSaid_ < kFenceEventLines) fence_event_line(v, done.frame, s, done.tw);
        if (s.large && v == 0 && fenceSettings_.capture && fenceCaptures_ < kFenceCaptures)
            fence_capture_take(context, done.frame, s, done.tw);
    }
}

void W0::fence_event_line(int view, uint64_t frame, const FenceStep& s, uint32_t tw) {
    (void)tw;
    ++fenceEventsSaid_;
    const FenceRec& r = fenceRec_[frame % kFenceRec];
    const FenceRec& b = fenceRec_[(frame + kFenceRec - 1) % kFenceRec];
    const bool known = r.frame == frame, beforeKnown = b.frame + 1 == frame;
    std::string masks, blends;
    for (uint32_t i = 0; known && i < r.nMasks; ++i)
        masks += printf_string("%s0x%08x", masks.empty() ? "" : " ", r.masks[i]);
    for (uint32_t i = 0; known && i < r.nBlends; ++i)
        blends += printf_string("%s%p", blends.empty() ? "" : " ", r.blends[i]);
    const int ph = known ? r.phase : fencePhase_;
    const std::string a2c = known ? std::to_string(r.a2c) : std::string("?"),
                      a2cBefore = beforeKnown ? std::to_string(b.a2c) : std::string("?");
    static const char* const kResolve[4] = {"not seen", "ResolveSubresource", "a draw", "both"};
    const char* resolveNow = known ? kResolve[r.resolve & 3] : "?";
    const char* resolveBefore = beforeKnown ? kResolve[b.resolve & 3] : "?";
    log(printf_string(
        "ac fence event: frame %llu, view %s, tiles %d of %d see-through went flat at once (%d with the depth still "
        "see-through), colour in %.3f,%.3f,%.3f out %.3f,%.3f,%.3f, the box moved %.2f deg that frame, frame interval "
        "%.1f ms, phase %s (%s), the mod's periodic work that frame: %s; eye 0's alpha-to-coverage draws that frame %s "
        "(the frame before %s), sample masks seen %s, blend state objects seen %s; eye 0's scene resolved by %s (the "
        "frame before by %s) [session %u, event %u of the first %u]",
        static_cast<unsigned long long>(frame), kFenceViewName[view], s.started, s.see, s.startedKept, s.inMean[0],
        s.inMean[1], s.inMean[2], s.outMean[0], s.outMean[1], s.outMean[2], known ? r.boxDeg : 0.0,
        known ? r.intervalMs : 0.0, ph >= 0 ? fence_phase_name(ph).c_str() : "?",
        ph == kFenceStock ? "Sim-QVFR off"
        : ph >= 0         ? fence_variant(ph).what
                          : "?",
        !known           ? "not recorded (the frame's record was overwritten)"
        : r.work.empty() ? "none"
                         : r.work.c_str(),
        a2c.c_str(), a2cBefore.c_str(), masks.empty() ? "none" : masks.c_str(),
        blends.empty() ? "none" : blends.c_str(), resolveNow, resolveBefore, sessions_, fenceEventsSaid_,
        kFenceEventLines));
}

// ac_fence_capture: the crops around the tiles that went flat, of the event's frame and the frame before, copied now
// out of the ring into staging textures (written to files once read back).
void W0::fence_capture_take(ID3D11DeviceContext* context, uint64_t frame, const FenceStep& s, uint32_t tw) {
    const FenceRingSlot& now = fenceRing_[frame % kFenceRing];
    const FenceRingSlot& before = fenceRing_[(frame + kFenceRing - 1) % kFenceRing];
    const int index = ++fenceCaptures_;
    if (now.frame != frame || before.frame + 1 != frame || !now.colour || !before.colour) {
        log(printf_string(
            "ac fence capture %d (frame %llu): NOT captured: the ring of %d frames no longer holds it and "
            "the frame before (its read-back came %llu frames late)",
            index, static_cast<unsigned long long>(frame), kFenceRing,
            static_cast<unsigned long long>(current_ - frame)));
        return;
    }
    int32_t rect[4];
    fence_crop(s.tiles, static_cast<int>(tw), static_cast<int>(now.w), static_cast<int>(now.h), kFenceCropMax, rect);
    for (const FenceRingSlot* slot : {&before, &now}) {
        FenceCaptureRead c;
        D3D11_TEXTURE2D_DESC sd = {static_cast<UINT>(rect[2]),
                                   static_cast<UINT>(rect[3]),
                                   1,
                                   1,
                                   DXGI_FORMAT_R8G8B8A8_UNORM,
                                   {1, 0},
                                   D3D11_USAGE_STAGING,
                                   0,
                                   D3D11_CPU_ACCESS_READ,
                                   0};
        bool ok = SUCCEEDED(device_->CreateTexture2D(&sd, nullptr, &c.colour));
        sd.Format = DXGI_FORMAT_R8_UNORM;
        ok = ok && SUCCEEDED(device_->CreateTexture2D(&sd, nullptr, &c.mixed));
        if (!ok) {
            drop(c.colour);
            drop(c.mixed);
            continue;
        }
        const D3D11_BOX box = {static_cast<UINT>(rect[0]),           static_cast<UINT>(rect[1]),           0,
                               static_cast<UINT>(rect[0] + rect[2]), static_cast<UINT>(rect[1] + rect[3]), 1};
        context->CopySubresourceRegion(c.colour, 0, 0, 0, 0, slot->colour, 0, &box);
        context->CopySubresourceRegion(c.mixed, 0, 0, 0, 0, slot->mixed, 0, &box);
        c.frame = slot->frame;
        c.eventFrame = frame;
        std::memcpy(c.rect, rect, sizeof(rect));
        c.index = index;
        fenceCaptureReads_.push_back(c);
    }
}

void W0::fence_capture_read(ID3D11DeviceContext* context, bool wait) {
    for (auto it = fenceCaptureReads_.begin(); it != fenceCaptureReads_.end();) {
        D3D11_MAPPED_SUBRESOURCE mc = {}, mm = {};
        const UINT flags = wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT;
        const HRESULT hc = context->Map(it->colour, 0, D3D11_MAP_READ, flags, &mc);
        if (hc == DXGI_ERROR_WAS_STILL_DRAWING) {
            ++it;
            continue;
        }
        const HRESULT hm = SUCCEEDED(hc) ? context->Map(it->mixed, 0, D3D11_MAP_READ, 0, &mm) : E_FAIL;
        std::string said = "NOT written (the read-back failed)";
        if (SUCCEEDED(hc) && SUCCEEDED(hm)) {
            if (fenceCaptureDir_.empty()) {
                SYSTEMTIME t;
                GetLocalTime(&t);
                wchar_t name[64];
                std::swprintf(name, 64, L"\\ac-fence-capture-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay,
                              t.wHour, t.wMinute, t.wSecond);
                fenceCaptureDir_ = std::wstring(host_ && host_->log_dir ? host_->log_dir() : L".") + name;
                CreateDirectoryW(fenceCaptureDir_.c_str(), nullptr);
            }
            const std::wstring stem = fenceCaptureDir_ + L"\\s" + std::to_wstring(sessions_) + L"-e" +
                                      std::to_wstring(it->index) + L"-frame" + std::to_wstring(it->frame);
            const uint32_t w = static_cast<uint32_t>(it->rect[2]), h = static_cast<uint32_t>(it->rect[3]);
            std::ofstream pc(stem + L"-colour.ppm", std::ios::binary), pm(stem + L"-mixed.pgm", std::ios::binary);
            pc << "P6\n" << w << " " << h << "\n255\n";
            pm << "P5\n" << w << " " << h << "\n255\n";
            for (uint32_t y = 0; y < h; ++y) {
                const auto* rc = static_cast<const uint8_t*>(mc.pData) + static_cast<size_t>(y) * mc.RowPitch;
                const auto* rm = static_cast<const uint8_t*>(mm.pData) + static_cast<size_t>(y) * mm.RowPitch;
                for (uint32_t x = 0; x < w; ++x) pc.write(reinterpret_cast<const char*>(rc + x * 4), 3);
                pm.write(reinterpret_cast<const char*>(rm), w);
            }
            said = pc.good() && pm.good() ? "written to " + fence_narrow(stem) + "-colour.ppm and -mixed.pgm"
                                          : "NOT written (" + fence_narrow(stem) + ": the files couldn't be written)";
        }
        if (SUCCEEDED(hc)) context->Unmap(it->colour, 0);
        if (SUCCEEDED(hm)) context->Unmap(it->mixed, 0);
        log(
            printf_string("ac fence capture %d (event frame %llu): %s frame %llu, eye 0 at %d,%d %dx%d (its colour "
                          "tone-mapped x / (1 + Y), its mixed pixels white) %s",
                          it->index, static_cast<unsigned long long>(it->eventFrame),
                          it->frame == it->eventFrame ? "the event's" : "the frame before's",
                          static_cast<unsigned long long>(it->frame), it->rect[0], it->rect[1], it->rect[2],
                          it->rect[3], said.c_str()));
        drop(it->colour);
        drop(it->mixed);
        it = fenceCaptureReads_.erase(it);
    }
}

// A phase's lines (each view measured) at its end: the numbers so far (the session's end gives the final ones).
void W0::fence_lines(int phase, bool final) {
    if (phase < 0 || phase > kFencePhases) return;
    for (int v = 0; v < 3; ++v) {
        const FenceTally& t = fenceTally_[phase][v];
        if (!t.frames) continue;
        bool pass = false;
        log(fence_flips_line(fence_phase_name(phase), phase == kFenceStock ? "Sim-QVFR off" : fence_variant(phase).what,
                             kFenceViewName[v], t, pass) +
            printf_string(" [session %u, %s]", sessions_, final ? "final" : "so far"));
    }
}

void W0::fence_census_line(bool final) {
    if (fenceCensus_.empty()) {
        log(printf_string("ac fence census (session %u%s): no alpha-to-coverage draw seen in eye 0's scene", sessions_,
                          final ? ", final" : ""));
        return;
    }
    uint64_t draws = 0;
    for (FenceCensus& c : fenceCensus_) {
        draws += c.draws;
        if (c.asmText.empty()) c.asmText = fence_asm_of(host_, c.identified, c.hash);
        char ps[17] = "?", vs[17] = "?";
        if (c.identified) sqvfr::multi_view_shader_name(c.hash, ps);
        if (c.vsIdentified) sqvfr::multi_view_shader_name(c.vsHash, vs);
        std::string facts = "facts not known";
        if (c.identified && (c.facts & sqvfr::kMultiViewFactExamined)) {
            facts.clear();
            const auto add = [&](uint32_t bit, const char* name) {
                if (c.facts & bit) facts += (facts.empty() ? "" : ", ") + std::string(name);
            };
            add(sqvfr::kMultiViewFactSample, "sample/gather");
            add(sqvfr::kMultiViewFactPosition, "SV_Position");
            add(sqvfr::kMultiViewFactLoad, "ld");
            add(sqvfr::kMultiViewFactLoadMs, "ld2dms");
            add(sqvfr::kMultiViewFactResinfo, "resinfo");
            if (facts.empty()) facts = "none of note";
        }
        log(printf_string(
            "ac fence census (session %u%s): alpha-to-coverage pixel shader %s [%s]: %llu draws (doubled %llu, redrawn "
            "%llu, eye alone %llu), sample masks OR 0x%08x; its pixel-position twin %s, sample-scale twin %s (bound "
            "only "
            "to full-screen side passes: never on a scene draw), MS-dims mark %s, seen made %s; its vertex shader %s "
            "(NVIDIA twin %s, instanced twin %s); bytecode: %s",
            sessions_, final ? ", final" : "", ps, facts.c_str(), static_cast<unsigned long long>(c.draws),
            static_cast<unsigned long long>(c.doubled), static_cast<unsigned long long>(c.redrawn),
            static_cast<unsigned long long>(c.alone), c.masks,
            c.posTwin ? "yes (bound for the focus view's pixels)" : "none", c.scaleTwin ? "exists" : "none",
            c.msDims ? "yes" : "no", c.seen ? "yes" : "NO", vs, c.vsNvTwin ? "yes" : "no", c.vsInstTwin ? "yes" : "no",
            c.asmText.c_str()));
    }
    log(printf_string(
        "ac fence census (session %u%s): %zu alpha-to-coverage pixel shaders in eye 0's scene%s, %llu "
        "draws since the session's start; eye 0's scene resolved by ResolveSubresource in %llu frames, "
        "by a draw in %llu, both %llu, neither seen %llu",
        sessions_, final ? ", final" : "", fenceCensus_.size(),
        fenceCensus_.size() >= kFenceCensusMax ? " (the census full: more not listed)" : "",
        static_cast<unsigned long long>(draws), static_cast<unsigned long long>(fenceResolves_[1]),
        static_cast<unsigned long long>(fenceResolves_[2]), static_cast<unsigned long long>(fenceResolves_[3]),
        static_cast<unsigned long long>(fenceResolves_[0])));
}

}  // namespace acmod

// ---- 0.9.18: the resolve watch, its diff measure and capture, and its trial (phases j and k of ac_qvfr_ab's cycle;
// ac_resolve_watch, ac_resolve_capture, ini only, off by default). mod_resolve_logic.h says what each is for.
//
// The frame, on the game's render thread:
//  - each eye's scene draw resets the eye's list of device calls of note (the window ends at its resolve);
//  - the eye's resolve: the first post draw writing an eye-size single-sampled float target while reading the eye's
//    multisampled scene colour (0.9.16's rule, as the fence census), or the game's ResolveSubresource of that colour;
//  - at the eye's end (eye 0: eye 1's depth clear; eye 1: the frame's end) its final picture's luma into a ring of three,
//    the frame before measured against its neighbours, a watched eye-frame said, captured;
//  - phase j: a ResolveSubresource of the scene colour done with the game's resolve pixel shader as last recorded, W4
//    seeded with that pass (the focus picture replayed as in an ordinary frame); phase k: after each resolve draw the
//    eye's part replaced by the box average (W0's own), W4 seeded with the box resolve.
namespace acmod {

namespace {

constexpr uint64_t kResolveSummaryEvery = 600;  // W0's summary period (mod_w0.cpp kSummaryEvery)
constexpr uint64_t kResolveSampledFrames = 3;   // W0's census frames at a session's start (mod_w0.cpp kSampledFrames)
constexpr uint64_t kResolveDiffWait = 24;       // frames after a watched one before its diff line (its neighbours in)
constexpr uint64_t kResolveReadGiveUp = 120;    // a read-back not back after this many frames is dropped
constexpr size_t kResolveDiffsKept = 256;       // measured frames kept per eye
constexpr uint64_t kResolveCropAfter = 6;       // frames after a capture's frame before its crops are saved

double resolve_qpc_s(int64_t from, int64_t to) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return static_cast<double>(to - from) / static_cast<double>(f.QuadPart);
}

// A typed view of an 8-bit or float final (a typeless one read as UNORM: its stored values).
DXGI_FORMAT resolve_view_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:
            return f;
    }
}

// A float target (the resolve draw's: 0.9.16's rule, as mod_gate.cpp's).
bool resolve_float_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT ||
           f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
           f == DXGI_FORMAT_R32G32B32A32_TYPELESS;
}

bool resolve_tex_desc(void* resource, D3D11_TEXTURE2D_DESC& d) {
    auto* r = static_cast<ID3D11Resource*>(resource);
    ID3D11Texture2D* t = nullptr;
    if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t) return false;
    t->GetDesc(&d);
    t->Release();
    return true;
}

std::wstring resolve_wide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

}  // namespace

// ---- The session ----

void W0::resolve_session_start() {
    resolveOn_ = false;
    for (ResolveFrame& f : resolveRec_) f = ResolveFrame();
    resolveSession_ = ResolveSession();
    for (int e = 0; e < 2; ++e) {
        resolveLast_[e] = UINT64_MAX;
        resolveLastQpc_[e] = 0;
        resolvePostStarted_[e] = false;
        resolveFinal_[e] = nullptr;
        resolveSeed_[e] = ResolveSeed();
        resolveDiffs_[e].clear();
        resolveGame_[e].drop_refs();
        resolveGameVs_[e] = 0;
    }
    resolveTrial_[0] = resolveTrial_[1] = ResolveTrialCounts();
    resolveWaiting_.clear();
    resolveMeasured_ = resolveApart_ = resolveControlJudged_ = resolveControlApart_ = 0;
    resolveCaptures_ = 0;
    resolveCapStopped_ = false;
    resolveCapStamp_.clear();
    resolveLumaSaid_ = false;
    resolveFrameQpc_ = 0;
    resolvePhase_ = -1;
    resolvePhaseSwitch_ = UINT64_MAX;
    resolveCapWork_ = UINT64_MAX;
    resolveSizeMark_ = w3c_.sizeChanges;
    resolveSessionQpc_ = 0;
    const auto named = [&](int phase) {
        return fenceCycle_ &&
               std::find(fenceSettings_.list.begin(), fenceSettings_.list.end(), phase) != fenceSettings_.list.end();
    };
    resolveTrialJ_ = named(9);
    resolveTrialK_ = named(10);
    resolveOn_ = resolveSettings_.watch || resolveTrialJ_ || resolveTrialK_;
    if (!resolveOn_) return;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    resolveSessionQpc_ = q.QuadPart;
    const std::string trial =
        resolveTrialJ_ || resolveTrialK_
            ? printf_string(
                  "phase%s %s of ac_qvfr_ab's cycle (j: a ResolveSubresource of an eye's scene done with the "
                  "game's own resolve draw as last seen, W4 seeded with it; k: every resolve replaced by the "
                  "box average, W4 seeded with the box)",
                  resolveTrialJ_ && resolveTrialK_ ? "s" : "",
                  resolveTrialJ_ && resolveTrialK_ ? "j and k"
                  : resolveTrialJ_                 ? "j"
                                                   : "k")
            : std::string("no trial phase in ac_qvfr_ab's cycle (name j or k in ac_qvfr_ab_phases)");
    log(printf_string(
        "ac resolve: on (session %u, %s): the watch %s; the capture %s; %s; device calls watched between an eye's last "
        "scene draw and its resolve: Map, UpdateSubresource, ClearState, the copies, the clears, Dispatch, other draws "
        "(queries, GetData, Flush, SetPredication and GenerateMips have no observer in the core: not seen)",
        sessions_, stock_.load() ? "the off test: the game as stock" : "a QVFR launch",
        resolveSettings_.watch
            ? "on (ac_resolve_watch 1: a line per eye-frame not resolved by the resolve draw, at most "
              "200 a session, its diff measure, the session's line)"
            : "off (ac_resolve_watch 0: the trial's counts only)",
        resolveSettings_.capture
            ? printf_string("on (ac_resolve_capture 1: the first %d such frames' final eye pictures, the frame before, "
                            "the frame and the frame after, and two %dx%d crops, PNGs in the captures folder, at most "
                            "%llu MB a session)",
                            kResolveCaptures, kResolveCrop, kResolveCrop,
                            static_cast<unsigned long long>(kResolveCaptureBytes >> 20))
                  .c_str()
            : "off (ac_resolve_capture 0)",
        trial.c_str()));
}

void W0::resolve_session_end() {
    if (resolveOn_) {
        const bool here = context_ && GetCurrentThreadId() == renderThread_.load();
        if (here) resolve_read(context_, true);
        resolve_diff_lines(true);
        const unsigned s = sessions_;
        if (resolveSettings_.watch) {
            const ResolveSession& ss = resolveSession_;
            size_t rs = 0, neither = 0;
            for (const ResolveEvent& e : ss.events) (e.by & kResolveByRs ? rs : neither) += 1;
            const ResolveGaps g = resolve_gaps(ss.events);
            const ResolvePeriod periods[] = {{kResolveSummaryEvery, "W0's summary and census"},
                                             {w1Settings_.compareEvery, "W1's and W3's compares"},
                                             {30, "W4's replay checks while a chain is unproven"},
                                             {20, "W1's A/B frames"}};
            std::string per;
            bool anyUp = false;
            for (const ResolvePeriod& p : periods) {
                bool up = false;
                per += (per.empty() ? "" : "; ") + resolve_period_text(ss.events, p, up);
                anyUp = anyUp || up;
            }
            bool workUp = false;
            const std::string work = resolve_work_shares(ss, workUp);
            log(printf_string(
                "ac resolve: session %u: %zu eye-frames not resolved by the resolve draw (by ResolveSubresource %zu, "
                "neither %zu) of %llu eye-frames with a scene drawn; in %zu distinct frames, %zu of them in both eyes; "
                "gaps between them: median %.0f frames (%.2f s), shortest %.0f frames (%.2f s); the mod's periods "
                "tested: %s; the mod's periodic work: %s -> %s; watch lines said %llu, not said (past %u) %llu",
                s, ss.events.size(), rs, neither, static_cast<unsigned long long>(ss.frames), g.frames, g.both,
                g.medianFrames, g.medianS, g.shortestFrames, g.shortestS, per.c_str(), work.c_str(),
                anyUp || workUp ? "they LINE UP with the mod's periodic work (named above)"
                                : "they line up with none of it",
                static_cast<unsigned long long>(ss.lines), kResolveLinesMax,
                static_cast<unsigned long long>(ss.notSaid)));
            bool pass = false, fails = false;
            log(resolve_gate_line(ss.events.size(), resolveMeasured_, resolveApart_, s, pass));
            log(resolve_gate_control_line(resolveControlJudged_, resolveControlApart_, s, fails));
        }
        if (resolveTrialJ_) log(resolve_trial_line('j', resolveTrial_[0], s, true));
        if (resolveTrialK_) log(resolve_trial_line('k', resolveTrial_[1], s, true));
        if (resolveCap_.eye >= 0)
            log(printf_string(
                "ac resolve capture %d (scene frame %llu, eye %d): not finished at the session's end (its "
                "crops not written)",
                resolveCap_.index, static_cast<unsigned long long>(resolveCap_.frame), resolveCap_.eye));
    }
    for (ResolvePending& p : resolvePending_) resolve_drop(p.staging);
    resolvePending_.clear();
    resolve_cap_drop();
    for (int e = 0; e < 2; ++e) {
        for (ResolveLuma& l : resolveLuma_[e]) {
            resolve_drop(l.srv);
            resolve_drop(l.rtv);
            resolve_drop(l.tex);
            l = ResolveLuma();
        }
        resolve_drop(resolveFinalSrv_[e]);
        resolve_drop(resolveFinalCopy_[e]);
        resolveFinalSrvOf_[e] = nullptr;
        resolve_drop(resolvePrev_[e]);
        resolvePrevFrame_[e] = UINT64_MAX;
        resolve_drop(resolveDstRtv_[e]);
        resolveDstOf_[e] = nullptr;
        resolveGame_[e].release();
    }
    resolveDraw_.release();
    resolveOn_ = false;
}

// ---- The frame ----

void W0::resolve_frame_begin(ID3D11DeviceContext* context) {
    if (!resolveOn_) return;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    const double interval = resolveFrameQpc_ ? 1000.0 * resolve_qpc_s(resolveFrameQpc_, q.QuadPart) : 0.0;
    resolveFrameQpc_ = q.QuadPart;
    if (fencePhase_ != resolvePhase_) {
        // (the trial's counts so far as a phase ends; the switch flagged as the mod's own work)
        if (resolvePhase_ == 9 && resolveTrialJ_) log(resolve_trial_line('j', resolveTrial_[0], sessions_, false));
        if (resolvePhase_ == 10 && resolveTrialK_) log(resolve_trial_line('k', resolveTrial_[1], sessions_, false));
        if (resolvePhase_ >= 0) resolvePhaseSwitch_ = current_;
        resolvePhase_ = fencePhase_;
    }
    resolve_read(context, false);
    resolve_diff_lines(false);
    ResolveFrame& f = resolveRec_[current_ % kResolveRec];
    f = ResolveFrame();
    f.frame = current_;
    f.intervalMs = interval;
    f.qpc = q.QuadPart;
    f.phase = fencePhase_;
    for (int e = 0; e < 2; ++e) {
        f.eye[e].reset(current_);
        resolvePostStarted_[e] = false;
    }
}

ResolveEyeRec* W0::resolve_eye(int e) {
    if (!resolveOn_ || e < 0 || e > 1 || current_ == UINT64_MAX) return nullptr;
    ResolveFrame& f = resolveRec_[current_ % kResolveRec];
    return f.frame == current_ ? &f.eye[e] : nullptr;
}

void W0::resolve_bind(BindKind kind) {
    const int e = tracker_.eye();
    if (ResolveEyeRec* r = resolve_eye(e)) ++r->binds;
    // The eye's final: the last eye-size 8-bit target its post binds (as W2's, whatever W2's switch).
    if (resolveOn_ && e >= 0 && e <= 1 && tracker_.phase() == Phase::Post && kind == BindKind::Final8)
        resolveFinal_[e] = boundResource_;
}

void W0::resolve_post_start(int e) {
    if (e >= 0 && e <= 1) resolvePostStarted_[e] = true;
}

void W0::resolve_draw(ID3D11DeviceContext* context) {
    const int e = tracker_.eye();
    ResolveEyeRec* r = resolve_eye(e);
    if (!r) return;
    if (tracker_.phase() == Phase::Scene && boundKind_ == BindKind::Scene) {
        r->scene_draw();
        return;
    }
    if (resolveSettings_.watch && !r->frozen) {
        ResolveCall c;
        c.kind = ResolveCallKind::Draw;
        resolve_describe(boundResource_, c);
        r->call(c);
    }
    if (tracker_.phase() == Phase::Post) {
        ++r->postDraws;
        if (r->postShaders.size() < 8) {
            ID3D11PixelShader* ps = nullptr;
            context->PSGetShader(&ps, nullptr, nullptr);
            const PsInfo info = ps ? ps_info(ps) : PsInfo();
            r->postShaders.push_back(info.identified ? info.hash : 0);
            if (ps) ps->Release();
        }
    }
}

void W0::resolve_describe(void* resource, ResolveCall& c) const {
    auto* r = static_cast<ID3D11Resource*>(resource);
    if (!r) return;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        ID3D11Buffer* b = nullptr;
        if (SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Buffer), reinterpret_cast<void**>(&b))) && b) {
            D3D11_BUFFER_DESC d = {};
            b->GetDesc(&d);
            b->Release();
            c.res = 1;
            c.w = d.ByteWidth;
            c.bind = d.BindFlags;
        }
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d = {};
        if (resolve_tex_desc(resource, d)) {
            c.res = 2;
            c.w = d.Width;
            c.h = d.Height;
            c.format = d.Format;
            c.bind = d.BindFlags;
            c.samples = d.SampleDesc.Count;
        }
    } else {
        c.res = 3;
    }
}

void W0::resolve_call(ResolveCallKind kind, void* resource, uint32_t type) {
    if (!resolveSettings_.watch) return;
    ResolveEyeRec* r = resolve_eye(tracker_.eye());
    if (!r || r->frozen) return;
    ResolveCall c;
    c.kind = kind;
    c.type = static_cast<uint16_t>(type);
    resolve_describe(resource, c);
    r->call(c);
}

void W0::on_map(void* c, void* resource, uint32_t type) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    resolve_call(ResolveCallKind::Map, resource, type);
}

void W0::on_update_call(void* c, void* resource) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    resolve_call(ResolveCallKind::Update, resource, 0);
}

// After a post draw: the first writing an eye-size single-sampled float target while reading the eye's scene colour is
// its resolve draw (0.9.16's rule): recorded for phase j; phase k puts the box average in its place.
void W0::resolve_draw_after(ID3D11DeviceContext* context) {
    if (tracker_.phase() != Phase::Post || !sceneResource_) return;
    const int e = tracker_.eye();
    ResolveEyeRec* r = resolve_eye(e);
    if (!r || (r->by & kResolveByDraw)) return;
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return;
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rtv->GetDesc(&rd);
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    rtv->Release();
    D3D11_TEXTURE2D_DESC td = {};
    const bool target = res && resolve_tex_desc(res, td) && td.SampleDesc.Count == 1 && td.Width == offeredW_.load() &&
                        td.Height == offeredH_.load() &&
                        resolve_float_format(rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format);
    bool readsScene = false;
    if (target) {
        ID3D11ShaderResourceView* srvs[16] = {};
        context->PSGetShaderResources(0, 16, srvs);
        for (ID3D11ShaderResourceView*& v : srvs) {
            if (v && !readsScene) {
                ID3D11Resource* s = nullptr;
                v->GetResource(&s);
                readsScene = s == sceneResource_;
                resolve_drop(s);
            }
            resolve_drop(v);
        }
    }
    if (!target || !readsScene) {
        resolve_drop(res);
        return;
    }
    r->by |= kResolveByDraw;
    if (!r->frozen && !r->calls.empty() && r->calls.back().kind == ResolveCallKind::Draw)
        r->calls.pop_back();  // (the resolve draw itself ends the window, it isn't in it)
    r->frozen = true;
    if (resolveTrialJ_ && device_) {  // the state phase j replays (kept fresh in every phase)
        resolve_record(device_, context, sceneResource_, current_, resolveGame_[e]);
        ID3D11VertexShader* vs = nullptr;
        context->VSGetShader(&vs, nullptr, nullptr);
        if (vs) {
            const VsInfo& vi = vs_info(vs);
            resolveGameVs_[e] = vi.identified ? vi.hash : reinterpret_cast<uintptr_t>(vs);
            vs->Release();
        }
    }
    if (fenceVar_.resolveBox) {
        ResolveTrialCounts& t = resolveTrial_[1];
        const uint32_t w = sceneWide_.widened ? sceneWide_.askedW : td.Width,
                       h = sceneWide_.widened ? sceneWide_.askedH : td.Height;
        const DXGI_FORMAT f = rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format;
        std::string why;
        if (copies_.resolve_part(context, res, 0, static_cast<ID3D11Resource*>(sceneResource_), 0, f, w, h, why)) {
            ++t.handled;
            w4_note_resolve(res, f);  // (W4 replays the box for the focus view, as for the game's ResolveSubresource)
        } else {
            ++t.failed;
            if (t.why.empty()) t.why = why;
        }
    }
    resolve_drop(res);
}

// The game's ResolveSubresource (before W0's own work on it): the watch's note; phase j's resolve with the game's
// resolve draw in its place (true: done, the game's call not to go on).
bool W0::resolve_rs(ID3D11DeviceContext* context, void* dst, void* src, uint32_t format) {
    if (!resolveOn_ || !src || src != sceneResource_) return false;
    D3D11_TEXTURE2D_DESC dd = {};
    if (!resolve_tex_desc(dst, dd) || dd.SampleDesc.Count != 1) return false;
    const int e = tracker_.eye();
    ResolveEyeRec* r = resolve_eye(e);
    if (!r) return false;
    if (!(r->by & kResolveByRs)) {
        r->rsPlace = place_text();
        r->rsSrc = side_text(side_of(src));
        r->rsDst = side_text(side_of(dst));
        r->rsBeforePost = !resolvePostStarted_[e];
    }
    r->by |= kResolveByRs;
    r->frozen = true;
    if (!fenceVar_.resolveGame) return false;
    ResolveTrialCounts& t = resolveTrial_[0];
    const ResolveGameState& g = resolveGame_[e];
    const char* why = nullptr;
    if (!g.valid)
        why = g.why.empty() ? "no resolve draw recorded for the eye yet" : "the last resolve draw can't be replayed";
    else if (!(dd.BindFlags & D3D11_BIND_RENDER_TARGET))
        why = "the destination isn't a render target";
    else if (!resolveDraw_.tools(device_))
        why = "the watch's shaders couldn't be made";
    if (!why &&
        (resolveDstOf_[e] != dst || resolveDstFmt_[e] != static_cast<DXGI_FORMAT>(format) || !resolveDstRtv_[e])) {
        resolve_drop(resolveDstRtv_[e]);
        resolveDstOf_[e] = dst;
        resolveDstFmt_[e] = static_cast<DXGI_FORMAT>(format);
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = static_cast<DXGI_FORMAT>(format);
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device_->CreateRenderTargetView(static_cast<ID3D11Resource*>(dst), &rd, &resolveDstRtv_[e])))
            resolveDstRtv_[e] = nullptr;
        if (!resolveDstRtv_[e]) why = "no render target view of the destination in the call's format";
    }
    const uint32_t w = sceneWide_.widened ? sceneWide_.askedW : dd.Width,
                   h = sceneWide_.widened ? sceneWide_.askedH : dd.Height;
    if (!why && !resolveDraw_.replay(context, g, resolveDstRtv_[e], w, h)) why = "the replay's command list failed";
    if (why) {
        ++t.failed;
        if (t.why.empty()) t.why = why;
        return false;
    }
    ++t.handled;
    ResolveSeed& s = resolveSeed_[e];
    s.frame = current_;
    s.dst = dst;
    s.format = static_cast<DXGI_FORMAT>(format);
    s.texFormat = dd.Format;
    return true;
}

// Phase j, at the eye's post's first draw (w4_chain_reset): W4's resolve seeded with the game's resolve draw replayed in
// the ResolveSubresource's place, so the focus picture is replayed from the same chain as in an ordinary frame.
bool W0::resolve_w4_seed(int e) {
    if (e < 0 || e > 1) return false;
    const ResolveSeed& s = resolveSeed_[e];
    const ResolveGameState& g = resolveGame_[e];
    if (s.frame != current_ || !s.dst || !g.valid || !g.ps) return false;
    const PsInfo& info = ps_info(g.ps);
    if (!info.posTwin) return false;  // (W4 replays the resolve by its pixel-position twin)
    const int r = static_cast<int>(W4Role::Resolve);
    W4Pass& p = w4Pass_[r];
    p = W4Pass();
    p.seen = true;
    p.eye = e;
    p.frame = current_;
    p.ps = g.ps;
    p.ps->AddRef();
    p.twin = info.posTwin;
    p.twin->AddRef();
    for (int k = 0; k < 14; ++k) p.cb[k] = g.cbBound[k] ? g.cb[k] : nullptr;
    for (int k = 0; k < 16; ++k) {
        p.samplers[k] = g.samplers[k];
        if (p.samplers[k]) p.samplers[k]->AddRef();
        p.srvs[k] = g.srvs[k];
        if (p.srvs[k]) p.srvs[k]->AddRef();
    }
    p.inputSlot = g.inputSlot;
    if (p.srvs[p.inputSlot]) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        p.srvs[p.inputSlot]->GetDesc(&sd);
        p.inputView = sd.Format;
    }
    p.target = s.dst;
    p.targetFormat = s.texFormat;
    p.rtvFormat = s.format;
    p.by = info.identified && w4_role_of(w4Shaders_, info.hash) == r ? W4By::Hash : W4By::Structure;
    p.layout = W4Layout::PosUv;
    p.vs = resolveGameVs_[e];
    w4Chain_.seen[r] = true;
    w4Chain_.order[r] = -1;
    w4Chain_.linked[r] = true;
    w4Chain_.by[r] = p.by;
    w4Chain_.hash[r] = info.identified ? info.hash : reinterpret_cast<uintptr_t>(g.ps);
    w4Latest_ = r;
    w4EyeChain_[e] = w4Chain_;
    return true;
}

// ---- The eye's end: its record judged, its final measured and captured ----

uint32_t W0::resolve_work(int e) const {
    uint32_t w = 0;
    if (current_ % kResolveSummaryEvery == 0) w |= kResolveWorkSummary;
    if (counts_.sceneFrames < kResolveSampledFrames || current_ % kResolveSummaryEvery == kResolveSummaryEvery - 2)
        w |= kResolveWorkCensus;
    if (carsFrame_ || carsLearn_) w |= kResolveWorkCars;
    if (w1OffFrame_) w |= kResolveWorkW1Off;
    if (w1CompareFrame_) w |= kResolveWorkW1Compare;
    if (selfCheckPending_) w |= kResolveWorkSelfCheck;
    if (e >= 0 && e <= 1 && w2Frame_[e].proof) w |= kResolveWorkW4Proof;
    if (w3c_.sizeChanges != resolveSizeMark_) w |= kResolveWorkSize;
    if (resolvePhaseSwitch_ == current_) w |= kResolveWorkPhase;
    if (resolveCapWork_ == current_) w |= kResolveWorkCapture;
    if (quiet_) w |= kResolveWorkQuiet;
    if (fenceOn_) w |= kResolveWorkFence;
    return w;
}

std::string W0::resolve_w4_text(int e) const {
    if (stock_.load()) return "W4 not running (the off test)";
    if (!w4Settings_.on || !w2Settings_.on) return "W4 off this launch";
    const W4ChainSeen& c = w4EyeChain_[e];
    std::string seen;
    for (int r = 0; r < kW4Roles; ++r)
        if (c.seen[r])
            seen += printf_string("%s%s (%s, %s)", seen.empty() ? "" : ", ", w4_role_name(static_cast<W4Role>(r)),
                                  w4_by_name(c.by[r]), c.linked[r] ? "linked" : "NOT linked");
    for (int k = 0; k < c.extras && k < kW4MaxExtra; ++k)
        seen += printf_string("%sextra %d (%s)", seen.empty() ? "" : ", ", k + 1,
                              c.extraLinked[k] ? "linked" : "NOT linked");
    std::string outcome;
    if (w4Done_[e] == current_) {
        const W4ProofState st = w4Proof_.state(w4DoneSig_[e]);
        outcome = printf_string("replayed (%s%s)",
                                w4DoneHw_[e] ? "its resolve the box, as ResolveSubresource"
                                             : "its "
                                               "resolve "
                                               "the "
                                               "game's",
                                w4DoneKnown_[e] || st == W4ProofState::Proven
                                    ? ", shown"
                                    : ", a chain by structure not proven: W3's transfer shown");
    } else if (w4WhyFrame_[e] == current_) {
        outcome = "not replayed: " + w4Why_[e] + " (W3's transfer shown)";
    } else {
        outcome = "not replayed (W3's transfer shown)";
    }
    return "W4's chain seen: " + (seen.empty() ? std::string("no pass") : seen) + "; the focus picture " + outcome;
}

void W0::resolve_eye_end(ID3D11DeviceContext* context, int e) {
    ResolveEyeRec* rp = resolve_eye(e);
    if (!rp) return;
    ResolveEyeRec& r = *rp;
    ResolveFrame& f = resolveRec_[current_ % kResolveRec];
    const uint32_t work = resolve_work(e);
    f.work |= work;
    const bool scene = r.sceneDraws > 0;
    const bool watched = resolve_watched(r.by, r.sceneDraws);
    ResolveSession& ss = resolveSession_;
    if (scene) {
        ++ss.frames;
        for (int b = 0; b < kResolveWorks; ++b) ss.workFrames[b] += (work >> b) & 1u;
        const int ph = fencePhase_ == 9 ? 0 : fencePhase_ == 10 ? 1 : -1;
        if (ph >= 0) {
            ResolveTrialCounts& t = resolveTrial_[ph];
            ++t.frames;
            t.rs += (r.by & kResolveByRs) ? 1 : 0;
            t.focusFollowed += w4Done_[e] == current_ ? 1 : 0;
        }
    }
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    if (watched && resolveSettings_.watch) {
        ResolveEvent ev;
        ev.frame = current_;
        ev.eye = e;
        ev.s = resolveSessionQpc_ ? resolve_qpc_s(resolveSessionQpc_, q.QuadPart) : 0.0;
        ev.work = work;
        ev.by = r.by;
        ss.events.push_back(ev);
        resolve_watch_line(e, r, f, q.QuadPart);
        resolveLast_[e] = current_;
        resolveLastQpc_[e] = q.QuadPart;
        ResolveWaiting w;
        w.frame = current_;
        w.eye = e;
        w.by = r.by;
        resolveWaiting_.push_back(w);
    }
    if (!resolveSettings_.watch || !scene) return;
    resolve_measure(context, e, watched);
}

void W0::resolve_watch_line(int e, const ResolveEyeRec& r, const ResolveFrame& f, int64_t qpc) {
    ResolveSession& ss = resolveSession_;
    if (ss.lines >= kResolveLinesMax) {
        ++ss.notSaid;
        return;
    }
    ++ss.lines;
    const ResolveFrame& b = resolveRec_[(current_ + kResolveRec - 1) % kResolveRec];
    const bool before = b.frame + 1 == current_;
    const ResolveEyeRec* rb = before ? &b.eye[e] : nullptr;
    const std::string last =
        resolveLast_[e] == UINT64_MAX
            ? std::string("none before this session")
            : printf_string("%llu frames / %.2f s ago", static_cast<unsigned long long>(current_ - resolveLast_[e]),
                            resolve_qpc_s(resolveLastQpc_[e], qpc));
    std::string where;
    if (r.by & kResolveByRs)
        where = printf_string("in %s, %s the post's first draw; %s -> %s", r.rsPlace.c_str(),
                              r.rsBeforePost ? "before" : "AFTER", r.rsSrc.c_str(), r.rsDst.c_str());
    else
        where = "no ResolveSubresource of the scene colour and no resolve draw seen";
    std::string shaders;
    for (uint64_t h : r.postShaders) shaders += (shaders.empty() ? "" : " ") + (h ? w4_name_of(h) : std::string("?"));
    const bool sameShaders = rb && rb->postShaders == r.postShaders;
    log(printf_string(
        "ac resolve: scene frame %llu eye %d: by %s (the frame before by %s; the last such frame %s), frame interval "
        "%.1f ms (the frame before %.1f ms), where: %s; the eye's post that frame: %u draws, its first pixel shaders "
        "%s "
        "(%s the frame before's), %s; scene draws that frame %u (the frame before %s), render target binds %u (the "
        "frame before %s); device calls between the scene's last draw and the resolve that differ from the frame "
        "before: %s%s; the mod's periodic work that frame: %s; phase %s [session %u, line %llu of at most %u]",
        static_cast<unsigned long long>(current_), e, resolve_by_name(r.by), rb ? resolve_by_name(rb->by) : "?",
        last.c_str(), f.intervalMs, before ? b.intervalMs : 0.0, where.c_str(), r.postDraws,
        shaders.empty() ? "none" : shaders.c_str(),
        sameShaders ? "the same as"
        : rb        ? "NOT the same as"
                    : "no record of",
        resolve_w4_text(e).c_str(), r.sceneDraws, rb ? std::to_string(rb->sceneDraws).c_str() : "?", r.binds,
        rb ? std::to_string(rb->binds).c_str() : "?",
        rb ? resolve_calls_diff(r.calls, rb->calls).c_str() : "the frame before not recorded",
        r.callsDropped ? printf_string(" (past %zu calls %u not kept)", kResolveCallsMax, r.callsDropped).c_str() : "",
        resolve_work_text(f.work).c_str(), f.phase >= 0 ? fence_phase_name(f.phase).c_str() : "- (no cycle)", sessions_,
        static_cast<unsigned long long>(ss.lines), kResolveLinesMax));
}

// The eye's final's luma into its ring; the frame before measured (it has both neighbours now); the capture's steps.
void W0::resolve_measure(ID3D11DeviceContext* context, int e, bool watched) {
    void* fin = resolveFinal_[e];
    D3D11_TEXTURE2D_DESC fd = {};
    if (!fin || !resolve_tex_desc(fin, fd) || fd.SampleDesc.Count != 1 || !resolveDraw_.tools(device_)) return;
    // The final's view (a copy of it where it can't be read by a shader).
    if (resolveFinalSrvOf_[e] != fin || !resolveFinalSrv_[e]) {
        resolve_drop(resolveFinalSrv_[e]);
        resolve_drop(resolveFinalCopy_[e]);
        resolveFinalSrvOf_[e] = fin;
        ID3D11Resource* src = static_cast<ID3D11Resource*>(fin);
        if (!(fd.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
            D3D11_TEXTURE2D_DESC cd = fd;
            cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            cd.MiscFlags = 0;
            cd.CPUAccessFlags = 0;
            cd.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(device_->CreateTexture2D(&cd, nullptr, &resolveFinalCopy_[e]))) resolveFinalCopy_[e] = nullptr;
            src = resolveFinalCopy_[e];
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = resolve_view_format(fd.Format);
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (!src || FAILED(device_->CreateShaderResourceView(src, &sd, &resolveFinalSrv_[e])))
            resolveFinalSrv_[e] = nullptr;
    }
    if (!resolveFinalSrv_[e]) return;
    if (resolveFinalCopy_[e]) context->CopyResource(resolveFinalCopy_[e], static_cast<ID3D11Resource*>(fin));
    const uint32_t w = fd.Width, h = fd.Height;
    ResolveLuma& slot = resolveLuma_[e][current_ % 3];
    if (!slot.tex || slot.w != w || slot.h != h) {
        for (ResolveLuma& l : resolveLuma_[e]) {  // (a new size: the ring anew)
            resolve_drop(l.srv);
            resolve_drop(l.rtv);
            resolve_drop(l.tex);
            l = ResolveLuma();
        }
        for (ResolveLuma& l : resolveLuma_[e]) {
            const D3D11_TEXTURE2D_DESC ld = {w,
                                             h,
                                             1,
                                             1,
                                             DXGI_FORMAT_R8_UNORM,
                                             {1, 0},
                                             D3D11_USAGE_DEFAULT,
                                             D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                             0,
                                             0};
            if (FAILED(device_->CreateTexture2D(&ld, nullptr, &l.tex)) ||
                FAILED(device_->CreateRenderTargetView(l.tex, nullptr, &l.rtv)) ||
                FAILED(device_->CreateShaderResourceView(l.tex, nullptr, &l.srv))) {
                resolve_drop(l.srv);
                resolve_drop(l.rtv);
                resolve_drop(l.tex);
                return;
            }
            l.w = w;
            l.h = h;
        }
        if (!resolveLumaSaid_) {
            resolveLumaSaid_ = true;
            log(printf_string(
                "ac resolve: the diff measure (session %u): each eye's final %ux%u %s read as its luma into "
                "a ring of three R8 textures (%.1f MiB for both eyes), the frame before measured against "
                "the mean of its neighbours every frame",
                sessions_, w, h, format_name(fd.Format).c_str(), 6.0 * w * h / 1048576.0));
        }
    }
    if (!resolveDraw_.luma(context, resolveFinalSrv_[e], slot.rtv, w, h)) return;
    slot.frame = current_;
    const ResolveLuma& a = resolveLuma_[e][(current_ + 1) % 3];  // (current_ - 2)
    const ResolveLuma& m = resolveLuma_[e][(current_ + 2) % 3];  // (current_ - 1)
    if (current_ >= 2 && a.frame == current_ - 2 && m.frame == current_ - 1) {
        ResolvePending p;
        p.staging = resolveDraw_.diff(context, a.srv, m.srv, slot.srv, w, h);
        p.frame = current_ - 1;
        p.eye = e;
        p.n = kResolveBins + 1;
        p.total = w * h;
        if (p.staging) resolvePending_.push_back(p);
    }
    resolve_capture_step(context, e, watched, fin, fd, m);
}

// ---- The capture (ac_resolve_capture): the first watched frames' final eye pictures ----

void W0::resolve_cap_drop() {
    resolve_drop(resolveCap_.before);
    resolve_drop(resolveCap_.now);
    resolve_drop(resolveCap_.tiles);
    resolveCap_ = ResolveCapture();
}

uint64_t W0::resolve_cap_bytes() const {
    if (resolveCapStamp_.empty() || !host_ || !host_->captures_dir) return 0;
    const std::wstring dir = host_->captures_dir();
    const std::wstring pattern = dir + L"\\" + resolve_wide(resolveCapStamp_) + L"*.png";
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    uint64_t sum = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        sum += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return sum;
}

void W0::resolve_capture_step(ID3D11DeviceContext* context, int e, bool watched, void* fin,
                              const D3D11_TEXTURE2D_DESC& fd, const ResolveLuma& before) {
    if (!resolveSettings_.capture || resolveCapStopped_) return;
    auto* pic = static_cast<ID3D11Resource*>(fin);
    const int32_t whole[4] = {0, 0, static_cast<int32_t>(fd.Width), static_cast<int32_t>(fd.Height)};
    const auto texture = [&](ID3D11Texture2D*& t) {
        if (t) return true;
        D3D11_TEXTURE2D_DESC cd = fd;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        cd.MiscFlags = 0;
        cd.CPUAccessFlags = 0;
        cd.Usage = D3D11_USAGE_DEFAULT;
        return SUCCEEDED(device_->CreateTexture2D(&cd, nullptr, &t)) && t;
    };
    const auto save = [&](ID3D11Texture2D* t, const int32_t (&rect)[4], const char* what) {
        const std::string tag = resolveCap_.tag + "-" + what;
        resolveCapWork_ = current_;
        return t && sqvfr::save_region(host_, context, t, rect, tag.c_str());
    };
    // The capture under way: the frame after (this eye's next frame).
    ResolveCapture& c = resolveCap_;
    if (c.eye == e && c.frame + 1 == current_ && !c.afterDone) {
        ID3D11Texture2D* after = nullptr;
        c.afterDone = true;
        c.afterSaved = texture(after) && (context->CopyResource(after, pic), save(after, whole, "after"));
        resolve_drop(after);
    }
    // A new one: this watched frame, the one before (the eye's copy of it), the tile differences for the crop.
    if (watched && c.eye < 0 && resolveCaptures_ < kResolveCaptures && resolvePrev_[e] &&
        resolvePrevFrame_[e] + 1 == current_ && before.frame + 1 == current_) {
        if (resolveCapStamp_.empty()) {
            SYSTEMTIME t;
            GetLocalTime(&t);
            resolveCapStamp_ = printf_string("ac-resolve-%04u%02u%02u-%02u%02u%02u-s%u-", t.wYear, t.wMonth, t.wDay,
                                             t.wHour, t.wMinute, t.wSecond, sessions_);
        }
        const uint64_t used = resolve_cap_bytes();
        if (used + kResolveCaptureWorst > kResolveCaptureBytes) {
            resolveCapStopped_ = true;
            log(printf_string(
                "ac resolve capture: stopped (session %u): %.1f MB written, the next capture could pass "
                "%llu MB",
                sessions_, used / 1048576.0, static_cast<unsigned long long>(kResolveCaptureBytes >> 20)));
            return;
        }
        c.index = ++resolveCaptures_;
        c.eye = e;
        c.frame = current_;
        c.w = fd.Width;
        c.h = fd.Height;
        c.tag =
            resolveCapStamp_ + printf_string("c%d-e%d-f%llu", c.index, e, static_cast<unsigned long long>(current_));
        c.before = resolvePrev_[e];  // (the eye's copy of the frame before, kept; a new copy made below)
        resolvePrev_[e] = nullptr;
        resolvePrevFrame_[e] = UINT64_MAX;
        const bool nowOk = texture(c.now);
        if (nowOk) context->CopyResource(c.now, pic);
        c.beforeSaved = save(c.before, whole, "before");
        c.nowSaved = nowOk && save(c.now, whole, "frame");
        const ResolveLuma& now = resolveLuma_[e][current_ % 3];
        c.tiles = resolveDraw_.tiles(context, before.srv, now.srv, fd.Width, fd.Height, c.tw, c.th);
        c.tilesFrame = current_;
    }
    // The eye's copy of this frame (the next capture's frame before), while captures remain.
    if (resolveCaptures_ < kResolveCaptures && texture(resolvePrev_[e])) {
        context->CopyResource(resolvePrev_[e], pic);
        resolvePrevFrame_[e] = current_;
    } else if (resolveCaptures_ >= kResolveCaptures) {
        resolve_drop(resolvePrev_[e]);  // (no capture left: the copies let go)
        resolvePrevFrame_[e] = UINT64_MAX;
    }
}

// The tiles came back: the crops where the frame and the one before differ most, the capture's line.
void W0::resolve_capture_crops(ID3D11DeviceContext* context, const std::vector<uint32_t>& tiles) {
    ResolveCapture& c = resolveCap_;
    size_t best = 0;
    for (size_t k = 1; k < tiles.size(); ++k)
        if (tiles[k] > tiles[best]) best = k;
    const int tx = c.tw ? static_cast<int>(best % c.tw) : 0, ty = c.tw ? static_cast<int>(best / c.tw) : 0;
    const int cw = (std::min)(kResolveCrop, static_cast<int>(c.w)),
              ch = (std::min)(kResolveCrop, static_cast<int>(c.h));
    const int cx = tx * kResolveTile + kResolveTile / 2, cy = ty * kResolveTile + kResolveTile / 2;
    const int32_t rect[4] = {std::clamp(cx - cw / 2, 0, static_cast<int>(c.w) - cw),
                             std::clamp(cy - ch / 2, 0, static_cast<int>(c.h) - ch), cw, ch};
    resolveCapWork_ = current_;
    // (the core keeps at most 4 saves waiting: one refused is tried again next frame, for kResolveReadGiveUp frames)
    if (!c.cropBefore && c.before)
        c.cropBefore = sqvfr::save_region(host_, context, c.before, rect, (c.tag + "-before-crop").c_str());
    if (!c.cropNow && c.now)
        c.cropNow = sqvfr::save_region(host_, context, c.now, rect, (c.tag + "-frame-crop").c_str());
    const bool a = c.cropBefore, b = c.cropNow;
    if (!(a && b) && current_ < c.frame + kResolveCropAfter + kResolveReadGiveUp) return;
    const double mean = tiles.empty() ? 0.0 : tiles[best] / (255.0 * kResolveTile * kResolveTile);
    const std::wstring dir = host_ && host_->captures_dir ? host_->captures_dir() : L"?";
    log(printf_string(
        "ac resolve capture %d (scene frame %llu, eye %d): the final eye pictures of the frame before (%s), the frame "
        "(%s) and the frame after (%s), whole at most 1024 px wide, and %dx%d full-resolution crops at %d,%d of the "
        "frame before (%s) and the frame (%s), where they differ most (that tile's mean |dL| %.3f): %s-*.png in %ls "
        "(the core's save lines name each file)",
        c.index, static_cast<unsigned long long>(c.frame), c.eye, c.beforeSaved ? "queued" : "NOT queued",
        c.nowSaved ? "queued" : "NOT queued", c.afterDone ? (c.afterSaved ? "queued" : "NOT queued") : "not reached",
        rect[2], rect[3], rect[0], rect[1], a ? "queued" : "NOT queued", b ? "queued" : "NOT queued", mean,
        c.tag.c_str(), dir.c_str()));
    resolve_cap_drop();
}

// ---- The read-backs and the diff lines ----

void W0::resolve_read(ID3D11DeviceContext* context, bool wait) {
    for (auto it = resolvePending_.begin(); it != resolvePending_.end();) {
        std::vector<uint32_t> v;
        if (!ResolveDraw::read(context, it->staging, it->n, v, wait)) {
            if (current_ < it->frame + kResolveReadGiveUp) {
                ++it;
                continue;
            }
            resolveDraw_.recycle(it->staging);
            it = resolvePending_.erase(it);
            continue;
        }
        ResolveMeasured m;
        m.frame = it->frame;
        m.d = resolve_diff_of(v.data(), v[kResolveBins], it->total);
        std::vector<ResolveMeasured>& list = resolveDiffs_[it->eye];
        list.push_back(m);
        if (list.size() > kResolveDiffsKept) list.erase(list.begin());
        resolveDraw_.recycle(it->staging);
        it = resolvePending_.erase(it);
    }
    ResolveCapture& c = resolveCap_;
    if (c.tiles) {
        std::vector<uint32_t> v;
        if (ResolveDraw::read(context, c.tiles, c.tw * c.th, v, wait)) {
            resolve_drop(c.tiles);
            c.tileSums = v;
            c.tilesBack = true;
        } else if (current_ >= c.tilesFrame + kResolveReadGiveUp) {
            log(
                printf_string("ac resolve capture %d (scene frame %llu): its tile differences never came back: crops "
                              "not written",
                              c.index, static_cast<unsigned long long>(c.frame)));
            resolve_cap_drop();
        }
    }
    // (the crops once the whole pictures were written: the core keeps at most 4 saves waiting)
    if (c.tilesBack && !wait && current_ >= c.frame + kResolveCropAfter) resolve_capture_crops(context, c.tileSums);
}

void W0::resolve_diff_lines(bool final) {
    for (auto it = resolveWaiting_.begin(); it != resolveWaiting_.end();) {
        if (!final && current_ < it->frame + kResolveDiffWait) {
            ++it;
            continue;
        }
        const std::vector<ResolveMeasured>& list = resolveDiffs_[it->eye];
        std::vector<uint64_t> measured, watched;
        const ResolveDiff* own = nullptr;
        for (const ResolveMeasured& m : list) {
            measured.push_back(m.frame);
            if (m.frame == it->frame) own = &m.d;
        }
        for (const ResolveEvent& e : resolveSession_.events)
            if (e.eye == it->eye) watched.push_back(e.frame);
        const std::vector<uint64_t> around = resolve_ordinary_around(it->frame, measured, watched);
        std::vector<ResolveDiff> ordinary;
        for (uint64_t f : around)
            for (const ResolveMeasured& m : list)
                if (m.frame == f && m.d.ok) ordinary.push_back(m.d);
        if (own && own->ok) {
            log(resolve_diff_line(it->frame, it->eye, it->by, *own, ordinary, sessions_));
            ++resolveMeasured_;
            resolveApart_ += resolve_stands_apart(*own, ordinary) ? 1 : 0;
            if (ordinary.size() >= 2) {  // the control: the nearest ordinary frame judged against the others
                const std::vector<ResolveDiff> rest(ordinary.begin() + 1, ordinary.end());
                ++resolveControlJudged_;
                resolveControlApart_ += resolve_stands_apart(ordinary.front(), rest) ? 1 : 0;
            }
        } else {
            log(
                printf_string("ac resolve diff: scene frame %llu eye %d (by %s): not measured (the frames around it "
                              "weren't all drawn and read back) [session %u]",
                              static_cast<unsigned long long>(it->frame), it->eye, resolve_by_name(it->by), sessions_));
        }
        it = resolveWaiting_.erase(it);
    }
}

}  // namespace acmod
