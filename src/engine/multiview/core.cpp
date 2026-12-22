// The D3D12 multi-view service: its options, counters and shared records, and the constants ring.
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- state ----
std::atomic<bool> hooked{false};
std::atomic<bool> sessionOk{false};
std::atomic<bool> failed{false};
std::atomic<uint64_t> counts[kCounts] = {};
// The memory guard's shedding (vram_frame): while the process is over the OS's budget nothing new of ours is made and
// our optional buffers are let go; the focus views stay on (pausing them frees nothing). Restored once under the lower
// mark for a while (never a fail-safe for the session).
std::atomic<bool> vramOver{false};
// Instance doubling's own counts (not mv12::Count: the ABI mirrors that list). Stereo draws under a ready twin left as
// the game made them, by DoubleVerdict; stereo ExecuteIndirects left so, by EiLeft; argument bytes copied.
std::atomic<uint64_t> leftAlone[4] = {};
std::atomic<uint64_t> eiLeft[kEiLefts] = {};
std::atomic<uint64_t> argBytes{0}, argBarriers{0};
// The argument copy's own GPU work: dispatches of ours, the batches they copy (ace_multiview_ei_batch; one dispatch each)
// and why runs of batched ExecuteIndirects ended (EiCut).
std::atomic<uint64_t> argDispatches{0}, argBatches{0}, argCuts[kEiCuts] = {};
bool eiBatchCuts = true;  // (the tests' control: false, a run never ends at a write)
// Focus culling (Options::focusCull, focusCullProof): the modes the hooks read (set at start, or by the tests).
std::atomic<uint32_t> focusCullMode{0}, focusCullProofMode{0};
// ... its split off for the session (a stereo pipeline drawn with its focus-flag twin refused), and its counts.
std::atomic<bool> splitOff{false};
std::atomic<bool> splitNoFocus{false};  // (the tests' control: a split draw's focus call left out)
std::atomic<uint64_t> splitDraws{0}, splitIndirect{0}, splitCulled{0}, splitBlocked{0};
std::atomic<uint64_t> flagsSplitDraws{0}, flagsRectClears{0};  // (widened flags passes: split, rect clears widened)
std::atomic<uint64_t> flagsWhyCount[kFlagsWhys] = {};          // (... each stereo draw in one: split, or why not)
// ... split draws whose focus views read the eye masks (no mask slot of ours to read); the tests' control: such a draw
// a blocker, its focus views left out (the way before)
std::atomic<uint64_t> splitEyeMasks{0};
std::atomic<bool> splitMasksBlock{false};
// The split's draws by cause: with the eye masks (MaskOff), left to the eyes (focus-flag twin not ready, or no table)
std::atomic<uint64_t> splitEyeMasksBy[kMaskOffs] = {}, splitBlockedFlag{0}, splitBlockedNoTable{0};
// (stage 3) a split focus ExecuteIndirect drawn from the game's, by why (CullLeft, d3d12_multiview.h); lists that drew
// from ours submitted when the last finalize submitted for those commands wasn't whole; focus draws from ours whose
// culling's geometry slot isn't their focus constants' (at submission)
std::atomic<uint64_t> cullDrawsLeft[kLefts] = {}, cullOrderViolations{0}, cullGeometryMismatch{0};
// All or none (DoublingMode): the mode each list latches at its reset, decided at xrEndFrame; the frame's stereo draws
// into the room targets (pipelines with a stereo vertex shader), those doubled, the blockers (couldn't be doubled),
// those of them drawn by the game's pipeline in a doubling list (the eyes mixed), the stereo twins still pending.
std::atomic<bool> doublingOn{false};
std::atomic<uint32_t> doublingFrames{30};
std::atomic<uint64_t> stereoRoomDraws{0}, doubledAll{0}, blockers{0}, mixedDraws{0};
std::atomic<uint64_t> blockedBy[kBlockCauses] = {};
std::atomic<int> mixedSaid[static_cast<int>(kBlockCauses) + static_cast<int>(kEiLefts)] = {};
std::atomic<int64_t> stereoPending{0};
std::atomic<uint64_t> twinWaits{0}, twinWaitTicks{0};
std::atomic<bool> refusedDrawn{false};

thread_local int ownCalls = 0;  // our own creations and calls on this thread: passed through as asked
// The core's own D3D12 work outside the service (own_begin: frame generation's D3D11On12 device, the compositor):
// scopes entered, and what passed our hooks untouched inside them (the per-second frame generation line).
thread_local int externalOwn = 0;
std::atomic<uint64_t> ownScopes{0}, ownExecutes{0}, ownRoots{0}, ownLists{0}, ownHeaps{0};
thread_local bool wantRealDesc = false;  // our own GetDesc calls on a room texture: its real two layers

std::atomic<int> said[128] = {};  // (by Said, below)
static_assert(kSayCount <= 128, "said[] holds every Said");
std::atomic<uint64_t> roomBytes{0}, roomSliceBytes{0};  // the rooms alive, both slices; of them the second slices
std::atomic<uint32_t> roomsLive{0};
SRWLOCK roomLock = SRWLOCK_INIT;
std::atomic<uint64_t> roomGeneration{0};
std::atomic<ID3D12Resource*> lastDepthRoom{nullptr};  // the room last bound as a depth target (no reference)

// Slice 1's freshness per room texture (SliceWrites: by the writes D3D12 shows, never a game's pass order), and the
// room texture each texture outside the room was last copied from (an unseen writer's input traced to its room).
SRWLOCK freshLock = SRWLOCK_INIT;
std::atomic<uint64_t> writeSeq{0};
std::atomic<uint64_t> unknownWrites{0};  // dispatches whose writes weren't enumerated (an unseen writer's window)
// The frame's pass graph (PassGraph): which stale reads feed the image the final pass makes.
SRWLOCK graphLock = SRWLOCK_INIT;
// A write into a room texture by `list` (the one recording it): both slices, or slice 0 only (its writer and why, and
// the room it came from if any).
void note_write(ListState* list, ID3D12Resource* r, bool both, const void* writer, const char* why,
                ID3D12Resource* from) {
    if (!r || !(opts.stages & kStagePost) || !room_of(r)) return;
    note_room_write_in_list(list, r, both, writer, why);
    if (from) graph_wrote(r, from);
    Room fr{};
    const bool fromRoom = from && room_of(from, &fr);
    const uint64_t seq = writeSeq.fetch_add(1) + 1;
    AcquireSRWLockExclusive(&freshLock);
    slice_written(freshness[r], seq, both, writer, why, fromRoom ? from : nullptr, fromRoom ? fr.samples : 0);
    ReleaseSRWLockExclusive(&freshLock);
}

SRWLOCK rootLock = SRWLOCK_INIT;
SRWLOCK twinLock = SRWLOCK_INIT;
std::atomic<uint64_t> twinGeneration{0};
SRWLOCK vsHashLock = SRWLOCK_INIT;
SRWLOCK pipeLock = SRWLOCK_INIT;
SRWLOCK viewLock = SRWLOCK_INIT;
UINT rtvStep = 0, dsvStep = 0;
uint32_t rtvUsed = 0, dsvUsed = 0;

// ---- the constants: an upload ring, four views a frame (flag 0, flag 1, then each eye's own for its per-eye
// twins: F1b stage 2), zero (flag 0) until the first frame ----
// (4, 5: each eye's per-eye rows with no mask slot resolved; then, for a mask producer's twin, each eye's rows with
// row 7.w each pattern of kMaskUnmappedPlaces bits: its mapped bindings read at the eye's resolution; last, flag 1 with
// no mask slot resolved: a split draw's focus views where the mask table isn't ours to read, the eye masks)
SRWLOCK constantsLock = SRWLOCK_INIT;
uint8_t* constantsMapped = nullptr;
std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> constantsVa{0};
std::atomic<uint32_t> frameSlot{0};
std::atomic<bool> geometryKnown{false};
SRWLOCK geometryLock = SRWLOCK_INIT;
// Focus quality's jitter (ace_multiview_focus_jitter): each list keeps the slots its focus draws used (ListState), the
// lists submitted up to an upscaler trigger's own submission give its image's (shiftSubmitted), followed while a slot
// may carry the core's shift; the watch over images drawn with two.
static_assert(kFrames <= 32, "the slots' bits fit a word");
std::atomic<bool> shiftWatchOn{false}, shiftFallback{false};
std::atomic<bool> jitterDisagreed{false};  // (shiftFallback's reason: the jitter check, focus_jitter_check)
thread_local float camShift[2][2] = {};  // (camera_motion: the shift its frame's focus depth was drawn with)
thread_local bool camShiftOn = false;
// At an upscaler trigger's submission: the slot its image was drawn with (UINT32_MAX: none followed), an image of two
// counted. `used`/`latest`: the slots of the lists submitted up to it (under shiftWatchLock).
uint32_t shift_slot_resolve(uint32_t used, uint32_t latest) {
    bool differ = false;
    if (used & (used - 1)) {
        AcquireSRWLockShared(&geometryLock);
        const Geometry* first = nullptr;
        for (uint32_t i = 0; i < kFrames && !differ; ++i) {
            if (!(used & (1u << i))) continue;
            const Geometry& g = slotGeometry[i];
            if (!first)
                first = &g;
            else
                differ = g.coreShift != first->coreShift || std::memcmp(g.shift, first->shift, sizeof(g.shift)) != 0;
        }
        ReleaseSRWLockShared(&geometryLock);
    }
    const bool was = shiftWatch.fallback;
    bool mixedNow = false;
    const uint32_t slot = shiftWatch.take(used, latest, differ, mixedNow);
    if (mixedNow && shiftWatch.mixed <= 2 * FocusShiftWatch::kMixedLimit)
        logf(
            "d3d12 multiview: focus upscale: an image drawn with two constant slots (slots %08x, %llu so far; past "
            "%llu ACE's jitter for the session): the told shift is the last slot's",
            used, static_cast<unsigned long long>(shiftWatch.mixed),
            static_cast<unsigned long long>(FocusShiftWatch::kMixedLimit));
    if (!was && shiftWatch.fallback) {
        shiftFallback.store(true, std::memory_order_relaxed);
        logf(
            "d3d12 multiview: focus upscale: jitter: ACE's kept for the session: %llu images drawn with two constant "
            "slots (the lists submitted for one image drew with two shifts)",
            static_cast<unsigned long long>(shiftWatch.mixed));
    }
    return slot;
}
SRWLOCK tangentLock = SRWLOCK_INIT;
float eyeTan[2][4] = {};  // under tangentLock (eye_tangents)
bool eyeTanKnown = false;
std::atomic<uint64_t> frames{0};
std::atomic<ULONGLONG> sessionTick{0}, firstFrameTick{0}, hooksTick{0};

}  // namespace impl
}  // namespace simqvfr::mv12
