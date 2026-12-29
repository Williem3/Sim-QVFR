// Live eyes: the rest of the frame (dispatch sizes, rect clears, copies) and rooms written by compute.
#include "engine/multiview/live_passes.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_gpu_time.h"

namespace simqvfr::mv12 {
namespace impl {

std::string pipeline_text(const void* pso);  // (slice1_fresh.cpp)

// ---- live eyes: the rest of the frame (dispatch sizes, rect clears, copies, passes with no rule) ----

std::atomic<uint64_t> liveCutDispatches{0}, liveRectClears{0};
// An eye dispatch of a pass the rules name: its groups cut to the region (each axis by the region's share of it). A
// pass whose rules hold, or one with no rule while rules are given, is dispatched as the game gave it (the hold is set
// where it is seen: live_bind, live_unknown_dispatch).
// Each live list's last dispatch (its pipeline, and whether its rules cut it to the region: its writes in the eyes'
// live layout), and the atlas-size textures that aren't rooms a barrier then took out of the UAV state: written by it
// (ACE's VelocityAndDepthPacking writes its vectors and flags through bindless UAVs no table names).
SRWLOCK liveWriterLock = SRWLOCK_INIT;
std::unordered_map<const ListState*, LiveWriter> liveLastDispatch;
std::unordered_map<ID3D12Resource*, LiveWriter> liveWrittenBy;
// (kLiveMipFiner) the view SRV t<reg> space<space> of the bound compute tables names; false: not found.
bool live_finer_view(const ListState& s, uint32_t space, uint32_t reg, ViewRec& out) {
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    for (size_t i = 0; shape && step && i < shape->params.size() && i < 64; ++i) {
        uint32_t at = 0;
        const TableShape& t = shape->params[i];
        if (t.table && s.computeTables[i] && srv_descriptor(t, space, reg, at) &&
            census_descriptor(s.computeTables[i] + UINT64{at} * step, out))
            return out.resource && out.kind == 1;
    }
    return false;
}
std::atomic<uint64_t> liveFinerDispatches{0};
// The metering pass's last k (0 included) and the region it was for (a pass with FINER ops on another list takes it
// there).
std::mutex liveFinerLastLock;
uint64_t liveFinerLastPack = 0, liveFinerLastShader = 0;
uint32_t liveFinerLastK = 0;
void live_finer_note(uint64_t shader, const LiveEyes& le, uint32_t k) {
    std::lock_guard<std::mutex> g(liveFinerLastLock);
    liveFinerLastPack = live_pack(le), liveFinerLastShader = shader, liveFinerLastK = k;
}
// A pass with FINER ops while the list has no k of its own (its metering pass recorded on another list, or not this
// frame): the metering pass's last k at the same region, else 0 (each said once a shader, region and answer).
uint32_t live_finer_other_list(const LivePlan& plan, const LiveEyes& le) {
    uint64_t lastPack = 0, lastShader = 0;
    uint32_t lastK = 0;
    {
        std::lock_guard<std::mutex> g(liveFinerLastLock);
        lastPack = liveFinerLastPack, lastShader = liveFinerLastShader, lastK = liveFinerLastK;
    }
    bool same = false;
    const uint32_t k = live_finer_fallback(live_pack(le), lastPack, lastK, same);
    if (!lastK) return 0;  // (no metering pass used a finer mip: as before, nothing to say)
    static std::mutex saidLock;
    static std::unordered_set<uint64_t> saidOther;
    const uint64_t key = (plan.shader * 0x9E3779B97F4A7C15ull) ^ live_pack(le) ^ (uint64_t{k} << 60);
    bool first = false;
    {
        std::lock_guard<std::mutex> g(saidLock);
        first = saidOther.size() < 64 && saidOther.insert(key).second;
    }
    if (first && same)
        logf(
            "d3d12 multiview: live eyes: finer mip: cs %016llx: its FINER ops on a list with no metering pass: k %u "
            "of cs %016llx at the same region %ux%u",
            static_cast<unsigned long long>(plan.shader), k, static_cast<unsigned long long>(lastShader), le.w, le.h);
    else if (first)
        logf(
            "d3d12 multiview: live eyes: finer mip: cs %016llx: its FINER ops at k 0 on a list with no metering pass, "
            "region %ux%u, while cs %016llx last metered k %u at another region: its values as SCALE's (a count that "
            "doesn't match its histogram)",
            static_cast<unsigned long long>(plan.shader), le.w, le.h, static_cast<unsigned long long>(lastShader),
            lastK);
    return k;
}
// A metering pass (its plan has a MIP_FINER rule) while live: the list's k (live_finer_k) set for the FINER ops of its
// constants and the ones after it, and its groups over the region at the finer level. False: k 0 (the cut as before).
// One line a shader, region and answer (64 at most).
bool live_finer_dispatch(ListState& s, const LivePlan& plan, const LiveEyes& le, UINT& x, UINT& y) {
    s.liveFinerK = 0;
    s.liveFinerRan = true;
    const LiveFactors f = live_factors(le.launchW, le.launchH, le.w, le.h);
    const uint32_t want = live_finer_want(f.fx, f.fy);
    uint32_t n[3] = {}, level = 0, k = 0, gx = x, gy = y, first = 0, mips = 0;
    ViewRec v{};
    const char* why = nullptr;
    if (!want) {
        why = "the region is within a mip step of the launch size";
    } else if (!threads_of(s.gamePso, n) || !n[0] || !n[1]) {
        why = "its threads aren't known";
    } else if (!live_finer_view(s, plan.finerSpace, plan.finerSrv, v)) {
        why = "the SRV its level is read from isn't recorded in its tables";
    } else if (!v.hasDesc || v.srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D) {
        why = "that SRV isn't a 2D texture view with its desc recorded";
    } else {
        first = v.srv.Texture2D.MostDetailedMip;
        const uint32_t all = v.mips ? v.mips : 1;
        mips = v.srv.Texture2D.MipLevels == UINT(-1) ? (all > first ? all - first : 0) : v.srv.Texture2D.MipLevels;
        if (!live_finer_level(x, y, n[0], n[1], v.w, v.h, all, level))
            why = "its grid covers no level of that texture";
        else if (!(k = live_finer_k(want, level, first, mips)))
            why = "the view holds no finer level";
        else if (!live_finer_groups(n[0], n[1], v.w, v.h, le.launchW, le.launchH, le.w, le.h, level, k, gx, gy))
            why = "the texture isn't one or two launch eyes";
    }
    if (why) k = 0;
    static std::atomic<uint32_t> finerSaid{0};
    if (finerSaid.load(std::memory_order_relaxed) < 64) {
        static std::mutex saidLock;
        static std::unordered_set<uint64_t> saidKeys;
        const uint64_t key = (plan.shader * 0x9E3779B97F4A7C15ull) ^ live_pack(le) ^ (uint64_t{k} << 60) ^
                             reinterpret_cast<uint64_t>(why);
        bool first1 = false;
        {
            std::lock_guard<std::mutex> guard(saidLock);
            first1 = saidKeys.size() < 64 && saidKeys.insert(key).second;
            finerSaid.store(static_cast<uint32_t>(saidKeys.size()), std::memory_order_relaxed);
        }
        if (first1 && why)
            logf(
                "d3d12 multiview: live eyes: finer mip: cs %016llx: region %ux%u of %ux%u, k 0 (%s): its level and "
                "groups as the region's cut gives them",
                static_cast<unsigned long long>(plan.shader), le.w, le.h, le.launchW, le.launchH, why);
        else if (first1)
            logf(
                "d3d12 multiview: live eyes: finer mip: cs %016llx: region %ux%u of %ux%u (share %.3f x %.3f), its "
                "grid at level %u of a %ux%u texture (view mips %u-%u), k %u: read at level %u, groups %ux%u -> "
                "%ux%u",
                static_cast<unsigned long long>(plan.shader), le.w, le.h, le.launchW, le.launchH, f.fx, f.fy, level,
                v.w, v.h, first, first + mips - 1, k, level - k, x, y, gx, gy);
    }
    live_finer_note(plan.shader, le, k);  // (k 0 too: another list's FINER ops then take 0 at this region)
    if (!k) return false;
    s.liveFinerK = k;
    liveFinerDispatches.fetch_add(1, std::memory_order_relaxed);
    if (gx != x || gy != y) liveCutDispatches.fetch_add(1, std::memory_order_relaxed);
    x = gx;
    y = gy;
    return true;
}
void live_dispatch_groups(ListState& s, UINT& x, UINT& y) {
    LiveEyes le;
    if (!opts.liveEyes || ownCalls || !liveRulesGen.load(std::memory_order_relaxed) || !live_list(s, le)) return;
    const LivePlan* plan = live_plan_of(s, true);
    {
        const LiveWriter w{s.gamePso, plan ? plan->shader : 0, frames.load(std::memory_order_relaxed),
                           plan && plan->known && !plan->hold && !plan->wholeGroups};
        AcquireSRWLockExclusive(&liveWriterLock);
        if (liveLastDispatch.size() > 4096) liveLastDispatch.clear();  // (lists released: rebuilt as they record)
        liveLastDispatch[&s] = w;
        ReleaseSRWLockExclusive(&liveWriterLock);
    }
    if (!plan || !plan->known || plan->hold || plan->wholeGroups) return;
    if (plan->finer && live_finer_dispatch(s, *plan, le, x, y)) return;
    uint32_t n[3] = {};
    if (!threads_of(s.gamePso, n)) n[0] = n[1] = 0;  // (not known: by the share)
    uint32_t howX = 0, howY = 0;
    const UINT cx = live_groups(x, n[0], le.launchW, le.w, true, &howX),
               cy = live_groups(y, n[1], le.launchH, le.h, false, &howY);
    if (cx != x || cy != y) liveCutDispatches.fetch_add(1, std::memory_order_relaxed);
    // (once a shader and region: a grid that matches no texture of the eye's size or 1/2-1/8 of it, cut by the
    // share: a tile grid or a smaller mip, whose last row or column can lie partly outside the region)
    static std::atomic<uint32_t> cutLines{0};  // (64 said: no lock taken from then on)
    if ((!howX || !howY) && cutLines.load(std::memory_order_relaxed) < 64) {
        static std::mutex cutSaidLock;
        static std::unordered_set<uint64_t> cutSaid;
        const uint64_t key = (plan->shader * 0x9E3779B97F4A7C15ull) ^ live_pack(le);
        bool first = false;
        {
            std::lock_guard<std::mutex> guard(cutSaidLock);
            first = cutSaid.size() < 64 && cutSaid.insert(key).second;
            cutLines.store(static_cast<uint32_t>(cutSaid.size()), std::memory_order_relaxed);
        }
        if (first)
            logf(
                "d3d12 multiview: live eyes: dispatch cut by the share: cs %016llx (%ux%u threads) groups %ux%u -> "
                "%ux%u for the region %ux%u of %ux%u: x %s, y %s (a grid matching no texture of the eye's size or "
                "1/2-1/8 of it; once a shader and region, 64 at most)",
                static_cast<unsigned long long>(plan->shader), n[0], n[1], x, y, cx, cy, le.w, le.h, le.launchW,
                le.launchH,
                howX == UINT32_MAX ? "not cut"
                : howX             ? "by a texture"
                                   : "by the share",
                howY == UINT32_MAX ? "not cut"
                : howY             ? "by a texture"
                                   : "by the share");
    }
    x = cx;
    y = cy;
}
// Each distinct shader with no rule met in the eyes' frame, named once a session with what its call writes: the hold
// stops at the first, so the rest of that frame's lists name the others (one run gives the whole list).
std::mutex liveUnruledLock;
std::unordered_set<uint64_t> liveUnruledSaid;
std::atomic<uint64_t> liveUnruledNamed{0};
bool live_unruled_first(uint64_t key) {
    std::lock_guard<std::mutex> lock(liveUnruledLock);
    return liveUnruledSaid.insert(key).second;
}
void live_describe(std::string& out, ID3D12Resource* r);
// A hold with no shader of its own (a clear or a patch of ours refused): the pass's pipeline and the rooms it draws
// into or writes named after `detail`.
void live_hold_at(ListState& s, LiveHold why, const char* detail) {
    std::string named = detail;
    char one[64];
    std::snprintf(one, sizeof(one), ": pipeline %p", static_cast<void*>(s.gamePso));
    named += one;
    std::string touched;
    for (uint32_t i = 0; i < s.targetRoomsN; ++i) live_describe(touched, s.targetRooms[i]);
    for (uint32_t i = 0; i < s.liveUavN && i < 8; ++i) live_describe(touched, s.liveUav[i]);
    if (!touched.empty()) named += ", rooms " + touched;
    live_hold_pass(why, 0, named.c_str());
}
// One texture or buffer of the call, as the line names it: its size, format, and whether it is a room.
void live_describe(std::string& out, ID3D12Resource* r) {
    char one[112];
    if (!r) return;
    const D3D12_RESOURCE_DESC d = real_desc(r);
    Room room{};
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        std::snprintf(one, sizeof(one), "%sbuffer %p %llu B", out.empty() ? "" : ", ", static_cast<void*>(r),
                      static_cast<unsigned long long>(d.Width));
    else
        std::snprintf(one, sizeof(one), "%s%p %llux%ux%u fmt %d%s", out.empty() ? "" : ", ", static_cast<void*>(r),
                      static_cast<unsigned long long>(d.Width), d.Height, d.DepthOrArraySize,
                      static_cast<int>(d.Format), room_of(r, &room) ? " (a room)" : "");
    out += one;
}
void live_unruled_dispatch_say(const ListState& s, uint64_t h, const UINT (&groups)[3], const char* why) {
    // (a hold inside the mod's scope has its own once-key: never swallowed by the same shader named outside one)
    if (!live_unruled_first(h ^ kLiveStageCs ^ (s.liveUpscaler ? 1ull << 45 : 0))) return;
    liveUnruledNamed.fetch_add(1, std::memory_order_relaxed);
    uint32_t n[3] = {};
    threads_of(s.gamePso, n);
    std::string writes;
    for (uint32_t i = 0; i < s.liveWroteN && i < 6; ++i)
        live_describe(writes, static_cast<ID3D12Resource*>(const_cast<void*>(s.liveWrote[i])));
    if (writes.empty()) writes = "none seen";
    logf(
        "d3d12 multiview: live eyes: no rule: cs %016llx (pipeline %p) dispatch %ux%ux%u, threads %ux%ux%u: %s; writes "
        "%s%s (each shader named once a session)",
        static_cast<unsigned long long>(h), static_cast<const void*>(s.gamePso), groups[0], groups[1], groups[2], n[0],
        n[1], n[2], why, writes.c_str(), s.writesKnown ? "" : " (not all seen: tables unbounded or not recorded)");
    if (s.liveReadN || s.liveReadRoom || !s.liveReadsKnown) {
        std::string reads;
        for (uint32_t i = 0; i < s.liveReadN && i < 6; ++i)
            live_describe(reads, static_cast<ID3D12Resource*>(const_cast<void*>(s.liveRead[i])));
        logf("d3d12 multiview: live eyes: no rule: cs %016llx reads %s%s", static_cast<unsigned long long>(h),
             reads.empty() ? "nothing recorded" : reads.c_str(),
             s.liveReadsKnown ? "" : " (not all seen: a table unbounded, bindless or not recorded)");
    }
}
// Why a live region would hold at the dispatch now running (null: it is served), the shader named. `room`: it writes
// a room texture; `planHolds`: a plan that holds counts too (live_bind says those itself on the live path).
struct LiveVerdict {
    const char* why = nullptr;
    uint64_t shader = 0, vs = 0;
    int shaped = -1;      // (an unruled dispatch held for an eye-shaped output: which one)
    bool passed = false;  // (an unruled dispatch let through)
    bool scoped = false;  // (... as part of the game's upscaler call, the mod's scope)
};
extern std::atomic<bool> liveComputePassOn;
// The mod's scope around the game's own upscaler call (live_upscaler_scope): opened and closed, its dispatches let
// through and those held for a room write; counted for the per-second line.
std::atomic<uint64_t> liveScopeOpens{0}, liveScopedPassed{0}, liveScopedHeld{0};
bool live_scope_set(void* list, bool open) {
    if (!opts.liveEyes || !list) return false;
    ListState& s = state_of(static_cast<List*>(list));
    if (open) {
        ++s.liveUpscaler;
        liveScopeOpens.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (!s.liveUpscaler) return false;
    --s.liveUpscaler;
    return true;
}
void live_upscaler_second() {
    static uint64_t lastOpens = 0, lastPassed = 0, lastHeld = 0;
    const uint64_t o = liveScopeOpens.load(std::memory_order_relaxed),
                   p = liveScopedPassed.load(std::memory_order_relaxed),
                   h = liveScopedHeld.load(std::memory_order_relaxed);
    if (o == lastOpens && p == lastPassed && h == lastHeld) return;
    logf(
        "d3d12 multiview: live eyes: upscaler calls last second: %llu scope(s), %llu dispatch(es) let through, %llu "
        "held (a room written)",
        static_cast<unsigned long long>(o - lastOpens), static_cast<unsigned long long>(p - lastPassed),
        static_cast<unsigned long long>(h - lastHeld));
    lastOpens = o, lastPassed = p, lastHeld = h;
}
LiveVerdict live_dispatch_verdict(ListState& s, bool room, bool planHolds) {
    LiveVerdict v;
    const LivePlan* plan = live_plan_of(s, true);
    if (plan && plan->known) {
        v.shader = plan->shader;
        if (plan->hold)
            v.why = planHolds ? plan->why.c_str() : nullptr;
        else if (room && plan->wholeGroups && plan->params.empty() && plan->edits.empty())
            v.why = "its rules leave it whole (groups as given, nothing patched) and it writes a room texture";
        return v;
    }
    v.shader = cs_hash(s.gamePso);
    if (!v.shader) {
        AcquireSRWLockShared(&livePipesLock);
        if (const auto it = livePipes.find(s.gamePso); it != livePipes.end() && it->second.n)
            v.shader = it->second.sh[0].hash;
        ReleaseSRWLockShared(&livePipesLock);
    }
    // (the game's own upscaler call at its native size, the mod's scope: an identity in the eye's pixels, run as
    // recorded; only a room written holds)
    if (s.liveUpscaler) {
        if (room)
            v.why = "the game's upscaler call (the mod's scope) writes a room texture";
        else
            v.passed = v.scoped = true;
        return v;
    }
    // (an unruled dispatch: let through only when its recorded tables prove it touches no eye's image)
    LiveDispatchFacts f;
    f.key = liveComputePassOn.load(std::memory_order_relaxed);
    f.writesRoom = room;
    f.writesKnown = s.writesKnown;
    f.readsRoom = s.liveReadRoom;
    f.readsKnown = s.liveReadsKnown;
    for (uint32_t i = 0; i < s.liveWroteN && i < 6; ++i) {
        const D3D12_RESOURCE_DESC d = real_desc(static_cast<ID3D12Resource*>(const_cast<void*>(s.liveWrote[i])));
        f.outs[f.n].buffer = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        f.outs[f.n].w = d.Width;
        f.outs[f.n++].h = d.Height;
    }
    Geometry g;
    if (list_geometry(s, g)) {
        f.launchW = g.eyeW, f.launchH = g.eyeH;
        f.liveW = g.liveW ? g.liveW : g.eyeW, f.liveH = g.liveH ? g.liveH : g.eyeH;
    } else {
        f.readsKnown = false;  // (no eye size to compare its outputs with: not let through)
    }
    int shaped = -1;
    v.why = live_unruled_verdict(f, shaped);
    v.shaped = shaped;
    v.passed = !v.why;
    return v;
}
std::atomic<bool> liveComputePassOn{true};
// A dispatch with no rule let through: named once a session with what it reads and writes, and why it passed.
void live_passed_say(const ListState& s, uint64_t h, const UINT (&groups)[3], bool census, bool scoped) {
    if (!live_unruled_first(h ^ kLiveStageCs ^ (census ? 3ull << 40 : 2ull << 40) ^ (scoped ? 1ull << 44 : 0))) return;
    std::string reads, writes;
    for (uint32_t i = 0; i < s.liveReadN && i < 6; ++i)
        live_describe(reads, static_cast<ID3D12Resource*>(const_cast<void*>(s.liveRead[i])));
    for (uint32_t i = 0; i < s.liveWroteN && i < 6; ++i)
        live_describe(writes, static_cast<ID3D12Resource*>(const_cast<void*>(s.liveWrote[i])));
    if (scoped) {
        logf(
            "d3d12 multiview: live eyes: %sthe game's upscaler call (the mod's scope): cs %016llx (pipeline %p) "
            "dispatch %ux%ux%u let through: its own textures, groups as given, nothing patched; reads %s; writes %s "
            "(each shader named once a session)",
            census ? "census: " : "", static_cast<unsigned long long>(h), static_cast<const void*>(s.gamePso),
            groups[0], groups[1], groups[2], reads.empty() ? "nothing recorded" : reads.c_str(),
            writes.empty() ? "nothing recorded" : writes.c_str());
        return;
    }
    logf(
        "d3d12 multiview: live eyes: %sno rule, let through: cs %016llx (pipeline %p) dispatch %ux%ux%u: writes no "
        "room, "
        "all its writes seen, reads no room, no unbounded or bindless table, no eye-shaped output; reads %s; writes %s "
        "(each shader named once a session)",
        census ? "census: " : "", static_cast<unsigned long long>(h), static_cast<const void*>(s.gamePso), groups[0],
        groups[1], groups[2], reads.empty() ? "nothing recorded" : reads.c_str(),
        writes.empty() ? "nothing recorded" : writes.c_str());
}
// A draw into room textures: why a live region would hold at it (a pixel shader with no rule, or a plan that holds).
// A draw without a pixel shader writes depth only, by NDC: the scaled viewport serves it.
LiveVerdict live_draw_verdict(ListState& s, bool planHolds) {
    LiveVerdict v;
    bool any = false;
    AcquireSRWLockShared(&livePipesLock);
    if (const auto it = livePipes.find(s.gamePso); it != livePipes.end())
        for (uint32_t i = 0; i < it->second.n; ++i) {
            if (it->second.sh[i].stage == kLiveStagePs) v.shader = it->second.sh[i].hash, any = true;
            if (it->second.sh[i].stage == kLiveStageVs) v.vs = it->second.sh[i].hash;
        }
    ReleaseSRWLockShared(&livePipesLock);
    const LivePlan* plan = live_plan_of(s, false);
    if (plan && plan->known) {
        if (plan->hold && planHolds) v.why = plan->why.c_str();
        return v;
    }
    if (any) v.why = "a draw into room textures has no rule for its pixel shader";
    return v;
}
// After an eye dispatch in post territory (post_after took it: every dispatch with a geometry): with rules given and
// none for its shader, the launch size from the next frame on (an unknown pass never gives a broken picture), held
// still until the rooms, the post path or the rules change. A shader its rules leave whole (groups as given, nothing
// patched: not an eye pass) that writes a room all the same holds too.
void live_unknown_dispatch(ListState& s, bool post, const UINT (&groups)[3]) {
    LiveEyes le;
    if (!post || !opts.liveEyes || !liveRulesGen.load(std::memory_order_relaxed) || !live_list(s, le)) return;
    const LiveVerdict v = live_dispatch_verdict(s, s.liveUavN != 0, false);
    if (s.liveUpscaler) (v.scoped ? liveScopedPassed : liveScopedHeld).fetch_add(1, std::memory_order_relaxed);
    if (v.passed) live_passed_say(s, v.shader, groups, false, v.scoped);
    if (!v.why) return;
    live_unruled_dispatch_say(s, v.shader, groups, v.why);
    live_hold_pass(LiveHold::kPass, v.shader, v.why, true);
}
void live_producer_redraw_said(const ListState& s, const Geometry& g, const D3D12_VIEWPORT (&v)[2],
                               const D3D12_RECT (&r)[2]) {
    LiveEyes le;
    if (!opts.liveEyes || !live_list(const_cast<ListState&>(s), le)) return;
    static std::atomic<bool> redrawSaid{false};
    if (redrawSaid.exchange(true)) return;
    logf(
        "d3d12 multiview: live eyes: screen masks: pipeline %s, a mask producer's focus redraw while live (launch "
        "%ux%u "
        "-> live %ux%u): eye viewport %.0f,%.0f %.0fx%.0f, focus viewport %.0f,%.0f %.0fx%.0f, scissors "
        "%ld,%ld-%ld,%ld "
        "and %ld,%ld-%ld,%ld; the focus view %ux%u in %s; the game's own root arguments bound (our patched copy put "
        "back after the eye's draw) (said once a session)",
        pipeline_text(s.gamePso).c_str(), le.launchW, le.launchH, le.w, le.h, v[0].TopLeftX, v[0].TopLeftY, v[0].Width,
        v[0].Height, v[1].TopLeftX, v[1].TopLeftY, v[1].Width, v[1].Height, r[0].left, r[0].top, r[0].right,
        r[0].bottom, r[1].left, r[1].top, r[1].right, r[1].bottom, g.focusW, g.focusH,
        s.comp ? "a focus texture" : "slice 1");
}
// The census ([experiment] ace_multiview_live_census, off unless 1): the same verdicts on every dispatch and every
// draw into room textures, at any size, live periphery asked or not, nothing drawn changed and no hold set: each
// shader that would hold named once a session (one drive gives the whole list).
std::atomic<bool> liveCensusOn{false};
std::atomic<uint64_t> liveCensusNamed{0};
void live_census_say(uint64_t shader, const char* stage, const void* pipeline, const char* why, const char* objects) {
    if (!live_unruled_first(shader ^ reinterpret_cast<uintptr_t>(why) ^ (7ull << 56))) return;
    liveCensusNamed.fetch_add(1, std::memory_order_relaxed);
    logf("d3d12 multiview: live eyes: census: would hold: %s %016llx (pipeline %p): %s; %s (each named once a session)",
         stage, static_cast<unsigned long long>(shader), pipeline, why, objects ? objects : "");
}
std::atomic<bool> liveHoldsOff{false};
void live_hold_not_applied(LiveHold why, uint64_t shader, const char* detail) {
    static std::mutex seenLock;
    static std::unordered_set<std::string> seen;
    std::string key = std::to_string(shader) + detail;
    {
        std::lock_guard<std::mutex> lock(seenLock);
        if (!seen.insert(key).second) return;
    }
    logf(
        "d3d12 multiview: live eyes: hold not applied (ace_multiview_live_holds_off=1: the picture may be wrong): "
        "shader %016llx: %s (%s)",
        static_cast<unsigned long long>(shader), detail, live_hold_name(why));
}
void live_census_dispatch(ListState& s, bool post, const UINT (&groups)[3]) {
    if (ownCalls || !liveRulesGen.load(std::memory_order_relaxed)) return;
    if (!post) {  // (left by the post stage before its verdict: never judged live; named once a pipeline)
        if (!live_unruled_first(reinterpret_cast<uintptr_t>(s.gamePso) ^ (8ull << 56))) return;
        logf(
            "d3d12 multiview: live eyes: census: not judged: cs pipeline %s dispatch %ux%ux%u: the post stage left it "
            "before its verdict (no list geometry, no root shape, or the stage off): live periphery neither rules nor "
            "holds it (each pipeline named once a session)",
            pipeline_text(s.gamePso).c_str(), groups[0], groups[1], groups[2]);
        return;
    }
    bool room = false;
    for (uint32_t i = 0; i < s.liveWroteN && i < 6; ++i)
        room = room || room_of(static_cast<ID3D12Resource*>(const_cast<void*>(s.liveWrote[i])));
    const LiveVerdict v = live_dispatch_verdict(s, room, true);
    if (v.passed) live_passed_say(s, v.shader, groups, true, v.scoped);
    if (!v.why || !live_unruled_first(v.shader ^ kLiveStageCs ^ (1ull << 40))) return;
    liveCensusNamed.fetch_add(1, std::memory_order_relaxed);
    uint32_t n[3] = {};
    threads_of(s.gamePso, n);
    std::string writes;
    for (uint32_t i = 0; i < s.liveWroteN && i < 6; ++i)
        live_describe(writes, static_cast<ID3D12Resource*>(const_cast<void*>(s.liveWrote[i])));
    logf(
        "d3d12 multiview: live eyes: census: would hold: cs %016llx (pipeline %p) dispatch %ux%ux%u, threads "
        "%ux%ux%u: %s; writes a room=%d: %s%s (each shader named once a session)",
        static_cast<unsigned long long>(v.shader), static_cast<const void*>(s.gamePso), groups[0], groups[1], groups[2],
        n[0], n[1], n[2], v.why, room ? 1 : 0, writes.empty() ? "none seen" : writes.c_str(),
        s.writesKnown ? "" : " (not all seen: tables unbounded or not recorded)");
}
void live_census_draw(ListState& s) {
    if (ownCalls || !liveRulesGen.load(std::memory_order_relaxed)) return;
    if (!s.roomTargets) {  // (a draw into a target that isn't a room: never scaled nor judged; once a pipeline)
        static std::atomic<int> nonRoomSaid{0};  // (shadow maps, the UI: at most 128 lines)
        if (!s.gamePso || nonRoomSaid.load(std::memory_order_relaxed) >= 128 ||
            !live_unruled_first(reinterpret_cast<uintptr_t>(s.gamePso) ^ (9ull << 56)))
            return;
        nonRoomSaid.fetch_add(1, std::memory_order_relaxed);
        char target[96] = "no render target view of ours recorded";
        if (s.plainRt.resource)
            std::snprintf(target, sizeof(target), "%p %llux%u fmt %d", static_cast<void*>(s.plainRt.resource),
                          static_cast<unsigned long long>(s.plainRt.w), s.plainRt.h,
                          static_cast<int>(s.plainRt.format));
        logf(
            "d3d12 multiview: live eyes: census: not judged: draw pipeline %s into a target that isn't a room (%s): "
            "drawn as the game gave it while live (each pipeline named once a session)",
            pipeline_text(s.gamePso).c_str(), target);
        return;
    }
    const LiveVerdict v = live_draw_verdict(s, true);
    if (!v.why || !live_unruled_first(v.shader ^ kLiveStagePs ^ (1ull << 40))) return;
    liveCensusNamed.fetch_add(1, std::memory_order_relaxed);
    std::string targets;
    for (uint32_t i = 0; i < s.targetRoomsN; ++i) live_describe(targets, s.targetRooms[i]);
    logf(
        "d3d12 multiview: live eyes: census: would hold: ps %016llx (vs %016llx, pipeline %p): %s; draws into %s "
        "(each shader named once a session)",
        static_cast<unsigned long long>(v.shader), static_cast<unsigned long long>(v.vs),
        static_cast<const void*>(s.gamePso), v.why, targets.empty() ? "rooms not recorded" : targets.c_str());
}
// A draw into room targets whose pixel shader has no rule while rules are given (a draw without a pixel shader writes
// depth only, by NDC: the scaled viewport serves it).
// What binding a pass's live constants and clearing its rooms would meet, judged at the launch size: our patch or
// clear refused where the call is recorded (a render pass, a bundle, a list type).
void live_census_bind(List* l, ListState& s, bool compute) {
    LiveEyes le;
    if (!opts.liveEyes || ownCalls || !liveRulesGen.load(std::memory_order_relaxed) || live_list(s, le)) return;
    if (!compute && !s.roomTargets) return;
    const LivePlan* plan = live_plan_of(s, compute);
    const D3D12_COMMAND_LIST_TYPE type = l->GetType();
    if (plan && plan->known && !plan->hold && !plan->params.empty())
        if (const char* why = live_record_refused(s.renderPass, type, LiveRecord::kPatch))
            return live_census_say(plan->shader, compute ? "cs" : "ps", s.gamePso,
                                   (std::string("its constants can't be patched: ") + why).c_str(), "");
    bool writesRoom = !compute;
    for (uint32_t i = 0; compute && i < s.liveWroteN && i < 6; ++i)
        writesRoom |= room_of(static_cast<ID3D12Resource*>(const_cast<void*>(s.liveWrote[i])));
    if (!writesRoom) return;
    if (const char* why =
            live_record_refused(s.renderPass, type, compute ? LiveRecord::kUavClear : LiveRecord::kTargetClear)) {
        std::string named;
        for (uint32_t i = 0; i < s.targetRoomsN; ++i) live_describe(named, s.targetRooms[i]);
        live_census_say(plan ? plan->shader : 0, compute ? "cs" : "ps", s.gamePso,
                        (std::string("its rooms can't be cleared outside the region: ") + why).c_str(), named.c_str());
    }
}
void live_unknown_draw(ListState& s) {
    LiveEyes le;
    if (!opts.liveEyes || ownCalls || !liveRulesGen.load(std::memory_order_relaxed) || !s.roomTargets ||
        !live_list(s, le))
        return;
    const LiveVerdict v = live_draw_verdict(s, false);
    if (!v.why) return;
    const uint64_t ps = v.shader, vs = v.vs;
    if (live_unruled_first(ps ^ kLiveStagePs)) {
        liveUnruledNamed.fetch_add(1, std::memory_order_relaxed);
        std::string targets;
        for (uint32_t i = 0; i < s.targetRoomsN; ++i) live_describe(targets, s.targetRooms[i]);
        logf(
            "d3d12 multiview: live eyes: no rule: ps %016llx (vs %016llx, pipeline %p): a draw into room textures; "
            "draws into %s (each shader named once a session)",
            static_cast<unsigned long long>(ps), static_cast<unsigned long long>(vs),
            static_cast<const void*>(s.gamePso), targets.empty() ? "rooms not recorded" : targets.c_str());
    }
    live_hold_pass(LiveHold::kPass, ps, v.why, true);
}
// A clear of a room's part (rects): the rects scaled into the region as the viewports are. `buf` holds them.
const D3D12_RECT* live_clear_rects(ListState& s, D3D12_CPU_DESCRIPTOR_HANDLE h, UINT n, const D3D12_RECT* r,
                                   D3D12_RECT (&buf)[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]) {
    LiveEyes le;
    View v;
    if (!opts.liveEyes || ownCalls || !n || !r || !live_list(s, le) || !view_of(h, v) || v.mip) return r;
    const D3D12_RECT* out = live_rects(le, n, r, buf);
    if (out != r) liveRectClears.fetch_add(1, std::memory_order_relaxed);
    return out;
}
// A copy between a room and a texture of one of its eyes (the game's upscaler inputs copied out, its output copied
// back): moved (live_move_eye_copy), said once per region and way; the eye texture's outside cleared once per region.
std::atomic<uint64_t> liveEyeCopies{0}, liveEyeClears{0};
std::atomic<bool> liveEyeCopyOld{false};  // (the tests' control: eye copies left as the game gave them)
void live_eye_copy_said(const LiveEyes& le, bool fromRoom, const D3D12_BOX& b, UINT x, UINT y) {
    static std::atomic<uint64_t> eyeCopySaid[2] = {};
    const uint64_t key = le.w | static_cast<uint64_t>(le.h) << 32;
    if (eyeCopySaid[fromRoom ? 0 : 1].exchange(key) == key) return;
    logf("d3d12 multiview: live eyes: eye texture copies %s: box %u,%u-%u,%u to %u,%u (launch %ux%u -> live %ux%u: %s)",
         fromRoom ? "out of a room" : "back into a room", b.left, b.top, b.right, b.bottom, x, y, le.launchW,
         le.launchH, le.w, le.h,
         fromRoom ? "the eye's region at e x the live width into the texture's top left"
                  : "the texture's top left into the room at e x the live width");
}
// {9a3c5e71-2b4d-4c8e-9f06-1d7e3a5b6c48}: an eye texture's outside cleared for (region, epoch): kept on the texture,
// so one made again at the same address carries none and is cleared again.
constexpr GUID kLiveEyeTexGuid = {0x9a3c5e71, 0x2b4d, 0x4c8e, {0x9f, 0x06, 0x1d, 0x7e, 0x3a, 0x5b, 0x6c, 0x48}};
void live_eye_tex_due(ListState& s, ID3D12Resource* tex, const LiveEyes& le) {
    uint64_t kept[2] = {};
    UINT n = sizeof(kept);
    const uint64_t want[2] = {le.w | static_cast<uint64_t>(le.h) << 32, liveClearEpoch.load(std::memory_order_relaxed)};
    if (SUCCEEDED(tex->GetPrivateData(kLiveEyeTexGuid, &n, kept)) && n == sizeof(kept) && kept[0] == want[0] &&
        kept[1] == want[1])
        return;
    s.liveEyeTex = tex;
}
// A texture or buffer of a copy, as the hold and census lines name it.
void live_name_location(std::string& out, const char* side, const D3D12_TEXTURE_COPY_LOCATION* at) {
    char one[200];
    ID3D12Resource* const r = at ? at->pResource : nullptr;
    const D3D12_RESOURCE_DESC d = r ? real_desc(r) : D3D12_RESOURCE_DESC{};
    Room room{};
    const bool isRoom = r && room_of(r, &room);
    bool chain = false;
    if (r) {
        AcquireSRWLockShared(&chainLock);
        chain = chainOf.count(r) != 0;
        ReleaseSRWLockShared(&chainLock);
    }
    if (at && at->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        std::snprintf(one, sizeof(one), "%s buffer %p (a footprint %ux%u fmt %d)", side, static_cast<void*>(r),
                      at->PlacedFootprint.Footprint.Width, at->PlacedFootprint.Footprint.Height,
                      static_cast<int>(at->PlacedFootprint.Footprint.Format));
    else
        std::snprintf(one, sizeof(one), "%s %p %llux%u fmt %d sub %u (%s)", side, static_cast<void*>(r),
                      static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
                      at ? at->SubresourceIndex : 0,
                      isRoom  ? "a room"
                      : chain ? "a swapchain image"
                              : "not a room");
    out += one;
}
std::string live_name_copy(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
                           const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    std::string s;
    live_name_location(s, "from", src);
    char part[96];
    if (box)
        std::snprintf(part, sizeof(part), ", box %u,%u-%u,%u", box->left, box->top, box->right, box->bottom);
    else
        std::snprintf(part, sizeof(part), ", whole");
    s += part;
    std::snprintf(part, sizeof(part), " at %u,%u ", x, y);
    s += part;
    live_name_location(s, "into", dst);
    return s;
}
// A copy's verdict under a live region `le` (nothing changed): why it holds (null: served), and what serving it does:
// the copy moved into the region (`move`: ox, oy, box), nothing of it in the region (`empty`), an eye texture to clear
// after it (`eyeTex`), or left as the game gave it.
struct LiveCopyVerdict {
    const char* why = nullptr;
    const char* clearWhy = nullptr;  // (the eye texture's clear after it would hold: live_eye_tex_clear, later)
    bool move = false, eyeCopy = false, fromRoom = false, empty = false;
    bool atlasMirror = false;  // (a part of an atlas-size texture that isn't a room, into what isn't an eye's input)
    bool chainSource = false;  // (... of a swapchain image: after the eyes' frame, a mirror or the desktop)
    bool atlasInput = false;   // (an eye's input copied out of an atlas-size texture that isn't a room)
    bool halfBack = false;     // (... while the game copies eye-size results back into such a texture at their half)
    UINT ox = 0, oy = 0;
    D3D12_BOX box{};
    ID3D12Resource* eyeTex = nullptr;
};
LiveCopyVerdict live_copy_verdict(const LiveEyes& le, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
                                  const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    LiveCopyVerdict v;
    Room rs, rd;
    const bool fromRoom = room_of(src->pResource, &rs), intoRoom = room_of(dst->pResource, &rd);
    const bool part = box || x || y;
    if (!(fromRoom || intoRoom)) {
        // (an eye's part of an atlas-size texture that isn't a room: drawn live, but its copy can't be moved; held only
        // into an eye-size texture, an eye's input: live_atlas_copy_holds; a swapchain image's copy is after the eyes'
        // frame: a mirror or the desktop, never an eye's input)
        if (part && src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
            const D3D12_RESOURCE_DESC sd = real_desc(src->pResource);
            const bool dstTex = dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const D3D12_RESOURCE_DESC dd = dstTex ? real_desc(dst->pResource) : D3D12_RESOURCE_DESC{};
            AcquireSRWLockShared(&chainLock);
            v.chainSource = chainOf.count(src->pResource) != 0;
            ReleaseSRWLockShared(&chainLock);
            const bool eyeInput = !v.chainSource && live_atlas_copy_holds(sd.Width, sd.Height, dstTex, dd.Width,
                                                                          dd.Height, le.launchW, le.launchH);
            v.atlasInput = eyeInput;
            // (the game's per-eye pass an identity in the atlas's coordinates: each half out, its result back at the
            // same place; the eyes' packed regions go through it where they lie, its upscaler reading both of them
            // in the left half: left as given)
            v.halfBack = eyeInput && live_half_back_seen();
            if (v.halfBack) return v;
            if (eyeInput)
                v.why =
                    "a part of an eye-atlas texture that isn't a room copied out into an eye-size texture (an eye's "
                    "input: its copy can't be moved)";
            else if (sd.Width == 2ull * le.launchW && sd.Height == le.launchH)
                v.atlasMirror = true;
        }
        return v;
    }
    if (fromRoom != intoRoom) {  // (a room and a texture of one of its eyes: the upscaler's inputs and output)
        const Room& room = fromRoom ? rs : rd;
        const D3D12_TEXTURE_COPY_LOCATION* eye = fromRoom ? dst : src;
        if (src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
            dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
            if (part) v.why = "a part of a room copied to or from a texture that isn't one (it keeps the launch size)";
            return v;
        }
        const D3D12_RESOURCE_DESC ed = real_desc(eye->pResource);
        if (2ull * ed.Width != room.width || ed.Height != room.height) {  // (not one eye of it: as before)
            if (part) v.why = "a part of a room copied to or from a texture that isn't one (it keeps the launch size)";
            return v;
        }
        if (eye->SubresourceIndex || (fromRoom ? src : dst)->SubresourceIndex % std::max(1u, room.mips)) {
            v.why = "a mip past 0 of a room or an eye texture copied by part";
            return v;
        }
        // (the same evaluation's other inputs left as the game gave them, the halves' round trip seen: its depth an
        // eye's half as given too, so it lies under its colour; no move, no outside clear)
        if (fromRoom && !x && !y && box && (box->left == 0 || box->left == ed.Width) && !box->top &&
            box->right == box->left + ed.Width && box->bottom == ed.Height && live_half_back_seen()) {
            v.halfBack = true;
            return v;
        }
        v.eyeCopy = true;
        v.fromRoom = fromRoom;
        if (fromRoom) {
            if (ed.SampleDesc.Count > 1 || (ed.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
                planar_format(ed.Format))
                v.clearWhy = "an eye texture the region is copied into can't be cleared by a copy";
            v.eyeTex = eye->pResource;
        }
        if (v.why || liveEyeCopyOld.load(std::memory_order_relaxed)) return v;  // (the tests' control: as given)
        v.move = live_move_eye_copy(le, fromRoom, room.width, room.height, static_cast<uint32_t>(ed.Width), ed.Height,
                                    x, y, box, v.ox, v.oy, v.box, v.empty, v.why);
        if (!v.move && !v.why) v.why = "an eye texture copy that can't be moved";
        return v;
    }
    if (!part) return v;
    if (src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
        dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX || src->SubresourceIndex % std::max(1u, rs.mips) ||
        dst->SubresourceIndex % std::max(1u, rd.mips)) {
        v.why = "a part of a room's mip past 0 copied (not moved yet)";
        return v;
    }
    v.move = live_move_copy(le, rs.width, rs.height, rd.width, rd.height, x, y, box, v.ox, v.oy, v.box, v.empty, v.why);
    if (!v.move && !v.why) v.why = "a copy between rooms that can't be moved";
    return v;
}
// The frame an eye-size texture was last copied back whole into an atlas-size texture that isn't a room at one eye's
// half (ACE: its upscaler's per-eye outputs into the post chain's colour, after each half was copied out as an input).
std::atomic<uint64_t> liveHalfBackAt{0};
void live_note_half_back(const LiveEyes& le, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y,
                         const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    if (src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
        dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX || src->SubresourceIndex || dst->SubresourceIndex || y ||
        (x != 0 && x != le.launchW) || !le.launchW)
        return;
    const D3D12_RESOURCE_DESC sd = real_desc(src->pResource), dd = real_desc(dst->pResource);
    if (sd.Width != le.launchW || sd.Height != le.launchH || dd.Width != 2ull * le.launchW || dd.Height != le.launchH)
        return;
    if (box && (box->left || box->top || box->right != le.launchW || box->bottom != le.launchH)) return;
    liveHalfBackAt.store(frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
    static std::atomic<bool> halfBackSaid{false};
    if (!halfBackSaid.exchange(true))
        logf(
            "d3d12 multiview: live eyes: an eye-size result copied back at an atlas half: from %p %llux%u fmt %d into "
            "%p %llux%u fmt %d at %u,0 (the %s eye's half): the game's per-eye pass round trips through the halves "
            "(said once a session)",
            static_cast<void*>(src->pResource), static_cast<unsigned long long>(sd.Width), sd.Height,
            static_cast<int>(sd.Format), static_cast<void*>(dst->pResource), static_cast<unsigned long long>(dd.Width),
            dd.Height, static_cast<int>(dd.Format), x, x ? "right" : "left");
}
bool live_half_back_seen() {
    return live_carried_fresh(liveHalfBackAt.load(std::memory_order_relaxed), frames.load(std::memory_order_relaxed));
}
void live_note_barriers(ListState& s, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    LiveEyes le;
    if (!opts.liveEyes || !b || !live_list(s, le)) return;
    LiveWriter last;
    AcquireSRWLockShared(&liveWriterLock);
    if (const auto it = liveLastDispatch.find(&s); it != liveLastDispatch.end()) last = it->second;
    ReleaseSRWLockShared(&liveWriterLock);
    if (!last.pso || !live_carried_fresh(last.frame, frames.load(std::memory_order_relaxed))) return;
    for (UINT i = 0; i < n; ++i) {
        ID3D12Resource* r = nullptr;
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
            (b[i].Transition.StateBefore & D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
            r = b[i].Transition.pResource;
        else if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
            r = b[i].UAV.pResource;
        if (!r || room_of(r)) continue;
        const D3D12_RESOURCE_DESC d = real_desc(r);
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != 2ull * le.launchW || d.Height != le.launchH)
            continue;
        AcquireSRWLockExclusive(&liveWriterLock);
        if (liveWrittenBy.size() > 256) liveWrittenBy.clear();
        liveWrittenBy[r] = last;
        ReleaseSRWLockExclusive(&liveWriterLock);
    }
}
LiveWriter live_written_by(ID3D12Resource* r) {
    LiveWriter w;
    AcquireSRWLockShared(&liveWriterLock);
    if (const auto it = liveWrittenBy.find(r); it != liveWrittenBy.end()) w = it->second;
    ReleaseSRWLockShared(&liveWriterLock);
    return live_carried_fresh(w.frame, frames.load(std::memory_order_relaxed)) ? w : LiveWriter{};
}
// A copy that names a part of a room (a box, or a place in it): between two rooms, its box and place moved into the
// region (the focus views' copy, made apart, keeps the launch size's); a part copied to or from a texture that isn't
// a room, a mip past 0, or a box that doesn't move to whole pixels holds the launch size from the next frame on, the
// line naming both sides. A whole copy carries the region with it. `skip`: nothing of it lies in the region. The census
// judges each copy at the launch size as a 50% region would (live periphery never asked): each kind that would hold
// named once a session.
std::atomic<uint64_t> liveMovedCopies{0};
void live_copy_move(ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT& x, UINT& y,
                    const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX*& box, D3D12_BOX& moved, bool& skip) {
    LiveEyes le;
    skip = false;
    if (!opts.liveEyes || ownCalls) return;
    if (!live_list(s, le)) {
        Geometry g;
        if (!list_geometry(s, g) || !g.eyeW) return;
        const LiveEyes half = live_eye_size(g.eyeW, g.eyeH, 0.5, 0.5);
        if (!room_of(src->pResource) && !room_of(dst->pResource)) live_note_half_back(half, dst, x, y, src, box);
        if (!liveCensusOn.load(std::memory_order_relaxed)) return;
        LiveCopyVerdict v = live_copy_verdict(half, dst, x, y, src, box);
        if (!v.why) v.why = v.clearWhy;
        if (!v.why) return;
        const D3D12_RESOURCE_DESC sd = real_desc(src->pResource);
        if (!live_unruled_first(reinterpret_cast<uintptr_t>(v.why) ^ (static_cast<uint64_t>(sd.Format) << 48) ^
                                sd.Width ^ (uint64_t{sd.Height} << 24) ^ (5ull << 56)))
            return;
        liveCensusNamed.fetch_add(1, std::memory_order_relaxed);
        logf("d3d12 multiview: live eyes: census: would hold: a copy: %s; %s (each kind named once a session)", v.why,
             live_name_copy(dst, x, y, src, box).c_str());
        return;
    }
    if (!room_of(src->pResource) && !room_of(dst->pResource)) live_note_half_back(le, dst, x, y, src, box);
    const LiveCopyVerdict v = live_copy_verdict(le, dst, x, y, src, box);
    if (v.why) {
        std::string named = std::string(v.why) + ": " + live_name_copy(dst, x, y, src, box);
        if (v.atlasInput) {  // (an atlas-size texture that isn't a room: its writer, if one was seen)
            const LiveWriter w = live_written_by(src->pResource);
            named +=
                w.pso ? "; its writer this frame: pipeline " + pipeline_text(w.pso) +
                            (w.packed   ? " (its rules cut it to the region)"
                             : w.shader ? " (its rules hold or leave its groups whole)"
                                        : " (no rule)")
                      : std::string("; no writer seen this frame (no dispatch's UAV write of it ended by a barrier)");
            named += "; no eye-size result copied back at a half this frame or the last";
        }
        return live_hold_pass(LiveHold::kPass, 0, named.c_str());
    }
    if (v.atlasMirror || v.chainSource) {
        static std::atomic<bool> atlasSaid{false}, imageSaid{false};
        if (!(v.chainSource ? imageSaid : atlasSaid).exchange(true))
            logf(
                "d3d12 multiview: live eyes: a part of %s copied out (not an eye's input: a mirror, the desktop, a "
                "readback): left as it is, the region not held; %s (said once)",
                v.chainSource ? "a swapchain image" : "an eye-atlas texture that isn't a room",
                live_name_copy(dst, x, y, src, box).c_str());
        return;
    }
    if (v.halfBack) {
        static std::mutex halfLock;  // (once per texture)
        static SeenOnce<uintptr_t, 16> halfSaid;
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(halfLock);
            first = halfSaid.first(reinterpret_cast<uintptr_t>(src->pResource));
        }
        if (first)
            logf(
                "d3d12 multiview: live eyes: a half of %p copied into an eye-size texture, left as the game gave it: "
                "an eye-size result is copied back at a half this frame or the last (the game's per-eye pass an "
                "identity in the atlas's coordinates: the eyes' packed regions go through it where they lie); %s "
                "(said once a texture)",
                static_cast<void*>(src->pResource), live_name_copy(dst, x, y, src, box).c_str());
        return;
    }
    if (v.eyeCopy) {
        if (v.move) {
            skip = v.empty;
            x = v.ox, y = v.oy, moved = v.box, box = &moved;
            liveEyeCopies.fetch_add(1, std::memory_order_relaxed);
            live_eye_copy_said(le, v.fromRoom, moved, v.ox, v.oy);
        }
        if (v.eyeTex) live_eye_tex_due(s, v.eyeTex, le);  // (its outside cleared after the game's copy)
        return;
    }
    if (!v.move) return;
    skip = v.empty;
    x = v.ox, y = v.oy, moved = v.box, box = &moved;
    liveMovedCopies.fetch_add(1, std::memory_order_relaxed);
}
// ---- live eyes: rooms written by compute, cleared outside the region ----
// A compute pass's room is cleared outside the region (mip by mip) once per region, room as made and mip, right after
// the first eye dispatch that writes it in that region: then it is in the UAV state and only the region was written.
// No descriptor of ours: a copy from a buffer of zeros (footprints of the outside rects, in chunks of rows), the
// subresource moved to COPY_DEST and back. (ClearUnorderedAccessView with rects would need a descriptor of the room
// in the game's bound shader-visible heap besides one in a heap of ours: the heap's tail exists only with the post
// stage's growth, and the game's own descriptor can't be copied out of a shader-visible heap.)
constexpr uint64_t kLiveZeroBytes = 4ull << 20;
std::atomic<int> liveZeroState{0};  // 0 not tried, 1 ready, -1 refused (logged)
std::atomic<uint64_t> liveUavClears{0};
bool live_zero_ready(List* l) {
    const int st = liveZeroState.load(std::memory_order_acquire);
    if (st) return st > 0;
    std::lock_guard<std::mutex> lock(liveZeroLock);
    if (liveZeroState.load()) return liveZeroState.load() > 0;
    ComPtr<ID3D12Device> d;
    const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 kLiveZeroBytes,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    void* mapped = nullptr;
    Own own;
    const bool ok =
        SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&d))) &&
        SUCCEEDED(d->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&liveZero))) &&
        SUCCEEDED(liveZero->Map(0, nullptr, &mapped));
    if (ok) {
        std::memset(mapped, 0, kLiveZeroBytes);
        liveZero->Unmap(0, nullptr);
    }
    logf("d3d12 multiview: live eyes: compute rooms' outside clear %s",
         ok ? "ready (4 MB of zeros of ours)" : "can't be made: the launch size holds");
    liveZeroState.store(ok ? 1 : -1, std::memory_order_release);
    return ok;
}
// After an eye dispatch: each room it wrote, cleared outside the region at that mip once per region.
void live_uav_clear(List* l, ListState& s) {
    const uint32_t n = std::exchange(s.liveUavN, 0u);
    LiveEyes le;
    if (!n || ownCalls || !live_list(s, le)) return;
    if (const char* why = live_record_refused(s.renderPass, l->GetType(), LiveRecord::kUavClear))
        return live_hold_at(s, LiveHold::kPass, why);
    const uint64_t region = le.w | static_cast<uint64_t>(le.h) << 32;
    const uint64_t epoch = liveClearEpoch.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i) {
        Room rm;
        if (!room_of(s.liveUav[i], &rm) || rm.samples > 1 || s.liveUavMip[i] >= std::max(1u, rm.mips)) continue;
        const UINT mip = s.liveUavMip[i];
        D3D12_RECT out[2] = {};
        if (!live_outside_room(le, rm.width, rm.height, mip, out)) continue;
        AcquireSRWLockExclusive(&liveClearLock);
        const bool due = live_clear_due(liveUavCleared[{s.liveUav[i], mip}], rm.generation, region, epoch);
        ReleaseSRWLockExclusive(&liveClearLock);
        if (!due) continue;
        if (!live_zero_ready(l)) return live_hold_at(s, LiveHold::kPass, "our buffer of zeros couldn't be made");
        const D3D12_RESOURCE_DESC rd = real_desc(s.liveUav[i]);
        ComPtr<ID3D12Device> d;
        if (FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) return;
        const uint32_t timed = lg_begin(l);  // (live gpu time)
        Own own;
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b[0].UAV.pResource = s.liveUav[i];
        b[1].Transition = {s.liveUav[i], mip, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
        barrierOriginal(l, 2, b);
        for (const D3D12_RECT& r : out) {
            const UINT w = static_cast<UINT>(r.right - r.left), h = static_cast<UINT>(r.bottom - r.top);
            if (!w || !h) continue;
            D3D12_RESOURCE_DESC one = rd;
            one.Width = w, one.Height = 1, one.MipLevels = 1, one.DepthOrArraySize = 1;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            UINT64 total = 0;
            d->GetCopyableFootprints(&one, 0, 1, 0, &fp, nullptr, nullptr, &total);
            const UINT pitch = fp.Footprint.RowPitch;
            const UINT rows = pitch ? static_cast<UINT>(std::min<uint64_t>(h, kLiveZeroBytes / pitch)) : 0;
            for (UINT y = 0; rows && y < h; y += rows) {
                D3D12_TEXTURE_COPY_LOCATION dst{s.liveUav[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                dst.SubresourceIndex = mip;
                D3D12_TEXTURE_COPY_LOCATION src{liveZero.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                src.PlacedFootprint = {0, {rd.Format, w, std::min(rows, h - y), 1, pitch}};
                copyRegionOriginal(l, &dst, static_cast<UINT>(r.left), static_cast<UINT>(r.top) + y, 0, &src, nullptr);
            }
        }
        std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
        barrierOriginal(l, 1, &b[1]);
        lg_end(l, timed, kLgUavClear);
        liveUavClears.fetch_add(1, std::memory_order_relaxed);
    }
}

// After the game's copy of an eye's region into a texture of that eye (live_eye_tex_due): what lies outside the region
// there set to 0 once per region (colour black, depth 0 = far for an inverted depth, vectors 0), so the game's
// upscaler, which reads the whole launch-size texture, never pulls in what a larger region left. The texture is in the
// copy destination state the game's copy needs: copies from our zeros, no barrier.
void live_eye_tex_clear(List* l, ListState& s) {
    ID3D12Resource* const tex = std::exchange(s.liveEyeTex, nullptr);
    LiveEyes le;
    if (!tex || ownCalls || !live_list(s, le)) return;
    if (const char* why = live_record_refused(s.renderPass, l->GetType(), LiveRecord::kUavClear))
        return live_hold_at(s, LiveHold::kPass, why);
    const D3D12_RESOURCE_DESC rd = real_desc(tex);
    if (rd.SampleDesc.Count > 1 || (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || planar_format(rd.Format))
        return live_hold_at(s, LiveHold::kPass,
                            ("an eye texture the region is copied into can't be cleared by a copy: " +
                             [&] {
                                 std::string t;
                                 live_describe(t, tex);
                                 return t;
                             }())
                                .c_str());
    D3D12_RECT out[2] = {};
    const uint32_t n = live_outside_eye(le, static_cast<uint32_t>(rd.Width), rd.Height, out);
    if (!n) return;
    if (!live_zero_ready(l)) return live_hold_at(s, LiveHold::kPass, "our buffer of zeros couldn't be made");
    ComPtr<ID3D12Device> d;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) return;
    const uint32_t timed = lg_begin(l);  // (live gpu time)
    Own own;
    for (uint32_t i = 0; i < n; ++i) {
        const D3D12_RECT& r = out[i];
        const UINT w = static_cast<UINT>(r.right - r.left), h = static_cast<UINT>(r.bottom - r.top);
        D3D12_RESOURCE_DESC one = rd;
        one.Width = w, one.Height = 1, one.MipLevels = 1, one.DepthOrArraySize = 1;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        d->GetCopyableFootprints(&one, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
        const UINT pitch = fp.Footprint.RowPitch;
        const UINT rows = pitch ? static_cast<UINT>(std::min<uint64_t>(h, kLiveZeroBytes / pitch)) : 0;
        for (UINT y = 0; rows && y < h; y += rows) {
            D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION src{liveZero.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src.PlacedFootprint = {0, {rd.Format, w, std::min(rows, h - y), 1, pitch}};
            copyRegionOriginal(l, &dst, static_cast<UINT>(r.left), static_cast<UINT>(r.top) + y, 0, &src, nullptr);
        }
    }
    lg_end(l, timed, kLgEyeTexClear);
    const uint64_t kept[2] = {le.w | static_cast<uint64_t>(le.h) << 32, liveClearEpoch.load(std::memory_order_relaxed)};
    tex->SetPrivateData(kLiveEyeTexGuid, sizeof(kept), kept);
    liveEyeClears.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> eyeClearSaid{0};
    if (eyeClearSaid.exchange(kept[0]) != kept[0])
        logf(
            "d3d12 multiview: live eyes: eye texture %p (%llux%u fmt %d) cleared outside its %ux%u region (0: black, "
            "far, no motion), once per region",
            static_cast<void*>(tex), static_cast<unsigned long long>(rd.Width), rd.Height, static_cast<int>(rd.Format),
            le.w, le.h);
}

// The final pass (ACE's tonemap: a full-screen draw by TEXCOORD into the submitted image, not a room): left unscaled,
// its uv is 1:1 with the scene colour's, so the region lands packed in the output image (eye e from e x the live
// width) and the compositor reads it by the frame's shares (drawn_eye_region). Said once per region.
void live_final_note(ListState& s) {
    LiveEyes le;
    static std::atomic<uint64_t> finalSaid{0};
    if (!opts.liveEyes || ownCalls || !live_list(s, le) || !s.finalTarget.resource) return;
    const uint64_t key = le.w | static_cast<uint64_t>(le.h) << 32;
    if (finalSaid.exchange(key) == key) return;
    const D3D12_RESOURCE_DESC d = real_desc(s.finalTarget.resource);
    logf(
        "d3d12 multiview: live eyes: the final pass into %llux%u (not a room) drawn unscaled: its uv 1:1 with its "
        "inputs, the region %ux%u an eye carried into the output image packed; composed by the shares %.3f x %.3f",
        static_cast<unsigned long long>(d.Width), d.Height, le.w, le.h, le.fx(), le.fy());
}

// A pass whose targets are rooms and textures that aren't: the scaled viewports would shrink the others too.
void live_mixed_targets(ListState& s, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single) {
    LiveEyes le;
    if (!opts.liveEyes || ownCalls || !s.roomTargets || n < 2 || !rts) return;
    const bool census = !live_list(s, le);
    if (census && (!liveCensusOn.load(std::memory_order_relaxed) || !liveRulesGen.load(std::memory_order_relaxed)))
        return;
    for (UINT i = 0; i < n; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i];
        if (single) h.ptr += static_cast<SIZE_T>(i) * rtvStep;
        View v;
        if (view_of(h, v)) continue;
        PlainRtv p;
        std::string objects = "targets:";
        for (uint32_t k = 0; k < s.targetRoomsN; ++k) live_describe(objects, s.targetRooms[k]);
        char other[96];
        std::snprintf(other, sizeof(other), "; target %u not a room view%s", i,
                      plain_rtv(h, p) && p.resource ? "" : " (not recorded)");
        objects += other;
        if (plain_rtv(h, p) && p.resource) live_describe(objects, p.resource);
        const char* why = "a pass draws into room textures and others at once";
        if (census) return live_census_say(0, "draw", s.gamePso, why, objects.c_str());
        return live_hold_pass(LiveHold::kPass, 0, (std::string(why) + ": " + objects).c_str());
    }
}
bool focus_at(const ListState& s, ID3D12Resource* room, const Room& info, FocusAt& out) {
    out = {};
    if (s.comp) {
        out.comp = comp_of(s, room);
        if (!out.comp) return comp_skip(kCompSkipNoTexture), false;
        out.resource = out.comp->tex.Get();
        out.w = out.comp->w;
        out.h = out.comp->h;
        return true;
    }
    const FocusStore st = focus_store(room, info);
    out.resource = st.resource;
    out.sub = st.sub(0);
    out.w = st.width;
    out.h = st.height;
    return true;
}
// The focus textures' targets bound for the pass's focus draws (each moved to its draw state first); false with the
// reason counted when the pass has none.
bool comp_bind(List* l, ListState& s) {
    if (s.compMiss) {
        comp_skip(s.compMiss);
        return false;
    }
    for (UINT i = 0; i < s.rtN; ++i)
        if (s.compRt[i]) comp_need(l, s, *s.compRt[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (s.compDs)
        comp_need(l, s, *s.compDs, s.dsReadOnly ? D3D12_RESOURCE_STATE_DEPTH_READ : D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (!s.compBound) {
        omOriginal(l, s.rtN, s.rtN ? s.rtSecond : nullptr, FALSE, s.dsBound ? &s.dsSecond : nullptr);
        s.compBound = true;
        compBinds.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

}  // namespace impl
}  // namespace simqvfr::mv12
