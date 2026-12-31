// What other files use from core.cpp.
#pragma once

#include "engine/multiview/common.h"

namespace simqvfr::mv12 {
namespace impl {

using List = ID3D12GraphicsCommandList;

// Frame generation's inputs (framegen_view; their section at the end of this file).
struct ListState;
void fg_early();
void fg_eye_copies(List* l, ListState& s, const FocusAaInputs& in);
void fg_focus_note(int eye, ID3D12Resource* vectors, ID3D12Resource* depth, uint32_t w, uint32_t h, int reset,
                   const float (&density)[2]);
// ... and where its box was and moved this frame (eye px, focus px): the vector check's.
void fg_focus_place(int eye, const float (&origin)[2], const float (&shift)[2]);
void fg_check_submitted(const void* list, ID3D12Fence* fence, uint64_t value);  // (the vector check's fence)
void fg_session(ID3D12Device* d);  // (a session's start: the eyes' scale pass made for its device)
void fg_makers_stop();             // (the ring makers' threads joined: before the session's device changes)
void fg_focus_after(List* l, int eye, uint64_t frame);
void fg_focus_shift(int eye, uint64_t frame, const float (&shift)[2]);
void fg_image(uint64_t gameFrame);
void fg_proj_read(uint64_t f, const JitterRows (&rows)[2], const float (&off)[2][2], const uint8_t* p,
                  const bool (&zKnown)[2], uint32_t eyeW, uint32_t eyeH);
void fg_second();
extern Options opts;
extern std::atomic<bool> hooked;
extern std::atomic<bool> sessionOk;
extern std::atomic<bool> failed;
extern std::atomic<uint64_t> counts[kCounts];
inline void bump(Count c, uint64_t n = 1) {
    counts[c].fetch_add(n, std::memory_order_relaxed);
}
extern std::atomic<bool> vramOver;
inline bool is_active() {
    return sessionOk.load(std::memory_order_acquire) && !failed.load(std::memory_order_acquire);
}
extern std::atomic<uint64_t> leftAlone[4];
enum EiLeft { kEiNoSignature, kEiNotDraw, kEiTooBig, kEiRingFull, kEiNoRing, kEiState, kEiLefts };
extern std::atomic<uint64_t> eiLeft[kEiLefts];
extern std::atomic<uint64_t> argBytes, argBarriers;
extern std::atomic<uint64_t> argDispatches, argBatches, argCuts[kEiCuts];
extern bool eiBatchCuts;
extern std::atomic<uint32_t> focusCullMode, focusCullProofMode;
extern std::atomic<bool> splitOff;
extern std::atomic<bool> splitNoFocus;
extern std::atomic<uint64_t> splitDraws, splitIndirect, splitCulled, splitBlocked;
extern std::atomic<uint64_t> flagsSplitDraws, flagsRectClears;
extern std::atomic<uint64_t> flagsWhyCount[kFlagsWhys];
extern std::atomic<uint64_t> splitEyeMasks;
extern std::atomic<bool> splitMasksBlock;
// Why a twin reading masks had no slot of ours to read at a draw (mask_bind): a heap without our table (or one we
// don't follow), the masks suspended (a producer redraw refused, the GPU profile's P6), no slot resolved this frame, the
// values looked up in another heap; no shader-visible heap set at all (no table bound: a split draw then blocks).
enum MaskOff : uint8_t {
    kMaskOffNoTable,
    kMaskOffSuspended,
    kMaskOffNoSlot,
    kMaskOffOtherHeap,
    kMaskOffNoHeap,
    kMaskOffs
};
constexpr const char* kMaskOffNames[kMaskOffs] = {"heap without our table", "masks suspended", "no slot resolved",
                                                  "another heap", "no shader-visible heap"};
extern std::atomic<uint64_t> splitEyeMasksBy[kMaskOffs], splitBlockedFlag, splitBlockedNoTable;
extern std::atomic<uint64_t> cullDrawsLeft[kLefts], cullOrderViolations, cullGeometryMismatch;
extern std::atomic<bool> doublingOn;
extern std::atomic<uint32_t> doublingFrames;
extern std::atomic<uint64_t> stereoRoomDraws, doubledAll, blockers, mixedDraws;
// The blockers by cause (not_doubled); each reason's mixed line said up to kMixedSaidEach times (ExecuteIndirects by
// their own EiLeft after the causes).
enum BlockCause : int {
    kBlockTargets,
    kBlockTwinNotReady,
    kBlockNeverSeen,
    kBlockTwinRefused,
    kBlockInstances,
    kBlockFlagTwin,
    kBlockNoTable,
    kBlockEi,
    kBlockCauses
};
constexpr const char* kBlockNames[kBlockCauses] = {"targets not all rooms",
                                                   "twin not ready",
                                                   "pipeline never seen made",
                                                   "twin refused",
                                                   "too many instances",
                                                   "split: focus-flag twin not ready",
                                                   "split: no mask table bound (no shader-visible heap)",
                                                   "ExecuteIndirect left as the game made it"};
extern std::atomic<uint64_t> blockedBy[kBlockCauses];
constexpr int kMixedSaidEach = 8;
extern std::atomic<int> mixedSaid[static_cast<int>(kBlockCauses) + static_cast<int>(kEiLefts)];
extern std::atomic<int64_t> stereoPending;
extern std::atomic<uint64_t> twinWaits, twinWaitTicks;
extern std::atomic<bool> refusedDrawn;
extern std::mutex refusedLock;
extern std::string refusedWhy;
extern thread_local int ownCalls;
struct Own {
    Own() { ++ownCalls; }
    ~Own() { --ownCalls; }
};
extern thread_local int externalOwn;
extern std::atomic<uint64_t> ownScopes, ownExecutes, ownRoots, ownLists, ownHeaps;
inline void own_passed(std::atomic<uint64_t>& n) {
    if (externalOwn) n.fetch_add(1, std::memory_order_relaxed);
}
extern thread_local bool wantRealDesc;
extern std::atomic<int> said[128];
inline bool say(int kind, int most = 16) {
    return said[kind].fetch_add(1, std::memory_order_relaxed) < most;
}
enum Said {
    kSayRoom,
    kSayRoomFail,
    kSayRoomGuard,
    kSayMaskDepth,
    kSayPlaced,
    kSayRoot,
    kSayRootRefused,
    kSayTwin,
    kSayTwinRefused,
    kSayDoubled,
    kSayMixed,
    kSayCopy,
    kSayDebug,
    kSayGetDesc,
    kSayView,
    kSayIndirect,
    kSayGeometry,
    kSayNotLayered,
    kSayShared,
    kSayRuntime,
    kSayDropped,
    kSayLibrary,
    kSayDebugSkip,
    kSayCached,
    kSayDrained,
    kSayRect,
    kSayPerEyeTwin,
    kSayPerEye,
    kSayResolve,
    kSayLineage,
    kSayHandBack,
    kSaySource,
    kSayProbe,
    kSayHold,
    kSayCopyOut,
    kSayAdapter,
    kSayFinal,
    kSayFrom,
    kSayBudget,
    kSayFill,
    kSayCheck,
    kSayScene,
    kSaySceneRoom,
    kSayTail,
    kSayTailDeferred,
    kSayPath,
    kSaySceneKeep,
    kSayCheckDrop,
    kSaySignature,
    kSayArgCopy,
    kSayArgBatch,
    kSayLeftAlone,
    kSayStepRate,
    kSayTwinWait,
    kSayMixed2,
    kSayMode,
    kSayFocusAa,
    kSayFocusAaSetup,
    kSayFocusAaReset,
    kSayFocusAaProj,
    kSayFocusAaJitter,
    kSayFocusAaDecline,  // the mod's upscaler declined (FSR that frame): a budget apart from refusals
    kSayFocusAaTarget,
    kSayFocusAaBaseline,
    kSayFocusAaNoDraw,
    kSayFocusAaRoomPick,
    kSayFocusAaWhich,
    kSayFocusAaCapture,
    kSayFocusAaDeferred,
    kSayFocusAaWritesFull,
    kSayFocusAaTargetNotRead,
    kSayFocusAaAllWritesFull,
    kSayFocusAaFsrOff,
    kSayFocusAaRole,
    kSayFocusAaVelocity,
    kSayFocusAaExposure,
    kSayFocusAaOurs,
    kSayFocusAaCamera,
    kSayFocusAaPass,
    kSayFocusAaCut,
    kSayFocusAaNotRun,
    kSayMaskTwin,  // (focus screen masks: below)
    kSayMaskCopy,
    kSayMaskProducer,
    kSayMaskTable,
    kSayMaskSetup,
    kSayMaskRefused,
    kSayMaskProducerTwin,
    kSayMaskDepthFill,  // (a producer's depth read under MSAA: read, filled or refused)
    kSayMaskValue,
    kSayMaskOurs,        // (a mask drawn at its own scale: our focus texture for it)
    kSayMaskPlain,       // (... a producer into such a target refused)
    kSayMaskOtherValue,  // (a slot's other values: left on the eye texture)
    kSayMaskUnmapped,    // (a producer's input that isn't a room: read at the eye's resolution)
    kSayMaskCompute,     // (a compute producer recognised: its mask stays the eye's)
    kSayMaskTexChange,   // (a mask index's texture changed: resource, size or room)
    kSayAoDispatch,      // (a compute producer's dispatch and the ones after it, their bindings)
    kSayAoValues,        // (... its constant-buffer rows, read back)
    kSayAoPerFrame,      // (... its dispatches per frame)
    kSayMsaaShape,       // (a compute shader reading a multisampled texture: an MSAA resolve by structure, or why not)
    kSayMsaaAgain,       // (the game's MSAA resolve not made again for the focus views: why)
    kSayMsaaReset,       // (... its focus views' history reset)
    kSayMsaaPath,        // (the focus views' MSAA path changed)
    kSayFramegen,        // (frame generation's inputs: a copy refused, by why)
    kSayFramegenTerms,   // (... an eye's depth terms found or not)
    kSayFocusHome,       // (where the focus views would live beyond slice 1: report only)
    kSayFocusHomeWatch,  // (... reported again as the memory moved or settled: its own cap)
    kSayCompRefuse,      // (focus textures: a refusal by a list of a set no longer in use, ignored)
    kSayCompFinal,       // (focus textures: the final pass or the composite drawn over the list's set)
    kSayCompComposite,   // (... the composite)
    kSayCompHold,        // (focus textures: the focus image held for a set without a hand-back)
    kSayCompReexec,      // (focus textures: a list executed again without a reset after its set was let go)
    kSayCompHeld,        // (... a replaced set still held by lists closed and not submitted)
    kSayCompKept,        // (... rooms checked again, every texture reused: the set and its epoch kept)
    kSayCompFreed,       // (... the set let go after a failed larger one: freed, that size asked again)
    kSayCompView,        // (... a room read through a view other than a 2D one of its only mip: how it is remade)
    kSayFocusUpscale,    // (focus quality: the deferred redraw from focus AA's output at the output's size)
    kSayAaNotClosed,     // (focus aa: our deferred list didn't close: its eyes not counted as run)
    kSayUpLook,          // (focus quality: the current frame's image in place of a held one, and back)
    kSayCount
};

struct Room {
    DXGI_FORMAT format;
    uint32_t mips, samples;
    uint64_t generation;
    uint64_t bytes = 0;  // both slices, as the device sizes them
    uint64_t slice = 0;  // ... of them the second slice's (ours: the game asked for one)
    uint32_t width = 0, height = 0;  // as the game asked (the focus home report counts the eye atlas's rooms)
    // (focus textures: theirs made from these, never from the game's resource outside roomLock) its flags, and the
    // optimized clear value it was made with, if any
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
    bool hasClear = false;
    D3D12_CLEAR_VALUE clear{};
};
extern std::atomic<uint64_t> roomBytes, roomSliceBytes;
extern std::atomic<uint32_t> roomsLive;
extern SRWLOCK roomLock;
extern std::unordered_map<ID3D12Resource*, Room> rooms;
extern std::atomic<uint64_t> roomGeneration;
extern std::atomic<ID3D12Resource*> lastDepthRoom;

inline bool room_of(ID3D12Resource* r, Room* out = nullptr) {
    if (!r) return false;
    AcquireSRWLockShared(&roomLock);
    const auto it = rooms.find(r);
    const bool found = it != rooms.end();
    if (found && out) *out = it->second;
    ReleaseSRWLockShared(&roomLock);
    return found;
}
// Where a room texture's focus views are stored (focus_store_logic.h): its resource, the subresource of a mip there,
// and what its views are made of. Today always the room texture's own slice 1.
struct FocusStore {
    ID3D12Resource* resource = nullptr;
    FocusLayout layout;
    uint32_t samples = 1, width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT sub(UINT mip = 0) const { return focus_subresource(layout, mip); }
};
inline FocusStore focus_store(ID3D12Resource* room, const Room& info) {
    return {room, room_focus_layout(info.mips), info.samples, info.width, info.height, info.format};
}
extern SRWLOCK freshLock;
extern std::unordered_map<ID3D12Resource*, SliceWrites> freshness;
extern std::unordered_map<ID3D12Resource*, ID3D12Resource*> copiedFrom;
extern std::atomic<uint64_t> writeSeq;
extern std::atomic<uint64_t> unknownWrites;
extern SRWLOCK graphLock;
extern PassGraph graph;
inline void graph_wrote(const void* out, const void* in) {
    if (!(opts.stages & kStagePost) || !out || !in) return;
    AcquireSRWLockExclusive(&graphLock);
    graph.wrote(out, in);
    ReleaseSRWLockExclusive(&graphLock);
}
struct ListState;
void note_room_write_in_list(ListState* list, ID3D12Resource* r, bool both, const void* writer,
                             const char* why);                     // (focus_aa: `list` wrote it; below)
void note_any_write(ListState& s, ID3D12Resource* r);              // (focus_aa: any texture it wrote; below)
void note_plain_targets(ListState& s);
void note_write(ListState* list, ID3D12Resource* r, bool both, const void* writer = nullptr, const char* why = nullptr,
                ID3D12Resource* from = nullptr);
inline void note_copied_from(ID3D12Resource* made, ID3D12Resource* room) {
    if (!(opts.stages & kStagePost)) return;
    graph_wrote(made, room);
    AcquireSRWLockExclusive(&freshLock);
    copiedFrom[made] = room;
    ReleaseSRWLockExclusive(&freshLock);
}
inline void forget_freshness(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&freshLock);
    freshness.erase(r);
    copiedFrom.erase(r);
    for (auto it = copiedFrom.begin(); it != copiedFrom.end();)
        it = it->second == r ? copiedFrom.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&freshLock);
}
extern SRWLOCK rootLock;
extern std::unordered_map<ID3D12RootSignature*, uint32_t> roots;
extern std::unordered_map<ID3D12RootSignature*, uint32_t> rootMasks;

// Focus screen masks (opts.screenMasks): what a twin's pixel shader was rewritten to read (dxil MaskRead) or map (the
// producer's eye-atlas reads: their SRV bindings, space << 16 | register).
struct MaskInfo {
    std::vector<dxil::MaskRead> reads;
    bool producer = false;
    std::vector<uint32_t> mapped, unmapped;
    int readsPos = -1;  // (a producer) its pixel shader reads SV_Position.xy: 1, 0, or -1 not known
};
struct Twin {
    std::atomic<ID3D12PipelineState*> pso{nullptr};  // ours (one reference)
    uint64_t generation = 0;
    std::atomic<bool> refused{false};  // its rewrite or D3D12 refused it (the log says why)
    std::string why;                   // (written before `refused` is set)
    // focus_aa: its vertex shader's projection pair (dxil::projection_pair), set before the twin is published.
    std::shared_ptr<const dxil::ProjectionPair> proj;
    std::shared_ptr<const MaskInfo> masks;  // (focus screen masks: set before it is published; null: none)
    // Focus culling's split (ace_multiview_focus_cull): its focus-flag twin (row 6.x picks the focus views; the game's
    // instances and step rates as they are), made in the same job before the doubled one. Refused: the split off.
    std::atomic<ID3D12PipelineState*> flagPso{nullptr};
    std::atomic<bool> flagRefused{false};
    int writesUav = -1;  // (focus groups) its shaders declare a UAV: 1, 0, or -1 not known (set before flagPso)
    bool flagVolume = false;  // published with flagPso
    int flagSky = 0;     // (the sky eye fix) the samples its focus-flag twin remaps (set before flagPso)
};
extern SRWLOCK twinLock;
extern std::unordered_map<ID3D12PipelineState*, std::shared_ptr<Twin>> twins;
extern std::atomic<uint64_t> twinGeneration;

// What each game pipeline is to us (the census of draws without a twin). Kept by address, overwritten when the game
// makes another pipeline there.
enum PipeKind : uint8_t {
    kPipeNeverSeen,
    kPipeNotStereo,
    kPipeRootRefused,
    kPipeTwin,
    kPipeTwinRefused,
    kPipeNotCopied
};
extern SRWLOCK vsHashLock;
extern std::unordered_map<ID3D12PipelineState*, std::pair<uint64_t, uint64_t>> vsHashes;
inline std::pair<uint64_t, uint64_t> pso_hashes(const void* pso) {
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    const auto it = vsHashes.find(static_cast<ID3D12PipelineState*>(const_cast<void*>(pso)));
    if (it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    return h;
}
extern SRWLOCK pipeLock;
extern std::unordered_map<ID3D12PipelineState*, PipeKind> pipeKinds;
inline void set_kind(ID3D12PipelineState* p, PipeKind k) {
    AcquireSRWLockExclusive(&pipeLock);
    pipeKinds[p] = k;
    ReleaseSRWLockExclusive(&pipeLock);
}
inline PipeKind kind_of(ID3D12PipelineState* p) {
    AcquireSRWLockShared(&pipeLock);
    const auto it = pipeKinds.find(p);
    const PipeKind k = it == pipeKinds.end() ? kPipeNeverSeen : it->second;
    ReleaseSRWLockShared(&pipeLock);
    return k;
}

struct View {
    ID3D12Resource* resource = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE both{}, second{};
    bool depth = false;
    bool readOnlyDepth = false;  // a depth view made read-only (bound: the texture in a read state)
    // As the game's view asked (a focus texture's view is made the same way): its format, mip and depth flags.
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT mip = 0;
    D3D12_DSV_FLAGS dsvFlags = D3D12_DSV_FLAG_NONE;
};
extern SRWLOCK viewLock;
extern std::unordered_map<SIZE_T, View> views;
extern ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
extern UINT rtvStep, dsvStep;
extern uint32_t rtvUsed, dsvUsed;
constexpr uint32_t kRtvSlots = 4096, kDsvSlots = 1024;
extern std::unordered_map<SIZE_T, uint32_t> rtvSlotOf, dsvSlotOf;
constexpr uint32_t kMaskUnmappedPlaces = 4;
constexpr uint32_t kRowFocusNoMasks = 6 + 2 * (1u << kMaskUnmappedPlaces);
constexpr uint32_t kViewsPerFrame = kRowFocusNoMasks + 1;

constexpr uint32_t kFrames = 8;
extern SRWLOCK constantsLock;
extern ComPtr<ID3D12Resource> constants;
extern uint8_t* constantsMapped;
extern std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> constantsVa;
extern std::atomic<uint32_t> frameSlot;
extern std::atomic<bool> geometryKnown;
extern SRWLOCK geometryLock;
extern Geometry geometry;
extern Geometry slotGeometry[kFrames];
extern std::atomic<bool> shiftWatchOn, shiftFallback;
extern std::atomic<bool> jitterDisagreed;
extern FocusJitterWatch jitterWatch;
extern std::mutex shiftWatchLock;
extern FocusShiftWatch shiftWatch;
extern ShiftSlotsSubmitted shiftSubmitted;
extern thread_local float camShift[2][2];
extern thread_local bool camShiftOn;
void shift_slot_used(ListState& s, uint32_t slot);
uint32_t shift_slot_resolve(uint32_t used, uint32_t latest);
extern SRWLOCK tangentLock;
extern float eyeTan[2][4];
extern bool eyeTanKnown;
extern std::atomic<uint64_t> frames;
extern std::atomic<ULONGLONG> sessionTick, firstFrameTick, hooksTick;

}  // namespace impl
}  // namespace simqvfr::mv12
