// A mask the game draws at its own scale of the atlas, and the masks at a frame.
#include "engine/multiview/mask_scaled.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/shadow_dump.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/mask_producers.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- a mask the game draws at its own scale of the atlas (not a room: a half-resolution one) ----
//
// Its producer draws one eye at a time into a texture of its own size (any scale of the atlas: eye_of_scaled_viewport).
// Our texture for it is the atlas's size with two slices, the focus views at their own pixels in slice 1 as in a room:
// the producer computes each texel from TEXCOORD and its point reads at the eye-atlas UV only (nothing of its
// target's size), so its per-eye twin draws the focus view there at full focus density, and the readers' rewritten
// reads (SV_Position / k: a UV over the atlas) read it at their own focus pixel, no coordinate changed. The tables
// name ours in place of the game's mask; every other draw keeps the game's.
// The read values name textures by address, unheld: one released, or another made at its address, is queued here
// (maskForgetLock, a leaf) and dropped from them under maskLock before they are next used, so a texture made at a
// freed mask's address is never taken for that mask (a producer-shaped pass into it refused, its slot resolved).
SRWLOCK maskForgetLock = SRWLOCK_INIT;
std::atomic<uint64_t> maskForgotten{0};
std::atomic<bool> recordsForget{true};     // (the tests' control: false keeps them, as before)
void mask_forget_drain() {  // (maskLock)
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    for (auto it = maskForgotAt.begin(); it != maskForgotAt.end();)  // (every read copied before it is back by now)
        it = it->second + kMaskCopySlots + kMaskLag < now ? maskForgotAt.erase(it) : std::next(it);
    std::vector<std::pair<ID3D12Resource*, const char*>> gone;
    AcquireSRWLockExclusive(&maskForgetLock);
    gone.swap(maskForget);
    ReleaseSRWLockExclusive(&maskForgetLock);
    for (const auto& [r, why] : gone) {
        uint32_t values = 0;
        for (auto& [slot, k] : maskKeys) {
            for (auto vi = k.values.begin(); vi != k.values.end();)
                vi = vi->second.named == r ? (++values, k.values.erase(vi)) : std::next(vi);
            if (k.named == r) {
                k.named = nullptr;
                k.rec = ViewRec{};
                k.heap = nullptr;
            }
        }
        const bool inUse = maskNamed.erase(r) != 0;
        maskForgotAt[r] = frames.load(std::memory_order_relaxed) + 1;
        maskForgotten.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> forgetSaid{0};
        if (forgetSaid.fetch_add(1) < 16)
            logf(
                "d3d12 multiview: screen masks: texture %p %s: %u read value(s) naming it dropped%s; a texture made at "
                "its address is read again before it is taken for a mask",
                static_cast<void*>(r), why, values, inUse ? " (it was a mask in use)" : "");
    }
}

void mask_ours_bury(MaskOurs& m) {  // (maskOursLock)
    if (m.bytes) vram_unmade(kVramMask, m.bytes);
    m.bytes = 0;
    bury(std::move(m.tex));  // (lists recorded lately may still draw into it or read it)
    if (m.rtvHeap) maskHeapGrave.emplace_back(frames.load() + kGraveFrames, std::move(m.rtvHeap));
}

// Our texture for the game's mask `t`: the atlas's size, two slices (the per-eye twin writes slice 1), the game's
// format; made again with its own RTV heap when the atlas, the format or the view format changes (the old pair
// buried). With focus textures (g.companion: the list's set) one slice of the focus views' size instead (the twin
// writes slice 0 there, row 6.w). The caller holds both while it records. False with why.
bool mask_ours_for(const Geometry& g, const PlainRtv& t, ComPtr<ID3D12Resource>& tex,
                   ComPtr<ID3D12DescriptorHeap>& heap, const char*& why) {
    if (!device) return why = "no device yet", false;
    const D3D12_RESOURCE_DESC gd = t.resource->GetDesc();
    const UINT16 slices = g.companion ? 1 : 2;
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                g.companion ? 2ull * g.focusW : 2ull * g.eyeW,
                                g.companion ? g.focusH : g.eyeH,
                                slices,
                                1,
                                gd.Format,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    std::lock_guard<std::mutex> lock(maskOursLock);
    MaskOurs& m = maskOurs[t.resource];
    if (!m.tex || m.made.Width != d.Width || m.made.Height != d.Height || m.made.Format != d.Format ||
        m.made.DepthOrArraySize != d.DepthOrArraySize || m.view != t.format) {
        Own own;
        ComPtr<ID3D12DescriptorHeap> rh;
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rh))))
            return why = "our RTV heap for it not made", false;
        const uint64_t bytes = alloc_bytes(device.Get(), d);
        if (!vram_room_for(device.Get(), bytes, kVramMask))
            return why = "our texture for it left out (the video memory guard)", false;
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        ComPtr<ID3D12Resource> made;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kMaskOursRest, nullptr,
                                                   IID_PPV_ARGS(&made)))) {
            vram_unmade(kVramMask, bytes);
            return why = "our texture for it not made (CreateCommittedResource failed)", false;
        }
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        v.Format = t.format;
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray = {0, 0, slices, 0};
        rtvOriginal(device.Get(), made.Get(), &v, rh->GetCPUDescriptorHandleForHeapStart());
        mask_ours_bury(m);
        m.tex = made;
        m.rtvHeap = rh;
        m.made = d;
        m.view = t.format;
        m.bytes = bytes;
        if (say(kSayMaskOurs, 16))
            logf(
                "d3d12 multiview: screen masks: the game's mask %p %llux%u fmt %d isn't a room (%.3f x %.3f of the "
                "atlas): our texture %p %llux%u fmt %d made for it, its focus views in slice %d at full focus "
                "density%s",
                static_cast<void*>(t.resource), static_cast<unsigned long long>(t.w), t.h, static_cast<int>(gd.Format),
                t.w / (2.0 * g.eyeW), static_cast<double>(t.h) / g.eyeH, static_cast<void*>(made.Get()),
                static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format), slices - 1,
                g.companion ? " (focus textures: one slice of the focus views' size)" : "");
    }
    tex = m.tex;
    heap = m.rtvHeap;
    return true;
}

// A table's view of our texture for a mask that isn't a room: its slice 1, in the reader's view format (else the one
// our producer twin wrote it in), mip 0 only.
bool mask_ours_view(const ViewRec& rec, DXGI_FORMAT written, D3D12_SHADER_RESOURCE_VIEW_DESC& v,
                    bool oneSlice = false) {
    v = {};
    const bool game = rec.hasDesc && rec.srv.Format != DXGI_FORMAT_UNKNOWN;
    v.Format = game ? rec.srv.Format : written;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    v.Shader4ComponentMapping = game ? rec.srv.Shader4ComponentMapping : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2DArray = {0, 1, oneSlice ? 0u : 1u, 1, 0, 0.0f};
    return v.Format != DXGI_FORMAT_UNKNOWN && !is_typeless(v.Format);
}

// Our tables of frame slots [from, to) in a heap: each entry's view (its room held by the caller), the other slots of
// the 64 a null view (a slot never resolved is never read; a null view is safe even so).
void masks_write_tables(ID3D12Device* d, const HeapRec& h, const std::vector<TableEntry>& table, uint32_t from,
                        uint32_t to) {
    D3D12_SHADER_RESOURCE_VIEW_DESC none{};
    none.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    none.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    none.Texture2D.MipLevels = 1;
    Own own;
    for (uint32_t f = from; f < to; ++f)
        for (uint32_t slot = 0; slot < dxil::kMaskSlots; ++slot) {
            const TableEntry* e = nullptr;
            for (const TableEntry& t : table)
                if (t.slot == static_cast<int>(slot)) e = &t;
            const D3D12_CPU_DESCRIPTOR_HANDLE dst{
                h.cpu + (static_cast<SIZE_T>(h.maskAt) + SIZE_T{f} * dxil::kMaskSlots + slot) * h.step};
            srvOriginal(d, e && e->room ? e->room.Get() : nullptr, e && e->room ? &e->view : &none, dst);
            maskTableWrites.fetch_add(1, std::memory_order_relaxed);
        }
}
// A heap made with our tables: every frame slot written now (the tables as last decided), never left unwritten.
void masks_new_heap(ID3D12Device* d, const HeapRec& h) {
    std::vector<TableEntry> table;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        table = maskTables;  // (references: held while written)
    }
    masks_write_tables(d, h, table, 0, kFrames);
}

// Each frame (frame(), the slot `next` its constants go to): the copies back, each index's texture decided, the tables
// of `next` written in every heap with ours; the slots resolved (row 7's bits).
enum MaskVerdict {
    kMaskResolved,
    kMaskContested,
    kMaskNoRead,
    kMaskNoView,
    kMaskNotRoom,
    kMaskNotProduced,
    kMaskUnstable,
    kMaskStale,
    kMaskResolvedOurs,
    kMaskResolvedDepth
};
const char* mask_verdict_text(int v) {
    switch (v) {
        case kMaskResolved:
            return "names a room texture our producer twin wrote: the focus views read its slice 1";
        case kMaskContested:
            return "shares its value row with another resolved slot (32 apart): the eye mask kept";
        case kMaskNoRead:
            return "not read back yet: the eye mask kept";
        case kMaskNoView:
            return "names no view we recorded (past the heap, or not an SRV): the eye mask kept";
        case kMaskNotRoom:
            return "names a texture that isn't a room texture (no slice 1): the eye mask kept";
        case kMaskNotProduced:
            return "names a room texture our producer twin didn't write in the last two frames: the eye mask kept";
        case kMaskUnstable:
            return "named another texture than in the read before (an index change: waits a read): the eye mask kept";
        case kMaskResolvedOurs:
            return "names a mask that isn't a room, whose focus views our producer twin drew into our texture: the "
                   "focus views read our texture's slice 1";
        case kMaskResolvedDepth:
            return "names a texture made from the scene depth by a pass kept single (its slice 1 holds no focus "
                   "views): the focus views read our copy of the depth's slice 1 (a depth fade fades against their "
                   "own depth)";
        default:
            return "not copied for a while (no draw that reads it): the eye mask kept";
    }
}
// A slot that was resolved and isn't now (its texture, why, and when our producer twin last drew it): said once per
// slot and why, 32 at most. (maskLock)
void mask_slot_lost(int slot, const MaskKey& k, int verdict, uint64_t now) {
    static SeenOnce<uint64_t, 64> lostSaid;
    static uint32_t lines = 0;
    if (lines >= 32 || !lostSaid.first((uint64_t(slot) << 8) | uint64_t(verdict & 0xff))) return;
    ++lines;
    const auto prod = k.named ? maskProduced.find(k.named) : maskProduced.end();
    const uint64_t drawn = prod != maskProduced.end() ? prod->second.frame : 0;
    logf(
        "d3d12 multiview: screen masks: slot %d (texture %p) no longer resolved at frame %llu (the index %s); our "
        "producer twin last drew it %s",
        slot, static_cast<void*>(k.named), static_cast<unsigned long long>(now), mask_verdict_text(verdict),
        drawn ? ("at frame " + std::to_string(drawn - 1)).c_str() : "never, or its last redraw was refused");
}
// A depth derivative: a single-sample 32-bit float room of the depth copy's size, made from the scene depth (the pass
// graph, at most two passes up) by a pass kept single, so its slice 1 holds no focus views. A focus view reading it at
// the pixel through an index (ACE's particles' depth fade, the spray's) read the eye's depth at focus coordinates and
// faded the spray out where the eye has the car (the replay's fix: its particles read our focus depth). The slot names
// our copy of the depth's slice 1 instead (focus_aa's depth copy, made where the stereo pass that drew the depth ends,
// before the transparents), registered as produced this frame; logged once a texture. (maskLock)
void mask_depth_derived(ID3D12Resource* named, uint64_t now) {
    Room info{};
    if (!is_live(named) || !room_of(named, &info)) return;
    ComPtr<ID3D12Resource> copy;
    ID3D12Resource* depthRoom = nullptr;
    uint64_t copied = 0;
    {
        std::lock_guard<std::mutex> lock(roleLock);
        copy = roleCopy[1].tex;
        depthRoom = roleCopy[1].room;
        copied = roleCopy[1].frame;
    }
    if (depthRoom == named) return;  // (the depth room itself: its own slice 1)
    const bool r32 = info.format == DXGI_FORMAT_R32_FLOAT || info.format == DXGI_FORMAT_R32_TYPELESS;
    const D3D12_RESOURCE_DESC a = real_desc(named), b = copy ? copy->GetDesc() : D3D12_RESOURCE_DESC{};
    // (the ghost probe's depth fade: a single-sample 32-bit float room an index names, taken or not, under every AA)
    static SeenOnce<const void*, 16> fadeSaid;  // (maskLock)
    if (info.samples == 1 && r32 && ghostFadeTex.exchange(named, std::memory_order_relaxed) != named &&
        ghostProbeOn.load(std::memory_order_relaxed) && fadeSaid.first(named))
        logf("d3d12 multiview: ghost probe: depth fade: texture %p (%llux%u fmt %d, %u mips), named by an index",
             static_cast<void*>(named), static_cast<unsigned long long>(a.Width), a.Height,
             static_cast<int>(info.format), static_cast<unsigned>(a.MipLevels));
    bool drawn = false;
    std::vector<const void*> path;
    const void* up = nullptr;
    if (info.samples == 1 && r32 && copy && depthRoom) {  // (the locks only for a candidate)
        AcquireSRWLockShared(&tallyLock);
        drawn = slice1Drawn.drawn(named);
        ReleaseSRWLockShared(&tallyLock);
        AcquireSRWLockShared(&graphLock);
        up = graph.ancestor(named, [&](const void* x) { return x == depthRoom; }, &path, 16);
        ReleaseSRWLockShared(&graphLock);
    }
    const char* why = depth_derivative_why(info.samples, r32 && (!copy || b.Format == DXGI_FORMAT_R32_FLOAT),
                                           copy && depthRoom, a.Width == b.Width && a.Height == b.Height,
                                           up ? static_cast<uint32_t>(path.size() - 1) : 0, drawn,
                                           copied + 2 >= frames.load(std::memory_order_relaxed));
    if (why) {  // (each reason once, with the first texture it refused: which condition kept a depth fade on the eye's)
        static SeenOnce<const void*, 16> saidWhy;
        if (saidWhy.first(why) && say(kSayMaskDepth, 16))
            logf(
                "d3d12 multiview: screen masks: texture %p (%llux%u fmt %d, %u sample(s), %u mips) an index names "
                "isn't taken as a depth derivative: %s (a screen-space read of it in a focus view reads the eye's "
                "texture)",
                static_cast<void*>(named), static_cast<unsigned long long>(a.Width), a.Height,
                static_cast<int>(info.format), info.samples, static_cast<unsigned>(a.MipLevels), why);
        return;
    }
    if (!switches_now().fadeSubst) {  // (the ghost bisect's phase: the focus views read the eye's, its slot unresolved)
        static std::atomic<bool> fadeHeldSaid{false};
        if (!fadeHeldSaid.exchange(true))
            logf(
                "d3d12 multiview: screen masks: texture %p's depth-fade substitution held by the ghost bisect's phase: "
                "the focus views read the eye's texture",
                static_cast<void*>(named));
        return;
    }
    Produced& p = maskProduced[named];
    const bool first = !p.depth;
    p.ref = named;
    p.frame = now;  // (frames + 1, as a producer's)
    p.ours = copy;
    p.oursFormat = DXGI_FORMAT_R32_FLOAT;
    p.depth = true;
    p.epoch = 0;  // (the copy is slice 1's: a slot of a set doesn't name it)
    if (first && say(kSayMaskDepth, 16))
        logf(
            "d3d12 multiview: screen masks: texture %p (%llux%u fmt %d, %u mips) is made from the scene depth %p by "
            "%zu pass(es) kept single, its slice 1 without focus views: a slot naming it reads our copy of the "
            "depth's slice 1 %p (focus_aa's depth copy) in the focus views",
            static_cast<void*>(named), static_cast<unsigned long long>(a.Width), a.Height, static_cast<int>(a.Format),
            static_cast<unsigned>(a.MipLevels), static_cast<void*>(depthRoom), path.size() - 1,
            static_cast<void*>(copy.Get()));
}

uint64_t masks_frame(uint32_t next, uint32_t (&values)[32], const CompSet* set) {
    std::memset(values, 0, sizeof(values));
    if (!opts.screenMasks) {
        if (opts.aaTrace) ao_frame();  // (mv12_aa_trace's root CBV rows)
        return 0;
    }
    ao_frame();  // (the compute producers' diagnostics; mv12_aa_trace's root CBV rows)
    const int64_t t0 = ticks();
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    struct Back {
        int slot;
        uint32_t value;
        std::shared_ptr<HeapRec> heap;
        UINT start;
        uint64_t frame;
        const void* pso;
    };
    std::vector<Back> back;
    {
        std::lock_guard<std::mutex> lock(mcap.lock);
        for (uint32_t i = 0; i < kMaskCopySlots && mcap.mapped; ++i) {
            MaskCopy& c = mcap.copies[i];
            if (!c.frame || c.frame + kMaskLag > now) continue;
            const uint8_t* p = mcap.mapped + uint64_t(i) * kMaskCopyBytes;
            uint32_t stamp[3];
            std::memcpy(stamp, p + kMaskStampAt, sizeof(stamp));
            if ((uint64_t(stamp[1]) << 32 | stamp[0]) != c.frame || stamp[2] != 0x4b53414du) {
                if (c.frame + kMaskCopySlots <= now) c = MaskCopy{};  // (never written: given up)
                continue;
            }
            for (uint32_t k = 0; k < c.n; ++k) {
                uint32_t v;
                std::memcpy(&v, p + k * 4, 4);
                back.push_back({c.slot[k], v, c.heap[k], c.start[k], c.frame, c.pso});
            }
            c = MaskCopy{};
        }
    }
    uint64_t bits = 0;
    MaskWriterTexture resolvedTex[kMaskWriterTextures] = {};
    uint32_t resolvedN = 0;
    struct Write {
        int slot;
        ComPtr<ID3D12Resource> room;  // (held: our reference, taken under maskLock)
        ViewRec rec;
        bool ours = false;  // `room` is our texture for a mask that isn't a room (its slice 1 read)
        DXGI_FORMAT oursFormat = DXGI_FORMAT_UNKNOWN;
        bool oneSlice = false;  // ... our one-slice depth copy (a depth derivative): its only slice read
        uint64_t epoch = 0;     // the set its focus views were written for (Produced::epoch)
    };
    std::vector<Write> writes;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        mask_forget_drain();
        for (const Back& b : back) {
            const auto it = maskKeys.find(b.slot);
            if (it == maskKeys.end() || b.frame <= it->second.after) continue;
            MaskKey& k = it->second;
            MaskKey::Value& val = k.values[b.value];
            if (b.frame < val.readOf) continue;
            ViewRec rec{};
            ID3D12Resource* named = nullptr;
            if (b.heap && b.start < b.heap->count && b.value < b.heap->count - b.start &&
                rec_of(b.heap->ids[b.start + b.value].load(std::memory_order_relaxed), rec) && rec.kind == 1)
                named = rec.resource;
            if (const auto f = named ? maskForgotAt.find(named) : maskForgotAt.end();
                f != maskForgotAt.end() && b.frame <= f->second)
                continue;  // (copied before the texture there was released or made again: the old one's read)
            {  // (each distinct value an index reads, at which pipeline's draw, what it names: once each, the first 48)
                static std::unordered_set<uint64_t> seenValues;
                const uint64_t key = (uint64_t(b.slot) << 56) ^ (uint64_t(b.value) << 24) ^
                                     (reinterpret_cast<uintptr_t>(named) & 0xffffff);
                if (seenValues.size() < 48 && seenValues.insert(key).second && say(kSayMaskValue, 48)) {
                    const D3D12_RESOURCE_DESC d = named && is_live(named) ? real_desc(named) : D3D12_RESOURCE_DESC{};
                    logf(
                        "d3d12 multiview: screen masks: the index at register %d.%s (slot %d) read %u at a draw of "
                        "pipeline %p: %s %p %llux%u fmt %d mips %u flags 0x%x (%s)",
                        k.read.reg, mask_comp(k.read.comp), b.slot, b.value, b.pso, named ? "texture" : "no view",
                        static_cast<void*>(named), static_cast<unsigned long long>(d.Width), d.Height,
                        static_cast<int>(d.Format), static_cast<unsigned>(d.MipLevels), static_cast<unsigned>(d.Flags),
                        named && room_of(named) ? "a room" : "not a room");
                }
            }
            {  // (the texture behind a (slot, value) changed since its last read: when AO comes on, what it reads)
                struct Seen {
                    ID3D12Resource* named;
                    uint32_t w, h;
                    bool room;
                };
                static std::unordered_map<uint64_t, Seen> lastSeen;
                const Seen seen{named, named ? rec.w : 0, named ? rec.h : 0, named && room_of(named)};
                const uint64_t key = uint64_t(uint32_t(b.slot)) << 32 | b.value;
                const auto was = lastSeen.find(key);
                if (was != lastSeen.end() &&
                    (was->second.named != seen.named || was->second.w != seen.w || was->second.h != seen.h ||
                     was->second.room != seen.room) &&
                    say(kSayMaskTexChange, 32))
                    logf(
                        "d3d12 multiview: screen masks: mask texture changed: the index at register %d.%s (slot %d) "
                        "value %u at a draw of pipeline %p: was %p %ux%u (%s), now %p %ux%u fmt %d mips %u (%s)",
                        k.read.reg, mask_comp(k.read.comp), b.slot, b.value, b.pso,
                        static_cast<void*>(was->second.named), was->second.w, was->second.h,
                        was->second.room ? "a room" : "not a room", static_cast<void*>(named), seen.w, seen.h,
                        named ? static_cast<int>(rec.format) : 0, named ? static_cast<unsigned>(rec.mips) : 0u,
                        seen.room ? "a room" : "not a room");
                if (was != lastSeen.end() || lastSeen.size() < 256) lastSeen[key] = seen;
            }
            if (named && b.slot >= 0 && b.slot < 8) shadow_dump_note(3 + b.slot, named);  // (what a focus view reads)
            val.stable = named && named == val.named ? val.stable + 1 : 1;
            val.named = named;
            mask_note_named(named);
            val.rec = rec;
            val.heap = b.heap;
            val.at = b.start + b.value;
            val.readOf = b.frame;
            if (b.frame >= k.readOf) {  // (the value read last: the verdict's when none resolves)
                k.readOf = b.frame;
                k.last = b.value;
            }
            maskReadsDone.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t hits = maskWatchHit.exchange(0, std::memory_order_relaxed);
        const uint64_t fresh = kMaskLag + 30;
        auto producedNow = [&](ID3D12Resource* t) {  // (our producer twin drew its focus views in the last 2 frames)
            const auto p = t ? maskProduced.find(t) : maskProduced.end();
            return p != maskProduced.end() && p->second.frame && p->second.frame + 2 >= now &&
                   (p->second.ours || room_of(t));
        };
        maskNamed.clear();
        for (auto& [slot, k] : maskKeys) {
            if (hits >> slot & 1) {  // (its descriptor written again: a fresh read of it first)
                for (auto& [value, val] : k.values) val.stable = 0;
                k.after = now - 1;
                if (say(kSayMaskCopy, 16))
                    logf(
                        "d3d12 multiview: screen masks: the descriptor slot %d's index names was written again by the "
                        "game: the eye mask from now until it is read back the same twice",
                        slot);
            }
            for (auto vi = k.values.begin(); vi != k.values.end();)  // (not read lately: let go)
                vi = vi->second.readOf + fresh < now ? k.values.erase(vi) : std::next(vi);
            while (k.values.size() > kMaskValues)
                k.values.erase(std::min_element(k.values.begin(), k.values.end(), [](const auto& x, const auto& y) {
                    return x.second.readOf < y.second.readOf;
                }));
            for (const auto& [value, val] : k.values) {  // (the masks in use: a plain target's producer drawn for them)
                if (val.named) maskNamed.insert(val.named);
                if (val.named && !producedNow(val.named)) mask_depth_derived(val.named, now);
            }
            // The value it resolves for: the one whose texture our producer drew (the same register may name the
            // hi-Z at another pipeline's draws: those keep the game's texture through each read's own index check).
            MaskValueSeen seen[kMaskValues + 1];
            uint32_t n = 0;
            for (const auto& [value, val] : k.values)
                if (n < std::size(seen)) seen[n++] = {value, val.readOf, val.stable, producedNow(val.named)};
            const int pick = mask_pick_value(seen, n, now, fresh, k.resolved ? int64_t{k.value} : -1);
            const auto lastIt = k.values.find(k.last);
            const MaskKey::Value* chosen = pick >= 0 ? &k.values[seen[pick].value] : nullptr;
            const MaskKey::Value* shown = chosen ? chosen : lastIt != k.values.end() ? &lastIt->second : nullptr;
            k.value = chosen ? seen[pick].value : k.last;
            k.named = shown ? shown->named : nullptr;
            k.rec = shown ? shown->rec : ViewRec{};
            k.heap = shown ? shown->heap : nullptr;
            k.at = shown ? shown->at : 0;
            k.stable = shown ? shown->stable : 0;
            const auto prod = k.named ? maskProduced.find(k.named) : maskProduced.end();
            const bool ours = prod != maskProduced.end() && prod->second.ours;
            const bool depthCopy = ours && prod->second.depth;
            int v = kMaskResolved;
            if (!k.readOf)
                v = kMaskNoRead;
            else if (!shown)
                v = kMaskStale;
            else if (!chosen && !k.named)
                v = kMaskNoView;
            else if (!chosen && !room_of(k.named) && !ours)
                v = kMaskNotRoom;
            else if (!chosen && !producedNow(k.named))
                v = kMaskNotProduced;
            else if (!chosen)
                v = kMaskUnstable;
            // (two resolved slots whose value rows (slot & 31) are one: neither, the row can hold one value)
            if (v == kMaskResolved)
                for (const auto& [other, ok] : maskKeys)
                    if (other != slot && (other & 31) == (slot & 31) && ok.resolved) v = kMaskContested;
            const bool wasResolved = k.resolved;
            k.resolved = v == kMaskResolved;
            if (wasResolved && !k.resolved) mask_slot_lost(slot, k, v, now);
            if (k.resolved && k.named && resolvedN < kMaskWriterTextures) resolvedTex[resolvedN++] = {k.named, slot};
            maskWatch[slot].store(k.resolved && k.heap ? k.heap->cpu + static_cast<SIZE_T>(k.at) * k.heap->step : 0,
                                  std::memory_order_relaxed);
            if (k.resolved) {
                Produced& p = maskProduced[k.named];
                p.held = now + kFrames;  // (named by the tables written now, read up to kFrames frames on)
                bits |= 1ull << slot;
                values[slot & 31] = k.value;
                writes.push_back({slot, ours ? p.ours : p.ref, k.rec, ours, p.oursFormat, depthCopy, p.epoch});
            } else {
                writes.push_back({slot, nullptr, {}});
            }
            const int verdict = v == kMaskResolved && depthCopy ? kMaskResolvedDepth
                                : v == kMaskResolved && ours    ? kMaskResolvedOurs
                                                                : v;
            // (each slot's verdict and texture once: two textures the index names in turn would flip it every frame)
            static SeenOnce<uint64_t, 256> verdictsSaid;
            const uint64_t verdictKey = (uint64_t(slot) << 56) ^ (uint64_t(verdict) << 48) ^
                                        (reinterpret_cast<uintptr_t>(k.named) & 0xffffffffffffull);
            const bool first = verdict != k.said && verdictsSaid.first(verdictKey);
            k.said = verdict;
            if (first) {
                char tex[48] = "";
                if (verdict == kMaskResolved || verdict == kMaskResolvedOurs || verdict == kMaskResolvedDepth ||
                    verdict == kMaskNotRoom || verdict == kMaskNotProduced)
                    std::snprintf(tex, sizeof(tex), " (texture %p)", static_cast<void*>(k.named));
                logf("d3d12 multiview: screen masks: the index at cb space%u b%u register %d.%s (slot %d) %s%s",
                     k.read.cbSpace, k.read.cbReg, k.read.reg, mask_comp(k.read.comp), slot, mask_verdict_text(verdict),
                     tex);
            }
            if (k.resolved)  // (its other values, each once: left on the game's texture, per draw)
                for (const auto& [value, val] : k.values) {
                    static SeenOnce<uint64_t, 256> othersSaid;
                    if (value == k.value ||
                        !othersSaid.first((uint64_t(slot) << 56) ^ (uint64_t(value) << 24) ^
                                          (reinterpret_cast<uintptr_t>(val.named) & 0xffffff)) ||
                        !say(kSayMaskOtherValue, 48))
                        continue;
                    logf(
                        "d3d12 multiview: screen masks: the index at cb space%u b%u register %d.%s (slot %d) also "
                        "reads %u at other draws (texture %p, %s): those draws keep the game's texture (each read "
                        "checks its own index against %u)",
                        k.read.cbSpace, k.read.cbReg, k.read.reg, mask_comp(k.read.comp), slot, value,
                        static_cast<void*>(val.named), val.named && room_of(val.named) ? "a room" : "not a room",
                        k.value);
                }
        }
    }
    // The tables of frame slot `next` in every heap with ours: a resolved slot's slice-1 view (its room, or our texture
    // for a mask that isn't one, held), any other a null view (never read: its bit 0).
    // With focus textures (`set`: the set this slot's constants are made for) a room's focus views are read from its
    // focus texture, ours (one slice, the focus views' size) as written; one written for another set isn't named.
    std::vector<TableEntry> table;
    const uint64_t setEpoch = set ? set->epoch : 0;
    for (Write& w : writes) {
        TableEntry t;
        t.slot = w.slot;
        ComPtr<ID3D12Resource> from = w.room;
        bool viewed = false;
        if (w.room && w.epoch != setEpoch) {
            comp_skip(kCompSkipMaskSet);
        } else if (w.room && set && !w.ours) {
            const auto it = set->rooms.find(w.room.Get());
            Room info;
            if (it != set->rooms.end() && room_of(w.room.Get(), &info) && info.generation == it->second->roomGen) {
                from = it->second->tex;
                viewed = comp_srv(*it->second, w.rec, t.view);
            } else {
                comp_skip(kCompSkipNoTexture);
            }
        } else if (w.room) {
            viewed = w.ours ? mask_ours_view(w.rec, w.oursFormat, t.view, w.oneSlice || set != nullptr)
                            : room_slice_view(w.rec, t.view);
        }
        if (viewed && safe_srv(kSiteRemake, from.Get(), &t.view))
            t.room = from;
        else if (w.room)
            bits &= ~(1ull << w.slot);  // (no view of its focus views: the eye mask)
        table.push_back(std::move(t));
    }
    if (!table.empty() && device) {
        std::vector<std::shared_ptr<HeapRec>> heaps;
        AcquireSRWLockShared(&descRecordLock);
        for (const auto& h : recHeaps)
            if (h->visible && h->maskAt != UINT32_MAX) heaps.push_back(h);
        ReleaseSRWLockShared(&descRecordLock);
        for (const auto& h : heaps) masks_write_tables(device.Get(), *h, table, next, next + 1);
    }
    std::vector<ID3D12Resource*> gone;  // (masks that aren't rooms let go: our textures for them too)
    {
        std::lock_guard<std::mutex> lock(maskLock);
        maskTables = std::move(table);
        for (auto it = maskProduced.begin(); it != maskProduced.end();) {  // (no table can name it any more: let go)
            if (it->second.held + kMaskLag + 4 < now && it->second.frame + kMaskLag + 4 < now) {
                if (it->second.ours) gone.push_back(it->first);
                it = maskProduced.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (!gone.empty()) {
        std::lock_guard<std::mutex> lock(maskOursLock);
        for (ID3D12Resource* r : gone)
            if (const auto it = maskOurs.find(r); it != maskOurs.end()) {
                mask_ours_bury(it->second);  // (lists recorded lately may still name it)
                maskOurs.erase(it);
            }
    }
    {
        std::lock_guard<std::mutex> lock(maskOursLock);
        const uint64_t f = frames.load();
        maskHeapGrave.erase(
            std::remove_if(maskHeapGrave.begin(), maskHeapGrave.end(), [&](const auto& e) { return e.first <= f; }),
            maskHeapGrave.end());
    }
    {  // (every resolved value looked up in one heap; values of two heaps: none resolved)
        UINT64 heapGpu = 0;
        std::lock_guard<std::mutex> lock(maskLock);
        for (const auto& [slot, k] : maskKeys)
            if ((bits >> slot & 1) && k.heap) {
                if (heapGpu && heapGpu != k.heap->gpu) bits = 0;
                heapGpu = k.heap->gpu;
            }
        maskHeapGpuNow.store(bits ? heapGpu : 0, std::memory_order_relaxed);
    }
    maskWatching.store(bits != 0, std::memory_order_relaxed);
    mask_writers_set(resolvedTex, bits ? resolvedN : 0);
    // (written since the copies read: the frame's tables can't be trusted; the slots wait a fresh read)
    if (maskWatchHit.load(std::memory_order_relaxed) & bits) bits = 0;
    maskBitsNow.store(bits, std::memory_order_relaxed);
    maskTicks.fetch_add(static_cast<uint64_t>(ticks() - t0));
    static ULONGLONG lastTick = 0;
    static uint64_t last[8] = {};
    const ULONGLONG nowTick = GetTickCount64();
    if (nowTick - lastTick >= 1000) {
        const uint64_t c[8] = {maskProducerDraws.load(), maskProducerRefused.load(), maskCopiesMade.load(),
                               maskReadsDone.load(),     maskTableWrites.load(),     maskTicks.load(),
                               maskDepthFills.load(),    maskDepthRefused.load()};
        size_t known = 0;
        {
            std::lock_guard<std::mutex> lock(maskLock);
            known = maskKeys.size();
        }
        logf(
            "d3d12 multiview: screen masks: per second: producer draws %llu (eye only %llu), index copies %llu, reads "
            "back %llu, table descriptors written %llu, our CPU %.3f ms; slots resolved %llu of %zu known; MSAA depth "
            "fills %llu (refused %llu)",
            static_cast<unsigned long long>(c[0] - last[0]), static_cast<unsigned long long>(c[1] - last[1]),
            static_cast<unsigned long long>(c[2] - last[2]), static_cast<unsigned long long>(c[3] - last[3]),
            static_cast<unsigned long long>(c[4] - last[4]), ms(c[5] - last[5]),
            static_cast<unsigned long long>(__popcnt64(bits)), known, static_cast<unsigned long long>(c[6] - last[6]),
            static_cast<unsigned long long>(c[7] - last[7]));
        std::memcpy(last, c, sizeof(last));
        lastTick = nowTick;
    }
    return bits;
}

}  // namespace impl
}  // namespace simqvfr::mv12
