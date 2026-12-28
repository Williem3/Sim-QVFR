// [experiment] ace_multiview_leave_out: a diagnostic that leaves the focus work of chosen pipelines out of the focus
// views (the eyes drawn exactly as always), to name the pass that darkens a focus view where the eyes are right. The
// pipelines that do focus work are kept by their original shader hashes; the list is frozen once (sorted by those
// hashes, the same between starts) so the groups of a search don't shift. _leave_out_dump describes one pipeline's
// next focus call and its eye's; _leave_out_fill clears a left-out redraw's focus view where that is safe.
// Nothing is looked up while the key is empty. (recon: ace/four-views-shadow-pass-plan)
#include "engine/multiview/leave_out.h"
#include "engine/multiview/logic_leave_out.h"
#include "engine/multiview/logic_doubling.h"
#include "engine/multiview/cbv_readback.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/d3d12_multiview.h"
#include "log.h"

#include <cstdarg>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>

namespace simqvfr::mv12 {
namespace impl {

std::string pipeline_text(const void* pso);  // (slice1_fresh.cpp)
std::atomic<bool> leaveOutOn{false};
thread_local bool leaveFocusCall = false;

namespace {

constexpr uint32_t kMostListLines = 4096, kMostDumpLines = 128, kMostSharedSaid = 64;
constexpr uint64_t kDumpRowsAfter = 8;    // (frames: the dump's constant buffers read once their lists have run)
std::atomic<uint32_t> collectFrames{30};  // focus work seen before the list freezes (a frame or two of every pass)
std::atomic<int> fillMode{0};             // 0 none, 1 black, 2 white

struct Entry {
    LeaveOutKey key;
    uint8_t kinds = 0;            // LeaveKind bits (lock)
    int index = -1;               // its number in the frozen list; -1: not frozen yet, or first seen after
    bool late = false;            // first seen after the freeze: never left out by number
    const void* first = nullptr;  // the first pipeline seen with it (the list line's)
    PipeOutputs out;
    std::atomic<uint64_t> used{0};  // the frame (+1) of its last call left out
};
struct Decision {
    uint64_t gen = 0;
    Entry* entry = nullptr;
    int hash = -1;  // which hash of a hash: set names it
    bool named = false, dump = false;
    uint8_t kinds = 0;
};

SRWLOCK lock = SRWLOCK_INIT;  // all below
std::map<LeaveOutKey, std::unique_ptr<Entry>> entries;
std::vector<Entry*> frozenList;
bool frozen = false;
uint64_t frozenFrame = 0, lateN = 0;
std::unordered_map<const void*, Decision> decisions;
std::unordered_map<const void*, PipeOutputs> outputs;
LeaveOutAsk ask;
std::string askText;
uint32_t setN = 0;
uint64_t gen = 1;
bool dumpArmed = false;
std::unique_ptr<std::atomic<uint64_t>[]> hashUsed;  // per hash of a hash: set, the frame (+1) of its last call

std::atomic<uint64_t> leftDraws{0}, leftDispatches{0}, fillsMade{0}, fillsNot{0}, sharedCalls{0};
std::atomic<bool> dumpTake{false};  // the dump armed and not yet described

// Frame thread only.
enum Phase { kIdle, kCollect, kArmed, kCounting };
Phase phase = kIdle;
uint64_t collectUntil = 0, countFrame = 0, registeringSince = 0;
bool wasOn = false;

// The key's last values and what changed (set_leave_out, taken at the next frame).
std::mutex pendLock;
std::string lastText, pendText, lastFill;
bool lastDump = false, pendNew = false;
int pendDump = -1;

// The dump's constant buffers read back, written kDumpRowsAfter frames on.
std::mutex dumpLock;
struct DumpRows {
    std::string name;
    CbvShot shot;
};
std::vector<DumpRows> dumpRows;
uint64_t dumpRowsFrame = 0;
uint32_t dumpSet = 0;
std::set<const void*> sharedSaid;

std::string kinds_text(uint8_t k) {
    static const char* kNames[] = {"doubled draw", "per-eye redraw", "post draw", "post dispatch", "final pass"};
    std::string t;
    for (int i = 0; i < 5; ++i)
        if (k >> i & 1) t += (t.empty() ? "" : " + ") + std::string(kNames[i]);
    return t.empty() ? "none" : t;
}
std::string key_text() {  // (lock)
    return askText.empty() ? std::string("none") : askText;
}

// (lock, exclusive) The entry of `pso`'s key, made when it is new.
Entry* entry_for(const void* pso) {
    PipeOutputs o;
    if (const auto it = outputs.find(pso); it != outputs.end()) o = it->second;
    // (its stream's shaders, else the census's table: a compute pipeline's cs)
    const std::pair<uint64_t, uint64_t> h = o.vs ? std::pair<uint64_t, uint64_t>{o.vs, o.ps} : pso_hashes(pso);
    const LeaveOutKey key{h.first, h.second, o.signature()};
    std::unique_ptr<Entry>& e = entries[key];
    if (!e) {
        e = std::make_unique<Entry>();
        e->key = key;
        e->first = pso;
        e->out = o;
        e->late = frozen;
        if (frozen) ++lateN;
    }
    return e.get();
}
// (lock, exclusive) `pso`'s decision under the set now.
Decision decide(const void* pso, uint8_t kind) {
    Decision& d = decisions[pso];
    if (d.gen != gen || !d.entry) {
        d.entry = entry_for(pso);
        d.hash = leave_out_hash_index(ask, d.entry->key.a, d.entry->key.b);
        d.named = ask.kind == LeaveOutAsk::kHash ? d.hash >= 0
                                                 : frozen && d.entry->index >= 0 &&
                                                       leave_out_names_index(ask, static_cast<uint32_t>(d.entry->index),
                                                                             static_cast<uint32_t>(frozenList.size()));
        d.dump = d.named && dumpArmed;  // (the dump's pipeline: drawn, described once)
        if (d.dump) d.named = false;
        d.gen = gen;
    }
    d.entry->kinds |= kind;
    d.kinds |= kind;
    return d;
}

void list_lines(uint64_t frame) {  // (lock held shared or exclusive)
    uint32_t n = 0;
    for (const Entry* e : frozenList) {
        if (n++ >= kMostListLines) break;
        const bool compute = (e->kinds & (kLeavePostDispatch)) && !(e->kinds & ~kLeavePostDispatch);
        char h[80];
        if (compute)
            std::snprintf(h, sizeof(h), "cs %016llx", static_cast<unsigned long long>(e->key.a));
        else
            std::snprintf(h, sizeof(h), "vs %016llx ps %016llx", static_cast<unsigned long long>(e->key.a),
                          static_cast<unsigned long long>(e->key.b));
        logf("d3d12 multiview: leave out: list #%d of %zu: %s (pipeline %p first): %s; %s", e->index, frozenList.size(),
             kinds_text(e->kinds).c_str(), e->first, h,
             compute ? "a dispatch (it writes through UAVs: no blend)" : pipe_outputs_text(e->out).c_str());
    }
    logf(
        "d3d12 multiview: leave out: list: %zu pipeline(s) with focus work, frozen at frame %llu (in the order "
        "of their original shader hashes, then their outputs; numbers from 0)%s; %llu first seen after the freeze "
        "(never left out by number); written at frame %llu",
        frozenList.size(), static_cast<unsigned long long>(frozenFrame),
        frozenList.size() > kMostListLines ? " (lines past 4096 not written)" : "",
        static_cast<unsigned long long>(lateN), static_cast<unsigned long long>(frame));
}
void freeze(uint64_t frame) {  // (lock, exclusive)
    frozenList.clear();
    for (auto& [key, e] : entries)
        if (!e->late) e->index = static_cast<int>(frozenList.size()), frozenList.push_back(e.get());
    frozen = true;
    frozenFrame = frame;
    ++gen;
}

std::string ask_text_now() {  // (lock) what the set names, for its lines
    const uint32_t size = static_cast<uint32_t>(frozenList.size());
    char t[256];
    switch (ask.kind) {
        case LeaveOutAsk::kNone:
            return "nothing left out (the key empty)";
        case LeaveOutAsk::kList:
            return "the numbered list written, nothing left out";
        case LeaveOutAsk::kHalf:
            if (!frozen)
                return "group " + std::to_string(ask.group) + " of " + std::to_string(ask.groups) +
                       " of the list once it freezes";
            std::snprintf(t, sizeof(t), "group %u of %u of the frozen list: %u of %u pipeline(s) named (#%u-#%u)",
                          ask.group, ask.groups, leave_out_named_count(ask, size), size,
                          leave_out_group(ask.group, ask.groups, size).first,
                          leave_out_group(ask.group, ask.groups, size).second
                              ? leave_out_group(ask.group, ask.groups, size).second - 1
                              : 0);
            return t;
        case LeaveOutAsk::kNumbers:
            if (!frozen) return "numbers of the list once it freezes";
            std::snprintf(t, sizeof(t), "%u of %u pipeline(s) of the frozen list named",
                          leave_out_named_count(ask, size), size);
            return t;
        case LeaveOutAsk::kHash:
            return std::to_string(ask.hashes.size()) + " hash(es) named: any pipeline with one as its vs, ps or cs";
        default:
            return "NOT understood (" + ask.why + "): nothing left out";
    }
}

// The asked set taken (frame thread): its change line, the list frozen when it needs one and focus work was seen long
// enough, else collected first.
void publish(const std::string& text, uint64_t frame) {
    const LeaveOutAsk a = parse_leave_out(text);
    const bool on = a.kind != LeaveOutAsk::kNone && a.kind != LeaveOutAsk::kBad;
    AcquireSRWLockExclusive(&lock);
    ask = a;
    askText = leave_out_trim(text);
    const uint32_t n = ++setN;
    ++gen;
    dumpArmed = false;
    dumpTake.store(false);
    hashUsed.reset(a.hashes.empty() ? nullptr : new std::atomic<uint64_t>[a.hashes.size()]());
    if (on && !wasOn) registeringSince = frame;
    wasOn = on;
    bool listNow = false;
    phase = kArmed;
    if (a.needs_list() && !frozen) {
        if (frame >= registeringSince + collectFrames.load()) {
            freeze(frame);
            listNow = true;
        } else {
            phase = kCollect;
            collectUntil = registeringSince + collectFrames.load();
        }
    } else if (a.kind == LeaveOutAsk::kList) {
        listNow = true;  // (frozen already: written again)
    }
    const std::string what = ask_text_now(), key = key_text();
    const uint64_t wait = phase == kCollect ? collectUntil - frame : 0;
    ReleaseSRWLockExclusive(&lock);
    leaveOutOn.store(on, std::memory_order_relaxed);
    logf(
        "d3d12 multiview: leave out: set %u asked at frame %llu (ace_multiview_leave_out=%s): %s; frozen list of %zu "
        "pipeline(s)%s",
        n, static_cast<unsigned long long>(frame), key.c_str(), what.c_str(), frozen ? frozenList.size() : size_t{0},
        phase == kCollect ? (" (not frozen yet: it freezes in " + std::to_string(wait) +
                             " frame(s), from the focus work seen; nothing left out until then)")
                                .c_str()
        : frozen          ? ""
                          : " (not frozen: hash: needs no list)");
    if (listNow) {
        AcquireSRWLockShared(&lock);
        list_lines(frame);
        ReleaseSRWLockShared(&lock);
    }
}

// The dump key changed (frame thread): armed only on a change to 1 while the set names exactly one pipeline.
void publish_dump(bool on) {
    AcquireSRWLockExclusive(&lock);
    const bool one = ask.names_one() && (ask.kind == LeaveOutAsk::kHash || frozen);
    dumpArmed = on && one;
    dumpTake.store(dumpArmed);
    ++gen;
    const uint32_t n = setN;
    const std::string key = key_text();
    ReleaseSRWLockExclusive(&lock);
    if (!on)
        logf("d3d12 multiview: leave out: dump off (ace_multiview_leave_out_dump=0)");
    else if (one)
        logf(
            "d3d12 multiview: leave out: dump armed for set %u (%s): the named pipeline is NOT left out while the dump "
            "key is 1; its next focus call and its eye's are described",
            n, key.c_str());
    else
        logf(
            "d3d12 multiview: leave out: dump asked, but set %u (%s) doesn't name exactly one pipeline (hash: with one "
            "hash, or list: one number of a frozen list): not armed",
            n, key.c_str());
}

// ---- the dump: one call's eye and focus view described, one line an item ----

struct FocusSide {
    const D3D12_VIEWPORT* vp = nullptr;
    const D3D12_RECT* rc = nullptr;
    const PostPlan* plan = nullptr;
    int eye = -1;
};
std::string res_text(ID3D12Resource* r) {
    if (!r) return "none";
    D3D12_RESOURCE_DESC d{};
    {
        Own own;
        d = real_desc(r);
    }
    char t[160];
    std::snprintf(t, sizeof(t), "%p %llux%u x%u fmt %d mips %u samples %u", static_cast<void*>(r),
                  static_cast<unsigned long long>(d.Width), d.Height, d.DepthOrArraySize, static_cast<int>(d.Format),
                  d.MipLevels, d.SampleDesc.Count);
    return t;
}
std::string vp_text(const D3D12_VIEWPORT& v) {
    char t[128];
    std::snprintf(t, sizeof(t), "%g,%g %gx%g depth %g-%g", v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth,
                  v.MaxDepth);
    return t;
}
std::string rc_text(const D3D12_RECT& r) {
    char t[96];
    std::snprintf(t, sizeof(t), "%ld,%ld-%ld,%ld", r.left, r.top, r.right, r.bottom);
    return t;
}
std::string our_rows(D3D12_GPU_VIRTUAL_ADDRESS va) {
    const D3D12_GPU_VIRTUAL_ADDRESS base = constantsVa.load(std::memory_order_acquire);
    if (!va || !base || !constantsMapped || va < base) return "not mapped";
    float r[kRows * 4];
    std::memcpy(r, constantsMapped + (va - base), sizeof(r));
    return cbv_rows_text(r, sizeof(r));
}
void dump_line(uint32_t& lines, const char* fmt, ...) {  // (one of the dump's lines, kMostDumpLines at most)
    if (lines >= kMostDumpLines) return;
    char t[1024];
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(t, sizeof(t), fmt, a);
    va_end(a);
    logf("d3d12 multiview: leave out: dump: %s%s", t, ++lines == kMostDumpLines ? " (the dump's last line)" : "");
}
void describe(List* l, const ListState& s, const void* pso, uint8_t kind, const FocusSide& f) {
    std::lock_guard<std::mutex> guard(dumpLock);
    uint32_t lines = 0;
    AcquireSRWLockShared(&lock);
    dumpSet = setN;
    ReleaseSRWLockShared(&lock);
    const bool dispatch = kind == kLeavePostDispatch;
    const uint64_t frame = frames.load(std::memory_order_relaxed) + 1;
    dump_line(
        lines,
        "set %u: pipeline %s (%s) in frame %llu: the eye's call as the list has it, the focus view's as we bind it",
        dumpSet, pipeline_text(pso).c_str(), kinds_text(kind).c_str(), static_cast<unsigned long long>(frame));
    if (!dispatch) {
        for (UINT i = 0; i < s.vpN; ++i) dump_line(lines, "eye viewport %u: %s", i, vp_text(s.vps[i]).c_str());
        for (UINT i = 0; i < s.scN; ++i) dump_line(lines, "eye scissor %u: %s", i, rc_text(s.scs[i]).c_str());
        if (f.vp) dump_line(lines, "focus viewport: %s", vp_text(*f.vp).c_str());
        if (f.rc) dump_line(lines, "focus scissor: %s", rc_text(*f.rc).c_str());
        if (!f.vp && kind == kLeaveDoubled)
            dump_line(lines,
                      "focus views: drawn by the same call (its twin's other instances, or the split's second call), "
                      "placed by our rows (root parameter %u below)",
                      s.rootIndex);
        for (UINT i = 0; i < s.rtN && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            dump_line(lines, "eye target %u: %s", i, res_text(mask_writer_view(s.rtBoth[i])).c_str());
            if (s.comp && s.compRt[i])
                dump_line(lines, "focus target %u: our focus texture %s", i, res_text(s.compRt[i]->tex.Get()).c_str());
            else
                dump_line(lines, "focus target %u: %s", i,
                          s.rtSecond[i].ptr ? "slice 1 of the same texture (our view)" : "none");
        }
        if (s.dsBound)
            dump_line(lines, "depth: %s%s", res_text(mask_writer_view(s.dsBoth)).c_str(),
                      s.dsReadOnly ? " (read only)" : "");
    } else if (f.plan) {
        dump_line(lines, "dispatch: %u x %u x %u groups for the focus views", f.plan->groups[0], f.plan->groups[1],
                  f.plan->groups[2]);
    }
    ID3D12RootSignature* root = dispatch ? s.computeRoot : s.gfxRoot;
    const std::shared_ptr<const RootShape> shape = root ? shape_of(root) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape)
        dump_line(lines, "root signature %p: its shape not known: the bindings not listed", static_cast<void*>(root));
    uint32_t shots = 0;
    const auto walk = [&](size_t i, UINT64 table, const char* whose) {
        const TableShape& t = shape->params[i];
        for (int uav = 0; uav < 2; ++uav)
            for (const TableShape::SrvRange& r : uav ? t.uavRanges : t.srvRanges) {
                if (r.count == UINT_MAX || r.count > 16) {
                    dump_line(lines, "%s param %zu table: %s range t/u%u space %u of %s descriptors: not walked", whose,
                              i, uav ? "UAV" : "SRV", r.base, r.space, r.count == UINT_MAX ? "unbounded" : "many");
                    continue;
                }
                for (uint32_t k = 0; k < r.count; ++k) {
                    DescRecord d{};
                    const bool known = step && census_descriptor(table + UINT64{r.offset + k} * step, d);
                    dump_line(lines, "%s param %zu table +%u (%s%u space %u): %s%s", whose, i, r.offset + k,
                              uav ? "u" : "t", r.base + k, r.space,
                              known && d.resource ? res_text(d.resource).c_str() : "not recorded",
                              known && d.kind == 2 ? " (UAV)" : "");
                }
            }
    };
    for (size_t i = 0; shape && i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (t.table) {
            if (t.sampler) continue;
            const UINT64 table = dispatch ? s.computeTables[i] : s.gfxTables[i];
            if (!table) {
                dump_line(lines, "param %zu: a table not set", i);
                continue;
            }
            walk(i, table, "eye");
            for (uint32_t k = 0; f.plan && k < f.plan->nSwaps; ++k)
                if (f.plan->swaps[k].param == i) walk(i, f.plan->swaps[k].gpu, "focus view's");
            continue;
        }
        if (t.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            const uint32_t* c = dispatch ? s.consts.get() : s.gfxConsts.get();
            const uint64_t set = dispatch ? s.constSet[i] : s.gfxConstSet[i];
            std::string v;
            for (uint32_t k = 0; c && k < std::min<uint32_t>(t.constants, 64); ++k) {
                char one[40];
                float fv;
                std::memcpy(&fv, &c[i * 64 + k], 4);
                std::snprintf(one, sizeof(one), "%s%08x(%g)", v.empty() ? "" : " ", c[i * 64 + k], fv);
                v += (set >> k & 1) ? one : (v.empty() ? "-" : " -");
            }
            dump_line(lines, "param %zu: %u root constant(s), the same for eye and focus view: %s", i, t.constants,
                      v.empty() ? "none set" : v.c_str());
            continue;
        }
        if (t.type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            const D3D12_GPU_VIRTUAL_ADDRESS va = dispatch ? (s.computeKind[i] == 3 ? s.computeVa[i] : 0) : s.gfxCbv[i];
            if (!dispatch && i == s.rootIndex) {
                const uint32_t slot = frameSlot.load(std::memory_order_acquire);
                dump_line(lines, "param %zu: our rows, eye (flag 0, frame slot %u): %s", i, slot,
                          our_rows(cbv_at(slot, false)).c_str());
                const D3D12_GPU_VIRTUAL_ADDRESS fv =
                    kind == kLeavePerEye && f.eye >= 0 ? per_eye_cbv(slot, f.eye, true) : cbv_at(slot, true);
                dump_line(lines, "param %zu: our rows, focus view (%s): %s", i,
                          kind == kLeavePerEye ? "the eye's own, flag 1" : "flag 1", our_rows(fv).c_str());
                continue;
            }
            if (!va) {
                dump_line(lines, "param %zu: a root CBV not set", i);
                continue;
            }
            if (s.renderPass) {
                dump_line(lines, "param %zu: root CBV %llx: in a render pass, not read back", i,
                          static_cast<unsigned long long>(va));
                continue;
            }
            DumpRows r;
            r.name = "param " + std::to_string(i) + " root CBV (the same for eye and focus view)";
            r.shot = cbv_shot(l, va);
            dump_line(lines, "param %zu: root CBV %llx: %s", i, static_cast<unsigned long long>(va),
                      r.shot.rb ? "read back (its rows below, a few frames on)" : r.shot.why.c_str());
            if (r.shot.rb) dumpRows.push_back(std::move(r)), ++shots;
            continue;
        }
        const UINT64 va =
            dispatch ? s.computeVa[i] : (t.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? s.gfxSrv[i] : s.gfxUav[i]);
        dump_line(lines, "param %zu: a root %s at %llx", i, t.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "SRV" : "UAV",
                  static_cast<unsigned long long>(va));
    }
    dumpRowsFrame = frames.load(std::memory_order_relaxed);
    dump_line(lines, "done: %u dump_line(lines, s); %u constant buffer(s) read back, written %llu frames on", lines + 1,
              shots, static_cast<unsigned long long>(kDumpRowsAfter));
}
void dump_rows_due(uint64_t frame) {
    std::lock_guard<std::mutex> guard(dumpLock);
    if (dumpRows.empty() || frame < dumpRowsFrame + kDumpRowsAfter) return;
    for (DumpRows& r : dumpRows) {
        uint8_t* p = nullptr;
        if (FAILED(r.shot.rb->Map(0, nullptr, reinterpret_cast<void**>(&p)))) {
            logf("d3d12 multiview: leave out: dump: set %u: %s: our readback didn't map", dumpSet, r.name.c_str());
            continue;
        }
        const std::string rows = cbv_rows_text(reinterpret_cast<const float*>(p), r.shot.bytes);
        r.shot.rb->Unmap(0, nullptr);
        logf("d3d12 multiview: leave out: dump: set %u: %s (%llu B): %s", dumpSet, r.name.c_str(),
             static_cast<unsigned long long>(r.shot.bytes), rows.c_str());
    }
    dumpRows.clear();
}

// A call of `pso` with focus work: whether its focus part is left out (counted), or described (the dump).
bool decide_call(List* l, const ListState& s, const void* pso, uint8_t kind, const FocusSide& f) {
    if (!pso) return false;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    Decision d;
    bool have = false;
    AcquireSRWLockShared(&lock);
    if (const auto it = decisions.find(pso);
        it != decisions.end() && it->second.gen == gen && (it->second.kinds & kind)) {
        d = it->second;
        have = true;
        if (d.named) {
            d.entry->used.store(now, std::memory_order_relaxed);
            if (d.hash >= 0 && hashUsed) hashUsed[d.hash].store(now, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockShared(&lock);
    if (!have) {
        AcquireSRWLockExclusive(&lock);
        d = decide(pso, kind);
        if (d.named) {
            d.entry->used.store(now, std::memory_order_relaxed);
            if (d.hash >= 0 && hashUsed) hashUsed[d.hash].store(now, std::memory_order_relaxed);
        }
        ReleaseSRWLockExclusive(&lock);
    }
    if (d.dump) {
        if (dumpTake.exchange(false)) describe(l, s, pso, kind, f);
        return false;
    }
    if (!d.named) return false;
    (kind == kLeavePostDispatch ? leftDispatches : leftDraws).fetch_add(1, std::memory_order_relaxed);
    return true;
}

// The left-out redraw's focus view cleared (its targets' focus views, known bound and in the render-target state: the
// slice-1 views or the focus textures the redraw would have drawn into), `rect` of them.
void fill(List* l, const ListState& s, const D3D12_RECT& rect) {
    const int mode = fillMode.load(std::memory_order_relaxed);
    if (!mode) return;
    bool ok = !s.renderPass && s.rtN > 0 && s.rtN <= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
    for (UINT i = 0; ok && i < s.rtN; ++i) ok = s.rtSecond[i].ptr != 0;
    if (!ok) {
        fillsNot.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const float black[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1};
    for (UINT i = 0; i < s.rtN; ++i) clearRtvOriginal(l, s.rtSecond[i], mode == 1 ? black : white, 1, &rect);
    fillsMade.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

bool leave_out_slow(List* l, const ListState& s, ID3D12PipelineState* pso, uint8_t kind, const D3D12_VIEWPORT* focusVp,
                    const D3D12_RECT* focusRc) {
    FocusSide f;
    f.vp = focusVp, f.rc = focusRc;
    return decide_call(l, s, pso, kind, f);
}
bool leave_out_per_eye_slow(List* l, const ListState& s, const Geometry& g, int eye) {
    if (!s.vpN) return false;
    const D3D12_VIEWPORT v = focus_viewport(g, eye, s.vps[0].MinDepth, s.vps[0].MaxDepth);
    const D3D12_RECT r{static_cast<LONG>(v.TopLeftX), 0, static_cast<LONG>(v.TopLeftX + v.Width),
                       static_cast<LONG>(v.Height)};
    FocusSide f;
    f.vp = &v, f.rc = &r, f.eye = eye;
    return decide_call(l, s, s.gamePso, kLeavePerEye, f);
}
bool leave_out_fills() {
    return fillMode.load(std::memory_order_relaxed) != 0;
}
void leave_out_fill_per_eye(List* l, const ListState& s, const D3D12_RECT& rect) {
    fill(l, s, rect);
}
bool leave_out_post_slow(List* l, const ListState& s, bool dispatch, bool finalPass, const PostPlan& plan) {
    const uint8_t kind = finalPass ? kLeaveFinal : dispatch ? kLeavePostDispatch : kLeavePostDraw;
    FocusSide f;
    f.vp = dispatch ? nullptr : &plan.vp;
    f.rc = dispatch ? nullptr : &plan.sc;
    f.plan = &plan;
    if (!decide_call(l, s, s.gamePso, kind, f)) return false;
    if (fillMode.load(std::memory_order_relaxed)) {
        if (dispatch || finalPass || plan.tailOurs)  // (a UAV write, our final texture, a display tail's: not cleared)
            fillsNot.fetch_add(1, std::memory_order_relaxed);
        else
            fill(l, s, plan.sc);
    }
    return true;
}
void leave_out_shared_slow(const ListState& s) {
    if (!s.gamePso) return;
    const std::pair<uint64_t, uint64_t> h = pso_hashes(s.gamePso);
    AcquireSRWLockShared(&lock);
    const bool named = leave_out_hash_index(ask, h.first, h.second) >= 0;
    ReleaseSRWLockShared(&lock);
    if (!named) return;
    sharedCalls.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> guard(dumpLock);
        if (sharedSaid.size() >= kMostSharedSaid || !sharedSaid.insert(s.gamePso).second) return;
    }
    logf(
        "d3d12 multiview: leave out: cs %016llx (pipeline %p): a dispatch with no focus dispatch of its own (post "
        "didn't "
        "make it again: its output is the eyes' alone, or one dispatch serves eyes and focus views): shared, not left "
        "out",
        static_cast<unsigned long long>(h.first), static_cast<void*>(s.gamePso));
}
void leave_out_note(ID3D12PipelineState* pso, const void* stream, size_t size) {
    if (!pso) return;
    PipeOutputs o;
    pipe_outputs(static_cast<const uint8_t*>(stream), size, o);
    AcquireSRWLockExclusive(&lock);
    outputs[pso] = o;
    decisions.erase(pso);  // (a pipeline made again at this address: its key read again)
    ReleaseSRWLockExclusive(&lock);
}
void leave_out_forget(const void* pso) {
    if (!pso) return;
    AcquireSRWLockExclusive(&lock);
    const bool had = outputs.erase(pso) != 0;  // (a released graphics pipeline's shaders would name it, not its cs)
    decisions.erase(pso);
    ReleaseSRWLockExclusive(&lock);
    static std::atomic<uint32_t> forgetSaid{0};
    if (had && forgetSaid.fetch_add(1, std::memory_order_relaxed) < 8)
        logf(
            "d3d12 multiview: leave out: compute pipeline %p made at a graphics pipeline's old address: that one's "
            "record forgotten (named by its cs, not the old shaders; first 8 said)",
            pso);
}
void leave_out_frame(uint64_t frame) {
    dump_rows_due(frame);
    bool newText = false;
    int dump = -1;
    std::string text;
    {
        std::lock_guard<std::mutex> guard(pendLock);
        newText = pendNew, dump = pendDump;
        text = pendText;
        pendNew = false, pendDump = -1;
    }
    if (newText) publish(text, frame);
    if (dump >= 0) publish_dump(dump == 1);
    if (newText) return;  // (counted from the next frame: in force from its start)
    if (phase == kCollect && frame >= collectUntil) {
        AcquireSRWLockExclusive(&lock);
        freeze(frame);
        const std::string what = ask_text_now(), key = key_text();
        const uint32_t n = setN;
        ReleaseSRWLockExclusive(&lock);
        logf("d3d12 multiview: leave out: set %u (%s): the list frozen at frame %llu: %s", n, key.c_str(),
             static_cast<unsigned long long>(frame), what.c_str());
        AcquireSRWLockShared(&lock);
        list_lines(frame);
        ReleaseSRWLockShared(&lock);
        phase = kArmed;
        return;
    }
    if (phase == kArmed) {  // (the next frame is the first one the set is in force from its start)
        leftDraws.store(0), leftDispatches.store(0), fillsMade.store(0), fillsNot.store(0), sharedCalls.store(0);
        countFrame = frame + 1;
        phase = kCounting;
        return;
    }
    if (phase != kCounting) return;
    phase = kIdle;
    AcquireSRWLockShared(&lock);
    uint32_t used = 0, named = 0;
    if (ask.kind == LeaveOutAsk::kHash) {
        named = static_cast<uint32_t>(ask.hashes.size());
        for (uint32_t i = 0; hashUsed && i < named; ++i) used += hashUsed[i].load() == countFrame ? 1 : 0;
    } else if (ask.kind == LeaveOutAsk::kHalf || ask.kind == LeaveOutAsk::kNumbers) {
        const uint32_t size = static_cast<uint32_t>(frozenList.size());
        for (uint32_t i = 0; i < size; ++i)
            if (leave_out_names_index(ask, i, size)) ++named, used += frozenList[i]->used.load() == countFrame ? 1 : 0;
    }
    const uint32_t n = setN;
    const std::string key = key_text();
    const uint64_t late = lateN;
    ReleaseSRWLockShared(&lock);
    logf(
        "d3d12 multiview: leave out: in force: set %u (%s): frame %llu: %llu draws and %llu dispatches left out of the "
        "focus views, %u of %u named pipelines used; fills %llu made, %llu not possible; %llu shared dispatch(es) not "
        "left out; %llu pipeline(s) first seen after the freeze",
        n, key.c_str(), static_cast<unsigned long long>(countFrame), static_cast<unsigned long long>(leftDraws.load()),
        static_cast<unsigned long long>(leftDispatches.load()), used, named,
        static_cast<unsigned long long>(fillsMade.load()), static_cast<unsigned long long>(fillsNot.load()),
        static_cast<unsigned long long>(sharedCalls.load()), static_cast<unsigned long long>(late));
}

}  // namespace impl

void set_leave_out(const char* text, bool dump, const char* fillText) {
    const std::string t = text ? leave_out_trim(text) : std::string();
    std::string f = fillText ? leave_out_trim(fillText) : std::string();
    for (char& c : f) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    {
        std::lock_guard<std::mutex> guard(impl::pendLock);
        if (t != impl::lastText) impl::lastText = impl::pendText = t, impl::pendNew = true;
        if (dump != impl::lastDump) impl::lastDump = dump, impl::pendDump = dump ? 1 : 0;
        if (f == impl::lastFill) return;
        impl::lastFill = f;
        impl::pendText = impl::lastText, impl::pendNew = true;  // (a new set: its own confirmation line)
    }
    const int mode = f == "black" ? 1 : f == "white" ? 2 : 0;
    impl::fillMode.store(mode);
    logf("d3d12 multiview: leave out: fill %s (ace_multiview_leave_out_fill=%s)%s",
         mode == 1   ? "black"
         : mode == 2 ? "white"
                     : "none",
         f.c_str(),
         mode || f.empty() ? (mode ? ": a left-out post or per-eye redraw into known render targets is a clear of its "
                                     "focus view instead"
                                   : "")
                           : ": NOT understood (black or white): no fill");
}
void leave_out_collect_frames_for_tests(uint32_t n) {
    impl::collectFrames.store(n);
}
void leave_out_graphics_at_for_tests(void* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    const std::vector<uint8_t> s = stream_of_desc(desc);
    impl::leave_out_note(static_cast<ID3D12PipelineState*>(pso), s.data(), s.size());
}

}  // namespace simqvfr::mv12
