// The NGX focus DLSS (src/probe/focus_ngx/): frame generation's inputs, each view's vectors, depth, reactive mask
// and glass inputs copied after its DLSS evaluation into a ring of textures of ours, timed on the game's own list.

#include "../focus_ngx.h"
#include "state.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <string>
#include <vector>

#include "../../log.h"
#include "../framegen_copy.h"

#if defined(SIM_QVFR_NGX)

namespace simqvfr::focus_ngx {

namespace {

constexpr int eye_watch(int eye, int slot) { return eye == 1 ? kWatchEye1 + slot : slot; }
// Subresource 0's alone (a texture with mips whose other mips may rest in other states: ACE's opaqueSceneBlur).
void transition0(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = {r, 0, a, b};
    l->ResourceBarrier(1, &x);
}

// Frame generation's copies of an eye's vectors and depth (focus_ngx.h FramegenCopy): kFgRing per eye, used in turn.
constexpr int kFgRing = 3;
struct FgSlot {
    ID3D12Resource *motion = nullptr, *depth = nullptr, *reactive = nullptr;  // (a reference held)
    ID3D12Resource *opaque = nullptr, *composed = nullptr;                   // the glass inputs (a reference held)
    D3D12_RESOURCE_DESC motionFrom{}, depthFrom{}, reactiveFrom{};  // the game's textures' descriptions they were made for
    D3D12_RESOURCE_DESC opaqueFrom{}, composedFrom{};
    unsigned w = 0, h = 0;
    FramegenCopy copy;
};
FgSlot fgRing[4][kFgRing];  // views 0-1 the eyes, 2-3 their focus views; under `lock`
int fgNext[4] = {}, fgLatest[4] = {-1, -1, -1, -1};
std::vector<OldCopy> fgOld;  // replaced: released 64 evaluations later (under `lock`)
std::atomic<uint64_t> fgMade{0}, fgFocusMade{0};
std::atomic<int> fgLogged{0}, fgTexturesMade{0}, fgFocusLogged{0};
std::atomic<uint64_t> fgReactiveMade{0};  // eyes copied with the game's bias mask (the reactive mask)
std::atomic<uint64_t> fgGlassMade{0};     // views copied with the glass inputs (FramegenGlass)
std::atomic<bool> fgGlass{false};          // the glass inputs copied at all (set_framegen_glass)
constexpr const char* kGlassNotAsked = "not asked (ace_framegen_mask without glass and framegen_glass_mode 0: the copies "
                                       "skipped)";
ID3D12Resource* fgOpaque = nullptr;       // the game's opaque scene (set_framegen_opaque; a reference held; under `lock`)
// The focus views' depth-stencil depth copied whole first (framegen_copy.h framegen_copy_way); under `lock`.
struct FgStage {
    ID3D12Resource* ours = nullptr;  // (a reference held)
    D3D12_RESOURCE_DESC from{};
    unsigned w = 0, h = 0;
} fgStage;

// Frame generation's copies timed on the game's own list (the 'ace framegen cost' line, ace-framegen-trim1): a timestamp
// before and after each call's copies, resolved on that list into a readback ring, read when its slot comes round again
// (kStampRing calls on: long done on the GPU), summed by kind and logged every kStampLogMs. The layer's 'framegen cost'
// line has the slot's own work (the warp, on the game's queue through D3D11On12).
constexpr UINT kStampRing = 64;  // pairs of timestamps
constexpr ULONGLONG kStampLogMs = 30000;
enum StampKind { kStampNone, kStampEyes, kStampFocus, kStampKinds };
struct FgStamps {
    ID3D12QueryHeap* heap = nullptr;   // (references held for the process)
    ID3D12Resource* readback = nullptr;
    UINT64 frequency = 0;
    bool failed = false;
    int kind[kStampRing] = {};
    UINT next = 0;
    double sumMs[kStampKinds] = {};
    uint64_t count[kStampKinds] = {};
    ULONGLONG since = 0;
} fgStamps;
SRWLOCK fgStampLock = SRWLOCK_INIT;

// The heap, its readback and the queue's timestamp frequency (a direct queue of our own asked once, let go), made at the
// first copy. False: not to be had (logged once; the copies run untimed).
bool stamps_ready(ID3D12GraphicsCommandList* l) {
    FgStamps& s = fgStamps;
    if (s.heap)
        return true;
    if (s.failed)
        return false;
    s.failed = true;
    ID3D12Device* device = nullptr;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return false;
    D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kStampRing * 2, 0};
    D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kStampRing * 2 * sizeof(UINT64);
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ID3D12CommandQueue* queue = nullptr;
    const bool ok = SUCCEEDED(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&s.heap))) &&
                    SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                              nullptr, IID_PPV_ARGS(&s.readback))) &&
                    SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
                    SUCCEEDED(queue->GetTimestampFrequency(&s.frequency)) && s.frequency;
    if (queue)
        queue->Release();
    device->Release();
    if (!ok) {
        if (s.heap)
            s.heap->Release();
        if (s.readback)
            s.readback->Release();
        s.heap = nullptr;
        s.readback = nullptr;
        log_line("ace framegen cost: the copies' timestamps couldn't be made: no 'ace framegen cost' line");
        return false;
    }
    s.failed = false;
    s.since = GetTickCount64();
    return true;
}

// Slot `i`'s pair read back (its timestamps long done) into the sums. Under fgStampLock.
void stamps_take(UINT i) {
    FgStamps& s = fgStamps;
    if (s.kind[i] == kStampNone)
        return;
    const D3D12_RANGE range{i * 2 * sizeof(UINT64), (i * 2 + 2) * sizeof(UINT64)};
    void* p = nullptr;
    if (SUCCEEDED(s.readback->Map(0, &range, &p)) && p) {
        const auto* t = reinterpret_cast<const UINT64*>(static_cast<const std::byte*>(p) + range.Begin);
        if (t[1] >= t[0] && t[0]) {
            s.sumMs[s.kind[i]] += static_cast<double>(t[1] - t[0]) * 1000.0 / static_cast<double>(s.frequency);
            ++s.count[s.kind[i]];
        }
        const D3D12_RANGE none{0, 0};
        s.readback->Unmap(0, &none);
    }
    s.kind[i] = kStampNone;
}

// The line every kStampLogMs. Under fgStampLock.
void stamps_log() {
    FgStamps& s = fgStamps;
    const ULONGLONG now = GetTickCount64();
    if (now - s.since < kStampLogMs || (!s.count[kStampEyes] && !s.count[kStampFocus]))
        return;
    const auto per = [&s](int k) { return s.count[k] ? s.sumMs[k] / static_cast<double>(s.count[k]) : 0.0; };
    logf("ace framegen cost: GPU on the game's own list over the last %.0f s: the eyes' copies after the game's DLSS %.3f "
         "ms a call (%llu calls, one per eye a frame: vectors, depth, the bias mask, the glass inputs when asked), the "
         "focus views' copies after our focus DLSS %.3f ms a call (%llu calls, one a frame: both views' vectors, the "
         "depth-stencil twin whole into a stage then its two halves, the glass inputs when asked): about %.3f ms a real "
         "frame (inside the game's GPU time, not the layer's 'framegen cost')",
         static_cast<double>(now - s.since) / 1000.0, per(kStampEyes), static_cast<unsigned long long>(s.count[kStampEyes]),
         per(kStampFocus), static_cast<unsigned long long>(s.count[kStampFocus]), 2 * per(kStampEyes) + per(kStampFocus));
    for (int k = 0; k < kStampKinds; ++k)
        s.sumMs[k] = 0, s.count[k] = 0;
    s.since = now;
}

// The copies' start on `l` (their kind): the pair's slot, or -1 (not timed).
int stamp_begin(ID3D12GraphicsCommandList* l, StampKind kind) {
    AcquireSRWLockExclusive(&fgStampLock);
    int slot = -1;
    if (stamps_ready(l)) {
        FgStamps& s = fgStamps;
        const UINT i = s.next;
        stamps_take(i);  // its last pair, kStampRing calls ago
        stamps_log();
        l->EndQuery(s.heap, D3D12_QUERY_TYPE_TIMESTAMP, i * 2);
        s.kind[i] = kind;
        s.next = (i + 1) % kStampRing;
        slot = static_cast<int>(i);
    }
    ReleaseSRWLockExclusive(&fgStampLock);
    return slot;
}

// The copies' end on `l`, the pair resolved into the readback.
void stamp_end(ID3D12GraphicsCommandList* l, int slot) {
    if (slot < 0)
        return;
    const UINT i = static_cast<UINT>(slot);
    l->EndQuery(fgStamps.heap, D3D12_QUERY_TYPE_TIMESTAMP, i * 2 + 1);
    l->ResolveQueryData(fgStamps.heap, D3D12_QUERY_TYPE_TIMESTAMP, i * 2, 2, fgStamps.readback, i * 2 * sizeof(UINT64));
}

// The replaced textures whose 64 evaluations have passed, released. Under `lock`.
void fg_release_due(uint64_t now) {
    for (size_t i = 0; i < fgOld.size();)
        if (now >= fgOld[i].due) {
            fgOld[i].ours->Release();
            fgOld[i] = fgOld.back();
            fgOld.pop_back();
        } else {
            ++i;
        }
}

// Ours for the game's `from` at w x h (made again when that changes; the one before retired). Under `lock`. Its format
// framegen_copy_format's (a typeless source as the plain format), or with `sourceFormat` the source's own (a stage).
ID3D12Resource* fg_texture(ID3D12Resource*& ours, D3D12_RESOURCE_DESC& madeFor, ID3D12Resource* from, unsigned w, unsigned h,
                           unsigned& slotW, unsigned& slotH, bool sourceFormat = false) {
    const D3D12_RESOURCE_DESC d = from->GetDesc();
    if (ours && slotW == w && slotH == h && same_desc(madeFor, d))
        return ours;
    if (ours)
        fgOld.push_back({ours, evaluations.load() + 64});
    ours = nullptr;
    ID3D12Device* device = nullptr;
    if (FAILED(from->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return nullptr;
    D3D12_RESOURCE_DESC mine = d;
    mine.Width = w;
    mine.Height = h;
    mine.MipLevels = 1;
    mine.DepthOrArraySize = 1;
    if (!sourceFormat && framegen_copy_format(d.Format) != DXGI_FORMAT_UNKNOWN)
        mine.Format = framegen_copy_format(d.Format);
    mine.Flags = d.Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    mine.Alignment = 0;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &mine, kFramegenState, nullptr,
                                                       IID_PPV_ARGS(&ours));
    device->Release();
    if (FAILED(hr)) {
        ours = nullptr;
        logf("ace framegen: a texture of ours for %s %ux%u couldn't be made (0x%08x)", name_of(from).c_str(), w, h,
             static_cast<unsigned>(hr));
        return nullptr;
    }
    madeFor = d;
    const int n = fgTexturesMade.fetch_add(1) + 1;
    if (n <= 12 || n % 100 == 0)
        logf("ace framegen: texture made for %s %ux%u (format %d; %d so far)", name_of(from).c_str(), w, h,
             static_cast<int>(d.Format), n);
    return ours;
}

}  // namespace

namespace focus_ngx_impl {

// After the game's DLSS evaluation `e` of eye `eye`, on its list `l`: its vectors and depth copied into the eye's next
// slot of ours (the region the eye is drawn in), the game's textures put back in the states it left them in.
void framegen_after(ID3D12GraphicsCommandList* l, const EyeEval& e, int eye) {
    if (!fgCopies.load(std::memory_order_relaxed) || fgPaused.load(std::memory_order_relaxed) || !l || !e.motion ||
        eye < 0 || eye > 1)
        return;
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            logf("ace framegen: the game's DLSS evaluation on a list of type %d (not direct): no copies for frame "
                 "generation", static_cast<int>(l->GetType()));
        return;
    }
    // The region the eye is drawn in: its render size, or with the live periphery its top-left part (as NGX was given).
    unsigned w = e.renderW, h = e.renderH, mb[2] = {e.motionBase[0], e.motionBase[1]}, db[2] = {e.depthBase[0], e.depthBase[1]};
    if (const uint64_t live = eyeLiveState.load(std::memory_order_relaxed)) {
        const double fx = static_cast<double>(live & 0xffff) / static_cast<double>((live >> 32) & 0xffff);
        const double fy = static_cast<double>((live >> 16) & 0xffff) / static_cast<double>(live >> 48);
        const auto X = [fx](unsigned v) { return static_cast<unsigned>(std::lround(v * fx)); };
        const auto Y = [fy](unsigned v) { return static_cast<unsigned>(std::lround(v * fy)); };
        w = X(w), h = Y(h), mb[0] = X(mb[0]), mb[1] = Y(mb[1]), db[0] = X(db[0]), db[1] = Y(db[1]);
    }
    if (!w || !h)
        return;
    const D3D12_RESOURCE_DESC md = e.motion->GetDesc();
    const bool depthOk = e.depth && e.depth->GetDesc().SampleDesc.Count == 1 &&
                         !(e.depth->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (md.SampleDesc.Count != 1)
        return;
    // The states the game left its textures in (its last transitions): not assumed; skipped until seen.
    const int ms = watched_state(eye_watch(eye, 1), e.motion);
    const int ds = depthOk ? watched_state(eye_watch(eye, 2), e.depth) : 0;
    if (ms < 0 || ds < 0) {
        static std::atomic<int> waited{0};
        const int waits = waited.fetch_add(1);
        if (waits < 2)
            log_line("ace framegen: waiting for the game's transitions of its vectors and depth (states not seen yet)");
        else if (waits == 1800)
            logf("ace framegen: still waiting after %d evaluations: eye %d's vectors %s state %d, depth %s state %d (-1: no "
                 "transition of it seen): no copies, so frame generation shows frame N again",
                 waits, eye, e.motionName.c_str(), ms, e.depthName.c_str(), ds);
        return;
    }
    // The reactive mask: the game's bias mask (NGX's "bias current colour"), its eye's part as the vectors' (the same
    // region, from its own base), single-sample, a format the warp reads, its state seen. Else none this frame (why kept).
    const char* reactiveWhy = "";
    unsigned rb[2] = {e.biasBase[0], e.biasBase[1]};
    D3D12_RESOURCE_DESC bd{};
    int bs = -1;
    if (!e.bias) {
        reactiveWhy = "the game's evaluation has no bias mask";
    } else {
        bd = e.bias->GetDesc();
        if (const uint64_t live = eyeLiveState.load(std::memory_order_relaxed)) {  // the live periphery's region
            const double fx = static_cast<double>(live & 0xffff) / static_cast<double>((live >> 32) & 0xffff);
            const double fy = static_cast<double>((live >> 16) & 0xffff) / static_cast<double>(live >> 48);
            rb[0] = static_cast<unsigned>(std::lround(rb[0] * fx));
            rb[1] = static_cast<unsigned>(std::lround(rb[1] * fy));
        }
        if (framegen_copy_way((bd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0, bd.SampleDesc.Count, bd.Format) !=
            FramegenCopyWay::direct)
            reactiveWhy = "the bias mask can't be copied in part (multisampled, depth-stencil or a format not read)";
        else if (rb[0] + w > bd.Width || rb[1] + h > bd.Height)
            reactiveWhy = "the eye's region is past the bias mask";
        else if ((bs = watched_state(eye_watch(eye, 4), e.bias)) < 0)
            reactiveWhy = "the bias mask's state not seen yet";
    }
    // The glass inputs (FramegenGlass): the opaque scene (the game's refraction source, mip 0) and the colour the game's
    // DLSS is given, the eye's region of each (the colour's base; the opaque scene's the same where it is as large).
    const char* glassWhy = "";
    unsigned gb[2] = {e.colorBase[0], e.colorBase[1]};
    double liveFx = 1;  // the live periphery's share of the eye's width (1: off)
    if (const uint64_t live = eyeLiveState.load(std::memory_order_relaxed)) {  // the live periphery's region
        const double fx = static_cast<double>(live & 0xffff) / static_cast<double>((live >> 32) & 0xffff);
        const double fy = static_cast<double>((live >> 16) & 0xffff) / static_cast<double>(live >> 48);
        gb[0] = static_cast<unsigned>(std::lround(gb[0] * fx));
        gb[1] = static_cast<unsigned>(std::lround(gb[1] * fy));
        liveFx = fx;
    }
    // The opaque scene's region: the colour's, or (ACE 0.10: the colour a per-view texture, one eye wide, the opaque
    // scene still both eyes side by side) the eye's half of it.
    unsigned ob[2] = {gb[0], gb[1]};
    bool perViewColour = false;  // (set below)
    const bool glassAsked = fgGlass.load(std::memory_order_relaxed);
    AcquireSRWLockShared(&lock);
    ID3D12Resource* opaque = glassAsked ? fgOpaque : nullptr;
    if (opaque)
        opaque->AddRef();  // (released below)
    ReleaseSRWLockShared(&lock);
    D3D12_RESOURCE_DESC od{}, cd{};
    int os = -1, cs = -1;
    const auto readableState = [](int st) {
        return st >= 0 && (st & (D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) != 0;
    };
    if (!glassAsked) {
        glassWhy = kGlassNotAsked;
    } else if (!opaque) {
        glassWhy = "the game's opaque scene (opaqueSceneBlur) not found by the replay yet";
    } else if (!e.color) {
        glassWhy = "the game's evaluation has no colour";
    } else {
        od = opaque->GetDesc();
        cd = e.color->GetDesc();
        if (od.SampleDesc.Count != 1 || cd.SampleDesc.Count != 1 ||
            (od.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || (cd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
            glassWhy = "the opaque scene or the colour is multisampled or depth-stencil";
        else if ((od.Width != cd.Width || od.Height != cd.Height) &&
                 !(perViewColour = od.Width == 2 * cd.Width && od.Height == cd.Height && gb[0] == 0))
            glassWhy = "the opaque scene and the colour differ in size (their eye regions not known to match)";
        else if ((perViewColour &&
                  (ob[0] = static_cast<unsigned>(eye) *
                           static_cast<unsigned>(std::lround(static_cast<double>(cd.Width) * liveFx))) + w > od.Width) ||
                 gb[0] + w > cd.Width || gb[1] + h > cd.Height)
            glassWhy = "the eye's region is past the colour";
        else if ((cs = watched_state(eye_watch(eye, 0), e.color)) < 0)
            glassWhy = "the colour's state not seen yet";
        else if ((os = watched_state(kWatchOpaque, opaque)) < 0)
            glassWhy = "the opaque scene's state not seen yet";
        else if (!readableState(cs) || !readableState(os))
            glassWhy = "the colour's or the opaque scene's last transition isn't to a readable state (not read as it is)";
    }
    AcquireSRWLockExclusive(&lock);
    const uint64_t now = evaluations.load();
    fg_release_due(now);
    const int index = fgNext[eye];
    FgSlot& s = fgRing[eye][index];
    unsigned mw = s.w, mh = s.h, dw = s.w, dh = s.h;
    ID3D12Resource* m = fg_texture(s.motion, s.motionFrom, e.motion, w, h, mw, mh);
    ID3D12Resource* d = depthOk && m ? fg_texture(s.depth, s.depthFrom, e.depth, w, h, dw, dh) : nullptr;
    if (!depthOk && s.depth) {  // no depth any more: ours retired
        fgOld.push_back({s.depth, now + 64});
        s.depth = nullptr;
    }
    unsigned rw = s.w, rh = s.h;
    ID3D12Resource* r = !*reactiveWhy && m ? fg_texture(s.reactive, s.reactiveFrom, e.bias, w, h, rw, rh) : nullptr;
    if (!*reactiveWhy && m && !r)
        reactiveWhy = "a texture of ours for it couldn't be made";
    ID3D12Resource *go = nullptr, *gc = nullptr;
    if (!*glassWhy && m) {
        unsigned ow = s.w, oh = s.h, cw = s.w, ch = s.h;
        go = fg_texture(s.opaque, s.opaqueFrom, opaque, w, h, ow, oh);
        gc = go ? fg_texture(s.composed, s.composedFrom, e.color, w, h, cw, ch) : nullptr;
        if (!go || !gc) {
            go = gc = nullptr;
            glassWhy = "a texture of ours for them couldn't be made";
        }
    }
    s.w = w;
    s.h = h;
    ReleaseSRWLockExclusive(&lock);
    if (!m) {
        if (opaque)
            opaque->Release();
        return;
    }
    const struct {
        ID3D12Resource *game, *ours;
        const unsigned* base;
        int state;
    } copies[5] = {{e.motion, m, mb, ms}, {e.depth, d, db, ds}, {e.bias, r, rb, bs}, {opaque, go, ob, os},
                   {e.color, gc, gb, cs}};
    const int stamp = stamp_begin(l, kStampEyes);  // (the 'ace framegen cost' line)
    for (const auto& c : copies) {
        if (!c.ours)
            continue;
        const auto was = static_cast<D3D12_RESOURCE_STATES>(c.state);
        const bool readable = (was & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
        const auto move = c.game == opaque ? transition0 : transition;  // the opaque scene: its mip 0 alone
        if (!readable)
            move(l, c.game, was, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(l, c.ours, kFramegenState, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(l, c.ours, 0, 0, c.game, c.base[0], c.base[1], w, h);
        transition(l, c.ours, D3D12_RESOURCE_STATE_COPY_DEST, kFramegenState);
        if (!readable)
            move(l, c.game, D3D12_RESOURCE_STATE_COPY_SOURCE, was);
    }
    stamp_end(l, stamp);
    AcquireSRWLockExclusive(&lock);
    FramegenCopy& c = s.copy;
    c.sequence = e.sequence;
    c.motion = m;
    c.depth = d;
    c.width = w;
    c.height = h;
    std::memcpy(c.motionBase, mb, sizeof(c.motionBase));
    std::memcpy(c.depthBase, db, sizeof(c.depthBase));
    std::memcpy(c.jitter, e.jitter, sizeof(c.jitter));
    std::memcpy(c.motionScale, e.motionScale, sizeof(c.motionScale));
    c.frameTime = e.frameTime;
    c.motionName = e.motionName;
    c.depthName = e.depthName;
    c.depthStaged = false;
    c.motionSamples = md.SampleDesc.Count;
    c.motionFormat = static_cast<int>(md.Format);
    c.depthSamples = e.depth ? e.depth->GetDesc().SampleDesc.Count : 0;
    c.depthFormat = e.depth ? static_cast<int>(e.depth->GetDesc().Format) : 0;
    c.reactive = FramegenReactive{};
    c.reactive.texture = r;
    std::memcpy(c.reactive.base, rb, sizeof(rb));
    c.reactive.name = e.biasName;
    c.reactive.format = e.bias ? static_cast<int>(bd.Format) : 0;
    c.reactive.sourceW = e.bias ? static_cast<unsigned>(bd.Width) : 0;
    c.reactive.sourceH = e.bias ? bd.Height : 0;
    c.reactive.why = reactiveWhy;
    c.glass = FramegenGlass{};
    c.glass.opaque = go;
    c.glass.composed = gc;
    std::memcpy(c.glass.base, gb, sizeof(gb));
    c.glass.opaqueName = opaque ? name_of(opaque) : "";
    c.glass.composedName = e.colorName;
    c.glass.opaqueFormat = static_cast<int>(od.Format);
    c.glass.composedFormat = static_cast<int>(cd.Format);
    c.glass.opaqueState = os;
    c.glass.composedState = cs;
    c.glass.opaqueW = static_cast<unsigned>(od.Width), c.glass.opaqueH = od.Height;
    c.glass.composedW = static_cast<unsigned>(cd.Width), c.glass.composedH = cd.Height;
    c.glass.why = glassWhy;
    fgLatest[eye] = index;
    fgNext[eye] = (index + 1) % kFgRing;
    ReleaseSRWLockExclusive(&lock);
    if (opaque)
        opaque->Release();
    fgMade.fetch_add(1, std::memory_order_relaxed);
    if (r)
        fgReactiveMade.fetch_add(1, std::memory_order_relaxed);
    if (go)
        fgGlassMade.fetch_add(1, std::memory_order_relaxed);
    // The glass inputs: their first copy per eye, and going or coming back (ten times a session), with why.
    static std::atomic<int> glassLogged{0}, glassHad{-1}, glassChanges{0};
    if (go && glassLogged.fetch_add(1) < 2)
        logf("ace framegen: eye %d's glass inputs copied after the game's DLSS: the opaque scene %s (format %d, %llux%u, "
             "its last transition to 0x%x, mip 0) and the colour DLSS is given %s (format %d, %llux%u, 0x%x), both from "
             "%u,%u, %ux%u into ours at 0,0: the core's glass mask is their difference",
             eye, name_of(opaque).c_str(), static_cast<int>(od.Format), static_cast<unsigned long long>(od.Width),
             od.Height, static_cast<unsigned>(os), e.colorName.c_str(), static_cast<int>(cd.Format),
             static_cast<unsigned long long>(cd.Width), cd.Height, static_cast<unsigned>(cs), gb[0], gb[1], w, h);
    if (const int before = glassHad.exchange(go ? 1 : 0); before != (go ? 1 : 0) && glassChanges.fetch_add(1) < 10)
        logf("ace framegen: eye %d's glass inputs %s%s (eyes copied so far %llu, with them %llu)", eye,
             go ? "copied" : "NONE: ", go ? "" : glassWhy, static_cast<unsigned long long>(fgMade.load()),
             static_cast<unsigned long long>(fgGlassMade.load()));
    if (fgLogged.fetch_add(1) < 2)
        logf("ace framegen: eye %d's vectors (%s, states 0x%x) and depth (%s, 0x%x) copied after the game's DLSS: %ux%u from "
             "%u,%u / %u,%u into ours at 0,0 (resting in 0x%x); the reactive mask: %s %s (format %d, %ux%u, state 0x%x) "
             "from %u,%u%s%s",
             eye, e.motionName.c_str(), ms, d ? e.depthName.c_str() : "not copied", ds, w, h, mb[0], mb[1], db[0], db[1],
             static_cast<unsigned>(kFramegenState), r ? "the game's bias mask" : "NONE", e.bias ? e.biasName.c_str() : "",
             e.bias ? static_cast<int>(bd.Format) : 0, e.bias ? static_cast<unsigned>(bd.Width) : 0u, e.bias ? bd.Height : 0u,
             bs, rb[0], rb[1], *reactiveWhy ? ": " : "", reactiveWhy);
    // The bias mask going or coming back with the vectors, logged (ten times a session).
    static std::atomic<int> reactiveHad{-1}, reactiveChanges{0};
    const int has = r ? 1 : 0;
    if (const int before = reactiveHad.exchange(has); before >= 0 && before != has && reactiveChanges.fetch_add(1) < 10)
        logf("ace framegen: eye %d's reactive mask %s%s (eyes copied so far %llu, with the mask %llu)", eye,
             r ? "back: the game's bias mask " : "gone: ", r ? e.biasName.c_str() : reactiveWhy,
             static_cast<unsigned long long>(fgMade.load()), static_cast<unsigned long long>(fgReactiveMade.load()));
}

}  // namespace focus_ngx_impl

// Frame generation's focus views (focus_ngx.h FocusSource): both focus eyes' vectors and depth copied into views 2-3's
// next slots of ours, the sources put back in their states.
void framegen_focus_after(ID3D12GraphicsCommandList* l, const FocusSource& f) {
    if (!fgCopies.load(std::memory_order_relaxed) || fgPaused.load(std::memory_order_relaxed) || !l || !f.motion ||
        !f.width || !f.height)
        return;
    const auto once = [](std::atomic<bool>& said, const char* line) {
        if (!said.exchange(true))
            log_line(line);
    };
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        static std::atomic<bool> said{false};
        once(said, "ace framegen: focus: our focus DLSS on a list that isn't direct: no focus vectors");
        return;
    }
    const D3D12_RESOURCE_DESC md = f.motion->GetDesc();
    if (framegen_copy_way((md.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0, md.SampleDesc.Count, md.Format) !=
        FramegenCopyWay::direct) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            logf("ace framegen: focus: the focus vectors (%s) can't be copied in part (%u samples, format %d): no focus "
                 "vectors (the periphery's in the box)",
                 f.motionName.c_str(), md.SampleDesc.Count, static_cast<int>(md.Format));
        return;
    }
    const D3D12_RESOURCE_DESC dd = f.depth ? f.depth->GetDesc() : D3D12_RESOURCE_DESC{};
    const FramegenCopyWay depthWay =
        f.depth ? framegen_copy_way((dd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0, dd.SampleDesc.Count, dd.Format)
                : FramegenCopyWay::none;
    if (f.depth && depthWay == FramegenCopyWay::none) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            logf("ace framegen: focus: the focus depth (%s) can't be copied (%u samples, format %d): focus vectors "
                 "without depth",
                 f.depthName.c_str(), dd.SampleDesc.Count, static_cast<int>(dd.Format));
    }
    const unsigned w = f.width, h = f.height;
    for (int e = 0; e < 2; ++e)
        if (f.base[e][0] + w > md.Width || f.base[e][1] + h > md.Height ||
            (depthWay != FramegenCopyWay::none && (f.base[e][0] + w > dd.Width || f.base[e][1] + h > dd.Height))) {
            static std::atomic<bool> said{false};
            if (!said.exchange(true))
                logf("ace framegen: focus: eye %d's %ux%u at %u,%u is past the sources (%llux%u, %llux%u): no focus "
                     "vectors",
                     e, w, h, f.base[e][0], f.base[e][1], static_cast<unsigned long long>(md.Width), md.Height,
                     static_cast<unsigned long long>(dd.Width), dd.Height);
            return;
        }
    ID3D12Resource *m[2] = {}, *d[2] = {}, *stage = nullptr;
    int index[2] = {};
    AcquireSRWLockExclusive(&lock);
    const uint64_t now = evaluations.load();
    fg_release_due(now);
    if (depthWay == FramegenCopyWay::staged) {
        stage = fg_texture(fgStage.ours, fgStage.from, f.depth, static_cast<unsigned>(dd.Width), dd.Height, fgStage.w,
                           fgStage.h, true);
        fgStage.w = static_cast<unsigned>(dd.Width);
        fgStage.h = dd.Height;
    }
    const bool depthOk = depthWay == FramegenCopyWay::direct || (depthWay == FramegenCopyWay::staged && stage);
    // The glass inputs (FramegenGlass): both single-sample, as large as the vectors' source, each eye's region in them.
    const char* glassWhy = !fgGlass.load(std::memory_order_relaxed) ? kGlassNotAsked
                           : f.glassWhy && *f.glassWhy                ? f.glassWhy
                                                                      : "";
    const D3D12_RESOURCE_DESC od = f.opaque ? f.opaque->GetDesc() : D3D12_RESOURCE_DESC{};
    const D3D12_RESOURCE_DESC cd = f.colour ? f.colour->GetDesc() : D3D12_RESOURCE_DESC{};
    if (!*glassWhy) {
        if (!f.opaque || !f.colour)
            glassWhy = "the focus scene before or after its translucent layers not given";
        else if (od.SampleDesc.Count != 1 || cd.SampleDesc.Count != 1)
            glassWhy = "the focus opaque scene or colour is multisampled";
        else
            for (int e = 0; e < 2; ++e)
                if (f.base[e][0] + w > std::min<UINT64>(od.Width, cd.Width) || f.base[e][1] + h > std::min(od.Height, cd.Height))
                    glassWhy = "a focus eye's region is past the opaque scene or the colour";
    }
    ID3D12Resource *go[2] = {}, *gc[2] = {};
    for (int e = 0; e < 2; ++e) {
        index[e] = fgNext[2 + e];
        FgSlot& s = fgRing[2 + e][index[e]];
        unsigned mw = s.w, mh = s.h, dw = s.w, dh = s.h;
        m[e] = fg_texture(s.motion, s.motionFrom, f.motion, w, h, mw, mh);
        d[e] = depthOk && m[e] ? fg_texture(s.depth, s.depthFrom, f.depth, w, h, dw, dh) : nullptr;
        if (!depthOk && s.depth) {  // no depth any more: ours retired
            fgOld.push_back({s.depth, now + 64});
            s.depth = nullptr;
        }
        if (!*glassWhy && m[e]) {
            unsigned ow = s.w, oh = s.h, cw = s.w, ch = s.h;
            go[e] = fg_texture(s.opaque, s.opaqueFrom, f.opaque, w, h, ow, oh);
            gc[e] = go[e] ? fg_texture(s.composed, s.composedFrom, f.colour, w, h, cw, ch) : nullptr;
        }
        s.w = w;
        s.h = h;
    }
    if (!*glassWhy && (!go[0] || !go[1] || !gc[0] || !gc[1])) {
        go[0] = go[1] = gc[0] = gc[1] = nullptr;
        glassWhy = "a texture of ours for them couldn't be made";
    }
    ReleaseSRWLockExclusive(&lock);
    if (!m[0] || !m[1])
        return;
    const auto from_state = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES was, bool to) {
        if (!(was & D3D12_RESOURCE_STATE_COPY_SOURCE))
            to ? transition(l, r, was, D3D12_RESOURCE_STATE_COPY_SOURCE) : transition(l, r, D3D12_RESOURCE_STATE_COPY_SOURCE, was);
    };
    const auto into_ours = [&](ID3D12Resource* ours, ID3D12Resource* src, const unsigned (&b)[2]) {
        transition(l, ours, kFramegenState, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(l, ours, 0, 0, src, b[0], b[1], w, h);
        transition(l, ours, D3D12_RESOURCE_STATE_COPY_DEST, kFramegenState);
    };
    const int stamp = stamp_begin(l, kStampFocus);  // (the 'ace framegen cost' line)
    from_state(f.motion, f.motionState, true);
    for (int e = 0; e < 2; ++e)
        into_ours(m[e], f.motion, f.base[e]);
    from_state(f.motion, f.motionState, false);
    const bool haveDepth = d[0] && d[1];
    if (haveDepth) {
        from_state(f.depth, f.depthState, true);
        ID3D12Resource* src = f.depth;
        if (stage) {  // the whole depth-stencil resource first (D3D12 copies one only whole), then its halves
            transition(l, stage, kFramegenState, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION to{stage, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
                from{f.depth, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            to.SubresourceIndex = from.SubresourceIndex = 0;
            l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);  // (subresource 0 whole: no box)
            transition(l, stage, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            src = stage;
        }
        for (int e = 0; e < 2; ++e)
            into_ours(d[e], src, f.base[e]);
        if (stage)
            transition(l, stage, D3D12_RESOURCE_STATE_COPY_SOURCE, kFramegenState);
        from_state(f.depth, f.depthState, false);
    }
    const bool haveGlass = go[0] && go[1] && gc[0] && gc[1];
    if (haveGlass) {
        // the opaque scene: our refraction source, mip 0 alone (its mips 1-3 rest with it)
        if (!(f.opaqueState & D3D12_RESOURCE_STATE_COPY_SOURCE))
            transition0(l, f.opaque, f.opaqueState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (int e = 0; e < 2; ++e)
            into_ours(go[e], f.opaque, f.base[e]);
        if (!(f.opaqueState & D3D12_RESOURCE_STATE_COPY_SOURCE))
            transition0(l, f.opaque, D3D12_RESOURCE_STATE_COPY_SOURCE, f.opaqueState);
        if (f.colour != f.opaque) {
            from_state(f.colour, f.colourState, true);
            for (int e = 0; e < 2; ++e)
                into_ours(gc[e], f.colour, f.base[e]);
            from_state(f.colour, f.colourState, false);
        }
    }
    stamp_end(l, stamp);
    AcquireSRWLockExclusive(&lock);
    for (int e = 0; e < 2; ++e) {
        FramegenCopy& c = fgRing[2 + e][index[e]].copy;
        c.sequence = f.sequence[e];
        c.motion = m[e];
        c.depth = haveDepth ? d[e] : nullptr;
        c.width = w;
        c.height = h;
        std::memcpy(c.motionBase, f.base[e], sizeof(c.motionBase));
        std::memcpy(c.depthBase, f.base[e], sizeof(c.depthBase));
        std::memcpy(c.jitter, f.jitter[e], sizeof(c.jitter));
        std::memcpy(c.motionScale, f.motionScale[e], sizeof(c.motionScale));
        c.frameTime = f.frameTime;
        c.motionName = f.motionName;
        c.depthName = f.depthName;
        c.depthStaged = haveDepth && stage;
        c.motionSamples = md.SampleDesc.Count;
        c.motionFormat = static_cast<int>(md.Format);
        c.depthSamples = f.depth ? dd.SampleDesc.Count : 0;
        c.depthFormat = f.depth ? static_cast<int>(dd.Format) : 0;
        c.reactive = FramegenReactive{};
        c.reactive.why = "our focus DLSS is given no bias mask";
        c.glass = FramegenGlass{};
        c.glass.opaque = haveGlass ? go[e] : nullptr;
        c.glass.composed = haveGlass ? gc[e] : nullptr;
        std::memcpy(c.glass.base, f.base[e], sizeof(c.glass.base));
        c.glass.opaqueName = f.opaqueName;
        c.glass.composedName = f.colourName;
        c.glass.opaqueFormat = static_cast<int>(od.Format);
        c.glass.composedFormat = static_cast<int>(cd.Format);
        c.glass.opaqueState = static_cast<int>(f.opaqueState);
        c.glass.composedState = static_cast<int>(f.colourState);
        c.glass.opaqueW = static_cast<unsigned>(od.Width), c.glass.opaqueH = od.Height;
        c.glass.composedW = static_cast<unsigned>(cd.Width), c.glass.composedH = cd.Height;
        c.glass.why = haveGlass ? "" : glassWhy;
        fgLatest[2 + e] = index[e];
        fgNext[2 + e] = (index[e] + 1) % kFgRing;
    }
    ReleaseSRWLockExclusive(&lock);
    fgFocusMade.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> glassHad{-1}, glassChanges{0};
    if (const int before = glassHad.exchange(haveGlass ? 1 : 0); before != (haveGlass ? 1 : 0) && glassChanges.fetch_add(1) < 10)
        logf("ace framegen: focus: the glass inputs %s%s%s", haveGlass ? "copied after our focus DLSS: the opaque scene " : "NONE: ",
             haveGlass ? (f.opaqueName + " (mip 0) and the colour " + f.colourName + ", format " +
                          std::to_string(static_cast<int>(od.Format)) + " and " + std::to_string(static_cast<int>(cd.Format)) +
                          ", " + std::to_string(w) + "x" + std::to_string(h) + " per focus eye")
                             .c_str()
                       : glassWhy,
             haveGlass ? ": the core's glass mask in the focus box is their difference" : "");
    if (fgFocusLogged.fetch_add(1) < 2)
        logf("ace framegen: focus: both focus views' vectors (%s, format %d, states 0x%x) and depth (%s, format %d%s, "
             "states 0x%x) copied after our focus DLSS: %ux%u from %u,%u and %u,%u into ours at 0,0 (resting in 0x%x)",
             f.motionName.c_str(), static_cast<int>(md.Format), static_cast<unsigned>(f.motionState),
             haveDepth ? f.depthName.c_str() : "not copied", static_cast<int>(dd.Format),
             stage ? ", depth-stencil: copied whole into a stage first" : "", static_cast<unsigned>(f.depthState), w, h,
             f.base[0][0], f.base[0][1], f.base[1][0], f.base[1][1], static_cast<unsigned>(kFramegenState));
}

uint64_t framegen_focus_copies_made() { return fgFocusMade.load(); }

void set_framegen_copies(bool on) { fgCopies.store(on); }
void set_framegen_glass(bool on) {
    if (fgGlass.exchange(on) != on)
        logf("ace framegen: the glass inputs' copies %s", on ? "on (ace_framegen_mask hands them, or framegen_glass_mode "
                                                               "holds the glass)"
                                                             : "off (nothing reads them: ace_framegen_mask without glass, "
                                                               "framegen_glass_mode 0)");
}

void set_framegen_opaque(ID3D12Resource* opaque) {
    AcquireSRWLockExclusive(&lock);
    ID3D12Resource* old = fgOpaque;
    const bool changed = old != opaque;
    if (changed) {
        if (opaque)
            opaque->AddRef();
        fgOpaque = opaque;
        if (old)  // (a copy recorded with it holds its own reference until its list is recorded)
            fgOld.push_back({old, evaluations.load() + 64});
    }
    ReleaseSRWLockExclusive(&lock);
    if (changed && opaque) {
        const D3D12_RESOURCE_DESC d = opaque->GetDesc();
        logf("ace framegen: the glass mask's opaque scene: the game's %s, %llux%u format %d, %u mips (mip 0 read)",
             name_of(opaque).c_str(), static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
             static_cast<unsigned>(d.MipLevels));
    }
}

bool framegen_copy(int eye, FramegenCopy& out) {
    if (eye < 0 || eye > 3 || !framegen_running())
        return false;
    AcquireSRWLockShared(&lock);
    const int i = fgLatest[eye];
    const bool have = i >= 0 && fgRing[eye][i].copy.motion;
    if (have)
        out = fgRing[eye][i].copy;
    ReleaseSRWLockShared(&lock);
    return have;
}

bool framegen_running() { return fgCopies.load() && !fgPaused.load() && create_info().seen; }

uint64_t framegen_copies_made() { return fgMade.load(); }

}  // namespace simqvfr::focus_ngx

#endif
