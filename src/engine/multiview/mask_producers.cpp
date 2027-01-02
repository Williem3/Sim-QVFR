// The compute passes mv12_aa_trace names, and a mask producer's pass (its depth under MSAA, begin and end).
#include "engine/multiview/logic_msaa_vectors_log.h"
#include "engine/multiview/mask_producers.h"
#include "engine/multiview/msaa_vectors_log.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/shadow_dump.h"

namespace simqvfr::mv12 {
namespace impl {

std::string pipeline_text(const void* pso);  // (slice1_fresh.cpp)

// ---- [experiment] mv12_aa_trace: the compute passes it names (a game's own upscaler or AA run as passes), and the
// seven compute shaders of ACE's FSR seen in no dump: each one's DXIL saved once beside the session log
// (logs\mv12-aa-trace, named by the hash the trace prints), its root arguments at its first dispatch said once, the
// first four rows of its root CBVs copied on the GPU and said a few frames later. Nothing kept or done with the key off.
// (ACE game data in the core: FNV-1a hashes of its shader containers, fingerprints, not addresses. A diagnostic list
// only; the ACE mod has no way to hand the core such a list without a new ABI entry, so it stays here.)
constexpr uint64_t kAaTraceAsked[] = {0x7a518201dd323b23ull, 0x075d22ec93d20373ull, 0x8ee3f39502c6d024ull,
                                      0xb893ea3b130b6e1cull, 0x65bd724cfa701e12ull, 0xd19595528ef736cfull,
                                      0x3f69e18b981b7efdull};
constexpr size_t kAaTraceMostBytes = 64u << 20;  // (compute shaders kept until named; past it only the asked ones)
size_t aaTraceKeptBytes = 0;                                // (aaTraceLock)
bool aa_trace_asked(uint64_t h) {
    return std::find(std::begin(kAaTraceAsked), std::end(kAaTraceAsked), h) != std::end(kAaTraceAsked);
}
// Saves the kept CS `h` once (under aaTraceLock).
void aa_trace_save(uint64_t h, const char* why) {
    const auto it = aaTraceBytes.find(h);
    if (!aaTraceSaved.insert(h).second) return;
    if (it == aaTraceBytes.end()) {
        logf(
            "d3d12 multiview: focus aa: trace shader: cs %016llx (%s) not saved: its bytes weren't kept (made before "
            "the key was read, or past %zu MB of compute shaders)",
            static_cast<unsigned long long>(h), why, kAaTraceMostBytes >> 20);
        return;
    }
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"mv12-aa-trace";
    std::filesystem::create_directories(dir, ec);
    char name[40];
    std::snprintf(name, sizeof(name), "cs_%016llx.dxil", static_cast<unsigned long long>(h));
    std::ofstream(dir / name, std::ios::binary)
        .write(it->second.data(), static_cast<std::streamsize>(it->second.size()));
    logf("d3d12 multiview: focus aa: trace shader: cs %016llx (%s) %zu B saved to logs\\mv12-aa-trace\\%s",
         static_cast<unsigned long long>(h), why, it->second.size(), name);
}
// A compute pipeline made with the key on: its CS kept (one of the asked ones saved at once).
void aa_trace_keep(const D3D12_SHADER_BYTECODE& cs) {
    if (!cs.pShaderBytecode || cs.BytecodeLength < 32 || cs.BytecodeLength > (16u << 20)) return;
    uint64_t h = 14695981039346656037ull;  // (the hash the logs name a compute pipeline by: vsHashes)
    const auto* p = static_cast<const uint8_t*>(cs.pShaderBytecode);
    for (size_t i = 0; i < cs.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
    const bool asked = aa_trace_asked(h);
    std::lock_guard<std::mutex> lock(aaTraceLock);
    if (aaTraceBytes.count(h) || (!asked && aaTraceKeptBytes + cs.BytecodeLength > kAaTraceMostBytes)) return;
    aaTraceBytes.emplace(h, std::string(reinterpret_cast<const char*>(p), cs.BytecodeLength));
    aaTraceKeptBytes += cs.BytecodeLength;
    if (asked) aa_trace_save(h, "one of the seven asked for, at its creation");
}
// After a compute dispatch with the key on: a pass the trace named, or one of the asked shaders, said once (its shader
// saved, its root arguments, its root CBVs' rows 0-3 copied).
void aa_trace_dispatch(List* l, ListState& s) {
    if (!s.gamePso) return;
    const uint64_t h = cs_hash(s.gamePso);
    const bool asked = aa_trace_asked(h);
    {
        std::lock_guard<std::mutex> lock(aaTraceLock);
        if ((!asked && !aaTraceNamed.count(s.gamePso)) || !aaTraceDone.insert(s.gamePso).second) return;
        aa_trace_save(h, asked ? "one of the seven asked for, at its dispatch" : "a pass the trace named");
    }
    std::string args;
    char t[160];
    D3D12_GPU_VIRTUAL_ADDRESS cbv[2] = {};
    uint32_t cbvAt[2] = {}, cbvN = 0;
    for (uint32_t i = 0; i < 64; ++i) {
        const uint8_t k = s.computeKind[i];
        if (k == 1 && s.computeTables[i]) {
            std::snprintf(t, sizeof(t), " [p%u table 0x%llx]", i, static_cast<unsigned long long>(s.computeTables[i]));
            args += t;
        } else if (k == 2 && s.consts && s.constSet[i]) {
            std::snprintf(t, sizeof(t), " [p%u constants:", i);
            args += t;
            for (uint32_t j = 0; j < 64; ++j)
                if (s.constSet[i] >> j & 1) {
                    const uint32_t v = s.consts[i * 64 + j];
                    float f;
                    std::memcpy(&f, &v, 4);
                    std::snprintf(t, sizeof(t), " %u=0x%x(%g)", j, v, f);
                    args += t;
                }
            args += "]";
        } else if (k >= 3 && k <= 5) {
            std::snprintf(t, sizeof(t), " [p%u %s 0x%llx]", i,
                          k == 3   ? "CBV"
                          : k == 4 ? "SRV"
                                   : "UAV",
                          static_cast<unsigned long long>(s.computeVa[i]));
            args += t;
            if (k == 3 && s.computeVa[i] && cbvN < 2) cbv[cbvN] = s.computeVa[i], cbvAt[cbvN++] = i;
        }
    }
    logf("d3d12 multiview: focus aa: trace args: cs %016llx (pipeline %p) root arguments at its dispatch #%u:%s",
         static_cast<unsigned long long>(h), static_cast<void*>(s.gamePso), s.dispatchN,
         args.empty() ? " none followed" : args.c_str());
    const D3D12_COMMAND_LIST_TYPE type = l->GetType();
    const int capAt = type == D3D12_COMMAND_LIST_TYPE_DIRECT ? 0 : type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 1 : -1;
    if (capAt < 0 || s.renderPass) return;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    for (uint32_t c = 0; c < cbvN; ++c) {  // (named kMaskLag frames later: ao_frame)
        AoCopy k;
        k.va = cbv[c];
        k.frame = f;
        k.pso = s.gamePso;
        k.hash = h;
        k.dispatch = s.dispatchN;
        k.trace = true;
        k.param = cbvAt[c];
        for (uint32_t j = 0; j < 16; ++j) k.code[k.n++] = j;
        k.rows = 4;
        if (s.grp.draws) group_flush(l, s, kGrpOurs);
        ao_record(l, s, capAt, k, f);
    }
}
void ao_fold(AoCount& e) {
    if (!e.cur) return;
    e.least = e.framesSeen ? std::min(e.least, e.cur) : e.cur;
    e.most = std::max(e.most, e.cur);
    ++e.framesSeen;
    e.cur = 0;
}

// At the end of each game dispatch (focus screen masks on): a producer's, or one of the kAoFollow after it, named.
void ao_dispatch(List* l, ListState& s, UINT x, UINT y, UINT z) {
    ++s.dispatchN;
    if (!aoPipesN.load(std::memory_order_relaxed)) return;
    const std::shared_ptr<const AoPipe> pipe = ao_pipe(s.gamePso);
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    char head[400];
    if (pipe) {
        const uint64_t sig = ao_binds(s, pipe.get(), false).uavSig;
        const char* why = nullptr;
        uint32_t nth = 0;
        {
            std::lock_guard<std::mutex> lock(aoLock);
            AoCount* e = nullptr;
            for (AoCount& c : aoCounts)
                if (c.pso == s.gamePso) e = &c;
            if (!e && aoCounts.size() < kAoCounts) {
                aoCounts.push_back({});
                e = &aoCounts.back();
                e->pso = s.gamePso;
                e->hash = pipe->hash;
            }
            if (e) {
                if (e->frame != now) {
                    ao_fold(*e);
                    e->frame = now;
                }
                ++e->cur;
                if (e->logFrame != now && e->framesLogged < kAoFrames) {
                    e->logFrame = now;
                    ++e->framesLogged;
                }
                const bool fresh = e->uavs.first(sig);
                if (e->logFrame == now) {
                    why = "one of its first frames";
                    nth = e->framesLogged;
                } else if (fresh) {
                    why = "its UAVs changed";
                }
            }
        }
        s.aoFollow = why ? kAoFollow : 0;
        s.aoAfter = s.gamePso;
        if (!why || !say(kSayAoDispatch, 480)) return;
        const char* copied = ao_copy(l, s, *pipe);
        const uint32_t* n = pipe->threads;
        const std::string nthText = nth ? " " + std::to_string(nth) + " of " + std::to_string(kAoFrames) : "",
                          copyText = copied ? std::string("; cb values not copied: ") + copied : "; cb values copied";
        std::snprintf(
            head, sizeof(head),
            "d3d12 multiview: screen masks: ao dispatch: producer pipeline %p (cs %016llx, %ux%ux%u threads), "
            "groups %ux%ux%u (%llux%llu threads), dispatch #%u of a %s list %p, frame %llu (%s%s%s): ",
            static_cast<const void*>(s.gamePso), static_cast<unsigned long long>(pipe->hash), n[0], n[1], n[2], x, y, z,
            static_cast<unsigned long long>(x) * n[0], static_cast<unsigned long long>(y) * n[1], s.dispatchN,
            list_type_name(l->GetType()), static_cast<void*>(l), static_cast<unsigned long long>(now), why,
            nthText.c_str(), copyText.c_str());
        ao_log(head + ao_binds(s, pipe.get(), true).text);
        return;
    }
    if (!s.aoFollow) return;
    const uint32_t k = kAoFollow - --s.aoFollow;
    if (!say(kSayAoDispatch, 480)) return;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(s.gamePso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    uint32_t n[3] = {};
    threads_of(s.gamePso, n);
    std::snprintf(head, sizeof(head),
                  "d3d12 multiview: screen masks: ao dispatch: %u after producer %p: pipeline %p (cs %016llx, %ux%ux%u "
                  "threads), groups %ux%ux%u (%llux%llu threads), dispatch #%u of a %s list %p, frame %llu: ",
                  k, s.aoAfter, static_cast<void*>(s.gamePso), static_cast<unsigned long long>(h.first), n[0], n[1],
                  n[2], x, y, z, static_cast<unsigned long long>(x) * n[0], static_cast<unsigned long long>(y) * n[1],
                  s.dispatchN, list_type_name(l->GetType()), static_cast<void*>(l),
                  static_cast<unsigned long long>(now));
    ao_log(head + ao_binds(s, nullptr, true).text);
}

// Each frame (masks_frame): the copies back, named; each second, the producers' dispatches per frame when they change.
void ao_frame() {
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    struct Done {
        AoCopy copy;
        uint32_t v[kAoCodes];
    };
    std::vector<Done> done;
    {
        std::lock_guard<std::mutex> lock(aoCapLock);
        for (AoCap& cap : aoCaps)
            for (uint32_t i = 0; i < kAoCopySlots && cap.mapped; ++i) {
                AoCopy& c = cap.copies[i];
                if (!c.frame || c.frame + kMaskLag > now) continue;
                const uint8_t* p = cap.mapped + uint64_t(i) * kAoCopyBytes;
                uint32_t stamp[3];
                std::memcpy(stamp, p + kAoStampAt, sizeof(stamp));
                if ((uint64_t(stamp[1]) << 32 | stamp[0]) != c.frame || stamp[2] != 0x4f415153u) {
                    if (c.frame + kAoCopySlots <= now) c = AoCopy{};  // (never written: given up)
                    continue;
                }
                done.push_back({c, {}});
                std::memcpy(done.back().v, p, sizeof(done.back().v));
                c = AoCopy{};
            }
    }
    for (const Done& d : done) {
        if (!d.copy.trace && !say(kSayAoValues, 160)) continue;  // (the trace's: once per pass already)
        const AoCopy& c = d.copy;
        char t[512];
        if (c.trace)
            std::snprintf(t, sizeof(t),
                          "d3d12 multiview: focus aa: trace cb values: pipeline %p (cs %016llx) dispatch #%u, frame "
                          "%llu, root CBV param %u va 0x%llx, rows 0-3:",
                          c.pso, static_cast<unsigned long long>(c.hash), c.dispatch,
                          static_cast<unsigned long long>(c.frame), c.param, static_cast<unsigned long long>(c.va));
        else
            std::snprintf(t, sizeof(t),
                          "d3d12 multiview: screen masks: ao cb values: pipeline %p (cs %016llx) dispatch #%u, frame "
                          "%llu, cb space%u b%u va 0x%llx:",
                          c.pso, static_cast<unsigned long long>(c.hash), c.dispatch,
                          static_cast<unsigned long long>(c.frame), c.cbSpace, c.cbReg,
                          static_cast<unsigned long long>(c.va));
        std::string line = t;
        for (uint32_t r = 0; r < c.rows; ++r) {
            const uint32_t* v = d.v + r * 4;
            float f[4];
            std::memcpy(f, v, sizeof(f));
            std::snprintf(t, sizeof(t), "%s r%u = (%g, %g, %g, %g | 0x%x, 0x%x, 0x%x, 0x%x)", r ? "," : "",
                          c.code[r * 4] / 4, f[0], f[1], f[2], f[3], v[0], v[1], v[2], v[3]);
            line += t;
        }
        for (uint32_t i = 0; i < c.indexN; ++i) {
            const AoCopy::Index& x = c.index[i];
            const uint32_t value = d.v[x.at];
            ViewRec rec{};
            const bool named = x.heap && x.base + uint64_t{value} < x.heap->count &&
                               rec_of(x.heap->ids[x.base + value].load(std::memory_order_relaxed), rec);
            std::snprintf(t, sizeof(t), "; bindless t%u space%u sampled at the thread's UV, its index r%d.%s = %u -> ",
                          x.reg, x.space, x.row, mask_comp(x.comp), value);
            line += t;
            if (!x.heap) {
                line += "its range isn't in a table we follow";
            } else {
                std::snprintf(t, sizeof(t), "heap index %llu: ", static_cast<unsigned long long>(x.base) + value);
                line += t;
                line += named ? ao_texture_text(rec) : std::string("no view recorded there");
            }
        }
        ao_log(line);
    }
    static ULONGLONG lastTick = 0;
    static std::string lastKey;
    const ULONGLONG tick = GetTickCount64();
    if (tick - lastTick < 1000) return;
    lastTick = tick;
    std::string text, key;
    {
        std::lock_guard<std::mutex> lock(aoLock);
        for (AoCount& e : aoCounts) {
            if (e.frame + 1 < now) ao_fold(e);  // (its last frame done)
            if (!e.framesSeen) continue;
            char t[200];
            std::snprintf(t, sizeof(t), "%scs %016llx (pipeline %p): %u to %u a frame", key.empty() ? "" : "; ",
                          static_cast<unsigned long long>(e.hash), e.pso, e.least, e.most);
            key += t;
            text += t;
            std::snprintf(t, sizeof(t), " (%u frames)", e.framesSeen);
            text += t;
            e.least = e.most = e.framesSeen = 0;
        }
    }
    if (key == lastKey) return;  // (only when they change)
    lastKey = key;
    if (!say(kSayAoPerFrame, 64)) return;
    ao_log("d3d12 multiview: screen masks: ao dispatches per frame: " +
           (key.empty() ? std::string("none in the last second") : text) +
           " (2 a frame: one per eye; 1: one over both eyes)");
}

// Our table of frame slot `slot` in the heap the list has set, bound at our parameter: 2 bound (the twin reads masks),
// 1 a stand-in bound (a heap without our table: the caller makes its focus views read the eye masks), 0 none.
// (focus groups: `recordTable` takes the table for a recorded draw, nothing bound in the list)
int mask_bind(List* l, ListState& s, const MaskInfo& m, uint32_t slot, UINT64* recordTable) {
    if (m.reads.empty() || s.maskIndex == UINT32_MAX) return 0;
    if (shadowDumpOn.load(std::memory_order_relaxed)) shadow_dump_draw(s.gamePso);
    mask_capture(l, s, m);
    if (!s.maskHeapGpu) {  // (once per heaps set: the visible heap we follow, its table)
        std::shared_ptr<HeapRec> heap;
        AcquireSRWLockShared(&descRecordLock);
        for (const auto& h : recHeaps)
            for (UINT i = 0; i < s.heapN; ++i)
                if (h->visible && h->heap == s.heaps[i]) heap = h;
        ReleaseSRWLockShared(&descRecordLock);
        if (heap) {
            if (heap->maskAt == UINT32_MAX && say(kSayMaskTable, 12))
                logf(
                    "d3d12 multiview: screen masks: heap %p has no table of ours (no tail, or one too small): its "
                    "draws' focus views read the eye masks",
                    static_cast<void*>(heap->heap));
            s.maskHeapGpu = heap->gpu;
            s.maskHeapAt = heap->maskAt;
            s.maskHeapStep = heap->step;
        } else {  // (a heap we don't follow: a stand-in at its start, never read with no slot resolved)
            for (UINT i = 0; i < s.heapN && !s.maskHeapGpu; ++i) {
                if (!s.heaps[i]) continue;
                const D3D12_DESCRIPTOR_HEAP_DESC d = s.heaps[i]->GetDesc();
                if (d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                    (d.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && d.NumDescriptors >= dxil::kMaskSlots)
                    s.maskHeapGpu = s.heaps[i]->GetGPUDescriptorHandleForHeapStart().ptr;
            }
            if (say(kSayMaskTable, 12))
                log_line(
                    "d3d12 multiview: screen masks: a draw with a heap we don't follow set: its focus views read the "
                    "eye masks (a stand-in table bound)");
            if (!s.maskHeapGpu) return s.maskOff = kMaskOffNoHeap, 0;
            s.maskHeapAt = UINT32_MAX;
            s.maskHeapStep = 0;
        }
    }
    const bool ours = s.maskHeapAt != UINT32_MAX;
    const UINT64 gpu =
        s.maskHeapGpu + (ours ? UINT64{s.maskHeapAt} + UINT64{slot} * dxil::kMaskSlots : 0) * s.maskHeapStep;
    if (recordTable) {
        *recordTable = gpu;
    } else if (s.maskTable != gpu) {
        gfxTableOriginal(l, s.maskIndex, {gpu});
        s.maskTable = gpu;
    }
    // (a producer redraw refused this frame: its slice 1 stale, no slot resolved for the draws recorded after it)
    // (... or the GPU profile's P6: the masks off for its span, the eye masks read)
    const bool suspended = maskSuspend.load(std::memory_order_relaxed) == frames.load(std::memory_order_relaxed) + 1 ||
                           prof::phase_no_masks(s.profPhase);
    // (a heap other than the one the values were looked up in: its descriptors may name other textures)
    const UINT64 heapNow = maskHeapGpuNow.load(std::memory_order_relaxed);
    const bool sameHeap = heapNow == s.maskHeapGpu;
    s.maskOff = !ours ? kMaskOffNoTable : suspended ? kMaskOffSuspended : !heapNow ? kMaskOffNoSlot : kMaskOffOtherHeap;
    return ours && !suspended && sameHeap ? 2 : 1;
}

// post_after: a full-screen draw over one eye whose per-eye twin is a mask producer goes to stage 2 (the post chain
// off keeps it single). Its per-eye twin is queued at first sight: from its next frames on it is known.
// The shaders (vs, ps hashes) of every pipeline once diverted as a mask producer: a later pipeline of the same shaders
// (the game's made again) that isn't diverted says why once per pipeline and reason.
SRWLOCK producerShadersLock = SRWLOCK_INIT;
void mask_producer_missed(const ListState& s, const char* why, const Geometry& g) {
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(s.gamePso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    AcquireSRWLockShared(&producerShadersLock);
    const bool known = producerShaders.count(h) != 0;
    ReleaseSRWLockShared(&producerShadersLock);
    if (!known) return;
    static std::mutex saidLock;
    static SeenOnce<uint64_t, 64> missedSaid;
    {
        std::lock_guard<std::mutex> lock(saidLock);
        if (!missedSaid.first(reinterpret_cast<uint64_t>(s.gamePso) * 31 + reinterpret_cast<uintptr_t>(why))) return;
    }
    logf(
        "d3d12 multiview: screen masks: pipeline %p (vs %016llx ps %016llx), a mask producer's shaders, not drawn by "
        "its per-eye twin: %s (viewports %u, the first %.0f,%.0f %.0fx%.0f; eye %ux%u)",
        static_cast<void*>(s.gamePso), static_cast<unsigned long long>(h.first),
        static_cast<unsigned long long>(h.second), why, s.vpN, s.vpN ? s.vps[0].TopLeftX : 0.0f,
        s.vpN ? s.vps[0].TopLeftY : 0.0f, s.vpN ? s.vps[0].Width : 0.0f, s.vpN ? s.vps[0].Height : 0.0f, g.eyeW,
        g.eyeH);
}
bool mask_producer_divert(ListState& s) {
    if (!opts.screenMasks || !(opts.stages & kStagePerEye) || !s.gamePso) return false;
    Geometry g;
    int eye = 0;
    const bool known = geometry_now(g);
    if (s.vpN != 1) return mask_producer_missed(s, "not one viewport", g), false;
    if (!known || !eye_of_viewport(g, s.vps[0], eye))
        return mask_producer_missed(s, "its viewport isn't one eye of the atlas", g), false;
    ID3D12PipelineState* twin = nullptr;
    bool refused = false;
    int uav = -1;
    const int state = per_eye_twin(s.gamePso, twin, refused, uav);
    if (state != 2)
        return mask_producer_missed(s,
                                    state == 0 ? "no per-eye record (the pipeline wasn't kept at its creation)"
                                    : refused  ? "its per-eye twin refused"
                                               : "its per-eye twin not ready yet",
                                    g),
               false;
    const std::shared_ptr<const MaskInfo> m = per_eye_masks(s.gamePso);
    if (!m || !m->producer) return mask_producer_missed(s, "its per-eye twin isn't a mask producer", g), false;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(s.gamePso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    AcquireSRWLockShared(&producerShadersLock);
    const bool listed = producerShaders.count(h) != 0;
    ReleaseSRWLockShared(&producerShadersLock);
    if (!listed) {
        AcquireSRWLockExclusive(&producerShadersLock);
        producerShaders.insert(h);
        ReleaseSRWLockExclusive(&producerShadersLock);
    }
    return true;
}

// ---- a mask producer's depth under MSAA: its slice 1 filled from the multisampled depth's (producer_room_read) ----
//
// Under MSAA the game makes the single-sample depth a deferred shadow producer reads with a compute pass from the
// multisampled depth, kept single with the chain off: its slice 1 holds no focus depth, and the producer's focus draw
// found no geometry there (the focus views fully lit, the luma check then holding them). Before that draw, our depth
// copy (sample 0 of the multisampled depth's slice 1, msaa_setup's) writes our texture, copied into the room's slice 1
// mip 0 over both focus views. Exact states only: each subresource's state from this list's barriers, or exactly
// carried from the list that closed last; any other refuses the producer (its readers read the eye masks).
std::atomic<uint64_t> maskDepthFills{0}, maskDepthRefused{0};
std::atomic<bool> maskDepthFillOn{true};  // (the tests' control: off reads the stale slice 1 as before)
// [experiment] ace_msaa_depth_fill_own_list (live, 0 by default): the fill made in the list that writes the depth room
// from the multisampled depth, right after that dispatch, where both slice-1 states are exact in that list (at the
// producer's draw they are carried from another list, often not exactly: start 13 refused 100-140 a second). The
// producer then reads slice 1 as filled when its writer filled it this frame or just before (mvl_filled_by_writer).
// (recon: framegen/ace-msaa-vectors)
std::atomic<bool> depthFillOwnList{false};
std::atomic<ID3D12Resource*> ownListRoom{nullptr};
std::atomic<uint64_t> ownListFrame{0}, ownListFills{0}, ownListRefused{0};
// `inWriter`: the room's slice 1 may be in the UAV state its writer left it in (our copy waits for that write).
bool mask_depth_fill(List* l, ListState& s, ID3D12Resource* r, const Room& info, ID3D12Resource* msDepth,
                     const Room& dr, const std::shared_ptr<HeapRec>& heap, const char*& why, bool inWriter = false) {
    Geometry g;
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return why = "its list isn't a direct one", false;
    if (!slice1_kept(s)) return why = "the GPU profile's P2 or the ghost bisect's slice-1 phase", false;
    // (with multisampled focus textures in use the fill isn't made for them yet: the eye's masks; recon: ace/multiview-msaa)
    if (s.comp)
        return comp_skip(kCompSkipMaskMsaa),
               why = "focus textures in use (the MSAA depth fill isn't made for them yet)", false;
    // (no barrier, dispatch or copy of ours inside a render pass; nor on a texture the draw has bound as a target)
    if (s.renderPass) return why = "inside a render pass", false;
    // (after its writer's dispatch a target still bound from the pass before is unused, no longer in its write state)
    if (!inWriter && (s.dsRoomResource == msDepth || s.dsRoomResource == r))
        return why = "the multisampled depth or the room bound as the draw's depth target", false;
    for (uint32_t i = 0; !inWriter && i < s.targetRoomsN; ++i)
        if (s.targetRooms[i] == r || s.targetRooms[i] == msDepth)
            return why = "the room bound as one of the draw's render targets", false;
    if (!geometry_now(g) || !g.focusW || !g.focusH) return why = "no focus geometry yet", false;
    if (!heap || !heap->tail) return why = "its table's heap has no tail of ours", false;
    if (!msaa_setup()) return why = "our depth copy's pipeline isn't there", false;
    {  // (the multisampled depth's own slice 1 must hold this frame's focus depth)
        SliceWrites w;
        AcquireSRWLockShared(&freshLock);
        if (const auto it = freshness.find(msDepth); it != freshness.end()) w = it->second;
        ReleaseSRWLockShared(&freshLock);
        if (mvl_stale_refuses(slice1_stale(w), inWriter))
            return why = "the multisampled depth's own slice 1 is stale", false;
    }
    const D3D12_RESOURCE_DESC rd = real_desc(r);
    const UINT w = std::min<UINT>(2 * g.focusW, static_cast<UINT>(rd.Width)), h = std::min<UINT>(g.focusH, rd.Height);
    const FocusStore msStore = focus_store(msDepth, dr), toStore = focus_store(r, info);
    const UINT msSub = msStore.sub(0), toSub = toStore.sub(0);
    // Each subresource's state, exact (this list's barriers, or carried exactly from the list that closed last).
    const auto exact = [&](ID3D12Resource* res, UINT sub, D3D12_RESOURCE_STATES& st) -> const char* {
        if (state_in_flight(s, res, sub)) return "a split barrier on it begun and not ended in this list";
        if (state_in_list(s, res, sub, st)) return nullptr;
        const char* carried = nullptr;
        if (!closed_state_exact(res, sub, l, st, carried)) return "its state isn't known in this list";
        return carried ? "its state isn't exactly carried into this list" : nullptr;
    };
    D3D12_RESOURCE_STATES msSt{}, toSt{};
    if (const char* e = exact(msStore.resource, msSub, msSt)) return why = e, false;
    if (const char* e = exact(toStore.resource, toSub, toSt)) return why = e, false;
    if (!(msSt & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) && !msaa_read_state(msSt))
        return why = "the multisampled depth's slice 1 is in a write state", false;
    static_assert(kMvlStateUav == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                  kMvlStateCopyDest == D3D12_RESOURCE_STATE_COPY_DEST &&
                  kMvlStateGenericRead == D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!mvl_room_takes_fill(static_cast<uint32_t>(toSt), inWriter))
        return why = "the room's slice 1 is in a write state", false;
    ComPtr<ID3D12Resource> ours;
    {
        std::lock_guard<std::mutex> lock(maskMs.lock);
        if (!maskMs.tex || maskMs.w != w || maskMs.h != h) {
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                        0,
                                        w,
                                        h,
                                        1,
                                        1,
                                        DXGI_FORMAT_R32_FLOAT,
                                        {1, 0},
                                        D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            const uint64_t bytes = alloc_bytes(device.Get(), d);
            if (!vram_room_for(device.Get(), bytes, kVramFinal))
                return why = "our depth texture left out (the memory guard)", false;
            ComPtr<ID3D12Resource> t;
            Own own;
            const HRESULT hr =
                device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr, IID_PPV_ARGS(&t));
            vram_alive(SUCCEEDED(hr) ? t.Get() : nullptr, kVramFinal, bytes);
            if (FAILED(hr)) return why = "our depth texture refused (CreateCommittedResource)", false;
            bury(std::move(maskMs.tex));  // (lists recorded before may still use it)
            maskMs.tex = t, maskMs.w = w, maskMs.h = h;
            logf("d3d12 multiview: screen masks: our depth texture for a producer under MSAA made (%ux%u, R32_FLOAT)",
                 w, h);
        }
        ours = maskMs.tex;
    }
    uint32_t at = 0;
    if (!ring_take(s, heap, 2, at)) return why = "our heap tail is full (slots in flight)", false;
    const auto cpu = [&](uint32_t k) { return heap->cpu + static_cast<SIZE_T>(heap->count + at + k) * heap->step; };
    const UINT64 gpu = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
    const D3D12_SHADER_RESOURCE_VIEW_DESC dv = focus_ms_srv(msStore.layout, DXGI_FORMAT_R32_FLOAT);
    D3D12_UNORDERED_ACCESS_VIEW_DESC du{};
    du.Format = DXGI_FORMAT_R32_FLOAT;
    du.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    if (!safe_srv(kSiteRemake, msStore.resource, &dv) || !safe_uav(kSiteRemake, ours.Get(), &du))
        return why = "safe validation refused our depth copy's views", false;
    D3D12_TEXTURE_COPY_LOCATION dst{toStore.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.SubresourceIndex = toSub;
    const D3D12_BOX box{0, 0, 0, w, h, 1};
    if (!safe_copy(kSiteSliceFill, dst, 0, 0, 0, src, &box)) return why = "safe validation refused our copy", false;
    D3D12_RESOURCE_BARRIER to[2] = {}, mid[2] = {}, back[3] = {};
    UINT nTo = 0, nBack = 0;
    to[nTo++].Transition = {ours.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    if (!(msSt & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) {
        to[nTo++].Transition = {msStore.resource, msSub, msSt, msSt | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        back[nBack++].Transition = {msStore.resource, msSub, msSt | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                    msSt};
    }
    UINT nMid = 0;
    mid[nMid++].Transition = {ours.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    if (toSt != D3D12_RESOURCE_STATE_COPY_DEST) {
        mid[nMid++].Transition = {toStore.resource, toSub, toSt, D3D12_RESOURCE_STATE_COPY_DEST};
        back[nBack++].Transition = {toStore.resource, toSub, D3D12_RESOURCE_STATE_COPY_DEST, toSt};
    }
    back[nBack++].Transition = {ours.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, kSceneRest};
    if (!safe_barriers(kSiteSliceFill, to, nTo) || !safe_barriers(kSiteSliceFill, mid, nMid) ||
        !safe_barriers(kSiteSliceFill, back, nBack))
        return why = "safe validation refused a barrier", false;
    uint32_t k[kMsaaConsts] = {};
    const float k2[4] = {static_cast<float>(g.focusW), static_cast<float>(g.focusH), g.eyeW * 0.5f, 0};
    std::memcpy(&k[8], k2, sizeof(k2));
    {
        Own own;
        srvOriginal(device.Get(), msStore.resource, &dv, {cpu(0)});
        uavOriginal(device.Get(), ours.Get(), nullptr, &du, {cpu(1)});
        barrierOriginal(l, nTo, to);
        psoOriginal(l, msaaF.depthCopy.Get());
        computeRootSigOriginal(l, msaaF.root.Get());
        computeConstsOriginal(l, 1, kMsaaConsts, k, 0);
        computeTableOriginal(l, 3, {gpu});
        dispatchOriginal(l, (w + 7) / 8, (h + 7) / 8, 1);
        barrierOriginal(l, nMid, mid);
        copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
        barrierOriginal(l, nBack, back);
        restore_compute(l, s);  // (the game's pipeline and compute bindings back; the producer's twin is bound next)
    }
    maskDepthFills.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void depth_fill_own_list(List* l, ListState& s) {
    if (!depthFillOwnList.load(std::memory_order_relaxed) || ownCalls || !opts.screenMasks || !is_active()) return;
    ID3D12Resource* msDepth = msaaDepthRoom.load(std::memory_order_relaxed);
    Room dr{}, info{};
    if (!msDepth || !room_of(msDepth, &dr) || dr.samples < 2) return;
    bool readsDepth = false;
    for (uint32_t i = 0; i < s.liveReadN; ++i) readsDepth |= s.liveRead[i] == msDepth;
    ID3D12Resource* room = nullptr;  // (the one-sample R32F depth room with mips it wrote: ACE's depth for its passes)
    for (uint32_t i = 0; i < s.liveWroteN && !room; ++i) {
        ID3D12Resource* w = static_cast<ID3D12Resource*>(const_cast<void*>(s.liveWrote[i]));
        if (w && room_of(w, &info) &&
            mvl_depth_writer(readsDepth, info.samples, info.mips,
                             info.format == DXGI_FORMAT_R32_FLOAT || info.format == DXGI_FORMAT_R32_TYPELESS))
            room = w;
    }
    if (!room) return;
    std::shared_ptr<HeapRec> heap;  // (a table heap of this list's with a tail of ours for the fill's two views)
    for (int i = 0; i < 64 && !heap; ++i) {
        UINT base = 0;
        if (!s.computeTables[i]) continue;
        const std::shared_ptr<HeapRec> h = heap_at_gpu(s.computeTables[i], base);
        if (h && h->tail) heap = h;
    }
    const char* why = nullptr;
    if (!heap) why = "no table heap of this list has a tail of ours";
    const bool ok = heap && mask_depth_fill(l, s, room, info, msDepth, dr, heap, why, true);
    if (ok) {
        ownListRoom.store(room, std::memory_order_relaxed);
        ownListFrame.store(frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
        ownListFills.fetch_add(1, std::memory_order_relaxed);
    } else {
        ownListRefused.fetch_add(1, std::memory_order_relaxed);
    }
    static std::mutex saidLock;
    static SeenOnce<uint64_t, 32> fillSaid;
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(saidLock);
        first = fillSaid.first(reinterpret_cast<uint64_t>(s.gamePso) * 31 + reinterpret_cast<uintptr_t>(ok ? "" : why));
    }
    if (first)
        logf(
            "d3d12 multiview: screen masks: MSAA depth fill in its writer's list (ace_msaa_depth_fill_own_list=1): "
            "pipeline %p wrote room %p from the multisampled depth %p -> %s%s (fills %llu, refused %llu so far)",
            static_cast<void*>(s.gamePso), static_cast<void*>(room), static_cast<void*>(msDepth),
            ok ? "filled (slice 1 mip 0, sample 0)" : "NOT filled: ", ok ? "" : why,
            static_cast<unsigned long long>(ownListFills.load()),
            static_cast<unsigned long long>(ownListRefused.load()));
}

// Each room read of a producer about to draw its focus view (producer_room_read): read as before, its slice 1 filled
// first, or the producer refused. One line per pipeline, room and verdict.
bool mask_producer_room(List* l, ListState& s, ID3D12Resource* r, uint32_t binding,
                        const std::shared_ptr<HeapRec>& heap, const char*& why) {
    Room info{}, dr{};
    if (!room_of(r, &info)) return true;
    ID3D12Resource* msDepth = msaaDepthRoom.load(std::memory_order_relaxed);
    const bool depthKnown = msDepth && msDepth != r && room_of(msDepth, &dr);
    uint32_t passesUp = 0;
    if (depthKnown && dr.samples > 1) {
        std::vector<const void*> path;
        AcquireSRWLockShared(&graphLock);
        const void* up = graph.ancestor(r, [&](const void* x) { return x == msDepth; }, &path, 16);
        ReleaseSRWLockShared(&graphLock);
        passesUp = up ? static_cast<uint32_t>(path.size() - 1) : 0;
    }
    const D3D12_RESOURCE_DESC a = real_desc(r), b = depthKnown ? real_desc(msDepth) : D3D12_RESOURCE_DESC{};
    const char* verdict = nullptr;
    ProducerRead read = producer_room_read(
        info.samples, info.format, depthKnown ? dr.samples : 0, depthKnown ? dr.format : DXGI_FORMAT_UNKNOWN,
        a.Width == b.Width && a.Height == b.Height, passesUp, opts.postChain, verdict);
    if (read == ProducerRead::kFillFromMsDepth && !maskDepthFillOn.load(std::memory_order_relaxed))
        read = ProducerRead::kSlice1, verdict = "the fill off (the tests' control): its stale slice 1 read";
    const char* fillWhy = nullptr;
    // (filled in its writer's list: read as it is now; ace_msaa_depth_fill_own_list)
    const bool byWriter =
        read == ProducerRead::kFillFromMsDepth &&
        mvl_filled_by_writer(depthFillOwnList.load(std::memory_order_relaxed), r,
                             ownListRoom.load(std::memory_order_relaxed), ownListFrame.load(std::memory_order_relaxed),
                             frames.load(std::memory_order_relaxed));
    const bool filled = read == ProducerRead::kFillFromMsDepth &&
                        (byWriter || mask_depth_fill(l, s, r, info, msDepth, dr, heap, fillWhy));
    if (read == ProducerRead::kRefuse || (read == ProducerRead::kFillFromMsDepth && !filled))
        maskDepthRefused.fetch_add(1, std::memory_order_relaxed);
    if (read == ProducerRead::kRefuse || (read == ProducerRead::kFillFromMsDepth && !filled))
        msaa_trace_fill(l, s, r, msDepth, fillWhy ? fillWhy : verdict);  // (ace_multiview_msaa_trace=1 only)
    if (mvl_on() && (read == ProducerRead::kRefuse || (read == ProducerRead::kFillFromMsDepth && !filled)))
        mvl_fill_refused(l, s, r, depthKnown ? msDepth : nullptr, fillWhy ? fillWhy : verdict);  // (counted, named)
    {
        static std::mutex saidLock;
        static SeenOnce<uint64_t, 64> depthSaid;
        const uint64_t key =
            (reinterpret_cast<uint64_t>(s.gamePso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(r)) * 31 +
            (filled                          ? 1
             : read == ProducerRead::kSlice1 ? 2
                                             : 3);
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(saidLock);
            first = depthSaid.first(key);
        }
        if (first && say(kSayMaskDepthFill, 32))
            logf(
                "d3d12 multiview: screen masks: pipeline %p, a mask producer's read of room %p (%llux%u fmt %d, %u "
                "sample(s), %u mips) at t%u space%u: %s%s%s (the multisampled depth %p, %u sample(s), %u pass(es) up)",
                static_cast<void*>(s.gamePso), static_cast<void*>(r), static_cast<unsigned long long>(a.Width),
                a.Height, static_cast<int>(info.format), info.samples, static_cast<unsigned>(info.mips),
                binding & 0xffff, binding >> 16, verdict,
                read == ProducerRead::kFillFromMsDepth
                    ? (filled ? " -> filled (sample 0, our compute)" : " -> NOT filled, the producer refused: ")
                : read == ProducerRead::kRefuse ? " -> the producer refused"
                                                : "",
                read == ProducerRead::kFillFromMsDepth && !filled && fillWhy ? fillWhy : "",
                static_cast<void*>(depthKnown ? msDepth : nullptr), depthKnown ? dr.samples : 0u, passesUp);
    }
    if (read == ProducerRead::kRefuse)
        return why =
                   "a mask producer reading a depth made from the multisampled depth "
                   "whose slice 1 we can't fill: eye only",
               false;
    if (read == ProducerRead::kFillFromMsDepth && !filled)
        return why =
                   "a mask producer reading a depth made from the multisampled depth, its slice 1 not filled: eye "
                   "only",
               false;
    return true;
}

// The producer's tables remade in our heap tail with slice-1 views of its room reads (each one at a binding its twin
// maps; a room read anywhere else refuses it: it would read slice 1 at the eye's coordinate), set for its focus draw.
bool mask_producer_begin(List* l, ListState& s, const MaskInfo& m, MaskSwaps& sw, const char*& why) {
    const int64_t t0 = ticks();
    struct Done {
        int64_t t0;
        ~Done() { maskTicks.fetch_add(static_cast<uint64_t>(ticks() - t0)); }
    } done{t0};
    const std::shared_ptr<const RootShape> shape = s.gfxRoot ? shape_of(s.gfxRoot) : nullptr;
    if (!shape) return why = "a mask producer whose root signature wasn't seen made: eye only", false;
    if (s.targetRoomsN) shadow_dump_note(0, s.targetRooms[0]);  // ([experiment] ace_multiview_shadow_dump: its mask)
    std::vector<uint32_t> remade;  // the mapped bindings found as room reads in a table remade below
    for (UINT i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& ts = shape->params[i];
        // (a table with a bindless range is never remade: a mapped read in it stays at the eye's resolution, below)
        if (!ts.table || ts.sampler || ts.unbounded || !s.gfxTables[i] || !ts.count) continue;
        UINT base = 0;
        const std::shared_ptr<HeapRec> heap = heap_at_gpu(s.gfxTables[i], base);
        bool roomReads = false;
        for (uint32_t k = 0; k < ts.count; ++k) {
            if (!(ts.used >> k & 1)) continue;
            ViewRec rec;
            if (!heap || base + k >= heap->count || !rec_of(heap->ids[base + k].load(std::memory_order_relaxed), rec))
                return why = "a mask producer with a descriptor of its tables not recorded: eye only", false;
            if (rec.kind != 1 || !rec.resource || !room_of(rec.resource)) {
                if (shadowDumpOn.load(std::memory_order_relaxed) && rec.kind == 1 && rec.resource)
                    for (const TableShape::SrvRange& r : ts.srvRanges)  // (an eye-size read at the eye-atlas UV)
                        if (k >= r.offset && k - r.offset < r.count &&
                            std::find(m.mapped.begin(), m.mapped.end(), r.space << 16 | (r.base + k - r.offset)) !=
                                m.mapped.end())
                            shadow_dump_note(2, rec.resource);
                continue;
            }
            uint32_t binding = UINT32_MAX;
            for (const TableShape::SrvRange& r : ts.srvRanges)
                if (k >= r.offset && k - r.offset < r.count) binding = r.space << 16 | (r.base + k - r.offset);
            if (std::find(m.mapped.begin(), m.mapped.end(), binding) == m.mapped.end())
                return why =
                           "a mask producer reading a room texture at a coordinate other than the eye-atlas UV "
                           "(its slice 1 would be read at the eye's place): eye only",
                       false;
            // (under MSAA a depth made from the multisampled one: its slice 1 filled first, or the producer refused)
            shadow_dump_note(1, rec.resource);  // ([experiment] ace_multiview_shadow_dump: the depth it reads)
            if (!mask_producer_room(l, s, rec.resource, binding, heap, why)) return false;
            roomReads = true;
            remade.push_back(binding);
        }
        if (!roomReads) continue;
        uint32_t at = 0;
        if (sw.n == 8 || !heap->tail)
            return why = "a mask producer whose tables have no heap tail of ours: eye only", false;
        if (!ring_take(s, heap, ts.count, at)) return why = "our heap tail is full (slots in flight): eye only", false;
        Own own;
        for (uint32_t k = 0; k < ts.count; ++k) {
            if (!(ts.used >> k & 1)) continue;
            const uint32_t id = heap->ids[base + k].load(std::memory_order_relaxed);
            ViewRec rec;
            rec_of(id, rec);
            const char* slotWhy = nullptr;
            // (focus textures: a room read from its focus texture, in the list's set; all or nothing)
            if (s.comp && rec.kind == 1 && rec.resource && room_of(rec.resource)) {
                Companion* c = comp_of(s, rec.resource);
                D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                if (!c) {
                    comp_skip(kCompSkipNoTexture);
                    return why = "a mask producer reading a room without its focus texture: eye only", false;
                }
                if (!comp_srv(*c, rec, v) || !safe_srv(kSiteRemake, c->tex.Get(), &v))
                    return why = "a mask producer reading a focus texture we can't view: eye only", false;
                srvOriginal(device.Get(), c->tex.Get(), &v,
                            {heap->cpu + static_cast<SIZE_T>(heap->count + at + k) * heap->step});
                comp_need(l, s, *c, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                continue;
            }
            if (!remake_descriptor(rec, id, *heap, base + k,
                                   heap->cpu + static_cast<SIZE_T>(heap->count + at + k) * heap->step, nullptr, nullptr,
                                   slotWhy, nullptr, nullptr))
                return why = slotWhy, false;
        }
        sw.param[sw.n] = i;
        sw.gpu[sw.n++] = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
    }
    if (!sw.n) return why = "a mask producer that reads no room texture (nothing for slice 1): eye only", false;
    // A binding its twin maps that isn't a room read in a table remade here (a texture of the eye's size only, as ACE's
    // normals, or one in a table we can't remake) keeps its eye-atlas UV: read at the eye's resolution through its bit
    // in row 7.w; only the rooms (the depth) come from slice 1.
    for (size_t k = 0; k < m.mapped.size(); ++k) {
        const uint32_t b = m.mapped[k];
        if (std::find(remade.begin(), remade.end(), b) != remade.end()) continue;
        if (k >= kMaskUnmappedPlaces) {
            thread_local char text[200];
            std::snprintf(text, sizeof(text),
                          "a mask producer whose read at the eye-atlas UV of t%u space%u (its mapped binding %zu, past "
                          "the %u we can leave unmapped) isn't a room texture in a table we remake: eye only",
                          b & 0xffff, b >> 16, k + 1, kMaskUnmappedPlaces);
            return why = text, false;
        }
        sw.unmapped |= 1u << k;
        // (live eyes: the eye's texture holds the eyes packed in the region, read here at the launch layout's UV)
        if (LiveEyes le; live_list(s, le)) {
            static SeenOnce<uint64_t, 64> liveSaid;
            if (liveSaid.first(reinterpret_cast<uint64_t>(s.gamePso) * 1099511628211ull ^ b))
                logf(
                    "d3d12 multiview: live eyes: screen masks: pipeline %s, a mask producer: its focus twin reads t%u "
                    "space%u at the launch layout's eye-atlas UV while the eyes are drawn into the region (launch "
                    "%ux%u -> live %ux%u): if a pass cut to the region wrote that texture, its focus views read "
                    "another place of it than at the launch size",
                    pipeline_text(s.gamePso).c_str(), b & 0xffff, b >> 16, le.launchW, le.launchH, le.w, le.h);
        }
        static SeenOnce<uint64_t, 64> unmappedSaid;
        if (unmappedSaid.first(reinterpret_cast<uint64_t>(s.gamePso) * 1099511628211ull ^ b) &&
            say(kSayMaskUnmapped, 32))
            logf(
                "d3d12 multiview: screen masks: pipeline %p, a mask producer's read at the eye-atlas UV of t%u space%u "
                "isn't a room texture we remake: read at the eye's resolution (its coordinate unmapped)",
                static_cast<void*>(s.gamePso), b & 0xffff, b >> 16);
    }
    for (uint32_t j = 0; j < sw.n; ++j) gfxTableOriginal(l, sw.param[j], {sw.gpu[j]});
    return true;
}
// A producer's redraw refused: its targets' focus versions are stale. Only when one of them is a texture a resolved
// slot names are the masks suspended for the rest of this frame (the draws recorded after it read the eye masks) and
// until it is drawn again; a producer whose target no slot names (another pass of the same shape) changes nothing.
void mask_refused(ListState& s, bool counted) {
    if (counted) maskProducerRefused.fetch_add(1, std::memory_order_relaxed);
    ID3D12Resource* targets[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2] = {};
    uint32_t n = 0;
    for (uint32_t i = 0; i < s.targetRoomsN && n < std::size(targets); ++i) targets[n++] = s.targetRooms[i];
    if (s.maskRt.resource && !s.roomTargets && n < std::size(targets)) targets[n++] = s.maskRt.resource;
    bool named = false;
    std::lock_guard<std::mutex> lock(maskLock);
    for (uint32_t i = 0; i < n; ++i) {
        if (const auto it = maskProduced.find(targets[i]); it != maskProduced.end()) it->second.frame = 0;
        for (const auto& [slot, k] : maskKeys) named = named || (k.resolved && k.named == targets[i]);
    }
    if (named) maskSuspend.store(frames.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
void mask_producer_end(List* l, ListState& s, const MaskSwaps& sw) {
    for (uint32_t j = 0; j < sw.n; ++j) gfxTableOriginal(l, sw.param[j], {s.gfxTables[sw.param[j]]});
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        for (uint32_t i = 0; i < s.targetRoomsN; ++i) {
            Produced& p = maskProduced[s.targetRooms[i]];
            if (!p.ref) p.ref = s.targetRooms[i];  // (bound as a target on this list: alive; held from now on)
            p.frame = f;
            p.epoch = s.compEpoch;
            p.held = std::max(p.held, f);
        }
    }
    maskProducerDraws.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace impl
}  // namespace simqvfr::mv12
