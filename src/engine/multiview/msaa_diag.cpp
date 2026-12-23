// The four views under the game's MSAA: the resolve census, the census's sample counts, the refusal trace. Reads what
// the hooks already recorded; never records GPU work or barriers into the game's lists. (recon: ace/multiview-msaa)
#include "engine/multiview/msaa_diag.h"
#include "engine/d3d12_multiview_msaa_diag.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/logic_check.h"
#include "engine/multiview/focus_frame.h"

namespace simqvfr::mv12 {
namespace impl {

std::atomic<bool> resolveCensusOn{false}, msaaTraceOn{false};
// Slice-1 mode takes multisampled rooms (an off switch, on by default; recon: ace/multiview-msaa).
std::atomic<bool> liveSlice1MsaaOn{true};

// ---- the resolve census ----
std::mutex resolveCensusLock;
ResolveTable<kResolveCensusKeys> resolveCensusTable;
// Per second: every resolve, the region ones, the multisampled sources, by the destination's kind.
std::atomic<uint64_t> resolveCount{0}, resolveRegions{0}, resolveMs{0}, resolveInto[4] = {};

void resolve_census(List* l, ID3D12Resource* dst, UINT dstSub, ID3D12Resource* src, UINT srcSub, DXGI_FORMAT format,
                    bool region, const D3D12_RECT* rect, UINT dstX, UINT dstY) {
    if (!resolveCensusOn.load(std::memory_order_relaxed) || !dst || !src) return;
    Geometry g{};
    geometry_now(g);  // (no geometry yet: eye 0x0, every non-room texture "other")
    const D3D12_RESOURCE_DESC sd = real_desc(src), dd = real_desc(dst);
    Room sr{}, dr{};
    const bool srcRoom = room_of(src, &sr), dstRoom = room_of(dst, &dr);
    ResolveKey k;
    k.src = resolve_kind(srcRoom, sd.Width, sd.Height, g.eyeW, g.eyeH);
    k.dst = resolve_kind(dstRoom, dd.Width, dd.Height, g.eyeW, g.eyeH);
    k.w = sd.Width, k.h = sd.Height, k.samples = sd.SampleDesc.Count, k.format = static_cast<uint32_t>(format);
    k.region = region;
    resolveCount.fetch_add(1, std::memory_order_relaxed);
    if (region) resolveRegions.fetch_add(1, std::memory_order_relaxed);
    if (sd.SampleDesc.Count > 1) resolveMs.fetch_add(1, std::memory_order_relaxed);
    resolveInto[static_cast<int>(k.dst) & 3].fetch_add(1, std::memory_order_relaxed);
    ResolveSeen seen;
    {
        std::lock_guard<std::mutex> lock(resolveCensusLock);
        seen = resolveCensusTable.add(k);
    }
    if (seen == ResolveSeen::kFullFirst)
        logf("d3d12 multiview: resolve census: table full (%zu kinds): later new kinds only counted",
             kResolveCensusKeys);
    if (seen != ResolveSeen::kNew) return;
    char where[96] = "whole";
    if (region)
        std::snprintf(where, sizeof(where), "region %ld,%ld-%ld,%ld at %u,%u", rect ? rect->left : 0L,
                      rect ? rect->top : 0L, rect ? rect->right : static_cast<long>(sd.Width),
                      rect ? rect->bottom : static_cast<long>(sd.Height), dstX, dstY);
    logf(
        "d3d12 multiview: resolve census: first: %s %p (%llux%u, %u samples, fmt %d) -> %s %p (%llux%u, fmt %d), "
        "format asked %d, %s, subresources %u -> %u, list type %d, eye %ux%u",
        resolve_kind_name(k.src), static_cast<void*>(src), static_cast<unsigned long long>(sd.Width), sd.Height,
        sd.SampleDesc.Count, static_cast<int>(sd.Format), resolve_kind_name(k.dst), static_cast<void*>(dst),
        static_cast<unsigned long long>(dd.Width), dd.Height, static_cast<int>(dd.Format), static_cast<int>(format),
        where, srcSub, dstSub, static_cast<int>(l->GetType()), g.eyeW, g.eyeH);
}

void msaa_diag_frame() {
    if (!resolveCensusOn.load(std::memory_order_relaxed)) return;
    static ULONGLONG at = 0;
    static uint64_t last[7] = {};
    const ULONGLONG now = GetTickCount64();
    if (now - at < 1000) return;
    at = now;
    const uint64_t c[7] = {resolveCount.load(),   resolveRegions.load(), resolveMs.load(),     resolveInto[0].load(),
                           resolveInto[1].load(), resolveInto[2].load(), resolveInto[3].load()};
    logf(
        "d3d12 multiview: resolve census: per second: %llu resolve(s), %llu of a region, %llu from a multisampled "
        "source; into a room %llu, an eye-size non-room %llu, an atlas-size non-room %llu, other %llu",
        static_cast<unsigned long long>(c[0] - last[0]), static_cast<unsigned long long>(c[1] - last[1]),
        static_cast<unsigned long long>(c[2] - last[2]), static_cast<unsigned long long>(c[3] - last[3]),
        static_cast<unsigned long long>(c[4] - last[4]), static_cast<unsigned long long>(c[5] - last[5]),
        static_cast<unsigned long long>(c[6] - last[6]));
    std::memcpy(last, c, sizeof(last));
}

// ---- the census's sample counts ----
// One texture or buffer: its size, format, sample count and whether it is a room.
void samples_describe(std::string& out, ID3D12Resource* r, bool& ms) {
    if (!r) return;
    char one[128];
    const D3D12_RESOURCE_DESC d = real_desc(r);
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        std::snprintf(one, sizeof(one), "%sbuffer %p %llu B", out.empty() ? "" : ", ", static_cast<void*>(r),
                      static_cast<unsigned long long>(d.Width));
    } else {
        ms = ms || d.SampleDesc.Count > 1;
        std::snprintf(one, sizeof(one), "%s%p %llux%ux%u fmt %d, %u sample(s)%s", out.empty() ? "" : ", ",
                      static_cast<void*>(r), static_cast<unsigned long long>(d.Width), d.Height, d.DepthOrArraySize,
                      static_cast<int>(d.Format), d.SampleDesc.Count, room_of(r) ? " (a room)" : "");
    }
    out += one;
}
void census_samples_say(const ListState& s, const UINT (&groups)[3]) {
    if (ownCalls || !liveRulesGen.load(std::memory_order_relaxed)) return;
    const LivePlan* plan = live_plan_of(const_cast<ListState&>(s), true);
    if (plan && plan->known) return;  // (a shader with a rule: the census line says what it judged)
    uint64_t h = cs_hash(s.gamePso);
    if (!h) {  // (as the census's verdict names it: the hash live eyes noted at the pipeline's making)
        AcquireSRWLockShared(&livePipesLock);
        if (const auto it = livePipes.find(s.gamePso); it != livePipes.end() && it->second.n) h = it->second.sh[0].hash;
        ReleaseSRWLockShared(&livePipesLock);
    }
    if (!h) h = reinterpret_cast<uintptr_t>(s.gamePso);  // (no hash known: one line a pipeline)
    static std::mutex lock;
    static std::unordered_set<uint64_t> named;
    {
        std::lock_guard<std::mutex> hold(lock);
        if (named.size() >= 512 || !named.insert(h).second) return;  // (bounded: a session's unruled shaders)
    }
    std::string reads, writes;
    bool readsMs = false, writesMs = false;
    for (uint32_t i = 0; i < s.liveReadN && i < 6; ++i)
        samples_describe(reads, static_cast<ID3D12Resource*>(const_cast<void*>(s.liveRead[i])), readsMs);
    for (uint32_t i = 0; i < s.liveWroteN && i < 6; ++i)
        samples_describe(writes, static_cast<ID3D12Resource*>(const_cast<void*>(s.liveWrote[i])), writesMs);
    logf(
        "d3d12 multiview: live eyes: census: samples: cs %016llx (pipeline %p) dispatch %ux%ux%u: reads a "
        "multisampled texture=%d; reads %s%s; writes %s%s (each shader with no rule named once a session)",
        static_cast<unsigned long long>(h), static_cast<const void*>(s.gamePso), groups[0], groups[1], groups[2],
        readsMs ? 1 : 0, reads.empty() ? "nothing recorded" : reads.c_str(),
        s.liveReadsKnown ? "" : " (not all seen: a table unbounded, bindless or not recorded)",
        writes.empty() ? "nothing recorded" : writes.c_str(),
        s.writesKnown ? "" : " (not all seen: tables unbounded or not recorded)");
}

// ---- the refusal trace ----
// Slice 1's state of a room as this list knows it, and which list left it when this list set none.
void slice1_state_text(std::string& out, List* l, const ListState& s, ID3D12Resource* r, const Room& info) {
    char one[224];
    const FocusStore store = focus_store(r, info);
    const UINT sub = store.sub(0);
    D3D12_RESOURCE_STATES st{};
    if (state_in_flight(s, store.resource, sub)) {
        std::snprintf(one, sizeof(one), "slice 1 (sub %u): a split barrier begun in this list, not ended", sub);
    } else if (state_in_list(s, store.resource, sub, st)) {
        std::snprintf(one, sizeof(one), "slice 1 (sub %u): 0x%x by this list's barriers", sub,
                      static_cast<unsigned>(st));
    } else {
        ClosedState c{};
        bool found = false, whole = false;
        const void* ourQueue = nullptr;
        AcquireSRWLockShared(&closedLock);
        if (const auto it = closedStates.find({store.resource, sub}); it != closedStates.end())
            c = it->second, found = true;
        else if (const auto all = closedStates.find({store.resource, UINT_MAX}); all != closedStates.end())
            c = all->second, found = whole = true;
        if (const auto q = listQueue.find(l); q != listQueue.end()) ourQueue = q->second;
        ReleaseSRWLockShared(&closedLock);
        if (found)
            std::snprintf(one, sizeof(one),
                          "slice 1 (sub %u): none in this list; 0x%x left%s by list %p (submitted %d, queue %p, this "
                          "list's %p)",
                          sub, static_cast<unsigned>(c.state), whole ? " for all subresources" : "", c.list,
                          c.submitted ? 1 : 0, c.queue, ourQueue);
        else
            std::snprintf(one, sizeof(one), "slice 1 (sub %u): none in this list, no closed list left it a state", sub);
    }
    out += one;
}
void texture_text(std::string& out, List* l, const ListState& s, const char* what, ID3D12Resource* r) {
    char one[160];
    if (!r) {
        std::snprintf(one, sizeof(one), "%s%s none", out.empty() ? "" : "; ", what);
        out += one;
        return;
    }
    Room info{};
    const bool room = room_of(r, &info);
    const D3D12_RESOURCE_DESC d = real_desc(r);
    std::snprintf(one, sizeof(one), "%s%s %p (%llux%u fmt %d, %u sample(s)%s)", out.empty() ? "" : "; ", what,
                  static_cast<void*>(r), static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
                  d.SampleDesc.Count, room ? ", a room" : ", not a room");
    out += one;
    if (room) {
        out += ": ";
        slice1_state_text(out, l, s, r, info);
    }
}
bool is_depth_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            return true;
        default:
            return false;
    }
}
// The depth candidates: the multisampled depth the scene colour's passes bound (MSAA (b)'s), the list's depth target,
// the room last bound as one, and every multisampled room of a depth format (at most 6).
void depth_text(std::string& out, List* l, const ListState& s) {
    ID3D12Resource* named[3] = {msaaDepthRoom.load(std::memory_order_relaxed), s.dsRoomResource,
                                lastDepthRoom.load(std::memory_order_relaxed)};
    texture_text(out, l, s, "the scene passes' multisampled depth", named[0]);
    texture_text(out, l, s, "this list's depth target", named[1]);
    texture_text(out, l, s, "the room last bound as depth", named[2]);
    ID3D12Resource* others[6] = {};
    uint32_t n = 0, more = 0;
    AcquireSRWLockShared(&roomLock);
    for (const auto& [r, room] : rooms)
        if (room.samples > 1 && is_depth_format(room.format) && r != named[0] && r != named[1] && r != named[2]) {
            if (n < 6)
                others[n++] = r;
            else
                ++more;
        }
    ReleaseSRWLockShared(&roomLock);
    for (uint32_t i = 0; i < n; ++i) texture_text(out, l, s, "a multisampled depth room", others[i]);
    if (more) out += "; " + std::to_string(more) + " more multisampled depth room(s)";
}
bool trace_first(const char* tag, const char* why) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = tag; *p; ++p) h = (h ^ static_cast<uint8_t>(*p)) * 1099511628211ull;
    for (const char* p = why ? why : ""; *p; ++p) h = (h ^ static_cast<uint8_t>(*p)) * 1099511628211ull;
    static std::mutex lock;
    static SeenOnce<uint64_t, 64> seen;
    std::lock_guard<std::mutex> hold(lock);
    return seen.first(h);
}
void msaa_trace_again(List* l, const ListState& s, uint64_t shader, const char* why, ID3D12Resource* scene) {
    if (!msaaTraceOn.load(std::memory_order_relaxed) || !trace_first("again", why)) return;
    std::string bound;
    texture_text(bound, l, s, "the scene colour", scene ? scene : post.sceneRoom.load(std::memory_order_relaxed));
    depth_text(bound, l, s);
    logf(
        "d3d12 multiview: msaa trace: the game's resolve (cs %016llx) not made again: %s; list %p (type %d, in a "
        "render pass %d) had: %s (once per reason)",
        static_cast<unsigned long long>(shader), why ? why : "?", static_cast<void*>(l), static_cast<int>(l->GetType()),
        s.renderPass ? 1 : 0, bound.c_str());
}
void msaa_trace_fill(List* l, const ListState& s, ID3D12Resource* read, ID3D12Resource* msDepth, const char* why) {
    if (!msaaTraceOn.load(std::memory_order_relaxed) || !trace_first("fill", why)) return;
    std::string bound;
    texture_text(bound, l, s, "the producer's room read", read);
    texture_text(bound, l, s, "the scene colour", post.sceneRoom.load(std::memory_order_relaxed));
    if (msDepth != msaaDepthRoom.load(std::memory_order_relaxed))
        texture_text(bound, l, s, "the multisampled depth asked", msDepth);
    depth_text(bound, l, s);
    logf(
        "d3d12 multiview: msaa trace: the MSAA depth fill refused: %s; pipeline %p, list %p (type %d, in a render "
        "pass %d) had: %s (once per reason)",
        why ? why : "?", static_cast<const void*>(s.gamePso), static_cast<void*>(l), static_cast<int>(l->GetType()),
        s.renderPass ? 1 : 0, bound.c_str());
}

}  // namespace impl

void set_resolve_census(bool on) {
    if (impl::resolveCensusOn.exchange(on) != on)
        logf("d3d12 multiview: resolve census %s (ace_multiview_resolve_census=%d)",
             on ? "on: each distinct resolve of the game's named once, a count each second; nothing drawn changed"
                : "off",
             on ? 1 : 0);
}
void set_msaa_trace(bool on) {
    if (impl::msaaTraceOn.exchange(on) != on)
        logf("d3d12 multiview: msaa trace %s (ace_multiview_msaa_trace=%d)",
             on ? "on: each refusal of the game's resolve made again or of the MSAA depth fill named once a reason "
                  "with what the list had bound"
                : "off",
             on ? 1 : 0);
}
void set_live_slice1_msaa(bool on) {
    if (impl::liveSlice1MsaaOn.exchange(on) != on)
        logf("d3d12 multiview: live eyes: slice 1 under MSAA %s (ace_multiview_live_slice1_msaa=%d)",
             on ? "on: slice-1 mode takes multisampled rooms (the eyes drawn into the region by their own call, the "
                  "game's resolves resized by the mod's rules, the focus views in slice 1); a mod reads it as "
                  "SQVFR_MV12_LIVE_MSAA_OFFERED 1"
                : "off: multisampled rooms refuse slice-1 mode, the launch size holds under MSAA as before",
             on ? 1 : 0);
}

void set_focus_textures_msaa(bool on) {
    if (compMsaaOn.exchange(on) != on)
        logf("d3d12 multiview: focus textures under MSAA %s (ace_multiview_focus_textures_msaa=%d)",
             on ? "on: multisampled rooms take focus textures of their sample count, the focus image by our box "
                  "resolve"
                : "off: under MSAA the focus views stay in slice 1 at its capped size, as before",
             on ? 1 : 0);
}

}  // namespace simqvfr::mv12
