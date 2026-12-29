// A frame's checks: the staleness judge, the post chain's frame, the memory guard and the focus home.
#include "engine/multiview/frame_checks.h"
#include "engine/multiview/core.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/slice_probe.h"
#include "engine/multiview/final_pass.h"
#include "engine/multiview/focus_aa.h"

namespace simqvfr::mv12 {

// Each frame (stage 1): the slice probe's result, and whether last frame's post was whole: a pass that should have been
// doubled kept single for a passing reason (the heap tail full, a veil's state or a numthreads not known), a doubled
// pass that read an atlas-size texture outside the room (eye layout), or no doubled output the display reads as it is.
// Then the focus image is held (the eyes go out without it) until a whole frame. Its source: last frame's last doubled
// output of a display-referred format.
// The check's readback once its list has run: the focus image against the eye at the box edge and inside it, the
// tonemap input's slices; the focus image held while they disagree for 3 checks in a row.
void check_frame() {
    std::shared_ptr<Probe> p;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        p = post.check;
    }
    if (!p) return;
    bool ran = false;
    const uint64_t value = p->value.load(std::memory_order_acquire);  // (stored after fence: read first)
    if (value && p->fence) {
        ran = p->fence->GetCompletedValue() >= value;
    } else if (const int q = p->queue.load(std::memory_order_acquire);
               q >= 0 && q < static_cast<int>(DescriptorRing::kQueues)) {
        uint64_t done[DescriptorRing::kQueues];
        completed_values(done);
        ran = done[q] >= value;
    }
    if (!ran) {
        // (a readback whose list never ran, or ran on a queue we don't follow: dropped, so the next one is recorded)
        if (frames.load() > p->frame + kCheckFrames) {
            {
                std::lock_guard<std::mutex> lock(post.lock);
                if (post.check == p) post.check.reset();
            }
            post.checkDue.store(true);
            if (say(kSayCheckDrop, 16))
                logf(
                    "d3d12 multiview: check: the readback recorded at frame %llu never came back in %llu frames (its "
                    "list not submitted, or not stamped: queue %d, value %llu): dropped, the next one recorded",
                    static_cast<unsigned long long>(p->frame), static_cast<unsigned long long>(kCheckFrames),
                    p->queue.load(), static_cast<unsigned long long>(value));
        }
        return;
    }
    double sum[8] = {}, rgbSum[2][3] = {}, most[8] = {};
    uint64_t n[8] = {};
    {
        std::lock_guard<std::mutex> lock(post.lock);
        uint8_t* m = nullptr;
        if (post.checkBuf && SUCCEEDED(post.checkBuf->Map(0, nullptr, reinterpret_cast<void**>(&m)))) {
            for (uint32_t i = 0; i < post.nRegions; ++i) {
                const Post::CheckRegion& c = post.regions[i];
                float t[3];
                const uint8_t zero[16] = {};
                const uint32_t bpp = texel_rgb(c.format, zero, t);
                for (uint32_t y = 0; y < c.h; ++y)
                    for (uint32_t x = 0; x < c.w; ++x) {
                        texel_rgb(c.format, m + c.offset + uint64_t(y) * c.pitch + uint64_t(x) * bpp, t);
                        const double lum = luma(t);
                        sum[c.group] += lum;
                        most[c.group] = std::max(most[c.group], lum);
                        ++n[c.group];
                        if (c.group < 2)
                            for (int k = 0; k < 3; ++k) rgbSum[c.group][k] += t[k];
                    }
            }
            const D3D12_RANGE none{0, 0};
            post.checkBuf->Unmap(0, &none);
        }
        post.check.reset();
    }
    double mean[8];
    for (int g = 0; g < 8; ++g) mean[g] = n[g] ? sum[g] / n[g] : -1;
    double ratio = 1, ratio1 = 1;
    const bool eye1 = n[6] && n[7];
    // (the debug source is the fallback already: its check is logged, never judged)
    const bool judged = p->source != static_cast<int>(FocusFrom::kDebugFallback);
    // (each eye judged on its own data: out of range in either counts)
    uint32_t bad0 = post.checkBad, bad1 = post.checkBad;
    const bool have = n[0] && n[1];
    if (have) check_ratio(mean[0], mean[1], ratio, bad0, 3);
    if (have && eye1) check_ratio(mean[6], mean[7], ratio1, bad1, 3);
    const uint32_t bad = have ? std::max(bad0, eye1 ? bad1 : 0u) : post.checkBad;
    const bool verdict = have && bad >= 3;
    if (judged) post.checkBad = bad;
    const bool held = judged ? verdict : post.checkHold.load();
    {
        std::lock_guard<std::mutex> lock(post.lock);
        post.lastFocus = mean[0];
        post.lastEye = mean[1];
        post.lastRatio = ratio;
        post.lastCheckSource = p->source;
        ++post.checksDone;
    }
    logf(
        "d3d12 multiview: check: focus vs eye at the box edge: luma focus %.3f eye %.3f (ratio %.2f), rgb %.3f %.3f "
        "%.3f vs %.3f %.3f %.3f; inside-box mean luma %.3f vs the eye's same region %.3f (%s; focus image source: "
        "%s, recorded at frame %llu; MSAA: %s)",
        mean[0], mean[1], ratio, n[0] ? rgbSum[0][0] / n[0] : -1, n[0] ? rgbSum[0][1] / n[0] : -1,
        n[0] ? rgbSum[0][2] / n[0] : -1, n[1] ? rgbSum[1][0] / n[1] : -1, n[1] ? rgbSum[1][1] / n[1] : -1,
        n[1] ? rgbSum[1][2] / n[1] : -1, mean[2], mean[3],
        !judged ? "not judged: the debug source"
        : bad   ? "out of 0.9-1.1"
                : "in range",
        focus_from_name(static_cast<FocusFrom>(p->source < 0 ? 0 : p->source)),
        static_cast<unsigned long long>(p->frame), kMsaaPathNames[msaaPathNow.load(std::memory_order_relaxed)]);
    if (eye1)
        logf(
            "d3d12 multiview: check: eye 1 (right) at its box edge: luma focus %.3f eye %.3f (ratio %.2f, %s); left "
            "vs right focus %.3f vs %.3f, eye %.3f vs %.3f",
            mean[6], mean[7], ratio1, ratio1 >= 0.9 && ratio1 <= 1.1 ? "in range" : "out of 0.9-1.1", mean[0], mean[6],
            mean[1], mean[7]);
    else
        check_skip("eye 1's box edge: the submitted image holds view 0 only (eye 1 not compared)");
    if (n[4]) {
        const bool changed = mean[4] != post.lastInMean || most[4] != post.lastInMax;
        logf(
            "d3d12 multiview: check: tonemap input slice 1: mean %.4f, max %.4f, changed since last check: %s; slice 0 "
            "same region mean %.4f",
            mean[4], most[4],
            post.lastInMean < 0 ? "first check"
            : changed           ? "yes"
                                : "no",
            mean[5]);
        post.lastInMean = mean[4];
        post.lastInMax = most[4];
    }
    if (post.checkHold.exchange(held) != held) {
        if (held)
            logf(
                "d3d12 multiview: check: THE FOCUS IMAGE DOESN'T MATCH THE EYE: luma ratio %.2f outside 0.9-1.1 for %u "
                "checks in a row (stale, dark or encoded differently): the focus image held (the periphery alone "
                "once it has held for the source hold), until it matches",
                ratio, post.checkBad);
        else
            logf("d3d12 multiview: check: the focus image matches the eye again (ratio %.2f): shown", ratio);
    }
}

// This frame's stale reads (not filled) judged by the pass graph: the count that feeds the final pass's image (with no
// final pass seen in this frame or the last, every one, as before), `path` the first one's route from it. Each change
// of the first path, and of whether some were off the path, logged.
std::string node_text(const void* x) {
    if (x == final_root()) return "the final pass";
    Room room{};
    char t[64];
    if (room_of(static_cast<ID3D12Resource*>(const_cast<void*>(x)), &room))
        std::snprintf(t, sizeof(t), "room %p (fmt %d)", x, static_cast<int>(room.format));
    else
        std::snprintf(t, sizeof(t), "%p (not a room texture)", x);
    return t;
}
uint32_t judge_stale(std::string& path) {
    uint32_t on = 0, off = 0;
    std::string offText;
    std::vector<const void*> p;
    AcquireSRWLockExclusive(&graphLock);
    const bool rooted = graph.rooted();
    for (const PassGraph::Stale& st : graph.stale) {
        if (!rooted || graph.feeds(st, p)) {
            if (!on++) {
                if (!rooted) {
                    path = "no final pass seen: every stale read holds, " + node_text(st.room) + " read by pipeline " +
                           pipeline_text(st.reader);
                } else {
                    for (size_t i = 0; i < p.size(); ++i)
                        path += (i ? (i + 1 == p.size() ? " read stale by pipeline " + pipeline_text(st.reader) + ": "
                                                        : std::string(" <- "))
                                   : std::string()) +
                                node_text(p[i]);
                }
            }
        } else if (!off++) {
            offText = node_text(st.room) + " read by pipeline " + pipeline_text(st.reader) + " writing " +
                      (st.nOuts ? node_text(st.outs[0]) : std::string("nothing seen"));
        }
    }
    graph.next_frame();
    ReleaseSRWLockExclusive(&graphLock);
    static std::string pathSaid;
    static bool offWas = false;
    static uint32_t pathSaidN = 0, offSaidN = 0;
    if (!on) pathSaid.clear();
    if (on && path != pathSaid && pathSaidN < 32) {
        ++pathSaidN;
        pathSaid = path;
        logf("d3d12 multiview: post: stale read on the final pass's path (the focus image held): %s", path.c_str());
    }
    if ((off > 0) != offWas && offSaidN < 32) {
        ++offSaidN;
        offWas = off > 0;
        if (off)
            logf(
                "d3d12 multiview: post: %u stale read(s) off the final pass's path: not held (its passes' outputs "
                "don't reach the final pass this frame or last; first: %s)",
                off, offText.c_str());
        else
            log_line("d3d12 multiview: post: no stale read off the final pass's path now");
    }
    return on;
}

void post_frame() {
    probe_frame();
    if (opts.check) {
        check_frame();
        const uint64_t now = GetTickCount64();
        if (now - post.checkTick >= 5000) {
            post.checkTick = now;
            post.checkDue.store(true);
        }
    }
    uint32_t tr[kTransients], kept = 0;
    for (int i = 0; i < kTransients; ++i) kept += tr[i] = post.transient[i].exchange(0);
    const uint32_t atlas = post.atlasOther.exchange(0), doubled = post.doubled.exchange(0);
    ID3D12Resource* last = post.lastOutput.exchange(nullptr);
    const uint32_t finals = post.finalThis.exchange(0);
    const bool noDisplay = doubled && !last && !finals;
    // (a pass read a room whose slice 1 was stale and couldn't be filled: held if that pass feeds the final pass's
    // image (judge_stale; the chain on only); the check's verdict holds it as a stale read does)
    post.stale.exchange(0);
    std::string stalePath;
    const uint32_t stale = judge_stale(stalePath);
    const bool checkHeld = post.checkHold.load(std::memory_order_relaxed);
    const bool hold = kept || atlas || noDisplay || stale || checkHeld;
    AcquireSRWLockExclusive(&post.singleLock);
    const Post::Single single = post.single;
    post.single = {};
    ReleaseSRWLockExclusive(&post.singleLock);
    if (hold) bump(kPostHeld);
    const bool heldChanged = post.held.exchange(hold) != hold;
    if (heldChanged) post.checkDue.store(true);  // (a phase change: checked now)
    if (heldChanged) {  // (each held transition: the pass lines logged again, so the log shows the passes of each phase)
        AcquireSRWLockExclusive(&post.sayLock);
        post.said.clear();
        ReleaseSRWLockExclusive(&post.sayLock);
    }
    if (heldChanged && say(kSayHold, 48)) {
        if (hold) {
            std::string why;
            for (int i = 0; i < kTransients; ++i)
                if (tr[i]) why += (why.empty() ? "" : ", ") + std::to_string(tr[i]) + " " + kTransientNames[i];
            // (the pass that should have made the display output: the one kept single that writes the final pass's
            // input, else the last kept single that read the room)
            std::string pass = "no pass that read the room was kept single";
            if (single.pso) {
                std::pair<uint64_t, uint64_t> h{};
                AcquireSRWLockShared(&vsHashLock);
                if (const auto it = vsHashes.find(single.pso); it != vsHashes.end()) h = it->second;
                ReleaseSRWLockShared(&vsHashLock);
                char text[512];
                std::snprintf(text, sizeof(text), "%s%s %p %016llx %016llx into %p (fmt %d%s) kept single: %s",
                              single.feedsFinal ? "the writer of the final pass's input: " : "",
                              single.dispatch ? "dispatch" : "full-screen draw", static_cast<void*>(single.pso),
                              static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second),
                              static_cast<void*>(single.output), static_cast<int>(single.format),
                              display_referred(single.format) ? ", a display format" : ", not a display format",
                              single.why ? single.why : "?");
                pass = text;
            }
            logf(
                "d3d12 multiview: post: focus image held: last frame %u pass(es) kept single for a passing reason "
                "(%s), %u doubled pass(es) read an atlas-size texture outside the room, %u read(s) of a room whose "
                "slice 1 is stale on the final pass's path (the chain lines say which; path: %s), the luma check %s, "
                "%s; the display output's pass: %s",
                kept, why.empty() ? "none" : why.c_str(), atlas, stale, stalePath.empty() ? "none" : stalePath.c_str(),
                checkHeld ? "holds it (THE FOCUS IMAGE DOESN'T MATCH THE EYE: its lines above)" : "doesn't hold it",
                noDisplay ? "no doubled output in a display format (only HDR intermediates)"
                          : "a display-format output doubled",
                pass.c_str());
        } else {
            log_line("d3d12 multiview: post: focus image shown again: last frame's post whole");
        }
    }
    // The shown source (SourceGate): this frame's candidate must hold for the hold (2 s) before it is shown or let go:
    // a frame between two final passes, a passing hold, a phase that comes and goes never flips it; no source for the
    // hold shows the periphery alone. Never the debug source (the debug mode's only).
    post.framesSinceFinal = finals ? 0 : std::min(post.framesSinceFinal + 1, UINT32_MAX / 2);
    const FocusFrom candidate = source_candidate(post.framesSinceFinal, opts.postChain && last != nullptr, hold);
    ++(candidate == FocusFrom::kFinalPass ? post.secondWith : post.secondWithout);
    const auto before = static_cast<FocusFrom>(post.from.load());
    const ULONGLONG nowMs = GetTickCount64();
    if (source_step(post.gate, candidate, nowMs, sourceHoldMs.load(std::memory_order_relaxed))) {
        const FocusFrom now = post.gate.shown;
        post.from.store(static_cast<int>(now));
        post.checkDue.store(true);
        if (say(kSayFrom, 64))  // (each change, up to 64)
            logf("d3d12 multiview: post: focus image source: %s (was %s): its condition held %.1f s (hold %.1f s)%s",
                 focus_from_name(now), focus_from_name(before), (nowMs - post.gate.since) / 1000.0,
                 sourceHoldMs.load() / 1000.0,
                 now == FocusFrom::kNone ? ": the periphery alone until a source holds again" : "");
    }
    if (finals) {  // (the image submitted to OpenXR: later than any room output, which then isn't copied)
        post.finalSource.store(nullptr);
        // (each image of the swap chain named once: the chain cycles its images every frame)
        static SeenOnce<const void*, 8> imagesSaid;
        if (ID3D12Resource* img = post.finalImage.exchange(nullptr); img && imagesSaid.first(img)) {
            logf("d3d12 multiview: post: the focus image from the final pass into the submitted image %p", img);
        }
    } else if (last && !opts.debugImage && last != post.finalSource.exchange(last)) {
        Room room;
        const bool known = room_of(last, &room);
        logf(
            "d3d12 multiview: post: the focus image from %p's slice 1 (fmt %d%s): the last doubled pass's output in a "
            "display format",
            static_cast<void*>(last), known ? static_cast<int>(room.format) : -1,
            known && room.samples > 1 ? ", multisampled: not copied" : "");
    }
}

// Our video memory by kind: the rooms' second slices (live), the textures and tail made through the guard (alive now,
// or "(made)": kinds still counted as made, never taken out when let go), focus AA's FSR contexts as measured when
// made; the mod's DLSS features aren't the core's to see.
std::string vram_footprint() {
    auto mb = [](uint64_t v) { return std::to_string((v + (1 << 19)) >> 20); };
    std::string t = "ours: rooms' second slices " + mb(roomSliceBytes.load()) + " MB (" +
                    std::to_string(roomsLive.load()) + " rooms, " + mb(roomBytes.load()) + " MB both slices)";
    // (by VramWhat: counted while alive; the others as made)
    constexpr bool kAlive[] = {true, true,  false, false, true, true, false, false,
                               true, false, true,  true,  true, true, true, true};
    constexpr uint32_t kKinds = sizeof(kVramNames) / sizeof(kVramNames[0]);
    static_assert(sizeof(kAlive) == kKinds);
    static_assert(kKinds <= sizeof(vramMade) / sizeof(vramMade[0]), "vramMade has a count for every kind");
    for (uint32_t w = 0; w < kKinds; ++w) {
        if (w == kVramRoom || !vramMade[w].load()) continue;
        t += std::string(", ") + kVramNames[w] + (kAlive[w] ? " " : " (made) ") + mb(vramMade[w].load()) + " MB";
    }
    if (const int64_t n = aaFsrLive.load(); n > 0)
        t += ", focus AA's FSR contexts " + std::to_string(n) + " (about " +
             mb(static_cast<uint64_t>(std::max<int64_t>(aaFsrBytes.load(), 0))) + " MB as made)";
    if (const uint64_t c = compBytesLive.load()) t += ", focus textures " + mb(c) + " MB";
    if (const uint64_t u = post.upBytes.load()) t += " (+ " + mb(u) + " MB focus upscale output)";
    return t + "; not counted: the mod's DLSS features";
}

// Each frame: the guard over time (VramGuard): past the guard only blocks new optional buffers of ours (vram_room_for);
// over the OS's budget itself for 0.5 s, or at once when a texture the focus views need would take the process past it,
// sheds (no new optional buffers, focus culling's let go: culling off, the focus views drawn from the eyes' culling;
// the focus views stay on), restored under its lower mark for 10 s; a dip of a frame changes nothing. The rooms stay
// (they can't be shrunk live).
void vram_frame() {
    const uint32_t pct = opts.vramGuardPercent;
    if (!device) return;
    auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    if (!memory_info(device.Get(), m)) return;
    bool osOver = false;
    if (budgetEvent && WaitForSingleObject(budgetEvent, 0) == WAIT_OBJECT_0) {
        osOver = m.Budget && m.CurrentUsage > m.Budget;
        if (say(kSayBudget, 8))
            logf("d3d12 multiview: memory: the OS changed the process's budget to %llu MB (it uses %llu MB)%s",
                 u(m.Budget >> 20), u(m.CurrentUsage >> 20), osOver ? ": over it" : "");
    }
    vramGuard.percent = pct;
    vramGuard.underMs = vramRestoreMs;
    // (a shed made at once by vram_room_for: the guard sheds from then, its restore as any shed's)
    if (vramShedAsked.exchange(false, std::memory_order_acq_rel))
        vramGuard.shed_now(static_cast<double>(GetTickCount64()));
    const VramGuard::Step step =
        vramGuard.step(static_cast<double>(GetTickCount64()), m.CurrentUsage, m.Budget, osOver);
    if (step == VramGuard::kShed) {
        vramOver.store(true, std::memory_order_release);
        const uint64_t culled = cull_shed(true);
        logf(
            "d3d12 multiview: memory: over the OS's budget for %.1f s (%llu of %llu MB): SHEDDING: no new optional "
            "buffers of ours made (the focus views' own still are); let go: focus culling's buffers %llu MB (culling "
            "off: the focus views drawn from the eyes' culling); the focus views stay on; restored under %llu MB for "
            "%.1f s%s; %s",
            vramGuard.osMs / 1000, u(m.CurrentUsage >> 20), u(m.Budget >> 20), u((culled + (1 << 19)) >> 20),
            u(vramGuard.lower(m.Budget) >> 20), vramGuard.underMs / 1000,
            vramGuard.flapping ? " (FLAPPING: this shed makes 3 in a minute, restore held off 30 s more)" : "",
            vram_footprint().c_str());
    } else if (step == VramGuard::kRestore) {
        vramOver.store(false, std::memory_order_release);
        cull_shed(false);
        logf(
            "d3d12 multiview: memory: under %llu MB for %.1f s (%llu of %llu MB): RESTORED: our optional buffers made "
            "again; focus culling's buffers made again from its next culling",
            u(vramGuard.lower(m.Budget) >> 20), vramGuard.underMs / 1000, u(m.CurrentUsage >> 20), u(m.Budget >> 20));
    }
}

// The "focus home: report:" line. why: null for a first report, else the word the watch's re-report leads with.
void focus_home_say(const Geometry& g, const FocusHomePlan& p, uint32_t aW, uint32_t aH, uint32_t matched, double bytes,
                    const char* why, const char* freeText) {
    auto mb = [](uint64_t v) { return static_cast<double>(v) / (1024.0 * 1024.0); };
    const uint32_t eyeW = p.eyeW, eyeH = p.eyeH;
    char roomText[160];
    if (bytes > 0)
        std::snprintf(roomText, sizeof(roomText), "%u room(s) of the %ux%u atlas, %.2f bytes per focus pixel", matched,
                      2 * eyeW, eyeH, bytes);
    else
        std::snprintf(roomText, sizeof(roomText), "%u room(s) of the %ux%u atlas, memory not known yet", matched,
                      2 * eyeW, eyeH);
    char home[256];
    if (p.home == FocusHome::kSlice)
        std::snprintf(home, sizeof(home), "kept in slice 1 at %ux%u (%.0f%% of asked), no extra memory%s%s", p.drawnW,
                      p.drawnH, p.share * 100, p.sliceInstead ? ": the limits leave no more than it holds, by " : "",
                      p.sliceInstead ? home_limit_name(p.limit) : "");
    else
        std::snprintf(
            home, sizeof(home),
            "drawn %ux%u (%.0f%% of asked) in a companion texture %ux%u (two views of %ux%u) per room, %s%s", p.drawnW,
            p.drawnH, p.share * 100, 2 * p.texW, p.texH, p.texW, p.texH,
            bytes > 0 ? (std::to_string(static_cast<uint64_t>(mb(p.extraBytes) + 0.5)) + " MB for all rooms").c_str()
                      : "MB for all rooms not known yet",
            p.held ? " (held off the slice: asked within a step of the eye)" : "");
    char limitText[96];  // (refused for memory: what the full companions would have needed)
    if (p.limit == HomeLimit::kMemory)
        std::snprintf(limitText, sizeof(limitText), "memory (the full companions would need %.0f MB for all rooms)",
                      mb(p.neededBytes));
    else
        std::snprintf(limitText, sizeof(limitText), "%s", home_limit_name(p.limit));
    char whyText[40] = "";
    if (why) std::snprintf(whyText, sizeof(whyText), "(%s) ", why);
    const double now = std::min(static_cast<double>(g.focusW) / aW, static_cast<double>(g.focusH) / aH) * 100;
    logf(
        "d3d12 multiview: focus home: report: %s%s: asked %ux%u per view, eye %ux%u; %s draws %ux%u now (%.0f%% "
        "of asked); %s; %s; %s; limit: %s; in use: %s",
        whyText, focus_home_name(p.home), aW, aH, eyeW, eyeH, g.companion ? "the focus textures" : "slice 1", g.focusW,
        g.focusH, now, home, roomText, freeText, limitText,
        g.companion          ? "focus textures (ace_multiview_focus_textures=1; the plan above is the report's)"
        : opts.focusTextures ? "slice 1 (focus textures on: not needed, not settled or not made)"
                             : "slice 1 (report only: ace_multiview_focus_textures=0)");
}

// Where the focus views would live if slice 1 didn't limit them (focus_home_logic.h): reported once the eye size, the
// asked size and the rooms have held for about a second (rooms made after the geometry counted, a slider drag said
// once), again when the eye atlas's rooms or the sizes change. After a report made with the guard on and the memory
// known, the memory is read about once a second (HomeWatch) and the report given again when the game's filling of its
// memory, or the OS's budget, changes the answer or settles it. Report only: nothing is drawn differently. Steady
// frames: compares, two atomic loads and a tick compare; the rooms are walked only to report. frame()'s thread alone.
void focus_home_frame(const Geometry& g) {
    static uint32_t eyeW = 0, eyeH = 0, askedW = 0, askedH = 0, liveRooms = 0;
    static uint64_t generation = 0;
    static ULONGLONG changedAt = 0, sampledAt = 0;
    static bool pending = false;
    static FocusHomePlan previous;  // (the hysteresis's input; nothing carried across an eye size change)
    static uint32_t saidEye[2] = {}, saidAsked[2] = {}, saidRooms = UINT32_MAX;
    static uint64_t saidSlice = 0;
    static HomeWatch watch;
    const uint32_t aW = g.askedW ? g.askedW : g.focusW, aH = g.askedH ? g.askedH : g.focusH;  // (tests: not sized)
    const uint64_t gen = roomGeneration.load(std::memory_order_relaxed);
    const uint32_t n = roomsLive.load(std::memory_order_relaxed);
    auto mb = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    if (g.eyeW != eyeW || g.eyeH != eyeH || aW != askedW || aH != askedH || gen != generation || n != liveRooms) {
        if (g.eyeW != eyeW || g.eyeH != eyeH) previous = {};
        eyeW = g.eyeW;
        eyeH = g.eyeH;
        askedW = aW;
        askedH = aH;
        generation = gen;
        liveRooms = n;
        changedAt = GetTickCount64();
        pending = true;
        return;
    }
    if (!pending) {
        if (!watch.armed) return;
        const ULONGLONG t = GetTickCount64();
        if (t - sampledAt < 1000) return;
        sampledAt = t;
        const uint32_t pct = opts.vramGuardPercent;
        DXGI_QUERY_VIDEO_MEMORY_INFO m{};
        if (!pct) {
            watch.stop();  // (the guard turned off: no limit, nothing to watch)
            return;
        }
        if (!memory_info(device.Get(), m) || !m.Budget) return;
        const HomeWatch::Step st =
            watch.sample({m.CurrentUsage, m.Budget, vram_less(vram_guard_bytes(m.Budget, pct), m.CurrentUsage)});
        if (st.why == HomeWhy::kNone) return;
        previous = st.plan;  // (the next size change's hysteresis starts from what was last reported)
        if (!say(kSayFocusHomeWatch, 48)) return;
        char freeText[256];
        std::snprintf(freeText, sizeof(freeText),
                      "free under the guard: lowest %.0f MB of the last %u s (%u%% of the %.0f MB budget then, %.0f MB "
                      "used; now %.0f MB used of %.0f MB)",
                      mb(st.lowest.free), st.samples, pct, mb(st.lowest.budget), mb(st.lowest.usage), mb(st.now.usage),
                      mb(st.now.budget));
        focus_home_say(g, st.plan, aW, aH, watch.rooms, watch.bytes, home_why_name(st.why), freeText);
        return;
    }
    if (GetTickCount64() - changedAt < 1000) return;
    pending = false;
    uint32_t matched = 0;  // the rooms of this eye atlas (others left out: a previous eye size's, still alive)
    uint64_t sliceBytes = 0;
    AcquireSRWLockShared(&roomLock);
    for (const auto& [r, room] : rooms)
        if (room.width == 2ull * eyeW && room.height == eyeH) {
            ++matched;
            sliceBytes += room.slice;
        }
    ReleaseSRWLockShared(&roomLock);
    if (saidEye[0] == eyeW && saidEye[1] == eyeH && saidAsked[0] == aW && saidAsked[1] == aH && saidRooms == matched &&
        saidSlice == sliceBytes)
        return;  // (only rooms of another size came or went: the watch goes on)
    saidEye[0] = eyeW;
    saidEye[1] = eyeH;
    saidAsked[0] = aW;
    saidAsked[1] = aH;
    saidRooms = matched;
    saidSlice = sliceBytes;
    watch.stop();  // (new sizes or rooms: watched again from their own report)

    const uint32_t pct = opts.vramGuardPercent;
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    const bool known = pct && memory_info(device.Get(), m) && m.Budget;
    uint64_t budget = UINT64_MAX;  // (no limit: the guard off, or the memory not known)
    char freeText[160];
    if (!pct) {
        std::snprintf(freeText, sizeof(freeText), "free under the guard: no limit (the memory guard is off)");
    } else if (!known) {
        std::snprintf(freeText, sizeof(freeText),
                      "free under the guard: no limit (the process's video memory isn't known)");
    } else {
        budget = vram_less(vram_guard_bytes(m.Budget, pct), m.CurrentUsage);
        std::snprintf(freeText, sizeof(freeText),
                      "free under the guard: %.0f MB (%u%% of the %.0f MB budget, %.0f MB used)", mb(budget), pct,
                      mb(m.Budget), mb(m.CurrentUsage));
    }
    const double bytes = matched && sliceBytes ? static_cast<double>(sliceBytes) / (2.0 * eyeW * eyeH) : 0;
    const FocusHomePlan anchor = previous;  // (the watch re-plans with this one: see HomeWatch)
    const FocusHomePlan p = plan_focus_home(eyeW, eyeH, aW, aH, matched, bytes, budget, &previous);
    previous = p;
    if (!p.valid || !say(kSayFocusHome, 64)) return;
    focus_home_say(g, p, aW, aH, matched, bytes, nullptr, freeText);
    if (known && bytes > 0) {  // (the guard off or the memory not known: no limit, nothing to watch)
        watch.start(eyeW, eyeH, aW, aH, matched, bytes, anchor, p, {m.CurrentUsage, m.Budget, budget});
        sampledAt = GetTickCount64();
    }
}

}  // namespace simqvfr::mv12
