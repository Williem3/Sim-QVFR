// Frame generation's inputs (framegen_view): the core supplies what a mod hands otherwise.
#include "engine/multiview/framegen.h"
#include "engine/multiview/framegen_lease.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/frame.h"
#include "engine/multiview/framegen_live.h"
#include "engine/multiview/framegen_maker.h"
#include "engine/multiview/live_eyes.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace simqvfr::mv12 {
namespace impl {

// ---- frame generation's inputs (SqvfrD3D12MultiView::framegen_view): the core supplies what a mod hands otherwise ----
//
// The eyes (views 0-1): the game's upscaler inputs (its packed vectors, the camera's motion and the objects', its depth
// and its reactive mask) copied at the upscaler call (the mod's focus_aa_after_upscaler) out of the eye's region into a
// ring of 3 of ours, from the states that list's own barriers left them in (exact only: else nothing copied). The focus
// views (2-3): focus_aa's vectors (RG16F, focus pixels, the box's move in) and depth, copied in its deferred list right
// after it ran. Handed over fresh only for the frame the focus image the compositor got was drawn in, once each.
constexpr uint64_t kFgRecentFrames = 90;  // a view copied within this many frames: its caps say so

// The memory guard shedding (over the OS's budget): our rings are optional, let go at once (buried: a list may still
// read them), nothing made until it restores. (under fg.lock) True: shedding now.
bool fg_shed_check() {
    const bool over = vramOver.load(std::memory_order_relaxed);
    if (over && !fg.shedding) {
        uint64_t bytes = 0;
        for (FgMaker& m : fgMakers) m.stop();  // (live rings: every size forgotten with the rings)
        for (FgView& v : fg.views)
            for (FgEntry& e : v.ring) {
                e.tag.made = false;
                for (ComPtr<ID3D12Resource>* t :
                     {std::addressof(e.motion), std::addressof(e.depth), std::addressof(e.reactive)})
                    if (*t) {
                        const uint64_t b = alloc_bytes(device.Get(), (*t)->GetDesc());
                        bytes += b;
                        vram_unmade(kVramFramegen, b);
                        bury(std::move(*t));
                    }
            }
        if (fg.stage) {
            const uint64_t b = alloc_bytes(device.Get(), fg.stage->GetDesc());
            bytes += b;
            vram_unmade(kVramFramegen, b);
            bury(std::move(fg.stage));
        }
        bytes += d3d12_vectors::vram_bytes();
        d3d12_vectors::shed_memory();
        ++fg.sheds;
        logf(
            "d3d12 multiview: framegen: the memory guard sheds: frame generation's rings let go (%llu MB); no copies "
            "until it restores (frame generation repeats the real frame meanwhile)",
            static_cast<unsigned long long>(bytes >> 20));
    } else if (!over && fg.shedding) {
        log_line("d3d12 multiview: framegen: the memory guard restored: frame generation's copies made again");
    }
    fg.shedding = over;
    return over;
}

void fg_refuse(int eye, bool byState, const char* why) {  // (under fg.lock)
    ++(byState ? fg.refusedState : fg.refusedOther);
    ++(byState ? fg.secRefusedState : fg.secRefusedOther);
    fg.lastRefusal = why;
    if (say(kSayFramegen, 12))
        logf(
            "d3d12 multiview: framegen: eye %d's inputs not copied this frame: %s (not fresh: the core repeats the "
            "real frame there)",
            eye, why);
}

// Leases (framegen_lease.h), under fg.lock. A lease holds its texture: the memory guard's shedding can't free one that
// is still read on the reader's queue.
struct FgLease {
    ComPtr<ID3D12Resource> resource;
    ComPtr<ID3D12Fence> fence;
    uint64_t held = 0, value = 0;
    bool done() const { return !held && fg_lease_retired(held, value, fence->GetCompletedValue()); }
};
// An abandoned reader may outlive static teardown. Completed entries are collected under fg.lock.
auto& fgLeases = *new std::vector<FgLease>;
FgLeaseCounts fgLeaseCounts;
// The copy (its tag.seq) each entry held when framegen_view last handed it: a lease taken after the entry was written
// again would pair one frame's poses with the next frame's vectors.
uint64_t fgHandedSeq[4][kFgRing] = {};
bool fgLeaseSeqCheck = true;  // (the tests' control turns it off)

bool fg_entry_busy(const FgEntry& e) {
    for (const FgLease& l : fgLeases) {
        const ID3D12Resource* r = l.resource.Get();
        if ((r == e.motion.Get() || r == e.depth.Get() || (e.reactive && r == e.reactive.Get())) && !l.done())
            return true;
    }
    return false;
}
// The entry view `v`'s next copy goes into, -1: every one leased (counted).
int fg_entry_for_copy(const FgView& v) {
    bool busy[kFgRing];
    for (int i = 0; i < kFgRing; ++i) busy[i] = !fgLeases.empty() && fg_entry_busy(v.ring[i]);
    const int at = fg_free_entry(busy, kFgRing, v.next);
    if (at < 0) ++fgLeaseCounts.noneFree;
    if (at >= 0 && at != v.next) ++fgLeaseCounts.skipped;
    return at;
}

// A ring texture of ours (w x h, format f, resting in NON_PIXEL_SHADER_RESOURCE): made again on a change, the old one
// buried (a list may still read it). False: refused (the memory guard, or D3D12). `flags`: the scale pass's UAV.
bool fg_texture(ComPtr<ID3D12Resource>& t, uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state,
                D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    if (t) {
        const D3D12_RESOURCE_DESC have = t->GetDesc();
        if (have.Width == w && have.Height == h && have.Format == f && have.Flags == flags) return true;
        vram_unmade(kVramFramegen, alloc_bytes(device.Get(), have));
        bury(std::move(t));
    }
    if (!device) return false;
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           w,
                           h,
                           1,
                           1,
                           f,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    rd.Flags = flags;  // (ours: none, or the scale pass's UAV)
    Own own;
    const uint64_t bytes = alloc_bytes(device.Get(), rd);
    if (!vram_room_for(device.Get(), bytes, kVramFramegen)) {
        t.Reset();
        return false;
    }
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&t)))) {
        vram_unmade(kVramFramegen, bytes);  // (booked above, never made)
        t.Reset();
        return false;
    }
    return true;
}

// A depth-stencil depth's stage: its typeless family, never a depth format (a texture without the depth flag).
DXGI_FORMAT fg_stage_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_TYPELESS;
        default:
            return format_family(f);
    }
}

// `from` (its subresource 0: slice 0, mip 0, in `was`) at `base`, w x h, into `to` (ours, resting in `rest`) at 0,0.
// Recorded with our barriers named on subresource 0 only, the game's state put back.
void fg_copy(List* l, ID3D12Resource* to, D3D12_RESOURCE_STATES rest, ID3D12Resource* from, D3D12_RESOURCE_STATES was,
             const uint32_t (&base)[2], uint32_t w, uint32_t h) {
    D3D12_RESOURCE_BARRIER b[2] = {};
    UINT n = 0;
    const bool move = (was & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    if (move) b[n++].Transition = {from, 0, was, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[n++].Transition = {to, 0, rest, D3D12_RESOURCE_STATE_COPY_DEST};
    barrierOriginal(l, n, b);
    D3D12_TEXTURE_COPY_LOCATION dst{to, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    const D3D12_BOX box{base[0], base[1], 0, base[0] + w, base[1] + h, 1};
    copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    for (UINT i = 0; i < n; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    barrierOriginal(l, n, b);
}

// The eyes' scale pass's pipeline (kFgEyeScaleCs) on `d`, made at the session (never on a game's render thread). (under
// fg.lock) False: not made (`why`).
bool fg_scale_setup(ID3D12Device* d) {
    FgScalePass& p = fg.scalePass;
    if (!d) return p.why = "no device", false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kFgEyeScaleCs, sizeof(kFgEyeScaleCs) - 1, "mv12_fg_eye_scale", nullptr, nullptr, "main",
                          "cs_5_0", 0, 0, &code, &errors)))
        return p.why = "its shader didn't compile", false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}};
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, 6};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &ranges[0]};
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[2].DescriptorTable = {1, &ranges[1]};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(d, 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&p.root))))
        return p.why = "its root signature", false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = p.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kFgScaleDescs,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&p.pso))) ||
        FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p.heap))))
        return p.why = "its pipeline or descriptor heap", false;
    p.step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    p.ready = true;
    return true;
}

// Why the scale pass can't run on this list now (null: it can): what it needs to put the list back after it (the
// heaps, compute root signature and pipeline the game's calls left, as the state hooks recorded them), a format it
// reads, and its objects made at the session.
const char* fg_scale_refusal(const ListState& s, DXGI_FORMAT srvFormat) {
    if (srvFormat != DXGI_FORMAT_R16G16_FLOAT && srvFormat != DXGI_FORMAT_R32G32_FLOAT)
        return "its vectors' format isn't one the scale pass reads (RG16F, RG32F)";
    if (!s.heapN) return "the list's descriptor heaps aren't known (they couldn't be put back after the scale pass)";
    if (!s.gamePso || !s.computeRoot)
        return "the list's pipeline or compute root signature isn't known (they couldn't be put back after the scale "
               "pass)";
    if (!fg.scalePass.ready) return fg.scalePass.why.c_str();
    return nullptr;
}

// A session's start on `d` (start.cpp session): the scale pass's objects (and the vector check's read-back buffer)
// belong to a device: made again for a new one, its failure said once.
void fg_makers_stop() {
    std::lock_guard<std::mutex> lock(fg.lock);
    for (FgMaker& m : fgMakers) m.stop();
}

void fg_session(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(fg.lock);
    for (FgMaker& m : fgMakers) m.stop();  // (a new session: its eye sizes made again)
    FgScalePass& p = fg.scalePass;
    if (p.device != d || !p.ready) {
        p.root.Reset(), p.pso.Reset(), p.heap.Reset();
        p.ready = false;
        p.device = d;
        std::fill(std::begin(p.usedFrame), std::end(p.usedFrame), 0);
        if (fg_scale_setup(d))
            log_line(
                "d3d12 multiview: framegen: the eyes' scale pass made at the session (for the game's FSR told vector "
                "scale)");
        else
            logf(
                "d3d12 multiview: framegen: the eyes' scale pass NOT made at the session (%s): an eye of the game's "
                "FSR gets no frame generation inputs this session (its frame generation notice says so)",
                p.why.c_str());
    }
    FgCheck& c = fg.check;
    if (c.device != d) {
        c.readback.Reset();
        c.mapped = nullptr;
        for (FgCheck::Slot& sl : c.slots) sl = FgCheck::Slot{};
        c.device = d;
    }
}

// The eye's region of the game's vectors (`from` at `base`, in `was`, read as `srvFormat`) times `scale` into `to`
// (ours, RG16F with a UAV, resting in NON_PIXEL_SHADER_RESOURCE) at 0,0, recorded on the game's list right after its
// upscaler call: our heap, root signature and pipeline set, then the list's own put back as its calls left them
// (restore_after_ours: the heaps, compute arguments, pipeline and graphics tables the core follows). Null: done; else
// why not (nothing recorded). (under fg.lock)
const char* fg_scale_record(List* l, ListState& s, ID3D12Resource* to, ID3D12Resource* from, D3D12_RESOURCE_STATES was,
                            DXGI_FORMAT srvFormat, const uint32_t (&base)[2], uint32_t w, uint32_t h,
                            const float (&scale)[2]) {
    if (const char* no = fg_scale_refusal(s, srvFormat)) return no;
    FgScalePass& p = fg.scalePass;
    // A ring of descriptor pairs, no fence: one pass an eye a frame comes back to a pair 16 frames on, past any list
    // of the game's still in flight (the runtime holds a few frames at most); a pair written sooner is said once.
    const UINT pair = p.next++ % (kFgScaleDescs / 2), slot = pair * 2;
    const uint64_t nowFrame = frames.load(std::memory_order_relaxed) + 1;
    if (p.usedFrame[pair] && nowFrame - p.usedFrame[pair] < kFgScaleReuseFrames && !std::exchange(p.reuseSaid, true))
        logf(
            "d3d12 multiview: framegen: the scale pass's descriptor pair %u written again %llu frame(s) after its last "
            "use (more passes a frame than expected): a list of the game's that used it may still be in flight",
            pair, static_cast<unsigned long long>(nowFrame - p.usedFrame[pair]));
    p.usedFrame[pair] = nowFrame;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = p.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = p.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot) * p.step;
    gpu.ptr += static_cast<UINT64>(slot) * p.step;
    Own own;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = srvFormat;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(from, &sv, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R16G16_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu2 = cpu;
    cpu2.ptr += p.step;
    device->CreateUnorderedAccessView(to, nullptr, &uv, cpu2);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER b[2] = {};
    UINT n = 0;
    const bool move = (was & read) != read;  // (the game's vectors read where it left them, else moved and put back)
    if (move) b[n++].Transition = {from, 0, was, read};
    b[n++].Transition = {to, 0, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(l, n, b);
    ID3D12DescriptorHeap* heaps[] = {p.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(p.root.Get());
    l->SetPipelineState(p.pso.Get());
    uint32_t k[6];
    std::memcpy(&k[0], &scale[0], 4), std::memcpy(&k[1], &scale[1], 4);
    k[2] = base[0], k[3] = base[1], k[4] = w, k[5] = h;
    l->SetComputeRoot32BitConstants(0, 6, k, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu2 = gpu;
    gpu2.ptr += p.step;
    l->SetComputeRootDescriptorTable(1, gpu);
    l->SetComputeRootDescriptorTable(2, gpu2);
    l->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    for (UINT i = 0; i < n; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    barrierOriginal(l, n, b);
    restore_after_ours(l, s);
    ++p.passes;
    return nullptr;
}

void fg_early() {
    if (!opts.framegen) return;
    // (the eyes' states come from the lists' own barriers, which stage post follows; focus_aa's trigger gives the call)
    const char* off = !(opts.stages & kStagePost) ? "it needs stage post (the lists' barriers followed)"
                      : !opts.focusAa             ? "it needs focus_aa (the player's [experiment] focus_aa=0)"
                      : !(opts.focusAaFlags & kFocusAaAuto)
                          ? "it needs the mod's focus_aa_after_upscaler trigger (SQVFR_FOCUS_AA_AUTO)"
                          : nullptr;
    if (off) {
        opts.framegen = false;
        logf(
            "d3d12 multiview: framegen: inputs provider OFF: the mod asked for it, but %s; frame generation gets no "
            "vectors from the core",
            off);
        return;
    }
    log_line(
        "d3d12 multiview: framegen: inputs provider ON (the mod's start framegen=1): the eyes' vectors (the game's "
        "packed upscaler input), depth and reactive mask copied at its upscaler call, the focus views' from focus_aa's "
        "deferred list, rings of 3 in NON_PIXEL_SHADER_RESOURCE; handed fresh only with the focus image of their "
        "frame");
    // (the start's scale isn't applied to the eyes' copies: only the game's FSR trigger's told one is)
    if (opts.focusAaMotionScale[0] != 1.0f || opts.focusAaMotionScale[1] != 1.0f)
        logf(
            "d3d12 multiview: framegen: the start's focusAaMotionScale %g,%g isn't 1,1: the eyes' vectors are handed "
            "as the game gives them (only the game's FSR trigger's told scale, SQVFR_FOCUS_AA_GAME_FSR, is applied to "
            "them)",
            opts.focusAaMotionScale[0], opts.focusAaMotionScale[1]);
    if (opts.framegenVectorCheck)
        log_line(
            "d3d12 multiview: framegen: vector check on (mv12_framegen_vector_check=1): every 5 s an eye's vectors at "
            "its focus box's centre read back beside its focus view's (a diagnostic)");
}

std::atomic<bool> framegenTakesLive{false};

// A copy refused: an eye's by fg_refuse, a focus view's in the focus copies' counters. (under fg.lock)
void fg_refuse_view(int view, const char* why) {
    if (view < 2) return fg_refuse(view, false, why);
    ++fg.refusedOther, ++fg.secRefusedOther;
    fg.lastRefusal = why;
}

// Live rings (framegen_maker.h): true when view `view`'s ring (0-1 the eyes, 2-3 the focus views) of w x h, these
// formats, is in place for this copy; false: no copy this frame (refused and counted: its frame shown twice), the new
// size made on a thread of its own meanwhile.
bool fg_live_ring(int view, FgView& v, uint32_t w, uint32_t h, DXGI_FORMAT motion, D3D12_RESOURCE_FLAGS motionFlags,
                  DXGI_FORMAT depth, DXGI_FORMAT reactive) {
    FgMaker& m = fgMakers[view];
    const FgRingFormats f{motion, depth, reactive, motionFlags};
    const SizeKey key = fg_ring_key(w, h, f);
    const uint64_t frame = frames.load(std::memory_order_relaxed);
    const auto leased = [](ID3D12Resource* r) {
        for (const FgLease& l : fgLeases)
            if (l.resource.Get() == r && !l.done()) return true;
        return false;
    };
    FgRingSet in;
    const FgMaker::State st = m.want(key, f, frame, leased, in);
    if (st == FgMaker::State::Swap) {
        std::vector<ID3D12Resource*> old;
        for (int i = 0; i < kFgRing; ++i) {
            FgEntry& e = v.ring[i];
            e.tag.made = false;  // (nothing handed from it until copied again)
            ComPtr<ID3D12Resource>* have[3] = {std::addressof(e.motion), std::addressof(e.depth),
                                               std::addressof(e.reactive)};
            ComPtr<ID3D12Resource>* made[3] = {std::addressof(in.motion[i]), std::addressof(in.depth[i]),
                                               std::addressof(in.reactive[i])};
            for (int k = 0; k < 3; ++k) {
                if (*have[k]) {
                    old.push_back(have[k]->Get());
                    vram_unmade(kVramFramegen, alloc_bytes(device.Get(), (*have[k])->GetDesc()));
                    bury(std::move(*have[k]));  // (a lease or a list may still read it)
                }
                *have[k] = std::move(*made[k]);
            }
        }
        m.let_go(std::move(old), frame + kGraveFrames);
        if (say(kSayFramegen, 40))
            logf(
                "d3d12 multiview: framegen: view %d's ring of %ux%u made on a thread of its own, in place (%d size(s) "
                "alive)",
                view, m.current().w, m.current().h, m.alive());
    }
    if ((st == FgMaker::State::Swap || st == FgMaker::State::Ready) && m.current() == key) return true;
    if (st == FgMaker::State::Failed) {
        if (!std::exchange(m.failSaid, true))
            logf(
                "d3d12 multiview: framegen: view %d's ring of %ux%u couldn't be made (video memory short, or D3D12 "
                "refused): its frames are shown twice until another size is asked (never a lower density)",
                view, w, h);
        fg_refuse_view(view, "its ring of this size couldn't be made (the line above)");
        return false;
    }
    fg_refuse_view(view, "its ring of the new size is being made on a thread of its own (frames shown twice)");
    return false;
}

void fg_eye_copies(List* l, ListState& s, const FocusAaInputs& in) {
    if (!opts.framegen || !l || in.eye < 0 || in.eye > 1) return;
    if (ownCalls) {
        if (say(kSayFramegen, 12))
            logf(
                "d3d12 multiview: framegen: eye %d: the trigger came inside our own scope (our own work, not the "
                "game's upscaler call): no copy",
                in.eye);
        return;
    }
    const int eye = in.eye;
    std::lock_guard<std::mutex> lock(fg.lock);
    if (fg_shed_check()) return fg_refuse(eye, false, "the memory guard sheds (frame generation's rings let go)");
    if (!is_active()) return fg_refuse(eye, false, "the focus views aren't drawn now (the session not running)");
    if (s.renderPass) return fg_refuse(eye, false, "the upscaler call is inside a render pass");
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return fg_refuse(eye, false, "a list that isn't a direct one");
    Geometry g;
    if (!geometry_now(g) || !g.eyeW || !g.eyeH) return fg_refuse(eye, false, "no eye size yet");
    // The upscaler's input region (its render size: smaller than the eye in an upscaling mode), else the eye's.
    const bool sized = in.sizeGiven && in.inputSize[0] && in.inputSize[1];
    const uint32_t launchCopyW = sized ? in.inputSize[0] : g.eyeW, launchCopyH = sized ? in.inputSize[1] : g.eyeH;
    // Live eyes taken by the engine (set_framegen_takes_live_eyes): the region this list was drawn with, by its share
    // (the mod hands the game's own launch values; framegen_live.h).
    const bool takesLive = framegenTakesLive.load(std::memory_order_relaxed);
    LiveEyes listLive;
    if (takesLive && opts.liveEyes) {
        live_list(s, listLive);
        if (s.liveLatched) listLive = s.live;
    }
    const uint32_t noBase[3][2] = {};
    const float noScale[2] = {1, 1};
    const FgLiveCopy lc = fg_live_copy(launchCopyW, launchCopyH, noBase, noScale, false, listLive.launchW,
                                       listLive.launchH, listLive.w, listLive.h, takesLive);
    const uint32_t w = lc.w, h = lc.h;
    ID3D12Resource* src[3] = {in.depth, in.motion, in.reactive};
    static const char* kName[3] = {"depth", "vectors", "reactive mask"};
    D3D12_RESOURCE_STATES st[3] = {};
    DXGI_FORMAT ours[3] = {};
    uint32_t base[3][2] = {};
    bool staged = false;
    const char* reactiveWhy = in.reactive ? "" : "the mod gave none";
    for (int i = 0; i < 3; ++i) {
        ID3D12Resource* r = src[i];
        if (!r) continue;
        const D3D12_RESOURCE_DESC d = real_desc(r);
        base[i][0] = lc.at_x(in.basesGiven ? in.inputBase[i][0] : fg_default_base_x(eye, d.Width, launchCopyW));
        base[i][1] = lc.at_y(in.basesGiven ? in.inputBase[i][1] : 0);
        const bool ds = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        const focus_ngx::FramegenCopyWay way = focus_ngx::framegen_copy_way(ds, d.SampleDesc.Count, d.Format);
        const char* why = "";
        char text[160];
        if (way == focus_ngx::FramegenCopyWay::none) {
            std::snprintf(text, sizeof(text), "its %s can't be copied (fmt %d, %u sample(s))", kName[i],
                          static_cast<int>(d.Format), d.SampleDesc.Count);
            why = text;
        } else if (base[i][0] + w > d.Width || base[i][1] + h > d.Height) {
            std::snprintf(text, sizeof(text), "the eye's %ux%u at %u,%u is past its %s (%llux%u)", w, h, base[i][0],
                          base[i][1], kName[i], static_cast<unsigned long long>(d.Width), d.Height);
            why = text;
        } else if (way == focus_ngx::FramegenCopyWay::staged && i != 0) {
            std::snprintf(text, sizeof(text), "its %s is a depth-stencil texture", kName[i]);
            why = text;
        } else if (!state_in_list(s, r, 0, st[i])) {
            if (i == 2) {
                reactiveWhy = "its state not set by this list's own barriers (not exact)";
                src[2] = nullptr;
                continue;
            }
            std::snprintf(text, sizeof(text), "its %s's state not set by this list's own barriers (not exact)",
                          kName[i]);
            return fg_refuse(eye, true, text);
        }
        if (*why) {
            if (i == 2) {
                reactiveWhy = "it can't be copied (a format, samples or region the copy refuses)";
                src[2] = nullptr;
                continue;
            }
            return fg_refuse(eye, false, why);
        }
        ours[i] = focus_ngx::framegen_copy_format(d.Format);
        if (i == 0) staged = way == focus_ngx::FramegenCopyWay::staged;
    }
    if (!src[0] || !src[1]) return fg_refuse(eye, false, "the mod gave no depth or no vectors");
    // The game's own FSR (its told vector scale: UV vectors with the render size) made render px by the scale pass;
    // every other arm the plain copy, as before.
    const bool gameFsr = (in.flags & kFocusAaGameFsr) != 0;
    FgEyeScale sc = fg_eye_scale(gameFsr, in.motionScale);
    if (sc.convert && lc.live) {  // (uv over the region: its size, as the live periphery tells the game's upscaler)
        sc.scale[0] = static_cast<float>(sc.scale[0] * lc.fx);
        sc.scale[1] = static_cast<float>(sc.scale[1] * lc.fy);
    }
    if (sc.convert) {
        if (const char* no = fg_scale_refusal(s, ours[1])) {
            ++fg.scalePass.refused;
            char text[200];
            std::snprintf(text, sizeof(text), "its vectors (the game's FSR, told scale %g,%g) not made render px: %s",
                          sc.scale[0], sc.scale[1], no);
            return fg_refuse(eye, false, text);
        }
    }
    FgView& v = fg.views[eye];
    // Live rings: this size's textures made on a thread of their own; until they're there, no copy (shown twice).
    if (takesLive && !fg_live_ring(eye, v, w, h, sc.convert ? DXGI_FORMAT_R16G16_FLOAT : ours[1],
                                   sc.convert ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE,
                                   ours[0], src[2] ? ours[2] : DXGI_FORMAT_UNKNOWN))
        return;
    const int at = fg_entry_for_copy(v);
    if (at < 0) return fg_refuse(eye, false, "every ring entry is leased by the frame generator (none free)");
    FgEntry& e = v.ring[at];
    e.tag.made = false;  // (its textures may be made again below: nothing handed from it until recorded)
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (takesLive) {
        if (src[2] && !e.reactive) {
            src[2] = nullptr;  // (the ring of this size was made without a mask: none handed until it is again)
            reactiveWhy = "the ring of this size was made without one";
        }
    } else {
        const bool motionMade = sc.convert ? fg_texture(e.motion, w, h, DXGI_FORMAT_R16G16_FLOAT, rest,
                                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                                           : fg_texture(e.motion, w, h, ours[1], rest);
        if (!fg_texture(e.depth, w, h, ours[0], rest) || !motionMade ||
            (src[2] && !fg_texture(e.reactive, w, h, ours[2], rest)))
            return fg_refuse(eye, false,
                             "a ring texture of ours not made (the memory guard, or a format D3D12 refused)");
    }
    const D3D12_RESOURCE_DESC dd = real_desc(src[0]);
    if (staged && !fg_texture(fg.stage, static_cast<uint32_t>(dd.Width), dd.Height, fg_stage_format(dd.Format),
                              D3D12_RESOURCE_STATE_COPY_DEST))
        return fg_refuse(eye, false, "the depth stage of ours not made");
    {
        Own own;
        if (staged) {  // the depth-stencil slice 0 whole into the stage, then the eye's region from there
            ID3D12Resource* stage = fg.stage.Get();
            D3D12_RESOURCE_BARRIER b{};
            const bool move = (st[0] & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
            b.Transition = {src[0], 0, st[0], D3D12_RESOURCE_STATE_COPY_SOURCE};
            if (move) barrierOriginal(l, 1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{stage, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                from{src[0], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            copyRegionOriginal(l, &dst, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            if (move) barrierOriginal(l, 1, &b);
            fg_copy(l, e.depth.Get(), rest, stage, D3D12_RESOURCE_STATE_COPY_DEST, base[0], w, h);
        } else {
            fg_copy(l, e.depth.Get(), rest, src[0], st[0], base[0], w, h);
        }
        if (src[2]) fg_copy(l, e.reactive.Get(), rest, src[2], st[2], base[2], w, h);
        if (!sc.convert) {
            fg_copy(l, e.motion.Get(), rest, src[1], st[1], base[1], w, h);
        } else if (const char* no =
                       fg_scale_record(l, s, e.motion.Get(), src[1], st[1], ours[1], base[1], w, h, sc.scale)) {
            ++fg.scalePass.refused;
            return fg_refuse(eye, false, no);
        }
    }
    if (sc.convert && !fg.scalePass.said[eye]) {
        fg.scalePass.said[eye] = true;
        logf(
            "d3d12 multiview: framegen: eye %d's vectors made render px by the game's FSR told scale %g,%g (its "
            "%ux%u at %u,%u, fmt %d -> ours RG16F), recorded on the game's list right after its FSR dispatch, the "
            "list's heaps, compute arguments, pipeline and graphics tables put back after",
            eye, sc.scale[0], sc.scale[1], w, h, base[1][0], base[1][1], static_cast<int>(ours[1]));
    }
    if (!src[2] && e.reactive && !takesLive) {  // (no mask this frame: the entry hands none)
        vram_unmade(kVramFramegen, alloc_bytes(device.Get(), e.reactive->GetDesc()));
        bury(std::move(e.reactive));
    }
    e.maskHanded = src[2] != nullptr || !takesLive;  // (live rings keep the texture of their size)
    {
        FgMaker& m = fgMakers[eye];
        e.sizeChanged = takesLive && fg_size_switched(m.lastW, m.lastH, w, h);
        if (e.sizeChanged && say(kSayFramegen, 40))
            logf(
                "d3d12 multiview: framegen: eye %d's inputs now %ux%u (were %ux%u): this frame is shown twice, not "
                "moved (a frame drawn at one size after one at another)",
                eye, w, h, m.lastW, m.lastH);
        m.lastW = w, m.lastH = h;
    }
    e.w = w, e.h = h;
    e.tag.made = true;
    e.tag.frame = frames.load(std::memory_order_relaxed) + 1;
    e.tag.seq = ++v.seq;
    e.tag.reset = false;
    e.projFrame = s.projFrame ? s.projFrame : e.tag.frame;
    e.density[0] = e.density[1] = 1;
    e.reactiveBits = src[2] ? in.reactiveBits : 0;
    std::memcpy(e.base, base, sizeof(base));
    for (int i = 0; i < 3; ++i) {
        e.formats[i] = src[i] ? static_cast<int>(real_desc(src[i]).Format) : 0;
        e.oursFormats[i] = src[i] ? static_cast<int>(ours[i]) : 0;
    }
    e.depthStaged = staged;
    e.reactiveWhy = reactiveWhy;
    e.scaled = sc.convert;
    e.scale[0] = sc.scale[0], e.scale[1] = sc.scale[1];
    e.frameMs = fg_frame_ms(gameFsr, in.frameMs);
    v.next = (at + 1) % kFgRing;
    v.lastMade = e.tag.frame;
    ++fg.eyeCopies, ++fg.secEye;
}

void fg_focus_note(int eye, ID3D12Resource* vectors, ID3D12Resource* depth, uint32_t w, uint32_t h, int reset,
                   const float (&density)[2]) {
    if (eye < 0 || eye > 1) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgNote& n = fg.notes[eye];
    n.vectors = vectors, n.depth = depth;
    n.w = w, n.h = h;
    n.reset = reset;
    n.density[0] = density[0], n.density[1] = density[1];
    n.fresh = true;
}

void fg_focus_place(int eye, const float (&origin)[2], const float (&shift)[2]) {
    if (eye < 0 || eye > 1) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgNote& n = fg.notes[eye];
    n.origin[0] = origin[0], n.origin[1] = origin[1];
    n.shift[0] = shift[0], n.shift[1] = shift[1];
}

// ---- the vector check ([experiment] mv12_framegen_vector_check) ----

// A patch's median vector (x, y) as read back (RG16F or RG32F). False: not a format read here.
bool fg_check_median(const uint8_t* p, DXGI_FORMAT f, float (&out)[2]) {
    std::vector<float> c[2];
    for (uint32_t y = 0; y < kFgCheckPatch; ++y)
        for (uint32_t x = 0; x < kFgCheckPatch; ++x) {
            float v[2];
            if (f == DXGI_FORMAT_R16G16_FLOAT) {
                uint16_t h[2];
                std::memcpy(h, p + y * kFgCheckPitch + x * 4, 4);
                v[0] = fg_half(h[0]), v[1] = fg_half(h[1]);
            } else if (f == DXGI_FORMAT_R32G32_FLOAT) {
                std::memcpy(v, p + y * kFgCheckPitch + x * 8, 8);
            } else {
                return false;
            }
            for (int k = 0; k < 2; ++k)
                if (std::isfinite(v[k])) c[k].push_back(v[k]);
        }
    for (int k = 0; k < 2; ++k) {
        if (c[k].empty()) return false;
        std::nth_element(c[k].begin(), c[k].begin() + c[k].size() / 2, c[k].end());
        out[k] = c[k][c[k].size() / 2];
    }
    return true;
}

// The slots recorded a few frames ago read and logged. (under fg.lock)
void fg_check_read(uint64_t now) {
    FgCheck& c = fg.check;
    if (!c.mapped) return;
    for (uint32_t i = 0; i < kFgCheckSlots; ++i) {
        FgCheck::Slot& sl = c.slots[i];
        if (!sl.pending) continue;
        // (only once our deferred list that recorded it is done on the GPU: never a guess by frames)
        if (!sl.fence || sl.fence->GetCompletedValue() < sl.value) {
            if (now > sl.frame + 600) sl = FgCheck::Slot{}, ++c.dropped;  // (never submitted: let go)
            continue;
        }
        sl.pending = false;
        sl.fence.Reset();
        const uint8_t* base = c.mapped + static_cast<size_t>(i) * 2 * kFgCheckPatchBytes;
        float ev[2], fv[2];
        if (!fg_check_median(base, sl.format[0], ev) || !fg_check_median(base + kFgCheckPatchBytes, sl.format[1], fv))
            continue;
        float focusEye[2];
        for (int k = 0; k < 2; ++k) focusEye[k] = (fv[k] - sl.shift[k]) / (sl.density[k] > 0 ? sl.density[k] : 1.0f);
        float ratio = 0;
        const FgVectorVerdict verdict = fg_vector_verdict(ev, focusEye, ratio);
        ++(verdict == FgVectorVerdict::kPass ? c.pass : verdict == FgVectorVerdict::kCheck ? c.check : c.still);
        if (c.lines >= 240) {
            if (!std::exchange(c.linesClosed, true))
                log_line("d3d12 multiview: framegen: vector check: 240 lines said: further lines not logged");
            continue;
        }
        ++c.lines;
        const FgEntry* eyeEntry = nullptr;
        for (const FgEntry& e : fg.views[sl.eye].ring)
            if (e.tag.made && e.tag.frame == sl.frame) eyeEntry = &e;
        char how[96];
        if (eyeEntry && eyeEntry->scaled)
            std::snprintf(how, sizeof(how), "made render px by x %g,%g", eyeEntry->scale[0], eyeEntry->scale[1]);
        else
            std::snprintf(how, sizeof(how), "copied as the game gives them");
        logf(
            "d3d12 multiview: framegen: vector check (mv12_framegen_vector_check=1): eye %d, frame %llu, one 16x16 "
            "patch at its focus box's centre: its vectors x %.2f y %.2f px (%s); its focus view's there, less the "
            "box's move %.2f,%.2f and over the density %.3f,%.3f: x %.2f y %.2f eye px; |eye| / |focus| %.3f, each "
            "moving axis's sign compared on its own -> %s (so far %llu PASS, %llu CHECK, %llu still)",
            sl.eye, static_cast<unsigned long long>(sl.frame), ev[0], ev[1], how, sl.shift[0], sl.shift[1],
            sl.density[0], sl.density[1], focusEye[0], focusEye[1], ratio,
            verdict == FgVectorVerdict::kPass    ? "PASS"
            : verdict == FgVectorVerdict::kCheck ? "CHECK (they disagree: the eye's vectors aren't render px towards "
                                                   "the frame before, or an axis points the other way)"
                                                 : "still (both under 0.25 px: nothing to compare)",
            static_cast<unsigned long long>(c.pass), static_cast<unsigned long long>(c.check),
            static_cast<unsigned long long>(c.still));
    }
}

// Our deferred list `list` was submitted, its fence to reach `value`: the check's slots it recorded are read once it
// has (deferred_submit, after its signal).
void fg_check_submitted(const void* list, ID3D12Fence* fence, uint64_t value) {
    if (!opts.framegen || !opts.framegenVectorCheck || !list || !fence) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    for (FgCheck::Slot& sl : fg.check.slots)
        if (sl.pending && sl.list == list && !sl.fence) sl.fence = fence, sl.value = value;
}

// One patch of `t` (ours, resting in NON_PIXEL_SHADER_RESOURCE) at x, y into the read-back buffer at `offset`.
void fg_check_copy(List* l, ID3D12Resource* t, DXGI_FORMAT f, uint32_t x, uint32_t y, uint64_t offset) {
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {t, 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
    barrierOriginal(l, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{fg.check.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint.Offset = offset;
    dst.PlacedFootprint.Footprint = {f, kFgCheckPatch, kFgCheckPatch, 1, kFgCheckPitch};
    D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    const D3D12_BOX box{x, y, 0, x + kFgCheckPatch, y + kFgCheckPatch, 1};
    copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    barrierOriginal(l, 1, &b);
}

// Every 5 s an eye: the patch of its ring entry of `frame` at its focus box's centre and its focus view's (`focus`,
// just made) at its centre, copied on our deferred list `l`. (under fg.lock)
void fg_check_record(List* l, int eye, uint64_t frame, const FgEntry& focus, const FgNote& n) {
    FgCheck& c = fg.check;
    const ULONGLONG ms = GetTickCount64();
    if (ms - c.lastMs < 2500 || static_cast<int>(c.next & 1) != eye) return;  // (eyes in turn: one each 5 s)
    const FgEntry* e = nullptr;
    for (const FgEntry& r : fg.views[eye].ring)
        if (r.tag.made && r.tag.frame == frame) e = &r;
    if (!e || !e->motion || !focus.motion || e->w < kFgCheckPatch || e->h < kFgCheckPatch || focus.w < kFgCheckPatch ||
        focus.h < kFgCheckPatch)
        return;
    const DXGI_FORMAT ef = e->motion->GetDesc().Format, ff = focus.motion->GetDesc().Format;
    const auto readable = [](DXGI_FORMAT f) { return f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R32G32_FLOAT; };
    if (!readable(ef) || !readable(ff)) {
        if (!std::exchange(c.failedSaid, true))
            logf("d3d12 multiview: framegen: vector check: eye %d not checked: vectors fmt %d / %d not read here", eye,
                 static_cast<int>(ef), static_cast<int>(ff));
        return;
    }
    if (!c.readback) {
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     uint64_t(kFgCheckSlots) * 2 * kFgCheckPatchBytes,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_NONE};
        Own own;
        void* p = nullptr;
        if (!device ||
            FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&c.readback))) ||
            FAILED(c.readback->Map(0, nullptr, &p))) {
            c.readback.Reset();
            if (!std::exchange(c.failedSaid, true))
                log_line("d3d12 multiview: framegen: vector check: its read-back buffer not made: no check");
            return;
        }
        c.mapped = static_cast<uint8_t*>(p);
    }
    const uint32_t i = c.next++ % kFgCheckSlots;
    FgCheck::Slot& sl = c.slots[i];
    // (the box's centre in the eye: its origin plus half the focus view over the density)
    const float dx = n.density[0] > 0 ? n.density[0] : 1.0f, dy = n.density[1] > 0 ? n.density[1] : 1.0f;
    const auto at = [](float centre, uint32_t size) {
        const float x = centre - kFgCheckPatch / 2.0f;
        return static_cast<uint32_t>(std::clamp(x, 0.0f, static_cast<float>(size - kFgCheckPatch)));
    };
    const uint32_t ex = at(n.origin[0] + focus.w * 0.5f / dx, e->w), ey = at(n.origin[1] + focus.h * 0.5f / dy, e->h);
    const uint32_t fx = (focus.w - kFgCheckPatch) / 2, fy = (focus.h - kFgCheckPatch) / 2;
    const uint64_t offset = uint64_t(i) * 2 * kFgCheckPatchBytes;
    {
        Own own;
        fg_check_copy(l, e->motion.Get(), ef, ex, ey, offset);
        fg_check_copy(l, focus.motion.Get(), ff, fx, fy, offset + kFgCheckPatchBytes);
    }
    sl.pending = true;
    sl.list = l;
    sl.fence.Reset(), sl.value = 0;  // (fg_check_submitted, once our deferred list is submitted)
    sl.frame = frame;
    sl.eye = eye;
    sl.format[0] = ef, sl.format[1] = ff;
    sl.density[0] = n.density[0], sl.density[1] = n.density[1];
    sl.shift[0] = n.shift[0], sl.shift[1] = n.shift[1];
    c.lastMs = ms;
}

void fg_focus_after(List* l, int eye, uint64_t frame) {
    if (!opts.framegen || !l || eye < 0 || eye > 1) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    if (opts.framegenVectorCheck) fg_check_read(frames.load(std::memory_order_relaxed) + 1);
    FgNote& n = fg.notes[eye];
    if (!n.fresh || !n.vectors || !n.depth || !n.w || !n.h) return;
    n.fresh = false;
    if (fg_shed_check()) return;
    // (no eye copied lately: nothing would hand these; no ring of the focus views booked for nothing)
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    for (int i = 0; i < 2; ++i)
        if (!fg.views[i].lastMade || fg.views[i].lastMade + kFgRecentFrames < now) {
            if (fg.focusWithoutEyes++ % 600 == 0)
                logf(
                    "d3d12 multiview: framegen: focus view %d's copy skipped: eye %d not copied within %llu frames "
                    "(no eye inputs reach the core: the mod's trigger not seen; %llu skipped so far)",
                    eye, i, static_cast<unsigned long long>(kFgRecentFrames),
                    static_cast<unsigned long long>(fg.focusWithoutEyes));
            return;
        }
    FgView& v = fg.views[2 + eye];
    // Live rings (live eyes taken): a focus size's ring made on a thread of its own, as the eyes'.
    const bool takesLive = framegenTakesLive.load(std::memory_order_relaxed);
    if (takesLive && !fg_live_ring(2 + eye, v, n.w, n.h, n.vectors->GetDesc().Format, D3D12_RESOURCE_FLAG_NONE,
                                   n.depth->GetDesc().Format, DXGI_FORMAT_UNKNOWN))
        return;
    const int at = fg_entry_for_copy(v);
    if (at < 0) {
        ++fg.refusedOther, ++fg.secRefusedOther;
        fg.lastRefusal = "every focus ring entry is leased by the frame generator (none free)";
        return;
    }
    FgEntry& e = v.ring[at];
    e.tag.made = false;  // (its textures may be made again below)
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const DXGI_FORMAT df = n.depth->GetDesc().Format, vf = n.vectors->GetDesc().Format;
    if (takesLive) {
        // (the ring of this size is in place: fg_live_ring above)
    } else if (!fg_texture(e.motion, n.w, n.h, vf, rest) || !fg_texture(e.depth, n.w, n.h, df, rest)) {
        ++fg.refusedOther, ++fg.secRefusedOther;
        fg.lastRefusal = "a focus ring texture of ours not made";
        if (say(kSayFramegen, 12))
            logf(
                "d3d12 multiview: framegen: focus view %d's inputs not copied: a ring texture of ours not made (the "
                "memory guard, or D3D12)",
                eye);
        return;
    }
    {
        Own own;
        const uint32_t zero[2] = {0, 0};
        // (focus_aa's textures rest in NON_PIXEL_SHADER_RESOURCE: ours, exact)
        fg_copy(l, e.motion.Get(), rest, n.vectors.Get(), rest, zero, n.w, n.h);
        fg_copy(l, e.depth.Get(), rest, n.depth.Get(), rest, zero, n.w, n.h);
    }
    if (e.reactive) {
        vram_unmade(kVramFramegen, alloc_bytes(device.Get(), e.reactive->GetDesc()));
        bury(std::move(e.reactive));
    }
    {
        FgMaker& m = fgMakers[2 + eye];
        e.sizeChanged = takesLive && fg_size_switched(m.lastW, m.lastH, n.w, n.h);
        m.lastW = n.w, m.lastH = n.h;
    }
    e.w = n.w, e.h = n.h;
    e.tag.made = true;
    e.tag.frame = frame;
    e.tag.seq = ++v.seq;
    e.tag.reset = n.reset != kAaKeep;
    e.projFrame = frame;
    e.density[0] = n.density[0], e.density[1] = n.density[1];
    e.reactiveBits = 0;
    std::memset(e.base, 0, sizeof(e.base));
    e.formats[0] = e.oursFormats[0] = static_cast<int>(df);
    e.formats[1] = e.oursFormats[1] = static_cast<int>(vf);
    e.formats[2] = e.oursFormats[2] = 0;
    e.depthStaged = false;
    e.reactiveWhy = "none for a focus view (the core reads the eye's in the box)";
    v.next = (at + 1) % kFgRing;
    v.lastMade = frame;
    ++fg.focusCopies, ++fg.secFocus;
    if (opts.framegenVectorCheck) fg_check_record(l, eye, frame, e, n);
}
// Focus quality: the shift focus view `eye`'s image of `frame` was drawn with, on the entry fg_focus_after just made
// (none made for that frame: nothing).
void fg_focus_shift(int eye, uint64_t frame, const float (&shift)[2]) {
    if (!opts.framegen || eye < 0 || eye > 1) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgView& v = fg.views[2 + eye];
    FgEntry& e = v.ring[(v.next + kFgRing - 1) % kFgRing];
    if (!e.tag.made || e.tag.frame != frame) return;
    e.coreShift[0] = shift[0], e.coreShift[1] = shift[1];
}

void fg_image(uint64_t gameFrame) {
    std::lock_guard<std::mutex> lock(fg.lock);
    fg.imageFrame = gameFrame;
}

// (under proj.seqLock, from proj_read) each eye's content shift and depth terms of frame `f`.
void fg_proj_read(uint64_t f, const JitterRows (&rows)[2], const float (&off)[2][2], const uint8_t* p,
                  const bool (&zKnown)[2], uint32_t eyeW, uint32_t eyeH) {
    if (!opts.framegen || !eyeW || !eyeH) return;
    const float one[2] = {1, 1};
    for (int eye = 0; eye < 2; ++eye) {
        // x by the pair (the eyes' static parts cancel), y less this eye's own mean (an eye's y may run the other way)
        proj.fgOff[eye].add(f, off[0][0], off[1][0], off[eye][1]);
        float j[2], px[2];
        if (proj.fgOff[eye].ndc(f, j)) {
            fg_content_px(j, static_cast<float>(eyeW), static_cast<float>(eyeH), one, px);
            proj.fgSeq[eye].add(f, px[0], px[1]);
        }
        double t0 = 0, t1 = 0, residual = 0;
        bool known = false;
        std::string why;
        if (!zKnown[eye]) {
            why = "the z row isn't between SV_Position's y and w rows (not two apart)";
        } else {
            float z[4];
            std::memcpy(z, p + kProjZAt + eye * 16, sizeof(z));
            known = fg_depth_terms(z, rows[eye].drawn[2], t0, t1, &residual);
            if (!known) why = "the z row isn't a multiple of the w row plus a constant";
        }
        const bool changed = known != proj.termsKnown[eye] ||
                             (known && (std::fabs(t0 - proj.terms[eye][0]) > 1e-6 * (1 + std::fabs(t0)) ||
                                        std::fabs(t1 - proj.terms[eye][1]) > 1e-6 * (1 + std::fabs(t1)))) ||
                             (!known && why != proj.termsWhy[eye]);
        proj.termsKnown[eye] = known;
        proj.terms[eye][0] = t0, proj.terms[eye][1] = t1;
        proj.termsResidual[eye] = residual;
        proj.termsWhy[eye] = why;
        if (changed && say(kSayFramegenTerms, 8))
            logf(
                known
                    ? "d3d12 multiview: framegen: eye %d depth terms from the drawn projection's z and w rows: depth = "
                      "%.6g + %.6g / distance (residual %.2g)%s"
                    : "d3d12 multiview: framegen: eye %d depth terms NOT known: %s%s",
                eye, known ? t0 : 0.0, known ? t1 : 0.0, residual, known ? "" : why.c_str());
    }
    proj.fgRows[0] = rows[0], proj.fgRows[1] = rows[1];
    proj.fgRowsKnown = true;
}

void fg_second() {
    std::lock_guard<std::mutex> lock(fg.lock);
    const ULONGLONG now = GetTickCount64();
    if (!fg.secondStart) fg.secondStart = now;
    if (now - fg.secondStart < 1000) return;
    fg.secondStart = now;
    fg_shed_check();
    const uint64_t own[5] = {ownScopes.load(), ownExecutes.load(), ownRoots.load(), ownLists.load(), ownHeaps.load()};
    uint64_t ownSec[5];
    for (int i = 0; i < 5; ++i) ownSec[i] = own[i] - fg.ownSeen[i], fg.ownSeen[i] = own[i];
    std::string why;
    for (int i = 1; i < kFgWhys; ++i)
        if (fg.secWhy[i]) why += (why.empty() ? "" : ", ") + std::to_string(fg.secWhy[i]) + " " + fg_why_name(i);
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    logf(
        "d3d12 multiview: framegen: last second: handed %llu eyes (%llu fresh) / %llu focus views (%llu fresh); not "
        "fresh: %s; copied %llu eyes, %llu focus views; refused %llu by state (not exact), %llu otherwise%s%s; own "
        "scope: %llu scopes, passed through %llu submissions, %llu root signatures, %llu lists, %llu heaps",
        u(fg.secHanded[0]), u(fg.secFresh[0]), u(fg.secHanded[1]), u(fg.secFresh[1]),
        why.empty() ? "none" : why.c_str(), u(fg.secEye), u(fg.secFocus), u(fg.secRefusedState), u(fg.secRefusedOther),
        fg.lastRefusal.empty() ? "" : " (last: ", fg.lastRefusal.empty() ? "" : (fg.lastRefusal + ")").c_str(),
        u(ownSec[0]), u(ownSec[1]), u(ownSec[2]), u(ownSec[3]), u(ownSec[4]));
    fg.secEye = fg.secFocus = fg.secRefusedState = fg.secRefusedOther = 0;
    fg.secHanded[0] = fg.secHanded[1] = fg.secFresh[0] = fg.secFresh[1] = 0;
    std::fill(std::begin(fg.secWhy), std::end(fg.secWhy), 0);
    fg.lastRefusal.clear();
}

}  // namespace impl

bool framegen_on() {
    return opts.framegen && is_active();
}

void set_framegen_takes_live_eyes(bool on) {
    if (framegenTakesLive.exchange(on) == on) return;
    {
        std::lock_guard<std::mutex> lock(fg.lock);
        for (FgMaker& m : fgMakers) m.stop();  // (the rings' sizes start over either way)
    }
    logf("d3d12 multiview: live eyes: frame generation %s",
         on ? "takes live sizes (the paced D3D12 engine: each eye's inputs copied from its list's region, new sizes "
              "made "
              "on a thread of their own)"
            : "holds the eyes at the launch size again (its inputs at the launch size, as before)");
}
bool framegen_takes_live_eyes() {
    return framegenTakesLive.load(std::memory_order_relaxed);
}

bool framegen_view(int view, FramegenView& out) {
    out = FramegenView{};
    if (!opts.framegen || view < 0 || view > 3) return false;
    const bool focusView = view >= 2;
    const int eye = view & 1;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgView& v = fg.views[view];
    FgTag tags[kFgRing];
    for (int i = 0; i < kFgRing; ++i) tags[i] = v.ring[i].tag;
    int index = -1;
    const FgWhy why = fg_pick(tags, kFgRing, fg.imageFrame, v.handedSeq, index);
    ++fg.secWhy[why];
    if (index < 0) return false;
    const FgEntry& e = v.ring[index];
    bool termsKnown;
    double terms[2];
    float shift[2] = {}, drawnPlain[2] = {};
    bool shiftKnown;
    double residual;
    {
        std::lock_guard<std::mutex> p(proj.seqLock);
        termsKnown = proj.termsKnown[eye];
        terms[0] = proj.terms[eye][0], terms[1] = proj.terms[eye][1];
        residual = proj.termsResidual[eye];
        shiftKnown = proj.fgSeq[eye].at(e.projFrame, shift);
        if (proj.fgRowsKnown) {
            Geometry g;
            float r = 0;
            if (geometry_now(g))
                jitter_of(proj.fgRows[eye], static_cast<float>(g.eyeW), static_cast<float>(g.eyeH), drawnPlain, r);
        }
    }
    out.motion = e.motion.Get();
    out.depth = termsKnown ? e.depth.Get() : nullptr;  // (no terms: no depth, never an assumed near plane)
    out.reactive = e.maskHanded ? e.reactive.Get() : nullptr;
    out.sizeChanged = e.sizeChanged;
    out.width = e.w, out.height = e.h;
    out.depthTerms[0] = termsKnown ? terms[0] : 0.0;
    out.depthTerms[1] = termsKnown ? terms[1] : 0.0;
    out.jitter[0] = shift[0] * e.density[0];  // (focus views: the eye's pixels times the density)
    out.jitter[1] = shift[1] * e.density[1];
    if (focusView) out.jitter[0] += e.coreShift[0], out.jitter[1] += e.coreShift[1];  // (focus quality's shift)
    out.reactiveBits = e.reactiveBits;
    out.frameTimeMs = focusView ? 0.0f : e.frameMs;
    out.fresh = why == kFgFresh;
    out.why = why;
    fgHandedSeq[view][index] = e.tag.seq;
    if (out.fresh) v.handedSeq = e.tag.seq;
    ++fg.handed[view], ++fg.secHanded[focusView ? 1 : 0];
    if (out.fresh) ++fg.freshN[view], ++fg.secFresh[focusView ? 1 : 0];
    if (!v.said) {
        v.said = true;
        static const char* kNames[3] = {"depth", "vectors", "reactive mask"};
        std::string sources;
        for (int i = 0; i < 3; ++i) {
            char t[160];
            if (focusView && i == 2) break;
            std::snprintf(t, sizeof(t), "%s%s fmt %d at %u,%u -> ours fmt %d", sources.empty() ? "" : "; ", kNames[i],
                          e.formats[i], e.base[i][0], e.base[i][1], e.oursFormats[i]);
            if (i < 2 || e.formats[2]) sources += t;
        }
        if (e.scaled) {
            char t[120];
            std::snprintf(t, sizeof(t), "; vectors x %g,%g into render px (the game's FSR told scale)", e.scale[0],
                          e.scale[1]);
            sources += t;
        }
        logf(
            "d3d12 multiview: framegen: view %d (%s %d) first hand-over: %s %ux%u (%s%s); %s; states "
            "NON_PIXEL_SHADER_RESOURCE; jitter: drawn - plain projection %.4f,%.4f eye px, the drawn offsets' content "
            "shift %.4f,%.4f eye px%s x density %.3f,%.3f -> %.4f,%.4f texels; depth %s = %.6g + %.6g / distance "
            "(residual %.2g); reactiveBits 0x%x; head motion left in; %s (%s; entry frame %llu, image frame %llu)",
            view, focusView ? "focus view" : "eye", eye,
            focusView ? "focus_aa's vectors (RG16F, focus px, the box's move in) and depth"
                      : "the game's upscaler inputs (its packed vectors: camera and objects)",
            e.w, e.h, sources.c_str(), e.depthStaged ? "; the depth-stencil depth copied whole into a stage first" : "",
            e.reactive ? "a reactive mask" : (std::string("no reactive mask: ") + e.reactiveWhy).c_str(), drawnPlain[0],
            drawnPlain[1], shift[0], shift[1], shiftKnown ? "" : " (NOT known yet: 0)", e.density[0], e.density[1],
            out.jitter[0], out.jitter[1], termsKnown ? "handed" : "NOT handed (terms not known)", out.depthTerms[0],
            out.depthTerms[1], residual, static_cast<unsigned>(out.reactiveBits), out.fresh ? "fresh" : "NOT fresh",
            fg_why_name(why), static_cast<unsigned long long>(e.tag.frame),
            static_cast<unsigned long long>(fg.imageFrame));
    }
    return true;
}

FramegenCaps framegen_caps() {
    FramegenCaps c;
    if (!framegen_on()) return c;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    std::lock_guard<std::mutex> lock(fg.lock);
    const auto recent = [&](int view) {
        return fg.views[view].lastMade && fg.views[view].lastMade + kFgRecentFrames >= now;
    };
    c.vectors = recent(0) && recent(1);
    {
        std::lock_guard<std::mutex> p(proj.seqLock);
        c.depth = c.vectors && proj.termsKnown[0] && proj.termsKnown[1];
    }
    c.focusVectors = c.vectors && recent(2) && recent(3);
    return c;
}

void set_framegen_for_tests(bool on) {
    opts.framegen = on;
}

FramegenCounts framegen_counts() {
    FramegenCounts c;
    std::lock_guard<std::mutex> lock(fg.lock);
    c.eyeCopies = fg.eyeCopies, c.focusCopies = fg.focusCopies;
    c.refusedState = fg.refusedState, c.refusedOther = fg.refusedOther;
    for (int i = 0; i < 4; ++i) c.handed[i] = fg.handed[i], c.fresh[i] = fg.freshN[i];
    c.ownScopes = ownScopes.load(), c.ownExecutes = ownExecutes.load(), c.ownRoots = ownRoots.load();
    c.ownLists = ownLists.load(), c.ownHeaps = ownHeaps.load();
    return c;
}

bool framegen_entry_for_tests(int view, FramegenView& out) {
    out = FramegenView{};
    if (view < 0 || view > 3) return false;
    std::lock_guard<std::mutex> lock(fg.lock);
    const FgView& v = fg.views[view];
    int newest = -1;
    for (int i = 0; i < kFgRing; ++i)
        if (v.ring[i].tag.made && (newest < 0 || v.ring[i].tag.seq > v.ring[newest].tag.seq)) newest = i;
    if (newest < 0) return false;
    const FgEntry& e = v.ring[newest];
    out.motion = e.motion.Get(), out.depth = e.depth.Get(), out.reactive = e.reactive.Get();
    out.width = e.w, out.height = e.h;
    out.reactiveBits = e.reactiveBits;
    out.frameTimeMs = e.frameMs;
    return true;
}

const void* framegen_scale_device_for_tests() {
    std::lock_guard<std::mutex> lock(fg.lock);
    return fg.scalePass.ready ? fg.scalePass.device : nullptr;
}
void framegen_session_for_tests(ID3D12Device* d) {
    fg_session(d);
}

FgLeaseResult framegen_lease(ID3D12Resource* resource, ID3D12Fence* fence, uint64_t value, uint64_t* frame) {
    if (!resource || !fence) return FgLeaseResult::NotRing;
    std::lock_guard<std::mutex> lock(fg.lock);
    std::erase_if(fgLeases, [](const FgLease& l) { return l.done(); });
    const auto reader = std::find_if(fgLeases.begin(), fgLeases.end(), [&](const FgLease& l) {
        return l.resource.Get() == resource && l.fence.Get() == fence;
    });
    // The old texture may no longer be in the ring. Its outstanding readers still own it.
    if (value != kFgLeaseHeld && reader != fgLeases.end()) {
        if (reader->held) --reader->held;
        reader->value = std::max(value, reader->value);
        if (reader->done()) fgLeases.erase(reader);
        ++fgLeaseCounts.leases;
        return FgLeaseResult::Leased;
    }
    int view = -1, entry = -1;
    for (int i = 0; i < 4 && view < 0; ++i)
        for (int k = 0; k < kFgRing; ++k) {
            const FgEntry& e = fg.views[i].ring[k];
            if (resource == e.motion.Get() || resource == e.depth.Get() || (e.reactive && resource == e.reactive.Get()))
                view = i, entry = k;
        }
    if (view < 0) return FgLeaseResult::NotRing;
    const FgEntry& e = fg.views[view].ring[entry];
    if (value == kFgLeaseHeld && fgLeaseSeqCheck && (!e.tag.made || fgHandedSeq[view][entry] != e.tag.seq)) {
        ++fgLeaseCounts.rewritten;
        return FgLeaseResult::Rewritten;
    }
    ++fgLeaseCounts.leases;
    if (frame) *frame = e.tag.frame;
    if (value == kFgLeaseHeld) {
        if (reader == fgLeases.end())
            fgLeases.push_back({resource, fence, 1, 0});
        else
            ++reader->held;
    } else if (value) {
        fgLeases.push_back({resource, fence, 0, value});
    }
    return FgLeaseResult::Leased;
}

void framegen_leases_end() {
    std::lock_guard<std::mutex> lock(fg.lock);
    std::erase_if(fgLeases, [](const FgLease& l) { return l.done(); });
}

FgLeaseCounts framegen_lease_counts() {
    std::lock_guard<std::mutex> lock(fg.lock);
    return fgLeaseCounts;
}

void framegen_ring_for_tests(int view, ID3D12Device* on, int next) {
    if (view < 0 || view > 3) return;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgView& v = fg.views[view];
    v = FgView{};
    std::memset(fgHandedSeq[view], 0, sizeof(fgHandedSeq[view]));
    if (!on) return;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = d.Height = 8;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    for (int i = 0; i < kFgRing; ++i) {
        FgEntry& e = v.ring[i];
        d.Format = DXGI_FORMAT_R16G16_FLOAT;
        on->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                        nullptr, IID_PPV_ARGS(&e.motion));
        d.Format = DXGI_FORMAT_R32_FLOAT;
        on->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                        nullptr, IID_PPV_ARGS(&e.depth));
        e.w = e.h = 8;
        e.tag.made = true;
        e.tag.seq = ++v.seq;
        e.tag.frame = 100 + static_cast<uint64_t>(i);  // (each entry its own multiview frame: the lease reports it)
    }
    v.next = next % kFgRing;
}

int framegen_copy_for_tests(int view) {
    if (view < 0 || view > 3) return -1;
    std::lock_guard<std::mutex> lock(fg.lock);
    FgView& v = fg.views[view];
    const int at = fg_entry_for_copy(v);
    if (at < 0) return -1;
    v.ring[at].tag.seq = ++v.seq;
    v.ring[at].tag.made = true;
    v.next = (at + 1) % kFgRing;
    return at;
}

void set_lease_check_for_tests(bool on) {
    std::lock_guard<std::mutex> lock(fg.lock);
    fgLeaseSeqCheck = on;
}

uint64_t framegen_image_frame() {
    std::lock_guard<std::mutex> lock(fg.lock);
    return fg.imageFrame;
}

}  // namespace simqvfr::mv12
