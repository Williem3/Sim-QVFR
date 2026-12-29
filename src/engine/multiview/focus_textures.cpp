// Focus textures: a list's state (ListState), and the focus-size texture beside each room.
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/msaa_vectors.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- command lists ----
// ---- focus textures (Options::focusTextures): a one-slice texture of the focus views' own size beside each room ----
//
// Used only when the asked focus size doesn't fit slice 1. Rooms stay two-slice as made (a live change goes either way
// without the game remaking anything); a set holds one texture per room of the eye atlas and is all or nothing: a list
// takes the set in use at its reset (ListState::comp) and draws every focus view of its passes into it, or none. Its
// states are its own: each list moves a texture from kCompRest as it first needs it (a game barrier on its room
// mirrored from the texture's state in that list, a draw, clear or copy into the state it needs) and back to kCompRest
// at its close, so lists recorded on several threads and submitted in any order always agree on it.
// False once the grave (debug, defined after this) is destroyed at process exit: a set let go then releases its
// textures at once instead of burying them in a dead object.
std::atomic<bool> graveOpen{true};
std::atomic<uint32_t> compSetsAlive{0};  // sets alive (the submission hook's look is skipped while 0)
SRWLOCK compLock = SRWLOCK_INIT;                // compActive, and frame()'s publication of a slot with it
std::atomic<uint64_t> slotEpoch[kFrames] = {};  // the set epoch (0: slice 1) each ring slot's constants were made for
std::atomic<uint64_t> compBytesLive{0};
std::atomic<bool> compScaleOff{false};  // (the tests' control: rows 3.w, 5.w left at 1)
std::atomic<uint64_t> compDraws{0}, compBinds{0}, compCopies{0}, compBarriers{0}, compSkips[kCompSkips] = {};
CompRefusal compRefusal;                      // under compRefuseLock: the pending refusal, taken by comp_frame
std::atomic<bool> compRefuseAnyEpoch{false};  // (the tests' control: a refusal applied whatever its set)
// (the tests' control: the final pass over a focus texture at the atlas's viewport)
std::atomic<bool> compAtlasVp{false};
// comp_frame's watch: the upscaler's focus inputs taken from focus textures, and hand-backs put into them, since the
// last frame.
std::atomic<bool> compSourced{false}, compHanded{false};
std::atomic<uint64_t> compSourcedFrame{0};  // (the frame the upscaler or focus AA last took a focus input: in use)
std::atomic<uint64_t> compHandedEpoch{0};   // the set the last hand-back into a focus texture went into
std::atomic<uint64_t> compHeldFrame{0};     // the last frame a focus image was held for a set without a hand-back
std::atomic<bool> compHandHoldOff{false};   // (the tests' control: that hold off)
std::atomic<uint32_t> compNoHandNow{0};     // (the old rule's count, read by the final pass: its image held while > 0)
std::atomic<uint32_t> compNoHandMs{1000};   // a set's wait for its first hand-back: kCompHoldFrames and this long
std::atomic<bool> compOldHand{false};       // (the tests' control: the count reset by any frame, the hold on each one)
std::atomic<uint32_t> compOldRooms{0};
std::atomic<uint64_t> compMakes{0};  // sets asked for (comp_make)
std::atomic<uint64_t> compHolds{0};  // final passes whose focus image was held (no hand-back into the set yet)
// The view of `c` for a game view's format and depth flags (made at the first ask, under the texture's lock).
bool comp_view(Companion& c, DXGI_FORMAT format, D3D12_DSV_FLAGS flags, D3D12_CPU_DESCRIPTOR_HANDLE& out) {
    if (format == DXGI_FORMAT_UNKNOWN) format = c.tex->GetDesc().Format;
    auto find = [&] {
        for (const Companion::ViewAt& v : c.views)
            if (v.format == format && v.flags == flags) {
                out = c.heap->GetCPUDescriptorHandleForHeapStart();
                out.ptr += static_cast<SIZE_T>(v.at) * c.step;
                return true;
            }
        return false;
    };
    AcquireSRWLockShared(&c.lock);
    bool found = find();
    ReleaseSRWLockShared(&c.lock);
    if (found) return true;
    AcquireSRWLockExclusive(&c.lock);
    found = find();
    if (!found && c.views.size() < kCompViews && !is_typeless(format)) {
        const uint32_t at = static_cast<uint32_t>(c.views.size());
        out = c.heap->GetCPUDescriptorHandleForHeapStart();
        out.ptr += static_cast<SIZE_T>(at) * c.step;
        ComPtr<ID3D12Device> d;
        c.tex->GetDevice(IID_PPV_ARGS(&d));
        Own own;
        if (c.depth) {
            const D3D12_DEPTH_STENCIL_VIEW_DESC v = focus_dsv({0, 1, 1}, format, c.samples, 0, flags);
            dsvOriginal(d.Get(), c.tex.Get(), &v, out);
        } else {
            const D3D12_RENDER_TARGET_VIEW_DESC v = focus_rtv({0, 1, 1}, format, c.samples, 0);
            rtvOriginal(d.Get(), c.tex.Get(), &v, out);
        }
        c.views.push_back({format, flags, at});
        found = true;
    }
    ReleaseSRWLockExclusive(&c.lock);
    return found;
}
SRWLOCK listLock = SRWLOCK_INIT;
thread_local List* lastList = nullptr;
thread_local ListState* lastState = nullptr;
void note_room_write_in_list(ListState* list, ID3D12Resource* r, bool both, const void* writer, const char* why) {
    if (list) note_any_write(*list, r);
    if (!list || ownCalls || !(aa_auto() || mvv_on())) return;  // (framegen_msaa_vectors: the book's write sequence)
    std::vector<ID3D12Resource*>& w = list->roomWrites;
    if (!w.empty() && w.back() == r) {
        ListState::RoomWriteInfo& i = list->roomWriteInfo.back();
        ++i.n;
        i.both = i.both || both;
        return;
    }
    if (w.size() >= 4096) {
        if (!list->roomWritesFull && say(kSayFocusAaWritesFull, 2))
            log_line("d3d12 multiview: focus aa: a list wrote room textures over 4096 times: its focus work refused");
        list->roomWritesFull = true;
        return;
    }
    w.push_back(r);
    list->roomWriteInfo.push_back({writer, why, both, 1});
}

thread_local List* recentList[8] = {};
thread_local ListState* recentState[8] = {};
SRWLOCK stereoLock = SRWLOCK_INIT;
void forget_stereo_write(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&stereoLock);
    for (auto it = stereoWrites.begin(); it != stereoWrites.end();)
        it = it->second.room == r ? stereoWrites.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&stereoLock);
}
// Moves `t` (a focus texture) in this list from the state it is in to `after` (one barrier, booked under it).
void comp_move(List* l, ListState& s, ID3D12Resource* t, D3D12_RESOURCE_STATES after,
               D3D12_RESOURCE_BARRIER_FLAGS flags) {
    D3D12_RESOURCE_STATES& cur = comp_state(s, t);
    if (cur == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Flags = flags;
    b.Transition = {t, 0, cur, after};
    barrierOriginal(l, 1, &b);
    cur = after;
    compBarriers.fetch_add(1, std::memory_order_relaxed);
    if (opts.stages & kStagePost) record_transition(s.states, s.splitOpen, t, 0u, after, flags);
}
// A list holds its set only as long as it may need it: from its reset to its close when it used none of it, else to
// its submission (the grave keeps the textures for the GPU; focus AA's work and captures hold their own reference).
std::atomic<bool> compKeepListSets{false};  // (the tests' control: every list keeps its set to its next reset)
std::atomic<uint64_t> compReexecuted{0};    // lists executed again without a reset after their set was let go

}  // namespace impl
}  // namespace simqvfr::mv12
