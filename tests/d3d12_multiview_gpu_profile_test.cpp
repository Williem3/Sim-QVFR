// Offline check of the D3D12 multi-view service's GPU profile (engine/d3d12_gpu_profile.h):
//  - GP1, its pure parts: the A/B phase cycle (armed by the focus views, six phases a cycle, then as configured), a
//    timestamp pair's filters (stale, backwards, too long) and the phases' verdict. Control: a cycle never armed stays
//    before its first phase.
//  - GP2, on WARP (debug layer on): game-like direct lists timed whole with a piece of "our work" inside, frames
//    stepped on a test clock: the pairs resolve and are read without a wait, the per-second and phase lines appear,
//    the phases come in order and the summary closes the cycle, the debug layer reports nothing. Control: a list
//    submitted after its frame's resolve is read as stale, never as a time.
//  - GP3, off: no token, no line (the profile not started).
//  - GP4, the masks' phase (mv12_gpu_profile_mask_phase=1): P6 after the others, as P0 but the masks off, its verdict
//    P0 - P6; and the sections of each piece (focus AA's evaluate) read and named in the per-second line. Control: a
//    cycle without it never reaches P6.
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "engine/d3d12_gpu_profile.h"
#include "log.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
namespace prof = simqvfr::mv12::prof;

namespace {

// The last line of this run's log that holds `needle` (empty: none), shown under a gate line.
std::string log_last(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const size_t at = text.rfind(needle);
    if (at == std::string::npos) return {};
    const size_t from = text.rfind('\n', at), to = text.find('\n', at);
    return text.substr(from == std::string::npos ? 0 : from + 1,
                       (to == std::string::npos ? text.size() : to) - (from == std::string::npos ? 0 : from + 1));
}

int log_count(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
}

void gp1_logic() {
    prof::PhaseCycle c;
    c.startAfterMs = 1000, c.phaseMs = 1000, c.settleMs = 200, c.cycles = 2;
    c.phases = prof::phase_order(true, false, c.order);  // (the split phases on: six a cycle)
    std::vector<int> seen;
    bool settledOk = true, changesOk = true;
    int changes = 0;
    for (uint64_t t = 0; t <= 16000; t += 100) {
        const prof::PhaseCycle::Step s = c.step(t, t >= 500);
        changes += s.changed ? 1 : 0;
        if (s.changed && !s.done) seen.push_back(static_cast<int>(s.phase) + 6 * static_cast<int>(s.cycle));
        // armed at 500: the first phase at 1500, P1 at 2500, ...; settled from 200 ms into each
        if (t >= 1500 && t < 13500) settledOk = settledOk && s.settled == ((t - 1500) % 1000 >= 200);
        if (t == 1400) changesOk = changesOk && s.index == -1;
        if (t == 13500) changesOk = changesOk && s.done && s.changed;
        if (t == 16000) changesOk = changesOk && s.done && !s.changed;
    }
    const bool order = seen == std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    // The default cycle (mv12_gpu_profile_split_phases=0): P0-P3 only, never P4 or P5.
    prof::PhaseCycle base;
    base.startAfterMs = 0, base.phaseMs = 1000, base.settleMs = 0, base.cycles = 2;
    std::vector<int> baseSeen;
    for (uint64_t t = 0; t <= 9000; t += 100) {
        const prof::PhaseCycle::Step s = base.step(t, true);
        if (s.changed && !s.done) baseSeen.push_back(static_cast<int>(s.phase) + 4 * static_cast<int>(s.cycle));
    }
    const bool baseOrder = baseSeen == std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7};
    prof::PhaseCycle never;
    never.startAfterMs = 0;
    int neverIndex = 0;
    for (uint64_t t = 0; t <= 5000; t += 100) neverIndex = never.step(t, false).index;
    double ms = 0, goodMs = 0;
    const double tick = 1e-3;  // (a 1 MHz clock: a tick is 1 us)
    const bool goodPair = prof::pair_ms(5000, 7000, tick, 1000, 100, goodMs) && close_to(goodMs, 2.0, 1e-9);
    const bool stale = !prof::pair_ms(500, 700, tick, 1000, 100, ms);
    const bool backwards = !prof::pair_ms(7000, 5000, tick, 0, 100, ms);
    const bool unwritten = !prof::pair_ms(0, 7000, tick, 0, 100, ms);
    const bool tooLong = !prof::pair_ms(1, 300001, tick, 0, 100, ms);
    prof::PhaseAgg p[prof::kPhases];
    const double busy[prof::kPhases] = {18.0, 16.5, 13.0, 15.5, 14.0, 14.5, 17.25};
    for (uint32_t i = 0; i < prof::kPhases; ++i) {
        p[i].gpu.slots = 10;
        p[i].gpu.ms[prof::kGameLists] = busy[i] * 10 - (i == 0 ? 12.0 : 0.0);
        p[i].gpu.ms[prof::kDeferredList] = i == 0 ? 12.0 : 0.0;
        p[i].frames = 100, p[i].ms = 1000;
    }
    const prof::Verdict v = prof::verdict(p);
    const bool verdictOk = v.whole && close_to(v.aa, 1.5, 1e-9) && close_to(v.post, 1.0, 1e-9) &&
                           close_to(v.doubling, 2.5, 1e-9) && close_to(v.all, 5.0, 1e-9) &&
                           close_to(v.eiDoubling, 1.5, 1e-9) && close_to(v.drawDoubling, 1.0, 1e-9) && v.maskRun &&
                           close_to(v.masks, 0.75, 1e-9) && close_to(p[0].fps(), 100.0, 1e-9);
    p[4].gpu.slots = 0;  // (the split phases not run: the rest stands, their split left at 0)
    const prof::Verdict noSplit = prof::verdict(p);
    const bool noSplitOk = noSplit.whole && !noSplit.split && close_to(noSplit.doubling, 2.5, 1e-9) &&
                           noSplit.eiDoubling == 0 && noSplit.drawDoubling == 0;
    p[2].gpu.slots = 0;
    const prof::Verdict part = prof::verdict(p);
    const bool partOk = !part.whole && part.all == 0;
    const bool pass = order && baseOrder && noSplitOk && settledOk && changesOk && changes == 13 && goodPair && stale &&
                      backwards && unwritten && tooLong && verdictOk && partOk;
    std::printf(
        "d3d12_multiview_gpu_profile gate GP1: phases=%zu order=%d settled=%d changes=%d pair=%.3f filters=%d/%d/%d/%d "
        "verdict=%.2f/%.2f/%.2f/%.2f split=%.2f/%.2f no_split=%d base_order=%d partial=%d -> %s\n",
        seen.size(), order, settledOk, changes, goodMs, stale, backwards, unwritten, tooLong, v.aa, v.post, v.doubling,
        v.all, v.eiDoubling, v.drawDoubling, noSplitOk, baseOrder, partOk,
        pass ? "PASS" : "CHECK (the phase cycle, a pair's filters or the verdict)");
    check(pass, "gp1: the phase cycle, a timestamp pair's filters and the phases' verdict");
    std::printf("d3d12_multiview_gpu_profile gate GP1 control: cycle never armed: index=%d -> %s\n", neverIndex,
                neverIndex == -1 ? "FAIL as it must" : "CHECK (a cycle started without the focus views)");
    check(neverIndex == -1, "gp1 control: a cycle never armed never starts");
}

void gp4_mask_phase() {
    // The order with the masks' phase alone: P0-P3, then P6; with the split phases too: P0-P5, then P6.
    uint8_t order[prof::kPhases];
    const uint32_t n = prof::phase_order(false, true, order);
    const bool orderOk = n == 5 && order[0] == prof::kP0 && order[3] == prof::kP3 && order[4] == prof::kP6;
    const uint32_t both = prof::phase_order(true, true, order);
    const bool bothOk =
        both == prof::kPhases && order[4] == prof::kP4 && order[5] == prof::kP5 && order[6] == prof::kP6;
    // P6 is P0 but the masks: focus AA, post and the focus views stay; only P6 turns the masks off.
    bool switches = !prof::phase_no_deferred(prof::kP6) && !prof::phase_no_post(prof::kP6) &&
                    !prof::phase_eyes_only(prof::kP6) && !prof::phase_ei_eyes_only(prof::kP6) &&
                    !prof::phase_draws_eyes_only(prof::kP6) && prof::phase_no_masks(prof::kP6);
    for (uint32_t p = prof::kP0; p <= prof::kP5; ++p) switches = switches && !prof::phase_no_masks(p);
    prof::PhaseCycle c;
    c.startAfterMs = 0, c.phaseMs = 1000, c.settleMs = 0, c.cycles = 1;
    c.phases = prof::phase_order(false, true, c.order);
    std::vector<int> seen;
    for (uint64_t t = 0; t <= 6000; t += 100) {
        const prof::PhaseCycle::Step s = c.step(t, true);
        if (s.changed && !s.done) seen.push_back(static_cast<int>(s.phase));
    }
    const bool cycleOk = seen == std::vector<int>{0, 1, 2, 3, 6};
    const bool pass = orderOk && bothOk && switches && cycleOk;
    std::printf("d3d12_multiview_gpu_profile gate GP4: order=%u/%u switches=%d cycle=%zu phases (last P%d) -> %s\n", n,
                both, switches, seen.size(), seen.empty() ? -1 : seen.back(),
                pass ? "PASS" : "CHECK (the masks' phase order, its switches or its cycle)");
    check(pass, "gp4: the masks' phase comes last, as P0 with the masks off");
    prof::PhaseCycle without;
    without.startAfterMs = 0, without.phaseMs = 1000, without.settleMs = 0, without.cycles = 2;
    without.phases = prof::phase_order(true, false, without.order);
    bool sawP6 = false;
    for (uint64_t t = 0; t <= 13000; t += 100) sawP6 = sawP6 || without.step(t, true).phase == prof::kP6;
    std::printf("d3d12_multiview_gpu_profile gate GP4 control: a cycle without the masks' phase: P6 seen=%d -> %s\n",
                sawP6, !sawP6 ? "FAIL as it must" : "CHECK (P6 reached without mv12_gpu_profile_mask_phase)");
    check(!sawP6, "gp4 control: no masks' phase unless asked for");
}

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
    ComPtr<ID3D12InfoQueue> iq;
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    void wait() {
        queue->Signal(fence.Get(), ++value);
        const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, e);
        WaitForSingleObject(e, 10000);
        CloseHandle(e);
    }
    int errors() {
        int n = 0;
        if (!iq) return 0;
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            iq->GetMessage(i, m, &len);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                std::printf("     debug layer: %s\n", m->pDescription);
                ++n;
            }
        }
        iq->ClearStoredMessages();
        return n;
    }
};

bool make_gpu(Gpu& g) {
    ComPtr<ID3D12Debug> debugLayer;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugLayer)))) debugLayer->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.device))))
        return false;
    g.device.As(&g.iq);
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))) ||
        FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence))))
        return false;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = 256, rd.Height = 256, rd.DepthOrArraySize = 1, rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                 nullptr, IID_PPV_ARGS(&g.target))) ||
        FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtvHeap))))
        return false;
    g.device->CreateRenderTargetView(g.target.Get(), nullptr, g.rtvHeap->GetCPUDescriptorHandleForHeapStart());
    return true;
}

// One "game" list: timed whole, a clear of the game's, then a piece of ours (`section`) of a few clears, a part of it
// timed on its own as `part` (none: kSections).
void record(Gpu& g, ID3D12GraphicsCommandList* l, prof::Section section, prof::Section part = prof::kSections) {
    const uint64_t whole = prof::begin(l), whole2 = prof::stats_begin(l);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    const float colour[4] = {0.1f, 0.2f, 0.3f, 1.0f};
    l->ClearRenderTargetView(rtv, colour, 0, nullptr);
    const uint64_t ours = prof::begin(l);
    for (int i = 0; i < 4; ++i) l->ClearRenderTargetView(rtv, colour, 0, nullptr);
    const uint64_t inner = part < prof::kSections ? prof::begin(l) : 0;
    for (int i = 0; i < 4; ++i) l->ClearRenderTargetView(rtv, colour, 0, nullptr);
    prof::end(l, inner, part);
    prof::end(l, ours, section);
    prof::stats_end(l, whole2);
    prof::end(l, whole, prof::kGameLists);
}

void gp2_warp() {
    Gpu g;
    if (!make_gpu(g)) {
        check(false, "gp2: a WARP device");
        return;
    }
    // (the log is the test run's and may hold earlier runs' lines: each count is this run's, from here)
    const int base[] = {log_count("d3d12 multiview: gpu profile:"),
                        log_count("ms a frame: GPU busy"),
                        log_count("d3d12 multiview: gpu profile: phase "),
                        log_count("d3d12 multiview: gpu profile: summary over 1 cycle(s)"),
                        log_count("d3d12 multiview: gpu profile: on (mv12_gpu_profile=1)"),
                        log_count("pipeline statistics a frame (M)")};
    // GP3 first: not started, nothing given and nothing logged
    ComPtr<ID3D12CommandAllocator> a0;
    ComPtr<ID3D12GraphicsCommandList> l0;
    g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a0));
    g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a0.Get(), nullptr, IID_PPV_ARGS(&l0));
    const uint64_t offToken = prof::begin(l0.Get());
    prof::Extras e;
    e.focusOn = true;
    const prof::Phase offPhase = prof::frame(e, 0);
    l0->Close();
    const int linesBefore = log_count("d3d12 multiview: gpu profile:") - base[0];
    std::printf("d3d12_multiview_gpu_profile gate GP3: off: token=%llu phase=%u lines=%d -> %s\n",
                static_cast<unsigned long long>(offToken), static_cast<unsigned>(offPhase), linesBefore,
                !offToken && offPhase == prof::kP0 && !linesBefore ? "PASS" : "CHECK (work done while off)");
    check(!offToken && offPhase == prof::kP0 && !linesBefore, "gp3: the profile off gives no token and logs nothing");

    prof::Config c;
    c.stats = true;
    c.splitPhases = true;  // (all seven phases: the order checked below)
    c.maskPhase = true;
    c.startAfterS = 0, c.phaseS = 2, c.cycles = 1, c.settleS = 0;
    if (!prof::start(g.device.Get(), g.queue.Get(), c)) {
        check(false, "gp2: the profile starts on WARP");
        return;
    }
    constexpr int kFrames = 160;  // 100 ms a frame on the test clock: 7 phases of 2 s = 140 frames, then as configured
    ComPtr<ID3D12CommandAllocator> alloc[kFrames];
    ComPtr<ID3D12GraphicsCommandList> list[kFrames];
    std::vector<int> phases;
    // The control: frame 30's second list is recorded then, its pairs ended, but submitted only at frame 35 (after its
    // frame's resolve at 33): read stale, its section (mask producers, used by nothing else) never timed.
    ComPtr<ID3D12CommandAllocator> lateAlloc;
    ComPtr<ID3D12GraphicsCommandList> late;
    g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&lateAlloc));
    g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, lateAlloc.Get(), nullptr, IID_PPV_ARGS(&late));
    late->Close();
    uint64_t staleBefore = 0;
    for (int f = 0; f < kFrames; ++f) {
        g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[f]));
        g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[f].Get(), nullptr, IID_PPV_ARGS(&list[f]));
        record(g, list[f].Get(), prof::kPerEye, prof::kAaEvaluate);
        list[f]->Close();
        ID3D12CommandList* run[] = {list[f].Get()};
        g.queue->ExecuteCommandLists(1, run);
        if (f == 30) {
            lateAlloc->Reset();
            late->Reset(lateAlloc.Get(), nullptr);
            record(g, late.Get(), prof::kMaskProducer);
            late->Close();
            staleBefore = prof::counts().stale;
        }
        if (f == 35) {
            ID3D12CommandList* lateRun[] = {late.Get()};
            g.queue->ExecuteCommandLists(1, lateRun);
        }
        g.wait();
        e.doubled += 1000;
        e.perEye += 140;
        phases.push_back(prof::frame(e, static_cast<uint64_t>(f) * 100));
    }
    g.wait();
    const prof::Counts n = prof::counts();
    // The phases in order (the frame's own phase: P0 from 0 s, P1 from 2 s, ... P5 from 10 s, P6 from 12 s, as
    // configured from 14 s)
    bool order = true;
    for (int f = 0; f < kFrames; ++f) {
        const int want = f < 140 ? f / 20 : 0;
        order = order && phases[f] == want;
    }
    const int secondLines = log_count("ms a frame: GPU busy") - base[1];
    const int phaseLines = log_count("d3d12 multiview: gpu profile: phase ") - base[2];
    const int summaryLines = log_count("d3d12 multiview: gpu profile: summary over 1 cycle(s)") - base[3];
    const int startLines = log_count("d3d12 multiview: gpu profile: on (mv12_gpu_profile=1)") - base[4];
    const int statsLines = log_count("pipeline statistics a frame (M)") - base[5];
    const int errors = g.errors();
    const bool read = n.slotsRead >= kFrames - 8 && n.pairsRead >= 2 * (kFrames - 8) &&
                      n.sectionN[prof::kPerEye] >= kFrames - 8 && n.sectionN[prof::kGameLists] >= kFrames - 8 &&
                      n.sectionMs[prof::kGameLists] > 0 && n.sectionMs[prof::kGameLists] >= n.sectionMs[prof::kPerEye];
    const bool lines = startLines == 1 && secondLines >= 8 && phaseLines == 7 && summaryLines == 1 && statsLines >= 8 &&
                       n.lines >= 8 && n.switches == 8 && n.summary;
    // (each piece named in the per-second line, the part timed on its own read)
    const std::string second = log_last("ms a frame: GPU busy");
    const bool pieces =
        n.sectionN[prof::kAaEvaluate] >= kFrames - 8 && n.sectionMs[prof::kAaEvaluate] > 0 &&
        n.sectionMs[prof::kAaEvaluate] <= n.sectionMs[prof::kPerEye] && second.find("evaluate") != std::string::npos &&
        second.find("scene copies") != std::string::npos && second.find("mask plain") != std::string::npos;
    const bool pass = read && lines && order && pieces && n.statsRead > 0 && !errors && n.full == 0;
    std::printf(
        "d3d12_multiview_gpu_profile gate GP2: frames=%llu slots_read=%llu pairs=%llu game_lists_ms=%.3f "
        "per_eye_ms=%.3f evaluate_ms=%.3f pieces=%d stats=%llu late=%llu lines=%d/%d/%d/%d order=%d errors=%d -> %s\n",
        static_cast<unsigned long long>(n.frames), static_cast<unsigned long long>(n.slotsRead),
        static_cast<unsigned long long>(n.pairsRead), n.sectionMs[prof::kGameLists], n.sectionMs[prof::kPerEye],
        n.sectionMs[prof::kAaEvaluate], pieces, static_cast<unsigned long long>(n.statsRead),
        static_cast<unsigned long long>(n.late), startLines, secondLines, phaseLines, summaryLines, order, errors,
        pass ? "PASS" : "CHECK (the pairs read, the lines, the phases' order or the debug layer)");
    check(read, "gp2: the timestamps resolve and are read a few frames late, by section");
    check(lines, "gp2: the start, per-second, phase and summary lines appear");
    check(order, "gp2: the phase cycle advances P0 to P6, then as configured");
    check(pieces, "gp2: a piece timed inside ours is read on its own and named in the per-second line");
    check(n.statsRead > 0 && statsLines >= 8, "gp2: the pipeline statistics are read and logged");
    check(!errors, "gp2: the debug layer reports no error");
    const bool lateStale = n.stale > staleBefore && n.sectionN[prof::kMaskProducer] == 0;
    std::printf(
        "d3d12_multiview_gpu_profile gate GP2 control: a list submitted after its frame's resolve: stale=%llu "
        "timed=%llu -> %s\n",
        static_cast<unsigned long long>(n.stale - staleBefore),
        static_cast<unsigned long long>(n.sectionN[prof::kMaskProducer]),
        lateStale ? "FAIL as it must" : "CHECK (a pair resolved before its list ran was read as a time)");
    check(lateStale, "gp2 control: a pair resolved before its list ran is stale, never a time");
    for (const char* needle : {"ms a frame: GPU busy", "gpu profile: phase P6", "summary over 1 cycle(s)"})
        std::printf("     log: %s\n", log_last(needle).c_str());
    prof::stop();
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    gp1_logic();
    gp4_mask_phase();
    gp2_warp();
    return test_result();
}
