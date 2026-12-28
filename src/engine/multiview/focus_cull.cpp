// Focus culling: the game's culling buffers followed, a second set made for the focus views.
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/barriers_debug.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- focus culling (Options::focusCull; d3d12_focus_cull_logic.h) ----
//
// The game's GPU instance culling, found by its shader's reflection (cull::cull_shape, cull::finalize_shape), is run
// again right after each of its dispatches in the game's own list: the same pipeline, root signature and tables, all of
// the game's constants with the two frustums of a dual-frustum dispatch remapped to the focus boxes, the outputs into
// buffers of ours (visible instances, counts, stats). Its finalize runs again into our commands. Every barrier and copy
// the game records on its culling buffers is recorded on ours too, one for one, so ours are always in the game's state.
//
// A game may run several cullings with buffers of their own (ACE: two sets used in turn, frames in flight): each is a
// setup, keyed by its visible-instances buffer, with its own buffers of ours made at the game's sizes. Setups are
// capped (count and bytes: one past the cap isn't culled, its focus draws read the game's commands) and let go when
// unused for a while.
constexpr uint32_t kCullMostSetups = 8;             // (a ninth: the one unused longest let go, else not culled)
constexpr uint64_t kCullMostBytes = 1024ull << 20;  // ours in all (and each through the memory guard)
constexpr uint64_t kCullIdleFrames = 300;           // a setup unused this long is let go
constexpr uint32_t kCullResumeAfter = 8, kCullMostResumes = 3;
void cull_event(ListState& s, const std::shared_ptr<CullSetup>& set, uint8_t slot, uint8_t kind,
                const char* what, const char* detail, const void* by,
                uint32_t geom) {
    if (!s.cullEvents.empty()) {
        const ListState::CullEvent& b = s.cullEvents.back();
        if (b.setup == set && b.slot == slot && b.kind == kind && b.geom == geom) return;
    }
    s.cullEvents.push_back({set, slot, kind, what, detail, by, frames.load(std::memory_order_relaxed), geom});
}
std::atomic<bool> cullShed{false};  // (the memory guard shedding: culling off, our buffers let go)
thread_local bool cullSkipped = false;  // (a culling or finalize dispatch of this call not made again)
thread_local const char* cullSkipWhy = nullptr;  // (... and why)
// ace_multiview_focus_cull_trace: the frame traced (0: none), armed at the first setup; its events kept in each list's
// order and logged at its submission (cull_submitted).
std::atomic<uint64_t> cullTraceFrame{0};
std::atomic<uint64_t> cullSubmissions{0};
void cull_skip(const char* why) {
    cullSkipped = true;
    cullSkipWhy = why;
    fc.skipped.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(fc.whyLock);
    if (fc.lastWhy != why) {
        static std::atomic<int> skipSaid{0};
        if (skipSaid.fetch_add(1) < 12)
            logf("d3d12 multiview: focus cull: a culling or finalize dispatch not made again (%s)", why);
        fc.lastWhy = why;
    }
}
void cull_forget(const void* pso) {
    AcquireSRWLockExclusive(&fc.lock);
    fc.pipes.erase(pso);
    fc.uavsOf.erase(pso);
    fc.pending.erase(pso);
    ReleaseSRWLockExclusive(&fc.lock);
}
// A compute pipeline's reflection queued for the worker (its sequence number); the worker reads it only if it still is
// (cull_claim): a dispatch of it may have read it first (cull_reflect_now).
uint64_t cull_pend(const void* pso, const std::shared_ptr<const std::vector<uint8_t>>& cs) {
    AcquireSRWLockExclusive(&fc.lock);
    const uint64_t seq = ++fc.pendingSeq;
    fc.pending[pso] = {cs, seq};
    ReleaseSRWLockExclusive(&fc.lock);
    return seq;
}
bool cull_claim(const void* pso, uint64_t seq) {
    AcquireSRWLockExclusive(&fc.lock);
    const auto it = fc.pending.find(pso);
    const bool mine = it != fc.pending.end() && it->second.seq == seq;
    if (mine) fc.pending.erase(it);
    ReleaseSRWLockExclusive(&fc.lock);
    return mine;
}
bool cull_deferred() {
    return fc.test.deferReflection;
}
// A dispatch of a pipeline whose reflection the worker hasn't read yet: read now on this thread (once; a game's first
// frames after a load). False: none pending (not a compute pipeline made while focus culling was on).
bool cull_reflect_now(const void* pso) {
    if (fc.test.noInlineReflection) return false;
    AcquireSRWLockShared(&fc.lock);  // (most calls: a graphics pipeline, never pending)
    const bool any = fc.pending.count(pso) != 0;
    ReleaseSRWLockShared(&fc.lock);
    if (!any) return false;
    std::shared_ptr<const std::vector<uint8_t>> cs;
    AcquireSRWLockExclusive(&fc.lock);
    if (const auto it = fc.pending.find(pso); it != fc.pending.end())
        cs = std::move(it->second.cs), fc.pending.erase(it);
    ReleaseSRWLockExclusive(&fc.lock);
    if (!cs) return false;
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : *cs) h = (h ^ b) * 1099511628211ull;
    std::string text;
    bool read = false;
    const auto ir_of = [&]() -> const std::string& {
        if (!read) text = dxil::disassemble(cs->data(), cs->size()), read = true;
        return text;
    };
    cull_check(pso, h, ir_of);
    if (fc.reflectedInline.fetch_add(1) < 4)
        logf(
            "d3d12 multiview: focus cull: pipeline %p (CS %016llx) dispatched before the worker read its reflection: "
            "read now on the recording thread (its writes judged by it, not taken as anywhere)",
            pso, static_cast<unsigned long long>(h));
    return true;
}
// (the worker) a compute pipeline's reflection: the culling, its finalize, or neither.
void cull_check(const void* pso, uint64_t hash, const std::function<const std::string&()>& ir) {
    std::shared_ptr<const CullPipe> found;
    std::shared_ptr<const FocusCull::Uavs> uavs;
    bool cached = false;
    AcquireSRWLockShared(&fc.lock);
    if (const auto it = fc.byHash.find(hash); it != fc.byHash.end()) found = it->second, cached = true;
    if (const auto it = fc.uavsByHash.find(hash); it != fc.uavsByHash.end()) uavs = it->second;
    ReleaseSRWLockShared(&fc.lock);
    if (!uavs) {  // (its UAVs, buffers or textures: whether it can write a followed buffer at all)
        const std::string& text = ir();
        if (text.find("; Resource Bindings:") != std::string::npos)
            uavs = std::make_shared<const FocusCull::Uavs>(
                FocusCull::Uavs{cull::uav_bindings(text), cull::chain_uavs(text), hash});
    }
    if (uavs) {
        AcquireSRWLockExclusive(&fc.lock);
        fc.uavsByHash[hash] = uavs;
        fc.uavsOf[pso] = uavs;
        ReleaseSRWLockExclusive(&fc.lock);
        fc.uavsKnown.fetch_add(1);
    }
    if (!cached) {
        const std::string& text = ir();
        auto p = std::make_shared<CullPipe>();
        p->cull = cull::cull_shape(text);
        if (!p->cull.found) {
            p->fin = cull::finalize_shape(text);
            p->finalize = p->fin.found;
        }
        if (p->cull.found || p->finalize) found = p;
        AcquireSRWLockExclusive(&fc.lock);
        fc.byHash[hash] = found;
        ReleaseSRWLockExclusive(&fc.lock);
        if (p->cull.found)
            logf(
                "d3d12 multiview: focus cull: pipeline %p is an instance culling (visibilityGlobals %u B at b%u "
                "space%u; frustums at +%d and +%d, dualFrustumCull at +%d; instanceOutputs u%u, "
                "perActorLodInstanceCount u%u, stats u%u)%s",
                pso, p->cull.cbBytes, p->cull.cb.reg, p->cull.cb.space, p->cull.viewProj, p->cull.mainViewProj,
                p->cull.dual, p->cull.instances.reg, p->cull.counts.reg, p->cull.stats.reg,
                p->cull.hiZ ? "; it reads hiZTexture: a setup it culls with two frustums isn't culled for the focus "
                              "views"
                            : "");
        else if (p->finalize)
            logf(
                "d3d12 multiview: focus cull: pipeline %p is the culling's finalize (perActorLodInstanceCount t%u, "
                "outputCommands u%u: %u B commands, instanceCount at +%d)",
                pso, p->fin.counts.reg, p->fin.commands.reg, p->fin.stride, p->fin.instanceCount);
    }
    if (!found) return;
    (found->finalize ? fc.finalizePipes : fc.cullPipes).fetch_add(1);
    AcquireSRWLockExclusive(&fc.lock);
    fc.pipes[pso] = found;
    ReleaseSRWLockExclusive(&fc.lock);
}
// Ours let go (after the frames that may still use it), its bytes out of the counts. (under fc.lock)
void cull_bury(ComPtr<ID3D12Resource>& r, uint64_t bytes) {
    if (!r) return;
    for (FocusCull::FixedView& v : fc.fixedViews)  // (its fixed views: their slots free once no frame reads them)
        if (v.live && v.ours == r.Get())
            v.live = false, v.freeAfter = frames.load(std::memory_order_relaxed) + 2 * kRingFrames + 2;
    vram_unmade(kVramCull, bytes);
    fc.oursBytes -= std::min(fc.oursBytes, bytes);
    bury(std::move(r));
}
void cull_bury_buffer(CullBuffer& b) {  // (under fc.lock) ours and the game's reference both
    if (b.game) fc.followed.erase(b.game), fc.followedN.fetch_sub(1);
    cull_bury(b.ours, b.oursBytes);
    b.oursRaw.store(nullptr);
    b.oursVa = 0;
    b.oursBytes = 0;
    bury(std::move(b.gameRef));
    b.game = nullptr;
    b.gameVa = 0;
}
void cull_let_go(const std::shared_ptr<CullSetup>& s, const char* why) {  // (under fc.lock)
    for (CullBuffer& b : s->bufs) cull_bury_buffer(b);
    fc.setupsLetGo.fetch_add(1);
    logf("d3d12 multiview: focus cull: setup %u let go (%s)", s->id, why);
}
// Setup `s` follows game buffer `r` as its buffer `at` (one in its place before: let go; ours made again only when the
// size changed). False: `r` is another setup's.
bool cull_follow(const std::shared_ptr<CullSetup>& s, uint32_t at, ID3D12Resource* r, uint64_t width) {
    CullBuffer& b = s->bufs[at];
    if (b.game == r) return true;
    if (fc.followed.count(r)) return false;
    const bool again = b.game != nullptr;
    if (b.game) fc.followed.erase(b.game), fc.followedN.fetch_sub(1);
    bury(std::move(b.gameRef));
    if (b.bytes != width) {  // (ours at the game's size: made again only when it changed)
        cull_bury(b.ours, b.oursBytes);
        b.oursRaw.store(nullptr);
        b.oursVa = 0;
        b.oursBytes = 0;
    }
    b.gameRef = r;
    b.game = r;
    b.gameVa = r->GetGPUVirtualAddress();
    b.bytes = width;
    fc.followed[r] = {s, at};
    fc.followedN.fetch_add(1);
    if (again) fc.refollows.fetch_add(1);
    if (at >= kCullCommands0) {  // (a new buffer: no finalize of ours)
        s->recordedWhole[at - kCullCommands0].store(-1);
        s->submittedWhole[at - kCullCommands0].store(-1);
    }
    if (again || at >= kCullCommands0)
        logf("d3d12 multiview: focus cull: setup %u's %s buffer %p (%llu B) followed%s", s->id, kCullBufNames[at],
             static_cast<void*>(r), static_cast<unsigned long long>(width),
             again ? (b.oursRaw.load() ? " in place of another (ours kept: the same size)" : " in place of another")
                   : "");
    return true;
}
// A culling dispatch's setup: by its visible-instances buffer, made at its first (the unused one let go past the count
// cap, else not culled), its counts followed. Null: skipped (said).
std::shared_ptr<CullSetup> cull_setup_of(ID3D12Resource* instances, ID3D12Resource* countsBuf, bool dual, bool hiZ) {
    const uint64_t wi = cull_width(instances), wn = cull_width(countsBuf);
    if (!wi || !wn) {
        cull_skip("a culling binding that isn't a buffer");
        return nullptr;
    }
    const uint64_t now = frames.load(std::memory_order_relaxed);
    AcquireSRWLockExclusive(&fc.lock);
    std::shared_ptr<CullSetup> s;
    if (const auto it = fc.setups.find(instances); it != fc.setups.end()) s = it->second;
    if (!s && fc.followed.count(instances)) {
        ReleaseSRWLockExclusive(&fc.lock);
        cull_skip("a visible-instances buffer another setup follows as another of its buffers");
        return nullptr;
    }
    if (!s) {
        if (fc.setups.size() >= kCullMostSetups) {  // (the one unused longest goes, when it has been idle a while)
            auto oldest = fc.setups.begin();
            for (auto it = fc.setups.begin(); it != fc.setups.end(); ++it)
                if (it->second->lastFrame.load() < oldest->second->lastFrame.load()) oldest = it;
            if (oldest->second->lastFrame.load() + 2 * kRingFrames < now) {
                cull_let_go(oldest->second, "unused the longest: a new setup in its place");
                fc.setups.erase(oldest);
            }
        }
        s = std::make_shared<CullSetup>();
        s->id = ++fc.nextId;
        s->lastFrame.store(now);
        const bool full = fc.setups.size() >= kCullMostSetups;
        fc.setups[instances] = s;
        cull_follow(s, kCullInstances, instances, wi);  // (not followed by another: checked above)
        if (opts.focusCullTrace && !fc.setupsMade.load() && !cullTraceFrame.load()) {
            cullTraceFrame.store(now + opts.focusCullTrace);
            logf(
                "d3d12 multiview: focus cull trace: frame %llu traced (ace_multiview_focus_cull_trace=%u frames after "
                "the first setup): each list's events on the followed buffers, logged at its submission",
                static_cast<unsigned long long>(now + opts.focusCullTrace), opts.focusCullTrace);
        }
        fc.setupsMade.fetch_add(1);
        if (full) s->refused.store(true), fc.setupsRefused.fetch_add(1);
        logf(
            "d3d12 multiview: focus cull: setup %u: visible instances %p (%llu B), counts %p (%llu B); its first "
            "dispatch %s%s",
            s->id, static_cast<void*>(instances), static_cast<unsigned long long>(wi), static_cast<void*>(countsBuf),
            static_cast<unsigned long long>(wn), dual ? "with two frustums (the eyes)" : "with one frustum",
            full ? "; NOT culled (8 setups followed: its focus draws read the game's commands)" : "");
    }
    s->lastFrame.store(now);
    if (!cull_follow(s, kCullCounts, countsBuf, wn)) {
        ReleaseSRWLockExclusive(&fc.lock);
        cull_skip("a counts buffer another setup follows");
        return nullptr;
    }
    if (dual && !s->dualSeen.exchange(true) && !s->refused.load())
        logf("d3d12 multiview: focus cull: setup %u culls with two frustums (the eyes)%s", s->id,
             hiZ ? ": with Hi-Z, NOT culled for the focus views (a focus frustum would read the eyes' Hi-Z)" : "");
    if (dual && hiZ && !s->refused.exchange(true)) {
        fc.setupsRefused.fetch_add(1);
        logf(
            "d3d12 multiview: focus cull: setup %u NOT culled (a Hi-Z culling with two frustums: a focus frustum "
            "would read the eyes' Hi-Z); its focus draws read the game's commands",
            s->id);
    }
    ReleaseSRWLockExclusive(&fc.lock);
    return s;
}
// The memory guard: `on`, culling off and every setup let go (ours released after the frames that may still use them:
// a list recorded before still reads them alive), the bytes let go returned; off, culling on again (new setups, ours
// made again at their first culling, the focus draws on the game's commands until a whole finalize of ours is in).
uint64_t cull_shed(bool on) {
    if (!on) {
        cullShed.store(false, std::memory_order_relaxed);
        return 0;
    }
    if (cullShed.exchange(true, std::memory_order_relaxed)) return 0;
    AcquireSRWLockExclusive(&fc.lock);
    const uint64_t bytes = fc.oursBytes;
    for (auto& [instances, set] : fc.setups) cull_let_go(set, "the memory guard: over the OS's budget");
    fc.setups.clear();
    cull_bury(fc.stats, fc.statsBytes);
    fc.statsBytes = 0;
    ReleaseSRWLockExclusive(&fc.lock);
    return bytes;
}
// Each frame: setups unused for a while let go (theirs and the game's buffers released after their frames).
void cull_prune() {
    const uint64_t now = frames.load(std::memory_order_relaxed);
    const uint32_t idle = fc.test.idleFrames ? fc.test.idleFrames : static_cast<uint32_t>(kCullIdleFrames);
    AcquireSRWLockExclusive(&fc.lock);
    for (auto it = fc.setups.begin(); it != fc.setups.end();) {
        if (it->second->lastFrame.load() + idle < now) {
            cull_let_go(it->second, (std::to_string(idle) + " frames unused").c_str());
            it = fc.setups.erase(it);
        } else {
            ++it;
        }
    }
    ReleaseSRWLockExclusive(&fc.lock);
}
// Ours for buffer `at` of setup `s`: made now in COMMON (a buffer's only initial state) and moved in list `l` to
// `state`, the game's buffer's state at this point of the list. Null: not made (the caps or the guard: the setup isn't
// culled from here, said once).
ID3D12Resource* cull_make(const std::shared_ptr<CullSetup>& s, uint32_t at, List* l, D3D12_RESOURCE_STATES state) {
    CullBuffer& b = s->bufs[at];
    if (ID3D12Resource* r = b.oursRaw.load(std::memory_order_acquire)) return r;
    if (s->refused.load(std::memory_order_relaxed)) return nullptr;
    AcquireSRWLockExclusive(&fc.lock);
    ID3D12Resource* made = b.oursRaw.load();
    const char* why = nullptr;
    const uint64_t most = fc.test.mostBytes ? fc.test.mostBytes : kCullMostBytes;
    if (!made && device && b.bytes) {
        if (fc.oursBytes + b.bytes > most) {
            why = "focus culling's buffers would pass their cap";
        } else if (!vram_room_for(device.Get(), b.bytes, kVramCull)) {
            why = "the memory guard";
        } else {
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                        0,
                                        b.bytes,
                                        1,
                                        1,
                                        1,
                                        DXGI_FORMAT_UNKNOWN,
                                        {1, 0},
                                        D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            Own own;
            if (SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                          nullptr, IID_PPV_ARGS(&b.ours)))) {
                made = b.ours.Get();
                b.oursVa = made->GetGPUVirtualAddress();
                b.oursBytes = b.bytes;
                fc.oursBytes += b.bytes;
                b.oursRaw.store(made, std::memory_order_release);
                if (state != D3D12_RESOURCE_STATE_COMMON) {
                    D3D12_RESOURCE_BARRIER to{};
                    to.Transition = {made, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, state};
                    barrierOriginal(l, 1, &to);
                }
                logf(
                    "d3d12 multiview: focus cull: setup %u: our %s buffer made (%llu B, moved to 0x%x as the game's "
                    "there; ours in all %llu MB)",
                    s->id, kCullBufNames[at], static_cast<unsigned long long>(b.bytes), static_cast<unsigned>(state),
                    static_cast<unsigned long long>(fc.oursBytes >> 20));
            } else {
                vram_unmade(kVramCull, b.bytes);
                why = "D3D12 refused it";
            }
        }
    }
    if (!made && why && !s->refused.exchange(true)) {
        fc.setupsRefused.fetch_add(1);
        logf(
            "d3d12 multiview: focus cull: setup %u NOT culled (our %s buffer of %llu B not made: %s); its focus "
            "draws read the game's commands",
            s->id, kCullBufNames[at], static_cast<unsigned long long>(b.bytes), why);
    }
    ReleaseSRWLockExclusive(&fc.lock);
    return made;
}
void cull_set_state(ListState& s, ID3D12Resource* r, int32_t st) {
    for (auto& [res, was] : s.cullStates)
        if (res == r) return void(was = st);
    if (s.cullStates.size() < 64) s.cullStates.emplace_back(r, st);
}
// The game's barriers on its culling buffers, recorded on ours right after (one for one; ours made at the first).
void cull_barriers(List* l, ListState& s, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (!cull_on() || !fc.followedN.load(std::memory_order_relaxed)) return;
    D3D12_RESOURCE_BARRIER local[8];
    UINT k = 0;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        ID3D12Resource* r = x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? x.Transition.pResource
                            : x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV      ? x.UAV.pResource
                                                                             : nullptr;
        std::shared_ptr<CullSetup> set;
        uint32_t at = 0;
        if (!cull_find(r, set, at)) continue;
        const bool transition = x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        if (transition) cull_set_state(s, r, static_cast<int32_t>(x.Transition.StateAfter));
        if (transition)
            cull_trace(s, "barrier: setup %u's %s 0x%x -> 0x%x%s", set->id, kCullBufNames[at],
                       static_cast<unsigned>(x.Transition.StateBefore), static_cast<unsigned>(x.Transition.StateAfter),
                       x.Flags ? " (split)" : "");
        else
            cull_trace(s, "barrier: setup %u's %s UAV", set->id, kCullBufNames[at]);
        // (made at the second half of a split barrier: its first half wasn't ours, so ours goes straight to the end)
        const bool endOnly = transition && (x.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
        const bool made = !set->bufs[at].oursRaw.load(std::memory_order_acquire);
        ID3D12Resource* ours = cull_make(set, at, l,
                                         !transition ? D3D12_RESOURCE_STATE_COMMON
                                         : endOnly   ? x.Transition.StateAfter
                                                     : x.Transition.StateBefore);
        if (!ours || (made && endOnly)) continue;
        if (fc.barrierIndex.fetch_add(1, std::memory_order_relaxed) == fc.test.skipBarrier) continue;  // (control)
        D3D12_RESOURCE_BARRIER m = x;
        if (transition)
            m.Transition.pResource = ours;
        else
            m.UAV.pResource = ours;
        local[k++] = m;
        if (k == 8) barrierOriginal(l, k, local), fc.barriers.fetch_add(k), k = 0;
    }
    if (k) barrierOriginal(l, k, local), fc.barriers.fetch_add(k);
}
CopyBufferFn copyBufferOriginal;
void cull_copy(List* l, ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src, UINT64 srcOffset, UINT64 bytes,
               bool whole) {
    if (!cull_on()) return;
    std::shared_ptr<CullSetup> set;
    uint32_t at = 0;
    if (!cull_find(dst, set, at)) return;
    if (fc.test.skipCommandCopies && at >= kCullCommands0) return;  // (the tests' control)
    // Within ours (the game's size when it was followed): anything else is dropped, counted, said.
    const uint64_t most = set->bufs[at].bytes;
    bool fits = !whole && dstOffset <= most && bytes <= most - dstOffset;
    if (whole && src) fits = cull_width(src) == most;
    if (!fits) {
        if (fc.dropped.fetch_add(1) < 4)
            logf(
                "d3d12 multiview: focus cull: a copy into setup %u's %s buffer not made into ours (it doesn't fit "
                "our %llu B)",
                set->id, kCullBufNames[at], static_cast<unsigned long long>(most));
        return;
    }
    ID3D12Resource* ours = cull_make(set, at, l, D3D12_RESOURCE_STATE_COMMON);
    cull_trace(state_of(l), "copy: into setup %u's %s %s (+%llu, %llu B)%s", set->id, kCullBufNames[at],
               whole ? "whole" : "region", static_cast<unsigned long long>(dstOffset),
               static_cast<unsigned long long>(bytes), ours ? "" : " NOT into ours (ours not made)");
    if (!ours) return;
    if (at == kCullCounts) {  // (a frame's culling of this setup starts: every dispatch from here made again?)
        set->cullOk.store(true);
        state_of(l).cullSetup = set;
    }
    if (whole)
        copyResourceOriginal(l, ours, src);
    else
        copyBufferOriginal(l, ours, dstOffset, src, srcOffset, bytes);
    fc.copies.fetch_add(1, std::memory_order_relaxed);
}
void STDMETHODCALLTYPE copyBufferHook(List* l, ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src,
                                      UINT64 srcOffset, UINT64 bytes) {
    grp_flush(l, kGrpCopy);
    copyBufferOriginal(l, dst, dstOffset, src, srcOffset, bytes);
    if (ownCalls) return;
    ei_cut(state_of(l), kEiCutWrite);  // (it may write a later ExecuteIndirect's arguments)
    if (opts.liveEyes) live_written(state_of(l), dst, dstOffset, bytes);
    cull_copy(l, dst, dstOffset, src, srcOffset, bytes, false);
}

// The parameter of a root signature that holds `b` (a table of one descriptor, or root constants for the cbuffer).
int cull_param(const RootShape& shape, const cull::Bind& b, bool rootConstants, uint32_t dwords) {
    for (uint32_t p = 0; p < shape.params.size(); ++p) {
        const TableShape& t = shape.params[p];
        if (rootConstants) {
            if (t.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && t.reg == b.reg && t.space == b.space &&
                t.constants >= dwords)
                return static_cast<int>(p);
            continue;
        }
        if (!t.table || t.count != 1) continue;
        for (const TableShape::SrvRange& r : b.uav ? t.uavRanges : t.srvRanges)
            if (r.space == b.space && r.base == b.reg && r.offset == 0) return static_cast<int>(p);
    }
    return -1;
}

// The focus boxes' remap for the culling: each eye's rows 0/1 of the frame's geometry (no sub-pixel shift).
bool cull_remap(float (&left)[4], float (&right)[4], uint32_t& slot) {
    if (!geometryKnown.load(std::memory_order_acquire) || fc.test.noGeometry) return false;
    Geometry g;
    slot = frameSlot.load(std::memory_order_acquire);
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[slot % kFrames];
    ReleaseSRWLockShared(&geometryLock);
    if (!(g.box > 0)) return false;
    float rows[kRows * 4];
    remap_rows(g, false, rows);
    std::memcpy(left, rows, sizeof(left));
    std::memcpy(right, rows + 4, sizeof(right));
    return true;
}
// A submission, in its order (lists, and each list's events in its order): our finalizes into a setup's commands set
// what the GPU will hold there (whole or not); a list whose focus draws read ours must find the last finalize submitted
// for them whole. One that doesn't (the culling's list after it, or not whole) is a violation: that setup isn't culled
// from here, said (the draw it recorded may show one frame's wrong culling).
void cull_submitted(UINT n, ID3D12CommandList* const* cmds) {
    std::vector<std::string> lines;
    const uint64_t tick = GetTickCount64();
    const uint64_t call = cullSubmissions.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t now = frames.load(std::memory_order_relaxed);
    AcquireSRWLockShared(&listLock);
    AcquireSRWLockExclusive(&fc.lock);
    for (UINT i = 0; i < n; ++i) {
        const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
        if (it == lists.end() || !it->second) continue;
        ListState& ls = *it->second;
        if (!ls.cullTrace.empty()) {  // (the traced frame's events of this list, in its order)
            char head[200];
            std::snprintf(head, sizeof(head),
                          "trace: list %p submitted %u of %u in submission %llu (frame %llu): %zu "
                          "event(s)",
                          static_cast<void*>(cmds[i]), i + 1, n, static_cast<unsigned long long>(call),
                          static_cast<unsigned long long>(now), ls.cullTrace.size());
            lines.push_back(head);
            for (size_t k = 0; k < ls.cullTrace.size(); ++k) {
                std::snprintf(head, sizeof(head), "trace: list %p #%zu: ", static_cast<void*>(cmds[i]), k + 1);
                lines.push_back(head + ls.cullTrace[k]);
            }
            ls.cullTrace.clear();
        }
        for (const ListState::CullEvent& e : ls.cullEvents) {
            CullSetup& set = *e.setup;
            if (!(set.firstSaid >> e.kind & 1)) {  // (each kind's first submission, once per setup)
                set.firstSaid |= static_cast<uint8_t>(1u << e.kind);
                char line[300];
                std::snprintf(line, sizeof(line),
                              "setup %u: its first %s submitted: list %p (%u of %u in submission %llu), recorded at "
                              "frame %llu, now %llu",
                              set.id,
                              e.kind == kEvWhole      ? "whole finalize of ours"
                              : e.kind == kEvNotWhole ? "not-whole finalize or write"
                                                      : "focus draw from ours",
                              static_cast<void*>(cmds[i]), i + 1, n, static_cast<unsigned long long>(call),
                              static_cast<unsigned long long>(e.frame), static_cast<unsigned long long>(now));
                lines.push_back(line);
            }
            if (e.kind == kEvWhole) {
                set.submittedWhole[e.slot].store(1);
                set.submittedGeom[e.slot] = e.geom;
                // (suspended: back once whole finalizes were submitted kCullResumeAfter times in a row)
                if (set.suspended.load() && ++set.wholeRun >= kCullResumeAfter) {
                    if (tick - set.resumeWindow > 60000) set.resumeWindow = tick, set.resumes = 0;
                    if (++set.resumes > kCullMostResumes) {
                        if (!set.refused.exchange(true)) fc.setupsRefused.fetch_add(1);
                        lines.push_back("setup " + std::to_string(set.id) + " NOT culled for the session (" +
                                        std::to_string(kCullMostResumes) +
                                        " resumes in a minute: its order violations keep coming)");
                    } else {
                        lines.push_back(
                            "setup " + std::to_string(set.id) + " culled again (" + std::to_string(kCullResumeAfter) +
                            " whole finalizes of ours submitted in a row; resume " + std::to_string(set.resumes) +
                            " of " + std::to_string(kCullMostResumes) + " this minute)");
                    }
                    set.suspended.store(false);
                }
            }
            if (e.kind == kEvNotWhole) {
                set.submittedWhole[e.slot].store(0);
                set.lastNotWhole = e;
                set.lastNotWhole.setup.reset();  // (no cycle: the setup holding itself)
                set.wholeRun = 0;
            }
            // (a focus draw from ours whose focus geometry isn't the one its culling used: a box from another frame)
            if (e.kind == kEvUse && set.submittedWhole[e.slot].load() == 1 && e.geom != UINT32_MAX &&
                set.submittedGeom[e.slot] != UINT32_MAX && e.geom != set.submittedGeom[e.slot])
                cullGeometryMismatch.fetch_add(1, std::memory_order_relaxed);
            if (e.kind == kEvUse && set.submittedWhole[e.slot].load() != 1) {
                cullOrderViolations.fetch_add(1);
                if (set.suspended.exchange(true)) continue;  // (draws recorded before the suspension: counted)
                set.wholeRun = 0;
                const ListState::CullEvent& w = set.lastNotWhole;
                char line[600];
                std::snprintf(line, sizeof(line),
                              "setup %u suspended: list %p (submitted %u of %u in this call) drew from our %s at frame "
                              "%llu, while the last finalize submitted for them %s",
                              set.id, static_cast<void*>(cmds[i]), i + 1, n, e.slot ? "second commands" : "commands",
                              static_cast<unsigned long long>(e.frame),
                              set.submittedWhole[e.slot].load() < 0 ? "was none yet" : "wasn't whole");
                std::string text = line;
                if (set.submittedWhole[e.slot].load() == 0 && !set.violationSaid) {
                    std::snprintf(line, sizeof(line), " (recorded at frame %llu: %s%s%s; pipeline %p)",
                                  static_cast<unsigned long long>(w.frame), w.what ? w.what : "?", w.detail ? ": " : "",
                                  w.detail ? w.detail : "", w.by);
                    text += line;
                }
                set.violationSaid = true;
                lines.push_back(text + "; its focus draws read the game's commands until " +
                                std::to_string(kCullResumeAfter) + " whole finalizes of ours are submitted in a row");
            }
        }
    }
    ReleaseSRWLockExclusive(&fc.lock);
    ReleaseSRWLockShared(&listLock);
    for (const std::string& line : lines) logf("d3d12 multiview: focus cull: %s", line.c_str());
}

// Our stats (the largest game stats buffer's size; always UNORDERED_ACCESS: no barrier of the game's moves it).
ID3D12Resource* cull_stats(ID3D12Resource* game) {
    const uint64_t w = cull_width(game);
    AcquireSRWLockExclusive(&fc.lock);
    if ((!fc.stats || fc.statsBytes < w) && w && vram_room_for(device.Get(), w, kVramCull)) {
        cull_bury(fc.stats, fc.statsBytes);
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                               0,
                               w,
                               1,
                               1,
                               1,
                               DXGI_FORMAT_UNKNOWN,
                               {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        Own own;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&fc.stats)))) {
            fc.stats.Reset();
            vram_unmade(kVramCull, w);
        } else {
            fc.oursBytes += w;
        }
        fc.statsBytes = fc.stats ? w : 0;
    }
    ID3D12Resource* os = fc.stats.Get();
    ReleaseSRWLockExclusive(&fc.lock);
    return os;
}

}  // namespace impl
}  // namespace simqvfr::mv12
