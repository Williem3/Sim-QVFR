// ACC's API route: the render-thread CPU logs (A/B, rounds 4 and 5, windows) and their test facts.

#include "games/acc/api_focus/rt_cpu_logs.h"

#include <windows.h>
#include <d3d11_4.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <utility>
#include <cstdint>

#include "log.h"
#include "engine/ngx_dlss.h"
#include "games/qvfr_off.h"
#include "games/acc/api_focus/atlas.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/mvr_draw.h"
#include "games/acc/api_focus/rt_exact.h"
#include "games/acc/api_focus/shader_diag.h"

namespace acc {

RtAbTotals rtAbTotals[3];  // the session's, by phase (acc_rt_ab=2: [0] cuts ON, [1] OFF; =1: round 4's three)

int rtSettle = 0;

Rt5Totals rt5Totals[3];

rt::LoadBuckets rtWindowBuckets;

int64_t rtPhasePictured = -1;  // acc_rt_phase_pictures: the last phase (counted from the A/B's start) pictured

std::string picture_slug(const char* s) {
    std::string out;
    for (; *s; ++s)
        out += *s == ' ' ? '-' : (*s >= 'A' && *s <= 'Z') ? static_cast<char>(*s - 'A' + 'a') : *s;
    return out;
}

const char* rt_ab_phase_name(int phase) {
    if (rtAbMode == 3)
        return rt::round5_phase_name(phase);
    if (rtAbMode == 1)
        return rt::round4_phase_name(phase);
    return phase == 0 ? "cuts ON" : "cuts OFF";
}

void rt_ab_switch(int phase) {
    const uint64_t f = frame.load(std::memory_order_relaxed);
    const RtPhase& p = rtPhase;
    const int phases = rtAbClock.phases;
    if (p.frames && rtAbClock.phase >= 0) {
        const int ended = (phase + phases - 1) % phases;
        if (rtAbMode == 1 && ended >= 0 && ended < 3)
            rtPhasesDone |= 1u << ended;
        if (rtAbMode == 3 && ended >= 0 && ended < 3)
            rt5PhasesDone |= 1u << ended;
        const double n = static_cast<double>(p.frames);
        simqvfr::logf("acc rt ab: %s from frame %llu; the %s phase before it: %llu frames (the first frames after "
                      "its switch, gates and censuses left out): frame time %.2f ms, render-thread CPU in our hooks %.3f ms "
                      "a frame (observers %.3f, the cut's hooks %.3f), of it parameter buffers %.3f ms and the cut's "
                      "bound-state draws %.3f ms",
                      rt_ab_phase_name(phase), static_cast<unsigned long long>(f), rt_ab_phase_name(ended),
                      static_cast<unsigned long long>(p.frames), p.wallMs / n, (p.observerMs + p.cutMs) / n,
                      p.observerMs / n, p.cutMs / n, rtScale.ms(p.cbTicks) / n, rtScale.ms(p.cutTicks) / n);
        RtAbTotals& t = rtAbTotals[ended];
        t.frames += p.frames;
        t.wallMs += p.wallMs;
        t.cpuMs += p.observerMs + p.cutMs;
        bool all = true;
        for (int k = 0; k < phases; ++k)
            all = all && rtAbTotals[k].frames > 0;
        if (all) {
            std::string line;
            for (int k = 0; k < phases; ++k) {
                const RtAbTotals& x = rtAbTotals[k];
                char part[160];
                std::snprintf(part, sizeof(part), "%s%s %llu frames, frame time %.2f ms, render-thread CPU %.3f ms",
                              k ? "; " : "", rt_ab_phase_name(k), static_cast<unsigned long long>(x.frames),
                              x.wallMs / static_cast<double>(x.frames), x.cpuMs / static_cast<double>(x.frames));
                line += part;
            }
            const auto cpu = [](const RtAbTotals& x) { return x.cpuMs / static_cast<double>(x.frames); };
            if (rtAbMode == 3) {
                const double c0 = cpu(rtAbTotals[0]), c1 = cpu(rtAbTotals[1]), c2 = cpu(rtAbTotals[2]);
                simqvfr::logf("acc rt ab: so far: %s; fog keep saves %.3f ms a frame (%.1f%%), state once %.3f ms more "
                              "(%.1f%% of the fog keep phase's)", line.c_str(), c0 - c1, c0 > 0 ? 100.0 * (c0 - c1) / c0 : 0.0,
                              c1 - c2, c1 > 0 ? 100.0 * (c1 - c2) / c1 : 0.0);
            } else if (phases == 2) {
                const double cOn = cpu(rtAbTotals[0]), cOff = cpu(rtAbTotals[1]);
                simqvfr::logf("acc rt ab: so far: %s; the cuts save %.3f ms a frame (%.1f%%)", line.c_str(), cOff - cOn,
                              cOff > 0 ? 100.0 * (cOff - cOn) / cOff : 0.0);
            } else {
                const double c0 = cpu(rtAbTotals[0]), c1 = cpu(rtAbTotals[1]), c2 = cpu(rtAbTotals[2]);
                simqvfr::logf("acc rt ab: so far: %s; round 4 saves %.3f ms a frame (%.1f%%), of it MVR per draw to sticky "
                              "%.3f ms", line.c_str(), c0 - c2, c0 > 0 ? 100.0 * (c0 - c2) / c0 : 0.0, c1 - c2);
            }
        }
    } else {
        simqvfr::logf("acc rt ab: %s from frame %llu (the A/B's start: %.0f s each, %d phases, the first %d frames after "
                      "each switch left out)", rt_ab_phase_name(phase), static_cast<unsigned long long>(f),
                      rtAbClock.phaseMs / 1000, phases, rtAbMode == 3 ? rt::kRound5Settle : 30);
    }
    rtPhase = RtPhase{};
    rtSettle = rtAbMode == 3 ? rt::kRound5Settle : 30;
    char title[64];
    std::snprintf(title, sizeof(title), "CPU test: %s", rt_ab_phase_name(phase));
    simqvfr::games::test_label_set(title, rtAbMode == 3   ? "Round 5 render-thread cuts, 10 s each (acc_rt_ab=3)"
                                          : rtAbMode == 1 ? "Round 4 render-thread cuts, 30 s each (acc_rt_ab)"
                                                          : "Render-thread cuts, 30 s each (acc_rt_ab)");
}

void rt_frame_end() {
    const double nowMs = qpc_ms();
    if (rtSrvExactOn)
        srv_exact_trim(frame.load(std::memory_order_relaxed));
    if (rtScale.t0 == 0)
        rtScale.start(rt::ticks(), nowMs);
    const double cpu = windowObserverMs + windowMapMs, cut = cutHookMs;
    const uint64_t cbT = rtw.cbTicks;
    const uint64_t cutT = rtw.cutSlots + rtw.cutCbSet + rtw.cutFog + rtw.cutRs + rtw.cutMvrGets + rtw.cutMvrLookups +
                          rtw.cutMvrSets + rtw.cutNvOn + rtw.cutRestore + rtw.cutNvOff;
    // (round 5: the exact compare's frames and the pictures' left out too)
    const bool clean = rtLastFrameEnd > 0 && fs.frame == frame.load() && !fs.gateDue && !censusNow && !exactFrameNow &&
                       rtSkipFrames == 0;
    const double frameMs = nowMs - rtLastFrameEnd, hooksMs = (cpu - rtLastCpu) + (cut - rtLastCut);
    if (clean)
        rtWindowBuckets.add(rtDrawsFrame, frameMs, hooksMs);
    if (fs.frame == frame.load() && fs.gateDue)
        ++rtGates[rt5_slot()].gateFrames;
    if (exactFrameNow)
        ++rtExact[rt5_slot()].frames;
    if (rtAb && rtAbClock.phase >= 0 && clean) {
        if (rtSettle > 0) {
            --rtSettle;
        } else {
            ++rtPhase.frames;
            rtPhase.wallMs += frameMs;
            rtPhase.observerMs += cpu - rtLastCpu;
            rtPhase.cutMs += cut - rtLastCut;
            rtPhase.cbTicks += cbT - rtLastCb;
            rtPhase.cutTicks += cutT - rtLastCutTicks;
            if (rtAbMode == 3 && rt5PhaseNow >= 0 && rt5PhaseNow < 3) {
                Rt5Totals& x = rt5Totals[rt5PhaseNow];
                ++x.frames;
                x.draws += rtDrawsFrame;
                x.mvrDraws += rtMvrDrawsFrame;
                x.hooksMs += hooksMs;
                x.wallMs += frameMs;
                x.buckets.add(rtDrawsFrame, frameMs, hooksMs);
            }
        }
    }
    if (rtSkipFrames > 0)
        --rtSkipFrames;
    rtDrawsFrame = rtMvrDrawsFrame = 0;
    if (rtExactOn)
        exact_read_back();
    pool_topup(frame.load(std::memory_order_relaxed));
    rtLastFrameEnd = nowMs;
    rtLastCpu = cpu;
    rtLastCut = cut;
    rtLastCb = cbT;
    rtLastCutTicks = cutT;
    if (rtAb && (rtAbClock.phase >= 0 || (fs.frame == frame.load() && fs.base > 0))) {  // from the first scene frame
        bool switched = false;
        const int clockPhase = rtAbClock.at(nowMs, switched);
        const int phase = rtSteady ? 2 : clockPhase;  // (acc_rt_ab=4: "plus state once" throughout)
        if (switched) {
            sticky_flush(kStickyFrameEnd);  // (a phase may turn acc_rt_mvr_sticky off)
            state_put_back(kSoOff);         // (and acc_rt_state_once)
            mvr_plan_stale();               // (acc_mvr_late_twins: the early shaders' twins follow the phase)
            rt_ab_switch(phase);
        }
        rtPhaseNow = rtAbMode == 1 ? phase : -1;
        rt5PhaseNow = rtAbMode == 3 ? phase : -1;
        if (rtAbMode == 1) {  // round 4's phases; rounds 1-3 on throughout
            rtCutsNow = true;
            rt4Now = rt::round4_phase(phase);
            rt5Now = true;
            rt5FogKeepNow = rt5StateOnceNow = true;
        } else if (rtAbMode == 3) {  // acccpu3's: "Round 5 (cut)", "plus fog keep", "plus state once"
            const rt::Round5Phase p5 = rt::round5_phase(phase);
            rtCutsNow = p5.cuts;
            rt4Now = p5.cuts ? rt::Round4Phase{} : rt::Round4Phase{false, false};
            rt5Now = p5.round5;
            rt5FogKeepNow = p5.fogKeep;
            rt5StateOnceNow = p5.stateOnce;
        } else {
            rtCutsNow = phase == 0;
            rt4Now = rt::Round4Phase{};
            rt5Now = true;
            rt5FogKeepNow = rt5StateOnceNow = true;
        }
        // acc_rt_phase_pictures: an atlas picture halfway through each of the first nine phases (three rounds)
        if (rtPhasePicturesOn && rtAbMode == 3 && rtAbClock.startMs >= 0) {
            const double t = nowMs - rtAbClock.startMs;
            const int64_t idx = static_cast<int64_t>(t / rtAbClock.phaseMs);
            // (acc_rt_phase_picture_every N: every Nth phase over the whole run instead, up to acc_rt_picture_cap)
            const bool wanted = rtPhasePictureEvery > 0 ? idx % rtPhasePictureEvery == 0 : idx < 9;
            if (wanted && idx != rtPhasePictured && t - static_cast<double>(idx) * rtAbClock.phaseMs >= rtAbClock.phaseMs / 2) {
                rtPhasePictured = idx;
                rtPictureWanted = "acc-ab-round" + std::to_string(idx / 3 + 1) + "-" + picture_slug(rt_ab_phase_name(phase)) +
                                  "-frame" + std::to_string(frame.load(std::memory_order_relaxed) + 1);
            }
        }
    }
    if (rtMarkOn) {  // acc_rt_mark: Ctrl+Alt+K, the moment the user saw something: logged and pictured
        static bool markDown = false;
        const bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                          (GetAsyncKeyState('K') & 0x8000);
        if (held && !markDown) {
            const uint64_t f = frame.load(std::memory_order_relaxed);
            const char* ph = rtAb && rtAbClock.phase >= 0 ? rt_ab_phase_name(rtAbClock.phase) : "no A/B";
            simqvfr::logf("acc mark: frame %llu, phase %s", static_cast<unsigned long long>(f), ph);
            rtPictureWanted = "acc-mark-frame" + std::to_string(f + 1) + "-" + picture_slug(ph);
            std::thread([] { Beep(1320, 150); }).detach();
        }
        markDown = held;
    }
    {  // acc_rt_exact: the next frame an exact frame (every 300th, 150 after the gates'; not while copies wait)
        const uint64_t next = frame.load(std::memory_order_relaxed) + 1;
        exactFrameNow = rtExactOn && next >= 300 && next % 300 == 150 && !exactGpu.waiting;
    }
    {  // acc rt test INVALID: told in the headset every 10 s (over the A/B's own labels)
        static double lastInvalidMs = -1e9;
        if (!rtTestProblems.empty() && nowMs - lastInvalidMs > 10000) {
            lastInvalidMs = nowMs;
            simqvfr::games::test_label_set("CPU test INVALID", rtTestProblems.c_str());
        }
    }
}

// Why a vertex shader has no MVR twin (the "acc mvr no twin:" line)
const char* no_twin_why(void* vs) {
    if (mvrShunned.count(static_cast<ID3D11VertexShader*>(vs)))
        return "shunned (its view 1 found unzoomed by the raster probe)";
    bool code = false, early = false;
    {
        std::lock_guard guard(shaderMutex);
        code = shaderCode.count(vs) != 0;
        early = earlyShaders.count(vs) != 0;
    }
    if (!code)
        return lateTwinsOn ? "no code: made before D3D11's device creation was hooked (or by a device not hooked)"
                           : "no code: made before the session's shader hook (UE makes them with its device, before "
                             "xrCreateInstance; no D3D11 call gives a shader's code back)";
    if (early && !(lateTwinsOn && rtCutsNow && rt4Now.fixes))
        return "made before the session, its code kept: its twin off in this phase (round 4 off)";
    const auto it = mvrTwins.find(static_cast<ID3D11VertexShader*>(vs));
    if (it == mvrTwins.end())
        return early ? "made before the session, its code kept: no twin asked for yet" : "no twin asked for yet";
    if (!it->second)
        return "its twin refused (NVAPI or D3D11 refused the converted shader)";
    return "its twin made: left out for the frame's boxes or SMVR's layout";
}

// "acc mvr no twin:" once a window: the vertex shaders whose two-eye prepass/base draws went without a twin
static void rt_no_twin_log(double n) {
    if (noTwinStats.empty()) {
        simqvfr::log_line("acc mvr no twin: none this window");
        return;
    }
    std::vector<std::pair<void*, NoTwinStat>> rows(noTwinStats.begin(), noTwinStats.end());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.draws > b.second.draws; });
    uint64_t all = 0;
    for (const auto& r : rows)
        all += r.second.draws;
    std::string line;
    for (size_t k = 0; k < rows.size() && k < 24; ++k) {
        const NoTwinStat& st = rows[k].second;
        char layout[48];
        if (st.layoutElems >= 0)
            std::snprintf(layout, sizeof(layout), "layout %d elements", st.layoutElems);
        else
            std::snprintf(layout, sizeof(layout), "layout unknown (made before our hook)");
        char part[400];
        std::snprintf(part, sizeof(part), "%svs %p: %.1f draws a frame (%s), counts %u-%u, %s, %s", k ? "; " : "", rows[k].first,
                      static_cast<double>(st.draws) / n,
                      st.base && st.prepass ? "prepass and base" : st.base ? "base pass" : "prepass", st.minCount,
                      st.maxCount, layout, no_twin_why(rows[k].first));
        line += part;
    }
    simqvfr::logf("acc mvr no twin: %zu vertex shaders, %.1f draws a frame (their room redraws); %llu shaders kept before the "
                  "session (acc_mvr_late_twins %s), %.1f MVR draws a frame of theirs: %s",
                  rows.size(), static_cast<double>(all) / n, static_cast<unsigned long long>(earlyKept),
                  lateTwinsOn ? "on" : "off", static_cast<double>(rtw.lateTwinDraws) / n, line.c_str());
    noTwinStats.clear();
}

// "acc rt test:" the run's self-check: at the first window on track (the static checks), then once the A/B has run all
// three phases (the whole check); INVALID also shown in the headset, every 10 s (rt_frame_end)
uint64_t rtChecksMade() {
    return rtCheckInfo.checked + rtCheckPlan.checked + rtCheckSticky.checked + rtCheckUpload.checked + rtCheckRecord.checked;
}

rt::Round4TestFacts rt_test_facts(bool full) {
    rt::Round4TestFacts f;
    f.abMode = rtAbMode;
    f.phasesDone = rtPhasesDone;
    std::memcpy(f.uses, rtPhaseUses, sizeof(f.uses));
    const bool keys[6] = {rtBufInfoOn, rtMvrPlanOn, rtMvrStickyOn, rtUploadReuseOn, rtRecordLeanOn, lateTwinsOn};
    std::memcpy(f.keys, keys, sizeof(keys));
    f.earlyShaders = earlyKept;
    f.multiView = rtMultiViewSeen;
    f.dlss = simqvfr::ngx::built_in();
    f.checkOn = rtCheck;
    f.checked = rtChecksMade();
    f.full = full;
    return f;
}

void rt_test_log(const rt::Round4TestFacts& f, const char* when) {
    rtTestProblems = rt::round4_test_problems(f);
    std::string uses;
    for (int ph = 0; ph < 3; ++ph) {
        char part[160];
        std::snprintf(part, sizeof(part), "%s%s %llu/%llu/%llu/%llu/%llu/%llu", ph ? ", " : "", rt::round4_phase_name(ph),
                      static_cast<unsigned long long>(f.uses[ph][0]), static_cast<unsigned long long>(f.uses[ph][1]),
                      static_cast<unsigned long long>(f.uses[ph][2]), static_cast<unsigned long long>(f.uses[ph][3]),
                      static_cast<unsigned long long>(f.uses[ph][4]), static_cast<unsigned long long>(f.uses[ph][5]));
        uses += part;
    }
    if (rtTestProblems.empty())
        simqvfr::logf("acc rt test: valid (%s; uses by phase, buffer_info/mvr_plan/mvr_sticky/upload_reuse/record_lean/late "
                      "twins: %s; checks made %llu; MVR or SMVR %s; DLSS built in %s)",
                      when, uses.c_str(), static_cast<unsigned long long>(f.checked), f.multiView ? "yes" : "not yet",
                      f.dlss ? "yes" : "no");
    else
        simqvfr::logf("acc rt test: INVALID (%s) (%s; uses by phase: %s)", rtTestProblems.c_str(), when, uses.c_str());
}

rt::Round5TestFacts rt5_test_facts(bool full) {
    rt::Round5TestFacts f;
    f.abMode = rtAbMode;
    f.steady = rtSteady;
    f.phasesDone = rt5PhasesDone;
    std::memcpy(f.uses, rt5Uses, sizeof(f.uses));
    for (int ph = 0; ph < 3; ++ph) {
        for (int k = 0; k < RtGateTally::kKinds; ++k)
            f.gates[ph] += rtGates[ph].runs[k];
        f.exact[ph] = rtExact[ph].compared;
    }
    const bool keys[rt::Round5TestFacts::kFixes] = {rtClockLeanOn,   rtDispatchCutOn, rtUploadRingOn,
                                                    rtUploadTopupOn, rtLayoutFastOn,  rtFogKeepOn, rtStateOnceOn};
    std::memcpy(f.keys, keys, sizeof(keys));
    f.multiView = rtMultiViewSeen;
    f.dlss = simqvfr::ngx::built_in();
    f.checkOn = rtCheck;
    f.checked = rtChecksMade() + rtCheckRound5.checked + rtCheckState.checked;
    f.full = full;
    return f;
}

void rt5_test_log(const rt::Round5TestFacts& f, const char* when) {
    rtTestProblems = rt::round5_test_problems(f);
    std::string uses;
    for (int ph = 0; ph < 3; ++ph) {
        char part[200];
        std::snprintf(part, sizeof(part), "%s%s %llu/%llu/%llu/%llu/%llu/%llu/%llu (gates %llu, exact %llu)", ph ? ", " : "",
                      rt::round5_phase_name(ph), static_cast<unsigned long long>(f.uses[ph][0]),
                      static_cast<unsigned long long>(f.uses[ph][1]), static_cast<unsigned long long>(f.uses[ph][2]),
                      static_cast<unsigned long long>(f.uses[ph][3]), static_cast<unsigned long long>(f.uses[ph][4]),
                      static_cast<unsigned long long>(f.uses[ph][5]), static_cast<unsigned long long>(f.uses[ph][6]),
                      static_cast<unsigned long long>(f.gates[ph]), static_cast<unsigned long long>(f.exact[ph]));
        uses += part;
    }
    if (rtTestProblems.empty())
        simqvfr::logf("acc rt test: valid (%s; uses by phase, clock_lean/dispatch_cut/upload_ring/upload_topup/layout_fast/fog_twin_keep/state_once: "
                      "%s; checks made %llu; MVR or SMVR %s; DLSS built in %s)",
                      when, uses.c_str(), static_cast<unsigned long long>(f.checked), f.multiView ? "yes" : "not yet",
                      f.dlss ? "yes" : "no");
    else
        simqvfr::logf("acc rt test: INVALID (%s) (%s; uses by phase: %s)", rtTestProblems.c_str(), when, uses.c_str());
}

static void rt_test_check(double n) {
    if (mvrDraws || smvrDraws)
        rtMultiViewSeen = true;
    if (!rtAb && !rtCheck)
        return;  // (not a test run)
    if (rtAbMode == 3) {  // round 5's run: its own self-check, every window from the first on track (acccpu3b: a short
                          // run has it too) and at the session's end (api_focus_stop)
        const bool onTrack = static_cast<double>(rtw.cutBoundDraws) / n > 100;
        if (!rtTestStaticDone && !onTrack)
            return;
        rtTestStaticDone = true;
        bool evidence = rtSteady || rt5PhasesDone == 7;
        for (int ph = rtSteady ? 2 : 0; ph < 3 && evidence; ++ph) {
            uint64_t gates = 0;
            for (int k = 0; k < RtGateTally::kKinds; ++k)
                gates += rtGates[ph].runs[k];
            evidence = gates && rtExact[ph].compared;
        }
        if (evidence)
            rtTestFullDone = true;
        rt5_test_log(rt5_test_facts(evidence),
                     evidence ? "this window: the whole check (each phase had a gate and an exact compare)"
                              : "this window: the static checks; the whole check once each phase has a gate and an exact "
                                "compare");
        return;
    }
    const bool onTrack = static_cast<double>(rtw.cutBoundDraws) / n > 100;
    if (!rtTestStaticDone && onTrack) {
        rtTestStaticDone = true;
        rt_test_log(rt_test_facts(false), "the first window on track: the static checks; the whole check after the A/B's "
                                          "first round of three phases");
    }
    if (!rtTestFullDone && rtPhasesDone == 7) {
        rtTestFullDone = true;
        rt_test_log(rt_test_facts(true), "after the A/B's first round of three phases");
    }
}

// Round 4's lines in the 900-frame block (each starts with its words, for a search): "acc rt round 4:", "acc rt check:",
// "acc rt layout verify failures:", "acc rt cut hooks besides:", "acc rt two-eye recording:"
void rt_round4_log(double n) {
    const RtWindow& w = rtw;
    const auto per = [n](uint64_t c) { return static_cast<double>(c) / n; };
    const auto ms = [n](uint64_t t) { return rtScale.ms(t) / n; };
    const auto us = [](uint64_t t, uint64_t k) { return k ? rtScale.ms(t) * 1000 / static_cast<double>(k) : 0.0; };
    simqvfr::logf("acc rt round 4: keys now buffer_info %d, mvr_plan %d, mvr_sticky %d, upload_reuse %d, record_lean %d%s%s; "
                  "buffer_info: %.1f two-eye slot looks a frame (%.2f us each, %.1f kept as nothing to do, %.1f answers kept), "
                  "View tests %.1f made, %.1f kept; mvr_plan: %.1f plans a frame (%.2f us each, %.1f resolved again), boxes "
                  "decided once %.1f times; mvr_sticky: %.1f MVR draws kept their state, %.1f sets left out, %.1f put backs "
                  "(%.2f us each); upload_reuse: %.1f refilled (%.2f us each) against %.1f made (%.2f us each), %.1f "
                  "refused, %zu let-go buffers held; record_lean: %.1f draws recorded, %.1f views' resources from the cache",
                  rt_bufinfo() ? 1 : 0, rt_mvr_plan() ? 1 : 0, rt_mvr_sticky() ? 1 : 0, rt_upload_reuse() ? 1 : 0,
                  rt_record_lean() ? 1 : 0, rtAbMode == 1 ? ", A/B phase " : "",
                  rtAbMode == 1 && rtAbClock.phase >= 0 ? rt::round4_phase_name(rtAbClock.phase) : "",
                  per(w.infoSlotLooks), us(w.infoTicks, w.infoSlotLooks), per(w.infoNoneHits), per(w.infoNoneSet),
                  per(w.infoViewTests), per(w.infoViewCached), per(w.planHits + w.planMisses),
                  us(w.planTicks, w.planHits + w.planMisses), per(w.planMisses), per(w.boxesSkipped), per(w.stickyKept),
                  per(w.stickySetsSkipped), per(w.stickyFlushes), us(w.stickyFlushTicks, w.stickyFlushes), per(w.reuses),
                  us(w.reuseTicks, w.reuses), per(w.uploads), us(w.uploadTicks, w.uploads), per(w.reuseRefused), cbFreeCount,
                  per(w.recDraws), per(w.recCached));
    if (w.stickyFlushes) {
        std::string why;
        for (int k = 0; k < kStickyWhyCount; ++k)
            if (w.flushWhy[k]) {
                char part[96];
                std::snprintf(part, sizeof(part), "%s%s %.1f", why.empty() ? "" : ", ", kStickyWhy[k], per(w.flushWhy[k]));
                why += part;
            }
        simqvfr::logf("acc rt round 4: mvr_sticky's put backs a frame, by what came next: %s", why.c_str());
    }
    if (rtCheck) {
        const rt::DiffNotes* const notes[5] = {&rtCheckInfo, &rtCheckPlan, &rtCheckSticky, &rtCheckUpload, &rtCheckRecord};
        const char* const names[5] = {"buffer_info", "mvr_plan", "mvr_sticky", "upload_reuse", "record_lean"};
        std::string line;
        for (int k = 0; k < 5; ++k) {
            char part[96];
            std::snprintf(part, sizeof(part), "%s%s checked %llu, differ %llu", k ? "; " : "", names[k],
                          static_cast<unsigned long long>(notes[k]->checked), static_cast<unsigned long long>(notes[k]->differ));
            line += part;
        }
        simqvfr::logf("acc rt check: since the start (every 16th use made the old way too): %s", line.c_str());
        static unsigned printed[5] = {};
        for (int k = 0; k < 5; ++k)
            for (; printed[k] < notes[k]->kept; ++printed[k])
                simqvfr::logf("acc rt check: %s differs (%u of the first %u): %s", names[k], printed[k] + 1,
                              rt::DiffNotes::kKeep, notes[k]->first[printed[k]].c_str());
    }
    {  // the layout scans' failures: the five most a frame
        static const char* const kReason[4] = {"its entry sized apart", "25-50% of the floats changed",
                                               "50-90% of the floats changed", "over 90% of the floats changed"};
        static const char* const kSize[8] = {"<=256 B", "<=1 KB", "<=4 KB", "<=16 KB", "<=64 KB", "<=256 KB", "<=1 MB", "larger"};
        struct Row {
            uint64_t count;
            int reason, size;
        };
        std::vector<Row> rows;
        for (int r = 0; r < 4; ++r)
            for (int z = 0; z < 8; ++z)
                if (w.layoutFailBy[r][z])
                    rows.push_back({w.layoutFailBy[r][z], r, z});
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.count > b.count; });
        std::string line;
        for (size_t k = 0; k < rows.size() && k < 5; ++k) {
            char part[128];
            std::snprintf(part, sizeof(part), "%s%s, %s: %.1f a frame", k ? "; " : "", kReason[rows[k].reason],
                          kSize[rows[k].size], per(rows[k].count));
            line += part;
        }
        simqvfr::logf("acc rt layout verify failures: %.1f a frame (the full scan made instead); the most: %s",
                      per(w.layoutFails), line.empty() ? "none" : line.c_str());
    }
    {  // the cut's hooks outside the bound-state path, and the clocks' own cost
        static double tickNs = -1, qpcNs = -1;
        if (tickNs < 0) {
            const double q0 = qpc_ms();
            const uint64_t t0 = rt::ticks();
            uint64_t sink = 0;
            for (int i = 0; i < 1000; ++i)
                sink += rt::ticks();
            const uint64_t t1 = rt::ticks();
            const double q1 = qpc_ms();
            double qs = 0;
            for (int i = 0; i < 1000; ++i)
                qs += qpc_ms();
            const double q2 = qpc_ms();
            tickNs = rtScale.ms(t1 - t0) * 1e6 / 1000 + (sink == 1 ? 1e-9 : 0);
            qpcNs = (q2 - q1) * 1e6 / 1000 + (qs == 0 ? 1e-9 : 0);
            (void)q0;
        }
        const uint64_t restBefore = w.hookBefore > w.hookNewFrame + w.hookGpu ? w.hookBefore - w.hookNewFrame - w.hookGpu : 0;
        const uint64_t restorePieces = w.cutRestore + w.cutNvOff;
        const uint64_t restAfter = w.hookAfter > restorePieces ? w.hookAfter - restorePieces : 0;
        // QPC reads: each ObserverClock reads it twice; a draw's cut hooks hold four (before) and four (after)
        const double clocks = (static_cast<double>(w.hookDraws + w.hookAfters) * 4 + windowObserverCalls * 2) / n;
        simqvfr::logf("acc rt cut hooks besides: per frame the lock %.3f ms (before %.1f, after %.1f a frame), "
                      "new_frame_if_needed %.3f ms, the GPU timer's labels %.3f ms, the draw hook's rest %.3f ms, the "
                      "after hook's rest %.3f ms, the dispatches' cut hooks %.3f ms; on_bind %.3f ms (%.1f binds), "
                      "viewports/scissors hooks %.3f ms (%.1f); the clocks: a tick read %.1f ns, a QPC read %.1f ns, "
                      "%.0f QPC reads a frame in the observers' clocks = %.3f ms",
                      ms(w.hookLock + w.hookAfterLock), per(w.hookDraws), per(w.hookAfters), ms(w.hookNewFrame),
                      ms(w.hookGpu), ms(restBefore), ms(restAfter), ms(w.hookDispatch), ms(w.hookBind), per(w.hookBinds),
                      ms(w.hookVp), per(w.hookVps), tickNs, qpcNs, clocks, clocks * qpcNs / 1e6);
    }
    rt_no_twin_log(n);
    rt_test_check(n);
    {
        const uint64_t d = w.recDraws;
        simqvfr::logf("acc rt two-eye recording: %.1f draws a frame, us a draw: state reads %.2f (shaders, targets, input "
                      "assembly), constant buffers %.2f (mirrors mapped), inputs %.2f, samplers %.2f, the rest %.2f "
                      "(rasterizer, blend, depth, the draw); record_lean %s",
                      per(d), us(w.recState, d), us(w.recCbs, d), us(w.recSrvs, d), us(w.recSamplers, d), us(w.recRest, d),
                      rt_record_lean() ? "on" : "off");
    }
}

// Round 5's lines in the 900-frame block (each starts with its words, for a search): "acc rt round 5:", "acc rt dispatch
// cut:", "acc rt per-eye redraw:", "acc rt load buckets:", "acc rt per 1000 draws:", "acc rt light gates:", "acc rt
// exact:", "acc rt check: round5"
// A line longer than the log's 2048 bytes is written as several, each after the first headed "<its words> (continued):",
// split at a "; " where one falls in the second half (acccpu3: a census line over 2048 bytes lost its end and glued the
// next line onto it)
void log_long(const std::string& s) {
    constexpr size_t kMax = 1900;
    if (s.size() <= kMax) {
        simqvfr::log_line(s.c_str());
        return;
    }
    const size_t colon = s.find(": ");
    const std::string head = colon != std::string::npos && colon < 60 ? s.substr(0, colon) : std::string("acc");
    size_t at = 0;
    while (at < s.size()) {
        size_t len = std::min(kMax, s.size() - at);
        if (at + len < s.size()) {
            const size_t cut = s.rfind("; ", at + len);
            if (cut != std::string::npos && cut > at + kMax / 2)
                len = cut + 2 - at;
        }
        const std::string part = at == 0 ? s.substr(at, len) : head + " (continued): " + s.substr(at, len);
        simqvfr::log_line(part.c_str());
        at += len;
    }
}

void rt_round5_log(double n) {
    const RtWindow& w = rtw;
    const auto per = [n](uint64_t c) { return static_cast<double>(c) / n; };
    const auto us = [](uint64_t t, uint64_t k) { return k ? rtScale.ms(t) * 1000 / static_cast<double>(k) : 0.0; };
    char b[1400];
    // The clocks: what a read costs here (a few reads of each, timed by the other)
    double tickNs = 0, qpcNs = 0;
    {
        const double q0 = qpc_ms();
        uint64_t sink = 0;
        for (int i = 0; i < 64; ++i)
            sink += rt::ticks();
        const double q1 = qpc_ms();
        const uint64_t t0 = rt::ticks();
        double qs = 0;
        for (int i = 0; i < 64; ++i)
            qs += qpc_ms();
        const uint64_t t1 = rt::ticks();
        tickNs = (q1 - q0) * 1e6 / 64 + (sink == 1 ? 1e-9 : 0);
        qpcNs = rtScale.ms(t1 - t0) * 1e6 / 64 + (qs == 0 ? 1e-9 : 0);
    }
    static uint64_t leanSeen = 0, qpcSeen = 0;
    const uint64_t lean = rtLeanClocks - leanSeen, qpcC = rtQpcClocks - qpcSeen;
    leanSeen = rtLeanClocks;
    qpcSeen = rtQpcClocks;
    const double readsMs = (per(lean) * 2 * tickNs + per(qpcC) * 2 * qpcNs) / 1e6;
    const uint64_t made = w.uploads, refilled = w.reuses;
    std::snprintf(b, sizeof(b),
                  "acc rt round 5: keys now clock_lean %d, dispatch_cut %d, upload_ring %d (left out), upload_topup %d, "
                  "layout_fast %d, srv_exact %d, same_frame_exact %d%s%s; clocks: %.0f lean and %.0f QPC a frame (a tick "
                  "read %.1f ns, a QPC read %.1f ns: %.4f ms a frame in reads); layout_fast: %.1f scans asked of the layout "
                  "entry first a frame, %.1f held, %.1f didn't; layout scans %.2f us each (%.1f a frame); uploads: %.1f "
                  "refilled, %.1f made a frame: refill share %.1f%%; the top-up let go %.1f copies a frame, the free list "
                  "%zu buffers (%.2f MB); srv_exact: %zu views held (resources), %zu (fog answers), %llu let go, %llu "
                  "cleared at the bound; same frame: %llu copies not reused for another value map since the start",
                  rt_clock_lean() ? 1 : 0, rt_dispatch_cut() ? 1 : 0, rtUploadRingOn ? 1 : 0, rt_upload_topup() ? 1 : 0,
                  rt_layout_fast() ? 1 : 0, rtSrvExactOn ? 1 : 0, rtSameFrameExactOn ? 1 : 0,
                  rtAbMode == 3 ? ", A/B phase " : "",
                  rtAbMode == 3 && rtAbClock.phase >= 0 ? rt::round5_phase_name(rtAbClock.phase) : "", per(lean), per(qpcC),
                  tickNs, qpcNs, readsMs, per(w.layoutFirstHits + w.layoutFirstFails), per(w.layoutFirstHits),
                  per(w.layoutFirstFails), us(w.layoutTicks, w.layoutHits), per(w.layoutHits), per(refilled), per(made),
                  made + refilled ? 100.0 * static_cast<double>(refilled) / static_cast<double>(made + refilled) : 0.0,
                  per(w.topupLetGo), cbFreeCount, cbFreeBytes / 1048576.0, srvResourceHeld.size(), srvIsFogHeld.size(),
                  static_cast<unsigned long long>(srvExactEvicted), static_cast<unsigned long long>(srvExactCleared),
                  static_cast<unsigned long long>(sameFrameStampMisses));
    simqvfr::log_line(b);
    {
        const uint64_t d = w.dspCut;
        std::snprintf(b, sizeof(b),
                      "acc rt dispatch cut: %.1f dispatch hooks a frame (the cut on), %.1f dispatches cut; us per hook: "
                      "state reads %.2f (the views, b0-13, the eye); us per dispatch cut: last output %.2f, value map %.2f, "
                      "focus_cbs %.2f (%.2f calls, %.2f scans, %.2f uploads, %.0f bytes hashed), fog volume swaps %.2f "
                      "(%.2f swapped), sets %.2f, the dispatch %.2f, restore %.2f (%.1f a frame); dispatch_cut %s",
                      per(w.dspCount), per(d), us(w.dspRead, w.dspCount), us(w.dspLastOut, d), us(w.dspMap, d),
                      us(w.dspCbs, d), d ? static_cast<double>(w.dspCbCalls) / d : 0.0,
                      d ? static_cast<double>(w.dspCbScans) / d : 0.0, d ? static_cast<double>(w.dspCbUploads) / d : 0.0,
                      d ? static_cast<double>(w.dspCbBytes) / d : 0.0, us(w.dspFog, d),
                      d ? static_cast<double>(w.dspFogSwaps) / d : 0.0, us(w.dspSets, d), us(w.dspDispatch, d),
                      us(w.dspRestore, w.dspRestores), per(w.dspRestores), rt_dispatch_cut() ? "on" : "off");
        simqvfr::log_line(b);
    }
    {
        const uint64_t d = w.eyeRedraws;
        const auto each = [d](uint64_t c) { return d ? static_cast<double>(c) / d : 0.0; };
        std::string kinds;
        for (int k = 0; k < 6; ++k) {
            char part[96];
            std::snprintf(part, sizeof(part), "%s%s %.1f (%.2f us)", k ? ", " : "", kPassKinds[k], per(w.kindCount[k]),
                          us(w.kindTicks[k], w.kindCount[k]));
            kinds += part;
        }
        std::snprintf(b, sizeof(b),
                      "acc rt per-eye redraw: %.1f a frame; us each: flush_batch %.2f, value map %.2f, twin lookups %.2f, "
                      "state reads %.2f, focus_cbs %.2f, sets %.2f, draw %.2f, restore %.2f; focus_cbs per redraw: same "
                      "frame %.2f, memo %.2f, layout %.2f, ops %.2f, worked out %.2f, uploaded %.2f; by kind, a frame (us "
                      "each): %s (fog: in \"acc rt dispatch cut:\")",
                      per(d), us(w.eyeFlush, d), us(w.eyeMap, d), us(w.eyeTwins, d), us(w.eyeReads, d), us(w.eyeCbs, d),
                      us(w.eyeSets, d), us(w.eyeDraw, d), us(w.eyeRestore, d), each(w.eyePath[kCbPathSame]),
                      each(w.eyePath[kCbPathMemo]), each(w.eyePath[kCbPathLayout]), each(w.eyePath[kCbPathOps]),
                      each(w.eyePath[kCbPathFull]), each(w.eyeUploads), kinds.c_str());
        simqvfr::log_line(b);
    }
    {  // acccpu3 change A: "acc rt state once:"
        std::string why, fell;
        for (int k = 0; k < kSoWhyCount; ++k)
            if (w.soWhy[k]) {
                char p[80];
                std::snprintf(p, sizeof(p), "%s%s %.1f", why.empty() ? "" : ", ", kSoWhyNames[k], per(w.soWhy[k]));
                why += p;
            }
        uint64_t fellAll = 0;
        for (int k = 0; k < kSoFellCount; ++k) {
            fellAll += w.soFell[k];
            char p[80];
            std::snprintf(p, sizeof(p), "%s%s %.1f", k ? ", " : "", kSoFellNames[k], per(w.soFell[k]));
            fell += p;
        }
        const double leftOut = w.soOldPutBacks > w.soPutBacks ? per(w.soOldPutBacks - w.soPutBacks) : 0.0;
        std::snprintf(b, sizeof(b),
                      "acc rt state once: %.1f draws a frame (acc_rt_state_once %s now), %.1f reused (nothing of the cut's "
                      "constant buffers, fog views, viewports set: the context held them), %.1f with the slot work left out "
                      "(the same signature); %.1f put-backs left out (the old way %.1f, made %.1f: %s); set calls %.1f a "
                      "frame (the old way's sets and put-backs %.1f); the game's binds over ours %.1f; %.1f fell back (%s); "
                      "its own time %.3f ms a frame; check: %llu compared, differ %llu",
                      per(w.soDraws), rt_state_once() ? "on" : "off", per(w.soNothingSet), per(w.soSigSame), leftOut,
                      per(w.soOldPutBacks), per(w.soPutBacks), why.empty() ? "none" : why.c_str(), per(w.soSets),
                      per(w.soOldSets), per(w.soBindsOver), per(fellAll), fell.c_str(), rtScale.ms(w.soTicks) / n,
                      static_cast<unsigned long long>(rtCheckState.checked), static_cast<unsigned long long>(rtCheckState.differ));
        simqvfr::log_line(b);
        static unsigned soPrinted = 0;
        for (; soPrinted < rtCheckState.kept; ++soPrinted)
            log_long("acc rt state once: check differs (" + std::to_string(soPrinted + 1) + "): " + rtCheckState.first[soPrinted]);
    }
    if (rtCensusOn) {  // acccpu3 own room: "acc rt own room census:"
        log_long(roomCensus.frames() ? roomCensus.line() : "acc rt own room census: no gate frames in this window");
        roomCensus.window_reset();
    }
    {  // acccpu3
        std::snprintf(b, sizeof(b),
                      "acc rt fog twins: %.2f made a frame, %.2f kept (acc_rt_fog_twin_keep %s now; %llu made since the start)",
                      per(w.fogMade), per(w.fogKept), rt_fog_keep() ? "on" : "off",
                      static_cast<unsigned long long>(totals.fogTwins));
        simqvfr::log_line(b);
        std::snprintf(b, sizeof(b),
                      "acc rt focus passes: AO: ACC drew it for the eyes %.2f times a frame; the focus views got it resampled "
                      "from the eye %.2f, drawn again %.2f (the per-eye redraw's \"AO\" counts only those drawn again); "
                      "reflections (the tracing pass): ACC traced %.2f a frame; the focus views got it resampled %.2f, hybrid "
                      "%.2f, traced again %.2f; float passes reading the eye's HZB not taken for the tracing pass %.2f a frame",
                      per(w.aoSeen), per(w.aoResampled), per(w.aoAgain), per(w.traceSeen), per(w.traceResampled),
                      per(w.traceHybrid), per(w.traceAgain), per(w.hzbNotTaken));
        simqvfr::log_line(b);
        std::string line;
        for (int c = 0; c < kCallerCount; ++c) {
            std::string parts;
            for (int k = 0; k < rt::kClassCount; ++k)
                if (w.cbBy[c][k]) {
                    char q[160];
                    std::snprintf(q, sizeof(q), "%s%s %.1f calls (%.1f rewritten) %.3f ms", parts.empty() ? "" : ", ",
                                  rt::draw_class_name(k), per(w.cbBy[c][k]), per(w.cbByRewritten[c][k]),
                                  rtScale.ms(w.cbByTicks[c][k]) / n);
                    parts += q;
                }
            if (!parts.empty())
                line += std::string(line.empty() ? "" : " | ") + kCbCallerNames[c] + ": " + parts;
        }
        log_long("acc rt cb by class: a frame (focus_cb calls with a buffer, by caller and the draw's class; those that "
                 "rewrote; their time): " + (line.empty() ? std::string("none") : line));
        const BoxCensus& bc = boxCensus;
        if (bc.frames) {
            const double f = static_cast<double>(bc.frames);
            std::string sizes;
            for (const auto& [bytes, calls] : bc.sizes) {
                char q[48];
                std::snprintf(q, sizeof(q), "%s%zu B %.1f", sizes.empty() ? "" : ", ", bytes, static_cast<double>(calls) / f);
                sizes += q;
            }
            std::string paths;
            for (int k = 1; k < kCbPathCount; ++k)
                if (bc.byPath[k]) {
                    char q[48];
                    std::snprintf(q, sizeof(q), "%s%s %.1f", paths.empty() ? "" : ", ", kCbPathNames[k],
                                  static_cast<double>(bc.byPath[k]) / f);
                    paths += q;
                }
            log_long("acc rt boxes: (the 36-vertex depth-only boxes' parameter buffers, " + std::to_string(bc.frames) +
                     " gate frames) a frame: " + std::to_string(static_cast<int>(bc.calls / f + 0.5)) + " focus_cb calls, " +
                     std::to_string(static_cast<int>(bc.distinctSrc / f + 0.5)) + " distinct contents in, " +
                     std::to_string(static_cast<int>(bc.distinctOut / f + 0.5)) + " distinct out (of " +
                     std::to_string(static_cast<int>(bc.outHashed / f + 0.5)) + " worked out); rewritten " +
                     std::to_string(static_cast<int>(bc.rewritten / f + 0.5)) + "; paths " + paths + "; sizes " + sizes +
                     "; rewrites that change nothing " + std::to_string(bc.changed.unchanged) + " of " +
                     std::to_string(bc.changed.rewrites) + ", floats changed per rewrite " +
                     (bc.changed.rewrites ? std::to_string(static_cast<double>(bc.changed.floatsChanged) /
                                                           static_cast<double>(bc.changed.rewrites))
                                          : std::string("0")) +
                     "; the floats changed most (float4 register.component, times, a value before -> after): " +
                     bc.changed.text(12));
        }
        if (stateRepeatFrames) {
            const double f = static_cast<double>(stateRepeatFrames);
            const auto part = [f](const rt::RepeatRun& r, const char* what) {
                char q[200];
                std::snprintf(q, sizeof(q), "%s %.0f draws a frame, %.0f the same bound state as the cut draw before (%.1f%%), "
                              "the longest run %llu", what, static_cast<double>(r.draws) / f, static_cast<double>(r.repeats) / f,
                              r.draws ? 100.0 * static_cast<double>(r.repeats) / static_cast<double>(r.draws) : 0.0,
                              static_cast<unsigned long long>(r.longest));
                return std::string(q);
            };
            log_long("acc rt state repeat: (the cut's draws, " + std::to_string(stateRepeatFrames) + " gate frames; the "
                     "constant buffers and ranges, pixel views, viewport, cut key and targets; shaders not observed) " +
                     part(stateRepeat[0], "one-eye:") + "; " + part(stateRepeat[1], "two-eye:"));
        }
        boxCensus = BoxCensus{};
        stateRepeat[0] = stateRepeat[1] = rt::RepeatRun{};
        stateRepeatFrames = 0;
        stateRepeatFrame = ~0ull;
    }
    log_long("acc rt load buckets: this window (frames without a gate, census, exact compare or picture): " +
             rtWindowBuckets.text());
    rtWindowBuckets.clear();
    if (rtAbMode == 3) {
        std::string line;
        for (int ph = 0; ph < 3; ++ph)
            if (rt5Totals[ph].frames)
                line += std::string(line.empty() ? "" : " | ") + rt::round5_phase_name(ph) + ": " + rt5Totals[ph].buckets.text();
        if (!line.empty())
            log_long("acc rt load buckets: by A/B phase since the start: " + line);
        line.clear();
        for (int ph = 0; ph < 3; ++ph) {
            const Rt5Totals& x = rt5Totals[ph];
            if (!x.frames)
                continue;
            const double f = static_cast<double>(x.frames);
            char part[400];
            std::snprintf(part, sizeof(part),
                          "%s%s: %llu frames, %.0f game draws and %.0f MVR draws a frame, frame time %.2f ms, hooks %.3f ms "
                          "a frame = %.3f ms per 1000 game draws, %.3f ms per 1000 MVR draws",
                          line.empty() ? "" : "; ", rt::round5_phase_name(ph), static_cast<unsigned long long>(x.frames),
                          static_cast<double>(x.draws) / f, static_cast<double>(x.mvrDraws) / f, x.wallMs / f, x.hooksMs / f,
                          x.draws ? x.hooksMs * 1000 / static_cast<double>(x.draws) : 0.0,
                          x.mvrDraws ? x.hooksMs * 1000 / static_cast<double>(x.mvrDraws) : 0.0);
            line += part;
        }
        if (!line.empty())
            log_long("acc rt per 1000 draws: since the start, by A/B phase: " + line);
    }
    {
        std::string line;
        for (int s = 0; s < 4; ++s) {
            const RtGateTally& t = rtGates[s];
            uint64_t runs = 0;
            for (int k = 0; k < RtGateTally::kKinds; ++k)
                runs += t.runs[k];
            if (!runs && !t.gateFrames)
                continue;
            char part[600];
            int at = std::snprintf(part, sizeof(part), "%s%s: %llu gate frames", line.empty() ? "" : " | ",
                                   s < 3 ? rt::round5_phase_name(s) : "outside the A/B",
                                   static_cast<unsigned long long>(t.gateFrames));
            for (int k = 0; k < RtGateTally::kKinds && at > 0 && at < static_cast<int>(sizeof(part)); ++k)
                if (t.runs[k])
                    at += std::snprintf(part + at, sizeof(part) - at, "; %s %llu runs, agree mean %.2f%% worst %.2f%%",
                                        kGateKinds[k], static_cast<unsigned long long>(t.runs[k]),
                                        100.0 * t.sum[k] / static_cast<double>(t.runs[k]), 100.0 * t.worst[k]);
            if (at > 0 && at < static_cast<int>(sizeof(part)))
                std::snprintf(part + at, sizeof(part) - at, "; lit scene colour focus/eye brightness %.3f (%llu eyes)",
                              t.brightN ? t.brightSum / static_cast<double>(t.brightN) : 0.0,
                              static_cast<unsigned long long>(t.brightN));
            line += part;
            // acccpu3: the depth gate's agreement and the light gate's focus/eye colour by depth band
            std::string bands;
            for (int bd = 0; bd < rt::kBandCount; ++bd)
                if (t.depthBandN[bd]) {
                    char q[80];
                    std::snprintf(q, sizeof(q), "%s%s %.2f%%", bands.empty() ? "" : " ", rt::depth_band_name(bd),
                                  100.0 * static_cast<double>(t.depthBandAgree[bd]) / static_cast<double>(t.depthBandN[bd]));
                    bands += q;
                }
            if (!bands.empty())
                line += "; depth agree by band " + bands;
            bands.clear();
            for (int bd = 0; bd < rt::kBandCount; ++bd)
                if (t.light.n[bd]) {
                    const double k = static_cast<double>(t.light.n[bd]);
                    char q[160];
                    std::snprintf(q, sizeof(q), "%s%s %.3f/%.3f/%.3f worst %+.1f%% (%llu)", bands.empty() ? "" : ", ",
                                  rt::depth_band_name(bd), t.light.sum[bd][0] / k, t.light.sum[bd][1] / k,
                                  t.light.sum[bd][2] / k, t.light.worst[bd] * 100, static_cast<unsigned long long>(t.light.n[bd]));
                    bands += q;
                }
            if (!bands.empty())
                line += "; light by band (focus/eye r/g/b mean, the worst channel's, eyes) " + bands;
            if (t.lightNoDepth)
                line += "; " + std::to_string(t.lightNoDepth) + " light gates without a depth read-back";
        }
        if (!line.empty())
            log_long("acc rt light gates: since the start: " + line);
    }
    if (rtExactOn) {
        std::string line;
        for (int s = 0; s < 4; ++s) {
            const RtExactTally& x = rtExact[s];
            if (!x.frames && !x.compared)
                continue;
            char part[700];
            int at = std::snprintf(part, sizeof(part),
                                   "%s%s: %llu exact frames, %llu buffers compared (%llu read back from the GPU, %llu not "
                                   "read), %llu differ; by path compared/differ:",
                                   line.empty() ? "" : " | ", s < 3 ? rt::round5_phase_name(s) : "outside the A/B",
                                   static_cast<unsigned long long>(x.frames), static_cast<unsigned long long>(x.compared),
                                   static_cast<unsigned long long>(x.gpu), static_cast<unsigned long long>(x.notRead),
                                   static_cast<unsigned long long>(x.differ));
            for (int k = 1; k < kCbPathCount && at > 0 && at < static_cast<int>(sizeof(part)); ++k)
                at += std::snprintf(part + at, sizeof(part) - at, " %s %llu/%llu", kCbPathNames[k],
                                    static_cast<unsigned long long>(x.byPath[k]),
                                    static_cast<unsigned long long>(x.differByPath[k]));
            if (at > 0 && at < static_cast<int>(sizeof(part)))
                std::snprintf(part + at, sizeof(part) - at,
                              ", refilled pool buffers %llu/%llu; slot keep %llu/%llu; none-verdicts %llu/%llu",
                              static_cast<unsigned long long>(x.refills), static_cast<unsigned long long>(x.refillDiffer),
                              static_cast<unsigned long long>(x.keepChecked), static_cast<unsigned long long>(x.keepDiffer),
                              static_cast<unsigned long long>(x.noneChecked), static_cast<unsigned long long>(x.noneDiffer));
            line += part;
        }
        log_long("acc rt exact: since the start: " + (line.empty() ? std::string("no exact frame yet") : line));
        for (; rtExactPrinted < rtExactFirst.size(); ++rtExactPrinted)
            log_long("acc rt exact: differs (" + std::to_string(rtExactPrinted + 1) + " of the first 10): " +
                     rtExactFirst[rtExactPrinted]);
    }
    if (rtCheck) {
        std::snprintf(b, sizeof(b), "acc rt check: round5 (dispatch_cut's fog swap; srv_exact's in record_lean) checked %llu, "
                      "differ %llu", static_cast<unsigned long long>(rtCheckRound5.checked),
                      static_cast<unsigned long long>(rtCheckRound5.differ));
        simqvfr::log_line(b);
        static unsigned printed = 0;
        for (; printed < rtCheckRound5.kept; ++printed)
            log_long("acc rt check: round5 differs (" + std::to_string(printed + 1) + "): " + rtCheckRound5.first[printed]);
    }
}

// The 900-frame window's lines on the render thread's pieces (rt_cpu.h); then the window's counters from zero.
void rt_window_log(double n) {
    rtScale.end(rt::ticks(), qpc_ms());
    const auto ms = [n](uint64_t t) { return rtScale.ms(t) / n; };
    const auto per = [n](uint64_t c) { return static_cast<double>(c) / n; };
    const RtWindow& w = rtw;
    const uint64_t pieces =
        w.memoTicks + w.hashTicks + w.hitTicks + w.missTicks + w.layoutLapTicks + w.poolTicks + w.uploadTicks;
    const uint64_t worked = windowRewriteHits + windowRewriteMisses;
    simqvfr::logf("acc api focus: parameter buffers per frame: %.3f ms over %.1f calls: the prelude (the copy's "
                  "lookup, d3d11's size, the View test, the same frame's) %.3f ms; %.1f the same frame's, %.1f from the "
                  "memo %.3f ms; key hash %.3f ms (%.1f KB); %.1f replayed %.3f ms; %.1f worked out %.3f ms (%.1f KB, "
                  "%.2f us each); layout hits %.1f %.3f ms (verify %.2f us each, %.1f%% of their floats run again), "
                  "verify failures %.1f; the pool %.3f ms over %.1f, %.1f uploaded %.3f ms (%.2f us each); since the last "
                  "line the ops cleared %llu times, %llu let go by age, the pool cleared %llu times, %llu let go by age",
                  ms(w.cbTicks), per(w.cbCalls), ms(w.cbTicks > pieces ? w.cbTicks - pieces : 0), per(w.sameFrame),
                  per(w.memoHits), ms(w.memoTicks), ms(w.hashTicks), per(w.hashBytes) / 1024.0, per(windowRewriteHits),
                  ms(w.hitTicks), per(windowRewriteMisses), ms(w.missTicks), per(w.missBytes) / 1024.0,
                  windowRewriteMisses ? rtScale.ms(w.missTicks) * 1000 / static_cast<double>(windowRewriteMisses) : 0.0,
                  per(w.layoutHits), ms(w.layoutLapTicks),
                  w.layoutHits + w.layoutFails
                      ? rtScale.ms(w.layoutTicks) * 1000 / static_cast<double>(w.layoutHits + w.layoutFails)
                      : 0.0,
                  w.layoutFloats ? 100.0 * static_cast<double>(w.layoutRerun) / static_cast<double>(w.layoutFloats) : 0.0,
                  per(w.layoutFails), ms(w.poolTicks), per(w.poolCalls), per(w.uploads), ms(w.uploadTicks),
                  w.uploads ? rtScale.ms(w.uploadTicks) * 1000 / static_cast<double>(w.uploads) : 0.0,
                  static_cast<unsigned long long>(w.opsCleared), static_cast<unsigned long long>(w.opsEvicted),
                  static_cast<unsigned long long>(w.poolCleared), static_cast<unsigned long long>(w.poolEvicted));
    simqvfr::logf("acc api focus: the skip of buffers with nothing to rewrite (8 scans, checked every 30 frames; "
                  "counted, not applied): of %.1f scans a frame (%.1f worked out or replayed) it would leave out %.1f "
                  "(%.3f ms a frame), %.2f of them rewrote something (the skip would draw those wrong)",
                  per(w.plainScans), per(worked), per(w.skipScans), ms(w.skipTicks), per(w.skipWrong));
    {  // round 2 (accfg9): the prefilter, the caches' size, the cut's slot loop apart from what it calls
        size_t opsBytes = 0;
        for (const auto& [k, o] : rewriteCache)
            opsBytes += sizeof(std::pair<const uint64_t, RewriteOps>) + 16 + o.sets.capacity() * 8 + o.screens.capacity() * 4;
        const double d = std::max<double>(1.0, static_cast<double>(w.cutBoundDraws));
        simqvfr::logf("acc api focus: round 2: the full scans' floats %.0f a frame, %.1f%% of them let through the prefilter "
                      "(acc_rt_scan_prefilter %s now; %llu filter builds so far); the ops cache %zu entries (%.1f MB, bound "
                      "%zu), the pool %zu buffers (%.1f MB of contents, held twice with the GPU's copies; bound %zu, %.0f "
                      "MB); the cut's slot loop %.2f us a draw, of it %.2f us in %.2f calls (focus_cb, twin_view, "
                      "pair_params_cb), its own %.2f us; slots kept by acc_rt_slot_keep %.1f a frame (checked against the "
                      "old way %llu, differ %llu)",
                      per(w.scanFloats), w.scanFloats ? 100.0 * static_cast<double>(w.scanTested) / static_cast<double>(w.scanFloats) : 0.0,
                      rt_prefilter() ? "on" : "off", static_cast<unsigned long long>(scanFilterBuilds), rewriteCache.size(),
                      static_cast<double>(opsBytes) / (1 << 20), ops_bound(), cbPool.size(),
                      static_cast<double>(cbPoolBytes) / (1 << 20), pool_bound(),
                      pool_byte_bound() == ~size_t(0) ? 0.0 : static_cast<double>(pool_byte_bound()) / (1 << 20),
                      rtScale.ms(w.cutSlots) * 1000 / d, rtScale.ms(w.slotCallTicks) * 1000 / d,
                      static_cast<double>(w.slotCalls) / d,
                      rtScale.ms(w.cutSlots > w.slotCallTicks ? w.cutSlots - w.slotCallTicks : 0) * 1000 / d,
                      per(w.slotKept), static_cast<unsigned long long>(w.slotChecked),
                      static_cast<unsigned long long>(w.slotDiffer));
    }
    if (w.cutBoundDraws) {
        const double d = static_cast<double>(w.cutBoundDraws);
        const double mvr = std::max(1.0, static_cast<double>(mvrDraws));
        const auto us = [](uint64_t t, double k) { return rtScale.ms(t) * 1000 / k; };
        const uint64_t cutT = w.cutSlots + w.cutCbSet + w.cutFog + w.cutRs + w.cutMvrGets + w.cutMvrLookups +
                              w.cutMvrSets + w.cutNvOn + w.cutRestore + w.cutNvOff;
        simqvfr::logf("acc api focus: the cut's bound-state pieces (%.1f draws a frame, %.1f of them MVR): a draw: slots "
                      "%.2f us, constant buffers set %.2f, fog views %.2f (%.0f%% from the last draw's), viewports %.2f, "
                      "put back after %.2f; an MVR draw: state read back (VS/GS/HS/DS/PS shaders, layout, PS buffers) "
                      "%.2f us, lookups (twins, boxes, remap, leaf/position twins) %.2f, sets %.2f, NVIDIA's two views "
                      "on %.2f, off %.2f; per frame: these %.3f ms, the bound-state path's rest %.3f ms, the cut's "
                      "hooks besides it %.3f ms",
                      per(w.cutBoundDraws), mvrDraws / n, us(w.cutSlots, d), us(w.cutCbSet, d), us(w.cutFog, d),
                      100.0 * static_cast<double>(w.cutFogCached) / d, us(w.cutRs, d), us(w.cutRestore, d),
                      us(w.cutMvrGets, mvr), us(w.cutMvrLookups, mvr), us(w.cutMvrSets, mvr), us(w.cutNvOn, mvr),
                      us(w.cutNvOff, mvr), ms(cutT), std::max(0.0, cutFastMs / n - ms(cutT)),
                      std::max(0.0, (cutHookMs - cutFastMs) / n));
    }
    rt_round4_log(n);
    rt_round5_log(n);
    rtw = RtWindow{};
    rtLastCb = rtLastCutTicks = 0;
}

}  // namespace acc
